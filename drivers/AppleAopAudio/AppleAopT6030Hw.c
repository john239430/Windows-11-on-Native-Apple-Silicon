/* SPDX-License-Identifier: MIT */
/*
 * Apple T6030 / J514s (M3 Pro MacBook Pro 14") AOP Audio + Sensor Broker
 * kernel hardware layer.
 *
 * Implements:
 *   - Live Aura EL2 ADT parsing (0x5300000000, MmCached) for AOP firmware
 *     segment-ranges, dart-aop dapf-instance-0, accel/gyro calibration blobs,
 *     audio-pdm2 parameters, and hfdc-2400000 64-bit decimator coefficients.
 *   - Unlocked 4-level dart,t8110 programming for:
 *       SID  0 (mapper-aop):       FW segments, DAPF MMIO, DmRing, RTKit/AFK
 *       SID 10 (mapper-aop-admac): 4-period cyclic ADMAC capture ring
 *   - AOP SRAM bootargs patching (32-bit aligned MMIO: EC0p, ED0p, nCal, alig,
 *     AOPt) and ASC CPU_RUN + RTKit + AFK EP 0x20..0x30 EPIC v2 bring-up.
 *   - HFDC aop-audio setup: AttachDevice(hpai, lpai, pdm0, lilb),
 *     SetDeviceProp(lpai/301), SetDeviceProp(pdm0/200), SetDeviceProp(pdm0/212).
 *   - Polled admac,t6030 channel 1 RX capture (UNK_CTL_28/2C = 0x200000,
 *     powered strictly while hpai is in 'pw1 '/'pwrd'!).
 *   - Non-ACX control device \Device\AppleAopBroker + GUID interface IOCTLs
 *     serving AppleAopSensors.sys (EPIC v2, DmRing fastpath, sensor reports).
 */

#include "AppleAopAudio.h"
#include "AppleAopT6030.h"
#include "../../common/adt/AppleAdtCore.h"

#define T6030_LOG(lvl, fmt, ...) \
    DbgPrintEx(DPFLTR_IHVAUDIO_ID, (lvl), "AppleAopT6030: " fmt "\n", ##__VA_ARGS__)

/* AOP ASC + Mailbox (offset +0x8000 inside window 0) */
#define T6030_ASC_CPU_CTRL           0x0044u
#define T6030_ASC_CPU_RUN            0x0010u
#define T6030_MBOX_OFF               0x8000u
#define T6030_MBOX_A2I_CTRL          (T6030_MBOX_OFF + 0x110u)
#define T6030_MBOX_I2A_CTRL          (T6030_MBOX_OFF + 0x114u)
#define T6030_MBOX_SEND0             (T6030_MBOX_OFF + 0x800u)
#define T6030_MBOX_SEND1             (T6030_MBOX_OFF + 0x808u)
#define T6030_MBOX_RECV0             (T6030_MBOX_OFF + 0x830u)
#define T6030_MBOX_RECV1             (T6030_MBOX_OFF + 0x838u)
#define T6030_MBOX_FULL_BIT          (1u << 16)
#define T6030_MBOX_EMPTY_BIT         (1u << 17)

/* AOP SRAM bootargs descriptor offsets */
#define T6030_SRAM_BOOTARGS_OFF      0x022Cu
#define T6030_SRAM_BOOTARGS_SIZE     0x0230u

/* DART-AOP (dart,t8110 rev 0x200 unlocked 4-level) */
#define T6030_DART_PARAMS2           0x0004u
#define T6030_DART_PARAMS3           0x0008u
#define T6030_DART_TLB_CMD           0x0080u
#define T6030_DART_CTC_FLUSH         0x0084u
#define T6030_DART_ERROR             0x0100u
#define T6030_DART_STREAM_ENABLE     0x0C00u
#define T6030_DART_STREAM_DISABLE    0x0C20u
#define T6030_DART_TCR_BASE          0x1000u
#define T6030_DART_TCR_TRANSLATE     (1u << 0)
#define T6030_DART_TCR_FOUR_LEVEL    (1u << 3)
#define T6030_DART_TTBR_BASE         0x1400u
#define T6030_DART2_ADDR_MASK        0x3FFFFFFC00ULL

/* admac,t6030 registers (channel 1 = RX pair 0) */
#define T6030_ADMAC_RX_START         0x0008u
#define T6030_ADMAC_RX_STOP          0x000Cu
#define T6030_ADMAC_UNK_CTL_28       0x0028u
#define T6030_ADMAC_UNK_CTL_2C       0x002Cu
#define T6030_ADMAC_UNK_CTL_VAL      0x00200000u
#define T6030_ADMAC_RX_SRAM_SIZE     0x0098u
#define T6030_ADMAC_CH1_BASE         0x8200u /* 0x8000 + 1 * 0x200 */
#define T6030_ADMAC_CH_CTL           0x0000u
#define T6030_ADMAC_CH_INTSTATUS(i)  (0x0010u + 4u * (i))
#define T6030_ADMAC_CH_INTMASK(i)    (0x0020u + 4u * (i))
#define T6030_ADMAC_CH_BUSWIDTH      0x0040u
#define T6030_ADMAC_CH_CARVEOUT      0x0050u
#define T6030_ADMAC_CH_FIFOCTL       0x0054u
#define T6030_ADMAC_CH_DESC_RING     0x0070u
#define T6030_ADMAC_CH_REPORT_RING   0x0074u
#define T6030_ADMAC_RX0_DESC_WRITE   0x14000u
#define T6030_ADMAC_RX0_REPORT_READ  0x14100u
#define T6030_ADMAC_RING_EMPTY       (1u << 8)
#define T6030_ADMAC_RING_FULL        (1u << 9)
#define T6030_ADMAC_RING_ERR         (1u << 10)

/* AFK / EPIC v2 */
#define T6030_QE_MAGIC1              0x20504F49u /* "IOP " */
#define T6030_QE_MAGIC2              0x20504F41u /* "AOP " */
#define T6030_EPIC_HDR_LEN           40u
#define T6030_EPIC_CAT_REPORT        0x00u
#define T6030_EPIC_CAT_NOTIFY        0x10u
#define T6030_EPIC_CAT_REPLY         0x20u
#define T6030_EPIC_SUB_STD_SVC       0x00C0u
#define T6030_EPIC_SUB_GYRO          0x00C1u
#define T6030_EPIC_SUB_ACCEL         0x00C2u
#define T6030_EPIC_SUB_FAKEHID       0x00C4u
#define T6030_EPIC_SUB_WRAPPED_CALL  0x0020u

/* Little-endian helpers */
static __forceinline uint16_t T6030Le16(const uint8_t *p)
{
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static __forceinline uint32_t T6030Le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static __forceinline void T6030PutLe16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
}

static __forceinline void T6030PutLe32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static __forceinline void T6030PutLe64(uint8_t *p, uint64_t v)
{
    T6030PutLe32(p, (uint32_t)(v & 0xFFFFFFFFu));
    T6030PutLe32(p + 4u, (uint32_t)(v >> 32));
}

static __forceinline ULONG T6030Rd32(PVOID Base, ULONG Off)
{
    return READ_REGISTER_ULONG((volatile ULONG *)((PUCHAR)Base + Off));
}

static __forceinline VOID T6030Wr32(PVOID Base, ULONG Off, ULONG Val)
{
    WRITE_REGISTER_ULONG((volatile ULONG *)((PUCHAR)Base + Off), Val);
}

static __forceinline ULONGLONG T6030Rd64(PVOID Base, ULONG Off)
{
    return READ_REGISTER_ULONG64((volatile ULONGLONG *)((PUCHAR)Base + Off));
}

static __forceinline VOID T6030Wr64(PVOID Base, ULONG Off, ULONGLONG Val)
{
    WRITE_REGISTER_ULONG64((volatile ULONGLONG *)((PUCHAR)Base + Off), Val);
}

static VOID T6030SleepMs(ULONG Ms)
{
    LARGE_INTEGER interval;
    interval.QuadPart = -(LONGLONG)Ms * 10000LL;
    (VOID)KeDelayExecutionThread(KernelMode, FALSE, &interval);
}

static VOID T6030PublishStatusRegistry(PNTASI_AOP_T6030_STATE State)
{
    DECLARE_CONST_UNICODE_STRING(valueName, L"AppleAopT6030Status");
    NTASI_AOP_T6030_STATUS snap;
    WDFKEY key = NULL;
    NTSTATUS status;

    if (State == NULL || State->Device == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return;

    State->Status.Signature = NTASI_T6030_STATUS_SIGNATURE;
    State->Status.Version = NTASI_T6030_STATUS_VERSION;
    State->Status.Size = sizeof(State->Status);
    if (State->Mapped[NTASI_T6030_RES_DART] != NULL) {
        ULONG err0 = T6030Rd32(State->Mapped[NTASI_T6030_RES_DART], T6030_DART_ERROR);
        State->Status.DartError0 = ((err0 & 0x80007FFFu) != 0u) ? err0 : 0u;
    }
    if (State->DmaLock != NULL) {
        WdfSpinLockAcquire(State->DmaLock);
        State->Status.AdmacPeriodsCompleted = State->HpaiPeriodsCompleted;
        State->Status.DmaTimerTicks = State->DmaTimerTicks;
        State->Status.NonZeroFrames = State->NonZeroFrames;
        State->Status.AdmacRingErrCount = State->AdmacRingErrCount;
        State->Status.FirstRawValid = State->FirstRawValid ? 1u : 0u;
        RtlCopyMemory(State->Status.FirstRawWords, State->FirstRawWords,
                      sizeof(State->Status.FirstRawWords));
        WdfSpinLockRelease(State->DmaLock);
    }
    snap = State->Status;

    status = WdfDeviceOpenRegistryKey(State->Device, PLUGPLAY_REGKEY_DEVICE,
                                      KEY_WRITE, WDF_NO_OBJECT_ATTRIBUTES, &key);
    if (!NT_SUCCESS(status))
        return;

    (VOID)WdfRegistryAssignValue(key, &valueName, REG_BINARY, (ULONG)sizeof(snap), &snap);
    if (WdfRegistryWdmGetHandle(key) != NULL)
        (VOID)ZwFlushKey(WdfRegistryWdmGetHandle(key));
    WdfRegistryClose(key);
}

/* ======================================================================== */
/*  Non-ACX Broker Control Device (\Device\AppleAopBroker)                  */
/* ======================================================================== */

typedef struct _NTASI_T6030_BROKER_CTX {
    PNTASI_AOP_T6030_STATE State;
    EX_RUNDOWN_REF         Rundown; /* held by every IOCTL handler that uses State */
} NTASI_T6030_BROKER_CTX, *PNTASI_T6030_BROKER_CTX;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(NTASI_T6030_BROKER_CTX, T6030BrokerGetContext)

static VOID T6030BrokerEvtIoDeviceControl(WDFQUEUE Queue, WDFREQUEST Request,
                                          size_t OutputLength, size_t InputLength,
                                          ULONG IoControlCode)
{
    PNTASI_T6030_BROKER_CTX ctx = T6030BrokerGetContext(WdfIoQueueGetDevice(Queue));
    PNTASI_AOP_T6030_STATE st;
    NTSTATUS status = STATUS_INVALID_DEVICE_REQUEST;
    size_t written = 0;

    /* A control device outlives the PnP device's state while a handle is open. */
    if (ctx == NULL || !ExAcquireRundownProtection(&ctx->Rundown)) {
        WdfRequestCompleteWithInformation(Request, STATUS_DEVICE_NOT_READY, 0);
        return;
    }
    st = ctx->State;
    if (st == NULL) {
        ExReleaseRundownProtection(&ctx->Rundown);
        WdfRequestCompleteWithInformation(Request, STATUS_DEVICE_NOT_READY, 0);
        return;
    }

    switch (IoControlCode) {
    case IOCTL_NTASI_AOP_SENSOR_GET_INFO: {
        PNTASI_AOP_SENSOR_BROKER_INFO info = NULL;
        if (OutputLength < sizeof(*info)) {
            status = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*info), (PVOID *)&info, NULL);
        if (!NT_SUCCESS(status))
            break;
        status = AppleAopT6030SensorGetInfo(st, info);
        if (NT_SUCCESS(status))
            written = sizeof(*info);
        break;
    }
    case IOCTL_NTASI_AOP_SENSOR_EPIC_CALL: {
        PNTASI_AOP_SENSOR_EPIC_REQ req = NULL;
        PNTASI_AOP_SENSOR_EPIC_RESP resp = NULL;
        NTASI_AOP_SENSOR_EPIC_REQ reqCopy;
        NTASI_AOP_SENSOR_EPIC_RESP respCopy;
        if (InputLength < sizeof(*req) || OutputLength < sizeof(*resp)) {
            status = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        status = WdfRequestRetrieveInputBuffer(Request, sizeof(*req), (PVOID *)&req, NULL);
        if (!NT_SUCCESS(status))
            break;
        status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*resp), (PVOID *)&resp, NULL);
        if (!NT_SUCCESS(status))
            break;
        /* METHOD_BUFFERED aliases input & output buffers: copy req first! */
        reqCopy = *req;
        RtlZeroMemory(&respCopy, sizeof(respCopy));
        status = AppleAopT6030SensorEpicCall(st, &reqCopy, &respCopy);
        if (NT_SUCCESS(status)) {
            *resp = respCopy;
            written = sizeof(*resp);
        }
        break;
    }
    case IOCTL_NTASI_AOP_SENSOR_POLL_REPORTS: {
        PNTASI_AOP_SENSOR_POLL_OUT out = NULL;
        if (OutputLength < sizeof(*out)) {
            status = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*out), (PVOID *)&out, NULL);
        if (!NT_SUCCESS(status))
            break;
        status = AppleAopT6030SensorPollReports(st, out);
        if (NT_SUCCESS(status))
            written = sizeof(*out);
        break;
    }
    default:
        break;
    }

    ExReleaseRundownProtection(&ctx->Rundown);
    WdfRequestCompleteWithInformation(Request, status, written);
}

