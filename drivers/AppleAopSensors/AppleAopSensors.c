/* SPDX-License-Identifier: MIT */
/*
 * AppleAopSensors.sys - Apple M5 (T8142 / J813) AOP Coprocessor Sensors Driver.
 *
 * Exposes all live Apple Always-On Processor (AOP) sensors to Windows 11
 * natively via a single Virtual HID Framework (VHF) HID Sensor Collection V2
 * (USAGE_PAGE 0x20, USAGE 0x0001), bound by Windows inbox SensorsHid.dll:
 *   1. Lid / Hinge Angle      (las)        -> Windows.Devices.Sensors.HingeAngleSensor
 *   2. 3D Accelerometer       (accel)      -> Windows.Devices.Sensors.Accelerometer
 *   3. 3D Gyrometer           (gyro)       -> Windows.Devices.Sensors.Gyrometer
 *   4. Device Orientation     (devmotion6) -> Windows.Devices.Sensors.OrientationSensor
 *   5. Ambient Light + CCT    (als)        -> Windows.Devices.Sensors.LightSensor
 *   6. AOP Board Temperature  (als-temp)   -> Environmental Temperature Sensor
 *
 * Architecture:
 *   - Binds ACPI\AURA8156 (\_SB.AOPS) with 4 MMIO windows:
 *       0: AOP ASC + Mailbox (0x390600000, 0xC000)
 *       1: AOP SRAM          (0x390C00000, 0x1E0000)
 *       2: DART-AOP          (0x390FC0000, 0xC000)
 *       3: AOP Setup Mailbox (0x3D067C000, 0x4000)
 *   - Maps DMA buffers into locked 4-level DART-AOP SID 0 (0x110_0000_0000)
 *     and SID 1 (0x200_0000_0000) using exact 42-bit PTEs without modifying
 *     firmware-owned L0 slots.
 *   - Dynamically parses live Aura EL2 ADT (0x5300000000) for per-machine
 *     accelerometer and gyrometer factory calibration packets, and loads
 *     optional \SystemRoot\System32\drivers\aop-als-cal.bin for VD6286 ALS.
 */

#include <ntddk.h>
#include <wdf.h>
#include <initguid.h>
#include <vhf.h>
#include <stdint.h>

#include "AppleAdtCore.h"
#include "AppleAopSensorsIoctl.h"
#include "AppleAopSensorsHid.h"
#include "../AppleAopAudio/AppleAopIoctl.h"

/* {5b7e0a92-1c48-4f3d-9a6f-2b8d5c0e7f21} -- AppleAopAudio broker interface (legacy fallback) */
DEFINE_GUID(GUID_DEVINTERFACE_APPLE_AOP_AUDIO, 0x5b7e0a92, 0x1c48, 0x4f3d, 0x9a, 0x6f,
            0x2b, 0x8d, 0x5c, 0x0e, 0x7f, 0x21);

#define AOP_POOL_TAG               'spOA'
#define AOP_PAGE_SIZE              0x4000u
#define AOP_MAX_DMA_ALLOCS         128u
#define AOP_MAX_L1_TABLES          8u
#define AOP_MAX_L2_TABLES          24u
#define AOP_MAX_FW_SEGS            8u
#define AOP_MAX_DAPF_WINS          16u
#define AOP_AFK_EP_FIRST           0x20u
#define AOP_AFK_EP_COUNT           0x11u /* 0x20..0x30 */
#define AOP_MAX_SERVICES           32u
#define AOP_MAX_CAL_BYTES          128u

/* AOP SRAM bootargs descriptor offsets */
#define AOP_SRAM_BOOTARGS_OFF      0x22Cu
#define AOP_SRAM_BOOTARGS_SIZE     0x230u

/* AOP ASC & Mailbox register offsets */
#define AOP_ASC_CPU_CTRL           0x0044u
#define AOP_ASC_CPU_RUN            0x0010u
#define AOP_MBOX_OFF               0x8000u
#define AOP_MBOX_A2I_CTRL          (AOP_MBOX_OFF + 0x110u)
#define AOP_MBOX_I2A_CTRL          (AOP_MBOX_OFF + 0x114u)
#define AOP_MBOX_SEND0             (AOP_MBOX_OFF + 0x800u)
#define AOP_MBOX_SEND1             (AOP_MBOX_OFF + 0x808u)
#define AOP_MBOX_RECV0             (AOP_MBOX_OFF + 0x830u)
#define AOP_MBOX_RECV1             (AOP_MBOX_OFF + 0x838u)
#define AOP_MBOX_FULL_BIT          (1u << 16)
#define AOP_MBOX_EMPTY_BIT         (1u << 17)

/* AOP Setup Port Mailbox register offsets */
#define AOP_SETUP_A2I_CTRL         0x000u
#define AOP_SETUP_I2A_CTRL         0x004u
#define AOP_SETUP_SEND0            0x180u
#define AOP_SETUP_SEND1            0x188u
#define AOP_SETUP_RECV0            0x1B0u
#define AOP_SETUP_RECV1            0x1B8u

/* DART-AOP (T8142 rev 0x204 locked 4-level, or T6031 dart,t8110 rev 0x200 unlocked 4-level) */
#define AOP_DART_PARAMS2           0x0004u
#define AOP_DART_PARAMS3           0x0008u
#define AOP_DART_TLB_CMD           0x0080u
#define AOP_DART_CTC_FLUSH         0x0084u
#define AOP_DART_ERROR             0x0100u
#define AOP_DART_STREAM_ENABLE     0x0C00u
#define AOP_DART_STREAM_DISABLE    0x0C20u
#define AOP_DART_TCR_BASE          0x1000u
#define AOP_DART_TCR_TRANSLATE     (1u << 0)
#define AOP_DART_TCR_FOUR_LEVEL    (1u << 3)
#define AOP_DART_TTBR_BASE         0x1400u
#define AOP_DART_V2_EXC0           0x4204u
#define AOP_DART2_ADDR_MASK        0x3FFFFFFC00ULL

/* AFK / EPIC v4 */
#define AOP_QE_MAGIC1              0x20504F49u /* "IOP " */
#define AOP_QE_MAGIC2              0x20504F41u /* "AOP " */
#define AOP_EPIC_HDR_LEN           40u
#define AOP_EPIC_CAT_REPORT        0x00u
#define AOP_EPIC_CAT_NOTIFY        0x10u
#define AOP_EPIC_CAT_REPLY         0x20u
#define AOP_EPIC_SUB_STD_SVC       0x00C0u
#define AOP_EPIC_SUB_GYRO          0x00C1u
#define AOP_EPIC_SUB_ACCEL         0x00C2u
#define AOP_EPIC_SUB_FAKEHID       0x00C4u
#define AOP_EPIC_SUB_SET_PROP      0x0004u
#define AOP_EPIC_SUB_GET_PROP      0x000Au
#define AOP_EPIC_SUB_CLIENT_OPEN   0x0019u
#define AOP_EPIC_SUB_CLIENT_CLOSE  0x001Au
#define AOP_IDENTITY_W_F32         0x3F800000u

typedef struct _AOP_DMA_ALLOC {
    PVOID    RawVa;
    PUCHAR   Va;
    uint64_t Phys;
    uint64_t Iova;
    size_t   Size;
} AOP_DMA_ALLOC;

typedef struct _AOP_FW_SEG {
    uint64_t Phys;
    uint64_t Remap;
    uint32_t Size;
} AOP_FW_SEG;

typedef struct _AOP_DAPF_WIN {
    uint64_t Start;
    uint64_t End;
} AOP_DAPF_WIN;

typedef struct _AOP_DART_STREAM {
    uint32_t           Sid;
    BOOLEAN            L0Owned;
    uint64_t           L0Phys;
    volatile uint64_t *L0Va;
    uint64_t           NextIova;
    uint32_t           L1Count;
    uint32_t           L1L0Index[AOP_MAX_L1_TABLES];
    uint64_t           L1Phys[AOP_MAX_L1_TABLES];
    volatile uint64_t *L1Va[AOP_MAX_L1_TABLES];
    uint32_t           L2Count;
    uint32_t           L2L0Index[AOP_MAX_L2_TABLES];
    uint32_t           L2L1Index[AOP_MAX_L2_TABLES];
    uint64_t           L2Phys[AOP_MAX_L2_TABLES];
    volatile uint64_t *L2Va[AOP_MAX_L2_TABLES];
} AOP_DART_STREAM;

typedef struct _AOP_AFK_EP {
    BOOLEAN  Active;
    BOOLEAN  HasTx;
    BOOLEAN  HasRx;
    BOOLEAN  Started;
    uint64_t BufIova;
    PUCHAR   BufVa;
    size_t   BufSize;
    uint32_t TxOff, TxBlk, TxBufSz;
    uint32_t RxOff, RxBlk, RxBufSz;
    uint16_t Seq;
} AOP_AFK_EP;

typedef struct _AOP_SERVICE_ENTRY {
    BOOLEAN  Used;
    uint8_t  Ep;
    uint32_t Chan;
    char     Name[32];
} AOP_SERVICE_ENTRY;

typedef struct _AOP_CAL_BLOB {
    BOOLEAN Valid;
    uint32_t Len;
    uint8_t  Data[AOP_MAX_CAL_BYTES];
} AOP_CAL_BLOB;

typedef struct _AOP_DEVICE_CONTEXT {
    WDFDEVICE       Device;
    WDFSPINLOCK     StateLock;
    VHFHANDLE       VhfHandle;
    BOOLEAN         VhfStarted;
    BOOLEAN         ExposeMotionHid;
    UCHAR           HidDescriptor[AOP_HID_MAX_DESC_BYTES];
    ULONG           HidDescriptorLen;

    /* Mapped MMIO apertures */
    PUCHAR          AscBase;
    SIZE_T          AscLen;
    PUCHAR          SramBase;
    SIZE_T          SramLen;
    PUCHAR          DartBase;
    SIZE_T          DartLen;
    PUCHAR          SetupBase;
    SIZE_T          SetupLen;
    BOOLEAN         HasSetupPort;
    BOOLEAN         EpicV4;
    uint32_t        DartVer;

    /* T8152 / J804 brokered mode (when _CRS has 0 MMIO windows) */
    BOOLEAN         UseAopBroker;
    HANDLE          BrokerHandle;
    BOOLEAN         BrokerOpen;
    NTASI_AOP_SENSOR_EPIC_REQ  BrokerEpicReq;
    NTASI_AOP_SENSOR_EPIC_RESP BrokerEpicResp;
    NTASI_AOP_SENSOR_POLL_OUT  BrokerPollOut;

    /* T6031 preloaded AOP DRAM firmware segments & DAPF MMIO windows from live ADT */
    AOP_FW_SEG      FwSegs[AOP_MAX_FW_SEGS];
    uint32_t        FwSegCount;
    AOP_DAPF_WIN    DapfWins[AOP_MAX_DAPF_WINS];
    uint32_t        DapfWinCount;
    CHAR            TargetType[24]; /* lowercase root target-type (e.g. "j700", "j815") */

    /* Locked 4-level DART streams */
    AOP_DART_STREAM Dart0;
    AOP_DART_STREAM Dart1;
    AOP_DMA_ALLOC   DmaAllocs[AOP_MAX_DMA_ALLOCS];
    uint32_t        DmaAllocCount;

    /* Setup port state */
    AOP_DMA_ALLOC   SetupArena;
    uint32_t        SetupNextPage;
    uint8_t         SetupExpected[16];
    uint32_t        SetupExpectedCount;
    uint32_t        SetupReadyMask;
    BOOLEAN         SetupMapDone;
    BOOLEAN         SetupApReady;
    BOOLEAN         SetupPwrSent;

    /* RTKit + AFK state */
    uint64_t        RtkEpBitmap;
    BOOLEAN         RtkApReady;
    AOP_AFK_EP      Afk[AOP_AFK_EP_COUNT];
    AOP_SERVICE_ENTRY Services[AOP_MAX_SERVICES];
    uint32_t        ServiceCount;

    /* Synchronous EPIC v4 reply capture */
    BOOLEAN         ReplyReceived;
    uint8_t         ReplyEp;
    uint32_t        ReplyChan;
    uint16_t        ReplySub;
    uint32_t        ReplyRc;
    uint32_t        ReplyExtraLen;
    uint8_t         ReplyExtra[64];

    /* devmotion6 fastpath ring */
    AOP_DMA_ALLOC   DmRing;
    uint32_t        DmPayloadLen;
    uint32_t        DmStride;
    uint64_t        DmLastTs;
    BOOLEAN         DmOpened;
    uint64_t        DmClientId;    /* of the open client, or the last one */

    /* Calibration data from live ADT & optional ALS file */
    AOP_CAL_BLOB    AccelCal[3];
    AOP_CAL_BLOB    GyroCal[3];
    BOOLEAN         AlsCalValid;
    uint32_t        AlsCalLen;
    uint8_t         AlsCalData[256];

    /* Live telemetry + HID feature/input state (protected by StateLock) */
    APPLE_AOP_SENSORS_STATE Live;
    AOP_HID_FEATURE_U16 FeatHinge;
    AOP_HID_FEATURE_32  FeatAccel;
    AOP_HID_FEATURE_32  FeatGyro;
    AOP_HID_FEATURE_16  FeatOrient;
    AOP_HID_FEATURE_32  FeatAls;
    AOP_HID_FEATURE_16  FeatTemp;
    AOP_HID_INPUT_HINGE  InHinge;
    AOP_HID_INPUT_XYZ32  InAccel;
    AOP_HID_INPUT_XYZ32  InGyro;
    AOP_HID_INPUT_ORIENT InOrient;
    AOP_HID_INPUT_ALS    InAls;
    AOP_HID_INPUT_TEMP   InTemp;

    /* Background worker thread */
    PKTHREAD        PollThread;
    KEVENT          StopEvent;
    volatile LONG   Stopping;

    /* Power */
    BOOLEAN         Resumed;       /* back from D3 at least once */
    BOOLEAN         HibernateExit; /* the last D0 exit went into hibernation */
    PVOID           DisplayCallback;
    volatile LONG   DisplayOff;
    KEVENT          DisplayEvent;  /* DisplayOff changed */
} AOP_DEVICE_CONTEXT, *PAOP_DEVICE_CONTEXT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(AOP_DEVICE_CONTEXT, AopGetContext)

/* ---------------------------------------------------------------- Helpers */

static __forceinline uint32_t AopRd32(PUCHAR Base, uint32_t Off)
{
    return READ_REGISTER_ULONG((volatile ULONG *)(Base + Off));
}

static __forceinline void AopWr32(PUCHAR Base, uint32_t Off, uint32_t Val)
{
    WRITE_REGISTER_ULONG((volatile ULONG *)(Base + Off), Val);
}

static __forceinline uint64_t AopRd64(PUCHAR Base, uint32_t Off)
{
    return READ_REGISTER_ULONG64((volatile ULONG64 *)(Base + Off));
}

static __forceinline void AopWr64(PUCHAR Base, uint32_t Off, uint64_t Val)
{
    WRITE_REGISTER_ULONG64((volatile ULONG64 *)(Base + Off), Val);
}

static __forceinline uint16_t Le16(const uint8_t *p)
{
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static __forceinline uint32_t Le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static __forceinline void PutLe16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

static __forceinline void PutLe32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static __forceinline void PutLe64(uint8_t *p, uint64_t v)
{
    PutLe32(p, (uint32_t)v);
    PutLe32(p + 4, (uint32_t)(v >> 32));
}

static void AopSleepMs(uint32_t Ms)
{
    LARGE_INTEGER delay;
    delay.QuadPart = -((LONGLONG)Ms * 10000LL);
    KeDelayExecutionThread(KernelMode, FALSE, &delay);
}

/* Pure-integer IEEE-754 float -> signed scaled integer (no FPU in kernel). */
static BOOLEAN AopDecodeFloatScaled(uint32_t Bits, int64_t Scale, int64_t *OutVal)
{
    int32_t exp = (int32_t)((Bits >> 23) & 0xFFu);
    uint64_t mant;
    int32_t shift;
    int64_t mag;

    if (exp == 0xFF)
        return FALSE;
    if (exp == 0) {
        *OutVal = 0;
        return TRUE;
    }

    mant = (uint64_t)((Bits & 0x7FFFFFu) | 0x800000u) * (uint64_t)Scale;
    shift = exp - 127 - 23;
    if (shift >= 38) {
        mag = 0x7FFFFFFFLL;
    } else if (shift >= 0) {
        mag = (int64_t)(mant << (uint32_t)shift);
    } else if (shift <= -63) {
        mag = 0;
    } else {
        mag = (int64_t)(mant >> (uint32_t)(-shift));
    }

    if ((Bits & 0x80000000u) != 0u)
        mag = -mag;

    *OutVal = mag;
    return TRUE;
}

static int32_t AopClampI32(int64_t v, int32_t lo, int32_t hi)
{
    if (v < (int64_t)lo) return lo;
    if (v > (int64_t)hi) return hi;
    return (int32_t)v;
}

static BOOLEAN AopAsciiEq(const char *a, const char *b)
{
    while (*a && *b) {
        if (*a != *b) return FALSE;
        a++; b++;
    }
    return (*a == '\0' && *b == '\0') ? TRUE : FALSE;
}

/* ----------------------------------------------------- DART-AOP Mapper */

static NTSTATUS AopAllocAlignedDma(
    PAOP_DEVICE_CONTEXT Dev,
    size_t Size,
    AOP_DMA_ALLOC *OutAlloc)
{
    PHYSICAL_ADDRESS low, high, boundary;
    size_t alignedSz, rawSz;
    PVOID rawVa;
    uint64_t rawPa, alignedPa;
    size_t delta;

    if (Dev->DmaAllocCount >= AOP_MAX_DMA_ALLOCS)
        return STATUS_INSUFFICIENT_RESOURCES;

    alignedSz = (Size + (AOP_PAGE_SIZE - 1u)) & ~(size_t)(AOP_PAGE_SIZE - 1u);
    if (alignedSz == 0)
        alignedSz = AOP_PAGE_SIZE;
    rawSz = alignedSz + AOP_PAGE_SIZE;

    low.QuadPart = 0;
    high.QuadPart = (LONGLONG)((1ULL << 42) - 1ULL);
    boundary.QuadPart = 0;

    rawVa = MmAllocateContiguousMemorySpecifyCache(rawSz, low, high, boundary, MmNonCached);
    if (!rawVa)
        return STATUS_INSUFFICIENT_RESOURCES;

    rawPa = (uint64_t)MmGetPhysicalAddress(rawVa).QuadPart;
    alignedPa = (rawPa + (AOP_PAGE_SIZE - 1ULL)) & ~(uint64_t)(AOP_PAGE_SIZE - 1ULL);
    delta = (size_t)(alignedPa - rawPa);

    OutAlloc->RawVa = rawVa;
    OutAlloc->Va = (PUCHAR)rawVa + delta;
    OutAlloc->Phys = alignedPa;
    OutAlloc->Iova = 0;
    OutAlloc->Size = alignedSz;

    RtlZeroMemory(OutAlloc->Va, alignedSz);
    __dsb(_ARM64_BARRIER_SY);

    Dev->DmaAllocs[Dev->DmaAllocCount++] = *OutAlloc;
    return STATUS_SUCCESS;
}

static __forceinline uint64_t AopDartTableDesc(uint64_t Phys)
{
    return ((Phys >> 4) & AOP_DART2_ADDR_MASK) | 1ULL;
}

static __forceinline uint64_t AopDartLeafPte(uint64_t Phys)
{
    return (0xFFFULL << 40) | ((Phys >> 4) & AOP_DART2_ADDR_MASK) | 1ULL;
}

static void AopDartFlushSid(PAOP_DEVICE_CONTEXT Dev, uint32_t Sid)
{
    uint32_t t;
    uint32_t cmd = (Dev->DartVer >= 0x0202u)
                       ? ((1u << 20) | (1u << 8) | Sid)
                       : ((1u << 8) | Sid);
    __dsb(_ARM64_BARRIER_SY);
    for (t = 0; t < 2000u; t++) {
        if ((AopRd32(Dev->DartBase, AOP_DART_TLB_CMD) & (1u << 31)) == 0u)
            break;
        KeStallExecutionProcessor(1);
    }
    AopWr32(Dev->DartBase, AOP_DART_TLB_CMD, cmd);
    for (t = 0; t < 2000u; t++) {
        if ((AopRd32(Dev->DartBase, AOP_DART_TLB_CMD) & (1u << 31)) == 0u)
            break;
        KeStallExecutionProcessor(1);
    }
    if (Dev->DartVer >= 0x0202u &&
        (AopRd32(Dev->DartBase, AOP_DART_PARAMS2) & (1u << 4)) != 0u) {
        AopWr32(Dev->DartBase, AOP_DART_CTC_FLUSH, 0u);
    }
    __dsb(_ARM64_BARRIER_SY);
}

static NTSTATUS AopDartInitStream(
    PAOP_DEVICE_CONTEXT Dev,
    AOP_DART_STREAM *St,
    uint32_t Sid,
    uint64_t IovaBase)
{
    uint32_t ttbr;
    PHYSICAL_ADDRESS pa;

    RtlZeroMemory(St, sizeof(*St));
    St->Sid = Sid;
    St->NextIova = IovaBase;
    Dev->DartVer = AopRd32(Dev->DartBase, AOP_DART_PARAMS3) & 0xFFFFu;

    ttbr = AopRd32(Dev->DartBase, AOP_DART_TTBR_BASE + 4u * Sid);
    if ((ttbr & 1u) != 0u) {
        /* Locked/pre-configured DART (J813): adopt firmware's L0 root table. */
        St->L0Owned = FALSE;
        St->L0Phys = ((uint64_t)(ttbr & ~1u) >> 2) << 14;
        pa.QuadPart = (LONGLONG)St->L0Phys;
        St->L0Va = (volatile uint64_t *)MmMapIoSpace(pa, AOP_PAGE_SIZE, MmNonCached);
        if (!St->L0Va)
            return STATUS_INSUFFICIENT_RESOURCES;
    } else {
        /* Unlocked dart,t8110 (T6031): allocate L0 root and enable 4-level SID. */
        AOP_DMA_ALLOC l0;
        NTSTATUS st = AopAllocAlignedDma(Dev, AOP_PAGE_SIZE, &l0);
        if (!NT_SUCCESS(st))
            return st;
        St->L0Owned = TRUE;
        St->L0Phys = l0.Phys;
        St->L0Va = (volatile uint64_t *)l0.Va;

        AopWr32(Dev->DartBase, AOP_DART_STREAM_DISABLE, 1u << Sid);
        AopWr32(Dev->DartBase, AOP_DART_ERROR, 0xFFFFFFFFu);
        __dsb(_ARM64_BARRIER_SY);
        AopWr32(Dev->DartBase, AOP_DART_TTBR_BASE + 4u * Sid,
                (uint32_t)(((St->L0Phys >> 14) << 2) | 1u));
        AopWr32(Dev->DartBase, AOP_DART_TCR_BASE + 4u * Sid,
                AOP_DART_TCR_TRANSLATE | AOP_DART_TCR_FOUR_LEVEL);
        __dsb(_ARM64_BARRIER_SY);
        AopWr32(Dev->DartBase, AOP_DART_STREAM_ENABLE,
                AopRd32(Dev->DartBase, AOP_DART_STREAM_ENABLE) | (1u << Sid));
        AopDartFlushSid(Dev, Sid);
    }

    return STATUS_SUCCESS;
}

static NTSTATUS AopDartMapPhysRange(
    PAOP_DEVICE_CONTEXT Dev,
    AOP_DART_STREAM *St,
    uint64_t Iova,
    uint64_t Phys,
    size_t Size)
{
    NTSTATUS status;
    size_t pages, i;

    if (Size == 0u || ((Iova | Phys | (uint64_t)Size) & (AOP_PAGE_SIZE - 1ULL)) != 0ULL)
        return STATUS_INVALID_PARAMETER;

    pages = Size / AOP_PAGE_SIZE;
    for (i = 0; i < pages; i++) {
        uint64_t va = Iova + (uint64_t)i * AOP_PAGE_SIZE;
        uint64_t pa = Phys + (uint64_t)i * AOP_PAGE_SIZE;
        uint32_t l0i = (uint32_t)((va >> 36) & 0x7FFu);
        uint32_t l1i = (uint32_t)((va >> 25) & 0x7FFu);
        uint32_t l2i = (uint32_t)((va >> 14) & 0x7FFu);
        volatile uint64_t *l1va = NULL;
        volatile uint64_t *l2va = NULL;
        uint32_t k;

        for (k = 0; k < St->L1Count; k++) {
            if (St->L1L0Index[k] == l0i) {
                l1va = St->L1Va[k];
                break;
            }
        }
        if (!l1va) {
            AOP_DMA_ALLOC l1;
            if (St->L1Count >= AOP_MAX_L1_TABLES)
                return STATUS_INSUFFICIENT_RESOURCES;
            status = AopAllocAlignedDma(Dev, AOP_PAGE_SIZE, &l1);
            if (!NT_SUCCESS(status))
                return status;
            St->L1L0Index[St->L1Count] = l0i;
            St->L1Phys[St->L1Count] = l1.Phys;
            St->L1Va[St->L1Count] = (volatile uint64_t *)l1.Va;
            St->L1Count++;
            St->L0Va[l0i] = AopDartTableDesc(l1.Phys);
            l1va = (volatile uint64_t *)l1.Va;
        }

        for (k = 0; k < St->L2Count; k++) {
            if (St->L2L0Index[k] == l0i && St->L2L1Index[k] == l1i) {
                l2va = St->L2Va[k];
                break;
            }
        }
        if (!l2va) {
            AOP_DMA_ALLOC l2;
            if (St->L2Count >= AOP_MAX_L2_TABLES)
                return STATUS_INSUFFICIENT_RESOURCES;
            status = AopAllocAlignedDma(Dev, AOP_PAGE_SIZE, &l2);
            if (!NT_SUCCESS(status))
                return status;
            St->L2L0Index[St->L2Count] = l0i;
            St->L2L1Index[St->L2Count] = l1i;
            St->L2Phys[St->L2Count] = l2.Phys;
            St->L2Va[St->L2Count] = (volatile uint64_t *)l2.Va;
            St->L2Count++;
            l1va[l1i] = AopDartTableDesc(l2.Phys);
            l2va = (volatile uint64_t *)l2.Va;
        }
        l2va[l2i] = AopDartLeafPte(pa);
    }

    AopDartFlushSid(Dev, St->Sid);
    return STATUS_SUCCESS;
}

static NTSTATUS AopDartMapBuf(
    PAOP_DEVICE_CONTEXT Dev,
    AOP_DART_STREAM *St,
    size_t Size,
    AOP_DMA_ALLOC *OutAlloc)
{
    NTSTATUS status;
    uint64_t baseIova;

    status = AopAllocAlignedDma(Dev, Size, OutAlloc);
    if (!NT_SUCCESS(status))
        return status;

    baseIova = St->NextIova;
    St->NextIova += (uint64_t)OutAlloc->Size;
    OutAlloc->Iova = baseIova;

    return AopDartMapPhysRange(Dev, St, baseIova, OutAlloc->Phys, OutAlloc->Size);
}

/* ------------------------------------------------- ADT + ALS Cal Loader */

static BOOLEAN AopExtractLoc0Packet(
    const uint8_t *Prop,
    uint32_t PropLen,
    AOP_CAL_BLOB *Out)
{
    uint32_t at, count, i;
    if (PropLen < 4u || Prop[3] != 1u)
        return FALSE;
    count = Prop[2];
    at = 4u;
    for (i = 0; i < count; i++) {
        uint32_t loc, len;
        if (at + 8u > PropLen)
            return FALSE;
        loc = Le32(Prop + at);
        len = Le32(Prop + at + 4u);
        if (len > PropLen - (at + 8u))
            return FALSE;
        if (loc == 0u) {
            if (len == 0u || len > AOP_MAX_CAL_BYTES)
                return FALSE;
            RtlCopyMemory(Out->Data, Prop + at + 8u, len);
            Out->Len = len;
            Out->Valid = TRUE;
            return TRUE;
        }
        at += 8u + len;
    }
    return FALSE;
}

static int AopAdtPropCallback(
    const char *const *Path,
    const uint32_t *PathLen,
    uint32_t Depth,
    const char *PropName,
    const uint8_t *PropVal,
    uint32_t PropSize,
    uint32_t PropRawSize,
    void *UserCtx)
{
    PAOP_DEVICE_CONTEXT Dev = (PAOP_DEVICE_CONTEXT)UserCtx;
    const char *nodeName = Path[Depth];
    uint32_t nodeNameLen = PathLen[Depth];
    BOOLEAN inAopNub = FALSE;
    uint32_t d;

    (void)PropRawSize;
    for (d = 0; d < Depth; d++) {
        if (AppleAdtStrEq(Path[d], PathLen[d], "iop-aop-nub")) {
            inAopNub = TRUE;
            break;
        }
    }

    if (Depth == 0u && AppleAdtStrEq(PropName, 32u, "target-type") &&
        PropSize > 0u && Dev->TargetType[0] == '\0') {
        uint32_t out = 0u;
        for (uint32_t idx = 0u; idx < PropSize && out + 1u < sizeof(Dev->TargetType); ++idx) {
            uint8_t ch = PropVal[idx];
            if (ch == 0u)
                break;
            if (ch >= 'A' && ch <= 'Z')
                ch = (uint8_t)(ch - 'A' + 'a');
            if ((ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9'))
                Dev->TargetType[out++] = (char)ch;
        }
        if (out > 2u && Dev->TargetType[out - 2u] == 'a' && Dev->TargetType[out - 1u] == 'p')
            out -= 2u;
        Dev->TargetType[out] = '\0';
    } else if ((AppleAdtStrEq(nodeName, nodeNameLen, "aop") ||
         AppleAdtStrEq(nodeName, nodeNameLen, "iop-aop-nub")) &&
        AppleAdtStrEq(PropName, 32u, "segment-ranges") && (PropSize % 32u) == 0u) {
        uint32_t cnt = PropSize / 32u;
        uint32_t s;
        for (s = 0; s < cnt && Dev->FwSegCount < AOP_MAX_FW_SEGS; s++) {
            const uint8_t *e = PropVal + (size_t)s * 32u;
            uint64_t phys = AppleAdtRd64(e + 0u);
            uint64_t remap = AppleAdtRd64(e + 16u);
            uint32_t sz = AppleAdtRd32(e + 24u);
            if (phys >= 0x10000000000ULL && sz > 0u) {
                Dev->FwSegs[Dev->FwSegCount].Phys = phys;
                Dev->FwSegs[Dev->FwSegCount].Remap = remap;
                Dev->FwSegs[Dev->FwSegCount].Size = sz;
                Dev->FwSegCount++;
            }
        }
    } else if (AppleAdtStrEq(nodeName, nodeNameLen, "dart-aop") &&
               AppleAdtStrEq(PropName, 32u, "dapf-instance-0") &&
               ((PropSize % 52u) == 0u || (PropSize % 56u) == 0u)) {
        uint32_t stride = ((PropSize % 52u) == 0u) ? 52u : 56u;
        uint32_t cnt = PropSize / stride;
        uint32_t s;
        for (s = 0; s < cnt && Dev->DapfWinCount < AOP_MAX_DAPF_WINS; s++) {
            const uint8_t *e = PropVal + (size_t)s * stride;
            uint64_t start = AppleAdtRd64(e + 0u);
            uint64_t end = AppleAdtRd64(e + 8u);
            if (start > 0ULL && end >= start && start < 0x10000000000ULL) {
                Dev->DapfWins[Dev->DapfWinCount].Start = start;
                Dev->DapfWins[Dev->DapfWinCount].End = end;
                Dev->DapfWinCount++;
            }
        }
    } else if (inAopNub && AppleAdtStrEq(nodeName, nodeNameLen, "accel")) {
        if (AppleAdtStrEq(PropName, 32u, "accel-range-intr-cal"))
            AopExtractLoc0Packet(PropVal, PropSize, &Dev->AccelCal[0]);
        else if (AppleAdtStrEq(PropName, 32u, "accel-nominal-extr-cal"))
            AopExtractLoc0Packet(PropVal, PropSize, &Dev->AccelCal[1]);
        else if (AppleAdtStrEq(PropName, 32u, "accel-range-extr-cal"))
            AopExtractLoc0Packet(PropVal, PropSize, &Dev->AccelCal[2]);
    } else if (inAopNub && AppleAdtStrEq(nodeName, nodeNameLen, "gyro")) {
        if (AppleAdtStrEq(PropName, 32u, "gyro-range-intr-cal"))
            AopExtractLoc0Packet(PropVal, PropSize, &Dev->GyroCal[0]);
        else if (AppleAdtStrEq(PropName, 32u, "gyro-nominal-extr-cal"))
            AopExtractLoc0Packet(PropVal, PropSize, &Dev->GyroCal[1]);
        else if (AppleAdtStrEq(PropName, 32u, "gyro-range-extr-cal"))
            AopExtractLoc0Packet(PropVal, PropSize, &Dev->GyroCal[2]);
    }
    return 1;
}

static void AopLoadAdtCalibration(PAOP_DEVICE_CONTEXT Dev)
{
    PHYSICAL_ADDRESS pa;
    PVOID va;
    uint32_t chipId = 0u;
    SIZE_T mapBytes;

    pa.QuadPart = (LONGLONG)APPLE_ADT_AURA_EL2_PA;
    /* Aura EL2 maps ADT_EL2_42_BIT as Normal WB in Stage-2 (hv_map_hw);
     * MmCached is required so unaligned ADT string/calibration copies never
     * trigger ARM64 Device-memory alignment faults (0x80000002). */
    va = MmMapIoSpace(pa, APPLE_ADT_PROBE_BYTES, MmCached);
    if (!va)
        return;
    chipId = AppleAdtDetectChipId((const uint8_t *)va, APPLE_ADT_PROBE_BYTES);
    MmUnmapIoSpace(va, APPLE_ADT_PROBE_BYTES);

    mapBytes = (chipId != 0u) ? AppleAdtMapBytesForChip(chipId) : APPLE_ADT_MAP_BYTES_DEFAULT;
    va = MmMapIoSpace(pa, mapBytes, MmCached);
    if (!va)
        return;

    (void)AppleAdtWalkProps((const uint8_t *)va, (uint32_t)mapBytes, AopAdtPropCallback, Dev);
    MmUnmapIoSpace(va, mapBytes);

    if (Dev->AccelCal[0].Valid && Dev->AccelCal[1].Valid && Dev->AccelCal[2].Valid)
        Dev->Live.AdtCalLoaded |= 1u;
    if (Dev->GyroCal[0].Valid && Dev->GyroCal[1].Valid && Dev->GyroCal[2].Valid)
        Dev->Live.AdtCalLoaded |= 2u;
}

static NTSTATUS AopPatchSramBootargs(PAOP_DEVICE_CONTEXT Dev, uint64_t Ec0p, uint64_t Ed0p)
{
    uint32_t off, sz, start, end, wordCount, i, idx;
    uint8_t *buf;
    uint8_t *argBytes;

    if (!Dev->SramBase || Dev->SramLen < 0x400u)
        return STATUS_DEVICE_CONFIGURATION_ERROR;

    off = AopRd32(Dev->SramBase, AOP_SRAM_BOOTARGS_OFF);
    sz = AopRd32(Dev->SramBase, AOP_SRAM_BOOTARGS_SIZE);
    if (off == 0u || sz == 0u || sz > 0x2000u || off >= Dev->SramLen || sz > Dev->SramLen - off)
        return STATUS_DEVICE_CONFIGURATION_ERROR;

    start = off & ~3u;
    end = (off + sz + 3u) & ~3u;
    if (end > Dev->SramLen)
        return STATUS_DEVICE_CONFIGURATION_ERROR;

    wordCount = (end - start) / 4u;
    buf = (uint8_t *)ExAllocatePool2(POOL_FLAG_NON_PAGED, end - start, AOP_POOL_TAG);
    if (!buf)
        return STATUS_INSUFFICIENT_RESOURCES;

    /* T6031 AOP SRAM requires 32-bit word-aligned MMIO reads and writes. */
    for (i = 0; i < wordCount; i++) {
        uint32_t w = AopRd32(Dev->SramBase, start + i * 4u);
        PutLe32(buf + i * 4u, w);
    }

    argBytes = buf + (off - start);
    idx = 0u;
    while (idx + 8u <= sz) {
        uint32_t key = Le32(argBytes + idx);
        uint32_t len = Le32(argBytes + idx + 4u);
        uint64_t val = 0ULL;
        BOOLEAN doPatch = FALSE;

        idx += 8u;
        if (len > sz - idx)
            break;

        if (key == 0x45433070u) { /* "EC0p" */
            val = (Ec0p != 0ULL) ? Ec0p : 0x10000000000ULL;
            doPatch = TRUE;
        } else if (key == 0x45443070u && Ed0p != 0ULL) { /* "ED0p" */
            val = Ed0p;
            doPatch = TRUE;
        } else if (key == 0x6E43616Cu) { /* "nCal" */
            val = 1ULL;
            doPatch = TRUE;
        } else if (key == 0x616C6967u) { /* "alig" */
            val = 64ULL;
            doPatch = TRUE;
        } else if (key == 0x414F5074u) { /* "AOPt" */
            val = 0ULL;
            doPatch = TRUE;
        }

        if (doPatch && len > 0u && len <= 8u) {
            uint32_t b;
            for (b = 0; b < len; b++)
                argBytes[idx + b] = (uint8_t)((val >> (8u * b)) & 0xFFu);
        }
        idx += len;
    }

    for (i = 0; i < wordCount; i++) {
        AopWr32(Dev->SramBase, start + i * 4u, Le32(buf + i * 4u));
    }
    __dsb(_ARM64_BARRIER_SY);
    ExFreePoolWithTag(buf, AOP_POOL_TAG);
    return STATUS_SUCCESS;
}

static BOOLEAN AopTryLoadAlsCalPath(PAOP_DEVICE_CONTEXT Dev, PCWSTR Path)
{
    UNICODE_STRING uPath;
    OBJECT_ATTRIBUTES oa;
    IO_STATUS_BLOCK iosb;
    HANDLE hFile = NULL;
    NTSTATUS st;

    RtlInitUnicodeString(&uPath, Path);
    InitializeObjectAttributes(&oa, &uPath, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
    st = ZwCreateFile(&hFile, FILE_READ_DATA | SYNCHRONIZE, &oa, &iosb, NULL,
                      FILE_ATTRIBUTE_NORMAL, FILE_SHARE_READ, FILE_OPEN,
                      FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE, NULL, 0);
    if (NT_SUCCESS(st)) {
        LARGE_INTEGER off;
        off.QuadPart = 0;
        st = ZwReadFile(hFile, NULL, NULL, NULL, &iosb, Dev->AlsCalData,
                        sizeof(Dev->AlsCalData), &off, NULL);
        ZwClose(hFile);
        if (NT_SUCCESS(st) && iosb.Information > 0 && iosb.Information <= sizeof(Dev->AlsCalData)) {
            Dev->AlsCalLen = (uint32_t)iosb.Information;
            Dev->AlsCalValid = TRUE;
            Dev->Live.AdtCalLoaded |= 4u;
            return TRUE;
        }
    }
    return FALSE;
}

static void AopFormatBoardAlsPath(WCHAR *Out, size_t OutChars, PCWSTR Prefix,
                                  const CHAR *Board, PCWSTR Suffix)
{
    size_t pos = 0u;
    size_t i;
    for (i = 0u; Prefix[i] != L'\0' && pos + 1u < OutChars; ++i)
        Out[pos++] = Prefix[i];
    for (i = 0u; Board[i] != '\0' && pos + 1u < OutChars; ++i)
        Out[pos++] = (WCHAR)(unsigned char)Board[i];
    for (i = 0u; Suffix[i] != L'\0' && pos + 1u < OutChars; ++i)
        Out[pos++] = Suffix[i];
    Out[pos] = L'\0';
}

static void AopLoadAlsCalFile(PAOP_DEVICE_CONTEXT Dev)
{
    static const PCWSTR paths[6] = {
        L"\\SystemRoot\\System32\\drivers\\aurora-firmware\\apple\\aop-als-cal.bin",
        L"\\SystemRoot\\System32\\drivers\\aurora-firmware\\apple\\j700-aop-als-cal.bin",
        L"\\SystemRoot\\System32\\drivers\\aurora-firmware\\apple\\j804-aop-als-cal.bin",
        L"\\SystemRoot\\System32\\drivers\\aop-als-cal.bin",
        L"\\SystemRoot\\System32\\drivers\\apple\\aop-als-cal.bin",
        L"\\SystemRoot\\System32\\drivers\\apple\\j804-aop-als-cal.bin"
    };
    uint32_t i;

    if (Dev->TargetType[0] != '\0') {
        WCHAR boardPath[160];
        AopFormatBoardAlsPath(boardPath, RTL_NUMBER_OF(boardPath),
                              L"\\SystemRoot\\System32\\drivers\\aurora-firmware\\apple\\",
                              Dev->TargetType, L"-aop-als-cal.bin");
        if (AopTryLoadAlsCalPath(Dev, boardPath))
            return;
        AopFormatBoardAlsPath(boardPath, RTL_NUMBER_OF(boardPath),
                              L"\\SystemRoot\\System32\\drivers\\apple\\",
                              Dev->TargetType, L"-aop-als-cal.bin");
        if (AopTryLoadAlsCalPath(Dev, boardPath))
            return;
    }

    for (i = 0; i < RTL_NUMBER_OF(paths); i++) {
        if (AopTryLoadAlsCalPath(Dev, paths[i]))
            return;
    }
}

/* ------------------------------------------------ Mailbox / AFK / EPIC v4 */

static BOOLEAN AopMboxRecv(PAOP_DEVICE_CONTEXT Dev, uint8_t *OutEp, uint64_t *OutMsg)
{
    uint64_t m0, m1;
    if ((AopRd32(Dev->AscBase, AOP_MBOX_I2A_CTRL) & AOP_MBOX_EMPTY_BIT) != 0u)
        return FALSE;
    /* MUST read RECV0 before RECV1 (RECV1 pops the hardware FIFO). */
    m0 = AopRd64(Dev->AscBase, AOP_MBOX_RECV0);
    m1 = AopRd64(Dev->AscBase, AOP_MBOX_RECV1);
    *OutEp = (uint8_t)(m1 & 0xFFu);
    *OutMsg = m0;
    return TRUE;
}

static void AopMboxSend(PAOP_DEVICE_CONTEXT Dev, uint8_t Ep, uint64_t Msg)
{
    uint32_t t;
    for (t = 0; t < 50000u; t++) {
        if ((AopRd32(Dev->AscBase, AOP_MBOX_A2I_CTRL) & AOP_MBOX_FULL_BIT) == 0u)
            break;
        KeStallExecutionProcessor(1);
    }
    AopWr64(Dev->AscBase, AOP_MBOX_SEND0, Msg);
    AopWr64(Dev->AscBase, AOP_MBOX_SEND1, (uint64_t)Ep);
}

static BOOLEAN AopSetupRecv(PAOP_DEVICE_CONTEXT Dev, uint8_t *OutEp, uint64_t *OutWord)
{
    uint64_t m0, m1;
    if ((AopRd32(Dev->SetupBase, AOP_SETUP_I2A_CTRL) & AOP_MBOX_EMPTY_BIT) != 0u)
        return FALSE;
    m0 = AopRd64(Dev->SetupBase, AOP_SETUP_RECV0);
    m1 = AopRd64(Dev->SetupBase, AOP_SETUP_RECV1);
    *OutEp = (uint8_t)(m1 & 0xFFu);
    *OutWord = m0;
    return TRUE;
}

static void AopSetupSend(PAOP_DEVICE_CONTEXT Dev, uint8_t Ep, uint64_t Word)
{
    uint32_t t;
    for (t = 0; t < 50000u; t++) {
        if ((AopRd32(Dev->SetupBase, AOP_SETUP_A2I_CTRL) & AOP_MBOX_FULL_BIT) == 0u)
            break;
        KeStallExecutionProcessor(1);
    }
    AopWr64(Dev->SetupBase, AOP_SETUP_SEND0, Word);
    AopWr64(Dev->SetupBase, AOP_SETUP_SEND1, (uint64_t)Ep);
}

static const AOP_SERVICE_ENTRY *AopFindServiceByEpChan(
    PAOP_DEVICE_CONTEXT Dev, uint8_t Ep, uint32_t Chan)
{
    uint32_t i;
    for (i = 0; i < Dev->ServiceCount; i++) {
        if (Dev->Services[i].Used && Dev->Services[i].Ep == Ep && Dev->Services[i].Chan == Chan)
            return &Dev->Services[i];
    }
    return NULL;
}

static const AOP_SERVICE_ENTRY *AopFindServiceByName(
    PAOP_DEVICE_CONTEXT Dev, const char *Name)
{
    uint32_t i;
    for (i = 0; i < Dev->ServiceCount; i++) {
        if (Dev->Services[i].Used && AopAsciiEq(Dev->Services[i].Name, Name))
            return &Dev->Services[i];
    }
    return NULL;
}

static void AopUpdateQuaternion(PAOP_DEVICE_CONTEXT Dev, const uint8_t *Rep, uint32_t Len)
{
    uint32_t off;
    uint32_t bx, by, bz, bw;
    int64_t sx, sy, sz, sw;

    if (Len < 28u)
        return;
    if (Rep[0] == 2u)
        off = 28u;
    else if (Rep[0] == 3u || Rep[0] == 4u)
        off = 12u;
    else
        return;

    if (off + 16u > Len)
        return;

    bx = Le32(Rep + off);
    by = Le32(Rep + off + 4u);
    bz = Le32(Rep + off + 8u);
    bw = Le32(Rep + off + 12u);

    /* Firmware publishes exact identity [0,0,0,1.0] until fusion converges. */
    if (bx == 0u && by == 0u && bz == 0u && bw == AOP_IDENTITY_W_F32)
        return;

    if (!AopDecodeFloatScaled(bx, 10000, &sx) ||
        !AopDecodeFloatScaled(by, 10000, &sy) ||
        !AopDecodeFloatScaled(bz, 10000, &sz) ||
        !AopDecodeFloatScaled(bw, 10000, &sw))
        return;

    WdfSpinLockAcquire(Dev->StateLock);
    Dev->Live.QuatX_1e4 = (int16_t)AopClampI32(sx, -10000, 10000);
    Dev->Live.QuatY_1e4 = (int16_t)AopClampI32(sy, -10000, 10000);
    Dev->Live.QuatZ_1e4 = (int16_t)AopClampI32(sz, -10000, 10000);
    Dev->Live.QuatW_1e4 = (int16_t)AopClampI32(sw, -10000, 10000);
    Dev->Live.DevMotionSamples++;
    Dev->Live.ServicesValid |= AOP_SVC_BIT_DEVMOTION6;
    Dev->InOrient.SensorState = AOP_SEL_STATE_READY;
    Dev->InOrient.SensorEvent = AOP_SEL_EVENT_DATA_UPD;
    Dev->InOrient.Quat[0] = Dev->Live.QuatX_1e4;
    Dev->InOrient.Quat[1] = Dev->Live.QuatY_1e4;
    Dev->InOrient.Quat[2] = Dev->Live.QuatZ_1e4;
    Dev->InOrient.Quat[3] = Dev->Live.QuatW_1e4;
    Dev->FeatOrient.SensorStatus = AOP_SEL_STATE_READY;
    WdfSpinLockRelease(Dev->StateLock);
}

static void AopHandleSensorReport(
    PAOP_DEVICE_CONTEXT Dev,
    const char *Sname,
    const uint8_t *Data,
    uint32_t Len)
{
    if (AopAsciiEq(Sname, "las")) {
        if (Len >= 3u && Data[0] == 1u) {
            uint16_t deg = (uint16_t)(Le16(Data + 1u) & 0x1FFu);
            if (deg <= 360u) {
                WdfSpinLockAcquire(Dev->StateLock);
                Dev->Live.HingeAngleCentiDeg = (uint32_t)deg * 100u;
                Dev->Live.LasSamples++;
                Dev->Live.ServicesValid |= AOP_SVC_BIT_LAS;
                Dev->InHinge.SensorState = AOP_SEL_STATE_READY;
                Dev->InHinge.SensorEvent = AOP_SEL_EVENT_DATA_UPD;
                Dev->InHinge.AngleCentiDeg = (uint16_t)(deg * 100u);
                Dev->FeatHinge.SensorStatus = AOP_SEL_STATE_READY;
                WdfSpinLockRelease(Dev->StateLock);
            }
        }
    } else if (AopAsciiEq(Sname, "accel")) {
        if (Len == 22u) {
            int64_t rx = (int32_t)Le32(Data + 6u);
            int64_t ry = (int32_t)Le32(Data + 10u);
            int64_t rz = (int32_t)Le32(Data + 14u);
            int32_t gx = AopClampI32((rx * 10000LL) / 65536LL, -160000, 160000);
            int32_t gy = AopClampI32((ry * 10000LL) / 65536LL, -160000, 160000);
            int32_t gz = AopClampI32((rz * 10000LL) / 65536LL, -160000, 160000);
            WdfSpinLockAcquire(Dev->StateLock);
            Dev->Live.AccelX_1e4G = gx;
            Dev->Live.AccelY_1e4G = gy;
            Dev->Live.AccelZ_1e4G = gz;
            Dev->Live.AccelSamples++;
            Dev->Live.ServicesValid |= AOP_SVC_BIT_ACCEL;
            Dev->InAccel.SensorState = AOP_SEL_STATE_READY;
            Dev->InAccel.SensorEvent = AOP_SEL_EVENT_DATA_UPD;
            Dev->InAccel.X = gx;
            Dev->InAccel.Y = gy;
            Dev->InAccel.Z = gz;
            Dev->FeatAccel.SensorStatus = AOP_SEL_STATE_READY;
            WdfSpinLockRelease(Dev->StateLock);
        }
    } else if (AopAsciiEq(Sname, "gyro")) {
        if (Len == 22u) {
            int64_t rx = (int32_t)Le32(Data + 6u);
            int64_t ry = (int32_t)Le32(Data + 10u);
            int64_t rz = (int32_t)Le32(Data + 14u);
            int32_t vx = AopClampI32((rx * 100LL) / 65536LL, -200000, 200000);
            int32_t vy = AopClampI32((ry * 100LL) / 65536LL, -200000, 200000);
            int32_t vz = AopClampI32((rz * 100LL) / 65536LL, -200000, 200000);
            WdfSpinLockAcquire(Dev->StateLock);
            Dev->Live.GyroX_1e2Dps = vx;
            Dev->Live.GyroY_1e2Dps = vy;
            Dev->Live.GyroZ_1e2Dps = vz;
            Dev->Live.GyroSamples++;
            Dev->Live.ServicesValid |= AOP_SVC_BIT_GYRO;
            Dev->InGyro.SensorState = AOP_SEL_STATE_READY;
            Dev->InGyro.SensorEvent = AOP_SEL_EVENT_DATA_UPD;
            Dev->InGyro.X = vx;
            Dev->InGyro.Y = vy;
            Dev->InGyro.Z = vz;
            Dev->FeatGyro.SensorStatus = AOP_SEL_STATE_READY;
            WdfSpinLockRelease(Dev->StateLock);
        }
    } else if (AopAsciiEq(Sname, "devmotion6")) {
        AopUpdateQuaternion(Dev, Data, Len);
    } else if (AopAsciiEq(Sname, "als-temp")) {
        if (Len >= 6u) {
            int64_t raw = (int32_t)Le32(Data + 2u);
            int32_t cC = AopClampI32((raw * 100LL) / 65536LL, -4000, 15000);
            WdfSpinLockAcquire(Dev->StateLock);
            Dev->Live.AlsTemp_1e2C = cC;
            Dev->Live.AlsTempSamples++;
            Dev->Live.ServicesValid |= AOP_SVC_BIT_ALS_TEMP;
            Dev->InTemp.SensorState = AOP_SEL_STATE_READY;
            Dev->InTemp.SensorEvent = AOP_SEL_EVENT_DATA_UPD;
            Dev->InTemp.TempCentiC = (int16_t)cC;
            Dev->FeatTemp.SensorStatus = AOP_SEL_STATE_READY;
            WdfSpinLockRelease(Dev->StateLock);
        }
    } else if (AopAsciiEq(Sname, "als")) {
        uint32_t luxOff = (Dev->Live.AlsModelId == 2u) ? 0x1Cu :
                          ((Dev->Live.AlsModelId == 3u) ? 0x1Du : 0x28u);
        if (Len >= luxOff + 4u) {
            int64_t luxCenti = 0, cctCenti = 0;
            if (AopDecodeFloatScaled(Le32(Data + luxOff), 100, &luxCenti)) {
                if (luxCenti < 0) luxCenti = 0;
                if (luxCenti > 10000000LL) luxCenti = 10000000LL;
                if (Dev->Live.AlsModelId == 1u && Len == 122u) {
                    if (!AopDecodeFloatScaled(Le32(Data + 0x45u), 100, &cctCenti) || cctCenti < 0)
                        cctCenti = 0;
                    if (cctCenti > 1000000LL) cctCenti = 1000000LL;
                }
                WdfSpinLockAcquire(Dev->StateLock);
                Dev->Live.AlsLux_1e2 = (uint32_t)luxCenti;
                Dev->Live.AlsCct_1e2K = (uint32_t)cctCenti;
                Dev->Live.AlsSamples++;
                Dev->Live.ServicesValid |= AOP_SVC_BIT_ALS;
                Dev->InAls.SensorState = AOP_SEL_STATE_READY;
                Dev->InAls.SensorEvent = AOP_SEL_EVENT_DATA_UPD;
                Dev->InAls.IlluminanceCentiLux = (uint32_t)luxCenti;
                Dev->InAls.ColorTempCentiK = (uint32_t)cctCenti;
                Dev->FeatAls.SensorStatus = AOP_SEL_STATE_READY;
                WdfSpinLockRelease(Dev->StateLock);
            }
        }
    }
}

static void AopDrainAfkRx(PAOP_DEVICE_CONTEXT Dev, uint8_t Ep)
{
    AOP_AFK_EP *st;
    PUCHAR ringHdr, base;
    uint32_t rptr, wptr, budget;

    if (Ep < AOP_AFK_EP_FIRST || Ep >= AOP_AFK_EP_FIRST + AOP_AFK_EP_COUNT)
        return;
    st = &Dev->Afk[Ep - AOP_AFK_EP_FIRST];
    if (!st->HasRx || !st->BufVa || st->RxBufSz < 32u || st->RxBlk == 0u)
        return;

    ringHdr = st->BufVa + st->RxOff;
    base = ringHdr + 3u * st->RxBlk;
    __dmb(_ARM64_BARRIER_ISHLD);
    rptr = *(volatile uint32_t *)(ringHdr + st->RxBlk);
    wptr = *(volatile uint32_t *)(ringHdr + 2u * st->RxBlk);

    budget = 128u;
    while (rptr != wptr && budget > 0u) {
        uint32_t magic, size, chan, entry, nextPtr;
        const uint8_t *payload;
        budget--;

        if (rptr + 16u > st->RxBufSz)
            break;
        magic = Le32(base + rptr);
        size  = Le32(base + rptr + 4u);
        chan  = Le32(base + rptr + 8u);
        if (magic != AOP_QE_MAGIC1 && magic != AOP_QE_MAGIC2)
            break;
        entry = (rptr + 16u + size > st->RxBufSz) ? 0u : rptr;
        if (entry + 16u + size > st->RxBufSz)
            break;

        payload = base + entry + 16u;
        nextPtr = (entry + 16u + size + st->RxBlk - 1u) & ~(st->RxBlk - 1u);
        if (nextPtr >= st->RxBufSz)
            nextPtr = 0u;

        if (size >= AOP_EPIC_HDR_LEN) {
            uint8_t cat = payload[21];
            uint16_t sub = Le16(payload + 22u);
            const uint8_t *data = payload + AOP_EPIC_HDR_LEN;
            uint32_t dataLen = size - AOP_EPIC_HDR_LEN;

            if (cat == AOP_EPIC_CAT_REPORT && sub == AOP_EPIC_SUB_STD_SVC && dataLen >= 44u) {
                uint32_t sc = Le32(data + 32u);
                if (!AopFindServiceByEpChan(Dev, Ep, sc) && Dev->ServiceCount < AOP_MAX_SERVICES) {
                    AOP_SERVICE_ENTRY *se = &Dev->Services[Dev->ServiceCount++];
                    uint32_t k;
                    se->Used = TRUE;
                    se->Ep = Ep;
                    se->Chan = sc;
                    for (k = 0; k < 31u && data[k] != 0u; k++)
                        se->Name[k] = (char)data[k];
                    se->Name[k] = '\0';
                    Dev->Live.TotalServices = Dev->ServiceCount;
                    if (AopAsciiEq(se->Name, "las"))             Dev->Live.ServicesFound |= AOP_SVC_BIT_LAS;
                    else if (AopAsciiEq(se->Name, "accel"))      Dev->Live.ServicesFound |= AOP_SVC_BIT_ACCEL;
                    else if (AopAsciiEq(se->Name, "gyro"))       Dev->Live.ServicesFound |= AOP_SVC_BIT_GYRO;
                    else if (AopAsciiEq(se->Name, "devmotion6")) Dev->Live.ServicesFound |= AOP_SVC_BIT_DEVMOTION6;
                    else if (AopAsciiEq(se->Name, "als"))        Dev->Live.ServicesFound |= AOP_SVC_BIT_ALS;
                    else if (AopAsciiEq(se->Name, "als-temp"))   Dev->Live.ServicesFound |= AOP_SVC_BIT_ALS_TEMP;
                }
            } else if (cat == AOP_EPIC_CAT_REPORT &&
                       (sub == AOP_EPIC_SUB_FAKEHID || sub == AOP_EPIC_SUB_ACCEL || sub == AOP_EPIC_SUB_GYRO)) {
                const AOP_SERVICE_ENTRY *se = AopFindServiceByEpChan(Dev, Ep, chan);
                if (se)
                    AopHandleSensorReport(Dev, se->Name, data, dataLen);
            } else if (cat == AOP_EPIC_CAT_REPLY) {
                Dev->ReplyReceived = TRUE;
                Dev->ReplyEp = Ep;
                Dev->ReplyChan = chan;
                Dev->ReplySub = sub;
                Dev->ReplyRc = (dataLen >= 4u) ? Le32(data) : 0xFFFFFFFFu;
                Dev->ReplyExtraLen = (dataLen > 4u) ? (dataLen - 4u) : 0u;
                if (Dev->ReplyExtraLen > sizeof(Dev->ReplyExtra))
                    Dev->ReplyExtraLen = sizeof(Dev->ReplyExtra);
                if (Dev->ReplyExtraLen > 0u)
                    RtlCopyMemory(Dev->ReplyExtra, data + 4u, Dev->ReplyExtraLen);
            }
        }

        rptr = nextPtr;
        __dsb(_ARM64_BARRIER_SY);
        *(volatile uint32_t *)(ringHdr + st->RxBlk) = rptr;
        __dsb(_ARM64_BARRIER_SY);
        wptr = *(volatile uint32_t *)(ringHdr + 2u * st->RxBlk);
    }
}

static void AopPollDevMotionFastpath(PAOP_DEVICE_CONTEXT Dev)
{
    PUCHAR base;
    uint32_t slot, slot2, len;
    uint64_t ts;
    uint8_t copy[112];

    if (!Dev->DmOpened || !Dev->DmRing.Va || Dev->DmStride == 0u)
        return;

    base = Dev->DmRing.Va;
    slot = *(volatile uint32_t *)base;
    if (slot != 64u && slot != 64u + Dev->DmStride)
        return;
    __dmb(_ARM64_BARRIER_ISHLD);

    ts = *(volatile uint64_t *)(base + slot);
    len = *(volatile uint32_t *)(base + slot + 8u);
    if (ts == 0ULL || ts == Dev->DmLastTs || len < 28u || len > sizeof(copy) ||
        slot + 12u + len > Dev->DmRing.Size)
        return;

    RtlCopyMemory(copy, base + slot + 12u, len);
    __dmb(_ARM64_BARRIER_ISHLD);
    slot2 = *(volatile uint32_t *)base;
    if (slot2 != slot)
        return;

    Dev->DmLastTs = ts;
    AopUpdateQuaternion(Dev, copy, len);
}

static void AopHandleSetupMsg(PAOP_DEVICE_CONTEXT Dev, uint8_t Ep, uint64_t Word)
{
    if (Ep == 0u) {
        uint8_t ty = (uint8_t)((Word >> 52) & 0xFFu);
        if (ty == 1u) {
            AopSetupSend(Dev, 0u, (2ULL << 52) | 0xC000CULL);
        } else if (ty == 8u) {
            uint8_t base = (uint8_t)(((Word >> 32) & 7u) * 32u);
            uint8_t b;
            AopSetupSend(Dev, 0u, Word);
            for (b = 0; b < 32u; b++) {
                if ((Word & (1ULL << b)) != 0ULL) {
                    uint8_t e = (uint8_t)(base + b);
                    if (e != 0u && Dev->SetupExpectedCount < 16u) {
                        BOOLEAN dup = FALSE;
                        uint32_t k;
                        for (k = 0; k < Dev->SetupExpectedCount; k++)
                            if (Dev->SetupExpected[k] == e) dup = TRUE;
                        if (!dup)
                            Dev->SetupExpected[Dev->SetupExpectedCount++] = e;
                    }
                }
            }
            if ((Word & (1ULL << 51)) != 0ULL)
                Dev->SetupMapDone = TRUE;
        } else if (ty == 3u) {
            AopSetupSend(Dev, 0u, 4ULL << 52);
        } else if (ty == 0xBu) {
            if ((Word & 0xFFFFu) == 0x20u)
                Dev->SetupApReady = TRUE;
        }
    } else if ((Word >> 56) == 0x12u) {
        uint32_t req = (uint32_t)(Word & 0xFFFFFFFFu);
        uint32_t rxPages = (req * 16u + AOP_PAGE_SIZE - 1u) / AOP_PAGE_SIZE;
        uint64_t txIova, rxIova;
        uint32_t k;

        if (Dev->SetupNextPage + 1u + rxPages > 13u)
            return;
        txIova = Dev->SetupArena.Iova + (uint64_t)Dev->SetupNextPage * AOP_PAGE_SIZE;
        rxIova = txIova + AOP_PAGE_SIZE;
        Dev->SetupNextPage += 1u + rxPages;

        AopSetupSend(Dev, Ep, 0x12ULL << 56);
        AopSetupSend(Dev, Ep, (5ULL << 60) | (1ULL << 54) | (1ULL << 48) | (txIova >> 4));
        AopSetupSend(Dev, Ep, (5ULL << 60) | ((uint64_t)rxPages << 48) | (rxIova >> 4));
        for (k = 0; k < Dev->SetupExpectedCount; k++) {
            if (Dev->SetupExpected[k] == Ep)
                Dev->SetupReadyMask |= (1u << k);
        }
    }
}

static void AopHandleMboxMsg(PAOP_DEVICE_CONTEXT Dev, uint8_t Ep, uint64_t Msg)
{
    if (Ep == 0u) {
        uint8_t ty = (uint8_t)((Msg >> 52) & 0xFFu);
        if (ty == 1u) {
            uint16_t maxv = (uint16_t)((Msg >> 16) & 0xFFFFu);
            uint16_t v = (maxv < 12u) ? maxv : 12u;
            AopMboxSend(Dev, 0u, (2ULL << 52) | ((uint64_t)v << 16) | v);
        } else if (ty == 8u) {
            uint32_t baseIdx = (uint32_t)((Msg >> 32) & 7u);
            BOOLEAN isLast = ((Msg & (1ULL << 51)) != 0ULL);
            if (baseIdx < 2u)
                Dev->RtkEpBitmap |= ((Msg & 0xFFFFFFFFULL) << (baseIdx * 32u));
            AopMboxSend(Dev, 0u, (8ULL << 52) | ((uint64_t)baseIdx << 32) |
                                 (isLast ? (1ULL << 51) : 1ULL));
            if (isLast) {
                static const uint8_t sysEps[] = { 1u, 2u, 3u, 4u, 8u, 10u };
                uint32_t k;
                for (k = 0; k < sizeof(sysEps); k++) {
                    if ((Dev->RtkEpBitmap & (1ULL << sysEps[k])) != 0ULL)
                        AopMboxSend(Dev, 0u, (5ULL << 52) | ((uint64_t)sysEps[k] << 32) | 2ULL);
                }
            }
        } else if (ty == 7u) {
            if ((Msg & 0xFFu) == 0x20u)
                AopMboxSend(Dev, 0u, (0xBULL << 52) | 0x20ULL);
        } else if (ty == 0xBu) {
            if ((Msg & 0xFFu) == 0x20u)
                Dev->RtkApReady = TRUE;
        }
    } else if (Ep == 8u) {
        uint8_t ty = (uint8_t)((Msg >> 56) & 0xFFu);
        if (ty == 1u) {
            uint64_t sz = (Msg >> 36) & 0xFFFFFULL;
            uint64_t iova = (Msg & 0xFFFFFFFFFULL) << 12;
            if (iova == 0ULL) {
                AOP_DMA_ALLOC buf;
                if (NT_SUCCESS(AopDartMapBuf(Dev, &Dev->Dart0, (size_t)(sz > AOP_PAGE_SIZE ? sz : AOP_PAGE_SIZE), &buf)))
                    AopMboxSend(Dev, 8u, (1ULL << 56) | (sz << 36) | (buf.Iova >> 12));
            } else {
                AopMboxSend(Dev, 8u, Msg);
            }
        } else if (ty == 2u) {
            AopMboxSend(Dev, 8u, Msg);
        }
    } else if (Ep >= 1u && Ep <= 4u) {
        uint8_t ty = (uint8_t)((Msg >> 52) & 0xFFu);
        if (ty == 1u) {
            if ((Msg & ((1ULL << 44) - 1ULL)) == 0ULL) {
                size_t sz = (size_t)(((Msg >> 44) & 0xFFu) << 12);
                AOP_DMA_ALLOC buf;
                if (NT_SUCCESS(AopDartMapBuf(Dev, &Dev->Dart0, sz > AOP_PAGE_SIZE ? sz : AOP_PAGE_SIZE, &buf)))
                    AopMboxSend(Dev, Ep, (1ULL << 52) | (((uint64_t)(sz >> 12)) << 44) | buf.Iova);
            } else {
                AopMboxSend(Dev, Ep, Msg);
            }
        } else if (Ep == 4u && (ty == 0x8u || ty == 0xCu)) {
            AopMboxSend(Dev, Ep, Msg);
        } else if (Ep == 2u && ty == 5u) {
            AopMboxSend(Dev, Ep, Msg);
        }
    } else if (Ep >= AOP_AFK_EP_FIRST && Ep < AOP_AFK_EP_FIRST + AOP_AFK_EP_COUNT) {
        uint16_t opc = (uint16_t)(Msg >> 48);
        AOP_AFK_EP *st = &Dev->Afk[Ep - AOP_AFK_EP_FIRST];
        if (opc == 0x80u) {
            AopMboxSend(Dev, Ep, 0xA0ULL << 48);
        } else if (opc == 0x89u) {
            size_t sz = (size_t)(((Msg >> 16) & 0xFFFFu) * 0x40u);
            AOP_DMA_ALLOC buf;
            if (NT_SUCCESS(AopDartMapBuf(Dev, &Dev->Dart0, sz, &buf))) {
                st->BufIova = buf.Iova;
                st->BufVa = buf.Va;
                st->BufSize = buf.Size;
                AopMboxSend(Dev, Ep, (0xA1ULL << 48) | buf.Iova);
            }
        } else if (opc == 0x8Au || opc == 0x8Bu) {
            uint32_t sz = (uint32_t)(((Msg >> 16) & 0xFFFFu) * 0x40u);
            uint32_t off = (uint32_t)(((Msg >> 32) & 0xFFFFu) * 0x40u);
            if (st->BufVa && off + 4u <= st->BufSize) {
                uint32_t bufsz = *(volatile uint32_t *)(st->BufVa + off);
                uint32_t blk = (sz > bufsz) ? ((sz - bufsz) / 3u) : 0u;
                if (opc == 0x8Au) {
                    st->TxOff = off; st->TxBlk = blk; st->TxBufSz = bufsz; st->HasTx = TRUE;
                } else {
                    st->RxOff = off; st->RxBlk = blk; st->RxBufSz = bufsz; st->HasRx = TRUE;
                }
                if (st->HasTx && st->HasRx && !st->Started) {
                    st->Started = TRUE;
                    AopMboxSend(Dev, Ep, 0xA3ULL << 48);
                }
            }
        } else if (opc == 0x85u) {
            AopDrainAfkRx(Dev, Ep);
        }
    }
}

static void AopPumpOnce(PAOP_DEVICE_CONTEXT Dev)
{
    uint8_t ep;
    uint64_t msg;
    uint32_t lim = 64u;

    if (Dev->HasSetupPort) {
        while (lim-- > 0u && AopSetupRecv(Dev, &ep, &msg))
            AopHandleSetupMsg(Dev, ep, msg);
    }

    lim = 128u;
    while (lim-- > 0u && AopMboxRecv(Dev, &ep, &msg))
        AopHandleMboxMsg(Dev, ep, msg);
}

static void AopBrokerClose(PAOP_DEVICE_CONTEXT Dev)
{
    if (Dev->BrokerHandle != NULL) {
        (void)ZwClose(Dev->BrokerHandle);
        Dev->BrokerHandle = NULL;
    }
    Dev->BrokerOpen = FALSE;
}

static NTSTATUS AopBrokerOpenByName(PAOP_DEVICE_CONTEXT Dev, PCUNICODE_STRING DeviceName)
{
    OBJECT_ATTRIBUTES oa;
    IO_STATUS_BLOCK iosb;
    NTSTATUS status;

    InitializeObjectAttributes(&oa, (PUNICODE_STRING)DeviceName,
                               OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, NULL, NULL);
    RtlZeroMemory(&iosb, sizeof(iosb));

    status = ZwCreateFile(&Dev->BrokerHandle,
                          FILE_READ_DATA | FILE_WRITE_DATA | SYNCHRONIZE,
                          &oa, &iosb, NULL, FILE_ATTRIBUTE_NORMAL,
                          FILE_SHARE_READ | FILE_SHARE_WRITE, FILE_OPEN,
                          FILE_SYNCHRONOUS_IO_NONALERT, NULL, 0);
    if (!NT_SUCCESS(status)) {
        Dev->BrokerHandle = NULL;
        return status;
    }
    Dev->BrokerOpen = TRUE;
    return STATUS_SUCCESS;
}

static NTSTATUS AopBrokerOpen(PAOP_DEVICE_CONTEXT Dev)
{
    DECLARE_CONST_UNICODE_STRING(devName, NTASI_AOP_BROKER_DEVICE_NAME);
    PZZWSTR ifaceList = NULL;
    NTSTATUS status;

    if (Dev->BrokerOpen)
        return STATUS_SUCCESS;

    /* Prefer the non-power-managed control device (\Device\AppleAopBroker) so
     * D0Exit/removal never blocks on AppleAopAudio's power-managed queue. */
    status = AopBrokerOpenByName(Dev, &devName);
    if (NT_SUCCESS(status))
        return STATUS_SUCCESS;

    /* Fallback for legacy AOP audio drivers (e.g. J516c) that only publish
     * GUID_DEVINTERFACE_APPLE_AOP_AUDIO without the separate control device. */
    status = IoGetDeviceInterfaces(&GUID_DEVINTERFACE_APPLE_AOP_AUDIO, NULL, 0u, &ifaceList);
    if (NT_SUCCESS(status) && ifaceList != NULL && ifaceList[0] != L'\0') {
        UNICODE_STRING ifaceName;
        RtlInitUnicodeString(&ifaceName, ifaceList);
        status = AopBrokerOpenByName(Dev, &ifaceName);
        ExFreePool(ifaceList);
        if (NT_SUCCESS(status))
            return STATUS_SUCCESS;
    } else if (ifaceList != NULL) {
        ExFreePool(ifaceList);
    }

    Dev->Live.LastError = (uint32_t)status;
    return status;
}

static BOOLEAN AopBrokerGetInfo(PAOP_DEVICE_CONTEXT Dev, PNTASI_AOP_SENSOR_BROKER_INFO OutInfo)
{
    IO_STATUS_BLOCK iosb;
    NTSTATUS st;

    if (!Dev->BrokerOpen || OutInfo == NULL)
        return FALSE;

    RtlZeroMemory(OutInfo, sizeof(*OutInfo));
    RtlZeroMemory(&iosb, sizeof(iosb));
    st = ZwDeviceIoControlFile(Dev->BrokerHandle, NULL, NULL, NULL, &iosb,
                               IOCTL_NTASI_AOP_SENSOR_GET_INFO,
                               NULL, 0u, OutInfo, (ULONG)sizeof(*OutInfo));
    if (!NT_SUCCESS(st) || st == STATUS_PENDING) {
        Dev->Live.LastError = (uint32_t)st;
        return FALSE;
    }
    return (OutInfo->Version == NTASI_AOP_SENSOR_BROKER_VERSION) ? TRUE : FALSE;
}

static BOOLEAN AopBrokerEpicCall(
    PAOP_DEVICE_CONTEXT Dev,
    uint8_t Ep,
    uint32_t Chan,
    uint16_t Subtype,
    const uint8_t *Body,
    uint32_t BodyLen,
    uint32_t RetLen)
{
    IO_STATUS_BLOCK iosb;
    NTSTATUS st;

    if (!Dev->BrokerOpen || BodyLen > NTASI_AOP_BROKER_EPIC_BODY_MAX)
        return FALSE;

    RtlZeroMemory(&Dev->BrokerEpicReq, sizeof(Dev->BrokerEpicReq));
    RtlZeroMemory(&Dev->BrokerEpicResp, sizeof(Dev->BrokerEpicResp));
    RtlZeroMemory(&iosb, sizeof(iosb));

    Dev->BrokerEpicReq.Ep = Ep;
    Dev->BrokerEpicReq.Subtype = Subtype;
    Dev->BrokerEpicReq.Chan = Chan;
    Dev->BrokerEpicReq.RetLen = RetLen;
    Dev->BrokerEpicReq.BodyLen = BodyLen;
    if (BodyLen > 0u && Body != NULL)
        RtlCopyMemory(Dev->BrokerEpicReq.Body, Body, BodyLen);

    st = ZwDeviceIoControlFile(Dev->BrokerHandle, NULL, NULL, NULL, &iosb,
                               IOCTL_NTASI_AOP_SENSOR_EPIC_CALL,
                               &Dev->BrokerEpicReq, (ULONG)sizeof(Dev->BrokerEpicReq),
                               &Dev->BrokerEpicResp, (ULONG)sizeof(Dev->BrokerEpicResp));
    if (!NT_SUCCESS(st) || st == STATUS_PENDING)
        return FALSE;

    Dev->ReplyReceived = TRUE;
    Dev->ReplyEp = Ep;
    Dev->ReplyChan = Chan;
    Dev->ReplySub = Subtype;
    Dev->ReplyRc = Dev->BrokerEpicResp.Retcode;
    Dev->ReplyExtraLen = Dev->BrokerEpicResp.ExtraLen;
    if (Dev->ReplyExtraLen > sizeof(Dev->ReplyExtra))
        Dev->ReplyExtraLen = (uint32_t)sizeof(Dev->ReplyExtra);
    if (Dev->ReplyExtraLen > 0u)
        RtlCopyMemory(Dev->ReplyExtra, Dev->BrokerEpicResp.Extra, Dev->ReplyExtraLen);
    return TRUE;
}

/* FALSE once the broker stopped answering: its device went away or lost power. */
static BOOLEAN AopPollBroker(PAOP_DEVICE_CONTEXT Dev)
{
    IO_STATUS_BLOCK iosb;
    NTSTATUS st;
    ULONG i;

    if (!Dev->BrokerOpen)
        return FALSE;

    RtlZeroMemory(&Dev->BrokerPollOut, sizeof(Dev->BrokerPollOut));
    RtlZeroMemory(&iosb, sizeof(iosb));
    st = ZwDeviceIoControlFile(Dev->BrokerHandle, NULL, NULL, NULL, &iosb,
                               IOCTL_NTASI_AOP_SENSOR_POLL_REPORTS,
                               NULL, 0u, &Dev->BrokerPollOut, (ULONG)sizeof(Dev->BrokerPollOut));
    if (!NT_SUCCESS(st) || st == STATUS_PENDING)
        return FALSE;

    for (i = 0u; i < Dev->BrokerPollOut.ReportCount && i < NTASI_AOP_BROKER_MAX_REPORTS; i++) {
        const NTASI_AOP_SENSOR_REPORT_ENTRY *rep = &Dev->BrokerPollOut.Reports[i];
        const AOP_SERVICE_ENTRY *se = AopFindServiceByEpChan(Dev, rep->Ep, rep->Chan);
        if (se != NULL)
            AopHandleSensorReport(Dev, se->Name, rep->Data, rep->Len);
    }

    if (Dev->BrokerPollOut.DmValid != 0u &&
        Dev->BrokerPollOut.DmTimestamp != 0ULL &&
        Dev->BrokerPollOut.DmTimestamp != Dev->DmLastTs &&
        Dev->BrokerPollOut.DmLen >= 28u &&
        Dev->BrokerPollOut.DmLen <= NTASI_AOP_BROKER_DM_MAX_BYTES) {
        Dev->DmLastTs = Dev->BrokerPollOut.DmTimestamp;
        AopUpdateQuaternion(Dev, Dev->BrokerPollOut.DmData, Dev->BrokerPollOut.DmLen);
    }
    return TRUE;
}

static BOOLEAN AopSendEpicV4Sync(
    PAOP_DEVICE_CONTEXT Dev,
    uint8_t Ep,
    uint32_t Chan,
    uint16_t Subtype,
    const uint8_t *Body,
    uint32_t BodyLen,
    uint32_t RetLen,
    uint32_t TimeoutMs)
{
    AOP_AFK_EP *st;
    PUCHAR ringHdr, base;
    uint32_t wptr, totalPayload, entry, nextPtr, waited;
    uint8_t qeh[16];
    uint8_t ehdr[AOP_EPIC_HDR_LEN];

    if (Dev->UseAopBroker) {
        (void)TimeoutMs;
        return AopBrokerEpicCall(Dev, Ep, Chan, Subtype, Body, BodyLen, RetLen);
    }

    if (Ep < AOP_AFK_EP_FIRST || Ep >= AOP_AFK_EP_FIRST + AOP_AFK_EP_COUNT)
        return FALSE;
    st = &Dev->Afk[Ep - AOP_AFK_EP_FIRST];
    if (!st->HasTx || !st->BufVa || st->TxBufSz < 64u || st->TxBlk == 0u)
        return FALSE;

    totalPayload = AOP_EPIC_HDR_LEN + BodyLen;
    if (16u + totalPayload > st->TxBufSz)
        return FALSE;

    ringHdr = st->BufVa + st->TxOff;
    base = ringHdr + 3u * st->TxBlk;
    wptr = *(volatile uint32_t *)(ringHdr + 2u * st->TxBlk);

    RtlZeroMemory(ehdr, sizeof(ehdr));
    ehdr[0] = 2u; /* version */
    PutLe16(ehdr + 1u, st->Seq++);
    PutLe32(ehdr + 16u, BodyLen);
    ehdr[21] = AOP_EPIC_CAT_NOTIFY;
    PutLe16(ehdr + 22u, Subtype);
    if (Dev->EpicV4) {
        ehdr[20] = 4u; /* EPIC v4 (T8142) */
        PutLe16(ehdr + 32u, 1u); /* tag */
        PutLe32(ehdr + 36u, RetLen);
    } else {
        ehdr[20] = 2u; /* EPIC v2 (T6031) */
        PutLe16(ehdr + 24u, 1u); /* tag */
        PutLe32(ehdr + 36u, 0u);
    }

    PutLe32(qeh + 0u, AOP_QE_MAGIC1);
    PutLe32(qeh + 4u, totalPayload);
    PutLe32(qeh + 8u, Chan);
    PutLe32(qeh + 12u, 0u);

    entry = wptr;
    if (entry + 16u + totalPayload > st->TxBufSz) {
        RtlCopyMemory(base + wptr, qeh, 16u);
        entry = 0u;
    }
    RtlCopyMemory(base + entry, qeh, 16u);
    RtlCopyMemory(base + entry + 16u, ehdr, AOP_EPIC_HDR_LEN);
    if (BodyLen > 0u)
        RtlCopyMemory(base + entry + 16u + AOP_EPIC_HDR_LEN, Body, BodyLen);

    nextPtr = (entry + 16u + totalPayload + st->TxBlk - 1u) & ~(st->TxBlk - 1u);
    if (nextPtr >= st->TxBufSz)
        nextPtr = 0u;

    Dev->ReplyReceived = FALSE;
    __dsb(_ARM64_BARRIER_SY);
    *(volatile uint32_t *)(ringHdr + 2u * st->TxBlk) = nextPtr;
    __dsb(_ARM64_BARRIER_SY);
    AopMboxSend(Dev, Ep, (0xA2ULL << 48) | nextPtr);

    for (waited = 0; waited < TimeoutMs; waited += 2u) {
        AopPumpOnce(Dev);
        if (Dev->ReplyReceived && Dev->ReplyEp == Ep && Dev->ReplyChan == Chan)
            return TRUE;
        AopSleepMs(2u);
    }
    return FALSE;
}

static BOOLEAN AopSetPropU32(PAOP_DEVICE_CONTEXT Dev, const AOP_SERVICE_ENTRY *Se, uint32_t Prop, uint32_t Val)
{
    uint8_t body[12];
    PutLe32(body + 0u, 0u);
    PutLe32(body + 4u, Prop);
    PutLe32(body + 8u, Val);
    return AopSendEpicV4Sync(Dev, Se->Ep, Se->Chan, AOP_EPIC_SUB_SET_PROP, body, sizeof(body), 0u, 250u);
}

static BOOLEAN AopSetPropBlob(PAOP_DEVICE_CONTEXT Dev, const AOP_SERVICE_ENTRY *Se, uint32_t Prop,
                              const uint8_t *Blob, uint32_t BlobLen)
{
    uint8_t body[8 + 256];
    if (BlobLen > 256u)
        return FALSE;
    PutLe32(body + 0u, 0u);
    PutLe32(body + 4u, Prop);
    if (BlobLen > 0u)
        RtlCopyMemory(body + 8u, Blob, BlobLen);
    return AopSendEpicV4Sync(Dev, Se->Ep, Se->Chan, AOP_EPIC_SUB_SET_PROP, body, 8u + BlobLen, 0u, 250u);
}

static BOOLEAN AopGetProp(PAOP_DEVICE_CONTEXT Dev, const AOP_SERVICE_ENTRY *Se, uint32_t Prop, uint32_t RetLen)
{
    uint8_t body[8];
    PutLe32(body + 0u, 0u);
    PutLe32(body + 4u, Prop);
    return AopSendEpicV4Sync(Dev, Se->Ep, Se->Chan, AOP_EPIC_SUB_GET_PROP, body, sizeof(body), RetLen, 250u);
}

/* ----------------------------------------------------- Boot + Poll Thread */

static BOOLEAN AopAllSetupSvcReady(PAOP_DEVICE_CONTEXT Dev)
{
    uint32_t k;
    if (!Dev->SetupApReady || !Dev->SetupMapDone)
        return FALSE;
    for (k = 0; k < Dev->SetupExpectedCount; k++) {
        if (Dev->SetupExpected[k] >= 0x20u && ((Dev->SetupReadyMask & (1u << k)) == 0u))
            return FALSE;
    }
    return TRUE;
}

static void AopConfigureAllSensors(PAOP_DEVICE_CONTEXT Dev)
{
    const AOP_SERVICE_ENTRY *se;

    /* Configure Accelerometer (ADT props 75/76/77 + optional cal_state 61=2 + 20 Hz) */
    se = AopFindServiceByName(Dev, "accel");
    if (se && Dev->AccelCal[0].Valid && Dev->AccelCal[1].Valid && Dev->AccelCal[2].Valid) {
        (void)AopSetPropBlob(Dev, se, 75u, Dev->AccelCal[0].Data, Dev->AccelCal[0].Len);
        (void)AopSetPropBlob(Dev, se, 76u, Dev->AccelCal[1].Data, Dev->AccelCal[1].Len);
        (void)AopSetPropBlob(Dev, se, 77u, Dev->AccelCal[2].Data, Dev->AccelCal[2].Len);
        if (Dev->EpicV4)
            (void)AopSetPropU32(Dev, se, 61u, 2u);
        (void)AopSetPropU32(Dev, se, 0u, 50000u);
    }

    /* Configure Gyrometer (ADT props 75/76/77 + optional cal_state 61=2 + 20 Hz) */
    se = AopFindServiceByName(Dev, "gyro");
    if (se && Dev->GyroCal[0].Valid && Dev->GyroCal[1].Valid && Dev->GyroCal[2].Valid) {
        (void)AopSetPropBlob(Dev, se, 75u, Dev->GyroCal[0].Data, Dev->GyroCal[0].Len);
        (void)AopSetPropBlob(Dev, se, 76u, Dev->GyroCal[1].Data, Dev->GyroCal[1].Len);
        (void)AopSetPropBlob(Dev, se, 77u, Dev->GyroCal[2].Data, Dev->GyroCal[2].Len);
        if (Dev->EpicV4)
            (void)AopSetPropU32(Dev, se, 61u, 2u);
        (void)AopSetPropU32(Dev, se, 0u, 50000u);
    }

    /* Configure AOP Board Temperature (als-temp: cal_state 61=1 + 1 Hz) */
    se = AopFindServiceByName(Dev, "als-temp");
    if (se) {
        (void)AopSetPropU32(Dev, se, 61u, 1u);
        (void)AopSetPropU32(Dev, se, 0u, 1000000u);
    }

    /* Configure Device Orientation Fusion (devmotion6 fastpath ring + 20 Hz) */
    se = AopFindServiceByName(Dev, "devmotion6");
    if (se && Dev->DmRing.Iova != 0ULL && Dev->DmRing.Size >= AOP_PAGE_SIZE) {
        if (AopGetProp(Dev, se, 81u, 8u) && Dev->ReplyRc == 0u && Dev->ReplyExtraLen >= 4u) {
            uint32_t plen = Le32(Dev->ReplyExtra);
            if (plen >= 5u && plen <= 108u) {
                uint8_t openBody[4 + 84];
                Dev->DmPayloadLen = plen;
                Dev->DmStride = (plen + 75u) & ~63u;
                (void)AopSetPropU32(Dev, se, 61u, 1u);
                RtlZeroMemory(openBody, sizeof(openBody));
                PutLe64(openBody + 4u, Dev->DmClientId + 1ULL);
                PutLe64(openBody + 16u, Dev->DmRing.Iova);
                PutLe32(openBody + 24u, (uint32_t)Dev->DmRing.Size);
                PutLe32(openBody + 28u, plen);
                if (AopSendEpicV4Sync(Dev, se->Ep, se->Chan, AOP_EPIC_SUB_CLIENT_OPEN,
                                      openBody, sizeof(openBody), 0u, 250u) && Dev->ReplyRc == 0u) {
                    Dev->DmOpened = TRUE;
                    Dev->DmClientId++;
                }
                /* Refused with the last client still open: that one goes on. */
                if (Dev->DmOpened)
                    (void)AopSetPropU32(Dev, se, 0u, 50000u);
            }
        }
    }

    /* Configure Ambient Light Sensor (als: identify model + optional calibration + 5 Hz) */
    se = AopFindServiceByName(Dev, "als");
    if (se) {
        if (AopGetProp(Dev, se, 0xFu, 16u) && Dev->ReplyRc == 0u && Dev->ReplyExtraLen > 0u) {
            uint32_t n = Dev->ReplyExtraLen < 15u ? Dev->ReplyExtraLen : 15u;
            RtlZeroMemory(Dev->Live.AlsModel, sizeof(Dev->Live.AlsModel));
            RtlCopyMemory(Dev->Live.AlsModel, Dev->ReplyExtra, n);
            if (AopAsciiEq(Dev->Live.AlsModel, "Redbird"))        Dev->Live.AlsModelId = 1u;
            else if (AopAsciiEq(Dev->Live.AlsModel, "CT817"))     Dev->Live.AlsModelId = 2u;
            else if (AopAsciiEq(Dev->Live.AlsModel, "FireFish2")) Dev->Live.AlsModelId = 3u;
        }
        if (Dev->Live.AlsModelId == 2u) {
            (void)AopSetPropU32(Dev, se, 0xE1u, 6u);
            (void)AopSetPropU32(Dev, se, 0x16u, 1u);
            (void)AopSetPropU32(Dev, se, 0x5Cu, 0u);
        } else if (Dev->AlsCalValid) {
            (void)AopSetPropBlob(Dev, se, 0x0Bu, Dev->AlsCalData, Dev->AlsCalLen);
        }
        (void)AopSetPropU32(Dev, se, 0u, 200000u);
    }
}

/* Stop the periodic reports: a zero interval ends a service's reports, and the
 * fusion engine stops writing its ring once its client is closed. The hinge
 * service reports on movement only. AopConfigureAllSensors starts all again. */
static void AopQuietSensors(PAOP_DEVICE_CONTEXT Dev)
{
    static const char *const names[] = { "als", "als-temp", "accel", "gyro" };
    const AOP_SERVICE_ENTRY *se;
    uint32_t i;

    for (i = 0u; i < RTL_NUMBER_OF(names); i++) {
        se = AopFindServiceByName(Dev, names[i]);
        if (se)
            (void)AopSetPropU32(Dev, se, 0u, 0u);
    }

    se = AopFindServiceByName(Dev, "devmotion6");
    if (se && Dev->DmOpened) {
        uint8_t closeBody[12];
        (void)AopSetPropU32(Dev, se, 0u, 0u);
        PutLe32(closeBody + 0u, 0u);
        PutLe64(closeBody + 4u, Dev->DmClientId);
        if (AopSendEpicV4Sync(Dev, se->Ep, se->Chan, AOP_EPIC_SUB_CLIENT_CLOSE,
                              closeBody, sizeof(closeBody), 0u, 250u) && Dev->ReplyRc == 0u)
            Dev->DmOpened = FALSE;
    }
}

/* Wait up to Tries * 250 ms for the broker, then take over its sensor services.
 * Repeating this against an AOP that kept running sets the same properties. */
static void AopBootAndConfigureSensorsBroker(PAOP_DEVICE_CONTEXT Dev, uint32_t Tries)
{
    PNTASI_AOP_SENSOR_BROKER_INFO info;
    BOOLEAN ready = FALSE;
    uint32_t waitIter, stableTicks = 0u, lastCount = 0u, i;

    info = (PNTASI_AOP_SENSOR_BROKER_INFO)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, sizeof(*info), AOP_POOL_TAG);
    if (info == NULL) {
        Dev->Live.LastError = (uint32_t)STATUS_INSUFFICIENT_RESOURCES;
        return;
    }

    Dev->Live.BootStage = 1u;
    Dev->Live.ServicesFound = 0u;
    Dev->DmOpened = FALSE;
    WdfSpinLockAcquire(Dev->StateLock);
    Dev->Live.ServicesValid = 0u; /* stop repeating the samples from before */
    WdfSpinLockRelease(Dev->StateLock);

    for (waitIter = 0u; waitIter < Tries && !InterlockedCompareExchange(&Dev->Stopping, 0, 0); waitIter++) {
        if (!Dev->BrokerOpen)
            (void)AopBrokerOpen(Dev);
        if (Dev->BrokerOpen) {
            if (!AopBrokerGetInfo(Dev, info)) {
                AopBrokerClose(Dev); /* the next try may find a new device */
            } else if (info->Ready != 0u) {
                ready = TRUE;
                break;
            }
        }
        AopSleepMs(250u);
    }

    if (!ready) {
        if (Dev->Live.LastError == 0u)
            Dev->Live.LastError = (uint32_t)STATUS_DEVICE_NOT_READY;
        ExFreePoolWithTag(info, AOP_POOL_TAG);
        return;
    }

    /* Wait briefly for late AFK sensor endpoints to finish announcing services. */
    Dev->Live.BootStage = 3u;
    lastCount = info->ServiceCount;
    for (waitIter = 0u; waitIter < 15u && !InterlockedCompareExchange(&Dev->Stopping, 0, 0); waitIter++) {
        AopSleepMs(200u);
        if (!AopBrokerGetInfo(Dev, info) || info->Ready == 0u) {
            /* Gone again. BootStage stays below 4, so the poll thread retries. */
            ExFreePoolWithTag(info, AOP_POOL_TAG);
            return;
        }
        if (info->ServiceCount == lastCount && info->ServiceCount >= 4u) {
            stableTicks++;
            if (stableTicks >= 3u)
                break;
        } else {
            lastCount = info->ServiceCount;
            stableTicks = 0u;
        }
    }

    Dev->EpicV4 = (info->EpicSubVersion >= 4u) ? TRUE : FALSE;
    Dev->DmRing.Iova = info->DmRingDva;
    Dev->DmRing.Size = info->DmRingSize;
    Dev->ServiceCount = 0u;
    RtlZeroMemory(Dev->Services, sizeof(Dev->Services));

    for (i = 0u; i < info->ServiceCount && i < AOP_MAX_SERVICES; i++) {
        AOP_SERVICE_ENTRY *se = &Dev->Services[Dev->ServiceCount++];
        uint32_t k;
        se->Used = TRUE;
        se->Ep = info->Services[i].Ep;
        se->Chan = info->Services[i].Chan;
        for (k = 0u; k < 31u && info->Services[i].Name[k] != '\0'; k++)
            se->Name[k] = info->Services[i].Name[k];
        se->Name[k] = '\0';

        if (AopAsciiEq(se->Name, "las"))             Dev->Live.ServicesFound |= AOP_SVC_BIT_LAS;
        else if (AopAsciiEq(se->Name, "accel"))      Dev->Live.ServicesFound |= AOP_SVC_BIT_ACCEL;
        else if (AopAsciiEq(se->Name, "gyro"))       Dev->Live.ServicesFound |= AOP_SVC_BIT_GYRO;
        else if (AopAsciiEq(se->Name, "devmotion6")) Dev->Live.ServicesFound |= AOP_SVC_BIT_DEVMOTION6;
        else if (AopAsciiEq(se->Name, "als"))        Dev->Live.ServicesFound |= AOP_SVC_BIT_ALS;
        else if (AopAsciiEq(se->Name, "als-temp"))   Dev->Live.ServicesFound |= AOP_SVC_BIT_ALS_TEMP;
    }
    Dev->Live.TotalServices = Dev->ServiceCount;

    for (i = 0u; i < 3u; i++) {
        if ((info->SensorCalMask & (1u << i)) != 0u &&
            info->AccelCal[i].Len > 0u && info->AccelCal[i].Len <= AOP_MAX_CAL_BYTES) {
            Dev->AccelCal[i].Valid = TRUE;
            Dev->AccelCal[i].Len = info->AccelCal[i].Len;
            RtlCopyMemory(Dev->AccelCal[i].Data, info->AccelCal[i].Data, info->AccelCal[i].Len);
        }
        if ((info->SensorCalMask & (1u << (3u + i))) != 0u &&
            info->GyroCal[i].Len > 0u && info->GyroCal[i].Len <= AOP_MAX_CAL_BYTES) {
            Dev->GyroCal[i].Valid = TRUE;
            Dev->GyroCal[i].Len = info->GyroCal[i].Len;
            RtlCopyMemory(Dev->GyroCal[i].Data, info->GyroCal[i].Data, info->GyroCal[i].Len);
        }
    }
    if (Dev->AccelCal[0].Valid && Dev->AccelCal[1].Valid && Dev->AccelCal[2].Valid)
        Dev->Live.AdtCalLoaded |= 1u;
    if (Dev->GyroCal[0].Valid && Dev->GyroCal[1].Valid && Dev->GyroCal[2].Valid)
        Dev->Live.AdtCalLoaded |= 2u;

    if (!Dev->Resumed)
        AopLoadAlsCalFile(Dev);
    AopConfigureAllSensors(Dev);

    ExFreePoolWithTag(info, AOP_POOL_TAG);
    Dev->Live.BootStage = 4u;
    Dev->Live.LastError = 0u;
}

static void AopPublishStateRegistry(PAOP_DEVICE_CONTEXT Dev)
{
    DECLARE_CONST_UNICODE_STRING(valueName, L"AppleAopSensorsState");
    APPLE_AOP_SENSORS_STATE snap;
    WDFKEY key = NULL;
    NTSTATUS st;

    if (Dev == NULL || Dev->Device == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return;

    WdfSpinLockAcquire(Dev->StateLock);
    snap = Dev->Live;
    WdfSpinLockRelease(Dev->StateLock);

    st = WdfDeviceOpenRegistryKey(Dev->Device, PLUGPLAY_REGKEY_DEVICE, KEY_WRITE,
                                  WDF_NO_OBJECT_ATTRIBUTES, &key);
    if (!NT_SUCCESS(st))
        return;
    (void)WdfRegistryAssignValue(key, &valueName, REG_BINARY, (ULONG)sizeof(snap), &snap);
    /* After a resume nothing on the poll thread may wait for the disk: the next
     * D0 exit waits for the thread. */
    if (!Dev->Resumed && WdfRegistryWdmGetHandle(key) != NULL)
        (void)ZwFlushKey(WdfRegistryWdmGetHandle(key));
    WdfRegistryClose(key);
}

/* Drop everything set up for an AOP run. Only with the AOP halted: the buffers
 * freed here are its buffers. */
static void AopForgetFirmwareState(PAOP_DEVICE_CONTEXT Dev)
{
    uint32_t i;

    if (Dev->Dart0.L0Va && !Dev->Dart0.L0Owned)
        MmUnmapIoSpace((PVOID)Dev->Dart0.L0Va, AOP_PAGE_SIZE);
    if (Dev->Dart1.L0Va && !Dev->Dart1.L0Owned)
        MmUnmapIoSpace((PVOID)Dev->Dart1.L0Va, AOP_PAGE_SIZE);
    RtlZeroMemory(&Dev->Dart0, sizeof(Dev->Dart0));
    RtlZeroMemory(&Dev->Dart1, sizeof(Dev->Dart1));
    for (i = 0; i < Dev->DmaAllocCount; i++) {
        if (Dev->DmaAllocs[i].RawVa)
            MmFreeContiguousMemory(Dev->DmaAllocs[i].RawVa);
    }
    RtlZeroMemory(Dev->DmaAllocs, sizeof(Dev->DmaAllocs));
    Dev->DmaAllocCount = 0u;

    RtlZeroMemory(&Dev->SetupArena, sizeof(Dev->SetupArena));
    Dev->SetupNextPage = 0u;
    RtlZeroMemory(Dev->SetupExpected, sizeof(Dev->SetupExpected));
    Dev->SetupExpectedCount = 0u;
    Dev->SetupReadyMask = 0u;
    Dev->SetupMapDone = FALSE;
    Dev->SetupApReady = FALSE;
    Dev->SetupPwrSent = FALSE;

    Dev->RtkEpBitmap = 0ULL;
    Dev->RtkApReady = FALSE;
    RtlZeroMemory(Dev->Afk, sizeof(Dev->Afk));
    RtlZeroMemory(Dev->Services, sizeof(Dev->Services));
    Dev->ServiceCount = 0u;
    Dev->ReplyReceived = FALSE;

    RtlZeroMemory(&Dev->DmRing, sizeof(Dev->DmRing));
    Dev->DmPayloadLen = 0u;
    Dev->DmStride = 0u;
    Dev->DmLastTs = 0ULL;
    Dev->DmOpened = FALSE;

    Dev->FwSegCount = 0u;
    Dev->DapfWinCount = 0u;

    WdfSpinLockAcquire(Dev->StateLock);
    Dev->Live.ServicesValid = 0u;
    WdfSpinLockRelease(Dev->StateLock);
    Dev->Live.ServicesFound = 0u;
    Dev->Live.BootStage = 0u;
    Dev->Live.LastError = 0u;
}

/* The last step of a start. Taken alone after a D3 the AOP ran through: the D0
 * exit stopped the reports, or cut this step short. */
static void AopFinishSensorStart(PAOP_DEVICE_CONTEXT Dev)
{
    uint32_t t;

    /* Pump 1.2s for AFK rings + service announcements */
    for (t = 0; t < 600u && !InterlockedCompareExchange(&Dev->Stopping, 0, 0); t++) {
        AopPumpOnce(Dev);
        AopSleepMs(2u);
    }
    if (InterlockedCompareExchange(&Dev->Stopping, 0, 0))
        return;

    AopConfigureAllSensors(Dev);

    Dev->Live.BootStage = 4u;
}

static void AopBootAndConfigureSensors(PAOP_DEVICE_CONTEXT Dev)
{
    NTSTATUS st;
    uint32_t t, ep;

    if (Dev->Resumed) {
        BOOLEAN hiberExit = Dev->HibernateExit;
        Dev->HibernateExit = FALSE;
        if ((AopRd32(Dev->AscBase, AOP_ASC_CPU_CTRL) & AOP_ASC_CPU_RUN) != 0u) {
            /* D3 does not stop the AOP: the old session goes on. */
            if (Dev->Live.BootStage >= 3u)
                AopFinishSensorStart(Dev);
            else
                Dev->Live.LastError = (uint32_t)STATUS_DEVICE_BUSY;
            return;
        }
        if (!hiberExit && Dev->Live.BootStage != 0u) {
            /* Halted, but not by a reboot: its image has been used. */
            Dev->Live.BootStage = 1u;
            Dev->Live.LastError = (uint32_t)STATUS_DEVICE_NOT_READY;
            return;
        }
        AopForgetFirmwareState(Dev);
    }

    AopLoadAdtCalibration(Dev);
    if (!Dev->Resumed)
        AopLoadAlsCalFile(Dev);

    st = AopDartInitStream(Dev, &Dev->Dart0, 0u, 0x11000000000ULL);
    if (!NT_SUCCESS(st)) { Dev->Live.LastError = (uint32_t)st; return; }

    if (Dev->HasSetupPort) {
        st = AopDartInitStream(Dev, &Dev->Dart1, 1u, 0x20000000000ULL);
        if (!NT_SUCCESS(st)) { Dev->Live.LastError = (uint32_t)st; return; }

        st = AopDartMapBuf(Dev, &Dev->Dart1, 13u * AOP_PAGE_SIZE, &Dev->SetupArena);
        if (!NT_SUCCESS(st)) { Dev->Live.LastError = (uint32_t)st; return; }
    } else {
        /* T6031 (unlocked dart,t8110, no Setup Port): map preloaded AOP DRAM
         * firmware segments (__ETEXT/__EDATA/__OS_LOG) + DAPF MMIO windows
         * into Dart0 and patch SRAM bootargs before releasing CPU_RUN. */
        uint64_t ec0p = 0ULL, ed0p = 0ULL;
        uint32_t s;
        for (s = 0; s < Dev->FwSegCount; s++) {
            uint64_t phys = Dev->FwSegs[s].Phys;
            uint64_t remap = Dev->FwSegs[s].Remap;
            size_t segSz = ((size_t)Dev->FwSegs[s].Size + (AOP_PAGE_SIZE - 1u)) &
                           ~(size_t)(AOP_PAGE_SIZE - 1u);
            st = AopDartMapPhysRange(Dev, &Dev->Dart0, remap, phys, segSz);
            if (!NT_SUCCESS(st)) { Dev->Live.LastError = (uint32_t)st; return; }
            if (remap == 0x10000000000ULL)
                ec0p = remap;
            else if (remap != phys && ed0p == 0ULL)
                ed0p = remap;
        }
        for (s = 0; s < Dev->DapfWinCount; s++) {
            uint64_t pStart = Dev->DapfWins[s].Start & ~(uint64_t)(AOP_PAGE_SIZE - 1u);
            uint64_t pEnd = (Dev->DapfWins[s].End + 1ULL + (AOP_PAGE_SIZE - 1u)) &
                            ~(uint64_t)(AOP_PAGE_SIZE - 1u);
            if (pEnd > pStart && (pEnd - pStart) <= 0x1000000ULL) {
                st = AopDartMapPhysRange(Dev, &Dev->Dart0, pStart, pStart, (size_t)(pEnd - pStart));
                if (!NT_SUCCESS(st)) { Dev->Live.LastError = (uint32_t)st; return; }
            }
        }
        st = AopPatchSramBootargs(Dev, ec0p, ed0p);
        if (!NT_SUCCESS(st)) { Dev->Live.LastError = (uint32_t)st; return; }
    }

    st = AopDartMapBuf(Dev, &Dev->Dart0, AOP_PAGE_SIZE, &Dev->DmRing);
    if (!NT_SUCCESS(st)) { Dev->Live.LastError = (uint32_t)st; return; }

    if ((AopRd32(Dev->AscBase, AOP_ASC_CPU_CTRL) & AOP_ASC_CPU_RUN) != 0u) {
        Dev->Live.LastError = (uint32_t)STATUS_DEVICE_BUSY;
        return;
    }

    /* Release AOP CPU and kick RTKit INIT handshake */
    Dev->Live.BootStage = 1u;
    AopWr32(Dev->AscBase, AOP_ASC_CPU_CTRL, AopRd32(Dev->AscBase, AOP_ASC_CPU_CTRL) | AOP_ASC_CPU_RUN);
    AopMboxSend(Dev, 0u, (6ULL << 52) | 0x220ULL);

    /* Wait for RTKit AP ON (+ Setup Port buffers when present, up to 4s) */
    for (t = 0; t < 2000u && !InterlockedCompareExchange(&Dev->Stopping, 0, 0); t++) {
        AopPumpOnce(Dev);
        if (Dev->HasSetupPort) {
            if (Dev->RtkApReady && Dev->SetupMapDone && !Dev->SetupPwrSent) {
                Dev->Live.BootStage = 2u;
                AopSetupSend(Dev, 0u, (0xBULL << 52) | 0x220ULL);
                Dev->SetupPwrSent = TRUE;
            }
            if (Dev->RtkApReady && AopAllSetupSvcReady(Dev))
                break;
        } else {
            if (Dev->RtkApReady) {
                Dev->Live.BootStage = 2u;
                break;
            }
        }
        AopSleepMs(2u);
    }
    if (!Dev->RtkApReady || (Dev->HasSetupPort && !AopAllSetupSvcReady(Dev))) {
        Dev->Live.LastError = (uint32_t)STATUS_IO_TIMEOUT;
        return;
    }

    /* Start all advertised AFK endpoints (0x20..0x30) */
    Dev->Live.BootStage = 3u;
    for (ep = AOP_AFK_EP_FIRST; ep < AOP_AFK_EP_FIRST + AOP_AFK_EP_COUNT; ep++) {
        if ((Dev->RtkEpBitmap & (1ULL << ep)) != 0ULL) {
            AopMboxSend(Dev, 0u, (5ULL << 52) | ((uint64_t)ep << 32) | 2ULL);
            AopMboxSend(Dev, (uint8_t)ep, 0x80ULL << 48);
        }
    }

    AopFinishSensorStart(Dev);
}

static void AopSubmitVhfInput(PAOP_DEVICE_CONTEXT Dev, UCHAR ReportId, PVOID Buf, ULONG Len)
{
    HID_XFER_PACKET pkt;
    if (!Dev->VhfHandle || !Dev->VhfStarted)
        return;
    pkt.reportId = ReportId;
    pkt.reportBuffer = (PUCHAR)Buf;
    pkt.reportBufferLen = Len;
    (void)VhfReadReportSubmit(Dev->VhfHandle, &pkt);
}

static void AopPollThreadRoutine(_In_ PVOID StartContext)
{
    PAOP_DEVICE_CONTEXT dev = (PAOP_DEVICE_CONTEXT)StartContext;
    LARGE_INTEGER waitTimeout;
    PVOID waitEvents[2] = { &dev->StopEvent, &dev->DisplayEvent };
    BOOLEAN quiet = FALSE;
    uint32_t tick = 0;
    uint32_t idleTicks = 0;

    if (dev->UseAopBroker)
        AopBootAndConfigureSensorsBroker(dev, 120u);
    else
        AopBootAndConfigureSensors(dev);
    AopPublishStateRegistry(dev);

    waitTimeout.QuadPart = -50LL * 10000LL; /* 50 ms (20 Hz) */

    while (!InterlockedCompareExchange(&dev->Stopping, 0, 0)) {
        /* With the display off nobody reads these sensors, and every report or
         * poll would end an idle period of Modern Standby. */
        if (InterlockedCompareExchange(&dev->DisplayOff, 0, 0)) {
            if (!quiet && dev->Live.BootStage == 4u)
                AopQuietSensors(dev);
            quiet = TRUE;
            if (KeWaitForMultipleObjects(RTL_NUMBER_OF(waitEvents), waitEvents, WaitAny, Executive,
                                         KernelMode, FALSE, NULL, NULL) == STATUS_WAIT_0)
                break;
            continue;
        }
        if (quiet) {
            quiet = FALSE;
            if (dev->Live.BootStage == 4u)
                AopConfigureAllSensors(dev);
        }

        if (dev->UseAopBroker && dev->Live.BootStage != 4u && ++idleTicks >= 100u) {
            /* No broker yet: look again every 5 s. */
            idleTicks = 0u;
            AopBootAndConfigureSensorsBroker(dev, 1u);
            if (dev->Live.BootStage == 4u)
                AopPublishStateRegistry(dev);
        }
        if (dev->Live.BootStage == 4u) {
            if (dev->UseAopBroker) {
                if (!AopPollBroker(dev)) {
                    AopBrokerClose(dev);
                    AopBootAndConfigureSensorsBroker(dev, 120u);
                    idleTicks = 0u;
                    continue;
                }
            } else {
                AopPumpOnce(dev);
                AopPollDevMotionFastpath(dev);

                {
                    /* DART_T8110_ERROR signals faults via BIT(31) (ERROR_FLAG) or
                     * GENMASK(14,0) (ERROR_CODE); ignore non-fault status bits on rev 0x200. */
                    uint32_t err0 = AopRd32(dev->DartBase, AOP_DART_ERROR);
                    dev->Live.DartError0 = ((err0 & 0x80007FFFu) != 0u) ? err0 : 0u;
                }
                dev->Live.DartExc0 = (dev->DartLen > AOP_DART_V2_EXC0)
                                         ? AopRd32(dev->DartBase, AOP_DART_V2_EXC0)
                                         : 0u;
            }

            tick++;
            if (tick == 40u || tick == 100u)
                AopPublishStateRegistry(dev);
            if (dev->ExposeMotionHid && (tick % 4u) == 0u) {
                /* 200 ms cadence for motion/orientation VHF push (opt-in only) */
                AOP_HID_INPUT_XYZ32 acc, gyr;
                AOP_HID_INPUT_ORIENT ori;
                uint32_t valid;
                WdfSpinLockAcquire(dev->StateLock);
                valid = dev->Live.ServicesValid;
                acc = dev->InAccel;
                gyr = dev->InGyro;
                ori = dev->InOrient;
                WdfSpinLockRelease(dev->StateLock);

                if (valid & AOP_SVC_BIT_ACCEL)
                    AopSubmitVhfInput(dev, AOP_HID_REPORT_ID_ACCEL, &acc, sizeof(acc));
                if (valid & AOP_SVC_BIT_GYRO)
                    AopSubmitVhfInput(dev, AOP_HID_REPORT_ID_GYRO, &gyr, sizeof(gyr));
                if (valid & AOP_SVC_BIT_DEVMOTION6)
                    AopSubmitVhfInput(dev, AOP_HID_REPORT_ID_ORIENT, &ori, sizeof(ori));
            }
            if ((tick % 10u) == 0u) {
                /* 500 ms cadence for hinge / ALS / temp VHF push */
                AOP_HID_INPUT_HINGE hng;
                AOP_HID_INPUT_ALS als;
                AOP_HID_INPUT_TEMP tmp;
                uint32_t valid;
                WdfSpinLockAcquire(dev->StateLock);
                valid = dev->Live.ServicesValid;
                hng = dev->InHinge;
                als = dev->InAls;
                tmp = dev->InTemp;
                WdfSpinLockRelease(dev->StateLock);

                if (valid & AOP_SVC_BIT_LAS)
                    AopSubmitVhfInput(dev, AOP_HID_REPORT_ID_HINGE, &hng, sizeof(hng));
                if (valid & AOP_SVC_BIT_ALS)
                    AopSubmitVhfInput(dev, AOP_HID_REPORT_ID_ALS, &als, sizeof(als));
                if (valid & AOP_SVC_BIT_ALS_TEMP)
                    AopSubmitVhfInput(dev, AOP_HID_REPORT_ID_TEMP, &tmp, sizeof(tmp));
            }
        }

        if (KeWaitForSingleObject(&dev->StopEvent, Executive, KernelMode, FALSE, &waitTimeout) == STATUS_SUCCESS)
            break;
    }

    if (!quiet && dev->Live.BootStage == 4u)
        AopQuietSensors(dev);
    if (dev->UseAopBroker)
        AopBrokerClose(dev);

    PsTerminateSystemThread(STATUS_SUCCESS);
}

/* ----------------------------------------------------- VHF HID Callbacks */

static void AopInitHidState(PAOP_DEVICE_CONTEXT Dev)
{
    RtlZeroMemory(&Dev->Live, sizeof(Dev->Live));
    Dev->Live.StructSize = sizeof(Dev->Live);

    /* 1. Hinge Angle */
    RtlZeroMemory(&Dev->FeatHinge, sizeof(Dev->FeatHinge));
    Dev->FeatHinge.ReportId = AOP_HID_REPORT_ID_HINGE;
    Dev->FeatHinge.ConnectionType = AOP_SEL_CONN_INTEGRATED;
    Dev->FeatHinge.ReportingState = AOP_SEL_REPORT_ALL_EVENTS;
    Dev->FeatHinge.PowerState = AOP_SEL_POWER_D0;
    Dev->FeatHinge.SensorStatus = AOP_SEL_STATE_INIT;
    Dev->FeatHinge.ReportIntervalMs = 500u;
    Dev->FeatHinge.MinReportIntervalMs = 100u;
    Dev->FeatHinge.ChangeSensitivity = 100u; /* 1.00 deg */
    Dev->FeatHinge.Maximum = 36000u;
    Dev->FeatHinge.Minimum = 0u;
    AppleAopSensorsFillUtf16(Dev->FeatHinge.FriendlyName, AOP_HID_STR_CHARS, "Apple Lid Hinge Angle");
    AppleAopSensorsFillUtf16(Dev->FeatHinge.Manufacturer, AOP_HID_STR_CHARS, "Apple");
    AppleAopSensorsFillUtf16(Dev->FeatHinge.Model, AOP_HID_STR_CHARS, "Apple AOP LAS");

    Dev->InHinge.ReportId = AOP_HID_REPORT_ID_HINGE;
    Dev->InHinge.SensorState = AOP_SEL_STATE_NO_DATA;
    Dev->InHinge.SensorEvent = AOP_SEL_EVENT_STATE_CHG;

    /* 2. 3D Accelerometer */
    RtlZeroMemory(&Dev->FeatAccel, sizeof(Dev->FeatAccel));
    Dev->FeatAccel.ReportId = AOP_HID_REPORT_ID_ACCEL;
    Dev->FeatAccel.ConnectionType = AOP_SEL_CONN_INTEGRATED;
    Dev->FeatAccel.ReportingState = AOP_SEL_REPORT_ALL_EVENTS;
    Dev->FeatAccel.PowerState = AOP_SEL_POWER_D0;
    Dev->FeatAccel.SensorStatus = AOP_SEL_STATE_INIT;
    Dev->FeatAccel.ReportIntervalMs = 100u;
    Dev->FeatAccel.MinReportIntervalMs = 20u;
    Dev->FeatAccel.ChangeSensitivity = 100u; /* 0.01 G */
    Dev->FeatAccel.Maximum = 160000;
    Dev->FeatAccel.Minimum = -160000;
    AppleAopSensorsFillUtf16(Dev->FeatAccel.FriendlyName, AOP_HID_STR_CHARS, "Apple 3D Accelerometer");
    AppleAopSensorsFillUtf16(Dev->FeatAccel.Manufacturer, AOP_HID_STR_CHARS, "Apple");
    AppleAopSensorsFillUtf16(Dev->FeatAccel.Model, AOP_HID_STR_CHARS, "Apple AOP Accel");

    Dev->InAccel.ReportId = AOP_HID_REPORT_ID_ACCEL;
    Dev->InAccel.SensorState = AOP_SEL_STATE_NO_DATA;
    Dev->InAccel.SensorEvent = AOP_SEL_EVENT_STATE_CHG;

    /* 3. 3D Gyrometer */
    RtlZeroMemory(&Dev->FeatGyro, sizeof(Dev->FeatGyro));
    Dev->FeatGyro.ReportId = AOP_HID_REPORT_ID_GYRO;
    Dev->FeatGyro.ConnectionType = AOP_SEL_CONN_INTEGRATED;
    Dev->FeatGyro.ReportingState = AOP_SEL_REPORT_ALL_EVENTS;
    Dev->FeatGyro.PowerState = AOP_SEL_POWER_D0;
    Dev->FeatGyro.SensorStatus = AOP_SEL_STATE_INIT;
    Dev->FeatGyro.ReportIntervalMs = 100u;
    Dev->FeatGyro.MinReportIntervalMs = 20u;
    Dev->FeatGyro.ChangeSensitivity = 50u; /* 0.50 deg/s */
    Dev->FeatGyro.Maximum = 200000;
    Dev->FeatGyro.Minimum = -200000;
    AppleAopSensorsFillUtf16(Dev->FeatGyro.FriendlyName, AOP_HID_STR_CHARS, "Apple 3D Gyrometer");
    AppleAopSensorsFillUtf16(Dev->FeatGyro.Manufacturer, AOP_HID_STR_CHARS, "Apple");
    AppleAopSensorsFillUtf16(Dev->FeatGyro.Model, AOP_HID_STR_CHARS, "Apple AOP Gyro");

    Dev->InGyro.ReportId = AOP_HID_REPORT_ID_GYRO;
    Dev->InGyro.SensorState = AOP_SEL_STATE_NO_DATA;
    Dev->InGyro.SensorEvent = AOP_SEL_EVENT_STATE_CHG;

    /* 4. Device Orientation Fusion */
    RtlZeroMemory(&Dev->FeatOrient, sizeof(Dev->FeatOrient));
    Dev->FeatOrient.ReportId = AOP_HID_REPORT_ID_ORIENT;
    Dev->FeatOrient.ConnectionType = AOP_SEL_CONN_INTEGRATED;
    Dev->FeatOrient.ReportingState = AOP_SEL_REPORT_ALL_EVENTS;
    Dev->FeatOrient.PowerState = AOP_SEL_POWER_D0;
    Dev->FeatOrient.SensorStatus = AOP_SEL_STATE_INIT;
    Dev->FeatOrient.ReportIntervalMs = 100u;
    Dev->FeatOrient.MinReportIntervalMs = 20u;
    Dev->FeatOrient.ChangeSensitivity = 100u;
    Dev->FeatOrient.Maximum = 10000;
    Dev->FeatOrient.Minimum = -10000;
    AppleAopSensorsFillUtf16(Dev->FeatOrient.FriendlyName, AOP_HID_STR_CHARS, "Apple Orientation");
    AppleAopSensorsFillUtf16(Dev->FeatOrient.Manufacturer, AOP_HID_STR_CHARS, "Apple");
    AppleAopSensorsFillUtf16(Dev->FeatOrient.Model, AOP_HID_STR_CHARS, "Apple AOP DevMotion6");

    Dev->InOrient.ReportId = AOP_HID_REPORT_ID_ORIENT;
    Dev->InOrient.SensorState = AOP_SEL_STATE_NO_DATA;
    Dev->InOrient.SensorEvent = AOP_SEL_EVENT_STATE_CHG;
    Dev->InOrient.Quat[3] = 10000; /* W = 1.0 until fused */

    /* 5. Ambient Light Sensor */
    RtlZeroMemory(&Dev->FeatAls, sizeof(Dev->FeatAls));
    Dev->FeatAls.ReportId = AOP_HID_REPORT_ID_ALS;
    Dev->FeatAls.ConnectionType = AOP_SEL_CONN_INTEGRATED;
    Dev->FeatAls.ReportingState = AOP_SEL_REPORT_ALL_EVENTS;
    Dev->FeatAls.PowerState = AOP_SEL_POWER_D0;
    Dev->FeatAls.SensorStatus = AOP_SEL_STATE_NO_DATA;
    Dev->FeatAls.ReportIntervalMs = 500u;
    Dev->FeatAls.MinReportIntervalMs = 200u;
    Dev->FeatAls.ChangeSensitivity = 100u;
    Dev->FeatAls.Maximum = 10000000;
    Dev->FeatAls.Minimum = 0;
    AppleAopSensorsFillUtf16(Dev->FeatAls.FriendlyName, AOP_HID_STR_CHARS, "Apple Ambient Light");
    AppleAopSensorsFillUtf16(Dev->FeatAls.Manufacturer, AOP_HID_STR_CHARS, "Apple");
    AppleAopSensorsFillUtf16(Dev->FeatAls.Model, AOP_HID_STR_CHARS, "Apple AOP ALS");

    Dev->InAls.ReportId = AOP_HID_REPORT_ID_ALS;
    Dev->InAls.SensorState = AOP_SEL_STATE_NO_DATA;
    Dev->InAls.SensorEvent = AOP_SEL_EVENT_STATE_CHG;

    /* 6. AOP Board Temperature */
    RtlZeroMemory(&Dev->FeatTemp, sizeof(Dev->FeatTemp));
    Dev->FeatTemp.ReportId = AOP_HID_REPORT_ID_TEMP;
    Dev->FeatTemp.ConnectionType = AOP_SEL_CONN_INTEGRATED;
    Dev->FeatTemp.ReportingState = AOP_SEL_REPORT_ALL_EVENTS;
    Dev->FeatTemp.PowerState = AOP_SEL_POWER_D0;
    Dev->FeatTemp.SensorStatus = AOP_SEL_STATE_INIT;
    Dev->FeatTemp.ReportIntervalMs = 1000u;
    Dev->FeatTemp.MinReportIntervalMs = 500u;
    Dev->FeatTemp.ChangeSensitivity = 10u; /* 0.10 C */
    Dev->FeatTemp.Maximum = 12500;
    Dev->FeatTemp.Minimum = -4000;
    AppleAopSensorsFillUtf16(Dev->FeatTemp.FriendlyName, AOP_HID_STR_CHARS, "Apple AOP Board Temp");
    AppleAopSensorsFillUtf16(Dev->FeatTemp.Manufacturer, AOP_HID_STR_CHARS, "Apple");
    AppleAopSensorsFillUtf16(Dev->FeatTemp.Model, AOP_HID_STR_CHARS, "Apple AOP ALS-Temp");

    Dev->InTemp.ReportId = AOP_HID_REPORT_ID_TEMP;
    Dev->InTemp.SensorState = AOP_SEL_STATE_NO_DATA;
    Dev->InTemp.SensorEvent = AOP_SEL_EVENT_STATE_CHG;
}

static VOID AopVhfGetFeature(
    _In_ PVOID VhfClientContext,
    _In_ VHFOPERATIONHANDLE VhfOperationHandle,
    _In_opt_ PVOID VhfOperationContext,
    _In_ PHID_XFER_PACKET HidTransferPacket)
{
    PAOP_DEVICE_CONTEXT dev = (PAOP_DEVICE_CONTEXT)VhfClientContext;
    NTSTATUS status = STATUS_SUCCESS;
    PVOID src = NULL;
    ULONG need = 0;

    UNREFERENCED_PARAMETER(VhfOperationContext);

    WdfSpinLockAcquire(dev->StateLock);
    switch (HidTransferPacket->reportId) {
    case AOP_HID_REPORT_ID_HINGE:  src = &dev->FeatHinge;  need = sizeof(dev->FeatHinge);  break;
    case AOP_HID_REPORT_ID_ACCEL:
        if (!dev->ExposeMotionHid) { status = STATUS_INVALID_PARAMETER; break; }
        src = &dev->FeatAccel;  need = sizeof(dev->FeatAccel);  break;
    case AOP_HID_REPORT_ID_GYRO:
        if (!dev->ExposeMotionHid) { status = STATUS_INVALID_PARAMETER; break; }
        src = &dev->FeatGyro;   need = sizeof(dev->FeatGyro);   break;
    case AOP_HID_REPORT_ID_ORIENT:
        if (!dev->ExposeMotionHid) { status = STATUS_INVALID_PARAMETER; break; }
        src = &dev->FeatOrient; need = sizeof(dev->FeatOrient); break;
    case AOP_HID_REPORT_ID_ALS:    src = &dev->FeatAls;    need = sizeof(dev->FeatAls);    break;
    case AOP_HID_REPORT_ID_TEMP:   src = &dev->FeatTemp;   need = sizeof(dev->FeatTemp);   break;
    default: status = STATUS_INVALID_PARAMETER; break;
    }

    if (NT_SUCCESS(status)) {
        if (HidTransferPacket->reportBufferLen < need) {
            status = STATUS_BUFFER_TOO_SMALL;
        } else {
            RtlCopyMemory(HidTransferPacket->reportBuffer, src, need);
            HidTransferPacket->reportBufferLen = need;
        }
    }
    WdfSpinLockRelease(dev->StateLock);

    (void)VhfAsyncOperationComplete(VhfOperationHandle, status);
}

static VOID AopVhfSetFeature(
    _In_ PVOID VhfClientContext,
    _In_ VHFOPERATIONHANDLE VhfOperationHandle,
    _In_opt_ PVOID VhfOperationContext,
    _In_ PHID_XFER_PACKET HidTransferPacket)
{
    PAOP_DEVICE_CONTEXT dev = (PAOP_DEVICE_CONTEXT)VhfClientContext;
    NTSTATUS status = STATUS_SUCCESS;

    UNREFERENCED_PARAMETER(VhfOperationContext);

    WdfSpinLockAcquire(dev->StateLock);
    if (HidTransferPacket->reportBufferLen >= 9u) {
        const UCHAR *in = HidTransferPacket->reportBuffer;
        UCHAR repState = in[2];
        UCHAR pwrState = in[3];
        uint32_t interval = Le32(in + 5u);
        if (interval < 20u) interval = 20u;
        if (interval > 60000u) interval = 60000u;

        switch (HidTransferPacket->reportId) {
        case AOP_HID_REPORT_ID_HINGE:
            dev->FeatHinge.ReportingState = repState;
            dev->FeatHinge.PowerState = pwrState;
            dev->FeatHinge.ReportIntervalMs = interval;
            if (HidTransferPacket->reportBufferLen >= 15u)
                dev->FeatHinge.ChangeSensitivity = Le16(in + 13u);
            break;
        case AOP_HID_REPORT_ID_ACCEL:
            if (!dev->ExposeMotionHid) { status = STATUS_INVALID_PARAMETER; break; }
            dev->FeatAccel.ReportingState = repState;
            dev->FeatAccel.PowerState = pwrState;
            dev->FeatAccel.ReportIntervalMs = interval;
            if (HidTransferPacket->reportBufferLen >= 17u)
                dev->FeatAccel.ChangeSensitivity = Le32(in + 13u);
            break;
        case AOP_HID_REPORT_ID_GYRO:
            if (!dev->ExposeMotionHid) { status = STATUS_INVALID_PARAMETER; break; }
            dev->FeatGyro.ReportingState = repState;
            dev->FeatGyro.PowerState = pwrState;
            dev->FeatGyro.ReportIntervalMs = interval;
            if (HidTransferPacket->reportBufferLen >= 17u)
                dev->FeatGyro.ChangeSensitivity = Le32(in + 13u);
            break;
        case AOP_HID_REPORT_ID_ORIENT:
            if (!dev->ExposeMotionHid) { status = STATUS_INVALID_PARAMETER; break; }
            dev->FeatOrient.ReportingState = repState;
            dev->FeatOrient.PowerState = pwrState;
            dev->FeatOrient.ReportIntervalMs = interval;
            if (HidTransferPacket->reportBufferLen >= 15u)
                dev->FeatOrient.ChangeSensitivity = Le16(in + 13u);
            break;
        case AOP_HID_REPORT_ID_ALS:
            dev->FeatAls.ReportingState = repState;
            dev->FeatAls.PowerState = pwrState;
            dev->FeatAls.ReportIntervalMs = interval;
            if (HidTransferPacket->reportBufferLen >= 17u)
                dev->FeatAls.ChangeSensitivity = Le32(in + 13u);
            break;
        case AOP_HID_REPORT_ID_TEMP:
            dev->FeatTemp.ReportingState = repState;
            dev->FeatTemp.PowerState = pwrState;
            dev->FeatTemp.ReportIntervalMs = interval;
            if (HidTransferPacket->reportBufferLen >= 15u)
                dev->FeatTemp.ChangeSensitivity = Le16(in + 13u);
            break;
        default:
            status = STATUS_INVALID_PARAMETER;
            break;
        }
    } else {
        status = STATUS_BUFFER_TOO_SMALL;
    }
    WdfSpinLockRelease(dev->StateLock);

    (void)VhfAsyncOperationComplete(VhfOperationHandle, status);
}

static VOID AopVhfGetInputReport(
    _In_ PVOID VhfClientContext,
    _In_ VHFOPERATIONHANDLE VhfOperationHandle,
    _In_opt_ PVOID VhfOperationContext,
    _In_ PHID_XFER_PACKET HidTransferPacket)
{
    PAOP_DEVICE_CONTEXT dev = (PAOP_DEVICE_CONTEXT)VhfClientContext;
    NTSTATUS status = STATUS_SUCCESS;
    PVOID src = NULL;
    ULONG need = 0;

    UNREFERENCED_PARAMETER(VhfOperationContext);

    WdfSpinLockAcquire(dev->StateLock);
    switch (HidTransferPacket->reportId) {
    case AOP_HID_REPORT_ID_HINGE:  src = &dev->InHinge;  need = sizeof(dev->InHinge);  break;
    case AOP_HID_REPORT_ID_ACCEL:
        if (!dev->ExposeMotionHid) { status = STATUS_INVALID_PARAMETER; break; }
        src = &dev->InAccel;  need = sizeof(dev->InAccel);  break;
    case AOP_HID_REPORT_ID_GYRO:
        if (!dev->ExposeMotionHid) { status = STATUS_INVALID_PARAMETER; break; }
        src = &dev->InGyro;   need = sizeof(dev->InGyro);   break;
    case AOP_HID_REPORT_ID_ORIENT:
        if (!dev->ExposeMotionHid) { status = STATUS_INVALID_PARAMETER; break; }
        src = &dev->InOrient; need = sizeof(dev->InOrient); break;
    case AOP_HID_REPORT_ID_ALS:    src = &dev->InAls;    need = sizeof(dev->InAls);    break;
    case AOP_HID_REPORT_ID_TEMP:   src = &dev->InTemp;   need = sizeof(dev->InTemp);   break;
    default: status = STATUS_INVALID_PARAMETER; break;
    }

    if (NT_SUCCESS(status)) {
        if (HidTransferPacket->reportBufferLen < need) {
            status = STATUS_BUFFER_TOO_SMALL;
        } else {
            RtlCopyMemory(HidTransferPacket->reportBuffer, src, need);
            HidTransferPacket->reportBuffer[2] = AOP_SEL_EVENT_POLL_RESP;
            HidTransferPacket->reportBufferLen = need;
        }
    }
    WdfSpinLockRelease(dev->StateLock);

    (void)VhfAsyncOperationComplete(VhfOperationHandle, status);
}

/* ----------------------------------------------------- KMDF Device / IO */

static VOID AopEvtIoDeviceControl(
    _In_ WDFQUEUE Queue,
    _In_ WDFREQUEST Request,
    _In_ size_t OutputBufferLength,
    _In_ size_t InputBufferLength,
    _In_ ULONG IoControlCode)
{
    PAOP_DEVICE_CONTEXT dev = AopGetContext(WdfIoQueueGetDevice(Queue));
    NTSTATUS status = STATUS_INVALID_DEVICE_REQUEST;
    size_t bytes = 0;

    UNREFERENCED_PARAMETER(InputBufferLength);

    if (IoControlCode == IOCTL_APPLE_AOP_SENSORS_GET_STATE) {
        APPLE_AOP_SENSORS_STATE *out = NULL;
        if (OutputBufferLength < sizeof(APPLE_AOP_SENSORS_STATE)) {
            status = STATUS_BUFFER_TOO_SMALL;
        } else {
            status = WdfRequestRetrieveOutputBuffer(Request, sizeof(APPLE_AOP_SENSORS_STATE), (PVOID *)&out, NULL);
            if (NT_SUCCESS(status)) {
                WdfSpinLockAcquire(dev->StateLock);
                *out = dev->Live;
                WdfSpinLockRelease(dev->StateLock);
                bytes = sizeof(APPLE_AOP_SENSORS_STATE);
            }
        }
    }

    WdfRequestCompleteWithInformation(Request, status, bytes);
}

static NTSTATUS AopStartPollThread(PAOP_DEVICE_CONTEXT Dev)
{
    HANDLE hThread = NULL;
    NTSTATUS status;

    KeResetEvent(&Dev->StopEvent);
    InterlockedExchange(&Dev->Stopping, 0);
    status = PsCreateSystemThread(&hThread, THREAD_ALL_ACCESS, NULL, NULL, NULL,
                                  AopPollThreadRoutine, Dev);
    if (NT_SUCCESS(status)) {
        status = ObReferenceObjectByHandle(hThread, THREAD_ALL_ACCESS, *PsThreadType,
                                           KernelMode, (PVOID *)&Dev->PollThread, NULL);
        ZwClose(hThread);
    }
    return status;
}

/* {6fe69556-704a-47a0-8f24-c28d936fda47} GUID_CONSOLE_DISPLAY_STATE */
static const GUID kConsoleDisplayStateGuid = {
    0x6fe69556u, 0x704au, 0x47a0u, { 0x8fu, 0x24u, 0xc2u, 0x8du, 0x93u, 0x6fu, 0xdau, 0x47u }
};

static NTSTATUS AopDisplayStateCallback(
    _In_ LPCGUID SettingGuid,
    _In_reads_bytes_(ValueLength) PVOID Value,
    _In_ ULONG ValueLength,
    _Inout_opt_ PVOID Context)
{
    PAOP_DEVICE_CONTEXT dev = (PAOP_DEVICE_CONTEXT)Context;
    LONG off;

    if (dev == NULL || Value == NULL || ValueLength < sizeof(ULONG) ||
        !IsEqualGUID(SettingGuid, &kConsoleDisplayStateGuid))
        return STATUS_SUCCESS;

    off = (*(const ULONG *)Value == 0u) ? 1 : 0;
    if (InterlockedExchange(&dev->DisplayOff, off) != off)
        KeSetEvent(&dev->DisplayEvent, IO_NO_INCREMENT, FALSE);
    return STATUS_SUCCESS;
}

static void AopStopPollThread(PAOP_DEVICE_CONTEXT Dev)
{
    InterlockedExchange(&Dev->Stopping, 1);
    if (Dev->PollThread) {
        KeSetEvent(&Dev->StopEvent, IO_NO_INCREMENT, FALSE);
        KeWaitForSingleObject(Dev->PollThread, Executive, KernelMode, FALSE, NULL);
        ObDereferenceObject(Dev->PollThread);
        Dev->PollThread = NULL;
    }
}

static BOOLEAN AopReadExposeMotionHidParam(_In_ WDFDEVICE Device)
{
    DECLARE_CONST_UNICODE_STRING(valueName, L"ExposeMotionHid");
    WDFKEY key = NULL;
    ULONG val = 0;
    BOOLEAN expose = FALSE;

    if (NT_SUCCESS(WdfDriverOpenParametersRegistryKey(
            WdfGetDriver(), KEY_READ, WDF_NO_OBJECT_ATTRIBUTES, &key))) {
        if (NT_SUCCESS(WdfRegistryQueryULong(key, &valueName, &val)))
            expose = (val != 0u) ? TRUE : FALSE;
        WdfRegistryClose(key);
        key = NULL;
    }

    if (NT_SUCCESS(WdfDeviceOpenRegistryKey(
            Device, PLUGPLAY_REGKEY_DEVICE, KEY_READ, WDF_NO_OBJECT_ATTRIBUTES, &key))) {
        if (NT_SUCCESS(WdfRegistryQueryULong(key, &valueName, &val)))
            expose = (val != 0u) ? TRUE : FALSE;
        WdfRegistryClose(key);
    }

    return expose;
}

static NTSTATUS AopEvtPrepareHardware(
    _In_ WDFDEVICE Device,
    _In_ WDFCMRESLIST ResourcesRaw,
    _In_ WDFCMRESLIST ResourcesTranslated)
{
    PAOP_DEVICE_CONTEXT dev = AopGetContext(Device);
    ULONG count, i, memIdx = 0;
    VHF_CONFIG vhfCfg;
    NTSTATUS status;

    UNREFERENCED_PARAMETER(ResourcesRaw);

    count = WdfCmResourceListGetCount(ResourcesTranslated);
    for (i = 0; i < count; i++) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR desc = WdfCmResourceListGetDescriptor(ResourcesTranslated, i);
        if (desc->Type != CmResourceTypeMemory)
            continue;
        {
            PVOID mapped = MmMapIoSpace(desc->u.Memory.Start, desc->u.Memory.Length, MmNonCached);
            if (!mapped)
                return STATUS_INSUFFICIENT_RESOURCES;
            if (memIdx == 0u)      { dev->AscBase = (PUCHAR)mapped;   dev->AscLen = desc->u.Memory.Length; }
            else if (memIdx == 1u) { dev->SramBase = (PUCHAR)mapped;  dev->SramLen = desc->u.Memory.Length; }
            else if (memIdx == 2u) { dev->DartBase = (PUCHAR)mapped;  dev->DartLen = desc->u.Memory.Length; }
            else if (memIdx == 3u) { dev->SetupBase = (PUCHAR)mapped; dev->SetupLen = desc->u.Memory.Length; }
            else { MmUnmapIoSpace(mapped, desc->u.Memory.Length); }
            memIdx++;
        }
    }

    if (memIdx == 0u) {
        /* Resource-less ACPI\AURA8156 (J804 / T8152): brokered over AppleAopAudio.sys. */
        dev->UseAopBroker = TRUE;
        dev->HasSetupPort = TRUE;
        dev->EpicV4 = TRUE;
    } else {
        dev->UseAopBroker = FALSE;
        if (!dev->AscBase || !dev->DartBase)
            return STATUS_DEVICE_CONFIGURATION_ERROR;

        dev->HasSetupPort = (dev->SetupBase != NULL) ? TRUE : FALSE;
        dev->EpicV4 = dev->HasSetupPort;
        if (!dev->HasSetupPort && !dev->SramBase)
            return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    AopInitHidState(dev);

    dev->ExposeMotionHid = AopReadExposeMotionHidParam(Device);
    dev->HidDescriptorLen = (ULONG)AppleAopSensorsBuildHidDescriptorEx(
        dev->HidDescriptor, sizeof(dev->HidDescriptor),
        dev->ExposeMotionHid ? 1 : 0);
    if (dev->HidDescriptorLen == 0u)
        return STATUS_INTERNAL_ERROR;

    VHF_CONFIG_INIT(&vhfCfg, WdfDeviceWdmGetDeviceObject(Device),
                    (USHORT)dev->HidDescriptorLen, dev->HidDescriptor);
    vhfCfg.VendorID = 0x05ACu;
    vhfCfg.ProductID = 0x8156u;
    vhfCfg.VersionNumber = 0x0100u;
    vhfCfg.VhfClientContext = dev;
    vhfCfg.EvtVhfAsyncOperationGetFeature = AopVhfGetFeature;
    vhfCfg.EvtVhfAsyncOperationSetFeature = AopVhfSetFeature;
    vhfCfg.EvtVhfAsyncOperationGetInputReport = AopVhfGetInputReport;

    status = VhfCreate(&vhfCfg, &dev->VhfHandle);
    if (!NT_SUCCESS(status))
        return status;

    status = VhfStart(dev->VhfHandle);
    if (!NT_SUCCESS(status)) {
        VhfDelete(dev->VhfHandle, TRUE);
        dev->VhfHandle = NULL;
        return status;
    }
    dev->VhfStarted = TRUE;

    KeInitializeEvent(&dev->StopEvent, NotificationEvent, FALSE);
    KeInitializeEvent(&dev->DisplayEvent, SynchronizationEvent, FALSE);
    dev->Resumed = FALSE;
    dev->HibernateExit = FALSE;
    dev->DisplayOff = 0;
    /* Reports the current state at once. Without it the sensors stay on. */
    if (!NT_SUCCESS(PoRegisterPowerSettingCallback(
            WdfDeviceWdmGetDeviceObject(Device), &kConsoleDisplayStateGuid,
            AopDisplayStateCallback, dev, &dev->DisplayCallback)))
        dev->DisplayCallback = NULL;
    return AopStartPollThread(dev);
}

static NTSTATUS AopEvtD0Exit(
    _In_ WDFDEVICE Device,
    _In_ WDF_POWER_DEVICE_STATE TargetState)
{
    PAOP_DEVICE_CONTEXT dev = AopGetContext(Device);
    POWER_ACTION powerAction = WdfDeviceGetSystemPowerAction(Device);

    AopStopPollThread(dev);
    dev->HibernateExit =
        (TargetState == WdfPowerDeviceD3 &&
         (powerAction == PowerActionHibernate ||
          powerAction == PowerActionShutdownOff ||
          powerAction == PowerActionSleep)) ? TRUE : FALSE;
    return STATUS_SUCCESS;
}

static NTSTATUS AopEvtD0Entry(
    _In_ WDFDEVICE Device,
    _In_ WDF_POWER_DEVICE_STATE PreviousState)
{
    PAOP_DEVICE_CONTEXT dev = AopGetContext(Device);

    /* The first start of the thread is in PrepareHardware. */
    if (PreviousState != WdfPowerDeviceD3 || dev->PollThread != NULL)
        return STATUS_SUCCESS;

    dev->Resumed = TRUE;
    return AopStartPollThread(dev);
}

static NTSTATUS AopEvtReleaseHardware(
    _In_ WDFDEVICE Device,
    _In_ WDFCMRESLIST ResourcesTranslated)
{
    PAOP_DEVICE_CONTEXT dev = AopGetContext(Device);

    UNREFERENCED_PARAMETER(ResourcesTranslated);

    if (dev->DisplayCallback != NULL) {
        (VOID)PoUnregisterPowerSettingCallback(dev->DisplayCallback);
        dev->DisplayCallback = NULL;
    }
    AopStopPollThread(dev);

    if (dev->VhfHandle) {
        VhfDelete(dev->VhfHandle, TRUE);
        dev->VhfHandle = NULL;
        dev->VhfStarted = FALSE;
    }

    if (dev->Dart0.L0Va && !dev->Dart0.L0Owned) { MmUnmapIoSpace((PVOID)dev->Dart0.L0Va, AOP_PAGE_SIZE); }
    dev->Dart0.L0Va = NULL;
    if (dev->Dart1.L0Va && !dev->Dart1.L0Owned) { MmUnmapIoSpace((PVOID)dev->Dart1.L0Va, AOP_PAGE_SIZE); }
    dev->Dart1.L0Va = NULL;

    /* Note: retain DMA buffers if AOP CPU is still running so DMA never hits freed RAM. */
    if (dev->Live.BootStage == 0u) {
        uint32_t i;
        for (i = 0; i < dev->DmaAllocCount; i++) {
            if (dev->DmaAllocs[i].RawVa)
                MmFreeContiguousMemory(dev->DmaAllocs[i].RawVa);
        }
        dev->DmaAllocCount = 0;
    }

    if (dev->AscBase)   { MmUnmapIoSpace(dev->AscBase, dev->AscLen);     dev->AscBase = NULL; }
    if (dev->SramBase)  { MmUnmapIoSpace(dev->SramBase, dev->SramLen);   dev->SramBase = NULL; }
    if (dev->DartBase)  { MmUnmapIoSpace(dev->DartBase, dev->DartLen);   dev->DartBase = NULL; }
    if (dev->SetupBase) { MmUnmapIoSpace(dev->SetupBase, dev->SetupLen); dev->SetupBase = NULL; }

    return STATUS_SUCCESS;
}

static NTSTATUS AopEvtDeviceAdd(
    _In_ WDFDRIVER Driver,
    _Inout_ PWDFDEVICE_INIT DeviceInit)
{
    WDF_PNPPOWER_EVENT_CALLBACKS pnp;
    WDF_OBJECT_ATTRIBUTES attrs;
    WDF_IO_QUEUE_CONFIG qCfg;
    WDFDEVICE device;
    PAOP_DEVICE_CONTEXT dev;
    NTSTATUS status;

    UNREFERENCED_PARAMETER(Driver);

    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDevicePrepareHardware = AopEvtPrepareHardware;
    pnp.EvtDeviceReleaseHardware = AopEvtReleaseHardware;
    pnp.EvtDeviceD0Entry = AopEvtD0Entry;
    pnp.EvtDeviceD0Exit = AopEvtD0Exit;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &pnp);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attrs, AOP_DEVICE_CONTEXT);
    status = WdfDeviceCreate(&DeviceInit, &attrs, &device);
    if (!NT_SUCCESS(status))
        return status;

    dev = AopGetContext(device);
    dev->Device = device;

    WDF_OBJECT_ATTRIBUTES_INIT(&attrs);
    attrs.ParentObject = device;
    status = WdfSpinLockCreate(&attrs, &dev->StateLock);
    if (!NT_SUCCESS(status))
        return status;

    status = WdfDeviceCreateDeviceInterface(device, &GUID_DEVINTERFACE_APPLE_AOP_SENSORS, NULL);
    if (!NT_SUCCESS(status))
        return status;

    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&qCfg, WdfIoQueueDispatchParallel);
    qCfg.EvtIoDeviceControl = AopEvtIoDeviceControl;
    status = WdfIoQueueCreate(device, &qCfg, WDF_NO_OBJECT_ATTRIBUTES, NULL);
    return status;
}

NTSTATUS DriverEntry(
    _In_ PDRIVER_OBJECT DriverObject,
    _In_ PUNICODE_STRING RegistryPath)
{
    WDF_DRIVER_CONFIG cfg;
    WDF_DRIVER_CONFIG_INIT(&cfg, AopEvtDeviceAdd);
    cfg.DriverPoolTag = AOP_POOL_TAG;
    return WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES, &cfg, WDF_NO_HANDLE);
}