static VOID T6030CreateBrokerControlDevice(PNTASI_AOP_T6030_STATE State)
{
    DECLARE_CONST_UNICODE_STRING(sddl, L"D:P(A;;GA;;;SY)(A;;GA;;;BA)");
    DECLARE_CONST_UNICODE_STRING(devName, NTASI_AOP_BROKER_DEVICE_NAME);
    PWDFDEVICE_INIT ctlInit;
    WDF_OBJECT_ATTRIBUTES attrs;
    WDF_IO_QUEUE_CONFIG qCfg;
    WDFDEVICE ctlDev = NULL;
    NTSTATUS st;

    if (State == NULL || State->BrokerDevice != NULL)
        return;

    ctlInit = WdfControlDeviceInitAllocate(WdfGetDriver(), &sddl);
    if (ctlInit == NULL)
        return;

    WdfDeviceInitSetDeviceType(ctlInit, NTASI_AOP_DEVICE_TYPE);
    WdfDeviceInitSetIoType(ctlInit, WdfDeviceIoBuffered);
    st = WdfDeviceInitAssignName(ctlInit, &devName);
    if (!NT_SUCCESS(st)) {
        WdfDeviceInitFree(ctlInit);
        return;
    }

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attrs, NTASI_T6030_BROKER_CTX);
    st = WdfDeviceCreate(&ctlInit, &attrs, &ctlDev);
    if (!NT_SUCCESS(st)) {
        if (ctlInit != NULL)
            WdfDeviceInitFree(ctlInit);
        return;
    }

    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&qCfg, WdfIoQueueDispatchParallel);
    qCfg.EvtIoDeviceControl = T6030BrokerEvtIoDeviceControl;
    st = WdfIoQueueCreate(ctlDev, &qCfg, WDF_NO_OBJECT_ATTRIBUTES, NULL);
    if (!NT_SUCCESS(st)) {
        WdfObjectDelete(ctlDev);
        return;
    }

    {
        PNTASI_T6030_BROKER_CTX ctx = T6030BrokerGetContext(ctlDev);
        ctx->State = State;
        ExInitializeRundownProtection(&ctx->Rundown);
    }
    WdfControlFinishInitializing(ctlDev);
    State->BrokerDevice = ctlDev;
    State->Status.BrokerCreated = 1u;
}

/* ======================================================================== */
/*  DART-AOP (dart,t8110 rev 0x200, unlocked 4-level 16 KiB pages)          */
/* ======================================================================== */

static NTSTATUS T6030AllocAlignedDma(PNTASI_AOP_T6030_STATE State,
                                     size_t Size,
                                     NTASI_T6030_DMA_ALLOC *OutAlloc)
{
    size_t alignedSz, rawSz, delta;
    PHYSICAL_ADDRESS low, high, boundary;
    PVOID rawVa;
    uint64_t rawPa, alignedPa;

    if (State->DmaAllocCount >= NTASI_T6030_MAX_DMA_ALLOCS)
        return STATUS_INSUFFICIENT_RESOURCES;

    alignedSz = (Size + (NTASI_T6030_PAGE_SIZE - 1u)) & ~(size_t)(NTASI_T6030_PAGE_SIZE - 1u);
    if (alignedSz == 0u)
        alignedSz = NTASI_T6030_PAGE_SIZE;
    rawSz = alignedSz + NTASI_T6030_PAGE_SIZE;

    low.QuadPart = 0LL;
    high.QuadPart = (LONGLONG)((1ULL << 42) - 1ULL);
    boundary.QuadPart = 0LL;

    rawVa = MmAllocateContiguousMemorySpecifyCache(rawSz, low, high, boundary, MmNonCached);
    if (rawVa == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;

    rawPa = (uint64_t)MmGetPhysicalAddress(rawVa).QuadPart;
    alignedPa = (rawPa + (NTASI_T6030_PAGE_SIZE - 1ULL)) &
                ~(uint64_t)(NTASI_T6030_PAGE_SIZE - 1ULL);
    delta = (size_t)(alignedPa - rawPa);

    OutAlloc->RawVa = rawVa;
    OutAlloc->Va = (PUCHAR)rawVa + delta;
    OutAlloc->Phys = alignedPa;
    OutAlloc->Iova = 0ULL;
    OutAlloc->Size = alignedSz;

    RtlZeroMemory(OutAlloc->Va, alignedSz);
    __dsb(_ARM64_BARRIER_SY);

    State->DmaAllocs[State->DmaAllocCount++] = *OutAlloc;
    State->Status.DmaAllocCount = State->DmaAllocCount;
    return STATUS_SUCCESS;
}

static __forceinline uint64_t T6030DartTableDesc(uint64_t Phys)
{
    return ((Phys >> 4) & T6030_DART2_ADDR_MASK) | 1ULL;
}

static __forceinline uint64_t T6030DartLeafPte(uint64_t Phys)
{
    return (0xFFFULL << 40) | ((Phys >> 4) & T6030_DART2_ADDR_MASK) | 1ULL;
}

static VOID T6030DartFlushSid(PNTASI_AOP_T6030_STATE State, uint32_t Sid)
{
    PVOID dart = State->Mapped[NTASI_T6030_RES_DART];
    uint32_t t;
    uint32_t cmd = (State->DartVer >= 0x0202u)
                       ? ((1u << 20) | (1u << 8) | Sid)
                       : ((1u << 8) | Sid);

    __dsb(_ARM64_BARRIER_SY);
    for (t = 0u; t < 2000u; t++) {
        if ((T6030Rd32(dart, T6030_DART_TLB_CMD) & (1u << 31)) == 0u)
            break;
        KeStallExecutionProcessor(1u);
    }
    T6030Wr32(dart, T6030_DART_TLB_CMD, cmd);
    for (t = 0u; t < 2000u; t++) {
        if ((T6030Rd32(dart, T6030_DART_TLB_CMD) & (1u << 31)) == 0u)
            break;
        KeStallExecutionProcessor(1u);
    }
    if (State->DartVer >= 0x0202u &&
        (T6030Rd32(dart, T6030_DART_PARAMS2) & (1u << 4)) != 0u) {
        T6030Wr32(dart, T6030_DART_CTC_FLUSH, 0u);
    }
    __dsb(_ARM64_BARRIER_SY);
}

static NTSTATUS T6030DartInitStream(PNTASI_AOP_T6030_STATE State,
                                    NTASI_T6030_DART_STREAM *St,
                                    uint32_t Sid,
                                    uint64_t IovaBase)
{
    PVOID dart = State->Mapped[NTASI_T6030_RES_DART];
    NTASI_T6030_DMA_ALLOC l0;
    NTSTATUS status;

    RtlZeroMemory(St, sizeof(*St));
    St->Sid = Sid;
    St->NextIova = IovaBase;
    State->DartVer = T6030Rd32(dart, T6030_DART_PARAMS3) & 0xFFFFu;
    State->Status.DartVer = State->DartVer;

    status = T6030AllocAlignedDma(State, NTASI_T6030_PAGE_SIZE, &l0);
    if (!NT_SUCCESS(status))
        return status;

    St->L0Owned = TRUE;
    St->L0Phys = l0.Phys;
    St->L0Va = (volatile uint64_t *)l0.Va;

    T6030Wr32(dart, T6030_DART_STREAM_DISABLE, 1u << Sid);
    T6030Wr32(dart, T6030_DART_ERROR, 0xFFFFFFFFu);
    __dsb(_ARM64_BARRIER_SY);
    T6030Wr32(dart, T6030_DART_TTBR_BASE + 4u * Sid,
              (uint32_t)(((St->L0Phys >> 14) << 2) | 1u));
    T6030Wr32(dart, T6030_DART_TCR_BASE + 4u * Sid,
              T6030_DART_TCR_TRANSLATE | T6030_DART_TCR_FOUR_LEVEL);
    __dsb(_ARM64_BARRIER_SY);
    T6030Wr32(dart, T6030_DART_STREAM_ENABLE,
              T6030Rd32(dart, T6030_DART_STREAM_ENABLE) | (1u << Sid));
    T6030DartFlushSid(State, Sid);
    return STATUS_SUCCESS;
}

static NTSTATUS T6030DartMapPhysRange(PNTASI_AOP_T6030_STATE State,
                                      NTASI_T6030_DART_STREAM *St,
                                      uint64_t Iova,
                                      uint64_t Phys,
                                      size_t Size)
{
    size_t pages, i;
    NTSTATUS status;

    if (Size == 0u || ((Iova | Phys | (uint64_t)Size) & (NTASI_T6030_PAGE_SIZE - 1ULL)) != 0ULL)
        return STATUS_INVALID_PARAMETER;

    pages = Size / NTASI_T6030_PAGE_SIZE;
    for (i = 0u; i < pages; i++) {
        uint64_t va = Iova + (uint64_t)i * NTASI_T6030_PAGE_SIZE;
        uint64_t pa = Phys + (uint64_t)i * NTASI_T6030_PAGE_SIZE;
        uint32_t l0i = (uint32_t)((va >> 36) & 0x7FFu);
        uint32_t l1i = (uint32_t)((va >> 25) & 0x7FFu);
        uint32_t l2i = (uint32_t)((va >> 14) & 0x7FFu);
        volatile uint64_t *l1va = NULL;
        volatile uint64_t *l2va = NULL;
        uint32_t k;

        for (k = 0u; k < St->L1Count; k++) {
            if (St->L1L0Index[k] == l0i) {
                l1va = St->L1Va[k];
                break;
            }
        }
        if (l1va == NULL) {
            NTASI_T6030_DMA_ALLOC l1;
            if (St->L1Count >= NTASI_T6030_MAX_L1_TABLES)
                return STATUS_INSUFFICIENT_RESOURCES;
            status = T6030AllocAlignedDma(State, NTASI_T6030_PAGE_SIZE, &l1);
            if (!NT_SUCCESS(status))
                return status;
            St->L1L0Index[St->L1Count] = l0i;
            St->L1Phys[St->L1Count] = l1.Phys;
            St->L1Va[St->L1Count] = (volatile uint64_t *)l1.Va;
            St->L1Count++;
            St->L0Va[l0i] = T6030DartTableDesc(l1.Phys);
            l1va = (volatile uint64_t *)l1.Va;
        }

        for (k = 0u; k < St->L2Count; k++) {
            if (St->L2L0Index[k] == l0i && St->L2L1Index[k] == l1i) {
                l2va = St->L2Va[k];
                break;
            }
        }
        if (l2va == NULL) {
            NTASI_T6030_DMA_ALLOC l2;
            if (St->L2Count >= NTASI_T6030_MAX_L2_TABLES)
                return STATUS_INSUFFICIENT_RESOURCES;
            status = T6030AllocAlignedDma(State, NTASI_T6030_PAGE_SIZE, &l2);
            if (!NT_SUCCESS(status))
                return status;
            St->L2L0Index[St->L2Count] = l0i;
            St->L2L1Index[St->L2Count] = l1i;
            St->L2Phys[St->L2Count] = l2.Phys;
            St->L2Va[St->L2Count] = (volatile uint64_t *)l2.Va;
            St->L2Count++;
            l1va[l1i] = T6030DartTableDesc(l2.Phys);
            l2va = (volatile uint64_t *)l2.Va;
        }

        l2va[l2i] = T6030DartLeafPte(pa);
    }

    T6030DartFlushSid(State, St->Sid);
    return STATUS_SUCCESS;
}

static NTSTATUS T6030DartMapBuf(PNTASI_AOP_T6030_STATE State,
                                NTASI_T6030_DART_STREAM *St,
                                size_t Size,
                                NTASI_T6030_DMA_ALLOC *OutAlloc)
{
    NTSTATUS status;
    uint64_t baseIova;

    status = T6030AllocAlignedDma(State, Size, OutAlloc);
    if (!NT_SUCCESS(status))
        return status;

    baseIova = St->NextIova;
    St->NextIova += (uint64_t)OutAlloc->Size;
    OutAlloc->Iova = baseIova;

    return T6030DartMapPhysRange(State, St, baseIova, OutAlloc->Phys, OutAlloc->Size);
}

/* ======================================================================== */
/*  Live Aura EL2 ADT Parser (FW segs, DAPF, sensor cal, PDM2, HFDC)        */
/* ======================================================================== */

static BOOLEAN T6030ExtractLoc0Packet(const uint8_t *Prop, uint32_t PropLen,
                                      PNTASI_AOP_SENSOR_CAL_ENTRY Out)
{
    uint32_t at, count, i;

    if (PropLen < 4u || Prop[3] != 1u)
        return FALSE;
    count = Prop[2];
    at = 4u;
    for (i = 0u; i < count; i++) {
        uint32_t loc, len;
        if (at + 8u > PropLen)
            return FALSE;
        loc = T6030Le32(Prop + at);
        len = T6030Le32(Prop + at + 4u);
        if (len > PropLen - (at + 8u))
            return FALSE;
        if (loc == 0u) {
            if (len == 0u || len > NTASI_AOP_BROKER_CAL_MAX_BYTES)
                return FALSE;
            RtlCopyMemory(Out->Data, Prop + at + 8u, len);
            Out->Len = len;
            return TRUE;
        }
        at += 8u + len;
    }
    return FALSE;
}

static int T6030AdtPropCallback(const char *const *Path,
                                const uint32_t *PathLen,
                                uint32_t Depth,
                                const char *PropName,
                                const uint8_t *PropVal,
                                uint32_t PropSize,
                                uint32_t PropRawSize,
                                void *UserCtx)
{
    PNTASI_AOP_T6030_STATE st = (PNTASI_AOP_T6030_STATE)UserCtx;
    const char *nodeName = Path[Depth];
    uint32_t nodeNameLen = PathLen[Depth];
    BOOLEAN inAopNub = FALSE;
    uint32_t d;

    UNREFERENCED_PARAMETER(PropRawSize);

    for (d = 0u; d < Depth; d++) {
        if (AppleAdtStrEq(Path[d], PathLen[d], "iop-aop-nub")) {
            inAopNub = TRUE;
            break;
        }
    }

    if ((AppleAdtStrEq(nodeName, nodeNameLen, "aop") ||
         AppleAdtStrEq(nodeName, nodeNameLen, "iop-aop-nub")) &&
        AppleAdtStrEq(PropName, 32u, "segment-ranges") && (PropSize % 32u) == 0u) {
        uint32_t cnt = PropSize / 32u;
        uint32_t s;
        for (s = 0u; s < cnt && st->FwSegCount < NTASI_T6030_MAX_FW_SEGS; s++) {
            const uint8_t *e = PropVal + (size_t)s * 32u;
            uint64_t phys = AppleAdtRd64(e + 0u);
            uint64_t remap = AppleAdtRd64(e + 16u);
            uint32_t sz = AppleAdtRd32(e + 24u);
            if (phys >= 0x10000000000ULL && sz > 0u) {
                BOOLEAN dup = FALSE;
                ULONG k;
                for (k = 0u; k < st->FwSegCount; k++) {
                    if (st->FwSegs[k].Phys == phys && st->FwSegs[k].Remap == remap) {
                        dup = TRUE;
                        break;
                    }
                }
                if (!dup) {
                    st->FwSegs[st->FwSegCount].Phys = phys;
                    st->FwSegs[st->FwSegCount].Remap = remap;
                    st->FwSegs[st->FwSegCount].Size = sz;
                    st->FwSegCount++;
                }
            }
        }
    } else if (AppleAdtStrEq(nodeName, nodeNameLen, "dart-aop") &&
               AppleAdtStrEq(PropName, 32u, "dapf-instance-0") &&
               ((PropSize % 52u) == 0u || (PropSize % 56u) == 0u)) {
        uint32_t stride = ((PropSize % 52u) == 0u) ? 52u : 56u;
        uint32_t cnt = PropSize / stride;
        uint32_t s;
        for (s = 0u; s < cnt && st->DapfWinCount < NTASI_T6030_MAX_DAPF_WINS; s++) {
            const uint8_t *e = PropVal + (size_t)s * stride;
            uint64_t start = AppleAdtRd64(e + 0u);
            uint64_t end = AppleAdtRd64(e + 8u);
            if (start > 0ULL && end >= start && start < 0x10000000000ULL) {
                st->DapfWins[st->DapfWinCount].Start = start;
                st->DapfWins[st->DapfWinCount].End = end;
                st->DapfWinCount++;
            }
        }
    } else if (inAopNub && AppleAdtStrEq(nodeName, nodeNameLen, "accel")) {
        if (AppleAdtStrEq(PropName, 32u, "accel-range-intr-cal") &&
            T6030ExtractLoc0Packet(PropVal, PropSize, &st->AccelCal[0]))
            st->SensorCalMask |= (1u << 0);
        else if (AppleAdtStrEq(PropName, 32u, "accel-nominal-extr-cal") &&
                 T6030ExtractLoc0Packet(PropVal, PropSize, &st->AccelCal[1]))
            st->SensorCalMask |= (1u << 1);
        else if (AppleAdtStrEq(PropName, 32u, "accel-range-extr-cal") &&
                 T6030ExtractLoc0Packet(PropVal, PropSize, &st->AccelCal[2]))
            st->SensorCalMask |= (1u << 2);
    } else if (inAopNub && AppleAdtStrEq(nodeName, nodeNameLen, "gyro")) {
        if (AppleAdtStrEq(PropName, 32u, "gyro-range-intr-cal") &&
            T6030ExtractLoc0Packet(PropVal, PropSize, &st->GyroCal[0]))
            st->SensorCalMask |= (1u << 3);
        else if (AppleAdtStrEq(PropName, 32u, "gyro-nominal-extr-cal") &&
                 T6030ExtractLoc0Packet(PropVal, PropSize, &st->GyroCal[1]))
            st->SensorCalMask |= (1u << 4);
        else if (AppleAdtStrEq(PropName, 32u, "gyro-range-extr-cal") &&
                 T6030ExtractLoc0Packet(PropVal, PropSize, &st->GyroCal[2]))
            st->SensorCalMask |= (1u << 5);
    } else if (inAopNub && AppleAdtStrEq(nodeName, nodeNameLen, "audio-pdm2") && PropSize == 4u) {
        uint32_t v = AppleAdtRd32(PropVal);
        if (AppleAdtStrEq(PropName, 32u, "bytesPerSample")) {
            st->PdmBytesPerSample = v;
            st->AdtPdmFound = TRUE;
        } else if (AppleAdtStrEq(PropName, 32u, "clockSource")) {
            st->PdmClockSource = v;
        } else if (AppleAdtStrEq(PropName, 32u, "pdmFrequency")) {
            st->PdmFrequency = v;
        } else if (AppleAdtStrEq(PropName, 32u, "pdmcFrequency")) {
            st->PdmcFrequency = v;
        } else if (AppleAdtStrEq(PropName, 32u, "slowClockSpeed")) {
            st->PdmSlowClockSpeed = v;
        } else if (AppleAdtStrEq(PropName, 32u, "fastClockSpeed")) {
            st->PdmFastClockSpeed = v;
        } else if (AppleAdtStrEq(PropName, 32u, "channelPolaritySelect")) {
            st->PdmChannelPolarity = v;
        } else if (AppleAdtStrEq(PropName, 32u, "channelPhaseSelect")) {
            st->PdmChannelPhase = v;
        } else if (AppleAdtStrEq(PropName, 32u, "micTurnOnTimeMs")) {
            st->PdmMicTurnOnMs = v;
        } else if (AppleAdtStrEq(PropName, 32u, "micSettleTimeMs")) {
            st->PdmMicSettleMs = v;
        }
    } else if (inAopNub && AppleAdtStrEq(nodeName, nodeNameLen, "hfdc-2400000")) {
        if (AppleAdtStrEq(PropName, 32u, "latency") && PropSize == 4u) {
            st->HfdcLatency = AppleAdtRd32(PropVal);
        } else if (AppleAdtStrEq(PropName, 32u, "ratios") && PropSize >= 3u) {
            st->HfdcRatios[0] = PropVal[0];
            st->HfdcRatios[1] = PropVal[1];
            st->HfdcRatios[2] = PropVal[2];
            st->HfdcRatios[3] = 0u;
        } else if (AppleAdtStrEq(PropName, 32u, "filterLengths") && PropSize == 4u) {
            st->HfdcFilterLengths = AppleAdtRd32(PropVal);
        } else if (AppleAdtStrEq(PropName, 32u, "coefficients") &&
                   PropSize >= 8u && PropSize <= NTASI_T6030_HFDC_MAX_ADT_BYTES) {
            RtlCopyMemory(st->HfdcCoeffs, PropVal, PropSize);
            st->HfdcCoeffBytes = PropSize;
            st->AdtHfdcFound = TRUE;
        }
    }

    return 1;
}

static VOID T6030LoadAdtData(PNTASI_AOP_T6030_STATE State)
{
    PHYSICAL_ADDRESS pa;
    PVOID va;
    uint32_t chipId = 0u;
    SIZE_T mapBytes;

    /* Reasonable J514s defaults in case any scalar property is omitted */
    State->PdmBytesPerSample = 3u;
    State->PdmClockSource = NTASI_AOP_PDM_CLOCK_SOURCE;
    State->PdmFrequency = 2400000u;
    State->PdmcFrequency = 24000000u;
    State->PdmSlowClockSpeed = 24000000u;
    State->PdmFastClockSpeed = 24000000u;
    State->PdmChannelPolarity = 256u;
    State->PdmChannelPhase = 0u;
    State->PdmMicTurnOnMs = 20u;
    State->PdmMicSettleMs = 50u;

    pa.QuadPart = (LONGLONG)APPLE_ADT_AURA_EL2_PA;
    /* Aura EL2 maps ADT as Normal WB in Stage-2; PAGE_READONLY avoids RWX mappings. */
    va = MmMapIoSpaceEx(pa, APPLE_ADT_PROBE_BYTES, PAGE_READONLY);
    if (va == NULL)
        return;
    chipId = AppleAdtDetectChipId((const uint8_t *)va, APPLE_ADT_PROBE_BYTES);
    MmUnmapIoSpace(va, APPLE_ADT_PROBE_BYTES);

    mapBytes = (chipId != 0u) ? AppleAdtMapBytesForChip(chipId) : APPLE_ADT_MAP_BYTES_LARGE;
    va = MmMapIoSpaceEx(pa, mapBytes, PAGE_READONLY);
    if (va == NULL)
        return;

    (VOID)AppleAdtWalkProps((const uint8_t *)va, (uint32_t)mapBytes, T6030AdtPropCallback, State);
    MmUnmapIoSpace(va, mapBytes);

    State->Status.FwSegCount = State->FwSegCount;
    State->Status.DapfWinCount = State->DapfWinCount;
    State->Status.AdtPdmFound = State->AdtPdmFound ? 1u : 0u;
    State->Status.AdtHfdcFound = State->AdtHfdcFound ? 1u : 0u;
    State->Status.HfdcCoeffBytes = State->HfdcCoeffBytes;
    State->Status.SensorCalMask = State->SensorCalMask;
}

/* ======================================================================== */
/*  AOP SRAM Bootargs Patching (32-bit aligned MMIO)                        */
/* ======================================================================== */

static NTSTATUS T6030PatchSramBootargs(PNTASI_AOP_T6030_STATE State,
                                       uint64_t Ec0p, uint64_t Ed0p)
{
    PVOID sram = State->Mapped[NTASI_T6030_RES_SRAM];
    SIZE_T sramLen = State->MappedLength[NTASI_T6030_RES_SRAM];
    uint32_t off, sz, start, end, wordCount, i, idx;
    uint8_t *buf;
    uint8_t *argBytes;

    if (sram == NULL || sramLen < 0x400u)
        return STATUS_DEVICE_CONFIGURATION_ERROR;

    off = T6030Rd32(sram, T6030_SRAM_BOOTARGS_OFF);
    sz = T6030Rd32(sram, T6030_SRAM_BOOTARGS_SIZE);
    if (off == 0u || sz == 0u || sz > 0x2000u || off >= sramLen || sz > sramLen - off)
        return STATUS_DEVICE_CONFIGURATION_ERROR;

    start = off & ~3u;
    end = (off + sz + 3u) & ~3u;
    if (end > sramLen)
        return STATUS_DEVICE_CONFIGURATION_ERROR;

    wordCount = (end - start) / 4u;
    buf = (uint8_t *)ExAllocatePool2(POOL_FLAG_NON_PAGED, end - start, NTASI_T6030_POOL_TAG);
    if (buf == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;

    for (i = 0u; i < wordCount; i++)
        T6030PutLe32(buf + i * 4u, T6030Rd32(sram, start + i * 4u));

    argBytes = buf + (off - start);
    idx = 0u;
    while (idx + 8u <= sz) {
        uint32_t key = T6030Le32(argBytes + idx);
        uint32_t len = T6030Le32(argBytes + idx + 4u);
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
            for (b = 0u; b < len; b++)
                argBytes[idx + b] = (uint8_t)((val >> (8u * b)) & 0xFFu);
        }
        idx += len;
    }

    for (i = 0u; i < wordCount; i++)
        T6030Wr32(sram, start + i * 4u, T6030Le32(buf + i * 4u));
    __dsb(_ARM64_BARRIER_SY);
    ExFreePoolWithTag(buf, NTASI_T6030_POOL_TAG);
    return STATUS_SUCCESS;
}

/* ======================================================================== */
/*  ASC Mailbox + RTKit + AFK EPIC v2 Transport (under CtrlLock)            */
/* ======================================================================== */

static BOOLEAN T6030MboxRecv(PNTASI_AOP_T6030_STATE State, UCHAR *OutEp, ULONGLONG *OutMsg)
{
    PVOID asc = State->Mapped[NTASI_T6030_RES_ASC];
    ULONGLONG m0, m1;

    if ((T6030Rd32(asc, T6030_MBOX_I2A_CTRL) & T6030_MBOX_EMPTY_BIT) != 0u)
        return FALSE;
    m0 = T6030Rd64(asc, T6030_MBOX_RECV0);
    m1 = T6030Rd64(asc, T6030_MBOX_RECV1);
    *OutEp = (UCHAR)(m1 & 0xFFu);
    *OutMsg = m0;
    return TRUE;
}

static VOID T6030MboxSend(PNTASI_AOP_T6030_STATE State, UCHAR Ep, ULONGLONG Msg)
{
    PVOID asc = State->Mapped[NTASI_T6030_RES_ASC];
    ULONG t;

    for (t = 0u; t < 50000u; t++) {
        if ((T6030Rd32(asc, T6030_MBOX_A2I_CTRL) & T6030_MBOX_FULL_BIT) == 0u)
            break;
        KeStallExecutionProcessor(1u);
    }
    T6030Wr64(asc, T6030_MBOX_SEND0, Msg);
    T6030Wr64(asc, T6030_MBOX_SEND1, (ULONGLONG)Ep);
}

static VOID T6030DrainAfkRx(PNTASI_AOP_T6030_STATE State, UCHAR Ep)
{
    NTASI_T6030_AFK_EP *slot;
    PUCHAR ringHdr, base;
    uint32_t rptr, wptr, budget;

    if (Ep < NTASI_T6030_AFK_EP_FIRST ||
        Ep >= NTASI_T6030_AFK_EP_FIRST + NTASI_T6030_AFK_EP_COUNT)
        return;
    slot = &State->Afk[Ep - NTASI_T6030_AFK_EP_FIRST];
    if (!slot->HasRx || slot->BufVa == NULL || slot->RxBufSz < 32u || slot->RxBlk == 0u)
        return;

    ringHdr = slot->BufVa + slot->RxOff;
    base = ringHdr + 3u * slot->RxBlk;
    __dmb(_ARM64_BARRIER_ISHLD);
    rptr = *(volatile uint32_t *)(ringHdr + slot->RxBlk);
    wptr = *(volatile uint32_t *)(ringHdr + 2u * slot->RxBlk);

    budget = 128u;
    while (rptr != wptr && budget > 0u) {
        uint32_t magic, size, chan, entry, nextPtr;
        const uint8_t *payload;
        budget--;

        if (rptr > slot->RxBufSz - 16u)
            break;
        magic = T6030Le32(base + rptr);
        size = T6030Le32(base + rptr + 4u);
        chan = T6030Le32(base + rptr + 8u);
        if (magic != T6030_QE_MAGIC1 && magic != T6030_QE_MAGIC2) {
            State->Status.AfkDrainBadMagic++;
            if (State->Status.AfkFirstBadWord == 0u)
                State->Status.AfkFirstBadWord = magic;
            break;
        }
        State->Status.AfkDrainEntries++;

        if (size > slot->RxBufSz - 16u)
            break;
        entry = (size > slot->RxBufSz - 16u - rptr) ? 0u : rptr;
        if (entry == 0u && rptr != 0u) {
            magic = T6030Le32(base);
            size = T6030Le32(base + 4u);
            chan = T6030Le32(base + 8u);
            if (magic != T6030_QE_MAGIC1 && magic != T6030_QE_MAGIC2)
                break;
            if (size > slot->RxBufSz - 16u)
                break;
        }
        if (entry > slot->RxBufSz - 16u || size > slot->RxBufSz - 16u - entry)
            break;

        payload = base + entry + 16u;
        {
            uint32_t adv = entry + 16u + size;
            if (adv > UINT32_MAX - (slot->RxBlk - 1u))
                nextPtr = 0u;
            else
                nextPtr = (adv + slot->RxBlk - 1u) & ~(slot->RxBlk - 1u);
            if (nextPtr >= slot->RxBufSz)
                nextPtr = 0u;
        }

        if (size >= T6030_EPIC_HDR_LEN) {
            uint8_t cat = payload[21];
            uint16_t sub = T6030Le16(payload + 22u);
            const uint8_t *data = payload + T6030_EPIC_HDR_LEN;
            uint32_t dataLen = size - T6030_EPIC_HDR_LEN;

            if (cat == T6030_EPIC_CAT_REPORT && sub == T6030_EPIC_SUB_STD_SVC && dataLen >= 44u) {
                uint32_t sc = T6030Le32(data + 32u);
                ULONG k;
                BOOLEAN dup = FALSE;
                char nameBuf[32];

                RtlZeroMemory(nameBuf, sizeof(nameBuf));
                for (k = 0u; k < 20u && data[k] != 0u; k++)
                    nameBuf[k] = (char)data[k];

                for (k = 0u; k < State->BrokerServiceCount; k++) {
                    if (State->BrokerServices[k].Ep == Ep &&
                        State->BrokerServices[k].Chan == sc) {
                        dup = TRUE;
                        break;
                    }
                }
                if (!dup && State->BrokerServiceCount < NTASI_AOP_BROKER_MAX_SERVICES) {
                    PNTASI_AOP_SENSOR_SVC_ENTRY se =
                        &State->BrokerServices[State->BrokerServiceCount++];
                    RtlZeroMemory(se, sizeof(*se));
                    se->Ep = Ep;
                    se->Chan = sc;
                    RtlCopyMemory(se->Name, nameBuf, sizeof(nameBuf));
                    State->Status.TotalServices = State->BrokerServiceCount;
                }

                if (strcmp(nameBuf, "aop-audio") == 0) {
                    State->AudioEp = Ep;
                    State->AudioChannel = sc;
                    State->AudioServiceFound = TRUE;
                    State->Status.AudioServiceFound = 1u;
                    State->Status.AudioEp = Ep;
                    State->Status.AudioChannel = sc;
                    State->Status.AudioTxBufSz = slot->TxBufSz;
                    State->Status.AudioRxBufSz = slot->RxBufSz;
                }
            } else if (cat == T6030_EPIC_CAT_REPORT &&
                       (sub == T6030_EPIC_SUB_FAKEHID ||
                        sub == T6030_EPIC_SUB_ACCEL ||
                        sub == T6030_EPIC_SUB_GYRO)) {
                ULONG slotIdx;
                ULONG copyLen = (dataLen < NTASI_AOP_BROKER_REPORT_MAX_BYTES)
                                    ? dataLen
                                    : NTASI_AOP_BROKER_REPORT_MAX_BYTES;
                if (State->SensorReportCount >= NTASI_AOP_BROKER_MAX_REPORTS) {
                    slotIdx = State->SensorReportHead;
                    State->SensorReportHead =
                        (State->SensorReportHead + 1u) % NTASI_AOP_BROKER_MAX_REPORTS;
                } else {
                    slotIdx = (State->SensorReportHead + State->SensorReportCount) %
                              NTASI_AOP_BROKER_MAX_REPORTS;
                    State->SensorReportCount++;
                }
                State->SensorReports[slotIdx].Ep = Ep;
                State->SensorReports[slotIdx].Reserved0 = 0u;
                State->SensorReports[slotIdx].Subtype = sub;
                State->SensorReports[slotIdx].Chan = chan;
                State->SensorReports[slotIdx].Len = copyLen;
                if (copyLen > 0u)
                    RtlCopyMemory(State->SensorReports[slotIdx].Data, data, copyLen);
            } else if (cat == T6030_EPIC_CAT_REPLY) {
                ULONG rc = (dataLen >= 4u) ? T6030Le32(data) : 0xFFFFFFFFu;
                ULONG extraLen = (dataLen > 4u) ? (dataLen - 4u) : 0u;

                if (State->AudioServiceFound && Ep == State->AudioEp && chan == State->AudioChannel) {
                    State->AudioReplyReceived = TRUE;
                    State->AudioReplyRc = rc;
                    State->AudioReplyExtraLen =
                        (extraLen < sizeof(State->AudioReplyExtra))
                            ? extraLen
                            : (ULONG)sizeof(State->AudioReplyExtra);
                    if (State->AudioReplyExtraLen > 0u)
                        RtlCopyMemory(State->AudioReplyExtra, data + 4u,
                                      State->AudioReplyExtraLen);
                } else {
                    State->BrokerReplyReceived = TRUE;
                    State->BrokerReplyEp = Ep;
                    State->BrokerReplyChan = chan;
                    State->BrokerReplySub = sub;
                    State->BrokerReplyRc = rc;
                    State->BrokerReplyExtraLen =
                        (extraLen < sizeof(State->BrokerReplyExtra))
                            ? extraLen
                            : (ULONG)sizeof(State->BrokerReplyExtra);
                    if (State->BrokerReplyExtraLen > 0u)
                        RtlCopyMemory(State->BrokerReplyExtra, data + 4u,
                                      State->BrokerReplyExtraLen);
                }
            }
        }

        rptr = nextPtr;
        __dsb(_ARM64_BARRIER_SY);
        *(volatile uint32_t *)(ringHdr + slot->RxBlk) = rptr;
        __dsb(_ARM64_BARRIER_SY);
        wptr = *(volatile uint32_t *)(ringHdr + 2u * slot->RxBlk);
    }
}

static VOID T6030HandleMboxMsg(PNTASI_AOP_T6030_STATE State, UCHAR Ep, ULONGLONG Msg)
{
    if (Ep == 0u) {
        UCHAR ty = (UCHAR)((Msg >> 52) & 0xFFu);
        if (ty == 1u) {
            uint16_t maxv = (uint16_t)((Msg >> 16) & 0xFFFFu);
            uint16_t v = (maxv < 12u) ? maxv : 12u;
            T6030MboxSend(State, 0u, (2ULL << 52) | ((ULONGLONG)v << 16) | v);
        } else if (ty == 8u) {
            uint32_t baseIdx = (uint32_t)((Msg >> 32) & 7u);
            BOOLEAN isLast = ((Msg & (1ULL << 51)) != 0ULL);
            if (baseIdx < 2u) {
                State->RtkEpBitmap |= ((Msg & 0xFFFFFFFFULL) << (baseIdx * 32u));
                State->Status.RtkEpBitmap = State->RtkEpBitmap;
            }
            T6030MboxSend(State, 0u, (8ULL << 52) | ((ULONGLONG)baseIdx << 32) |
                                     (isLast ? (1ULL << 51) : 1ULL));
            if (isLast) {
                static const UCHAR sysEps[] = { 1u, 2u, 3u, 4u, 8u, 10u };
                ULONG k;
                for (k = 0u; k < RTL_NUMBER_OF(sysEps); k++) {
                    if ((State->RtkEpBitmap & (1ULL << sysEps[k])) != 0ULL)
                        T6030MboxSend(State, 0u,
                                      (5ULL << 52) | ((ULONGLONG)sysEps[k] << 32) | 2ULL);
                }
            }
        } else if (ty == 7u) {
            if ((Msg & 0xFFu) == 0x20u)
                T6030MboxSend(State, 0u, (0xBULL << 52) | 0x20ULL);
        } else if (ty == 0xBu) {
            if ((Msg & 0xFFu) == 0x20u) {
                State->RtkApReady = TRUE;
                State->Status.RtkApReady = 1u;
            }
        }
    } else if (Ep == 8u) {
        UCHAR ty = (UCHAR)((Msg >> 56) & 0xFFu);
        if (ty == 1u) {
            uint64_t sz = (Msg >> 36) & 0xFFFFFULL;
            uint64_t iova = (Msg & 0xFFFFFFFFFULL) << 12;
            if (iova == 0ULL) {
                NTASI_T6030_DMA_ALLOC buf;
                size_t bytes = (size_t)((sz > NTASI_T6030_PAGE_SIZE) ? sz : NTASI_T6030_PAGE_SIZE);
                if (NT_SUCCESS(T6030DartMapBuf(State, &State->Dart0, bytes, &buf)))
                    T6030MboxSend(State, 8u, (1ULL << 56) | (sz << 36) | (buf.Iova >> 12));
            } else {
                T6030MboxSend(State, 8u, Msg);
            }
        } else if (ty == 2u) {
            T6030MboxSend(State, 8u, Msg);
        }
    } else if (Ep >= 1u && Ep <= 4u) {
        UCHAR ty = (UCHAR)((Msg >> 52) & 0xFFu);
        if (ty == 1u) {
            if ((Msg & ((1ULL << 44) - 1ULL)) == 0ULL) {
                size_t sz = (size_t)(((Msg >> 44) & 0xFFu) << 12);
                NTASI_T6030_DMA_ALLOC buf;
                size_t bytes = (sz > NTASI_T6030_PAGE_SIZE) ? sz : NTASI_T6030_PAGE_SIZE;
                if (NT_SUCCESS(T6030DartMapBuf(State, &State->Dart0, bytes, &buf)))
                    T6030MboxSend(State, Ep,
                                  (1ULL << 52) | (((ULONGLONG)(sz >> 12)) << 44) | buf.Iova);
            } else {
                T6030MboxSend(State, Ep, Msg);
            }
        } else if ((Ep == 4u && (ty == 0x8u || ty == 0xCu)) || (Ep == 2u && ty == 5u)) {
            T6030MboxSend(State, Ep, Msg);
        }
    } else if (Ep >= NTASI_T6030_AFK_EP_FIRST &&
               Ep < NTASI_T6030_AFK_EP_FIRST + NTASI_T6030_AFK_EP_COUNT) {
        uint16_t opc = (uint16_t)(Msg >> 48);
        ULONG epBit = 1u << (Ep - NTASI_T6030_AFK_EP_FIRST);
        NTASI_T6030_AFK_EP *slot = &State->Afk[Ep - NTASI_T6030_AFK_EP_FIRST];
        if (opc == 0x80u) {
            State->Status.AfkInitSeenMask |= epBit;
            T6030MboxSend(State, Ep, 0xA0ULL << 48);
        } else if (opc == 0x89u) {
            size_t sz = (size_t)(((Msg >> 16) & 0xFFFFu) * 0x40u);
            NTASI_T6030_DMA_ALLOC buf;
            State->Status.AfkGetBufMask |= epBit;
            if ((ULONG)sz > State->Status.AfkMaxGetBufSz)
                State->Status.AfkMaxGetBufSz = (ULONG)sz;
            if (sz > 0u && NT_SUCCESS(T6030DartMapBuf(State, &State->Dart0, sz, &buf))) {
                slot->BufIova = buf.Iova;
                slot->BufVa = buf.Va;
                slot->BufSize = buf.Size;
                T6030MboxSend(State, Ep, (0xA1ULL << 48) | buf.Iova);
            } else {
                State->Status.AfkGetBufFailMask |= epBit;
            }
        } else if (opc == 0x8Au || opc == 0x8Bu) {
            uint32_t sz = (uint32_t)(((Msg >> 16) & 0xFFFFu) * 0x40u);
            uint32_t off = (uint32_t)(((Msg >> 32) & 0xFFFFu) * 0x40u);
            if (slot->BufVa != NULL &&
                off <= slot->BufSize &&
                sz >= 4u &&
                sz <= slot->BufSize - off) {
                uint32_t bufsz = *(volatile uint32_t *)(slot->BufVa + off);
                uint32_t blk = (sz > bufsz) ? ((sz - bufsz) / 3u) : 0u;
                if (bufsz >= 32u &&
                    blk >= 4u &&
                    (blk & (blk - 1u)) == 0u &&
                    blk <= (sz - bufsz) / 3u) {
                    if (opc == 0x8Au) {
                        slot->TxOff = off; slot->TxBlk = blk; slot->TxBufSz = bufsz; slot->HasTx = TRUE;
                    } else {
                        slot->RxOff = off; slot->RxBlk = blk; slot->RxBufSz = bufsz; slot->HasRx = TRUE;
                    }
                    if (slot->HasTx && slot->HasRx && !slot->Started) {
                        slot->Started = TRUE;
                        State->Status.AfkStartedMask |= epBit;
                        T6030MboxSend(State, Ep, 0xA3ULL << 48);
                    }
                }
            }
        } else if (opc == 0x85u) {
            State->Status.AfkRecvMask |= epBit;
            State->Status.AfkTotalRxMsgs++;
            T6030DrainAfkRx(State, Ep);
        }
    }
}

static VOID T6030PumpOnce(PNTASI_AOP_T6030_STATE State)
{
    UCHAR ep = 0u;
    ULONGLONG msg = 0ULL;
    ULONG lim = 128u;

    while (lim-- > 0u && T6030MboxRecv(State, &ep, &msg))
        T6030HandleMboxMsg(State, ep, msg);
}

/* Send synchronous EPIC v2 NOTIFY on any AFK endpoint (caller holds CtrlLock). */
static BOOLEAN T6030SendEpicV2SyncLocked(PNTASI_AOP_T6030_STATE State,
                                         UCHAR Ep,
                                         ULONG Chan,
                                         USHORT Subtype,
                                         const uint8_t *Body,
                                         ULONG BodyLen,
                                         BOOLEAN IsAudioCall,
                                         ULONG TimeoutMs)
{
    NTASI_T6030_AFK_EP *slot;
    PUCHAR ringHdr, base;
    uint32_t wptr, totalPayload, entry, nextPtr, waited;
    uint8_t qeh[16];
    uint8_t ehdr[T6030_EPIC_HDR_LEN];

    if (Ep < NTASI_T6030_AFK_EP_FIRST ||
        Ep >= NTASI_T6030_AFK_EP_FIRST + NTASI_T6030_AFK_EP_COUNT)
        return FALSE;
    slot = &State->Afk[Ep - NTASI_T6030_AFK_EP_FIRST];
    if (!slot->HasTx || slot->BufVa == NULL ||
        slot->TxBufSz < 64u || slot->TxBlk == 0u)
        return FALSE;

    if (BodyLen > slot->TxBufSz - 16u - T6030_EPIC_HDR_LEN)
        return FALSE;
    totalPayload = T6030_EPIC_HDR_LEN + BodyLen;

    ringHdr = slot->BufVa + slot->TxOff;
    base = ringHdr + 3u * slot->TxBlk;
    wptr = *(volatile uint32_t *)(ringHdr + 2u * slot->TxBlk);

    RtlZeroMemory(ehdr, sizeof(ehdr));
    ehdr[0] = 2u; /* EPIC version = 2 */
    T6030PutLe16(ehdr + 1u, slot->Seq++);
    T6030PutLe32(ehdr + 16u, BodyLen);
    ehdr[20] = 2u; /* EPIC v2 sub_version */
    ehdr[21] = T6030_EPIC_CAT_NOTIFY;
    T6030PutLe16(ehdr + 22u, Subtype);
    T6030PutLe16(ehdr + 24u, 1u); /* tag = 1 (v2 offset 0x18) */
    T6030PutLe32(ehdr + 36u, 0u); /* inline_len = 0 */

    T6030PutLe32(qeh + 0u, T6030_QE_MAGIC1);
    T6030PutLe32(qeh + 4u, totalPayload);
    T6030PutLe32(qeh + 8u, Chan);
    T6030PutLe32(qeh + 12u, 0u);

    entry = wptr;
    if (entry > slot->TxBufSz - 16u - totalPayload) {
        /* Mirror QE header at current wptr so AOP firmware rewinds cleanly to 0 */
        if (wptr <= slot->TxBufSz - 16u)
            RtlCopyMemory(base + wptr, qeh, 16u);
        entry = 0u;
    }
    RtlCopyMemory(base + entry, qeh, 16u);
    RtlCopyMemory(base + entry + 16u, ehdr, T6030_EPIC_HDR_LEN);
    if (BodyLen > 0u && Body != NULL)
        RtlCopyMemory(base + entry + 16u + T6030_EPIC_HDR_LEN, Body, BodyLen);

    {
        uint32_t adv = entry + 16u + totalPayload;
        if (adv > UINT32_MAX - (slot->TxBlk - 1u))
            nextPtr = 0u;
        else
            nextPtr = (adv + slot->TxBlk - 1u) & ~(slot->TxBlk - 1u);
        if (nextPtr >= slot->TxBufSz)
            nextPtr = 0u;
    }

    if (IsAudioCall)
        State->AudioReplyReceived = FALSE;
    else
        State->BrokerReplyReceived = FALSE;

    __dsb(_ARM64_BARRIER_SY);
    *(volatile uint32_t *)(ringHdr + 2u * slot->TxBlk) = nextPtr;
    __dsb(_ARM64_BARRIER_SY);
    T6030MboxSend(State, Ep, (0xA2ULL << 48) | nextPtr);

    for (waited = 0u; waited < TimeoutMs; waited += 2u) {
        T6030PumpOnce(State);
        if (IsAudioCall) {
            if (State->AudioReplyReceived)
                return TRUE;
        } else {
            if (State->BrokerReplyReceived && State->BrokerReplyEp == Ep &&
                State->BrokerReplyChan == Chan)
                return TRUE;
        }
        T6030SleepMs(2u);
    }
    return FALSE;
}

static NTSTATUS T6030AudioCallLocked(PNTASI_AOP_T6030_STATE State,
                                     const uint8_t *Body, ULONG BodyLen,
                                     PULONG OutRc)
{
    if (OutRc != NULL)
        *OutRc = 0xFFFFFFFFu;
    if (!State->AudioServiceFound)
        return STATUS_DEVICE_NOT_READY;

    if (!T6030SendEpicV2SyncLocked(State, State->AudioEp, State->AudioChannel,
                                   T6030_EPIC_SUB_WRAPPED_CALL, Body, BodyLen,
                                   TRUE, 500u))
        return STATUS_IO_TIMEOUT;

    if (OutRc != NULL)
        *OutRc = State->AudioReplyRc;
    return (State->AudioReplyRc == 0u) ? STATUS_SUCCESS : STATUS_UNSUCCESSFUL;
}

/* ======================================================================== */
/*  HFDC-2400000 AOP Audio Configuration & Power Walk                       */
/* ======================================================================== */

static VOID T6030BuildHfdcPdmConfig(PNTASI_AOP_T6030_STATE State,
                                    uint8_t *Out, ULONG OutLen)
{
    RtlZeroMemory(Out, OutLen);
    T6030PutLe32(Out + 0x00u, State->PdmBytesPerSample);
    T6030PutLe32(Out + 0x04u, State->PdmClockSource);
    T6030PutLe32(Out + 0x08u, State->PdmFrequency);
    T6030PutLe32(Out + 0x0Cu, State->PdmcFrequency);
    T6030PutLe32(Out + 0x10u, State->PdmSlowClockSpeed);
    T6030PutLe32(Out + 0x14u, State->PdmFastClockSpeed);
    T6030PutLe32(Out + 0x18u, State->PdmChannelPolarity);
    /* 0x1C..0x211 stay zero for HFDC (channelPhase=0, latency=0, ratios=0,
     * filterLengths=0, coeff_bulk=0, coefficients[120]=0). */
    if (State->PdmChannelPhase != 0u)
        T6030PutLe32(Out + 0x1Du, State->PdmChannelPhase);
    T6030PutLe32(Out + 0x212u, 1u); /* micTurnOnTimeValid */
    T6030PutLe32(Out + 0x216u, State->PdmMicTurnOnMs);
    T6030PutLe32(Out + 0x22Au, 1u); /* micSettleTimeValid */
    T6030PutLe32(Out + 0x22Eu, State->PdmMicSettleMs);
}

static NTSTATUS T6030AudioConfigureLocked(PNTASI_AOP_T6030_STATE State)
{
    static const uint32_t attachDevs[4] = {
        NTASI_AOP_DEV_HPAI,
        NTASI_AOP_DEV_LPAI,
        NTASI_AOP_DEV_PDM0,
        NTASI_T6030_DEV_LILB,
    };
    uint8_t msg[NTASI_AOP_SET_PROP_PROLOGUE + NTASI_AOP_PDM_CONFIG_LEN];
    size_t msgLen = 0u;
    ULONG i, rc = 0xFFFFFFFFu;
    NTSTATUS status;

    if (!State->AudioServiceFound || !State->AdtHfdcFound || State->HfdcCoeffBytes == 0u)
        return STATUS_DEVICE_CONFIGURATION_ERROR;

    /* 1. Attach hpai, lpai, pdm0, lilb (exact aop_audio.py HFDC sequence) */
    for (i = 0u; i < 4u; i++) {
        if (ntasi_aop_build_attach_device(attachDevs[i], msg, sizeof(msg), &msgLen) != NTASI_AOP_OK)
            return STATUS_INTERNAL_ERROR;
        status = T6030AudioCallLocked(State, msg, (ULONG)msgLen, &rc);
        State->Status.AttachRc[i] = rc;
        if (!NT_SUCCESS(status)) {
            T6030_LOG(DPFLTR_ERROR_LEVEL, "AttachDevice[%u] failed st=0x%08x rc=0x%08x",
                      i, status, rc);
            return status;
        }
    }

    /* 2. SetDeviceProp('lpai', 301, {7, 7, 1, 7}) */
    if (ntasi_aop_build_lpai_message(msg, sizeof(msg), &msgLen) != NTASI_AOP_OK)
        return STATUS_INTERNAL_ERROR;
    status = T6030AudioCallLocked(State, msg, (ULONG)msgLen, &rc);
    State->Status.LpaiCfgRc = rc;
    if (!NT_SUCCESS(status)) {
        T6030_LOG(DPFLTR_ERROR_LEVEL, "lpai/301 failed st=0x%08x rc=0x%08x", status, rc);
        return status;
    }

    /* 3. SetDeviceProp('pdm0', 200, PDMConfig) -- try 631 B then 632 B */
    {
        uint8_t pdmPayload[NTASI_AOP_PDM_CONFIG_LEN];
        T6030BuildHfdcPdmConfig(State, pdmPayload, sizeof(pdmPayload));

        if (ntasi_aop_build_set_prop(NTASI_AOP_DEV_PDM0, NTASI_AOP_PROP_PDM_CONFIG,
                                     pdmPayload, 631u, msg, sizeof(msg), &msgLen) != NTASI_AOP_OK)
            return STATUS_INTERNAL_ERROR;
        status = T6030AudioCallLocked(State, msg, (ULONG)msgLen, &rc);
        if (!NT_SUCCESS(status)) {
            if (ntasi_aop_build_set_prop(NTASI_AOP_DEV_PDM0, NTASI_AOP_PROP_PDM_CONFIG,
                                         pdmPayload, NTASI_AOP_PDM_CONFIG_LEN,
                                         msg, sizeof(msg), &msgLen) == NTASI_AOP_OK) {
                status = T6030AudioCallLocked(State, msg, (ULONG)msgLen, &rc);
            }
        }
        State->Status.PdmCfgRc = rc;
        if (!NT_SUCCESS(status)) {
            T6030_LOG(DPFLTR_ERROR_LEVEL, "pdm0/200 failed st=0x%08x rc=0x%08x", status, rc);
            return status;
        }
    }

    /* 4. SetDeviceProp('pdm0', 212, HFDecimatorConfig) -- heap allocated (8252 B) */
    {
        ULONG hfdcMsgCap = NTASI_AOP_SET_PROP_PROLOGUE + NTASI_T6030_HFDC_CONFIG_LEN;
        uint8_t *hfdcPayload = (uint8_t *)ExAllocatePool2(POOL_FLAG_NON_PAGED,
                                                          NTASI_T6030_HFDC_CONFIG_LEN,
                                                          NTASI_T6030_POOL_TAG);
        uint8_t *hfdcMsg = (uint8_t *)ExAllocatePool2(POOL_FLAG_NON_PAGED,
                                                      hfdcMsgCap,
                                                      NTASI_T6030_POOL_TAG);
        if (hfdcPayload == NULL || hfdcMsg == NULL) {
            if (hfdcPayload != NULL) ExFreePoolWithTag(hfdcPayload, NTASI_T6030_POOL_TAG);
            if (hfdcMsg != NULL) ExFreePoolWithTag(hfdcMsg, NTASI_T6030_POOL_TAG);
            return STATUS_INSUFFICIENT_RESOURCES;
        }

        RtlZeroMemory(hfdcPayload, NTASI_T6030_HFDC_CONFIG_LEN);
        T6030PutLe32(hfdcPayload + 0x00u, State->HfdcLatency);
        hfdcPayload[0x04u] = State->HfdcRatios[0];
        hfdcPayload[0x05u] = State->HfdcRatios[1];
        hfdcPayload[0x06u] = State->HfdcRatios[2];
        hfdcPayload[0x07u] = 0u;
        T6030PutLe32(hfdcPayload + 0x08u, State->HfdcFilterLengths);
        T6030PutLe32(hfdcPayload + 0x0Cu, NTASI_T6030_HFDC_COEFF_SLOTS);
        RtlCopyMemory(hfdcPayload + 0x10u, State->HfdcCoeffs, State->HfdcCoeffBytes);

        if (ntasi_aop_build_set_prop(NTASI_AOP_DEV_PDM0, NTASI_T6030_PROP_HFDECIMATOR,
                                     hfdcPayload, NTASI_T6030_HFDC_CONFIG_LEN,
                                     hfdcMsg, hfdcMsgCap, &msgLen) == NTASI_AOP_OK) {
            status = T6030AudioCallLocked(State, hfdcMsg, (ULONG)msgLen, &rc);
        } else {
            status = STATUS_INTERNAL_ERROR;
        }

        ExFreePoolWithTag(hfdcMsg, NTASI_T6030_POOL_TAG);
        ExFreePoolWithTag(hfdcPayload, NTASI_T6030_POOL_TAG);

        State->Status.HfdcCfgRc = rc;
        if (!NT_SUCCESS(status)) {
            T6030_LOG(DPFLTR_ERROR_LEVEL, "pdm0/212 HFDC failed st=0x%08x rc=0x%08x", status, rc);
            return status;
        }
    }

    /* 5. Query hpai initial power state (modifier 200 -> expect 'idle') */
    if (ntasi_t8152_build_get_prop(NTASI_AOP_DEV_HPAI, NTASI_AOP_PROP_POWER_STATE,
                                   msg, sizeof(msg), &msgLen) == NTASI_AOP_OK) {
        if (NT_SUCCESS(T6030AudioCallLocked(State, msg, (ULONG)msgLen, &rc)) &&
            State->AudioReplyExtraLen >= 8u) {
            State->Status.HpaiInitState = T6030Le32(State->AudioReplyExtra + 4u);
        }
    }

    /* 6. Diagnostic query: AudioPropertyFormat (modifier 302) */
    if (ntasi_t8152_build_get_prop(NTASI_AOP_DEV_HPAI, 302u,
                                   msg, sizeof(msg), &msgLen) == NTASI_AOP_OK) {
        if (NT_SUCCESS(T6030AudioCallLocked(State, msg, (ULONG)msgLen, &rc)) &&
            State->AudioReplyExtraLen >= 20u) {
            State->Status.HpaiFormatCode = T6030Le32(State->AudioReplyExtra + 0u);
            State->Status.HpaiFormatFourcc = T6030Le32(State->AudioReplyExtra + 4u);
            State->Status.HpaiSampleRate = T6030Le32(State->AudioReplyExtra + 8u);
            State->Status.HpaiChannels = T6030Le32(State->AudioReplyExtra + 12u);
            State->Status.HpaiBytesPerSample = T6030Le32(State->AudioReplyExtra + 16u);
        }
    }

    State->AudioConfigured = TRUE;
    State->HpaiPowerState = 0u; /* idle */
    return STATUS_SUCCESS;
}

static NTSTATUS T6030HpaiSetPowerLocked(PNTASI_AOP_T6030_STATE State,
                                        uint32_t TargetFourcc,
                                        uint32_t Unk2,
                                        PULONG OutRc)
{
    uint8_t msg[NTASI_AOP_POWER_MESSAGE_LEN];
    size_t msgLen = 0u;

    State->PowerCookie++;
    if (ntasi_aop_build_power_message(State->PowerCookie, TargetFourcc, Unk2,
                                      msg, sizeof(msg), &msgLen) != NTASI_AOP_OK)
        return STATUS_INTERNAL_ERROR;

    return T6030AudioCallLocked(State, msg, (ULONG)msgLen, OutRc);
}

/* ======================================================================== */
/*  admac,t6030 Channel 1 RX Capture Engine                                 */
/* ======================================================================== */

static VOID T6030AdmacSubmitDescLocked(PNTASI_AOP_T6030_STATE State, ULONG SlotIdx)
{
    PVOID admac = State->Mapped[NTASI_T6030_RES_ADMAC];
    uint64_t addr = State->HpaiRing.Iova + (uint64_t)SlotIdx * NTASI_T6030_HPAI_PERIOD_BYTES;
    uint32_t len = NTASI_T6030_HPAI_PERIOD_BYTES;
    uint32_t flags = (1u << 16) | (State->HpaiDescId & 0xFFu); /* NOTIFY | DESC_ID */

    State->HpaiDescId = (State->HpaiDescId + 1u) & 0xFFu;
    T6030Wr32(admac, T6030_ADMAC_RX0_DESC_WRITE, (uint32_t)(addr & 0xFFFFFFFFu));
    T6030Wr32(admac, T6030_ADMAC_RX0_DESC_WRITE, (uint32_t)(addr >> 32));
    T6030Wr32(admac, T6030_ADMAC_RX0_DESC_WRITE, len);
    T6030Wr32(admac, T6030_ADMAC_RX0_DESC_WRITE, flags);
}

static VOID T6030EvtDmaTimer(WDFTIMER Timer)
{
    PNTASI_AOP_ADAPTER parent = AppleAopGetContext(WdfTimerGetParentObject(Timer));
    PNTASI_AOP_T6030_STATE st;
    PVOID admac;
    ULONG done = 0u;

    if (parent == NULL || parent->T6030 == NULL)
        return;
    st = parent->T6030;
    admac = st->Mapped[NTASI_T6030_RES_ADMAC];
    if (admac == NULL)
        return;

    WdfSpinLockAcquire(st->DmaLock);
    st->DmaTimerTicks++;
    if (!st->HpaiDmaActive) {
        WdfSpinLockRelease(st->DmaLock);
        return;
    }

    /* Check & clear ring error flag if ever set */
    {
        ULONG rring = T6030Rd32(admac, T6030_ADMAC_CH1_BASE + T6030_ADMAC_CH_REPORT_RING);
        ULONG dring = T6030Rd32(admac, T6030_ADMAC_CH1_BASE + T6030_ADMAC_CH_DESC_RING);
        if (((rring | dring) & T6030_ADMAC_RING_ERR) != 0u) {
            st->AdmacRingErrCount++;
            T6030Wr32(admac, T6030_ADMAC_CH1_BASE + T6030_ADMAC_CH_DESC_RING, T6030_ADMAC_RING_ERR);
            T6030Wr32(admac, T6030_ADMAC_CH1_BASE + T6030_ADMAC_CH_REPORT_RING, T6030_ADMAC_RING_ERR);
        }
    }

    while (done < NTASI_T6030_HPAI_PERIODS) {
        ULONG ringState = T6030Rd32(admac, T6030_ADMAC_CH1_BASE + T6030_ADMAC_CH_REPORT_RING);
        ULONG slot;
        PUCHAR ptr;
        const uint32_t *words;
        ULONG f;

        if ((ringState & T6030_ADMAC_RING_EMPTY) != 0u)
            break;

        /* Pop all 4 words of the ADMAC completion report! */
        (VOID)T6030Rd32(admac, T6030_ADMAC_RX0_REPORT_READ);
        (VOID)T6030Rd32(admac, T6030_ADMAC_RX0_REPORT_READ);
        (VOID)T6030Rd32(admac, T6030_ADMAC_RX0_REPORT_READ);
        (VOID)T6030Rd32(admac, T6030_ADMAC_RX0_REPORT_READ);
        done++;

        slot = st->HpaiNextCompleteIdx;
        ptr = st->HpaiRing.Va + (SIZE_T)slot * NTASI_T6030_HPAI_PERIOD_BYTES;
        KeMemoryBarrier();

        /* Latch initial non-zero diagnostic words once, then skip scanning
         * uncached HpaiRing memory twice per 10 ms period on the hot path. */
        if (!st->FirstRawValid) {
            words = (const uint32_t *)ptr;
            for (f = 0u; f < NTASI_T6030_HPAI_PERIOD_FRAMES; f++) {
                uint32_t w0 = words[f * 3u + 0u];
                uint32_t w1 = words[f * 3u + 1u];
                uint32_t w2 = words[f * 3u + 2u];
                if ((w0 | w1 | w2) != 0u) {
                    st->NonZeroFrames++;
                    if (!st->FirstRawValid && f + 4u <= NTASI_T6030_HPAI_PERIOD_FRAMES) {
                        RtlCopyMemory(st->FirstRawWords, &words[f * 3u], sizeof(st->FirstRawWords));
                        st->FirstRawValid = TRUE;
                    }
                }
            }
        }

        if (st->StreamHook != NULL) {
            AppleAopT6030AcxDeliverCaptureLocked(st->StreamHook, ptr,
                                                 NTASI_T6030_HPAI_PERIOD_FRAMES);
        }

        T6030AdmacSubmitDescLocked(st, slot);
        st->HpaiNextCompleteIdx = (slot + 1u) % NTASI_T6030_HPAI_PERIODS;
        st->HpaiPeriodsCompleted++;
    }

    WdfSpinLockRelease(st->DmaLock);
}

NTSTATUS AppleAopT6030StreamStart(PNTASI_AOP_T6030_STATE State)
{
    PVOID admac;
    ULONG sramSize, carveSz, started, i, rc = 0xFFFFFFFFu;
    NTSTATUS status;

    if (State == NULL || !State->AudioConfigured || State->HpaiRing.Va == NULL)
        return STATUS_DEVICE_NOT_READY;

    admac = State->Mapped[NTASI_T6030_RES_ADMAC];
    if (admac == NULL)
        return STATUS_DEVICE_NOT_READY;

    WdfWaitLockAcquire(State->CtrlLock, NULL);

    if (State->HpaiDmaActive) {
        WdfWaitLockRelease(State->CtrlLock);
        return STATUS_SUCCESS;
    }

    /* Step 1: hpai 'idle' -> 'pw1 ' (powers ON admac-aop-audio!) */
    if (State->HpaiPowerState == 0u) {
        status = T6030HpaiSetPowerLocked(State, NTASI_AOP_POWER_STATE_IDLE, 0u, &rc);
        State->Status.LastPowerStartRc[0] = rc;
        if (!NT_SUCCESS(status)) {
            T6030_LOG(DPFLTR_ERROR_LEVEL, "hpai idle->pw1 failed st=0x%08x rc=0x%08x",
                      status, rc);
            WdfWaitLockRelease(State->CtrlLock);
            T6030PublishStatusRegistry(State);
            return status;
        }
        State->HpaiPowerState = 1u;
        T6030SleepMs(5u);
    }

    /* Step 2: Program admac-aop-audio ch 1 while ADMAC is powered in 'pw1 ' */
    T6030Wr32(admac, T6030_ADMAC_RX_STOP, 1u);
    sramSize = T6030Rd32(admac, T6030_ADMAC_RX_SRAM_SIZE);
    State->Status.AdmacRxSramSize = sramSize;
    carveSz = (sramSize >= 0x1000u) ? 0x1000u : ((sramSize >= 0x800u) ? 0x800u : sramSize);
    if (carveSz == 0u) {
        T6030_LOG(DPFLTR_ERROR_LEVEL, "admac-aop-audio RX_SRAM_SIZE=0 in pw1!");
        (VOID)T6030HpaiSetPowerLocked(State, NTASI_AOP_POWER_STATE_OFF, 0u, &rc);
        State->HpaiPowerState = 0u;
        WdfWaitLockRelease(State->CtrlLock);
        T6030PublishStatusRegistry(State);
        return STATUS_DEVICE_HARDWARE_ERROR;
    }

    /* admac,t6030 required global control registers */
    T6030Wr32(admac, T6030_ADMAC_UNK_CTL_28, T6030_ADMAC_UNK_CTL_VAL);
    T6030Wr32(admac, T6030_ADMAC_UNK_CTL_2C, T6030_ADMAC_UNK_CTL_VAL);

    T6030Wr32(admac, T6030_ADMAC_CH1_BASE + T6030_ADMAC_CH_CARVEOUT, carveSz << 16);
    T6030Wr32(admac, T6030_ADMAC_CH1_BASE + T6030_ADMAC_CH_BUSWIDTH, 0x02u); /* 32-bit, 1-word */
    T6030Wr32(admac, T6030_ADMAC_CH1_BASE + T6030_ADMAC_CH_FIFOCTL, 0x00C00060u);

    for (i = 0u; i < 4u; i++) {
        T6030Wr32(admac, T6030_ADMAC_CH1_BASE + T6030_ADMAC_CH_INTMASK(i), 0u);
        T6030Wr32(admac, T6030_ADMAC_CH1_BASE + T6030_ADMAC_CH_INTSTATUS(i), 0x41u);
    }

    T6030Wr32(admac, T6030_ADMAC_CH1_BASE + T6030_ADMAC_CH_CTL, 0x3u);
    T6030Wr32(admac, T6030_ADMAC_CH1_BASE + T6030_ADMAC_CH_CTL, 0x0u);
    for (i = 0u; i < 8u; i++) {
        if ((T6030Rd32(admac, T6030_ADMAC_CH1_BASE + T6030_ADMAC_CH_REPORT_RING) &
             T6030_ADMAC_RING_EMPTY) != 0u)
            break;
        (VOID)T6030Rd32(admac, T6030_ADMAC_RX0_REPORT_READ);
        (VOID)T6030Rd32(admac, T6030_ADMAC_RX0_REPORT_READ);
        (VOID)T6030Rd32(admac, T6030_ADMAC_RX0_REPORT_READ);
        (VOID)T6030Rd32(admac, T6030_ADMAC_RX0_REPORT_READ);
    }

    RtlZeroMemory(State->HpaiRing.Va, State->HpaiRing.Size);
    KeMemoryBarrier();

    WdfSpinLockAcquire(State->DmaLock);
    State->HpaiNextCompleteIdx = 0u;
    State->HpaiDescId = 0u;
    T6030AdmacSubmitDescLocked(State, 0u);
    T6030Wr32(admac, T6030_ADMAC_RX_START, 1u);
    started = T6030Rd32(admac, T6030_ADMAC_RX_START);
    State->Status.AdmacStartLatched = (started & 1u) ? 1u : 0u;
    for (i = 1u; i < NTASI_T6030_HPAI_PERIODS; i++)
        T6030AdmacSubmitDescLocked(State, i);
    State->HpaiDmaActive = TRUE;
    WdfSpinLockRelease(State->DmaLock);

    if ((started & 1u) == 0u) {
        WdfSpinLockAcquire(State->DmaLock);
        State->HpaiDmaActive = FALSE;
        WdfSpinLockRelease(State->DmaLock);
        (VOID)T6030HpaiSetPowerLocked(State, NTASI_AOP_POWER_STATE_OFF, 0u, &rc);
        State->HpaiPowerState = 0u;
        WdfWaitLockRelease(State->CtrlLock);
        T6030PublishStatusRegistry(State);
        return STATUS_IO_DEVICE_ERROR;
    }

    /* Step 3: hpai 'pw1 ' -> 'pwrd' (starts live PDM microphone capture!) */
    status = T6030HpaiSetPowerLocked(State, NTASI_AOP_POWER_STATE_ON, 1u, &rc);
    State->Status.LastPowerStartRc[1] = rc;
    if (!NT_SUCCESS(status)) {
        T6030_LOG(DPFLTR_ERROR_LEVEL, "hpai pw1->pwrd failed st=0x%08x rc=0x%08x",
                  status, rc);
        WdfSpinLockAcquire(State->DmaLock);
        State->HpaiDmaActive = FALSE;
        WdfSpinLockRelease(State->DmaLock);
        T6030Wr32(admac, T6030_ADMAC_RX_STOP, 1u);
        (VOID)T6030HpaiSetPowerLocked(State, NTASI_AOP_POWER_STATE_OFF, 0u, &rc);
        State->HpaiPowerState = 0u;
        WdfWaitLockRelease(State->CtrlLock);
        T6030PublishStatusRegistry(State);
        return status;
    }
    State->HpaiPowerState = 2u;
    State->Status.StreamRunCount++;

    (VOID)WdfTimerStart(State->DmaTimer, WDF_REL_TIMEOUT_IN_MS(NTASI_T6030_DMA_TIMER_MS));
    WdfWaitLockRelease(State->CtrlLock);
    return STATUS_SUCCESS;
}

VOID AppleAopT6030StreamStop(PNTASI_AOP_T6030_STATE State)
{
    PVOID admac;
    ULONG i, rc = 0xFFFFFFFFu;

    if (State == NULL)
        return;

    /* Serialize against AppleAopT6030StreamStart via CtrlLock before clearing
     * HpaiDmaActive and draining DmaTimer so StreamStart cannot re-arm DmaTimer
     * after StreamStop begins powering down hpai (T6030EvtDmaTimer only takes
     * DmaLock, preserving CtrlLock -> DmaLock order). */
    if (State->CtrlLock != NULL)
        WdfWaitLockAcquire(State->CtrlLock, NULL);

    if (State->DmaLock != NULL) {
        WdfSpinLockAcquire(State->DmaLock);
        State->HpaiDmaActive = FALSE;
        WdfSpinLockRelease(State->DmaLock);
    }

    if (State->DmaTimer != NULL)
        (VOID)WdfTimerStop(State->DmaTimer, TRUE);

    if (State->CtrlLock == NULL)
        return;

    admac = State->Mapped[NTASI_T6030_RES_ADMAC];

    if (State->HpaiPowerState == 2u) {
        (VOID)T6030HpaiSetPowerLocked(State, NTASI_AOP_POWER_STATE_IDLE, 1u, &rc);
        State->Status.LastPowerStopRc[0] = rc;
        State->HpaiPowerState = 1u;
    }

    if (State->HpaiPowerState == 1u && admac != NULL) {
        T6030Wr32(admac, T6030_ADMAC_RX_STOP, 1u);
        for (i = 0u; i < 200u; i++) {
            if ((T6030Rd32(admac, T6030_ADMAC_RX_START) & 1u) == 0u)
                break;
            KeStallExecutionProcessor(10u);
        }
        T6030Wr32(admac, T6030_ADMAC_CH1_BASE + T6030_ADMAC_CH_CTL, 0x3u);
        T6030Wr32(admac, T6030_ADMAC_CH1_BASE + T6030_ADMAC_CH_CTL, 0x0u);
    }

    if (State->HpaiPowerState == 1u) {
        (VOID)T6030HpaiSetPowerLocked(State, NTASI_AOP_POWER_STATE_OFF, 0u, &rc);
        State->Status.LastPowerStopRc[1] = rc;
        State->HpaiPowerState = 0u;
    }

    WdfWaitLockRelease(State->CtrlLock);
    T6030PublishStatusRegistry(State);
}

/* ======================================================================== */
/*  AOP Sensor Broker Interface (AppleAopSensors.sys consumer)              */
/* ======================================================================== */

NTSTATUS AppleAopT6030SensorGetInfo(PNTASI_AOP_T6030_STATE State,
                                    PNTASI_AOP_SENSOR_BROKER_INFO OutInfo)
{
    ULONG i;

    if (State == NULL || OutInfo == NULL)
        return STATUS_INVALID_PARAMETER;
    if (KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_DEVICE_STATE;

    RtlZeroMemory(OutInfo, sizeof(*OutInfo));
    OutInfo->Version = NTASI_AOP_SENSOR_BROKER_VERSION;
    OutInfo->Size = sizeof(*OutInfo);

    WdfWaitLockAcquire(State->CtrlLock, NULL);
    if (State->AopBooted)
        T6030PumpOnce(State);

    OutInfo->Ready = State->AopBooted ? 1u : 0u;
    /* T6030 AOP uses EPIC v2 (sub_version = 2) on all endpoints! */
    OutInfo->EpicSubVersion = 2u;
    OutInfo->ServiceCount = State->BrokerServiceCount;
    if (OutInfo->ServiceCount > NTASI_AOP_BROKER_MAX_SERVICES)
        OutInfo->ServiceCount = NTASI_AOP_BROKER_MAX_SERVICES;
    for (i = 0u; i < OutInfo->ServiceCount; i++)
        OutInfo->Services[i] = State->BrokerServices[i];

    OutInfo->SensorCalMask = State->SensorCalMask;
    OutInfo->DmRingDva = State->DmRing.Iova;
    OutInfo->DmRingSize = (ULONG)State->DmRing.Size;
    for (i = 0u; i < 3u; i++) {
        OutInfo->AccelCal[i] = State->AccelCal[i];
        OutInfo->GyroCal[i] = State->GyroCal[i];
    }
    WdfWaitLockRelease(State->CtrlLock);
    return STATUS_SUCCESS;
}

NTSTATUS AppleAopT6030SensorEpicCall(PNTASI_AOP_T6030_STATE State,
                                     const NTASI_AOP_SENSOR_EPIC_REQ *Req,
                                     PNTASI_AOP_SENSOR_EPIC_RESP Resp)
{
    BOOLEAN ok;

    if (State == NULL || Req == NULL || Resp == NULL)
        return STATUS_INVALID_PARAMETER;
    if (KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_DEVICE_STATE;
    if (Req->Ep < NTASI_T6030_AFK_EP_FIRST ||
        (ULONG)(Req->Ep - NTASI_T6030_AFK_EP_FIRST) >= NTASI_T6030_AFK_EP_COUNT ||
        Req->BodyLen > NTASI_AOP_BROKER_EPIC_BODY_MAX)
        return STATUS_INVALID_PARAMETER;

    RtlZeroMemory(Resp, sizeof(*Resp));
    Resp->Retcode = 0xFFFFFFFFu;

    WdfWaitLockAcquire(State->CtrlLock, NULL);
    if (!State->AopBooted) {
        WdfWaitLockRelease(State->CtrlLock);
        return STATUS_DEVICE_NOT_READY;
    }

    T6030PumpOnce(State);
    ok = T6030SendEpicV2SyncLocked(State, Req->Ep, Req->Chan, Req->Subtype,
                                   Req->Body, Req->BodyLen, FALSE, 350u);
    if (ok) {
        Resp->Retcode = State->BrokerReplyRc;
        Resp->ExtraLen = State->BrokerReplyExtraLen;
        if (Resp->ExtraLen > sizeof(Resp->Extra))
            Resp->ExtraLen = (ULONG)sizeof(Resp->Extra);
        if (Resp->ExtraLen > 0u)
            RtlCopyMemory(Resp->Extra, State->BrokerReplyExtra, Resp->ExtraLen);
        WdfWaitLockRelease(State->CtrlLock);
        return STATUS_SUCCESS;
    }

    WdfWaitLockRelease(State->CtrlLock);
    return STATUS_IO_TIMEOUT;
}

NTSTATUS AppleAopT6030SensorPollReports(PNTASI_AOP_T6030_STATE State,
                                        PNTASI_AOP_SENSOR_POLL_OUT Out)
{
    ULONG i;

    if (State == NULL || Out == NULL)
        return STATUS_INVALID_PARAMETER;
    if (KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_DEVICE_STATE;

    RtlZeroMemory(Out, sizeof(*Out));

    WdfWaitLockAcquire(State->CtrlLock, NULL);
    if (State->AopBooted)
        T6030PumpOnce(State);

    for (i = 0u; i < NTASI_AOP_BROKER_MAX_REPORTS && State->SensorReportCount > 0u; i++) {
        Out->Reports[i] = State->SensorReports[State->SensorReportHead];
        State->SensorReportHead =
            (State->SensorReportHead + 1u) % NTASI_AOP_BROKER_MAX_REPORTS;
        State->SensorReportCount--;
    }
    Out->ReportCount = i;

    /* Snapshot devmotion6 double-buffered fastpath ring */
    if (State->DmRing.Va != NULL && State->DmRing.Size >= NTASI_T6030_PAGE_SIZE) {
        PUCHAR dmBase = State->DmRing.Va;
        ULONG slot = *(volatile ULONG *)dmBase;
        if (slot >= 64u && slot <= 512u && (slot & 63u) == 0u) {
            ULONGLONG ts;
            ULONG len;
            KeMemoryBarrier();
            ts = *(volatile ULONGLONG *)(dmBase + slot);
            len = *(volatile ULONG *)(dmBase + slot + 8u);
            if (ts != 0ULL && len >= 28u && len <= NTASI_AOP_BROKER_DM_MAX_BYTES &&
                slot + 12u + len <= State->DmRing.Size) {
                UCHAR tmp[NTASI_AOP_BROKER_DM_MAX_BYTES];
                RtlCopyMemory(tmp, dmBase + slot + 12u, len);
                KeMemoryBarrier();
                if (*(volatile ULONG *)dmBase == slot) {
                    Out->DmValid = 1u;
                    Out->DmTimestamp = ts;
                    Out->DmLen = len;
                    RtlCopyMemory(Out->DmData, tmp, len);
                }
            }
        }
    }

    WdfWaitLockRelease(State->CtrlLock);
    return STATUS_SUCCESS;
}

/* ======================================================================== */
/*  PnP Lifecycle: Detect, PrepareHardware, D0, ReleaseHardware             */
/* ======================================================================== */

BOOLEAN AppleAopT6030DetectResources(WDFCMRESLIST ResourcesTranslated)
{
    ULONG count, i;
    ULONG memCount = 0u;
    ULONGLONG first = 0ULL;

    if (ResourcesTranslated == NULL)
        return FALSE;

    count = WdfCmResourceListGetCount(ResourcesTranslated);
    for (i = 0u; i < count; i++) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR desc =
            WdfCmResourceListGetDescriptor(ResourcesTranslated, i);
        ULONGLONG startVal = 0ULL;
        if (desc == NULL)
            continue;
        if (desc->Type != CmResourceTypeMemory && desc->Type != CmResourceTypeMemoryLarge)
            continue;
        if (memCount == 0u) {
            (VOID)RtlCmDecodeMemIoResource(desc, &startVal);
            first = startVal;
        }
        memCount++;
    }
    if (first == NTASI_T6030_ASC_PHYS_BASE ||
        first == NTASI_T6031_ASC_PHYS_BASE ||
        first == NTASI_T604X_AOP_ASC_PHYS_BASE)
        return TRUE;
    /* T8132 shares ASC base 0x390600000ULL with 13-window T8142: accept only
     * the 4-window unlocked DART-AOP + ADMAC resource contract here. */
    if (first == NTASI_T8132_AOP_ASC_PHYS_BASE &&
        memCount == NTASI_T6030_RES_COUNT)
        return TRUE;
    return FALSE;
}

static VOID T6030UnmapAndFree(PNTASI_AOP_T6030_STATE State)
{
    ULONG i;

    if (State->Mapped[NTASI_T6030_RES_DART] != NULL) {
        PVOID dart = State->Mapped[NTASI_T6030_RES_DART];
        T6030Wr32(dart, T6030_DART_STREAM_DISABLE, (1u << 10) | (1u << 0));
        T6030DartFlushSid(State, 10u);
        T6030DartFlushSid(State, 0u);
    }

    for (i = 0u; i < State->DmaAllocCount; i++) {
        if (State->DmaAllocs[i].RawVa != NULL) {
            MmFreeContiguousMemory(State->DmaAllocs[i].RawVa);
            State->DmaAllocs[i].RawVa = NULL;
        }
    }
    State->DmaAllocCount = 0u;

    for (i = 0u; i < NTASI_T6030_RES_COUNT; i++) {
        if (State->Mapped[i] != NULL) {
            MmUnmapIoSpace(State->Mapped[i], State->MappedLength[i]);
            State->Mapped[i] = NULL;
            State->MappedLength[i] = 0u;
        }
    }
}

NTSTATUS AppleAopT6030PrepareHardware(PNTASI_AOP_ADAPTER Adapter,
                                      WDFCMRESLIST ResourcesTranslated)
{
    PNTASI_AOP_T6030_STATE st;
    WDF_OBJECT_ATTRIBUTES attrs;
    WDF_TIMER_CONFIG timerCfg;
    ULONG count, i, memIdx = 0u, t, ep;
    uint64_t ec0p = 0ULL, ed0p = 0ULL;
    NTSTATUS status;

    st = (PNTASI_AOP_T6030_STATE)ExAllocatePool2(POOL_FLAG_NON_PAGED,
                                                 sizeof(*st), NTASI_T6030_POOL_TAG);
    if (st == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;

    RtlZeroMemory(st, sizeof(*st));
    st->Parent = Adapter;
    st->Device = Adapter->Device;
    Adapter->T6030 = st;
    Adapter->IsT6030 = TRUE;

    WDF_OBJECT_ATTRIBUTES_INIT(&attrs);
    attrs.ParentObject = Adapter->Device;
    status = WdfSpinLockCreate(&attrs, &st->DmaLock);
    if (!NT_SUCCESS(status))
        goto fail;

    WDF_OBJECT_ATTRIBUTES_INIT(&attrs);
    attrs.ParentObject = Adapter->Device;
    status = WdfWaitLockCreate(&attrs, &st->CtrlLock);
    if (!NT_SUCCESS(status))
        goto fail;

    WDF_TIMER_CONFIG_INIT_PERIODIC(&timerCfg, T6030EvtDmaTimer, NTASI_T6030_DMA_TIMER_MS);
    timerCfg.AutomaticSerialization = FALSE;
    WDF_OBJECT_ATTRIBUTES_INIT(&attrs);
    attrs.ParentObject = Adapter->Device;
    attrs.ExecutionLevel = WdfExecutionLevelDispatch;
    status = WdfTimerCreate(&timerCfg, &attrs, &st->DmaTimer);
    if (!NT_SUCCESS(status))
        goto fail;

    /* Stage 1: Map the 4 _CRS windows [ASC, SRAM, DART, ADMAC] */
    st->Status.Stage = 1u;
    count = WdfCmResourceListGetCount(ResourcesTranslated);
    for (i = 0u; i < count && memIdx < NTASI_T6030_RES_COUNT; i++) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR desc =
            WdfCmResourceListGetDescriptor(ResourcesTranslated, i);
        ULONGLONG startVal = 0ULL;
        ULONGLONG len;
        PHYSICAL_ADDRESS pa;

        if (desc == NULL)
            continue;
        if (desc->Type != CmResourceTypeMemory && desc->Type != CmResourceTypeMemoryLarge)
            continue;
        len = RtlCmDecodeMemIoResource(desc, &startVal);
        if (len == 0ULL) {
            status = STATUS_DEVICE_CONFIGURATION_ERROR;
            goto fail;
        }
        pa.QuadPart = (LONGLONG)startVal;
        st->Mapped[memIdx] = MmMapIoSpaceEx(pa, (SIZE_T)len, PAGE_NOCACHE | PAGE_READWRITE);
        if (st->Mapped[memIdx] == NULL) {
            status = STATUS_INSUFFICIENT_RESOURCES;
            goto fail;
        }
        st->MappedLength[memIdx] = (SIZE_T)len;
        st->MappedPhys[memIdx] = startVal;
        memIdx++;
    }
    st->ResourceCount = memIdx;
    st->Status.ResourceCount = memIdx;
    if (memIdx < NTASI_T6030_RES_COUNT) {
        status = STATUS_DEVICE_CONFIGURATION_ERROR;
        goto fail;
    }

    /* Stage 2: Parse live Aura EL2 ADT (FW segs, DAPF, sensor cal, PDM2, HFDC) */
    st->Status.Stage = 2u;
    T6030LoadAdtData(st);
    T6030PublishStatusRegistry(st);

    /* Bail before touching DART SID 0 if AOP ASC is already running (e.g. a
     * disable/re-enable cycle without reboot). */
    if ((T6030Rd32(st->Mapped[NTASI_T6030_RES_ASC], T6030_ASC_CPU_CTRL) &
         T6030_ASC_CPU_RUN) != 0u) {
        status = STATUS_DEVICE_BUSY;
        goto fail_stay;
    }

    /* Stage 3: Program DART-AOP SID 0 (AOP) and SID 10 (admac-aop-audio) */
    st->Status.Stage = 3u;
    status = T6030DartInitStream(st, &st->Dart0, 0u, 0x11000000000ULL);
    if (!NT_SUCCESS(status))
        goto fail;

    for (i = 0u; i < st->FwSegCount; i++) {
        uint64_t phys = st->FwSegs[i].Phys;
        uint64_t remap = st->FwSegs[i].Remap;
        size_t segSz = ((size_t)st->FwSegs[i].Size + (NTASI_T6030_PAGE_SIZE - 1u)) &
                       ~(size_t)(NTASI_T6030_PAGE_SIZE - 1u);
        status = T6030DartMapPhysRange(st, &st->Dart0, remap, phys, segSz);
        if (!NT_SUCCESS(status))
            goto fail;
        if (remap == 0x10000000000ULL)
            ec0p = remap;
        else if (remap != phys && ed0p == 0ULL)
            ed0p = remap;
    }

    for (i = 0u; i < st->DapfWinCount; i++) {
        uint64_t pStart = st->DapfWins[i].Start & ~(uint64_t)(NTASI_T6030_PAGE_SIZE - 1u);
        uint64_t pEnd = (st->DapfWins[i].End + 1ULL + (NTASI_T6030_PAGE_SIZE - 1u)) &
                        ~(uint64_t)(NTASI_T6030_PAGE_SIZE - 1u);
        if (pEnd > pStart && (pEnd - pStart) <= 0x1000000ULL) {
            status = T6030DartMapPhysRange(st, &st->Dart0, pStart, pStart,
                                           (size_t)(pEnd - pStart));
            if (!NT_SUCCESS(status))
                goto fail;
        }
    }

    /* Map devmotion6 fastpath ring into SID 0 */
    status = T6030DartMapBuf(st, &st->Dart0, NTASI_T6030_PAGE_SIZE, &st->DmRing);
    if (!NT_SUCCESS(status))
        goto fail;

    /* Initialize SID 10 (admac-aop-audio) and map 4-period HPAI capture ring (32 KiB) */
    status = T6030DartInitStream(st, &st->Dart10, 10u, 0x12000000000ULL);
    if (!NT_SUCCESS(status))
        goto fail;

    status = T6030DartMapBuf(st, &st->Dart10,
                             NTASI_T6030_HPAI_PERIODS * NTASI_T6030_HPAI_PERIOD_BYTES,
                             &st->HpaiRing);
    if (!NT_SUCCESS(status))
        goto fail;

    /* Stage 4: Patch AOP SRAM bootargs and release AOP ASC CPU_RUN */
    st->Status.Stage = 4u;
    status = T6030PatchSramBootargs(st, ec0p, ed0p);
    if (!NT_SUCCESS(status))
        goto fail_stay;

    WdfWaitLockAcquire(st->CtrlLock, NULL);

    T6030Wr32(st->Mapped[NTASI_T6030_RES_ASC], T6030_ASC_CPU_CTRL,
              T6030Rd32(st->Mapped[NTASI_T6030_RES_ASC], T6030_ASC_CPU_CTRL) |
                  T6030_ASC_CPU_RUN);
    T6030MboxSend(st, 0u, (6ULL << 52) | 0x220ULL);

    /* Wait up to 4 s for RTKit AP ON */
    for (t = 0u; t < 2000u; t++) {
        T6030PumpOnce(st);
        if (st->RtkApReady)
            break;
        T6030SleepMs(2u);
    }
    if (!st->RtkApReady) {
        WdfWaitLockRelease(st->CtrlLock);
        status = STATUS_IO_TIMEOUT;
        goto fail_stay;
    }

    /* Stage 5: Start all advertised AFK endpoints (0x20..0x30) & collect announcements */
    st->Status.Stage = 5u;
    for (ep = NTASI_T6030_AFK_EP_FIRST;
         ep < NTASI_T6030_AFK_EP_FIRST + NTASI_T6030_AFK_EP_COUNT; ep++) {
        if ((st->RtkEpBitmap & (1ULL << ep)) != 0ULL) {
            T6030MboxSend(st, 0u, (5ULL << 52) | ((ULONGLONG)ep << 32) | 2ULL);
            T6030MboxSend(st, (UCHAR)ep, 0x80ULL << 48);
            T6030PumpOnce(st);
            T6030SleepMs(2u);
        }
    }

    /* Pump 1.5 s so aop-audio and all sensor endpoints finish announcing */
    for (t = 0u; t < 750u; t++) {
        T6030PumpOnce(st);
        T6030SleepMs(2u);
    }
    st->Status.MboxA2iCtrl = T6030Rd32(st->Mapped[NTASI_T6030_RES_ASC], T6030_MBOX_A2I_CTRL);
    st->Status.MboxI2aCtrl = T6030Rd32(st->Mapped[NTASI_T6030_RES_ASC], T6030_MBOX_I2A_CTRL);

    st->AopBooted = TRUE;

    /* Stage 6: Configure HFDC aop-audio pipeline (non-fatal to sensor broker!) */
    st->Status.Stage = 6u;
    status = T6030AudioConfigureLocked(st);
    WdfWaitLockRelease(st->CtrlLock);

    /* Always publish \Device\AppleAopBroker once AOP booted so AppleAopSensors works */
    T6030CreateBrokerControlDevice(st);

    if (!NT_SUCCESS(status)) {
        st->Status.LastError = (LONG)status;
        T6030PublishStatusRegistry(st);
        /* Stay loaded so broker & diagnostics remain reachable! */
        return STATUS_SUCCESS;
    }

    /* Stage 7: Create ACX 1.1 capture circuit "Apple Internal Microphones" */
    st->Status.Stage = 7u;
    status = AppleAopT6030AcxCreateCircuit(st);
    if (!NT_SUCCESS(status)) {
        st->Status.LastError = (LONG)status;
        T6030PublishStatusRegistry(st);
        return STATUS_SUCCESS;
    }

    Adapter->HardwareReady = TRUE;
    st->Status.Stage = 8u;
    st->Status.LastError = (LONG)STATUS_SUCCESS;
    T6030PublishStatusRegistry(st);

    T6030_LOG(DPFLTR_INFO_LEVEL,
              "J514s AOP mic + sensor broker ready (svcs=%u ep=0x%02x ch=%u tx=%u)",
              st->BrokerServiceCount, st->AudioEp, st->AudioChannel,
              st->Status.AudioTxBufSz);
    return STATUS_SUCCESS;

fail_stay:
    st->Status.LastError = (LONG)status;
    T6030PublishStatusRegistry(st);
    return STATUS_SUCCESS;

fail:
    st->Status.LastError = (LONG)status;
    T6030PublishStatusRegistry(st);
    T6030UnmapAndFree(st);
    Adapter->T6030 = NULL;
    Adapter->IsT6030 = FALSE;
    ExFreePoolWithTag(st, NTASI_T6030_POOL_TAG);
    return status;
}

VOID AppleAopT6030D0Entry(PNTASI_AOP_ADAPTER Adapter)
{
    UNREFERENCED_PARAMETER(Adapter);
}

VOID AppleAopT6030D0Exit(PNTASI_AOP_ADAPTER Adapter)
{
    if (Adapter != NULL && Adapter->T6030 != NULL)
        AppleAopT6030StreamStop(Adapter->T6030);
}

VOID AppleAopT6030ReleaseHardware(PNTASI_AOP_ADAPTER Adapter)
{
    PNTASI_AOP_T6030_STATE st;

    if (Adapter == NULL)
        return;

    st = Adapter->T6030;
    Adapter->T6030 = NULL;
    Adapter->IsT6030 = FALSE;
    Adapter->HardwareReady = FALSE;
    if (st == NULL)
        return;

    if (st->BrokerDevice != NULL) {
        PNTASI_T6030_BROKER_CTX broker = T6030BrokerGetContext(st->BrokerDevice);

        ExWaitForRundownProtectionRelease(&broker->Rundown);
        ExRundownCompleted(&broker->Rundown);
        broker->State = NULL;
        WdfObjectDelete(st->BrokerDevice);
        st->BrokerDevice = NULL;
    }

    AppleAopT6030AcxDetachCircuit(st);
    AppleAopT6030StreamStop(st);
    T6030UnmapAndFree(st);
    ExFreePoolWithTag(st, NTASI_T6030_POOL_TAG);
}
