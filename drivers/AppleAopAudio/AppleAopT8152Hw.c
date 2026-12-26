/* SPDX-License-Identifier: MIT */
/*
 * Apple T8152 / J804 (M6 MacBook Pro) and T8142 / J813 (M5 MacBook Air 13")
 * AOP audio hardware layer. J813 differences are confined to the board
 * profile (T8152SelectBoard), the ASC v4 mailboxes, T8142BootAop, the t8140
 * ADMAC path, the MCA/LEAP leaves and the four-amp tables; the speakers on
 * J813 never leave MUTE (ntasi_t8142_speaker_output_permitted).
 *
 * Implements:
 *   - 12-window _CRS mapping + RO handoff validation + 16 MiB DMA arena
 *   - Split 64-bit counted-FIFO mailboxes (aop_mbox + aop_setup_mbox)
 *   - AOP boot_early_ap (never touching AOP SRAM), setup-port SID1 handshake,
 *     AFK EP 0x22 ("aop-audio") EPIC v2/v4 transport
 *   - PMGR G0/G1 power control + allowlisted pinctrl_ap GPIO (166/192/193/202/203/204)
 *   - PASEMI I2C1 (CS42L84 @ 0x4b) and I2C3 (6x SN012776 @ 0x38..0x3d)
 *   - Paged ADMAC (admac_leap_s RX2 + admac_base_ns TX1/RX1/TX5/RX5 w/ mutual exclusion)
 *   - CS42L84 init, plug/headset detect sync & polling, playback & capture
 *   - 6x SN012776 NB_IF init + readback audit + in-kernel AppleSpeakerSafetyCore
 *   - J813 (T8142): 4x SN012776 gated by speakerguardd v2 Windows kernel
 *     interlock (AppleMcaSgv2Core, IOCTL 0x810..0x816), SpeakerAudible opt-in
 *     (default 0), mandatory DVC readback verify, 50 ms die-temp/fault watchdog,
 *     and instant SDZ GPIO 151 emergency cutoff.
 */

#include "AppleAopAudio.h"
#include "AppleAopT8152.h"
#include "../../common/adt/AppleAdtCore.h"

#define T8152_LOG(lvl, fmt, ...) \
    DbgPrintEx(DPFLTR_IHVAUDIO_ID, (lvl), "AppleAopT8152: " fmt "\n", ##__VA_ARGS__)

typedef struct _NTASI_AOP_BROKER_CTX {
    PNTASI_AOP_T8152_STATE State;
    EX_RUNDOWN_REF Rundown; /* held by every request that uses State */
} NTASI_AOP_BROKER_CTX, *PNTASI_AOP_BROKER_CTX;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(NTASI_AOP_BROKER_CTX, T8152BrokerGetContext)

static VOID T8152BrokerEvtIoDeviceControl(WDFQUEUE Queue, WDFREQUEST Request,
                                          size_t OutputLength, size_t InputLength,
                                          ULONG IoControlCode)
{
    PNTASI_AOP_BROKER_CTX ctx = T8152BrokerGetContext(WdfIoQueueGetDevice(Queue));
    PNTASI_AOP_T8152_STATE st;
    NTSTATUS status = STATUS_INVALID_DEVICE_REQUEST;
    size_t written = 0;

    /* A control device outlives the PnP device's state while a handle is open. */
    if (!ExAcquireRundownProtection(&ctx->Rundown)) {
        WdfRequestCompleteWithInformation(Request, STATUS_DEVICE_NOT_READY, 0);
        return;
    }
    st = ctx->State;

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
        status = AppleAopT8152SensorGetInfo(st, info);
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
        /* METHOD_BUFFERED aliases input and output to the same SystemBuffer! */
        reqCopy = *req;
        RtlZeroMemory(&respCopy, sizeof(respCopy));
        status = AppleAopT8152SensorEpicCall(st, &reqCopy, &respCopy);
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
        status = AppleAopT8152SensorPollReports(st, out);
        if (NT_SUCCESS(status))
            written = sizeof(*out);
        break;
    }
    case IOCTL_NTASI_AOP_GET_T8152_STATUS: {
        PVOID rep = NULL;
        if (OutputLength < NTASI_AOP_T8152_STATUS_V1_SIZE) {
            status = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        status = WdfRequestRetrieveOutputBuffer(Request, NTASI_AOP_T8152_STATUS_V1_SIZE,
                                                &rep, NULL);
        if (!NT_SUCCESS(status))
            break;
        written = AppleAopT8152CopyStatusReport(st, rep, OutputLength);
        status = STATUS_SUCCESS;
        break;
    }
    default:
        break;
    }

    ExReleaseRundownProtection(&ctx->Rundown);
    WdfRequestCompleteWithInformation(Request, status, written);
}

static VOID T8152CreateBrokerControlDevice(PNTASI_AOP_T8152_STATE State)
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

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attrs, NTASI_AOP_BROKER_CTX);
    st = WdfDeviceCreate(&ctlInit, &attrs, &ctlDev);
    if (!NT_SUCCESS(st)) {
        if (ctlInit != NULL)
            WdfDeviceInitFree(ctlInit);
        return;
    }

    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&qCfg, WdfIoQueueDispatchParallel);
    qCfg.EvtIoDeviceControl = T8152BrokerEvtIoDeviceControl;
    st = WdfIoQueueCreate(ctlDev, &qCfg, WDF_NO_OBJECT_ATTRIBUTES, NULL);
    if (!NT_SUCCESS(st)) {
        WdfObjectDelete(ctlDev);
        return;
    }

    ExInitializeRundownProtection(&T8152BrokerGetContext(ctlDev)->Rundown);
    T8152BrokerGetContext(ctlDev)->State = State;
    WdfControlFinishInitializing(ctlDev);
    State->BrokerDevice = ctlDev;
}

/* ======================================================================== */
/*  MMIO, Sleep & Time Helpers                                              */
/* ======================================================================== */

static ULONG T8152Read32(PVOID Base, ULONG Offset)
{
    return READ_REGISTER_ULONG((volatile ULONG *)((PUCHAR)Base + Offset));
}

static VOID T8152Write32(PVOID Base, ULONG Offset, ULONG Value)
{
    WRITE_REGISTER_ULONG((volatile ULONG *)((PUCHAR)Base + Offset), Value);
}

static ULONGLONG T8152Read64(PVOID Base, ULONG Offset)
{
    return READ_REGISTER_ULONG64((volatile ULONGLONG *)((PUCHAR)Base + Offset));
}

static VOID T8152Write64(PVOID Base, ULONG Offset, ULONGLONG Value)
{
    WRITE_REGISTER_ULONG64((volatile ULONGLONG *)((PUCHAR)Base + Offset), Value);
}

static VOID T8152SleepMs(ULONG Milliseconds)
{
    LARGE_INTEGER interval;

    if (Milliseconds == 0u)
        return;
    if (KeGetCurrentIrql() >= DISPATCH_LEVEL) {
        KeStallExecutionProcessor(Milliseconds * 1000u);
        return;
    }
    interval.QuadPart = -((LONGLONG)Milliseconds * 10000LL);
    (VOID)KeDelayExecutionThread(KernelMode, FALSE, &interval);
}

static ULONGLONG T8152Now100ns(VOID)
{
    LARGE_INTEGER freq;
    LARGE_INTEGER qpc;
    ULONGLONG seconds;
    ULONGLONG rem;

    qpc = KeQueryPerformanceCounter(&freq);
    if (freq.QuadPart <= 0)
        return 0ULL;
    seconds = (ULONGLONG)qpc.QuadPart / (ULONGLONG)freq.QuadPart;
    rem = (ULONGLONG)qpc.QuadPart % (ULONGLONG)freq.QuadPart;
    return seconds * 10000000ULL + (rem * 10000000ULL) / (ULONGLONG)freq.QuadPart;
}

static VOID T8152PollPause(ULONGLONG LastActivity100ns)
{
    ULONGLONG now = T8152Now100ns();

    /* During active RTKit/IOReport/AFK bursts, spin-poll at 50 us instead of
     * KeDelayExecutionThread(1 ms) which stalls 15.625 ms/tick on early boot. */
    if (LastActivity100ns != 0ULL && now >= LastActivity100ns &&
        (now - LastActivity100ns) < 50ULL * 10000ULL) {
        KeStallExecutionProcessor(50u);
    } else {
        T8152SleepMs(1u);
    }
}

static ULONGLONG T8152AopTimestamp24Mhz(VOID)
{
    LARGE_INTEGER freq;
    LARGE_INTEGER qpc;
    uint64_t ticks = 0u;

    qpc = KeQueryPerformanceCounter(&freq);
    if (freq.QuadPart <= 0)
        return 0ULL;
    if (ntasi_t8152_aop_counter_ticks((uint64_t)qpc.QuadPart,
                                      (uint64_t)freq.QuadPart, &ticks) != NTASI_AOP_OK)
        return 0ULL;
    return ticks;
}

/* ======================================================================== */
/*  Allowlisted pinctrl_ap GPIO & Instant SDZ Cutoff                        */
/* ======================================================================== */

static BOOLEAN T8152GpioRelOffset(PNTASI_AOP_T8152_STATE State, ULONG Res, ULONG Pin,
                                  PULONG OutRelOff)
{
    ULONGLONG baseOff = State->MappedPhys[Res] & 0x3FFFULL;
    ULONG off = ntasi_t8152_gpio_offset(Pin);

    if ((ULONGLONG)off < baseOff)
        return FALSE;
    off -= (ULONG)baseOff;
    if ((SIZE_T)off + sizeof(ULONG) > State->MappedLength[Res])
        return FALSE;
    *OutRelOff = off;
    return TRUE;
}

static BOOLEAN T8152PmgrG0SetPower(PNTASI_AOP_T8152_STATE State, ULONG PageOffset,
                                   BOOLEAN PowerOn, ULONG Attempts, ULONG RetryMs);

/* The allow-list is per board and per controller; nothing else is reachable. */
static BOOLEAN T8152GpioAllowed(PNTASI_AOP_T8152_STATE State, ULONG Res, ULONG Pin,
                                BOOLEAN Write)
{
    if (State->Prof.Board == NtasiAopBoardJ813) {
        if (Res == NTASI_T8142_RES_NUB_GPIO)
            return ntasi_t8142_nub_gpio_can_write(Pin) ? TRUE : FALSE;
        if (Res != NTASI_T8152_RES_PINCTRL_AP)
            return FALSE;
        return (Write ? ntasi_t8142_ap_gpio_can_write(Pin)
                      : ntasi_t8142_ap_gpio_can_read(Pin)) ? TRUE : FALSE;
    }
    if (Res != NTASI_T8152_RES_PINCTRL_AP)
        return FALSE;
    return (Write ? ntasi_t8152_gpio_can_write(Pin) : ntasi_t8152_gpio_can_read(Pin))
               ? TRUE : FALSE;
}

static BOOLEAN T8152GpioRead(PNTASI_AOP_T8152_STATE State, ULONG Pin, PULONG OutVal)
{
    ULONG off = 0u;

    if (State == NULL || State->Mapped[NTASI_T8152_RES_PINCTRL_AP] == NULL ||
        OutVal == NULL || !T8152GpioAllowed(State, NTASI_T8152_RES_PINCTRL_AP, Pin, FALSE) ||
        !T8152GpioRelOffset(State, NTASI_T8152_RES_PINCTRL_AP, Pin, &off))
        return FALSE;

    *OutVal = T8152Read32(State->Mapped[NTASI_T8152_RES_PINCTRL_AP], off);
    return TRUE;
}

static BOOLEAN T8152GpioSetOutputRes(PNTASI_AOP_T8152_STATE State, ULONG Res, ULONG Pin,
                                     BOOLEAN High)
{
    PVOID base;
    ULONG off = 0u;
    ULONG cur;
    ULONG next;

    if (State == NULL || Res >= NTASI_T8152_RES_MAX || State->Mapped[Res] == NULL ||
        !T8152GpioAllowed(State, Res, Pin, TRUE) ||
        !T8152GpioRelOffset(State, Res, Pin, &off))
        return FALSE;

    base = State->Mapped[Res];
    cur = T8152Read32(base, off);
    next = ntasi_t8152_gpio_output_word(cur, High != FALSE);
    T8152Write32(base, off, next);
    (VOID)T8152Read32(base, off);
    return TRUE;
}

static BOOLEAN T8152GpioSetOutput(PNTASI_AOP_T8152_STATE State, ULONG Pin, BOOLEAN High)
{
    return T8152GpioSetOutputRes(State, NTASI_T8152_RES_PINCTRL_AP, Pin, High);
}

static BOOLEAN T8152JackResetSet(PNTASI_AOP_T8152_STATE State, BOOLEAN High)
{
    return T8152GpioSetOutputRes(State,
                                 State->Prof.JackResetOnNub ? NTASI_T8142_RES_NUB_GPIO
                                                            : NTASI_T8152_RES_PINCTRL_AP,
                                 State->Prof.GpioJackReset, High);
}

/* Legal at DISPATCH_LEVEL and PASSIVE_LEVEL: single allowlisted MMIO write. */
static VOID T8152EmergencyDropSdz(PNTASI_AOP_T8152_STATE State, PCSTR Reason)
{
    if (State == NULL)
        return;

    (VOID)T8152GpioSetOutput(State, State->Prof.GpioAmpSdz, FALSE);
    State->AmpsSdzHigh = FALSE;
    State->AmpsOutputActive = FALSE;
    State->AmpsSenseArmed = FALSE;
    State->NeedEmergencyCutoff = TRUE;

    /* Also immediately stop the speaker TX channel if base-ns is powered. */
    if (State->Mapped[NTASI_T8152_RES_ADMAC_BASE_NS] != NULL &&
        State->Mapped[NTASI_T8152_RES_PMGR_G1] != NULL) {
        ULONG ps = T8152Read32(State->Mapped[NTASI_T8152_RES_PMGR_G1],
                               State->Prof.PmgrBaseNsA);
        if (ntasi_t8152_pmgr_is_on(ps)) {
            T8152Write32(State->Mapped[NTASI_T8152_RES_ADMAC_BASE_NS],
                         NTASI_T8152_ADMAC_TX_STOP,
                         1u << (State->Prof.ChSpkr / 2u));
        }
    }

    T8152_LOG(DPFLTR_ERROR_LEVEL, "EMERGENCY SDZ CUTOFF (GPIO %u LOW): %s",
              State->Prof.GpioAmpSdz, Reason != NULL ? Reason : "safety trip");
}

/* ======================================================================== */
/*  PMGR Helpers (G0 & G1)                                                  */
/* ======================================================================== */

static BOOLEAN T8152PmgrSetPower(PVOID PmgrBase, ULONG Offset, BOOLEAN PowerOn,
                                 ULONG Attempts, ULONG RetryMs)
{
    ULONG i;
    ULONG word;

    if (PmgrBase == NULL)
        return FALSE;

    for (i = 0u; i < Attempts; i++) {
        word = T8152Read32(PmgrBase, Offset);
        T8152Write32(PmgrBase, Offset,
                     ntasi_t8152_pmgr_set_target(word, PowerOn != FALSE));
        word = T8152Read32(PmgrBase, Offset);
        if (PowerOn) {
            if (ntasi_t8152_pmgr_is_on(word))
                return TRUE;
        } else {
            if (((word & NTASI_T8152_PMGR_ACTUAL_MASK) >> NTASI_T8152_PMGR_ACTUAL_SHIFT) == 0u)
                return TRUE;
        }
        if (RetryMs > 0u)
            T8152SleepMs(RetryMs);
        else
            KeStallExecutionProcessor(50u);
    }

    word = T8152Read32(PmgrBase, Offset);
    return PowerOn ? (ntasi_t8152_pmgr_is_on(word) != false) : TRUE;
}

static BOOLEAN T8152PmgrG0SetPower(PNTASI_AOP_T8152_STATE State, ULONG PageOffset,
                                   BOOLEAN PowerOn, ULONG Attempts, ULONG RetryMs)
{
    ULONGLONG baseOff;
    ULONG relOff;

    if (State == NULL || State->Mapped[NTASI_T8152_RES_PMGR_G0] == NULL)
        return FALSE;
    baseOff = State->MappedPhys[NTASI_T8152_RES_PMGR_G0] & 0x3FFFULL;
    if ((ULONGLONG)PageOffset < baseOff)
        return FALSE;
    relOff = PageOffset - (ULONG)baseOff;
    if ((SIZE_T)relOff + sizeof(ULONG) > State->MappedLength[NTASI_T8152_RES_PMGR_G0])
        return FALSE;
    return T8152PmgrSetPower(State->Mapped[NTASI_T8152_RES_PMGR_G0],
                             relOff, PowerOn, Attempts, RetryMs);
}

static BOOLEAN T8152BaseNsPowerOn(PNTASI_AOP_T8152_STATE State, BOOLEAN WaitOnOpen)
{
    PVOID pmgr = State->Mapped[NTASI_T8152_RES_PMGR_G1];
    ULONG word;
    ULONG i;

    if (pmgr == NULL)
        return FALSE;

    word = T8152Read32(pmgr, State->Prof.PmgrBaseNsA);
    if (ntasi_t8152_pmgr_is_on(word))
        return TRUE;

    if (WaitOnOpen && (word & NTASI_T8152_PMGR_TARGET_MASK) == NTASI_T8152_PMGR_STATE_ON) {
        for (i = 0u; i < 40u; i++) { /* up to 2 ms */
            KeStallExecutionProcessor(50u);
            word = T8152Read32(pmgr, State->Prof.PmgrBaseNsA);
            if (ntasi_t8152_pmgr_is_on(word))
                return TRUE;
        }
    }
    return FALSE;
}

/* ======================================================================== */
/*  Mailboxes: J804 counted FIFO or J813 ASC v4 (aop_mbox & aop_setup_mbox)  */
/* ======================================================================== */

static VOID T8152MboxInitCounted(PNTASI_T8152_MBOX M, PVOID Base)
{
    RtlZeroMemory(M, sizeof(*M));
    M->Base = Base;
    M->AscV4 = FALSE;
    M->TxCtrl = NTASI_T8152_MBOX_CTRL;
    M->RxCtrl = NTASI_T8152_MBOX_CTRL;
    M->Send0 = NTASI_T8152_MBOX_SEND0;
    M->Send1 = NTASI_T8152_MBOX_SEND1;
    M->Recv0 = NTASI_T8152_MBOX_RECV0;
    M->Recv1 = NTASI_T8152_MBOX_RECV1;
}

static VOID T8152MboxInitAscV4(PNTASI_T8152_MBOX M, PVOID Base, BOOLEAN SetupPort)
{
    RtlZeroMemory(M, sizeof(*M));
    M->Base = Base;
    M->AscV4 = TRUE;
    M->TxCtrl = SetupPort ? NTASI_T8142_SETUP_A2I_CTRL : NTASI_T8142_MBOX_A2I_CTRL;
    M->RxCtrl = SetupPort ? NTASI_T8142_SETUP_I2A_CTRL : NTASI_T8142_MBOX_I2A_CTRL;
    M->Send0 = SetupPort ? NTASI_T8142_SETUP_SEND0 : NTASI_T8142_MBOX_SEND0;
    M->Send1 = SetupPort ? NTASI_T8142_SETUP_SEND1 : NTASI_T8142_MBOX_SEND1;
    M->Recv0 = SetupPort ? NTASI_T8142_SETUP_RECV0 : NTASI_T8142_MBOX_RECV0;
    M->Recv1 = SetupPort ? NTASI_T8142_SETUP_RECV1 : NTASI_T8142_MBOX_RECV1;
}

static ULONG T8152MboxStatus(PNTASI_T8152_MBOX M)
{
    if (M == NULL || M->Base == NULL)
        return 0u;
    if (!M->AscV4)
        return T8152Read32(M->Base, M->RxCtrl);
    /* Telemetry: I2A control in the low half, A2I in the high half. */
    return (T8152Read32(M->Base, M->RxCtrl) >> 16) |
           (T8152Read32(M->Base, M->TxCtrl) & 0xFFFF0000u);
}

static BOOLEAN T8152MboxTryRecv(PNTASI_T8152_MBOX M, PULONGLONG OutMsg0, PUCHAR OutEp)
{
    ULONGLONG m0;
    ULONGLONG m1;

    if (M == NULL || M->Base == NULL)
        return FALSE;

    if (M->AscV4) {
        if (!ntasi_t8142_mbox_rx_ready(T8152Read32(M->Base, M->RxCtrl)))
            return FALSE;
    } else if (ntasi_t8152_mbox_rx_count(T8152Read32(M->Base, M->RxCtrl)) == 0u) {
        return FALSE;
    }

    /* Strictly two separate 64-bit reads, low then high (the high pops). */
    m0 = T8152Read64(M->Base, M->Recv0);
    m1 = T8152Read64(M->Base, M->Recv1);

    *OutMsg0 = m0;
    *OutEp = (UCHAR)(m1 & 0xFFu);
    return TRUE;
}

static NTSTATUS T8152MboxSend(PNTASI_T8152_MBOX M, UCHAR Ep, ULONGLONG Msg0)
{
    ULONG tries;

    if (M == NULL || M->Base == NULL)
        return STATUS_INVALID_DEVICE_STATE;

    for (tries = 0u; tries < 50000u; tries++) {
        ULONG ctrl = T8152Read32(M->Base, M->TxCtrl);
        BOOLEAN space = M->AscV4 ? (ntasi_t8142_mbox_tx_ready(ctrl) ? TRUE : FALSE)
                                 : (ntasi_t8152_mbox_tx_free(ctrl) > 0u ? TRUE : FALSE);
        if (space) {
            /* Strictly two separate 64-bit writes, low then high (the high posts). */
            T8152Write64(M->Base, M->Send0, Msg0);
            T8152Write64(M->Base, M->Send1, (ULONGLONG)Ep);
            return STATUS_SUCCESS;
        }
        KeStallExecutionProcessor(10u);
    }

    T8152_LOG(DPFLTR_ERROR_LEVEL, "mailbox TX full timeout (ep=0x%02x msg=0x%llx)",
              Ep, Msg0);
    return STATUS_IO_TIMEOUT;
}

/* ======================================================================== */
/*  PASEMI I2C1 & I2C3 Transport (using ../AppleI2c/AppleI2cCore.c)         */
/* ======================================================================== */

static VOID T8152I2cClear(PVOID Base)
{
    ULONG ctl;

    T8152Write32(Base, NTASI_I2C_REG_SMSTA, NTASI_I2C_SMSTA_CLEAR_ALL);
    ctl = T8152Read32(Base, NTASI_I2C_REG_CTL);
    T8152Write32(Base, NTASI_I2C_REG_CTL, ctl | NTASI_I2C_CTL_CLEAR_FIFOS);
    KeStallExecutionProcessor(20u);
    T8152Write32(Base, NTASI_I2C_REG_SMSTA, NTASI_I2C_SMSTA_CLEAR_ALL);
}

static NTSTATUS T8152I2cWaitIdle(PVOID Base)
{
    ULONG i;

    for (i = 0u; i < 2000u; i++) { /* 20 ms max */
        ULONG st = T8152Read32(Base, NTASI_I2C_REG_SMSTA);
        if (ntasi_i2c_status_xfer_ended(st) && !ntasi_i2c_status_xfer_busy(st)) {
            T8152Write32(Base, NTASI_I2C_REG_SMSTA, NTASI_I2C_SMSTA_CLEAR_ALL);
            return STATUS_SUCCESS;
        }
        KeStallExecutionProcessor(10u);
    }
    return STATUS_IO_TIMEOUT;
}

static NTSTATUS T8152I2cWriteBytes(PVOID Base, UCHAR Addr7, const UCHAR *Buf,
                                   ULONG Len, BOOLEAN SendStop)
{
    uint32_t startWord = 0u;
    ULONG i;

    if (Base == NULL || Buf == NULL || Len == 0u)
        return STATUS_INVALID_PARAMETER;
    if (ntasi_i2c_mtxfifo_start_word(Addr7, false, &startWord) != NTASI_I2C_OK)
        return STATUS_INVALID_PARAMETER;

    T8152I2cClear(Base);
    T8152Write32(Base, NTASI_I2C_REG_MTXFIFO, startWord);
    for (i = 0u; i < Len; i++) {
        BOOLEAN isLast = (i + 1u == Len) ? TRUE : FALSE;
        T8152Write32(Base, NTASI_I2C_REG_MTXFIFO,
                     ntasi_i2c_mtxfifo_data_word(Buf[i],
                                                 (isLast && SendStop) != FALSE));
    }
    if (SendStop)
        return T8152I2cWaitIdle(Base);
    return STATUS_SUCCESS;
}

static NTSTATUS T8152I2cWriteRead(PVOID Base, UCHAR Addr7, const UCHAR *TxBuf,
                                  ULONG TxLen, UCHAR *RxBuf, ULONG RxLen)
{
    uint32_t startWrite = 0u;
    uint32_t readWords[2];
    ULONG i;
    NTSTATUS status;

    if (Base == NULL || TxBuf == NULL || TxLen == 0u || RxBuf == NULL || RxLen == 0u)
        return STATUS_INVALID_PARAMETER;
    if (ntasi_i2c_mtxfifo_start_word(Addr7, false, &startWrite) != NTASI_I2C_OK)
        return STATUS_INVALID_PARAMETER;
    if (ntasi_i2c_build_read_request(Addr7, RxLen, readWords) != NTASI_I2C_OK)
        return STATUS_INVALID_PARAMETER;

    T8152I2cClear(Base);
    T8152Write32(Base, NTASI_I2C_REG_MTXFIFO, startWrite);
    for (i = 0u; i < TxLen; i++) {
        T8152Write32(Base, NTASI_I2C_REG_MTXFIFO,
                     ntasi_i2c_mtxfifo_data_word(TxBuf[i], false));
    }
    T8152Write32(Base, NTASI_I2C_REG_MTXFIFO, readWords[0]);
    T8152Write32(Base, NTASI_I2C_REG_MTXFIFO, readWords[1]);

    status = T8152I2cWaitIdle(Base);
    if (!NT_SUCCESS(status))
        return status;

    for (i = 0u; i < RxLen; i++) {
        ULONG tries;
        BOOLEAN got = FALSE;
        for (tries = 0u; tries < 500u; tries++) {
            uint8_t b = 0u;
            bool empty = true;
            ULONG raw = T8152Read32(Base, NTASI_I2C_REG_MRXFIFO);
            ntasi_i2c_mrxfifo_decode(raw, &b, &empty);
            if (!empty) {
                RxBuf[i] = b;
                got = TRUE;
                break;
            }
            KeStallExecutionProcessor(10u);
        }
        if (!got)
            return STATUS_IO_TIMEOUT;
    }
    return STATUS_SUCCESS;
}

/* 8-bit register helpers for SN012776 on I2C3 */
static NTSTATUS T8152AmpWriteReg(PNTASI_AOP_T8152_STATE State, UCHAR Addr7,
                                 UCHAR Reg, UCHAR Val)
{
    UCHAR buf[2] = { Reg, Val };
    return T8152I2cWriteBytes(State->Mapped[NTASI_T8152_RES_I2C3], Addr7,
                              buf, sizeof(buf), TRUE);
}

static NTSTATUS T8152AmpReadReg(PNTASI_AOP_T8152_STATE State, UCHAR Addr7,
                                UCHAR Reg, PUCHAR OutVal)
{
    return T8152I2cWriteRead(State->Mapped[NTASI_T8152_RES_I2C3], Addr7,
                             &Reg, 1u, OutVal, 1u);
}

/* 16-bit big-endian register helpers for CS42L84 on I2C1 */
static NTSTATUS T8152JackWriteReg(PNTASI_AOP_T8152_STATE State, USHORT Reg, UCHAR Val)
{
    UCHAR buf[3] = { (UCHAR)(Reg >> 8), (UCHAR)(Reg & 0xFFu), Val };
    return T8152I2cWriteBytes(State->Mapped[NTASI_T8152_RES_I2C1],
                              NTASI_CS42L84_I2C_ADDRESS, buf, sizeof(buf), TRUE);
}

static NTSTATUS T8152JackReadRegs(PNTASI_AOP_T8152_STATE State, USHORT Reg,
                                  PUCHAR OutBuf, ULONG Len)
{
    UCHAR addr[2] = { (UCHAR)(Reg >> 8), (UCHAR)(Reg & 0xFFu) };
    return T8152I2cWriteRead(State->Mapped[NTASI_T8152_RES_I2C1],
                             NTASI_CS42L84_I2C_ADDRESS, addr, 2u, OutBuf, Len);
}

static NTSTATUS T8152JackRunScript(PNTASI_AOP_T8152_STATE State,
                                   const struct ntasi_cs42l84_write *Writes,
                                   SIZE_T Count)
{
    SIZE_T i;
    NTSTATUS status;

    if (ntasi_t8152_cs42l84_audit_script(Writes, Count) != NTASI_CS42L84_OK) {
        T8152_LOG(DPFLTR_ERROR_LEVEL, "CS42L84 script REJECTED by DAC <= 0 dB safety audit!");
        return STATUS_ACCESS_DENIED;
    }

    for (i = 0u; i < Count; i++) {
        UCHAR val = Writes[i].value;
        if (Writes[i].mask != 0xFFu) {
            UCHAR cur = 0u;
            status = T8152JackReadRegs(State, Writes[i].reg, &cur, 1u);
            if (!NT_SUCCESS(status))
                return status;
            val = (UCHAR)((cur & ~Writes[i].mask) | (Writes[i].value & Writes[i].mask));
        }
        status = T8152JackWriteReg(State, Writes[i].reg, val);
        if (!NT_SUCCESS(status))
            return status;
    }
    return STATUS_SUCCESS;
}

/* ======================================================================== */
/*  AOP Boot, Setup Port, AFK EP 0x22 & EPIC v2/v4 RPC                      */
/* ======================================================================== */

static VOID T8152ServiceSysEpMsg(PNTASI_AOP_T8152_STATE State, UCHAR Ep, ULONGLONG Msg0)
{
    PNTASI_T8152_MBOX mbox = &State->Mbox;

    if (Ep == 1u || Ep == 2u || Ep == 4u || Ep == 0xAu) {
        ULONG type = (ULONG)((Msg0 >> 52) & 0xFFu);
        if (type == 1u) {
            ULONG pages = (ULONG)((Msg0 >> 44) & 0xFFu);
            ULONGLONG iova = Msg0 & ((1ULL << 44) - 1ULL);
            if (iova != 0ULL) {
                (VOID)T8152MboxSend(mbox, Ep, Msg0);
            } else {
                ULONG bytes = (pages != 0u) ? (pages << 12) : NTASI_T8152_PAGE_SIZE;
                uint32_t off = 0u;
                uint64_t dva = 0u;
                if (ntasi_t8152_bump_alloc(&State->RtkitAlloc, bytes,
                                           NTASI_T8152_PAGE_SIZE, &off, &dva) == NTASI_AOP_OK) {
                    RtlZeroMemory(State->ArenaVa + off, bytes);
                    KeMemoryBarrier();
                    (VOID)T8152MboxSend(mbox, Ep,
                                        (1ULL << 52) | ((ULONGLONG)pages << 44) | dva);
                } else {
                    T8152_LOG(DPFLTR_ERROR_LEVEL, "RTKit SID0 arena exhausted (ep=%u bytes=%u)",
                              Ep, bytes);
                }
            }
        } else if ((Ep == 2u && type == 5u) ||
                   (Ep == 4u && (type == 8u || type == 0xCu))) {
            (VOID)T8152MboxSend(mbox, Ep, Msg0);
        }
    } else if (Ep == 8u) {
        ULONG ot = (ULONG)(Msg0 >> 56);
        if (ot == 1u) {
            ULONG sz = (ULONG)((Msg0 >> 36) & 0xFFFFFu);
            ULONGLONG pfn = Msg0 & 0xFFFFFFFFFULL;
            if (pfn != 0ULL) {
                (VOID)T8152MboxSend(mbox, Ep, Msg0);
            } else {
                ULONG bytes = (sz >= NTASI_T8152_PAGE_SIZE) ? sz : NTASI_T8152_PAGE_SIZE;
                uint32_t off = 0u;
                uint64_t dva = 0u;
                if (ntasi_t8152_bump_alloc(&State->RtkitAlloc, bytes,
                                           NTASI_T8152_PAGE_SIZE, &off, &dva) == NTASI_AOP_OK) {
                    RtlZeroMemory(State->ArenaVa + off, bytes);
                    KeMemoryBarrier();
                    (VOID)T8152MboxSend(mbox, Ep,
                                        (1ULL << 56) | ((ULONGLONG)sz << 36) | (dva >> 12));
                }
            }
        } else if (ot == 2u && (Msg0 & (0xFFFFFFULL << 32)) == 0ULL) {
            (VOID)T8152MboxSend(mbox, Ep, Msg0);
        }
    }
}

static VOID T8152ServiceSetupMsg(PNTASI_AOP_T8152_STATE State, UCHAR Ep, ULONGLONG Msg0,
                                 PBOOLEAN OutHelloSeen, PBOOLEAN OutPwrInitSent,
                                 PULONG OutSetupApState)
{
    PNTASI_T8152_MBOX smbox = &State->SetupMbox;

    if (Ep == 0u) {
        ULONG type = (ULONG)((Msg0 >> 52) & 0xFFu);
        if (type == 1u) {
            (VOID)T8152MboxSend(smbox, 0u, NTASI_T8152_SETUP_HELLO_ACK);
            if (OutHelloSeen != NULL)
                *OutHelloSeen = TRUE;
        } else if (type == 8u) {
            /* Setup port echoes EPMAP verbatim! */
            (VOID)T8152MboxSend(smbox, 0u, Msg0);
            if (State->Prof.Board == NtasiAopBoardJ813) {
                /* T8142: the map names the endpoints to wait for; AP power is
                 * requested only after RTKit reaches AP power on (T8142BootAop). */
                if (ntasi_t8142_setup_epmap(&State->SetupEps, Msg0) != NTASI_AOP_OK)
                    T8152_LOG(DPFLTR_WARNING_LEVEL, "setup EPMAP 0x%llx: endpoint list full",
                              Msg0);
            } else if ((Msg0 & (1ULL << 51)) != 0ULL &&
                (OutPwrInitSent == NULL || !(*OutPwrInitSent))) {
                (VOID)T8152MboxSend(smbox, 0u, NTASI_T8152_SETUP_PWR_INIT);
                if (OutPwrInitSent != NULL)
                    *OutPwrInitSent = TRUE;
            }
        } else if (type == 3u) {
            (VOID)T8152MboxSend(smbox, 0u, (4ULL << 52));
        } else if (type == 0xBu) {
            State->SetupApState = (ULONG)(Msg0 & 0xFFFFu);
            if (OutSetupApState != NULL)
                *OutSetupApState = (ULONG)(Msg0 & 0xFFFFu);
        }
        return;
    }

    if ((Msg0 >> 56) == NTASI_T8152_SETUP_OPC_RING_REQ) {
        ULONG count = (ULONG)(Msg0 & 0xFFFFFFFFu);
        uint32_t rxPages = ntasi_t8152_setup_rx_pages(count);
        ULONG totalBytes = (1u + rxPages) * NTASI_T8152_PAGE_SIZE;
        uint32_t off = 0u;
        uint64_t dva = 0u;
        uint64_t replies[3];

        if (ntasi_t8152_bump_alloc(&State->SetupAlloc, totalBytes, 0u, &off, &dva) ==
                NTASI_AOP_OK &&
            ntasi_t8152_setup_build_ring_reply(dva, dva + NTASI_T8152_PAGE_SIZE,
                                               rxPages, replies) == NTASI_AOP_OK) {
            RtlZeroMemory(State->ArenaVa + off, totalBytes);
            KeMemoryBarrier();
            (VOID)T8152MboxSend(smbox, Ep, replies[0]);
            (VOID)T8152MboxSend(smbox, Ep, replies[1]);
            (VOID)T8152MboxSend(smbox, Ep, replies[2]);
            if (Ep == 0x20u) State->SetupEpMask |= (1u << 0);
            else if (Ep == 0x21u) State->SetupEpMask |= (1u << 1);
            else if (Ep == 0x23u) State->SetupEpMask |= (1u << 2);
            else if (Ep == 0x30u) State->SetupEpMask |= (1u << 3);
            else if (Ep == 0x32u) State->SetupEpMask |= (1u << 4);
            else State->SetupEpMask |= (1u << 7);
            if (State->Prof.Board == NtasiAopBoardJ813)
                ntasi_t8142_setup_mark_ready(&State->SetupEps, Ep);
        } else {
            T8152_LOG(DPFLTR_ERROR_LEVEL, "setup SID1 alloc failed (ep=0x%02x rxPages=%u)",
                      Ep, rxPages);
        }
    }
}

static VOID T8152AfkDrainRx(PNTASI_AOP_T8152_STATE State, UCHAR Ep,
                            PNTASI_T8152_AFK_SLOT Slot)
{
    const struct ntasi_aop_afk_ring *rx = &Slot->Ep.rx;
    PUCHAR base = Slot->SharedVa;
    ULONG rptrOff;
    ULONG wptrOff;
    ULONG dataOff;
    ULONG rptr;
    ULONG wptr;
    ULONG guard = 0u;

    if (base == NULL || !Slot->Ep.have_rx)
        return;

    rptrOff = ntasi_aop_afk_ring_rptr_offset(rx);
    wptrOff = ntasi_aop_afk_ring_wptr_offset(rx);
    dataOff = ntasi_aop_afk_ring_data_offset(rx);

    rptr = *(volatile ULONG *)(base + rptrOff);
    wptr = *(volatile ULONG *)(base + wptrOff);

    while (rptr != wptr && guard < 64u) {
        uint32_t qeSize = 0u;
        uint32_t qeChannel = 0u;
        uint32_t qeType = 0u;
        uint32_t nextRptr = 0u;
        PUCHAR entryPtr;
        PUCHAR payload;
        struct ntasi_aop_epic_header hdr;

        guard++;
        KeMemoryBarrier();

        if (rptr + NTASI_AOP_QE_SIZE > rx->buf_size)
            rptr = 0u;

        entryPtr = base + dataOff + rptr;
        if (ntasi_aop_afk_qe_parse(entryPtr, NTASI_AOP_QE_SIZE,
                                   &qeSize, &qeChannel, &qeType) != NTASI_AOP_OK) {
            rptr = wptr;
            break;
        }

        if (ntasi_aop_afk_rx_rewinds(rx, rptr, qeSize)) {
            rptr = 0u;
            entryPtr = base + dataOff;
            if (ntasi_aop_afk_qe_parse(entryPtr, NTASI_AOP_QE_SIZE,
                                       &qeSize, &qeChannel, &qeType) != NTASI_AOP_OK) {
                rptr = wptr;
                break;
            }
        }

        payload = entryPtr + NTASI_AOP_QE_SIZE;
        if (Ep == NTASI_T8152_AFK_AUDIO_EP_DEFAULT || Ep == State->AudioEp)
            State->Ep22RxCount++;
        if (qeSize >= NTASI_AOP_EPIC_HEADER_SIZE &&
            ntasi_aop_epic_header_decode(payload, qeSize, &hdr) == NTASI_AOP_OK) {
            const uint8_t *body = payload + NTASI_AOP_EPIC_HEADER_SIZE;
            size_t bodyLen = qeSize - NTASI_AOP_EPIC_HEADER_SIZE;

            /* EPIC v4 (T8140/T8152) places tag at offset 0x20 after 8-byte sub_timestamp. */
            if (hdr.sub_version >= 4u)
                hdr.tag = (uint16_t)payload[0x20u] | ((uint16_t)payload[0x21u] << 8);

            if (hdr.category == NTASI_AOP_EPIC_CATEGORY_REPORT &&
                hdr.subtype == NTASI_AOP_EPIC_SUBTYPE_STD_SERVICE) {
                struct ntasi_aop_service_announce svc;
                if (ntasi_aop_service_announce_parse(body, bodyLen, &svc) == NTASI_AOP_OK) {
                    ULONG k;
                    BOOLEAN dup = FALSE;
                    if (hdr.sub_version != 0u)
                        Slot->SubVersion = hdr.sub_version;
                    for (k = 0u; k < State->BrokerServiceCount; k++) {
                        if (State->BrokerServices[k].Ep == Ep &&
                            State->BrokerServices[k].Chan == svc.channel) {
                            dup = TRUE;
                            break;
                        }
                    }
                    if (!dup && State->BrokerServiceCount < NTASI_AOP_BROKER_MAX_SERVICES) {
                        PNTASI_AOP_SENSOR_SVC_ENTRY se =
                            &State->BrokerServices[State->BrokerServiceCount++];
                        RtlZeroMemory(se, sizeof(*se));
                        se->Ep = Ep;
                        se->Chan = svc.channel;
                        for (k = 0u; k < sizeof(se->Name) - 1u && svc.name[k] != '\0'; k++)
                            se->Name[k] = svc.name[k];
                    }
                    T8152_LOG(DPFLTR_INFO_LEVEL,
                              "AFK ep 0x%02x announced service '%s' chan=%u sub_ver=%u",
                              Ep, svc.name, svc.channel, hdr.sub_version);
                    if (ntasi_aop_service_is_audio(&svc)) {
                        State->AudioEp = Ep;
                        State->AudioChannel = svc.channel;
                        State->EpicSubVersion = (hdr.sub_version == 4u) ? 4u : 2u;
                        State->AfkEp = Slot->Ep;
                        State->AfkSharedVa = Slot->SharedVa;
                        State->AfkSharedDva = Slot->SharedDva;
                        State->AfkSharedLen = Slot->SharedLen;
                        State->AudioServiceFound = TRUE;
                    }
                }
            } else if (hdr.category == NTASI_AOP_EPIC_CATEGORY_REPORT &&
                       (hdr.subtype == 0x00C4u || hdr.subtype == 0x00C2u ||
                        hdr.subtype == 0x00C1u)) {
                ULONG slotIdx;
                ULONG copyLen = (ULONG)(bodyLen < NTASI_AOP_BROKER_REPORT_MAX_BYTES
                                            ? bodyLen
                                            : NTASI_AOP_BROKER_REPORT_MAX_BYTES);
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
                State->SensorReports[slotIdx].Subtype = hdr.subtype;
                State->SensorReports[slotIdx].Chan = qeChannel;
                State->SensorReports[slotIdx].Len = copyLen;
                if (copyLen > 0u)
                    RtlCopyMemory(State->SensorReports[slotIdx].Data, body, copyLen);
            } else if (hdr.category == NTASI_AOP_EPIC_CATEGORY_REPLY) {
                /* Capture reply for any brokered AFK endpoint/channel. */
                State->BrokerReplyReceived = TRUE;
                State->BrokerReplyEp = Ep;
                State->BrokerReplyChan = qeChannel;
                State->BrokerReplySub = hdr.subtype;
                if (bodyLen >= 4u) {
                    ULONG extra = (ULONG)(bodyLen - 4u);
                    State->BrokerReplyRc = (ULONG)body[0] | ((ULONG)body[1] << 8) |
                                           ((ULONG)body[2] << 16) | ((ULONG)body[3] << 24);
                    if (extra > sizeof(State->BrokerReplyExtra))
                        extra = (ULONG)sizeof(State->BrokerReplyExtra);
                    State->BrokerReplyExtraLen = extra;
                    if (extra > 0u)
                        RtlCopyMemory(State->BrokerReplyExtra, body + 4u, extra);
                } else {
                    State->BrokerReplyRc = 0xFFFFFFFFu;
                    State->BrokerReplyExtraLen = 0u;
                }

                if (Ep == State->AudioEp) {
                    struct ntasi_aop_reply rep;
                    if (ntasi_aop_reply_parse(&hdr, body, bodyLen, &rep) == NTASI_AOP_OK) {
                        (VOID)ntasi_aop_call_complete(&State->Calls, hdr.tag, rep.retcode);
                        State->LastReplyHdr = hdr;
                        State->LastReplyRetcode = rep.retcode;
                        State->LastReplyLen = (ULONG)(bodyLen < sizeof(State->LastReplyBuf)
                                                          ? bodyLen
                                                          : sizeof(State->LastReplyBuf));
                        if (State->LastReplyLen > 0u)
                            RtlCopyMemory(State->LastReplyBuf, body, State->LastReplyLen);
                        State->LastReplyValid = TRUE;
                    }
                }
            }
        }

        if (ntasi_aop_afk_rx_advance(rx, rptr, qeSize, &nextRptr) != NTASI_AOP_OK) {
            rptr = wptr;
            break;
        }
        rptr = nextRptr;
        *(volatile ULONG *)(base + rptrOff) = rptr;
        KeMemoryBarrier();
        wptr = *(volatile ULONG *)(base + wptrOff);
    }
}

static VOID T8152HandleAfkDoorbell(PNTASI_AOP_T8152_STATE State, UCHAR Ep, ULONGLONG Msg0)
{
    PNTASI_T8152_MBOX mbox = &State->Mbox;
    PNTASI_T8152_AFK_SLOT slot;
    struct ntasi_aop_afk_event ev;
    int rc;

    if (Ep < 0x20u || (ULONG)(Ep - 0x20u) >= NTASI_T8152_AFK_SLOT_COUNT)
        return;
    slot = &State->AfkSlots[Ep - 0x20u];
    if (!slot->Started)
        return;

    if (Ep == NTASI_T8152_AFK_AUDIO_EP_DEFAULT) {
        State->Ep22MsgCount++;
        State->Ep22LastOpc = (ULONG)((Msg0 >> 48) & 0xFFFFu);
    }

    rc = ntasi_aop_afk_endpoint_recv(&slot->Ep, Msg0, &ev);
    if (rc != NTASI_AOP_OK) {
        T8152_LOG(DPFLTR_WARNING_LEVEL, "AFK ep=0x%02x doorbell error rc=%d msg=0x%llx",
                  Ep, rc, Msg0);
        return;
    }

    switch (ev.action) {
    case NTASI_AOP_ACT_SEND_INIT_ACK:
        (VOID)T8152MboxSend(mbox, Ep, ntasi_aop_afk_msg_init_ack());
        break;

    case NTASI_AOP_ACT_ALLOC_BUFFER: {
        ULONG bytes = (ULONG)ev.param;
        uint32_t off = 0u;
        uint64_t dva = 0u;
        uint64_t ack = 0u;
        if (Ep == NTASI_T8152_AFK_AUDIO_EP_DEFAULT)
            State->Ep22GetBufBytes = bytes;
        if (bytes == 0u || bytes > (1024u * 1024u)) {
            T8152_LOG(DPFLTR_ERROR_LEVEL, "AFK ep=0x%02x GET_BUF invalid size %u", Ep, bytes);
            break;
        }
        if (ntasi_t8152_bump_alloc(&State->RtkitAlloc, bytes, NTASI_T8152_PAGE_SIZE,
                                   &off, &dva) == NTASI_AOP_OK &&
            ntasi_aop_afk_msg_getbuf_ack(dva, &ack) == NTASI_AOP_OK) {
            RtlZeroMemory(State->ArenaVa + off, bytes);
            KeMemoryBarrier();
            slot->SharedVa = State->ArenaVa + off;
            slot->SharedDva = dva;
            slot->SharedLen = bytes;
            (VOID)T8152MboxSend(mbox, Ep, ack);
        } else {
            T8152_LOG(DPFLTR_ERROR_LEVEL, "AFK ep=0x%02x GET_BUF(%u) arena alloc failed",
                      Ep, bytes);
        }
        break;
    }

    case NTASI_AOP_ACT_SET_RX:
    case NTASI_AOP_ACT_SET_TX: {
        BOOLEAN isRx = (ev.action == NTASI_AOP_ACT_SET_RX);
        uint32_t initSize = 0u;
        uint32_t initOff = 0u;
        uint32_t bufsz;
        struct ntasi_aop_afk_ring ring;
        struct ntasi_aop_afk_event startEv;

        ntasi_aop_afk_rb_decode_init(ev.param, &initSize, &initOff);
        if (slot->SharedVa == NULL || initOff + 4u > slot->SharedLen)
            break;
        KeMemoryBarrier();
        bufsz = *(volatile ULONG *)(slot->SharedVa + initOff);
        if (ntasi_aop_afk_ring_parse(ev.param, bufsz, slot->SharedLen, &ring) ==
            NTASI_AOP_OK) {
            if (ntasi_aop_afk_endpoint_set_ring(&slot->Ep, isRx != FALSE, &ring,
                                                &startEv) == NTASI_AOP_OK &&
                startEv.action == NTASI_AOP_ACT_SEND_START) {
                (VOID)T8152MboxSend(mbox, Ep, ntasi_aop_afk_msg_start());
            }
        }
        break;
    }

    case NTASI_AOP_ACT_DRAIN_RX:
        T8152AfkDrainRx(State, Ep, slot);
        break;

    default:
        break;
    }
}

static BOOLEAN T8152PumpMailboxesOnce(PNTASI_AOP_T8152_STATE State)
{
    ULONGLONG m0;
    UCHAR ep;
    BOOLEAN any = FALSE;

    while (T8152MboxTryRecv(&State->Mbox, &m0, &ep)) {
        any = TRUE;
        if (ep == 0u) {
            ULONG type = (ULONG)((m0 >> 52) & 0xFFu);
            if (type == 3u)
                (VOID)T8152MboxSend(&State->Mbox, 0u, (4ULL << 52));
        } else if (ep < 0x20u) {
            T8152ServiceSysEpMsg(State, ep, m0);
        } else if ((ULONG)(ep - 0x20u) < NTASI_T8152_AFK_SLOT_COUNT) {
            T8152HandleAfkDoorbell(State, ep, m0);
        }
    }

    while (T8152MboxTryRecv(&State->SetupMbox, &m0, &ep)) {
        any = TRUE;
        T8152ServiceSetupMsg(State, ep, m0, NULL, NULL, NULL);
    }
    return any;
}

static BOOLEAN g_T8152AopStartedOnce = FALSE;

/*
 * Stage 3 of both boots: start every advertised AFK application endpoint
 * (0x20..0x30) and wait for the "aop-audio" service announcement.
 */
static NTSTATUS T8152BootStartAfk(PNTASI_AOP_T8152_STATE State)
{
    PNTASI_T8152_MBOX mbox = &State->Mbox;
    UCHAR candidateEp;
    NTSTATUS status;
    ULONGLONG stageStart;
    ULONGLONG stageDeadline;

    /* Stage 3: Start ALL advertised AFK application endpoints (0x20..0x2E) just like
     * Linux aop.rs:1440. T8152 AOP serializes AFK bring-up across all 12 endpoints
     * (starting at 0x2c and working through to 0x22 "aop-audio"). */
    ntasi_aop_call_table_init(&State->Calls);
    State->EpicSubVersion = 2u;
    State->AudioEp = NTASI_T8152_AFK_AUDIO_EP_DEFAULT;
    State->AfkSharedVa = NULL;
    State->AfkSharedDva = 0ULL;
    State->AfkSharedLen = 0u;
    State->AfkTxWptr = 0u;
    State->Ep22MsgCount = 0u;
    State->Ep22LastOpc = 0u;
    State->Ep22GetBufBytes = 0u;
    State->Ep22RxCount = 0u;
    RtlZeroMemory(State->AfkSlots, sizeof(State->AfkSlots));

    for (ULONG idx = 0u; idx < NTASI_T8152_AFK_SLOT_COUNT; idx++) {
        if ((State->AppEpMask & (1u << idx)) == 0u)
            continue;
        candidateEp = (UCHAR)(0x20u + idx);
        ntasi_aop_afk_endpoint_init(&State->AfkSlots[idx].Ep, candidateEp);
        State->AfkSlots[idx].Ep.state = NTASI_AOP_EP_INIT_SENT;
        State->AfkSlots[idx].Started = TRUE;

        status = T8152MboxSend(mbox, 0u, (5ULL << 52) | ((ULONGLONG)candidateEp << 32) | 2ULL);
        if (!NT_SUCCESS(status))
            return status;
        status = T8152MboxSend(mbox, candidateEp, ntasi_aop_afk_msg_init());
        if (!NT_SUCCESS(status))
            return status;
        (VOID)T8152PumpMailboxesOnce(State);
    }

    stageStart = T8152Now100ns();
    stageDeadline = stageStart + 8000ULL * 10000ULL;
    {
        ULONGLONG lastAct = stageStart;
        while (T8152Now100ns() < stageDeadline && !State->AudioServiceFound) {
            if (T8152PumpMailboxesOnce(State))
                lastAct = T8152Now100ns();
            if (!State->AudioServiceFound)
                T8152PollPause(lastAct);
        }
    }

    if (!State->AudioServiceFound) {
        /* Pack Stage 2/3 AFK diagnostics into unused status fields for offline inspection. */
        PNTASI_T8152_AFK_SLOT s22 = &State->AfkSlots[NTASI_T8152_AFK_AUDIO_EP_DEFAULT - 0x20u];
        State->AudioChannel = (((ULONG)s22->Ep.state & 0xFFu) << 24) |
                              ((State->Ep22MsgCount & 0xFFu) << 16) |
                              (State->Ep22LastOpc & 0xFFFFu);
        State->JackChipId = ((State->SetupEpMask & 0xFFu) << 24) |
                            ((State->Ep22RxCount & 0xFFu) << 16) |
                            ((State->Ep22GetBufBytes >> 6) & 0xFFFFu);
        T8152_LOG(DPFLTR_ERROR_LEVEL,
                  "AOP AFK 'aop-audio' not found (st=%u msgs=%u lastOpc=0x%x buf=%u rx=%u setupMask=0x%x)",
                  (ULONG)s22->Ep.state, State->Ep22MsgCount, State->Ep22LastOpc,
                  State->Ep22GetBufBytes, State->Ep22RxCount, State->SetupEpMask);
        return STATUS_DEVICE_NOT_READY;
    }

    T8152_LOG(DPFLTR_INFO_LEVEL,
              "AOP AFK 'aop-audio' ready on ep=0x%02x chan=%u epic_sub_ver=%u",
              State->AudioEp, State->AudioChannel, State->EpicSubVersion);
    return STATUS_SUCCESS;
}


static NTSTATUS T8152BootAop(PNTASI_AOP_T8152_STATE State)
{
    PVOID asc = State->Mapped[NTASI_T8152_RES_ASC];
    PNTASI_T8152_MBOX mbox = &State->Mbox;
    PNTASI_T8152_MBOX smbox = &State->SetupMbox;
    ULONG ctl;
    ULONG ctlBefore;
    ULONG iopState = 0u;
    ULONG apState = 0u;
    ULONGLONG stageStart;
    ULONGLONG stageDeadline;
    ULONGLONG quietStart = 0ULL;
    ULONGLONG helloStart = 0ULL;
    BOOLEAN setupHello = FALSE;
    BOOLEAN setupPwrInitSent = FALSE;
    ULONG setupApState = 0u;

    /* NEVER touch AOP SRAM on T8152. T8152 AOP is started at most once per boot
     * (Linux aop.rs:2837 STARTED_ONCE). Check ASC CPU_CONTROL bit 4 == 0, then set. */
    ctl = T8152Read32(asc, NTASI_AOP_CPU_CONTROL);
    ctlBefore = ctl;
    if ((ctl & NTASI_AOP_CPU_RUN) != 0u) {
        T8152_LOG(DPFLTR_WARNING_LEVEL,
                  "ASC CPU_CONTROL already has CPU_RUN set (0x%08x); attempting attach",
                  ctl);
    } else if (g_T8152AopStartedOnce) {
        T8152_LOG(DPFLTR_ERROR_LEVEL, "T8152 AOP already attempted once this boot");
        return STATUS_DEVICE_NOT_READY;
    } else {
        g_T8152AopStartedOnce = TRUE;
        T8152Write32(asc, NTASI_AOP_CPU_CONTROL, ctl | NTASI_AOP_CPU_RUN);
        ctl = T8152Read32(asc, NTASI_AOP_CPU_CONTROL);
        if ((ctl & NTASI_AOP_CPU_RUN) == 0u) {
            T8152_LOG(DPFLTR_ERROR_LEVEL, "ASC CPU_RUN did not latch (0x%08x)", ctl);
            return STATUS_IO_DEVICE_ERROR;
        }
    }

    /* Stage 1: boot_early_ap on aop_mbox (hold aop_setup_mbox unread).
     * Matches Linux aop.rs:1427: NO wake message sent; wait for unprompted HELLO. */
    stageStart = T8152Now100ns();
    stageDeadline = stageStart + 5000ULL * 10000ULL;
    {
        ULONGLONG lastAct = stageStart;
        while (T8152Now100ns() < stageDeadline) {
            ULONGLONG m0;
            UCHAR ep;
            BOOLEAN any = FALSE;

            while (T8152Now100ns() < stageDeadline && T8152MboxTryRecv(mbox, &m0, &ep)) {
                any = TRUE;
                lastAct = T8152Now100ns();
                if (ep == 0u) {
                    ULONG type = (ULONG)((m0 >> 52) & 0xFFu);
                    if (type == 1u) {
                        ULONG hi = (ULONG)((m0 >> 16) & 0xFFFFu);
                        ULONG want = (hi < 12u) ? hi : 12u;
                        State->RtkitVersion = want;
                        (VOID)T8152MboxSend(mbox, 0u,
                                            (2ULL << 52) | ((ULONGLONG)want << 16) | want);
                    } else if (type == 8u) {
                        ULONG base = (ULONG)((m0 >> 32) & 7u);
                        ULONG bm = (ULONG)(m0 & 0xFFFFFFFFu);
                        BOOLEAN last = ((m0 & (1ULL << 51)) != 0ULL);
                        if (base == 0u)
                            State->SystemEpMask |= bm;
                        else if (base == 1u)
                            State->AppEpMask |= bm;
                        (VOID)T8152MboxSend(mbox, 0u,
                                            (8ULL << 52) | ((ULONGLONG)base << 32) |
                                            (last ? (1ULL << 51) : 1ULL));
                        if (last) {
                            static const UCHAR sysEps[] = { 1u, 2u, 3u, 4u, 8u, 0xAu };
                            ULONG k;
                            for (k = 0u; k < RTL_NUMBER_OF(sysEps); k++) {
                                if ((State->SystemEpMask & (1u << sysEps[k])) != 0u) {
                                    (VOID)T8152MboxSend(mbox, 0u,
                                                        (5ULL << 52) | ((ULONGLONG)sysEps[k] << 32) | 2ULL);
                                }
                            }
                            /* boot_early_ap: send SET_AP_PWR(0x20) BEFORE waiting for IOP_PWR_ACK! */
                            (VOID)T8152MboxSend(mbox, 0u, (0xBULL << 52) | 0x20ULL);
                        }
                    } else if (type == 7u) {
                        iopState = (ULONG)(m0 & 0xFFFFu);
                    } else if (type == 0xBu) {
                        apState = (ULONG)(m0 & 0xFFFFu);
                    } else if (type == 3u) {
                        (VOID)T8152MboxSend(mbox, 0u, (4ULL << 52));
                    }
                } else if (ep < 0x20u) {
                    T8152ServiceSysEpMsg(State, ep, m0);
                }
            }

            if (iopState == 0x20u && apState == 0x20u) {
                State->AopBooted = TRUE;
                break;
            }
            if (!any)
                T8152PollPause(lastAct);
        }
    }

    if (!State->AopBooted) {
        if (State->RtkitVersion == 0u) {
            /* Snapshot ASC + mailbox status into status report fields for offline diagnosis. */
            State->AudioChannel = ((ctlBefore & 0xFFFFu) << 16) | (T8152Read32(asc, NTASI_AOP_CPU_CONTROL) & 0xFFFFu);
            State->AudioEp = (UCHAR)(T8152Read32(asc, 0x48u) & 0xFFu);
            State->SystemEpMask = T8152MboxStatus(mbox);
            State->AppEpMask = T8152MboxStatus(smbox);
        } else {
            State->AudioChannel = ((iopState & 0xFFFFu) << 16) | (apState & 0xFFFFu);
            State->AudioEp = (UCHAR)(T8152Read32(asc, 0x48u) & 0xFFu);
        }
        T8152_LOG(DPFLTR_ERROR_LEVEL,
                  "AOP Stage 1 boot_early_ap timed out (rtk=%u iop=0x%x ap=0x%x sys=0x%x app=0x%x)",
                  State->RtkitVersion, iopState, apState, State->SystemEpMask, State->AppEpMask);
        /* NEVER clear CPU_RUN once set on T8152: halting AOP permanently wedges it at sts=0x0E. */
        return STATUS_IO_TIMEOUT;
    }

    T8152_LOG(DPFLTR_INFO_LEVEL,
              "AOP Stage 1 complete (RTKit v%u, sys=0x%08x, app=0x%08x)",
              State->RtkitVersion, State->SystemEpMask, State->AppEpMask);

    /* Stage 2: drain aop_setup_mbox until AP power ON and all 5 setup endpoints
     * (0x20, 0x21, 0x23, 0x30, 0x32) have received their SID1 rings (or 4 s deadline). */
    stageStart = T8152Now100ns();
    stageDeadline = stageStart + 4000ULL * 10000ULL;
    {
        ULONGLONG lastAct = stageStart;
        while (T8152Now100ns() < stageDeadline) {
            ULONGLONG m0;
            UCHAR ep;
            BOOLEAN anySetup = FALSE;
            BOOLEAN anyMbox = FALSE;

            while (T8152Now100ns() < stageDeadline && T8152MboxTryRecv(mbox, &m0, &ep)) {
                anyMbox = TRUE;
                lastAct = T8152Now100ns();
                if (ep == 0u && ((m0 >> 52) & 0xFFu) == 3u)
                    (VOID)T8152MboxSend(mbox, 0u, (4ULL << 52));
                else if (ep < 0x20u)
                    T8152ServiceSysEpMsg(State, ep, m0);
            }

            while (T8152Now100ns() < stageDeadline && T8152MboxTryRecv(smbox, &m0, &ep)) {
                anySetup = TRUE;
                lastAct = T8152Now100ns();
                quietStart = 0ULL;
                T8152ServiceSetupMsg(State, ep, m0, &setupHello, &setupPwrInitSent,
                                     &setupApState);
                if (setupHello && helloStart == 0ULL)
                    helloStart = T8152Now100ns();
            }

            if (setupHello && !setupPwrInitSent &&
                T8152Now100ns() >= helloStart + 1000ULL * 10000ULL) {
                (VOID)T8152MboxSend(smbox, 0u, NTASI_T8152_SETUP_PWR_INIT);
                setupPwrInitSent = TRUE;
            }

            if (setupApState == 0x20u && (State->SetupEpMask & 0x1Fu) == 0x1Fu) {
                if (!anySetup && !anyMbox) {
                    if (quietStart == 0ULL)
                        quietStart = T8152Now100ns();
                    else if (T8152Now100ns() >= quietStart + 50ULL * 10000ULL) {
                        State->SetupDone = TRUE;
                        break;
                    }
                } else {
                    quietStart = 0ULL;
                }
            }

            if (!anySetup && !anyMbox)
                T8152PollPause(lastAct);
        }
    }

    T8152_LOG(DPFLTR_INFO_LEVEL,
              "AOP Stage 2 setup-port %s (setupAp=0x%x epMask=0x%x)",
              State->SetupDone ? "complete" : "timed out (continuing)",
              setupApState, State->SetupEpMask);

    return T8152BootStartAfk(State);
}

/*
 * T8142 / J813 boot (Linux aop.rs HW_CFG_T8142, and the sequence AppleAopSensors
 * runs on J813 today): iBoot leaves the AOP halted with the boot arguments it
 * wants, so only CPU_RUN is set -- no SRAM is touched. Then:
 *   1. RTKit on the ASC v4 mailbox: wake (IOP power INIT), HELLO, EPMAP, the
 *      system endpoints, AP power ON once the IOP reports ON. The setup port
 *      is serviced from the start (its HELLO and EPMAP arrive meanwhile).
 *   2. Setup port: once the EPMAP is complete, AP power INIT, then wait for
 *      AP power ON and ring pages for every endpoint the EPMAP named.
 *   3. AFK endpoints, as on J804.
 * A running AOP is refused: it means another owner (AppleAopSensors with the
 * pre-audio ACPI table, or an earlier load of this driver) is driving it.
 */
static NTSTATUS T8142BootAop(PNTASI_AOP_T8152_STATE State)
{
    PVOID asc = State->Mapped[NTASI_T8152_RES_ASC];
    PNTASI_T8152_MBOX mbox = &State->Mbox;
    PNTASI_T8152_MBOX smbox = &State->SetupMbox;
    ULONG ctl;
    ULONG iopState = 0u;
    ULONG apState = 0u;
    BOOLEAN apPwrSent = FALSE;
    BOOLEAN setupHello = FALSE;
    BOOLEAN setupPwrSent = FALSE;
    ULONGLONG stageStart;
    ULONGLONG stageDeadline;
    ULONGLONG lastAct;
    ULONGLONG m0;
    UCHAR ep;

    ntasi_t8142_setup_init(&State->SetupEps);
    State->SetupApState = 0u;

    ctl = T8152Read32(asc, NTASI_AOP_CPU_CONTROL);
    if ((ctl & NTASI_AOP_CPU_RUN) != 0u) {
        State->AudioChannel = ctl;
        T8152_LOG(DPFLTR_ERROR_LEVEL,
                  "J813 AOP already running (CPU_CONTROL=0x%08x): another owner; refusing",
                  ctl);
        return STATUS_DEVICE_BUSY;
    }
    if (g_T8152AopStartedOnce) {
        T8152_LOG(DPFLTR_ERROR_LEVEL, "J813 AOP already attempted once this boot");
        return STATUS_DEVICE_NOT_READY;
    }
    g_T8152AopStartedOnce = TRUE;

    T8152Write32(asc, NTASI_AOP_CPU_CONTROL, ctl | NTASI_AOP_CPU_RUN);
    ctl = T8152Read32(asc, NTASI_AOP_CPU_CONTROL);
    if ((ctl & NTASI_AOP_CPU_RUN) == 0u) {
        T8152_LOG(DPFLTR_ERROR_LEVEL, "J813 ASC CPU_RUN did not latch (0x%08x)", ctl);
        return STATUS_IO_DEVICE_ERROR;
    }
    (VOID)T8152MboxSend(mbox, 0u, NTASI_T8142_RTKIT_WAKE);

    /* Stage 1: RTKit up to AP power ON (5 s). */
    stageStart = T8152Now100ns();
    stageDeadline = stageStart + 5000ULL * 10000ULL;
    lastAct = stageStart;
    while (T8152Now100ns() < stageDeadline) {
        BOOLEAN any = FALSE;

        while (T8152MboxTryRecv(smbox, &m0, &ep)) {
            any = TRUE;
            T8152ServiceSetupMsg(State, ep, m0, &setupHello, NULL, NULL);
        }
        while (T8152Now100ns() < stageDeadline && T8152MboxTryRecv(mbox, &m0, &ep)) {
            any = TRUE;
            if (ep == 0u) {
                ULONG type = (ULONG)((m0 >> 52) & 0xFFu);
                if (type == 1u) {
                    ULONG hi = (ULONG)((m0 >> 16) & 0xFFFFu);
                    ULONG want = (hi < 12u) ? hi : 12u;
                    State->RtkitVersion = want;
                    (VOID)T8152MboxSend(mbox, 0u,
                                        (2ULL << 52) | ((ULONGLONG)want << 16) | want);
                } else if (type == 8u) {
                    ULONG base = (ULONG)((m0 >> 32) & 7u);
                    ULONG bm = (ULONG)(m0 & 0xFFFFFFFFu);
                    BOOLEAN last = ((m0 & (1ULL << 51)) != 0ULL);
                    if (base == 0u)
                        State->SystemEpMask |= bm;
                    else if (base == 1u)
                        State->AppEpMask |= bm;
                    (VOID)T8152MboxSend(mbox, 0u,
                                        (8ULL << 52) | ((ULONGLONG)base << 32) |
                                        (last ? (1ULL << 51) : 1ULL));
                    if (last) {
                        static const UCHAR sysEps[] = { 1u, 2u, 3u, 4u, 8u, 0xAu };
                        ULONG k;
                        for (k = 0u; k < RTL_NUMBER_OF(sysEps); k++) {
                            if ((State->SystemEpMask & (1u << sysEps[k])) != 0u)
                                (VOID)T8152MboxSend(mbox, 0u,
                                                    (5ULL << 52) |
                                                    ((ULONGLONG)sysEps[k] << 32) | 2ULL);
                        }
                    }
                } else if (type == 7u) {
                    iopState = (ULONG)(m0 & 0xFFFFu);
                    if ((iopState & 0xFFu) == 0x20u && !apPwrSent) {
                        (VOID)T8152MboxSend(mbox, 0u, (0xBULL << 52) | 0x20ULL);
                        apPwrSent = TRUE;
                    }
                } else if (type == 0xBu) {
                    apState = (ULONG)(m0 & 0xFFFFu);
                } else if (type == 3u) {
                    (VOID)T8152MboxSend(mbox, 0u, (4ULL << 52));
                }
            } else if (ep < 0x20u) {
                T8152ServiceSysEpMsg(State, ep, m0);
            }
        }
        if (any)
            lastAct = T8152Now100ns();
        if ((apState & 0xFFu) == 0x20u) {
            State->AopBooted = TRUE;
            break;
        }
        if (!any)
            T8152PollPause(lastAct);
    }

    if (!State->AopBooted) {
        State->AudioChannel = ((iopState & 0xFFFFu) << 16) | (apState & 0xFFFFu);
        State->AudioEp = (UCHAR)(T8152Read32(asc, 0x48u) & 0xFFu);
        State->JackChipId = T8152MboxStatus(mbox);
        T8152_LOG(DPFLTR_ERROR_LEVEL,
                  "J813 AOP RTKit timed out (rtk=%u iop=0x%x ap=0x%x sys=0x%x app=0x%x hello=%u)",
                  State->RtkitVersion, iopState, apState, State->SystemEpMask,
                  State->AppEpMask, setupHello ? 1u : 0u);
        /* Never clear CPU_RUN: a halted-again AOP cannot be restarted this boot. */
        return STATUS_IO_TIMEOUT;
    }

    T8152_LOG(DPFLTR_INFO_LEVEL, "J813 AOP RTKit up (v%u, sys=0x%08x, app=0x%08x)",
              State->RtkitVersion, State->SystemEpMask, State->AppEpMask);

    /* Stage 2: setup port. Wait up to 1 s for the map to complete, request AP
     * power, then up to 8 s for AP power ON and every endpoint's rings. */
    stageStart = T8152Now100ns();
    stageDeadline = stageStart + 9000ULL * 10000ULL;
    lastAct = stageStart;
    while (T8152Now100ns() < stageDeadline) {
        BOOLEAN any = FALSE;

        while (T8152MboxTryRecv(smbox, &m0, &ep)) {
            any = TRUE;
            T8152ServiceSetupMsg(State, ep, m0, &setupHello, NULL, NULL);
        }
        while (T8152MboxTryRecv(mbox, &m0, &ep)) {
            any = TRUE;
            if (ep == 0u && ((m0 >> 52) & 0xFFu) == 3u)
                (VOID)T8152MboxSend(mbox, 0u, (4ULL << 52));
            else if (ep < 0x20u && ep != 0u)
                T8152ServiceSysEpMsg(State, ep, m0);
        }
        if (any)
            lastAct = T8152Now100ns();

        if (!setupPwrSent &&
            (State->SetupEps.map_done || T8152Now100ns() >= stageStart + 1000ULL * 10000ULL)) {
            if (!State->SetupEps.map_done)
                T8152_LOG(DPFLTR_WARNING_LEVEL, "J813 setup EPMAP incomplete before AP power");
            (VOID)T8152MboxSend(smbox, 0u, NTASI_T8152_SETUP_PWR_INIT);
            setupPwrSent = TRUE;
        }
        if (setupPwrSent && (State->SetupApState & 0xFFu) == 0x20u &&
            ntasi_t8142_setup_all_ready(&State->SetupEps)) {
            State->SetupDone = TRUE;
            break;
        }
        if (!any)
            T8152PollPause(lastAct);
    }

    T8152_LOG(DPFLTR_INFO_LEVEL,
              "J813 setup port %s (ap=0x%x eps=%u ready=0x%x hello=%u)",
              State->SetupDone ? "complete" : "timed out (continuing)",
              State->SetupApState, State->SetupEps.count, State->SetupEps.ready_mask,
              setupHello ? 1u : 0u);

    return T8152BootStartAfk(State);
}

static NTSTATUS T8152EpicWrappedCall(PNTASI_AOP_T8152_STATE State,
                                     const UCHAR *Payload, ULONG PayloadLen,
                                     PULONG OutRetcode, PULONG OutValueU32)
{
    const struct ntasi_aop_afk_ring *tx = &State->AfkEp.tx;
    struct ntasi_aop_afk_tx_plan plan;
    uint16_t tag = 0u;
    uint8_t qeHdr[NTASI_AOP_QE_SIZE];
    uint8_t epicHdr[NTASI_AOP_EPIC_HEADER_SIZE];
    ULONG rptrOff;
    ULONG wptrOff;
    ULONG dataOff;
    ULONG rptr;
    ULONG oldWptr;
    ULONG totalPayload;
    ULONGLONG callDeadline;
    NTSTATUS status;

    if (!State->AudioServiceFound || State->AfkSharedVa == NULL || !State->AfkEp.have_tx)
        return STATUS_DEVICE_NOT_READY;

    (VOID)T8152PumpMailboxesOnce(State);

    if (ntasi_aop_call_alloc(&State->Calls, NTASI_AOP_EPIC_SUBTYPE_WRAPPED_CALL, &tag) !=
        NTASI_AOP_OK)
        return STATUS_INSUFFICIENT_RESOURCES;

    totalPayload = NTASI_AOP_EPIC_HEADER_SIZE + PayloadLen;
    rptrOff = ntasi_aop_afk_ring_rptr_offset(tx);
    wptrOff = ntasi_aop_afk_ring_wptr_offset(tx);
    dataOff = ntasi_aop_afk_ring_data_offset(tx);
    rptr = *(volatile ULONG *)(State->AfkSharedVa + rptrOff);
    oldWptr = *(volatile ULONG *)(State->AfkSharedVa + wptrOff);
    State->AfkTxWptr = oldWptr;

    if (ntasi_aop_afk_tx_plan(tx, rptr, oldWptr, totalPayload, &plan) !=
        NTASI_AOP_OK) {
        (VOID)ntasi_aop_call_release(&State->Calls, tag);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    if (plan.rewound && oldWptr + NTASI_AOP_QE_SIZE > tx->buf_size) {
        (VOID)ntasi_aop_call_release(&State->Calls, tag);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    State->AfkEp.seq++;
    if (ntasi_t8152_epic_build_notify(State->EpicSubVersion, State->AfkEp.seq,
                                      NTASI_AOP_EPIC_SUBTYPE_WRAPPED_CALL, tag,
                                      PayloadLen, epicHdr, sizeof(epicHdr)) != NTASI_AOP_OK ||
        ntasi_aop_afk_qe_pack(State->AudioChannel, NTASI_AOP_EPIC_TYPE_NOTIFY,
                              totalPayload, qeHdr, sizeof(qeHdr)) != NTASI_AOP_OK) {
        (VOID)ntasi_aop_call_release(&State->Calls, tag);
        return STATUS_INVALID_PARAMETER;
    }
    {
        /* Both EPIC v2 and v4 store inline_len (reply payload capacity) at offset 0x24..0x27. */
        ULONG replyCap = (OutValueU32 != NULL) ? 8u : 0u;
        if (State->EpicSubVersion >= 4u) {
            /* EPICHeaderV4: 0x18..0x1F sub_timestamp=0, 0x20..0x21 tag. */
            epicHdr[0x18u] = 0u;
            epicHdr[0x19u] = 0u;
            epicHdr[0x20u] = (uint8_t)(tag & 0xFFu);
            epicHdr[0x21u] = (uint8_t)((tag >> 8) & 0xFFu);
        }
        epicHdr[0x24u] = (uint8_t)(replyCap & 0xFFu);
        epicHdr[0x25u] = (uint8_t)((replyCap >> 8) & 0xFFu);
        epicHdr[0x26u] = (uint8_t)((replyCap >> 16) & 0xFFu);
        epicHdr[0x27u] = (uint8_t)((replyCap >> 24) & 0xFFu);
    }

    State->LastReplyValid = FALSE;

    if (plan.rewound) {
        /* Mirror the QE header at oldWptr so AOP firmware sees the oversize
         * entry at its current rptr and rewinds to offset 0 before reading. */
        RtlCopyMemory(State->AfkSharedVa + dataOff + oldWptr, qeHdr, sizeof(qeHdr));
    }
    RtlCopyMemory(State->AfkSharedVa + dataOff + plan.entry_offset, qeHdr, sizeof(qeHdr));
    RtlCopyMemory(State->AfkSharedVa + dataOff + plan.payload_offset, epicHdr, sizeof(epicHdr));
    if (PayloadLen > 0u) {
        RtlCopyMemory(State->AfkSharedVa + dataOff + plan.payload_offset +
                          NTASI_AOP_EPIC_HEADER_SIZE,
                      Payload, PayloadLen);
    }
    KeMemoryBarrier();

    State->AfkTxWptr = plan.next_wptr;
    *(volatile ULONG *)(State->AfkSharedVa + wptrOff) = State->AfkTxWptr;
    KeMemoryBarrier();

    status = T8152MboxSend(&State->Mbox, State->AudioEp,
                           ntasi_aop_afk_msg_send(State->AfkTxWptr));
    if (!NT_SUCCESS(status)) {
        (VOID)ntasi_aop_call_release(&State->Calls, tag);
        return status;
    }

    callDeadline = T8152Now100ns() + 2000ULL * 10000ULL;
    {
        ULONGLONG lastAct = T8152Now100ns();
        while (T8152Now100ns() < callDeadline) {
            uint32_t retcode = 0u;
            if (T8152PumpMailboxesOnce(State))
                lastAct = T8152Now100ns();
            if (ntasi_aop_call_take(&State->Calls, tag, &retcode) == NTASI_AOP_OK) {
                if (OutRetcode != NULL)
                    *OutRetcode = retcode;
                if (OutValueU32 != NULL) {
                    uint32_t rc2 = 0u;
                    uint32_t val = 0u;
                    if (State->LastReplyValid &&
                        ntasi_t8152_parse_get_prop_u32(&State->LastReplyHdr,
                                                       State->LastReplyBuf,
                                                       State->LastReplyLen,
                                                       &rc2, &val) == NTASI_AOP_OK) {
                        *OutValueU32 = val;
                    } else {
                        *OutValueU32 = 0u;
                    }
                }
                return STATUS_SUCCESS;
            }
            T8152PollPause(lastAct);
        }
    }

    (VOID)ntasi_aop_call_release(&State->Calls, tag);
    T8152_LOG(DPFLTR_ERROR_LEVEL, "EPIC wrapped call timed out (tag=%u)", tag);
    return STATUS_IO_TIMEOUT;
}

static NTSTATUS T8152AopAttach(PNTASI_AOP_T8152_STATE State,
                               PNTASI_T8152_AOP_SERVICE Svc)
{
    uint8_t msg[NTASI_AOP_ATTACH_DEVICE_BUF_LEN];
    size_t len = 0u;
    ULONG retcode = 0u;
    NTSTATUS status;

    if (Svc->Attached)
        return STATUS_SUCCESS;
    if (ntasi_aop_build_attach_device(Svc->DevId, msg, sizeof(msg), &len) != NTASI_AOP_OK)
        return STATUS_INVALID_PARAMETER;

    status = T8152EpicWrappedCall(State, msg, (ULONG)len, &retcode, NULL);
    if (!NT_SUCCESS(status))
        return status;
    if (retcode != 0u && retcode != NTASI_AOP_RET_BUSY) {
        T8152_LOG(DPFLTR_ERROR_LEVEL, "attach dev=0x%08x rejected ret=0x%08x",
                  Svc->DevId, retcode);
        return STATUS_IO_DEVICE_ERROR;
    }

    Svc->Attached = TRUE;
    T8152_LOG(DPFLTR_INFO_LEVEL, "attached AOP dev=0x%08x (ret=0x%08x)", Svc->DevId, retcode);
    return STATUS_SUCCESS;
}

static NTSTATUS T8152AopGetPropU32(PNTASI_AOP_T8152_STATE State, ULONG DevId,
                                   ULONG Modifier, PULONG OutValue)
{
    uint8_t msg[NTASI_T8152_GET_PROP_LEN];
    size_t len = 0u;
    ULONG retcode = 0u;
    NTSTATUS status;

    if (ntasi_t8152_build_get_prop(DevId, Modifier, msg, sizeof(msg), &len) != NTASI_AOP_OK)
        return STATUS_INVALID_PARAMETER;

    status = T8152EpicWrappedCall(State, msg, (ULONG)len, &retcode, OutValue);
    if (!NT_SUCCESS(status))
        return status;
    return (retcode == 0u) ? STATUS_SUCCESS : STATUS_IO_DEVICE_ERROR;
}

static NTSTATUS T8152AopSetPowerRaw(PNTASI_AOP_T8152_STATE State,
                                    PNTASI_T8152_AOP_SERVICE Svc,
                                    ULONG TargetFourcc, ULONG Param,
                                    BOOLEAN ConfirmReadback)
{
    uint8_t msg[NTASI_T8152_POWER_REQ_MSG_LEN];
    size_t len = 0u;
    ULONG retcode = 0u;
    NTSTATUS status;

    Svc->Sequence++;
    if (ntasi_t8152_build_power_message(Svc->DevId, Svc->Sequence,
                                        T8152AopTimestamp24Mhz(),
                                        TargetFourcc, Param,
                                        msg, sizeof(msg), &len) != NTASI_AOP_OK)
        return STATUS_INVALID_PARAMETER;

    status = T8152EpicWrappedCall(State, msg, (ULONG)len, &retcode, NULL);
    if (!NT_SUCCESS(status))
        return status;
    if (retcode != 0u)
        return STATUS_IO_DEVICE_ERROR;

    if (ConfirmReadback) {
        ULONG actual = 0u;
        status = T8152AopGetPropU32(State, Svc->DevId, NTASI_AOP_PROP_POWER_STATE, &actual);
        if (!NT_SUCCESS(status) || actual != TargetFourcc) {
            State->StreamDiag[4] = actual;
            T8152_LOG(DPFLTR_WARNING_LEVEL,
                      "dev=0x%08x pstate readback 0x%08x != expected 0x%08x",
                      Svc->DevId, actual, TargetFourcc);
            return STATUS_IO_DEVICE_ERROR;
        }
    }
    return STATUS_SUCCESS;
}

static NTSTATUS T8152AopSetHeld(PNTASI_AOP_T8152_STATE State, PNTASI_T8152_AOP_SERVICE Svc)
{
    NTSTATUS status;

    status = T8152AopSetPowerRaw(State, Svc, Svc->HeldState, 0u, TRUE);
    if (NT_SUCCESS(status))
        return STATUS_SUCCESS;

    /* Fallback between 'pw0 ' and 'pw1 ' if firmware prefers the sibling convention. */
    if (Svc->HeldState == NTASI_AOP_POWER_STATE_PW0) {
        status = T8152AopSetPowerRaw(State, Svc, NTASI_AOP_POWER_STATE_IDLE, 0u, TRUE);
        if (NT_SUCCESS(status)) {
            Svc->HeldState = NTASI_AOP_POWER_STATE_IDLE;
            return STATUS_SUCCESS;
        }
    }
    return status;
}

static NTSTATUS T8152AopSetPwrd(PNTASI_AOP_T8152_STATE State, PNTASI_T8152_AOP_SERVICE Svc)
{
    NTSTATUS status;

    status = T8152AopSetPowerRaw(State, Svc, NTASI_AOP_POWER_STATE_ON, Svc->PwrdParam, FALSE);
    if (NT_SUCCESS(status))
        return STATUS_SUCCESS;

    /* Fallback param: 0 -> (2 for output, 1 for input). */
    if (Svc->PwrdParam == 0u) {
        ULONG alt = Svc->IsOutput ? 2u : 1u;
        status = T8152AopSetPowerRaw(State, Svc, NTASI_AOP_POWER_STATE_ON, alt, FALSE);
        if (NT_SUCCESS(status)) {
            Svc->PwrdParam = alt;
            return STATUS_SUCCESS;
        }
    }
    return status;
}

static VOID T8152AopSetOutputMute(PNTASI_AOP_T8152_STATE State,
                                  PNTASI_T8152_AOP_SERVICE Svc, BOOLEAN Mute)
{
    uint8_t msg[NTASI_T8152_MUTE_MSG_LEN];
    size_t len = 0u;
    ULONG retcode = 0u;

    if (!Svc->IsOutput || !Svc->OutputMuteSupported)
        return;

    if (ntasi_t8152_build_output_mute_message(Svc->DevId, Mute != FALSE,
                                              msg, sizeof(msg), &len) != NTASI_AOP_OK)
        return;

    if (!NT_SUCCESS(T8152EpicWrappedCall(State, msg, (ULONG)len, &retcode, NULL)) ||
        retcode != 0u) {
        Svc->OutputMuteSupported = FALSE;
        T8152_LOG(DPFLTR_WARNING_LEVEL,
                  "dev=0x%08x PROP_OUTPUT_MUTE(%u) not supported (ret=0x%08x)",
                  Svc->DevId, Mute ? 1u : 0u, retcode);
    }
}

/* ======================================================================== */
/*  Paged ADMAC (admac_leap_s & admac_base_ns)                              */
/* ======================================================================== */

static VOID T8152AdmacSubmitDesc(PNTASI_T8152_DMA_CHANNEL Ch, ULONG PeriodIndex)
{
    ULONGLONG dva = Ch->RingDva + (ULONGLONG)PeriodIndex * Ch->PeriodBytes;
    ULONG reg = ntasi_t8152_admac_desc_write_reg(Ch->Channel);

    T8152Write32(Ch->AdmacBase, reg, (ULONG)(dva & 0xFFFFFFFFULL));
    T8152Write32(Ch->AdmacBase, reg, (ULONG)(dva >> 32));
    T8152Write32(Ch->AdmacBase, reg, Ch->PeriodBytes);
    T8152Write32(Ch->AdmacBase, reg, NTASI_T8152_DESC_FLAG_NOTIFY);
}

static VOID T8152AdmacBaseNsInitController(PNTASI_AOP_T8152_STATE State)
{
    PVOID base = State->Mapped[NTASI_T8152_RES_ADMAC_BASE_NS];
    ULONG ctl;
    ULONG i;

    ctl = T8152Read32(base, NTASI_T8152_ADMAC_CTL);
    if ((ctl & NTASI_T8152_ADMAC_CTL_BIT6) != 0u)
        T8152Write32(base, NTASI_T8152_ADMAC_CTL, ctl & ~NTASI_T8152_ADMAC_CTL_BIT6);

    for (i = 0u; i < 4u; i++)
        T8152Write32(base, NTASI_T8152_ADMAC_GLOBAL_INT(i), 0xFFFFFFFFu);
    T8152Write32(base, NTASI_T8152_ADMAC_UNK60, 0xFFFFFFFFu);

    ctl = T8152Read32(base, NTASI_T8152_ADMAC_CTL);
    State->BaseNsCtlCleared = ((ctl & NTASI_T8152_ADMAC_CTL_BIT6) == 0u);
}

static VOID T8152AdmacBaseNsQuiesce(PNTASI_T8152_DMA_CHANNEL Ch)
{
    PVOID base = Ch->AdmacBase;
    ULONG chBase = ntasi_t8152_admac_chan_base(Ch->Channel);
    ULONG n = Ch->Channel / 2u;
    ULONG ctl;
    ULONG i;

    T8152Write32(base, Ch->IsTx ? NTASI_T8152_ADMAC_TX_STOP : NTASI_T8152_ADMAC_RX_STOP,
                 1u << n);

    ctl = T8152Read32(base, chBase + NTASI_T8152_ADMAC_CH_CTL);
    T8152Write32(base, chBase + NTASI_T8152_ADMAC_CH_CTL, ctl | NTASI_T8152_ADMAC_CH_CTL_RST);
    ctl = T8152Read32(base, chBase + NTASI_T8152_ADMAC_CH_CTL);
    T8152Write32(base, chBase + NTASI_T8152_ADMAC_CH_CTL, ctl & ~NTASI_T8152_ADMAC_CH_CTL_RST);

    T8152Write32(base, chBase + NTASI_T8152_ADMAC_CH_DESC_RING, NTASI_T8152_ADMAC_RING_RESET);
    T8152Write32(base, chBase + NTASI_T8152_ADMAC_CH_REPORT_RING, NTASI_T8152_ADMAC_RING_RESET);

    for (i = 0u; i < 4u; i++)
        T8152Write32(base, chBase + NTASI_T8152_ADMAC_CH_INTSTATUS(i), 0xFFFFFFFFu);
    T8152Write32(base, chBase + NTASI_T8152_ADMAC_CH_UNK34, 0xFFFFFFFFu);
    T8152Write32(base, chBase + NTASI_T8152_ADMAC_CH_ENABLE, 0u);
}

static ULONG T8152ChanBase(PNTASI_AOP_T8152_STATE State, PNTASI_T8152_DMA_CHANNEL Ch)
{
    return State->Prof.EvolvedAdmac ? ntasi_t8142_admac_chan_base(Ch->Channel)
                                    : ntasi_t8152_admac_chan_base(Ch->Channel);
}

/* Registers of a channel answer only with its fabric powered: base-ns after a
 * service's pw0 (AUDIO_BASE_NS_A), J813 leap-s after the LEAP leaves. */
static BOOLEAN T8152ChanReachable(PNTASI_AOP_T8152_STATE State, PNTASI_T8152_DMA_CHANNEL Ch,
                                  BOOLEAN WaitOnOpen)
{
    if (Ch->IsBaseNs)
        return T8152BaseNsPowerOn(State, WaitOnOpen);
    if (State->Prof.Board == NtasiAopBoardJ813)
        return State->LeapUp;
    return TRUE;
}

/*
 * J813: a t8140 "evolved" ADMAC channel, set up as Linux apple-admac.c does
 * for apple,t8140-admac: STOP, its 2 KiB SRAM carveout, the 0x28/0x2c words,
 * bus width and FIFO, rings reset, first descriptor, START, the rest.
 */
static NTSTATUS T8142AdmacStartChannel(PNTASI_AOP_T8152_STATE State,
                                       PNTASI_T8152_DMA_CHANNEL Ch)
{
    PVOID base = Ch->AdmacBase;
    ULONG chBase = ntasi_t8142_admac_chan_base(Ch->Channel);
    ULONG n = Ch->Channel / 2u;
    uint32_t carveout = 0u;
    ULONG sram;
    ULONG bw;
    ULONG started;
    ULONG i;

    if (!T8152ChanReachable(State, Ch, TRUE)) {
        T8152_LOG(DPFLTR_ERROR_LEVEL, "J813 ADMAC %s ch %u: fabric not powered",
                  Ch->IsBaseNs ? "base-ns" : "leap-s", Ch->Channel);
        return STATUS_DEVICE_NOT_READY;
    }

    T8152Write32(base, Ch->IsTx ? NTASI_T8152_ADMAC_TX_STOP : NTASI_T8152_ADMAC_RX_STOP,
                 1u << n);

    sram = T8152Read32(base, Ch->IsTx ? NTASI_T8152_ADMAC_TX_SRAM_SIZE
                                      : NTASI_T8152_ADMAC_RX_SRAM_SIZE);
    if (ntasi_t8142_admac_carveout_word(Ch->Slice, sram, &carveout) != NTASI_AOP_OK) {
        T8152_LOG(DPFLTR_ERROR_LEVEL, "J813 ADMAC ch %u: SRAM 0x%x has no block %u",
                  Ch->Channel, sram, Ch->Slice);
        State->StreamDiag[4] = sram;
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    T8152Write32(base, chBase + NTASI_T8152_ADMAC_CH_CARVEOUT, carveout);

    T8152Write32(base, NTASI_T8142_ADMAC_UNK28, NTASI_T8142_ADMAC_UNK28_VAL);
    T8152Write32(base, NTASI_T8142_ADMAC_UNK2C, NTASI_T8142_ADMAC_UNK28_VAL);
    bw = (T8152Read32(base, chBase + NTASI_T8152_ADMAC_CH_BUS_WIDTH) & ~0xFFu) |
         Ch->BusWidthWord;
    T8152Write32(base, chBase + NTASI_T8152_ADMAC_CH_BUS_WIDTH, bw);
    T8152Write32(base, chBase + NTASI_T8152_ADMAC_CH_FIFOCTL,
                 ntasi_t8142_admac_fifoctl_word(Ch->WordBytes));

    T8152Write32(base, chBase + NTASI_T8152_ADMAC_CH_CTL, NTASI_T8152_ADMAC_CH_CTL_RST);
    T8152Write32(base, chBase + NTASI_T8152_ADMAC_CH_CTL, 0u);
    T8152Write32(base, chBase + NTASI_T8152_ADMAC_CH_CTL, 0u);

    KeMemoryBarrier();
    T8152AdmacSubmitDesc(Ch, 0u);
    for (i = 0u; i < 4u; i++)  /* DESC_DONE | ERR, write-one-to-clear; no IRQ unmasked */
        T8152Write32(base, chBase + NTASI_T8152_ADMAC_CH_INTSTATUS(i), 0x41u);
    T8152Write32(base, Ch->IsTx ? NTASI_T8152_ADMAC_TX_START : NTASI_T8152_ADMAC_RX_START,
                 1u << n);
    started = T8152Read32(base, Ch->IsTx ? NTASI_T8152_ADMAC_TX_START
                                         : NTASI_T8152_ADMAC_RX_START);
    if ((started & (1u << n)) == 0u) {
        T8152_LOG(DPFLTR_ERROR_LEVEL, "J813 ADMAC ch %u: START did not latch (0x%08x)",
                  Ch->Channel, started);
        return STATUS_IO_DEVICE_ERROR;
    }
    for (i = 1u; i < Ch->Periods; i++)
        T8152AdmacSubmitDesc(Ch, i);

    Ch->NextSubmitIdx = 0u;
    Ch->NextCompleteIdx = 0u;
    Ch->Active = TRUE;
    return STATUS_SUCCESS;
}

static VOID T8142AdmacStopChannel(PNTASI_AOP_T8152_STATE State, PNTASI_T8152_DMA_CHANNEL Ch)
{
    PVOID base = Ch->AdmacBase;
    ULONG chBase = ntasi_t8142_admac_chan_base(Ch->Channel);
    ULONG bit = 1u << (Ch->Channel / 2u);
    ULONG i;

    if (!T8152ChanReachable(State, Ch, FALSE))
        return;
    T8152Write32(base, Ch->IsTx ? NTASI_T8152_ADMAC_TX_STOP : NTASI_T8152_ADMAC_RX_STOP, bit);
    for (i = 0u; i < 200u; i++) { /* the burst in flight, a few frames at most */
        if ((T8152Read32(base, Ch->IsTx ? NTASI_T8152_ADMAC_TX_START
                                        : NTASI_T8152_ADMAC_RX_START) & bit) == 0u)
            break;
        KeStallExecutionProcessor(10u);
    }
    T8152Write32(base, chBase + NTASI_T8152_ADMAC_CH_CTL, NTASI_T8152_ADMAC_CH_CTL_RST);
    T8152Write32(base, chBase + NTASI_T8152_ADMAC_CH_CTL, 0u);
}

static NTSTATUS T8152AdmacStartChannel(PNTASI_AOP_T8152_STATE State,
                                       PNTASI_T8152_DMA_CHANNEL Ch)
{
    PVOID base = Ch->AdmacBase;
    ULONG chBase = ntasi_t8152_admac_chan_base(Ch->Channel);
    ULONG n = Ch->Channel / 2u;
    ULONG i;

    if (State->Prof.EvolvedAdmac)
        return T8142AdmacStartChannel(State, Ch);

    if (Ch->IsBaseNs) {
        uint32_t wantCarveout = 0u;
        ULONG gotCarveout;
        ULONG started;

        if (!T8152BaseNsPowerOn(State, TRUE)) {
            T8152_LOG(DPFLTR_ERROR_LEVEL, "admac_base_ns ch %u: PMGR AUDIO_BASE_NS_A OFF",
                      Ch->Channel);
            return STATUS_DEVICE_NOT_READY;
        }
        if (ntasi_t8152_admac_ns_carveout_word(Ch->Slice, &wantCarveout) != NTASI_AOP_OK)
            return STATUS_INVALID_PARAMETER;

        T8152AdmacBaseNsInitController(State);
        T8152AdmacBaseNsQuiesce(Ch);

        /* Carveout: write size alone, then size+base, verify readback. */
        T8152Write32(base, chBase + NTASI_T8152_ADMAC_CH_CARVEOUT,
                     ntasi_t8152_admac_ns_carveout_size_word());
        T8152Write32(base, chBase + NTASI_T8152_ADMAC_CH_CARVEOUT, wantCarveout);
        gotCarveout = T8152Read32(base, chBase + NTASI_T8152_ADMAC_CH_CARVEOUT);
        if (gotCarveout != wantCarveout) {
            T8152_LOG(DPFLTR_ERROR_LEVEL,
                      "admac_base_ns ch %u: CARVEOUT mismatch wrote 0x%08x read 0x%08x",
                      Ch->Channel, wantCarveout, gotCarveout);
            return STATUS_IO_DEVICE_ERROR;
        }

        /* FIFOCTL: threshold first, then full word, then FIFO_COMMIT. */
        T8152Write32(base, chBase + NTASI_T8152_ADMAC_CH_FIFOCTL,
                     NTASI_T8152_NS_FIFO_THRESHOLD);
        T8152Write32(base, chBase + NTASI_T8152_ADMAC_CH_FIFOCTL,
                     ntasi_t8152_admac_ns_fifoctl_word(Ch->IsTx != FALSE));
        T8152Write32(base, NTASI_T8152_ADMAC_FIFO_COMMIT, 1u << n);

        /* Bus width (preserve upper bits such as 0xF00 on RX1), CONFIG, ENABLE 1->3, BURST. */
        {
            ULONG bw = (T8152Read32(base, chBase + NTASI_T8152_ADMAC_CH_BUS_WIDTH) & ~0xFFu) |
                       Ch->BusWidthWord;
            T8152Write32(base, chBase + NTASI_T8152_ADMAC_CH_BUS_WIDTH, bw);
        }
        T8152Write32(base, chBase + NTASI_T8152_ADMAC_CH_CONFIG, 0u);
        T8152Write32(base, chBase + NTASI_T8152_ADMAC_CH_CONFIG, NTASI_T8152_NS_CONFIG_WORD);
        T8152Write32(base, chBase + NTASI_T8152_ADMAC_CH_ENABLE, 1u);
        T8152Write32(base, chBase + NTASI_T8152_ADMAC_CH_ENABLE, 3u);
        T8152Write32(base, chBase + NTASI_T8152_ADMAC_CH_BURST, NTASI_T8152_NS_BURST_WORD);

        /* Submit 1st descriptor, write 0 to +0xA4, START, verify readback. */
        KeMemoryBarrier();
        T8152AdmacSubmitDesc(Ch, 0u);
        T8152Write32(base, chBase + NTASI_T8152_ADMAC_CH_UNKA4, 0u);
        T8152Write32(base, Ch->IsTx ? NTASI_T8152_ADMAC_TX_START : NTASI_T8152_ADMAC_RX_START,
                     1u << n);
        started = T8152Read32(base, Ch->IsTx ? NTASI_T8152_ADMAC_TX_START
                                             : NTASI_T8152_ADMAC_RX_START);
        if ((started & (1u << n)) == 0u) {
            T8152_LOG(DPFLTR_ERROR_LEVEL, "admac_base_ns ch %u: START bit did not latch (0x%08x)",
                      Ch->Channel, started);
            return STATUS_IO_DEVICE_ERROR;
        }

        /* Queue remaining descriptors. */
        for (i = 1u; i < Ch->Periods; i++)
            T8152AdmacSubmitDesc(Ch, i);
    } else {
        /* admac_leap_s RX2 (hpai): NEVER touch global CTL; use CARVEOUT_KEEP. */
        ULONG ctl;
        ULONG existingCarveout;
        ULONG rxTotal;
        ULONG keepCarveout;

        T8152Write32(base, NTASI_T8152_ADMAC_RX_STOP, 1u << n);
        ctl = T8152Read32(base, chBase + NTASI_T8152_ADMAC_CH_CTL);
        T8152Write32(base, chBase + NTASI_T8152_ADMAC_CH_CTL, ctl | NTASI_T8152_ADMAC_CH_CTL_RST);
        ctl = T8152Read32(base, chBase + NTASI_T8152_ADMAC_CH_CTL);
        T8152Write32(base, chBase + NTASI_T8152_ADMAC_CH_CTL, ctl & ~NTASI_T8152_ADMAC_CH_CTL_RST);
        T8152Write32(base, chBase + NTASI_T8152_ADMAC_CH_DESC_RING, NTASI_T8152_ADMAC_RING_RESET);
        T8152Write32(base, chBase + NTASI_T8152_ADMAC_CH_REPORT_RING, NTASI_T8152_ADMAC_RING_RESET);

        existingCarveout = T8152Read32(base, chBase + NTASI_T8152_ADMAC_CH_CARVEOUT);
        rxTotal = T8152Read32(base, NTASI_T8152_ADMAC_RX_SRAM_SIZE);
        keepCarveout = ntasi_t8152_admac_leap_carveout_keep(existingCarveout, rxTotal);
        if (keepCarveout != existingCarveout)
            T8152Write32(base, chBase + NTASI_T8152_ADMAC_CH_CARVEOUT, keepCarveout);

        {
            ULONG bw = (T8152Read32(base, chBase + NTASI_T8152_ADMAC_CH_BUS_WIDTH) & ~0xFFu) |
                       Ch->BusWidthWord;
            T8152Write32(base, chBase + NTASI_T8152_ADMAC_CH_BUS_WIDTH, bw);
        }
        T8152Write32(base, chBase + NTASI_T8152_ADMAC_CH_FIFOCTL, NTASI_T8152_LEAP_FIFOCTL);

        KeMemoryBarrier();
        for (i = 0u; i < Ch->Periods; i++)
            T8152AdmacSubmitDesc(Ch, i);
        T8152Write32(base, NTASI_T8152_ADMAC_RX_START, 1u << n);
    }

    Ch->NextSubmitIdx = 0u;
    Ch->NextCompleteIdx = 0u;
    Ch->Active = TRUE;
    return STATUS_SUCCESS;
}

static VOID T8152AdmacStopChannel(PNTASI_AOP_T8152_STATE State,
                                  PNTASI_T8152_DMA_CHANNEL Ch)
{
    if (!Ch->Active)
        return;

    Ch->Active = FALSE;
    if (State->Prof.EvolvedAdmac) {
        T8142AdmacStopChannel(State, Ch);
    } else if (Ch->IsBaseNs) {
        if (T8152BaseNsPowerOn(State, FALSE))
            T8152AdmacBaseNsQuiesce(Ch);
    } else {
        ULONG n = Ch->Channel / 2u;
        T8152Write32(Ch->AdmacBase, NTASI_T8152_ADMAC_RX_STOP, 1u << n);
    }
}

/* ======================================================================== */
/*  CS42L84 Jack Codec (I2C1 0x4b)                                          */
/* ======================================================================== */

static VOID T8152JackDetectHs(PNTASI_AOP_T8152_STATE State)
{
    struct ntasi_cs42l84_write script[NTASI_CS42L84_MAX_SCRIPT];
    size_t count = 0u;
    UCHAR status2 = 0u;
    bool dropBias = false;
    enum ntasi_cs42l84_hs_type hsType;

    if (ntasi_cs42l84_build_hs_detect_phase1(script, RTL_NUMBER_OF(script), &count) ==
        NTASI_CS42L84_OK) {
        (VOID)T8152JackRunScript(State, script, count);
        T8152SleepMs(NTASI_CS42L84_HS_DETECT_SETTLE_US / 1000u);
    }
    if (ntasi_cs42l84_build_hs_detect_phase2(script, RTL_NUMBER_OF(script), &count) ==
        NTASI_CS42L84_OK) {
        (VOID)T8152JackRunScript(State, script, count);
        T8152SleepMs(NTASI_CS42L84_HS_DETECT_SETTLE_US / 1000u);
    }

    if (NT_SUCCESS(T8152JackReadRegs(State, NTASI_CS42L84_REG_HS_DET_STATUS2, &status2, 1u))) {
        hsType = ntasi_cs42l84_hs_type_from_status(status2, &dropBias);
    } else {
        hsType = NTASI_CS42L84_HS_HEADPHONE;
        dropBias = true;
    }

    if (dropBias) {
        if (ntasi_cs42l84_build_hs_revert(script, RTL_NUMBER_OF(script), &count) ==
            NTASI_CS42L84_OK)
            (VOID)T8152JackRunScript(State, script, count);
    }

    State->JackHsType = hsType;
    State->JackHeadphonePresent = (hsType != NTASI_CS42L84_HS_NONE);
    State->JackHeadsetMicPresent = (hsType == NTASI_CS42L84_HS_HEADSET);
}

static VOID T8152JackHandleUnplug(PNTASI_AOP_T8152_STATE State)
{
    struct ntasi_cs42l84_write script[NTASI_CS42L84_MAX_SCRIPT];
    size_t count = 0u;

    State->JackRingState = NTASI_CS42L84_UNPLUG;
    if (ntasi_cs42l84_build_hs_revert(script, RTL_NUMBER_OF(script), &count) == NTASI_CS42L84_OK)
        (VOID)T8152JackRunScript(State, script, count);
    State->JackHsType = NTASI_CS42L84_HS_NONE;
    State->JackHeadphonePresent = FALSE;
    State->JackHeadsetMicPresent = FALSE;
    (VOID)T8152JackWriteReg(State, NTASI_CS42L84_REG_TSRS_PLUG_INT_MASK,
                            ntasi_cs42l84_int_mask_value(true));
}

static VOID T8152JackHandlePlug(PNTASI_AOP_T8152_STATE State)
{
    UCHAR plugStatus = 0u;
    UCHAR tipNow;

    T8152JackDetectHs(State);

    /* Debounce transient/wobbly 3.5mm plug insertions before reading jack type. */
    if (!NT_SUCCESS(T8152JackReadRegs(State, NTASI_CS42L84_REG_TSRS_PLUG_STATUS,
                                      &plugStatus, 1u)))
        return;
    tipNow = ntasi_cs42l84_tip_state(plugStatus);
    if (tipNow != NTASI_CS42L84_PLUG) {
        State->JackTipState = NTASI_CS42L84_UNPLUG;
        T8152JackHandleUnplug(State);
        return;
    }

    /* Unmask ring sense now that tip is stably plugged. */
    (VOID)T8152JackWriteReg(State, NTASI_CS42L84_REG_TSRS_PLUG_INT_MASK,
                            ntasi_cs42l84_int_mask_value(false));
}

static VOID T8152JackSyncPlug(PNTASI_AOP_T8152_STATE State)
{
    UCHAR plugStatus = 0u;
    UCHAR tip;
    UCHAR ring;
    BOOLEAN oldHp = State->JackHeadphonePresent;
    BOOLEAN oldMic = State->JackHeadsetMicPresent;

    if (!State->JackCodecReady)
        return;

    /* Clear latched plug interrupts if any, then read live TSRS_PLUG_STATUS. */
    (VOID)T8152JackReadRegs(State, NTASI_CS42L84_REG_TSRS_PLUG_INT_STATUS, &plugStatus, 1u);
    if (!NT_SUCCESS(T8152JackReadRegs(State, NTASI_CS42L84_REG_TSRS_PLUG_STATUS,
                                      &plugStatus, 1u)))
        return;

    tip = ntasi_cs42l84_tip_state(plugStatus);
    ring = ntasi_cs42l84_ring_state(plugStatus);

    if (tip == NTASI_CS42L84_PLUG &&
        (State->JackTipState != NTASI_CS42L84_PLUG ||
         State->JackHsType == NTASI_CS42L84_HS_NONE)) {
        State->JackTipState = NTASI_CS42L84_PLUG;
        T8152JackHandlePlug(State);
    } else if (tip == NTASI_CS42L84_UNPLUG &&
               (State->JackTipState != NTASI_CS42L84_UNPLUG ||
                State->JackHsType != NTASI_CS42L84_HS_NONE)) {
        State->JackTipState = NTASI_CS42L84_UNPLUG;
        T8152JackHandleUnplug(State);
    } else if (State->JackTipState == NTASI_CS42L84_PLUG &&
               ring != State->JackRingState) {
        State->JackRingState = ring;
        if (ring == NTASI_CS42L84_PLUG)
            T8152JackDetectHs(State);
    }

    if (oldHp != State->JackHeadphonePresent || oldMic != State->JackHeadsetMicPresent) {
        T8152_LOG(DPFLTR_INFO_LEVEL,
                  "CS42L84 jack state changed: hp=%u mic=%u hsType=%u (raw=0x%02x)",
                  State->JackHeadphonePresent, State->JackHeadsetMicPresent,
                  (ULONG)State->JackHsType, plugStatus);
        AppleAopT8152AcxNotifyJackState(State, State->JackHeadphonePresent,
                                        State->JackHeadsetMicPresent);
    }
}

static NTSTATUS T8152JackInit(PNTASI_AOP_T8152_STATE State)
{
    UCHAR devid[3] = { 0 };
    struct ntasi_cs42l84_write script[NTASI_T8152_CS42L84_MAX_SCRIPT];
    size_t count = 0u;
    NTSTATUS status;

    if (!T8152PmgrG0SetPower(State, State->Prof.PmgrPsI2c1, TRUE, 10u, 2u)) {
        T8152_LOG(DPFLTR_ERROR_LEVEL, "PMGR ps_i2c1 failed to power up");
        return STATUS_DEVICE_NOT_READY;
    }

    /* Pulse CS42L84 reset (J804 AP GPIO 204, J813 NUB GPIO 18) LOW 1 ms -> HIGH,
     * wait 3 ms boot time. */
    (VOID)T8152JackResetSet(State, FALSE);
    T8152SleepMs(1u);
    (VOID)T8152JackResetSet(State, TRUE);
    T8152SleepMs(NTASI_CS42L84_BOOT_TIME_US / 1000u);

    status = T8152JackReadRegs(State, NTASI_CS42L84_REG_DEVID, devid, sizeof(devid));
    if (!NT_SUCCESS(status)) {
        T8152_LOG(DPFLTR_ERROR_LEVEL, "CS42L84 DEVID I2C read failed: 0x%08x", status);
        return status;
    }

    State->JackChipId = ntasi_cs42l84_decode_devid(devid);
    if (State->JackChipId != NTASI_CS42L84_CHIP_ID) {
        T8152_LOG(DPFLTR_ERROR_LEVEL, "CS42L84 unexpected DEVID 0x%05x (expected 0x%05x)",
                  State->JackChipId, NTASI_CS42L84_CHIP_ID);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    if (ntasi_t8152_cs42l84_build_init(script, RTL_NUMBER_OF(script), &count) !=
        NTASI_CS42L84_OK)
        return STATUS_INTERNAL_ERROR;

    status = T8152JackRunScript(State, script, count);
    if (!NT_SUCCESS(status))
        return status;

    State->JackDacVolHalfDb = NTASI_T8152_CS42L84_DAC_VOL_DEFAULT_HALF_DB;
    State->JackCodecReady = TRUE;
    State->JackTipState = NTASI_CS42L84_UNPLUG;
    State->JackRingState = NTASI_CS42L84_UNPLUG;
    State->JackHsType = NTASI_CS42L84_HS_NONE;

    /* Sync immediately so headphones already inserted at boot are detected. */
    T8152JackSyncPlug(State);

    T8152_LOG(DPFLTR_INFO_LEVEL,
              "CS42L84 ready (DEVID=0x%05x, hp=%u, mic=%u)",
              State->JackChipId, State->JackHeadphonePresent, State->JackHeadsetMicPresent);
    return STATUS_SUCCESS;
}

/* Must be called AFTER AOP 'pwrd' is active so 3.072 MHz BCLK is running! */
static NTSTATUS T8152JackClockAcquire(PNTASI_AOP_T8152_STATE State)
{
    struct ntasi_cs42l84_write script[NTASI_T8152_CS42L84_MAX_SCRIPT];
    size_t count = 0u;
    size_t split = 0u;
    ULONG tries;
    BOOLEAN locked = FALSE;
    NTSTATUS status;

    if (State->JackClockRefCount > 0u) {
        State->JackClockRefCount++;
        return STATUS_SUCCESS;
    }

    if (ntasi_t8152_cs42l84_build_clock_start(48000u, 48000u * 64u,
                                              script, RTL_NUMBER_OF(script),
                                              &count, &split) != NTASI_CS42L84_OK)
        return STATUS_INTERNAL_ERROR;

    /* Part 1: enable PLL on AOP BCLK. */
    status = T8152JackRunScript(State, script, split);
    if (!NT_SUCCESS(status))
        return status;

    /* Poll PLL_LOCK_STATUS (0x040E) bit 0x10. */
    for (tries = 0u; tries < 20u; tries++) {
        UCHAR lockReg = 0u;
        KeStallExecutionProcessor(NTASI_CS42L84_PLL_LOCK_POLL_US);
        if (NT_SUCCESS(T8152JackReadRegs(State, NTASI_CS42L84_REG_PLL_LOCK_STATUS,
                                         &lockReg, 1u)) &&
            (lockReg & NTASI_CS42L84_PLL_LOCK_LOCKED) != 0u) {
            locked = TRUE;
            break;
        }
    }
    if (!locked) {
        T8152_LOG(DPFLTR_WARNING_LEVEL, "CS42L84 PLL did not report lock within 5 ms");
    }

    /* Part 2: switch CCM_CTL1 to PLL, wait 150 us. */
    status = T8152JackRunScript(State, script + split, count - split);
    if (!NT_SUCCESS(status))
        return status;
    KeStallExecutionProcessor(NTASI_CS42L84_CLOCK_SWITCH_DELAY_US);

    State->JackClockRefCount = 1u;
    return STATUS_SUCCESS;
}

static VOID T8152JackClockRelease(PNTASI_AOP_T8152_STATE State)
{
    struct ntasi_cs42l84_write script[8];
    size_t count = 0u;

    if (State->JackClockRefCount == 0u)
        return;
    State->JackClockRefCount--;
    if (State->JackClockRefCount > 0u)
        return;

    if (ntasi_t8152_cs42l84_build_clock_stop(script, RTL_NUMBER_OF(script), &count) ==
        NTASI_CS42L84_OK) {
        (VOID)T8152JackRunScript(State, script, count);
    }
}

/* ======================================================================== */
/*  6x SN012776 Speakers & In-Kernel AppleSpeakerSafetyCore                 */
/* ======================================================================== */

static ULONG T8152ReadSpeakerAudibleRegistry(WDFDEVICE Device)
{
    WDFKEY key = NULL;
    ULONG value = 0u;
    DECLARE_CONST_UNICODE_STRING(name, L"SpeakerAudible");
    NTSTATUS status;

    /* Check service Parameters key first (default 0 = safe muted bring-up). */
    status = WdfDriverOpenParametersRegistryKey(WdfDeviceGetDriver(Device),
                                                KEY_READ, WDF_NO_OBJECT_ATTRIBUTES, &key);
    if (NT_SUCCESS(status)) {
        if (!NT_SUCCESS(WdfRegistryQueryULong(key, &name, &value)))
            value = 0u;
        WdfRegistryClose(key);
        if (value != 0u)
            return value;
    }

    /* Also allow devnode Device Parameters override. */
    status = WdfDeviceOpenRegistryKey(Device, PLUGPLAY_REGKEY_DEVICE, KEY_READ,
                                      WDF_NO_OBJECT_ATTRIBUTES, &key);
    if (NT_SUCCESS(status)) {
        if (!NT_SUCCESS(WdfRegistryQueryULong(key, &name, &value)))
            value = 0u;
        WdfRegistryClose(key);
    }
    return value;
}

static ULONG T8152ReadSpeakerguardRequiredRegistry(WDFDEVICE Device)
{
    WDFKEY key = NULL;
    ULONG value = 1u;
    DECLARE_CONST_UNICODE_STRING(name, L"SpeakerguardRequired");
    NTSTATUS status;

    status = WdfDriverOpenParametersRegistryKey(WdfDeviceGetDriver(Device),
                                                KEY_READ, WDF_NO_OBJECT_ATTRIBUTES, &key);
    if (NT_SUCCESS(status)) {
        if (NT_SUCCESS(WdfRegistryQueryULong(key, &name, &value))) {
            WdfRegistryClose(key);
            return value;
        }
        WdfRegistryClose(key);
    }

    status = WdfDeviceOpenRegistryKey(Device, PLUGPLAY_REGKEY_DEVICE, KEY_READ,
                                      WDF_NO_OBJECT_ATTRIBUTES, &key);
    if (NT_SUCCESS(status)) {
        if (!NT_SUCCESS(WdfRegistryQueryULong(key, &name, &value)))
            value = 1u;
        WdfRegistryClose(key);
    }
    return value;
}

typedef struct _NTASI_T8152_ADT_IDENTITY_CTX {
    PNTASI_AOP_T8152_STATE State;
    BOOLEAN                HasAuroraSpeakerId;
} NTASI_T8152_ADT_IDENTITY_CTX;

static int T8152AdtIdentityCallback(const char *const *path,
                                    const uint32_t *pathLen,
                                    uint32_t depth,
                                    const char *propName,
                                    const uint8_t *propVal,
                                    uint32_t propSize,
                                    uint32_t propRawSize,
                                    void *userCtx)
{
    NTASI_T8152_ADT_IDENTITY_CTX *ictx = (NTASI_T8152_ADT_IDENTITY_CTX *)userCtx;
    PNTASI_AOP_T8152_STATE st = ictx->State;

    UNREFERENCED_PARAMETER(propRawSize);

    if (depth == 0u) {
        if (!st->AdtBoardValid && AppleAdtStrEq(propName, 32u, "target-type")) {
            if (ntasi_sgv2_board_from_target_type(propVal, propSize, st->AdtBoard)) {
                st->AdtBoardValid = TRUE;
            }
        } else if (!st->AdtUnitIdValid && AppleAdtStrEq(propName, 32u, "serial-number")) {
            if (ntasi_sgv2_compute_unit_id(propVal, propSize, st->AdtUnitIdSha256)) {
                st->AdtUnitIdValid = TRUE;
            }
        }
    } else if (depth == 1u && AppleAdtStrEq(path[1], pathLen[1], "chosen")) {
        if (AppleAdtStrEq(propName, 32u, "aurora,speaker-id") && propSize == 4u) {
            st->AdtSpeakerId = ((ULONG)propVal[0] << 24) | ((ULONG)propVal[1] << 16) |
                               ((ULONG)propVal[2] << 8) | (ULONG)propVal[3];
            st->AdtSpeakerIdValid = TRUE;
            ictx->HasAuroraSpeakerId = TRUE;
        } else if (!ictx->HasAuroraSpeakerId &&
                   AppleAdtStrEq(propName, 32u, "asahi,speaker-id") && propSize == 4u) {
            st->AdtSpeakerId = ((ULONG)propVal[0] << 24) | ((ULONG)propVal[1] << 16) |
                               ((ULONG)propVal[2] << 8) | (ULONG)propVal[3];
            st->AdtSpeakerIdValid = TRUE;
        }
    }
    return 1;
}

static VOID T8152ReadAdtIdentity(PNTASI_AOP_T8152_STATE State)
{
    PHYSICAL_ADDRESS pa;
    PVOID probeMap;
    uint32_t chipId;
    uint32_t fullSize;
    PVOID fullMap;
    NTASI_T8152_ADT_IDENTITY_CTX ictx;
#if defined(_M_ARM64)
    uint64_t mmfr0 = (uint64_t)_ReadStatusReg(ARM64_SYSREG(3, 0, 0, 7, 0));
    uint64_t adtPa = AppleAdtAuraEl2PaFromMmfr0(mmfr0);
#else
    uint64_t adtPa = APPLE_ADT_AURA_EL2_PA;
#endif

    pa.QuadPart = (LONGLONG)adtPa;
    probeMap = MmMapIoSpaceEx(pa, APPLE_ADT_PROBE_BYTES, PAGE_READONLY);
    if (probeMap != NULL) {
        chipId = AppleAdtDetectChipId((const uint8_t *)probeMap, APPLE_ADT_PROBE_BYTES);
        MmUnmapIoSpace(probeMap, APPLE_ADT_PROBE_BYTES);
        if (chipId != 0u) {
            fullSize = AppleAdtMapBytesForChip(chipId);
            fullMap = MmMapIoSpaceEx(pa, fullSize, PAGE_READONLY);
            if (fullMap != NULL) {
                RtlZeroMemory(&ictx, sizeof(ictx));
                ictx.State = State;
                (VOID)AppleAdtWalkProps((const uint8_t *)fullMap, fullSize,
                                        T8152AdtIdentityCallback, &ictx);
                MmUnmapIoSpace(fullMap, fullSize);
            }
        }
    }

    if (!State->AdtBoardValid) {
        if (State->Prof.Board == NtasiAopBoardJ813) {
            if (State->HandoffValid && State->Handoff.ext_board_id == J815_AUDIO_BOARD_ID)
                RtlCopyMemory(State->AdtBoard, "j815\0\0\0\0", NTASI_SGV2_BOARD_MAX);
            else if (State->HandoffValid && State->Handoff.ext_board_id == J704_AUDIO_BOARD_ID)
                RtlCopyMemory(State->AdtBoard, "j704\0\0\0\0", NTASI_SGV2_BOARD_MAX);
            else
                RtlCopyMemory(State->AdtBoard, "j813\0\0\0\0", NTASI_SGV2_BOARD_MAX);
            State->AdtBoardValid = TRUE;
        } else {
            RtlCopyMemory(State->AdtBoard, "j804\0\0\0\0", NTASI_SGV2_BOARD_MAX);
            State->AdtBoardValid = TRUE;
        }
    }
}

static VOID T8152AmpClearLatches(PNTASI_AOP_T8152_STATE State, UCHAR Addr)
{
    UCHAR clkCfg = 0x19u;

    (VOID)T8152AmpReadReg(State, Addr, NTASI_TAS2764_REG_INT_CLK_CFG, &clkCfg);
    (VOID)T8152AmpWriteReg(State, Addr, NTASI_TAS2764_REG_INT_CLK_CFG,
                           (UCHAR)(clkCfg | NTASI_TAS2764_INT_CLK_CFG_IRQZ_CLR));
}

static NTSTATUS T8152AmpRunScript(PNTASI_AOP_T8152_STATE State, ULONG AmpIdx,
                                  const struct ntasi_tas2764_write *Writes, SIZE_T Count)
{
    UCHAR addr;
    UCHAR curPage = 0xFFu;
    SIZE_T i;
    NTSTATUS status;

    if (AmpIdx >= State->Prof.AmpCount)
        return STATUS_INVALID_PARAMETER;
    addr = State->Prof.Amps[AmpIdx].i2c_addr;
    {
        unsigned int auditFloor =
            (State->Prof.Board == NtasiAopBoardJ813 && State->SpeakerguardRequiredReg != 0u)
                ? (unsigned int)State->EffectiveDvcFloor
                : NTASI_TAS2764_DVC_FLOOR;
        if (ntasi_tas2764_audit_script_floor(Writes, Count, auditFloor) != NTASI_TAS2764_OK) {
            T8152_LOG(DPFLTR_ERROR_LEVEL, "SN012776 amp %u script REJECTED by safety auditor (floor=%u)!",
                      AmpIdx, auditFloor);
            return STATUS_ACCESS_DENIED;
        }
    }

    for (i = 0u; i < Count; i++) {
        if (Writes[i].page != curPage) {
            status = T8152AmpWriteReg(State, addr, NTASI_TAS2764_PAGE_SELECT_REG,
                                      Writes[i].page);
            if (!NT_SUCCESS(status))
                return status;
            curPage = Writes[i].page;
        }
        status = T8152AmpWriteReg(State, addr, Writes[i].reg, Writes[i].value);
        if (!NT_SUCCESS(status))
            return status;
        if (Writes[i].page == 0u && Writes[i].reg == NTASI_TAS2764_REG_SW_RST) {
            T8152SleepMs(2u);
            curPage = 0u;
        } else if (Writes[i].reg == NTASI_TAS2764_PAGE_SELECT_REG) {
            curPage = Writes[i].value;
        }
    }
    return STATUS_SUCCESS;
}

/*
 * May the amps leave MUTE? J804: SpeakerAudible and a valid bop-config, then
 * AppleSpeakerSafetyCore decides. J813: never (AppleAopT8142Core.h).
 */
static BOOLEAN T8152SpeakerOutputPermitted(PNTASI_AOP_T8152_STATE State)
{
    BOOLEAN bopValid = ((State->Handoff.flags & J804_AUDIO_FLAG_BOP_VALID) != 0u);

    if (State->Prof.Board == NtasiAopBoardJ813)
        return ntasi_t8142_speaker_output_permitted(State->SpeakerAudibleReg, bopValid != FALSE)
                   ? TRUE : FALSE;
    return (State->SpeakerAudibleReg != 0u && bopValid) ? TRUE : FALSE;
}

static ULONG T8152ReadSpeakerDvcFloorRegistry(WDFDEVICE Device)
{
    WDFKEY key = NULL;
    ULONG value = NTASI_TAS2764_DVC_FLOOR;
    DECLARE_CONST_UNICODE_STRING(name, L"SpeakerDvcFloorRaw");
    NTSTATUS status;

    status = WdfDriverOpenParametersRegistryKey(WdfDeviceGetDriver(Device),
                                                KEY_READ,
                                                WDF_NO_OBJECT_ATTRIBUTES,
                                                &key);
    if (NT_SUCCESS(status)) {
        ULONG tmp = 0u;
        if (NT_SUCCESS(WdfRegistryQueryULong(key, &name, &tmp)) &&
            tmp <= NTASI_TAS2764_DVC_CHIP_MAX) {
            value = tmp;
        }
        WdfRegistryClose(key);
    }
    return value;
}

static NTSTATUS T8152AmpsInit(PNTASI_AOP_T8152_STATE State)
{
    ULONG i;
    ULONG gainMax;
    BOOLEAN bopValid;
    const uint8_t *bopPtr;
    UCHAR baseDvc;
    NTSTATUS status;

    State->SpeakerAudibleReg = T8152ReadSpeakerAudibleRegistry(State->Device);
    State->SpeakerguardRequiredReg = T8152ReadSpeakerguardRequiredRegistry(State->Device);
    if (State->Prof.Board == NtasiAopBoardJ813 &&
        State->SpeakerguardRequiredReg != 0u &&
        State->SpeakerAudibleReg == 1u) {
        State->EffectiveDvcFloor = T8152ReadSpeakerDvcFloorRegistry(State->Device);
    } else {
        State->EffectiveDvcFloor = ntasi_t8152_clamp_dvc(0u, State->Handoff.dvc_floor);
    }

    gainMax = (State->Handoff.amp_gain_max > 0u &&
               State->Handoff.amp_gain_max <= NTASI_TAS2764_AMP_GAIN_MAX)
                  ? State->Handoff.amp_gain_max
                  : NTASI_TAS2764_AMP_GAIN_MAX;
    State->AmpGainMax = gainMax;
    State->AmpProbeMask = 0u;
    bopValid = ((State->Handoff.flags & J804_AUDIO_FLAG_BOP_VALID) != 0u);
    bopPtr = bopValid ? State->Handoff.bop_config : ntasi_tas2764_bop_presets;

    if (!T8152PmgrG0SetPower(State, State->Prof.PmgrPsI2c3, TRUE, 10u, 2u)) {
        T8152_LOG(DPFLTR_ERROR_LEVEL, "PMGR ps_i2c3 failed to power up");
        return STATUS_DEVICE_NOT_READY;
    }

    /* Bring the shared SDZ GPIO (J804 202, J813 151) HIGH, wait 3 ms for I2C. */
    if (!T8152GpioSetOutput(State, State->Prof.GpioAmpSdz, TRUE))
        return STATUS_DEVICE_NOT_READY;
    State->AmpsSdzHigh = TRUE;
    T8152SleepMs(3u);

    for (i = 0u; i < State->Prof.AmpCount; i++) {
        struct ntasi_t8152_amp_init_params p;
        struct ntasi_tas2764_write script[NTASI_T8152_AMP_MAX_INIT_WRITES];
        size_t count = 0u;
        BOOLEAN handoffZdNonZero = FALSE;
        ULONG k;
        UCHAR rbDvc = 0u;
        UCHAR rbChnl0 = 0u;
        UCHAR wantChnl0 = ntasi_tas2764_chnl0_value(0u, gainMax);

        for (k = 0u; k < 8u; k++) {
            if (State->Handoff.amp_tx_zd[i][k] != 0u)
                handoffZdNonZero = TRUE;
        }

        RtlZeroMemory(&p, sizeof(p));
        p.amp_index = i;
        p.amp_gain = gainMax;
        p.dvc = NTASI_TAS2764_DVC_LOCKED; /* ALWAYS 0xC8 (~-100 dB) at init! */
        p.bop_config = bopPtr;
        p.tx_zd = handoffZdNonZero ? State->Handoff.amp_tx_zd[i] : NULL;

        if (State->Prof.Board == NtasiAopBoardJ813) {
            struct ntasi_t8142_amp_init_params q;
            int rc;

            RtlZeroMemory(&q, sizeof(q));
            q.amp_index = i;
            q.amp_count = State->Prof.AmpCount;
            q.amp_gain = gainMax;
            q.dvc = NTASI_TAS2764_DVC_LOCKED;
            q.bop_config = bopPtr;
            q.tx_zd = p.tx_zd;
            q.dc_blk_valid = ((State->Handoff.flags & J813_AUDIO_FLAG_DCBLK_VALID) != 0u);
            q.dc_blk[0] = State->Handoff.ext_amp_dcblk[0];
            q.dc_blk[1] = State->Handoff.ext_amp_dcblk[1];
            q.board_id = State->Handoff.ext_board_id;
            rc = ntasi_t8142_build_amp_init_script(&q, script, RTL_NUMBER_OF(script), &count);
            if (rc != NTASI_TAS2764_OK) {
                T8152EmergencyDropSdz(State, "amp init script build failed");
                return STATUS_INTERNAL_ERROR;
            }
        } else if (ntasi_t8152_build_amp_init_script(&p, script, RTL_NUMBER_OF(script), &count) !=
            NTASI_TAS2764_OK) {
            T8152EmergencyDropSdz(State, "amp init script build failed");
            return STATUS_INTERNAL_ERROR;
        }

        status = T8152AmpRunScript(State, i, script, count);
        if (!NT_SUCCESS(status)) {
            T8152EmergencyDropSdz(State, "amp init I2C write failed");
            return status;
        }

        /* Mandatory readback verification of safety clamps (DVC & CHNL_0)! */
        status = T8152AmpReadReg(State, State->Prof.Amps[i].i2c_addr,
                                 NTASI_TAS2764_REG_DVC, &rbDvc);
        if (!NT_SUCCESS(status) || rbDvc != NTASI_TAS2764_DVC_LOCKED) {
            T8152_LOG(DPFLTR_ERROR_LEVEL,
                      "amp %u (0x%02x) DVC readback failed: status=0x%08x val=0x%02x",
                      i, State->Prof.Amps[i].i2c_addr, status, rbDvc);
            T8152EmergencyDropSdz(State, "amp DVC readback mismatch");
            return STATUS_IO_DEVICE_ERROR;
        }
        status = T8152AmpReadReg(State, State->Prof.Amps[i].i2c_addr,
                                 NTASI_TAS2764_REG_CHNL_0, &rbChnl0);
        if (!NT_SUCCESS(status) ||
            (rbChnl0 & NTASI_TAS2764_CHNL_0_GAIN_MASK) !=
                (wantChnl0 & NTASI_TAS2764_CHNL_0_GAIN_MASK)) {
            T8152_LOG(DPFLTR_ERROR_LEVEL,
                      "amp %u (0x%02x) CHNL_0 readback failed: status=0x%08x val=0x%02x",
                      i, State->Prof.Amps[i].i2c_addr, status, rbChnl0);
            T8152EmergencyDropSdz(State, "amp CHNL_0 readback mismatch");
            return STATUS_IO_DEVICE_ERROR;
        }

        State->AmpDvcCurrent[i] = rbDvc;
        State->AmpGainReadback[i] = rbChnl0;
        State->AmpProbeMask |= (1u << i);
    }

    /* Initialize in-kernel AppleSpeakerSafetyCore (assume_hot = TRUE).
     * When SpeakerAudible == 0 or BOP_VALID == 0, base_dvc stays 0xC8! */
    baseDvc = (State->Prof.Board == NtasiAopBoardJ804 && T8152SpeakerOutputPermitted(State))
                  ? (UCHAR)State->EffectiveDvcFloor
                  : (UCHAR)NTASI_TAS2764_DVC_LOCKED;

    ntasi_spksafe_supervisor_init(&State->Supervisor,
                                  &ntasi_spksafe_j414s_globals,
                                  ntasi_t8152_j804_speakers,
                                  baseDvc, true, T8152Now100ns());

    WdfSpinLockAcquire(State->DmaLock);
    ntasi_sgv2_set_audible_opt_in(&State->Sgv2,
                                  T8152SpeakerOutputPermitted(State) != FALSE);
    WdfSpinLockRelease(State->DmaLock);

    State->AmpsReady = TRUE;
    T8152_LOG(DPFLTR_INFO_LEVEL,
              "%ux SN012776 ready (SpeakerAudible=%u, SpeakerguardRequired=%u, bopValid=%u, dvcFloor=%u, gainMax=%u)",
              State->Prof.AmpCount, State->SpeakerAudibleReg, State->SpeakerguardRequiredReg,
              bopValid ? 1u : 0u, State->EffectiveDvcFloor, State->AmpGainMax);
    return STATUS_SUCCESS;
}

/*
 * Mandatory DVC readback verification for J813 speakerguardd v2 hardware output:
 * if a DVC write did not take, latch a hard fault and drop SDZ immediately.
 */
static NTSTATUS T8152VerifyDvc(PNTASI_AOP_T8152_STATE State, ULONG Amp, UCHAR Want)
{
    UCHAR rb = 0u;
    NTSTATUS status = T8152AmpReadReg(State, State->Prof.Amps[Amp].i2c_addr,
                                      NTASI_TAS2764_REG_DVC, &rb);

    if (NT_SUCCESS(status) && rb == Want)
        return STATUS_SUCCESS;

    T8152_LOG(DPFLTR_ERROR_LEVEL, "amp %u DVC readback 0x%02x != 0x%02x (status=0x%08x)",
              Amp, rb, Want, status);
    WdfSpinLockAcquire(State->DmaLock);
    ntasi_sgv2_on_hard_fault(&State->Sgv2);
    WdfSpinLockRelease(State->DmaLock);
    T8152EmergencyDropSdz(State, "DVC readback mismatch");
    return STATUS_IO_DEVICE_ERROR;
}

static NTSTATUS T8152AmpsEnterMuteWithSense(PNTASI_AOP_T8152_STATE State)
{
    struct ntasi_tas2764_write script[4];
    size_t count = 0u;
    ULONG i;
    NTSTATUS status;

    if (!State->AmpsReady || !State->AmpsSdzHigh)
        return STATUS_DEVICE_NOT_READY;

    if (ntasi_tas2764_build_sense_arm_script(NTASI_TAS2764_DVC_LOCKED,
                                             script, RTL_NUMBER_OF(script), &count) !=
        NTASI_TAS2764_OK)
        return STATUS_INTERNAL_ERROR;

    for (i = 0u; i < State->Prof.AmpCount; i++) {
        status = T8152AmpRunScript(State, i, script, count);
        if (!NT_SUCCESS(status)) {
            T8152EmergencyDropSdz(State, "amp sense-arm (MUTE) I2C write failed");
            return status;
        }
        State->AmpDvcCurrent[i] = NTASI_TAS2764_DVC_LOCKED;
    }
    T8152SleepMs(3u); /* sense ADC settle */
    State->AmpsSenseArmed = TRUE;
    State->AmpsOutputActive = FALSE;
    return STATUS_SUCCESS;
}

static NTSTATUS T8152AmpsEnterActive(PNTASI_AOP_T8152_STATE State)
{
    ULONG i;
    NTSTATUS status;

    if (!State->AmpsReady || !State->AmpsSdzHigh || !State->AmpsSenseArmed)
        return STATUS_DEVICE_NOT_READY;
    if (!T8152SpeakerOutputPermitted(State))
        return STATUS_ACCESS_DENIED;

    if (State->Prof.Board == NtasiAopBoardJ813) {
        BOOLEAN leaseOk;

        WdfSpinLockAcquire(State->DmaLock);
        leaseOk = ntasi_sgv2_audible_permitted(&State->Sgv2, T8152Now100ns()) ? TRUE : FALSE;
        WdfSpinLockRelease(State->DmaLock);
        if (!leaseOk)
            return STATUS_ACCESS_DENIED;
    }

    for (i = 0u; i < State->Prof.AmpCount; i++) {
        struct ntasi_tas2764_write script[4];
        size_t count = 0u;
        UCHAR wantDvc;

        WdfSpinLockAcquire(State->DmaLock);
        if (State->Prof.Board == NtasiAopBoardJ813) {
            wantDvc = ntasi_t8142_dvc_for_ceiling(State->Sgv2.granted_ceiling_cdb,
                                                  State->EffectiveDvcFloor);
        } else {
            wantDvc = ntasi_spksafe_supervisor_dvc(&State->Supervisor, i);
        }
        WdfSpinLockRelease(State->DmaLock);
        if (State->Prof.Board != NtasiAopBoardJ813) {
            wantDvc = ntasi_t8152_clamp_dvc(wantDvc, State->Handoff.dvc_floor);
        }

        if (((State->Prof.Board == NtasiAopBoardJ813 && State->SpeakerguardRequiredReg != 0u)
                 ? ntasi_tas2764_build_output_enable_script_floor(
                       wantDvc, State->EffectiveDvcFloor, script,
                       RTL_NUMBER_OF(script), &count)
                 : ntasi_tas2764_build_output_enable_script(
                       wantDvc, script, RTL_NUMBER_OF(script), &count)) !=
            NTASI_TAS2764_OK) {
            WdfSpinLockAcquire(State->DmaLock);
            ntasi_sgv2_on_hard_fault(&State->Sgv2);
            WdfSpinLockRelease(State->DmaLock);
            T8152EmergencyDropSdz(State, "amp output-enable script failed");
            return STATUS_INTERNAL_ERROR;
        }
        status = T8152AmpRunScript(State, i, script, count);
        if (!NT_SUCCESS(status)) {
            WdfSpinLockAcquire(State->DmaLock);
            ntasi_sgv2_on_hard_fault(&State->Sgv2);
            WdfSpinLockRelease(State->DmaLock);
            T8152EmergencyDropSdz(State, "amp output-enable I2C write failed");
            return status;
        }
        if (State->Prof.Board == NtasiAopBoardJ813) {
            status = T8152VerifyDvc(State, i, wantDvc);
            if (!NT_SUCCESS(status))
                return status;
        }
        State->AmpDvcCurrent[i] = wantDvc;
    }

    T8152SleepMs(7u); /* output ramp */
    State->AmpsOutputActive = TRUE;
    T8152_LOG(DPFLTR_INFO_LEVEL, "%ux SN012776 entered ACTIVE (DVC0=%u)", State->Prof.AmpCount,
              State->AmpDvcCurrent[0]);
    return STATUS_SUCCESS;
}

/*
 * Synchronize J813 SN012776 hardware state (MUTE vs ACTIVE + DVC ceiling)
 * with the speakerguardd v2 interlock. Caller holds CtrlLock at PASSIVE_LEVEL.
 */
static NTSTATUS T8152Sgv2SyncHardwareLocked(PNTASI_AOP_T8152_STATE State)
{
    ULONGLONG now;
    BOOLEAN audible;
    BOOLEAN hardFault;
    UCHAR wantDvc;
    ULONG i;

    if (State == NULL || State->Prof.Board != NtasiAopBoardJ813 || State->Suspended ||
        !State->AmpsReady || !State->AmpsSdzHigh)
        return STATUS_SUCCESS;

    now = T8152Now100ns();
    WdfSpinLockAcquire(State->DmaLock);
    (VOID)ntasi_sgv2_tick(&State->Sgv2, now);
    hardFault = (State->Sgv2.hard_fault || State->Supervisor.tripped) ? TRUE : FALSE;
    audible = (!hardFault &&
               T8152SpeakerOutputPermitted(State) &&
               ntasi_sgv2_audible_permitted(&State->Sgv2, now))
                  ? TRUE : FALSE;
    wantDvc = ntasi_t8142_dvc_for_ceiling(State->Sgv2.granted_ceiling_cdb,
                                          State->EffectiveDvcFloor);
    WdfSpinLockRelease(State->DmaLock);

    if (hardFault || State->NeedEmergencyCutoff) {
        T8152EmergencyDropSdz(State, "speakerguardd v2 hard fault");
        return STATUS_DEVICE_HARDWARE_ERROR;
    }

    if (State->SpeakerRenderRunning && State->AmpsSenseArmed && audible) {
        if (!State->AmpsOutputActive) {
            return T8152AmpsEnterActive(State);
        }
        for (i = 0u; i < State->Prof.AmpCount; i++) {
            if (wantDvc != State->AmpDvcCurrent[i]) {
                NTSTATUS wStatus = T8152AmpWriteReg(State,
                                                    State->Prof.Amps[i].i2c_addr,
                                                    NTASI_TAS2764_REG_DVC, wantDvc);
                if (NT_SUCCESS(wStatus))
                    wStatus = T8152VerifyDvc(State, i, wantDvc);
                if (!NT_SUCCESS(wStatus)) {
                    WdfSpinLockAcquire(State->DmaLock);
                    ntasi_sgv2_on_hard_fault(&State->Sgv2);
                    WdfSpinLockRelease(State->DmaLock);
                    T8152EmergencyDropSdz(State, "DVC update I2C failure");
                    return STATUS_IO_DEVICE_ERROR;
                }
                State->AmpDvcCurrent[i] = wantDvc;
            }
        }
        return STATUS_SUCCESS;
    }

    if (State->AmpsOutputActive) {
        return T8152AmpsEnterMuteWithSense(State);
    }

    return STATUS_SUCCESS;
}

static VOID T8152AmpsShutdown(PNTASI_AOP_T8152_STATE State)
{
    struct ntasi_tas2764_write muteScript[4];
    size_t muteCount = 0u;
    static const struct ntasi_tas2764_write shutdownScript[8] = {
        { 0xFDu, 0x0Du, 0x0Du }, /* SN012776 pre-shutdown sequence (open page 0xFD) */
        { 0xFDu, 0x64u, 0x04u },
        { 0xFDu, 0x0Du, 0x00u },
        { 0x00u, NTASI_TAS2764_REG_PWR_CTRL,
          (uint8_t)(NTASI_TAS2764_PWR_CTRL_BOP_SRC | NTASI_TAS2764_PWR_CTRL_SHUTDOWN) }, /* 0x82 */
        { 0xFDu, 0x0Du, 0x0Du }, /* SN012776 post-shutdown sequence */
        { 0xFDu, 0x64u, 0x00u },
        { 0xFDu, 0x0Du, 0x00u },
        { 0x00u, NTASI_TAS2764_REG_PAGE, 0x00u },
    };
    ULONG i;

    if (!State->AmpsReady || !State->AmpsSdzHigh) {
        State->AmpsOutputActive = FALSE;
        State->AmpsSenseArmed = FALSE;
        return;
    }

    /* Step 1: PAGE=0, DVC=0xC8 (MUTE clamp), PWR_CTRL=0x81 (BOP_SRC | MUTE) on all 6 amps. */
    if (ntasi_tas2764_build_sense_arm_script(NTASI_TAS2764_DVC_LOCKED,
                                             muteScript, RTL_NUMBER_OF(muteScript),
                                             &muteCount) == NTASI_TAS2764_OK) {
        for (i = 0u; i < State->Prof.AmpCount; i++) {
            (VOID)T8152AmpRunScript(State, i, muteScript, muteCount);
            State->AmpDvcCurrent[i] = NTASI_TAS2764_DVC_LOCKED;
        }
        T8152SleepMs(10u); /* MUTE ramp while TDM clocks are still running */
    }

    /* Step 2: SN012776 pre-shutdown + PWR_CTRL=0x82 (BOP_SRC | SHUTDOWN) + post-shutdown
     * BEFORE ADMAC TX1/RX1 and AOP TDM clocks stop! */
    for (i = 0u; i < State->Prof.AmpCount; i++) {
        (VOID)T8152AmpRunScript(State, i, shutdownScript, RTL_NUMBER_OF(shutdownScript));
    }
    T8152SleepMs(10u); /* SHUTDOWN settle while TDM clocks are still running */

    State->AmpsOutputActive = FALSE;
    State->AmpsSenseArmed = FALSE;
}

/* ======================================================================== */
/*  2 ms DISPATCH_LEVEL DMA Poll Timer & 50 ms PASSIVE_LEVEL Watchdog       */
/* ======================================================================== */

static ULONG T8152DrainReportsLocked(PNTASI_AOP_T8152_STATE State,
                                     PNTASI_T8152_DMA_CHANNEL Ch)
{
    ULONG chBase = T8152ChanBase(State, Ch);
    ULONG repReg = ntasi_t8152_admac_report_read_reg(Ch->Channel);
    ULONG count = 0u;

    if (!Ch->Active)
        return 0u;
    if (!T8152ChanReachable(State, Ch, FALSE))
        return 0u;

    while (count < Ch->Periods) {
        ULONG ringState = T8152Read32(Ch->AdmacBase,
                                      chBase + NTASI_T8152_ADMAC_CH_REPORT_RING);
        if ((ringState & NTASI_T8152_ADMAC_RING_EMPTY) != 0u)
            break;

        /* Pop 4-word report. */
        (VOID)T8152Read32(Ch->AdmacBase, repReg);
        (VOID)T8152Read32(Ch->AdmacBase, repReg);
        (VOID)T8152Read32(Ch->AdmacBase, repReg);
        (VOID)T8152Read32(Ch->AdmacBase, repReg);
        count++;
    }
    return count;
}

static VOID T8152EvtDmaTimer(WDFTIMER Timer)
{
    PNTASI_AOP_ADAPTER parent = AppleAopGetContext(WdfTimerGetParentObject(Timer));
    PNTASI_AOP_T8152_STATE st;
    ULONG done;
    ULONG i;
    ULONGLONG now100ns;

    if (parent == NULL || parent->T8152 == NULL)
        return;
    st = parent->T8152;
    now100ns = T8152Now100ns();

    WdfSpinLockAcquire(st->DmaLock);
    st->DmaTimerTicks++;

    /* 1. HPAI capture (admac_leap_s RX2) */
    if (st->ChHpai.Active) {
        done = T8152DrainReportsLocked(st, &st->ChHpai);
        for (i = 0u; i < done; i++) {
            ULONG slot = st->ChHpai.NextCompleteIdx;
            PUCHAR ptr = st->ChHpai.RingVa + (SIZE_T)slot * st->ChHpai.PeriodBytes;
            KeMemoryBarrier();
            if (st->StreamHooks[NtasiT8152StreamHpai] != NULL) {
                AppleAopT8152AcxDeliverCaptureLocked(st->StreamHooks[NtasiT8152StreamHpai],
                                                     ptr, NTASI_T8152_HPAI_PERIOD_FRAMES,
                                                     NtasiT8152StreamHpai);
            }
            T8152AdmacSubmitDesc(&st->ChHpai, slot);
            st->ChHpai.NextCompleteIdx = (slot + 1u) % st->ChHpai.Periods;
            st->ChHpai.PeriodsCompleted++;
        }
    }

    /* 2. Speaker I/V sense (admac_base_ns RX1) -> AppleSpeakerSafetyCore */
    if (st->ChSense.Active) {
        done = T8152DrainReportsLocked(st, &st->ChSense);
        for (i = 0u; i < done; i++) {
            ULONG slot = st->ChSense.NextCompleteIdx;
            const INT16 *ptr = (const INT16 *)(st->ChSense.RingVa +
                                               (SIZE_T)slot * st->ChSense.PeriodBytes);
            KeMemoryBarrier();

            if (st->SenseStaging != NULL && st->Prof.SenseFeedsSupervisor) {
                ULONG copyFrames = NTASI_T8152_SENSE_PERIOD_FRAMES;
                if (st->SenseStagingFrames + copyFrames > NTASI_T8152_SENSE_BLOCK_FRAMES)
                    copyFrames = NTASI_T8152_SENSE_BLOCK_FRAMES - st->SenseStagingFrames;
                RtlCopyMemory(st->SenseStaging + (SIZE_T)st->SenseStagingFrames * 12u,
                              ptr, (SIZE_T)copyFrames * 12u * sizeof(INT16));
                st->SenseStagingFrames += copyFrames;

                if (st->SenseStagingFrames >= NTASI_T8152_SENSE_BLOCK_FRAMES) {
                    (VOID)ntasi_spksafe_supervisor_on_sense_block(
                        &st->Supervisor, now100ns, st->SenseStaging,
                        NTASI_T8152_SENSE_BLOCK_FRAMES, 48000u);
                    st->SenseStagingFrames = 0u;

                    /* Auto-arm once NTASI_SPKSAFE_ARM_MIN_BLOCKS have arrived cleanly. */
                    if (!st->Supervisor.armed && !st->Supervisor.tripped &&
                        st->Supervisor.blocks_seen >= NTASI_SPKSAFE_ARM_MIN_BLOCKS) {
                        (VOID)ntasi_spksafe_supervisor_arm(&st->Supervisor, now100ns);
                    }
                }
            }

            T8152AdmacSubmitDesc(&st->ChSense, slot);
            st->ChSense.NextCompleteIdx = (slot + 1u) % st->ChSense.Periods;
            st->ChSense.PeriodsCompleted++;
        }
    }

    /* Run speaker safety / speakerguardd v2 lease watchdog tick right here too! */
    if (st->Prof.Board == NtasiAopBoardJ813) {
        (VOID)ntasi_sgv2_tick(&st->Sgv2, now100ns);
        if ((st->Supervisor.tripped || st->Sgv2.hard_fault) && st->AmpsSdzHigh) {
            ntasi_sgv2_on_hard_fault(&st->Sgv2);
            T8152EmergencyDropSdz(st, ntasi_spksafe_trip_reason_name(st->Supervisor.trip_mask));
        }
    } else if (st->AmpsReady && (st->SpeakerRenderRunning || st->Supervisor.output_active)) {
        (VOID)ntasi_spksafe_supervisor_tick(&st->Supervisor, now100ns);
        if (st->Supervisor.tripped && st->AmpsSdzHigh) {
            T8152EmergencyDropSdz(st, ntasi_spksafe_trip_reason_name(st->Supervisor.trip_mask));
        }
    }

    /* 3. Speaker playback (admac_base_ns TX1/TX0) */
    if (st->ChSpkr.Active) {
        done = T8152DrainReportsLocked(st, &st->ChSpkr);
        for (i = 0u; i < done; i++) {
            ULONG slot = st->ChSpkr.NextCompleteIdx;
            PUCHAR ptr = st->ChSpkr.RingVa + (SIZE_T)slot * st->ChSpkr.PeriodBytes;
            BOOLEAN permitted;

            if (st->Prof.Board == NtasiAopBoardJ813) {
                permitted = T8152SpeakerOutputPermitted(st) &&
                            st->AmpsOutputActive &&
                            !st->Supervisor.tripped &&
                            ntasi_sgv2_audible_permitted(&st->Sgv2, now100ns);
            } else {
                permitted = T8152SpeakerOutputPermitted(st) &&
                            st->AmpsOutputActive &&
                            ntasi_spksafe_render_permitted(&st->Supervisor, now100ns);
            }

            if (permitted && st->StreamHooks[NtasiT8152StreamSpkr] != NULL) {
                ULONG produced = AppleAopT8152AcxFetchRenderLocked(
                    st->StreamHooks[NtasiT8152StreamSpkr], ptr,
                    NTASI_T8152_SPKR_PERIOD_FRAMES, NtasiT8152StreamSpkr);
                st->SpeakerFramesWritten += produced;
                if (produced < NTASI_T8152_SPKR_PERIOD_FRAMES) {
                    RtlZeroMemory(ptr + (SIZE_T)produced * st->Prof.SpkrFrameBytes,
                                  (SIZE_T)(NTASI_T8152_SPKR_PERIOD_FRAMES - produced) *
                                      st->Prof.SpkrFrameBytes);
                    st->SpeakerUnderruns++;
                }
            } else {
                /* Even when muted (safe dry-run), advance ACX client packets cleanly
                 * so apps and sgv2_apo.dll don't stall, while writing strict digital silence! */
                if (st->StreamHooks[NtasiT8152StreamSpkr] != NULL) {
                    (VOID)AppleAopT8152AcxFetchRenderLocked(
                        st->StreamHooks[NtasiT8152StreamSpkr], ptr,
                        NTASI_T8152_SPKR_PERIOD_FRAMES, NtasiT8152StreamSpkr);
                    if (st->SpeakerRenderRunning)
                        st->SpeakerAuthDenied++;
                }
                RtlZeroMemory(ptr, st->ChSpkr.PeriodBytes);
            }
            KeMemoryBarrier();
            T8152AdmacSubmitDesc(&st->ChSpkr, slot);
            st->ChSpkr.NextCompleteIdx = (slot + 1u) % st->ChSpkr.Periods;
            st->ChSpkr.PeriodsCompleted++;
        }
    }

    /* 4. Headphone playback (admac_base_ns TX5) */
    if (st->ChCout.Active) {
        done = T8152DrainReportsLocked(st, &st->ChCout);
        for (i = 0u; i < done; i++) {
            ULONG slot = st->ChCout.NextCompleteIdx;
            PUCHAR ptr = st->ChCout.RingVa + (SIZE_T)slot * st->ChCout.PeriodBytes;
            ULONG produced = 0u;

            if (st->StreamHooks[NtasiT8152StreamCout] != NULL) {
                produced = AppleAopT8152AcxFetchRenderLocked(
                    st->StreamHooks[NtasiT8152StreamCout], ptr,
                    NTASI_T8152_COUT_PERIOD_FRAMES, NtasiT8152StreamCout);
            }
            if (produced < NTASI_T8152_COUT_PERIOD_FRAMES) {
                RtlZeroMemory(ptr + (SIZE_T)produced * 8u,
                              (SIZE_T)(NTASI_T8152_COUT_PERIOD_FRAMES - produced) * 8u);
            }
            KeMemoryBarrier();
            T8152AdmacSubmitDesc(&st->ChCout, slot);
            st->ChCout.NextCompleteIdx = (slot + 1u) % st->ChCout.Periods;
            st->ChCout.PeriodsCompleted++;
        }
    }

    /* 5. Headset mic capture (admac_base_ns RX5) */
    if (st->ChCin.Active) {
        done = T8152DrainReportsLocked(st, &st->ChCin);
        for (i = 0u; i < done; i++) {
            ULONG slot = st->ChCin.NextCompleteIdx;
            PUCHAR ptr = st->ChCin.RingVa + (SIZE_T)slot * st->ChCin.PeriodBytes;
            KeMemoryBarrier();
            if (st->StreamHooks[NtasiT8152StreamCin] != NULL) {
                AppleAopT8152AcxDeliverCaptureLocked(st->StreamHooks[NtasiT8152StreamCin],
                                                     ptr, NTASI_T8152_CIN_PERIOD_FRAMES,
                                                     NtasiT8152StreamCin);
            }
            T8152AdmacSubmitDesc(&st->ChCin, slot);
            st->ChCin.NextCompleteIdx = (slot + 1u) % st->ChCin.Periods;
            st->ChCin.PeriodsCompleted++;
        }
    }

    WdfSpinLockRelease(st->DmaLock);
}

static VOID T8152EvtWatchdogTimer(WDFTIMER Timer)
{
    PNTASI_AOP_ADAPTER parent = AppleAopGetContext(WdfTimerGetParentObject(Timer));
    PNTASI_AOP_T8152_STATE st;
    ULONG i;

    if (parent == NULL || parent->T8152 == NULL)
        return;
    st = parent->T8152;

    WdfWaitLockAcquire(st->CtrlLock, NULL);
    st->WatchdogTicks++;

    /* 1. 50 ms SN012776 die-temp (>=100 C) & INT_LTCH0 fault tripwire + DVC sync. */
    if (st->AmpsReady && st->AmpsSdzHigh) {
        BOOLEAN trippedNow = FALSE;

        for (i = 0u; i < st->Prof.AmpCount; i++) {
            UCHAR addr = st->Prof.Amps[i].i2c_addr;
            UCHAR tempRaw = 0u;
            UCHAR ltch0 = 0u;

            if (NT_SUCCESS(T8152AmpReadReg(st, addr, NTASI_TAS2764_REG_TEMP, &tempRaw))) {
                st->AmpDieTempRaw[i] = tempRaw;
                WdfSpinLockAcquire(st->DmaLock);
                ntasi_spksafe_supervisor_on_die_temp(&st->Supervisor, i, tempRaw);
                WdfSpinLockRelease(st->DmaLock);
            }
            if (NT_SUCCESS(T8152AmpReadReg(st, addr, NTASI_TAS2764_REG_INT_LTCH0, &ltch0))) {
                BOOLEAN spkrIdle = (!st->SvcSpkr.Running && !st->SpeakerRenderRunning &&
                                    !st->AmpsSenseArmed && !st->AmpsOutputActive);
                UCHAR effectiveLtch0 = spkrIdle ? (UCHAR)(ltch0 & (UCHAR)~0x04u) : ltch0;

                if (spkrIdle && ltch0 == 0x04u) {
                    /* Clear benign clock-halt latch in hardware while amps are in SHUTDOWN. */
                    T8152AmpClearLatches(st, addr);
                }

                st->AmpLastFault[i] = effectiveLtch0;
                if (effectiveLtch0 != 0u) {
                    UCHAR pwrReg = 0xFFu;
                    (VOID)T8152AmpReadReg(st, addr, NTASI_TAS2764_REG_PWR_CTRL, &pwrReg);
                    T8152_LOG(DPFLTR_ERROR_LEVEL,
                              "SN012776 fault amp=%u ltch0=0x%02x pwr=0x%02x temp=0x%02x spkrRun=%u senseArm=%u outAct=%u",
                              i, effectiveLtch0, pwrReg, tempRaw,
                              st->SpeakerRenderRunning ? 1u : 0u,
                              st->AmpsSenseArmed ? 1u : 0u,
                              st->AmpsOutputActive ? 1u : 0u);
                    st->StreamDiag[7] = 0xF0000000u |
                                        (st->SpeakerRenderRunning ? 0x10000u : 0u) |
                                        (st->SvcSpkr.Running ? 0x1000u : 0u) |
                                        (st->AmpsSenseArmed ? 0x100u : 0u) |
                                        (ULONG)effectiveLtch0;
                }
                WdfSpinLockAcquire(st->DmaLock);
                ntasi_spksafe_supervisor_on_amp_fault(&st->Supervisor, i, effectiveLtch0);
                WdfSpinLockRelease(st->DmaLock);
            }
        }

        WdfSpinLockAcquire(st->DmaLock);
        trippedNow = (st->Supervisor.tripped || st->Sgv2.hard_fault) ? TRUE : FALSE;
        if (trippedNow && st->Prof.Board == NtasiAopBoardJ813)
            ntasi_sgv2_on_hard_fault(&st->Sgv2);
        WdfSpinLockRelease(st->DmaLock);

        if (trippedNow || st->NeedEmergencyCutoff) {
            T8152EmergencyDropSdz(st, ntasi_spksafe_trip_reason_name(st->Supervisor.trip_mask));
        } else if (st->Prof.Board == NtasiAopBoardJ813) {
            /* J813: speakerguardd v2 owns MUTE <-> ACTIVE and DVC ceiling. */
            (VOID)T8152Sgv2SyncHardwareLocked(st);
        } else if (st->SpeakerRenderRunning && T8152SpeakerOutputPermitted(st)) {
            BOOLEAN armed = FALSE;

            WdfSpinLockAcquire(st->DmaLock);
            /* Require a fresh sense block within the active lease window before unmuting! */
            armed = ntasi_spksafe_render_permitted(&st->Supervisor, T8152Now100ns()) ? TRUE : FALSE;
            WdfSpinLockRelease(st->DmaLock);

            if (armed && !st->AmpsOutputActive && st->AmpsSenseArmed) {
                /* Supervisor armed! Transition MUTE -> ACTIVE (7 ms ramp). */
                if (NT_SUCCESS(T8152AmpsEnterActive(st))) {
                    WdfSpinLockAcquire(st->DmaLock);
                    ntasi_spksafe_supervisor_set_output_active(&st->Supervisor, true,
                                                               T8152Now100ns());
                    WdfSpinLockRelease(st->DmaLock);
                }
            } else if (st->AmpsOutputActive) {
                /* Push any DVC updates from AppleSpeakerSafetyCore; drop SDZ on write error! */
                for (i = 0u; i < st->Prof.AmpCount; i++) {
                    UCHAR wantDvc;
                    WdfSpinLockAcquire(st->DmaLock);
                    wantDvc = ntasi_spksafe_supervisor_dvc(&st->Supervisor, i);
                    WdfSpinLockRelease(st->DmaLock);
                    wantDvc = ntasi_t8152_clamp_dvc(wantDvc, st->Handoff.dvc_floor);

                    if (wantDvc != st->AmpDvcCurrent[i]) {
                        NTSTATUS wStatus = T8152AmpWriteReg(st,
                                                            st->Prof.Amps[i].i2c_addr,
                                                            NTASI_TAS2764_REG_DVC, wantDvc);
                        if (!NT_SUCCESS(wStatus)) {
                            WdfSpinLockAcquire(st->DmaLock);
                            ntasi_spksafe_supervisor_trip(&st->Supervisor,
                                                          NTASI_SPKSAFE_TRIP_INTERNAL, i);
                            WdfSpinLockRelease(st->DmaLock);
                            T8152EmergencyDropSdz(st, "DVC I2C write failure");
                            break;
                        }
                        st->AmpDvcCurrent[i] = wantDvc;
                    }
                }
            }
        }
    }

    /* 2. ~200 ms CS42L84 jack plug/unplug polling. */
    if (st->JackCodecReady && (st->WatchdogTicks % NTASI_T8152_JACK_POLL_DIVIDER) == 0u) {
        T8152JackSyncPlug(st);
    }

    /* 3. Drain AOP mailboxes so late AFK announcements & sensor reports stay fresh. */
    if (st->AopBooted) {
        (VOID)T8152PumpMailboxesOnce(st);
    }

    if (st->WatchdogActive && st->WatchdogTimer != NULL) {
        (VOID)WdfTimerStart(st->WatchdogTimer,
                            WDF_REL_TIMEOUT_IN_MS(NTASI_T8152_WATCHDOG_TIMER_MS));
    }

    WdfWaitLockRelease(st->CtrlLock);
}

/* ======================================================================== */
/*  Serializer / LEAP leaves and the base-ns arbiter                        */
/* ======================================================================== */

/*
 * J813 (Linux HW_CFG_T8142 ap_mca): after a service's pw0 raised the fabric,
 * the AP powers the MCA0..5 serializer leaves; shared by cout, cin and spkr.
 * J804's firmware keeps them, so this is a no-op there.
 */
static NTSTATUS T8152McaUp(PNTASI_AOP_T8152_STATE State)
{
    ULONG i;

    if (!State->Prof.ApMcaLeaves)
        return STATUS_SUCCESS;
    if (State->McaRefCount > 0u) {
        State->McaRefCount++;
        return STATUS_SUCCESS;
    }
    for (i = 0u; i < NTASI_T8142_MCA_COUNT; i++) {
        if (!T8152PmgrSetPower(State->Mapped[NTASI_T8152_RES_PMGR_G1],
                               ntasi_t8142_pmgr_mca_offset(i), TRUE, 60u, 10u)) {
            T8152_LOG(DPFLTR_ERROR_LEVEL, "J813 MCA%u leaf did not power up", i);
            while (i-- > 0u)
                (VOID)T8152PmgrSetPower(State->Mapped[NTASI_T8152_RES_PMGR_G1],
                                        ntasi_t8142_pmgr_mca_offset(i), FALSE, 5u, 1u);
            return STATUS_DEVICE_NOT_READY;
        }
    }
    State->McaRefCount = 1u;
    return STATUS_SUCCESS;
}

static VOID T8152McaDown(PNTASI_AOP_T8152_STATE State)
{
    ULONG i;

    if (!State->Prof.ApMcaLeaves || State->McaRefCount == 0u)
        return;
    if (--State->McaRefCount > 0u)
        return;
    for (i = NTASI_T8142_MCA_COUNT; i-- > 0u;)
        (VOID)T8152PmgrSetPower(State->Mapped[NTASI_T8152_RES_PMGR_G1],
                                ntasi_t8142_pmgr_mca_offset(i), FALSE, 5u, 1u);
}

/* The microphone array's LEAP leaves, in order (J804: LEAP_S_A, LEAP_RX2;
 * J813: LEAP_S_A, LEAP_RX0, LEAP_MCA). */
static BOOLEAN T8152LeapUp(PNTASI_AOP_T8152_STATE State)
{
    ULONG i;

    for (i = 0u; i < State->Prof.LeapLeafCount; i++) {
        if (!T8152PmgrSetPower(State->Mapped[NTASI_T8152_RES_PMGR_G1],
                               State->Prof.LeapLeaves[i], TRUE, 30u, 10u)) {
            while (i-- > 0u)
                (VOID)T8152PmgrSetPower(State->Mapped[NTASI_T8152_RES_PMGR_G1],
                                        State->Prof.LeapLeaves[i], FALSE, 5u, 1u);
            return FALSE;
        }
    }
    State->LeapUp = TRUE;
    return TRUE;
}

static VOID T8152LeapDown(PNTASI_AOP_T8152_STATE State)
{
    ULONG i;

    if (!State->LeapUp)
        return;
    State->LeapUp = FALSE;
    for (i = State->Prof.LeapLeafCount; i-- > 0u;)
        (VOID)T8152PmgrSetPower(State->Mapped[NTASI_T8152_RES_PMGR_G1],
                                State->Prof.LeapLeaves[i], FALSE, 5u, 1u);
}

/* J804's base-ns carveout slices allow one TX and one RX; J813's channels each
 * have their own SRAM block, so nothing is exclusive there. Caller holds DmaLock. */
static BOOLEAN T8152ArbAcquire(PNTASI_AOP_T8152_STATE State, ULONG Ch)
{
    if (!State->Prof.BaseNsExclusive)
        return TRUE;
    return ntasi_t8152_arbiter_acquire(&State->BaseNsArbiter, Ch) ? TRUE : FALSE;
}

static VOID T8152ArbRelease(PNTASI_AOP_T8152_STATE State, ULONG Ch)
{
    if (State->Prof.BaseNsExclusive)
        ntasi_t8152_arbiter_release(&State->BaseNsArbiter, Ch);
}

/* ======================================================================== */
/*  Stream Start / Stop (PASSIVE_LEVEL, called from ACX callbacks)          */
/* ======================================================================== */

NTSTATUS AppleAopT8152StreamStart(PNTASI_AOP_T8152_STATE State,
                                  NTASI_T8152_STREAM_KIND Kind)
{
    NTSTATUS status = STATUS_SUCCESS;

    if (State == NULL)
        return STATUS_INVALID_DEVICE_STATE;

    WdfWaitLockAcquire(State->CtrlLock, NULL);

    if (State->Suspended) {
        WdfWaitLockRelease(State->CtrlLock);
        return STATUS_DEVICE_NOT_READY;
    }

    switch (Kind) {
    case NtasiT8152StreamHpai:
        if (!State->SvcHpai.Attached) {
            status = STATUS_DEVICE_NOT_READY;
            break;
        }
        status = T8152AopSetHeld(State, &State->SvcHpai);
        if (!NT_SUCCESS(status)) {
            State->StreamDiag[7] = 0x101u;
            break;
        }
        if (!T8152LeapUp(State)) {
            State->StreamDiag[7] = 0x102u;
            status = STATUS_DEVICE_NOT_READY;
            break;
        }
        RtlZeroMemory(State->ChHpai.RingVa, State->ChHpai.PeriodBytes * State->ChHpai.Periods);
        /* Start DMA BEFORE requesting 'pwrd'! */
        WdfSpinLockAcquire(State->DmaLock);
        status = T8152AdmacStartChannel(State, &State->ChHpai);
        WdfSpinLockRelease(State->DmaLock);
        if (!NT_SUCCESS(status)) {
            State->StreamDiag[7] = 0x103u;
            T8152LeapDown(State);
            break;
        }
        status = T8152AopSetPwrd(State, &State->SvcHpai);
        if (!NT_SUCCESS(status)) {
            State->StreamDiag[7] = 0x104u;
            WdfSpinLockAcquire(State->DmaLock);
            T8152AdmacStopChannel(State, &State->ChHpai);
            WdfSpinLockRelease(State->DmaLock);
            T8152LeapDown(State);
            break;
        }
        State->SvcHpai.Running = TRUE;
        break;

    case NtasiT8152StreamCout: {
        struct ntasi_cs42l84_write script[12];
        size_t count = 0u;

        if (!State->SvcCout.Attached || !State->JackCodecReady) {
            status = STATUS_DEVICE_NOT_READY;
            break;
        }
        WdfSpinLockAcquire(State->DmaLock);
        if (!T8152ArbAcquire(State, State->Prof.ChCout)) {
            WdfSpinLockRelease(State->DmaLock);
            status = STATUS_DEVICE_BUSY;
            break;
        }
        WdfSpinLockRelease(State->DmaLock);

        status = T8152AopSetHeld(State, &State->SvcCout);
        if (!NT_SUCCESS(status))
            goto fail_cout;
        status = T8152McaUp(State);
        if (!NT_SUCCESS(status))
            goto fail_cout;
        status = T8152AopSetPwrd(State, &State->SvcCout);
        if (!NT_SUCCESS(status))
            goto fail_cout_mca;
        T8152AopSetOutputMute(State, &State->SvcCout, FALSE);

        /* Lock CS42L84 PLL on running AOP BCLK, then enable DAC (<= 0 dB). */
        status = T8152JackClockAcquire(State);
        if (!NT_SUCCESS(status))
            goto fail_cout_pwrd;
        if (ntasi_t8152_cs42l84_build_playback_start(State->JackDacVolHalfDb,
                                                     script, RTL_NUMBER_OF(script), &count) !=
            NTASI_CS42L84_OK) {
            status = STATUS_INTERNAL_ERROR;
            goto fail_cout_clk;
        }
        status = T8152JackRunScript(State, script, count);
        if (!NT_SUCCESS(status))
            goto fail_cout_clk;

        RtlZeroMemory(State->ChCout.RingVa, State->ChCout.PeriodBytes * State->ChCout.Periods);
        WdfSpinLockAcquire(State->DmaLock);
        status = T8152AdmacStartChannel(State, &State->ChCout);
        WdfSpinLockRelease(State->DmaLock);
        if (!NT_SUCCESS(status))
            goto fail_cout_dac;

        State->SvcCout.Running = TRUE;
        break;

    fail_cout_dac:
        if (ntasi_t8152_cs42l84_build_playback_stop(script, RTL_NUMBER_OF(script), &count) ==
            NTASI_CS42L84_OK)
            (VOID)T8152JackRunScript(State, script, count);
    fail_cout_clk:
        T8152JackClockRelease(State);
    fail_cout_pwrd:
        T8152AopSetOutputMute(State, &State->SvcCout, TRUE);
        (VOID)T8152AopSetHeld(State, &State->SvcCout);
    fail_cout_mca:
        T8152McaDown(State);
    fail_cout:
        WdfSpinLockAcquire(State->DmaLock);
        T8152ArbRelease(State, State->Prof.ChCout);
        WdfSpinLockRelease(State->DmaLock);
        break;
    }

    case NtasiT8152StreamCin: {
        struct ntasi_cs42l84_write script[8];
        size_t count = 0u;

        if (!State->SvcCin.Attached || !State->JackCodecReady) {
            status = STATUS_DEVICE_NOT_READY;
            break;
        }
        WdfSpinLockAcquire(State->DmaLock);
        if (!T8152ArbAcquire(State, State->Prof.ChCin)) {
            WdfSpinLockRelease(State->DmaLock);
            status = STATUS_DEVICE_BUSY;
            break;
        }
        WdfSpinLockRelease(State->DmaLock);

        status = T8152AopSetHeld(State, &State->SvcCin);
        if (!NT_SUCCESS(status))
            goto fail_cin;
        status = T8152McaUp(State);
        if (!NT_SUCCESS(status))
            goto fail_cin;
        status = T8152AopSetPwrd(State, &State->SvcCin);
        if (!NT_SUCCESS(status))
            goto fail_cin_mca;

        status = T8152JackClockAcquire(State);
        if (!NT_SUCCESS(status))
            goto fail_cin_pwrd;
        if (ntasi_t8152_cs42l84_build_capture_start(16u, 1u, true,
                                                    script, RTL_NUMBER_OF(script), &count) !=
            NTASI_CS42L84_OK) {
            status = STATUS_INTERNAL_ERROR;
            goto fail_cin_clk;
        }
        status = T8152JackRunScript(State, script, count);
        if (!NT_SUCCESS(status))
            goto fail_cin_clk;

        RtlZeroMemory(State->ChCin.RingVa, State->ChCin.PeriodBytes * State->ChCin.Periods);
        WdfSpinLockAcquire(State->DmaLock);
        status = T8152AdmacStartChannel(State, &State->ChCin);
        WdfSpinLockRelease(State->DmaLock);
        if (!NT_SUCCESS(status))
            goto fail_cin_adc;

        State->SvcCin.Running = TRUE;
        break;

    fail_cin_adc:
        if (ntasi_t8152_cs42l84_build_capture_stop(script, RTL_NUMBER_OF(script), &count) ==
            NTASI_CS42L84_OK)
            (VOID)T8152JackRunScript(State, script, count);
    fail_cin_clk:
        T8152JackClockRelease(State);
    fail_cin_pwrd:
        (VOID)T8152AopSetHeld(State, &State->SvcCin);
    fail_cin_mca:
        T8152McaDown(State);
    fail_cin:
        WdfSpinLockAcquire(State->DmaLock);
        T8152ArbRelease(State, State->Prof.ChCin);
        WdfSpinLockRelease(State->DmaLock);
        break;
    }

    case NtasiT8152StreamSpkr: {
        if (!State->SvcSpkr.Attached || !State->AmpsReady || !State->AmpsSdzHigh ||
            State->Supervisor.tripped || State->Sgv2.hard_fault) {
            status = STATUS_DEVICE_NOT_READY;
            break;
        }

        /* Acquire BOTH TX1 (spkr) and RX1 (sense) atomically on admac_base_ns! */
        WdfSpinLockAcquire(State->DmaLock);
        if (!T8152ArbAcquire(State, State->Prof.ChSpkr)) {
            WdfSpinLockRelease(State->DmaLock);
            status = STATUS_DEVICE_BUSY;
            break;
        }
        if (!T8152ArbAcquire(State, State->Prof.ChSense)) {
            T8152ArbRelease(State, State->Prof.ChSpkr);
            WdfSpinLockRelease(State->DmaLock);
            status = STATUS_DEVICE_BUSY;
            break;
        }
        State->SenseStagingFrames = 0u;
        WdfSpinLockRelease(State->DmaLock);

        status = T8152AopSetHeld(State, &State->SvcSpkr);
        if (!NT_SUCCESS(status)) {
            State->StreamDiag[7] = 0x301u;
            goto fail_spkr;
        }
        status = T8152McaUp(State);
        if (!NT_SUCCESS(status)) {
            State->StreamDiag[7] = 0x305u;
            goto fail_spkr;
        }

        /* 1. Start sense RX1 + zero-filled speaker TX1 BEFORE 'pwrd' (matches macOS/Linux). */
        RtlZeroMemory(State->ChSense.RingVa, State->ChSense.PeriodBytes * State->ChSense.Periods);
        RtlZeroMemory(State->ChSpkr.RingVa, State->ChSpkr.PeriodBytes * State->ChSpkr.Periods);
        WdfSpinLockAcquire(State->DmaLock);
        status = T8152AdmacStartChannel(State, &State->ChSense);
        if (NT_SUCCESS(status)) {
            status = T8152AdmacStartChannel(State, &State->ChSpkr);
            if (!NT_SUCCESS(status))
                T8152AdmacStopChannel(State, &State->ChSense);
        }
        WdfSpinLockRelease(State->DmaLock);
        if (!NT_SUCCESS(status)) {
            State->StreamDiag[7] = 0x302u;
            goto fail_spkr_mca;
        }

        /* 2. Start AOP serializer ('pwrd') + clear output mute; let TDM clocks lock cleanly. */
        status = T8152AopSetPwrd(State, &State->SvcSpkr);
        if (!NT_SUCCESS(status)) {
            State->StreamDiag[7] = 0x303u;
            goto fail_spkr_sense;
        }
        T8152AopSetOutputMute(State, &State->SvcSpkr, FALSE);
        T8152SleepMs(5u);

        /* Drain any benign clock-startup edge latch (INT_LTCH0 bit 2 = 0x04)
         * that occurred while amps were in SHUTDOWN as BCLK/FSYNC started up.
         * Any non-clock fault STILL trips immediately! */
        {
            ULONG ampIdx;
            for (ampIdx = 0u; ampIdx < State->Prof.AmpCount; ampIdx++) {
                UCHAR addr = State->Prof.Amps[ampIdx].i2c_addr;
                UCHAR ltch0 = 0u;
                if (NT_SUCCESS(T8152AmpReadReg(State, addr, NTASI_TAS2764_REG_INT_LTCH0, &ltch0))) {
                    UCHAR nonClock = (UCHAR)(ltch0 & (UCHAR)~0x04u);
                    if (nonClock != 0u) {
                        State->AmpLastFault[ampIdx] = nonClock;
                        WdfSpinLockAcquire(State->DmaLock);
                        ntasi_spksafe_supervisor_on_amp_fault(&State->Supervisor, ampIdx, nonClock);
                        WdfSpinLockRelease(State->DmaLock);
                    } else if (ltch0 == 0x04u) {
                        T8152AmpClearLatches(State, addr);
                    }
                }
            }
            if (State->Supervisor.tripped) {
                WdfSpinLockAcquire(State->DmaLock);
                ntasi_sgv2_on_hard_fault(&State->Sgv2);
                WdfSpinLockRelease(State->DmaLock);
                T8152EmergencyDropSdz(State, ntasi_spksafe_trip_reason_name(State->Supervisor.trip_mask));
                status = STATUS_IO_DEVICE_ERROR;
                goto fail_spkr_pwrd;
            }
        }

        /* 3. Bring amps SHUTDOWN -> MUTE (I/V sense ON, DVC = 0xC8).
         * J804: AppleSpeakerSafetyCore arms and unmutes; J813: speakerguardd v2
         * lease gates MUTE -> ACTIVE (sync right away if lease is already held). */
        status = T8152AmpsEnterMuteWithSense(State);
        if (!NT_SUCCESS(status)) {
            State->StreamDiag[7] = 0x304u;
            goto fail_spkr_pwrd;
        }

        /* Verify TDM clock is LIVE & LOCKED (INT_LIVE0 bit 2 == 0) before draining
         * any startup transition 0x04 latch; if live0 & 0x04 != 0, leave it to trip! */
        {
            ULONG ampIdx;
            for (ampIdx = 0u; ampIdx < State->Prof.AmpCount; ampIdx++) {
                UCHAR addr = State->Prof.Amps[ampIdx].i2c_addr;
                UCHAR live0 = 0x04u;
                UCHAR ltch0 = 0u;
                (VOID)T8152AmpReadReg(State, addr, 0x42u, &live0);
                if ((live0 & 0x04u) == 0u &&
                    NT_SUCCESS(T8152AmpReadReg(State, addr, NTASI_TAS2764_REG_INT_LTCH0, &ltch0))) {
                    UCHAR nonClock = (UCHAR)(ltch0 & (UCHAR)~0x04u);
                    if (nonClock != 0u) {
                        State->AmpLastFault[ampIdx] = nonClock;
                        WdfSpinLockAcquire(State->DmaLock);
                        ntasi_spksafe_supervisor_on_amp_fault(&State->Supervisor, ampIdx, nonClock);
                        WdfSpinLockRelease(State->DmaLock);
                    } else if (ltch0 == 0x04u) {
                        T8152AmpClearLatches(State, addr);
                    }
                }
            }
            if (State->Supervisor.tripped) {
                WdfSpinLockAcquire(State->DmaLock);
                ntasi_sgv2_on_hard_fault(&State->Sgv2);
                WdfSpinLockRelease(State->DmaLock);
                T8152EmergencyDropSdz(State, ntasi_spksafe_trip_reason_name(State->Supervisor.trip_mask));
                status = STATUS_IO_DEVICE_ERROR;
                goto fail_spkr_pwrd;
            }
        }

        WdfSpinLockAcquire(State->DmaLock);
        State->SpeakerRenderRunning = TRUE;
        WdfSpinLockRelease(State->DmaLock);

        State->SvcSpkr.Running = TRUE;
        if (State->Prof.Board == NtasiAopBoardJ813)
            (VOID)T8152Sgv2SyncHardwareLocked(State);
        break;

    fail_spkr_pwrd:
        T8152AopSetOutputMute(State, &State->SvcSpkr, TRUE);
        (VOID)T8152AopSetHeld(State, &State->SvcSpkr);
    fail_spkr_sense:
        WdfSpinLockAcquire(State->DmaLock);
        T8152AdmacStopChannel(State, &State->ChSpkr);
        T8152AdmacStopChannel(State, &State->ChSense);
        WdfSpinLockRelease(State->DmaLock);
    fail_spkr_mca:
        T8152McaDown(State);
    fail_spkr:
        WdfSpinLockAcquire(State->DmaLock);
        T8152ArbRelease(State, State->Prof.ChSense);
        T8152ArbRelease(State, State->Prof.ChSpkr);
        WdfSpinLockRelease(State->DmaLock);
        break;
    }

    default:
        status = STATUS_INVALID_PARAMETER;
        break;
    }

    WdfWaitLockRelease(State->CtrlLock);
    return status;
}

VOID AppleAopT8152StreamStop(PNTASI_AOP_T8152_STATE State,
                             NTASI_T8152_STREAM_KIND Kind)
{
    if (State == NULL)
        return;

    WdfWaitLockAcquire(State->CtrlLock, NULL);

    /* The D0 exit stopped every stream before it set this. */
    if (State->Suspended) {
        WdfWaitLockRelease(State->CtrlLock);
        return;
    }

    switch (Kind) {
    case NtasiT8152StreamHpai:
        WdfSpinLockAcquire(State->DmaLock);
        T8152AdmacStopChannel(State, &State->ChHpai);
        WdfSpinLockRelease(State->DmaLock);
        if (State->SvcHpai.Running) {
            (VOID)T8152AopSetHeld(State, &State->SvcHpai);
            State->SvcHpai.Running = FALSE;
        }
        T8152LeapDown(State);
        break;

    case NtasiT8152StreamCout: {
        struct ntasi_cs42l84_write script[4];
        size_t count = 0u;

        WdfSpinLockAcquire(State->DmaLock);
        T8152AdmacStopChannel(State, &State->ChCout);
        T8152ArbRelease(State, State->Prof.ChCout);
        WdfSpinLockRelease(State->DmaLock);

        if (State->SvcCout.Running) {
            if (State->JackCodecReady &&
                ntasi_t8152_cs42l84_build_playback_stop(script, RTL_NUMBER_OF(script), &count) ==
                    NTASI_CS42L84_OK) {
                (VOID)T8152JackRunScript(State, script, count);
            }
            T8152JackClockRelease(State);
            T8152AopSetOutputMute(State, &State->SvcCout, TRUE);
            (VOID)T8152AopSetHeld(State, &State->SvcCout);
            State->SvcCout.Running = FALSE;
            T8152McaDown(State);
        }
        break;
    }

    case NtasiT8152StreamCin: {
        struct ntasi_cs42l84_write script[4];
        size_t count = 0u;

        WdfSpinLockAcquire(State->DmaLock);
        T8152AdmacStopChannel(State, &State->ChCin);
        T8152ArbRelease(State, State->Prof.ChCin);
        WdfSpinLockRelease(State->DmaLock);

        if (State->SvcCin.Running) {
            if (State->JackCodecReady &&
                ntasi_t8152_cs42l84_build_capture_stop(script, RTL_NUMBER_OF(script), &count) ==
                    NTASI_CS42L84_OK) {
                (VOID)T8152JackRunScript(State, script, count);
            }
            T8152JackClockRelease(State);
            (VOID)T8152AopSetHeld(State, &State->SvcCin);
            State->SvcCin.Running = FALSE;
            T8152McaDown(State);
        }
        break;
    }

    case NtasiT8152StreamSpkr: {
        ULONG ampIdx;

        /* Force digital silence on TX1 first while keeping TX1/RX1/TDM clocks alive! */
        WdfSpinLockAcquire(State->DmaLock);
        State->SpeakerRenderRunning = FALSE;
        ntasi_spksafe_supervisor_set_output_active(&State->Supervisor, false, T8152Now100ns());
        WdfSpinLockRelease(State->DmaLock);

        /* Safe ramp: ACTIVE -> MUTE (10 ms) -> pre_shutdown + SHUTDOWN(0x82) + post_shutdown (10 ms)
         * BEFORE stopping ADMAC TX1/RX1 and AOP TDM clocks! */
        T8152AmpsShutdown(State);

        WdfSpinLockAcquire(State->DmaLock);
        T8152AdmacStopChannel(State, &State->ChSpkr);
        T8152AdmacStopChannel(State, &State->ChSense);
        T8152ArbRelease(State, State->Prof.ChSense);
        T8152ArbRelease(State, State->Prof.ChSpkr);
        WdfSpinLockRelease(State->DmaLock);

        if (State->SvcSpkr.Running) {
            T8152AopSetOutputMute(State, &State->SvcSpkr, TRUE);
            (VOID)T8152AopSetHeld(State, &State->SvcSpkr);
            State->SvcSpkr.Running = FALSE;
            T8152McaDown(State);
        }

        /* Drain the expected benign TDM-clock-halted latch (INT_LTCH0 bit 2 = 0x04)
         * after AOP halts BCLK/FSYNC while all 6 amps are already in PWR_CTRL=0x82 SHUTDOWN.
         * Any non-clock fault bit (over-temp, over-current, PVDD, BOP) STILL trips immediately! */
        if (State->AmpsReady && State->AmpsSdzHigh) {
            BOOLEAN realFault = FALSE;
            T8152SleepMs(2u);
            for (ampIdx = 0u; ampIdx < State->Prof.AmpCount; ampIdx++) {
                UCHAR addr = State->Prof.Amps[ampIdx].i2c_addr;
                UCHAR ltch0 = 0u;
                if (NT_SUCCESS(T8152AmpReadReg(State, addr, NTASI_TAS2764_REG_INT_LTCH0, &ltch0))) {
                    UCHAR nonClock = (UCHAR)(ltch0 & (UCHAR)~0x04u);
                    if (nonClock != 0u) {
                        State->AmpLastFault[ampIdx] = nonClock;
                        WdfSpinLockAcquire(State->DmaLock);
                        ntasi_spksafe_supervisor_on_amp_fault(&State->Supervisor, ampIdx, nonClock);
                        if (State->Supervisor.tripped)
                            realFault = TRUE;
                        WdfSpinLockRelease(State->DmaLock);
                    } else if (ltch0 == 0x04u) {
                        T8152AmpClearLatches(State, addr);
                    }
                }
            }
            if (realFault) {
                WdfSpinLockAcquire(State->DmaLock);
                ntasi_sgv2_on_hard_fault(&State->Sgv2);
                WdfSpinLockRelease(State->DmaLock);
                T8152EmergencyDropSdz(State, ntasi_spksafe_trip_reason_name(State->Supervisor.trip_mask));
            }
        }
        break;
    }

    default:
        break;
    }

    WdfWaitLockRelease(State->CtrlLock);
}

/* ======================================================================== */
/*  PnP Detection, Bring-Up, Teardown & Status Report                       */
/* ======================================================================== */

/* The board is named by the first window: the AOP ASC (J804 0x310600000, J813 0x390600000). */
static ULONGLONG T8152FirstWindow(WDFCMRESLIST ResourcesTranslated)
{
    ULONG count = WdfCmResourceListGetCount(ResourcesTranslated);
    ULONG i;

    for (i = 0u; i < count; i++) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR desc =
            WdfCmResourceListGetDescriptor(ResourcesTranslated, i);
        if (desc == NULL)
            continue;
        if (desc->Type == CmResourceTypeMemory || desc->Type == CmResourceTypeMemoryLarge) {
            ULONGLONG startVal = 0ULL;
            (VOID)RtlCmDecodeMemIoResource(desc, &startVal);
            return startVal;
        }
    }
    return 0ULL;
}

BOOLEAN AppleAopT8152DetectResources(WDFCMRESLIST ResourcesTranslated)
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
        if (desc == NULL)
            continue;
        if (desc->Type == CmResourceTypeMemory || desc->Type == CmResourceTypeMemoryLarge) {
            if (memCount == 0u)
                (VOID)RtlCmDecodeMemIoResource(desc, &first);
            memCount++;
        }
    }

    if (first == NTASI_T8152_ASC_PHYS_BASE && memCount >= NTASI_T8152_RES_COUNT)
        return TRUE;
    /* Disambiguate 13-window T8142 from 4-window T8132 sharing 0x390600000ULL. */
    if (first == NTASI_T8142_ASC_PHYS_BASE && memCount >= NTASI_T8142_RES_COUNT)
        return TRUE;
    return FALSE;
}

static VOID T8152SelectBoard(PNTASI_AOP_T8152_STATE State, NTASI_AOP_BOARD Board)
{
    PNTASI_T8152_BOARD_PROFILE p = &State->Prof;

    RtlZeroMemory(p, sizeof(*p));
    p->Board = Board;
    if (Board == NtasiAopBoardJ813) {
        p->ResCount = NTASI_T8142_RES_COUNT;
        p->GpioAmpSdz = NTASI_T8142_GPIO_AMP_SDZ;
        p->GpioJackReset = NTASI_T8142_NUB_GPIO_JACK_RESET;
        p->JackResetOnNub = TRUE;
        p->PmgrPsI2c1 = NTASI_T8142_PMGR_G0_PS_I2C1;
        p->PmgrPsI2c3 = NTASI_T8142_PMGR_G0_PS_I2C3;
        p->PmgrBaseNsA = NTASI_T8142_PMGR_AOP_BASE_NS_A;
        p->LeapLeaves[0] = NTASI_T8142_PMGR_AOP_LEAP_S_A;
        p->LeapLeaves[1] = NTASI_T8142_PMGR_AOP_LEAP_RX0;
        p->LeapLeaves[2] = NTASI_T8142_PMGR_AOP_LEAP_MCA;
        p->LeapLeafCount = 3u;
        p->ApMcaLeaves = TRUE;
        p->EvolvedAdmac = TRUE;
        p->BaseNsExclusive = FALSE;
        p->ChSpkr = NTASI_T8142_CH_SPKR_TX;
        p->ChSense = NTASI_T8142_CH_SENSE_RX;
        p->ChCout = NTASI_T8142_CH_COUT_TX;
        p->ChCin = NTASI_T8142_CH_CIN_RX;
        p->ChHpai = NTASI_T8142_CH_HPAI_RX;
        p->Amps = ntasi_t8142_j813_amps;
        p->AmpCount = NTASI_T8142_AMP_COUNT;
        p->SpkrFrameBytes = NTASI_T8142_SPKR_FRAME_BYTES;
        p->SpkrSlots = NTASI_T8142_SPKR_SLOTS;
        p->SenseFrameBytes = NTASI_T8142_SENSE_FRAME_BYTES;
        p->SenseFeedsSupervisor = FALSE;
    } else {
        p->ResCount = NTASI_T8152_RES_COUNT;
        p->GpioAmpSdz = NTASI_T8152_GPIO_AMP_SDZ;
        p->GpioJackReset = NTASI_T8152_GPIO_JACK_RESET;
        p->JackResetOnNub = FALSE;
        p->PmgrPsI2c1 = NTASI_T8152_PMGR_G0_PS_I2C1;
        p->PmgrPsI2c3 = NTASI_T8152_PMGR_G0_PS_I2C3;
        p->PmgrBaseNsA = NTASI_T8152_PMGR_G1_AUDIO_BASE_NS_A;
        p->LeapLeaves[0] = NTASI_T8152_PMGR_G1_AUDIO_LEAP_S_A;
        p->LeapLeaves[1] = NTASI_T8152_PMGR_G1_AUDIO_LEAP_RX2;
        p->LeapLeafCount = 2u;
        p->ApMcaLeaves = FALSE;
        p->EvolvedAdmac = FALSE;
        p->BaseNsExclusive = TRUE;
        p->ChSpkr = NTASI_T8152_CH_SPKR_TX;
        p->ChSense = NTASI_T8152_CH_SENSE_RX;
        p->ChCout = NTASI_T8152_CH_COUT_TX;
        p->ChCin = NTASI_T8152_CH_CIN_RX;
        p->ChHpai = NTASI_T8152_CH_HPAI_RX;
        p->Amps = ntasi_t8152_j804_amps;
        p->AmpCount = NTASI_T8152_AMP_COUNT;
        p->SpkrFrameBytes = 24u;
        p->SpkrSlots = 6u;
        p->SenseFrameBytes = 24u;
        p->SenseFeedsSupervisor = TRUE;
    }
}

/* Aura's J8MEDCAP HVC (hv_borealis_j804.c): bit 0 says the EL2 audio side
 * (arena, dart-aop mappings, handoff page) was set up this boot. Asked before
 * the handoff page is touched, so a Mu/Aura mismatch fails closed. */
#define T8152_HVC_MEDIA_CAPS_CALL 0x4A384D4544434150ULL /* "J8MEDCAP" */
#define T8152_HVC_MEDIA_CAPS_ACK  0x4A384D45444F4BULL   /* "J8MEDOK" */

static BOOLEAN T8152AuraMediaCaps(PULONGLONG OutCaps)
{
#if defined(_M_ARM64) || defined(__aarch64__)
    register UINT64 x0 __asm__("x0") = T8152_HVC_MEDIA_CAPS_CALL;
    register UINT64 x1 __asm__("x1") = 0ULL;
    register UINT64 x2 __asm__("x2") = 0ULL;
    register UINT64 x3 __asm__("x3") = 0ULL;

    __asm__ __volatile__(
        "dsb sy\n\t"
        "hvc #0\n\t"
        "dsb sy"
        : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3)
        :
        : "memory");
    *OutCaps = x1;
    return (x0 == T8152_HVC_MEDIA_CAPS_ACK) ? TRUE : FALSE;
#else
    *OutCaps = 0ULL;
    return FALSE;
#endif
}

static VOID T8152InitChannelDesc(PNTASI_T8152_DMA_CHANNEL Ch, PVOID AdmacBase,
                                 BOOLEAN IsBaseNs, BOOLEAN IsTx, ULONG Channel,
                                 ULONG Slice, ULONG BusWidth, PUCHAR ArenaVa,
                                 ULONGLONG Sid0Base, ULONG ArenaOffset,
                                 ULONG PeriodBytes)
{
    RtlZeroMemory(Ch, sizeof(*Ch));
    Ch->AdmacBase = AdmacBase;
    Ch->IsBaseNs = IsBaseNs;
    Ch->IsTx = IsTx;
    Ch->Channel = Channel;
    Ch->Slice = Slice;
    Ch->BusWidthWord = BusWidth;
    Ch->RingVa = ArenaVa + ArenaOffset;
    Ch->RingDva = Sid0Base + (ULONGLONG)ArenaOffset;
    Ch->PeriodBytes = PeriodBytes;
    Ch->Periods = NTASI_T8152_RING_PERIODS;
}

static VOID T8152UnmapResources(PNTASI_AOP_T8152_STATE State)
{
    ULONG i;

    for (i = 0u; i < NTASI_T8152_RES_MAX; i++) {
        if (State->Mapped[i] != NULL) {
            MmUnmapIoSpace(State->Mapped[i], State->MappedLength[i]);
            State->Mapped[i] = NULL;
            State->MappedLength[i] = 0u;
        }
    }
    State->ArenaVa = NULL;
    State->ResourceCount = 0u;
}

VOID AppleAopT8152RecordStreamDiag(PNTASI_AOP_T8152_STATE State,
                                   ULONG Kind, ULONG Step,
                                   NTSTATUS Status, ULONG Detail)
{
    DECLARE_CONST_UNICODE_STRING(valueName, L"AppleAopT8152StreamDiag");
    WDFKEY key = NULL;
    NTSTATUS st;

    if (State == NULL || State->Device == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return;

    State->StreamDiag[0]++;
    State->StreamDiag[1] = Kind;
    State->StreamDiag[2] = Step;
    State->StreamDiag[3] = (ULONG)Status;
    State->StreamDiag[4] = Detail;
    if (Kind == (ULONG)NtasiT8152StreamHpai)
        State->StreamDiag[5] = (ULONG)Status;
    else if (Kind == (ULONG)NtasiT8152StreamSpkr)
        State->StreamDiag[6] = (ULONG)Status;

    st = WdfDeviceOpenRegistryKey(State->Device, PLUGPLAY_REGKEY_DEVICE, KEY_WRITE,
                                  WDF_NO_OBJECT_ATTRIBUTES, &key);
    if (!NT_SUCCESS(st))
        return;

    (VOID)WdfRegistryAssignValue(key, &valueName, REG_BINARY,
                                 (ULONG)sizeof(State->StreamDiag),
                                 State->StreamDiag);
    WdfRegistryClose(key);
}

/* Flush only while the disk is sure to be up: not from a D0 entry. */
static VOID T8152PublishStatusRegistry(PNTASI_AOP_T8152_STATE State, BOOLEAN Flush)
{
    DECLARE_CONST_UNICODE_STRING(valueName, L"AppleAopT8152StatusV1");
    NTASI_AOP_T8152_STATUS_REPORT report;
    WDFKEY key = NULL;
    NTSTATUS st;

    if (State == NULL || State->Device == NULL)
        return;

    AppleAopT8152FillStatusReport(State, &report);
    st = WdfDeviceOpenRegistryKey(State->Device, PLUGPLAY_REGKEY_DEVICE, KEY_WRITE,
                                  WDF_NO_OBJECT_ATTRIBUTES, &key);
    if (!NT_SUCCESS(st))
        return;

    (VOID)WdfRegistryAssignValue(key, &valueName, REG_BINARY, (ULONG)sizeof(report), &report);
    if (Flush && WdfRegistryWdmGetHandle(key) != NULL)
        (VOID)ZwFlushKey(WdfRegistryWdmGetHandle(key));
    WdfRegistryClose(key);
}

/*
 * Read the loader's handoff and lay out the DMA arena and the channel rings.
 * Runs for the first start and again after the AOP lost power, when the loader
 * has written a fresh handoff into the same page.
 */
static NTSTATUS T8152PrepareFirmwareMemory(PNTASI_AOP_T8152_STATE st)
{
    if (st->Prof.Board == NtasiAopBoardJ813) {
        ULONGLONG caps = 0ULL;
        BOOLEAN ack = T8152AuraMediaCaps(&caps);

        st->AuraMediaCaps = ack ? caps : 0xFFFFFFFF00000000ULL;
        if (!ack || (caps & 1ULL) == 0ULL) {
            T8152_LOG(DPFLTR_ERROR_LEVEL,
                      "J813: Aura did not set up audio (J8MEDCAP ack=%u caps=0x%llx); "
                      "boot an Aura built with WINDOWS_AUDIO=1",
                      ack ? 1u : 0u, caps);
            return STATUS_DEVICE_NOT_READY;
        }
    }
    if (st->MappedLength[NTASI_T8152_RES_HANDOFF] < sizeof(st->Handoff)) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    RtlCopyMemory(&st->Handoff, st->Mapped[NTASI_T8152_RES_HANDOFF], sizeof(st->Handoff));
    if (((st->Prof.Board == NtasiAopBoardJ813)
             ? ntasi_t8142_handoff_validate(&st->Handoff,
                                            (uint64_t)st->MappedLength[NTASI_T8152_RES_ARENA])
             : ntasi_t8152_handoff_validate(&st->Handoff,
                                            (uint64_t)st->MappedLength[NTASI_T8152_RES_ARENA])) !=
        NTASI_AOP_OK) {
        T8152_LOG(DPFLTR_ERROR_LEVEL,
                  "invalid handoff page (magic=0x%08x ver=%u arena=0x%llx ext=0x%08x)",
                  st->Handoff.magic, st->Handoff.version, st->Handoff.arena_size,
                  st->Handoff.ext_magic);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    st->HandoffValid = TRUE;
    if (st->Prof.Board == NtasiAopBoardJ813 &&
        st->Handoff.ext_amp_count == NTASI_T8142_J815_AMP_COUNT) {
        st->Prof.Amps = (st->Handoff.ext_board_id == J704_AUDIO_BOARD_ID)
                            ? ntasi_t8142_j704_amps
                            : ntasi_t8142_j815_amps;
        st->Prof.AmpCount = NTASI_T8142_J815_AMP_COUNT;
        st->Prof.SpkrSlots = NTASI_T8142_J815_SPKR_SLOTS;
        st->Prof.SpkrFrameBytes = NTASI_T8142_J815_SPKR_FRAME_BYTES;
        st->Prof.SenseFrameBytes = NTASI_T8142_J815_SENSE_FRAME_BYTES;
    }
    st->ArenaVa = (PUCHAR)st->Mapped[NTASI_T8152_RES_ARENA];
    RtlZeroMemory(st->ArenaVa + NTASI_T8152_ARENA_SENSORS_OFF, NTASI_T8152_PAGE_SIZE);

    ntasi_t8152_bump_init(&st->SetupAlloc, NTASI_T8152_ARENA_SETUP_OFF,
                          NTASI_T8152_ARENA_SETUP_SIZE, st->Handoff.dva_sid1_base);
    ntasi_t8152_bump_init(&st->RtkitAlloc, NTASI_T8152_ARENA_RTKIT_OFF,
                          NTASI_T8152_ARENA_RTKIT_SIZE, st->Handoff.dva_sid0_base);

    /* Initialize DMA channel descriptors. */
    if (st->Prof.Board == NtasiAopBoardJ813) {
        /* Linux t8152_aop_audio / apple-admac: hpai a plain 32-bit word stream,
         * jack 2 x 32 (window 2) / 1 x 32, speakers 4 x 32 (window 4), sense
         * 8 x 16 (window 4). The leap-s stream may sit at its own DVA. */
        T8152InitChannelDesc(&st->ChHpai, st->Mapped[NTASI_T8152_RES_ADMAC_LEAP_S],
                             FALSE, FALSE, NTASI_T8142_CH_HPAI_RX, NTASI_T8142_BLOCK_HPAI,
                             ntasi_t8142_admac_bus_width(4u, 0u), st->ArenaVa,
                             ntasi_t8142_handoff_leap_dva(&st->Handoff),
                             NTASI_T8152_ARENA_HPAI_OFF, NTASI_T8152_HPAI_PERIOD_FRAMES * 12u);
        T8152InitChannelDesc(&st->ChSpkr, st->Mapped[NTASI_T8152_RES_ADMAC_BASE_NS],
                             TRUE, TRUE, NTASI_T8142_CH_SPKR_TX, NTASI_T8142_BLOCK_SPKR,
                             ntasi_t8142_admac_bus_width(4u, 4u), st->ArenaVa,
                             st->Handoff.dva_sid0_base, NTASI_T8152_ARENA_SPKR_OFF,
                             NTASI_T8152_SPKR_PERIOD_FRAMES * st->Prof.SpkrFrameBytes);
        T8152InitChannelDesc(&st->ChSense, st->Mapped[NTASI_T8152_RES_ADMAC_BASE_NS],
                             TRUE, FALSE, NTASI_T8142_CH_SENSE_RX, NTASI_T8142_BLOCK_SENSE,
                             ntasi_t8142_admac_bus_width(2u, 4u), st->ArenaVa,
                             st->Handoff.dva_sid0_base, NTASI_T8152_ARENA_SENSE_OFF,
                             NTASI_T8152_SENSE_PERIOD_FRAMES * st->Prof.SenseFrameBytes);
        T8152InitChannelDesc(&st->ChCout, st->Mapped[NTASI_T8152_RES_ADMAC_BASE_NS],
                             TRUE, TRUE, NTASI_T8142_CH_COUT_TX, NTASI_T8142_BLOCK_COUT,
                             ntasi_t8142_admac_bus_width(4u, 2u), st->ArenaVa,
                             st->Handoff.dva_sid0_base, NTASI_T8152_ARENA_COUT_OFF,
                             NTASI_T8152_COUT_PERIOD_FRAMES * 8u);
        T8152InitChannelDesc(&st->ChCin, st->Mapped[NTASI_T8152_RES_ADMAC_BASE_NS],
                             TRUE, FALSE, NTASI_T8142_CH_CIN_RX, NTASI_T8142_BLOCK_CIN,
                             ntasi_t8142_admac_bus_width(4u, 1u), st->ArenaVa,
                             st->Handoff.dva_sid0_base, NTASI_T8152_ARENA_CIN_OFF,
                             NTASI_T8152_CIN_PERIOD_FRAMES * 4u);
        st->ChHpai.WordBytes = 4u;
        st->ChSpkr.WordBytes = 4u;
        st->ChSense.WordBytes = 2u;
        st->ChCout.WordBytes = 4u;
        st->ChCin.WordBytes = 4u;
    } else {
    T8152InitChannelDesc(&st->ChHpai, st->Mapped[NTASI_T8152_RES_ADMAC_LEAP_S],
                         FALSE, FALSE, NTASI_T8152_CH_HPAI_RX, 0u, NTASI_T8152_BW_HPAI_RX,
                         st->ArenaVa, st->Handoff.dva_sid0_base, NTASI_T8152_ARENA_HPAI_OFF,
                         NTASI_T8152_HPAI_PERIOD_FRAMES * 12u);
    T8152InitChannelDesc(&st->ChSpkr, st->Mapped[NTASI_T8152_RES_ADMAC_BASE_NS],
                         TRUE, TRUE, NTASI_T8152_CH_SPKR_TX, NTASI_T8152_NS_SLICE_SPKR,
                         NTASI_T8152_BW_SPKR_TX, st->ArenaVa, st->Handoff.dva_sid0_base,
                         NTASI_T8152_ARENA_SPKR_OFF, NTASI_T8152_SPKR_PERIOD_FRAMES * 24u);
    T8152InitChannelDesc(&st->ChSense, st->Mapped[NTASI_T8152_RES_ADMAC_BASE_NS],
                         TRUE, FALSE, NTASI_T8152_CH_SENSE_RX, NTASI_T8152_NS_SLICE_SPKR,
                         NTASI_T8152_BW_SENSE_RX, st->ArenaVa, st->Handoff.dva_sid0_base,
                         NTASI_T8152_ARENA_SENSE_OFF, NTASI_T8152_SENSE_PERIOD_FRAMES * 24u);
    T8152InitChannelDesc(&st->ChCout, st->Mapped[NTASI_T8152_RES_ADMAC_BASE_NS],
                         TRUE, TRUE, NTASI_T8152_CH_COUT_TX, NTASI_T8152_NS_SLICE_JACK,
                         NTASI_T8152_BW_COUT_TX, st->ArenaVa, st->Handoff.dva_sid0_base,
                         NTASI_T8152_ARENA_COUT_OFF, NTASI_T8152_COUT_PERIOD_FRAMES * 8u);
    T8152InitChannelDesc(&st->ChCin, st->Mapped[NTASI_T8152_RES_ADMAC_BASE_NS],
                         TRUE, FALSE, NTASI_T8152_CH_CIN_RX, NTASI_T8152_NS_SLICE_JACK,
                         NTASI_T8152_BW_CIN_RX, st->ArenaVa, st->Handoff.dva_sid0_base,
                         NTASI_T8152_ARENA_CIN_OFF, NTASI_T8152_CIN_PERIOD_FRAMES * 4u);
    }
    return STATUS_SUCCESS;
}

static BOOLEAN T8152SpeakerFaultLatched(PNTASI_AOP_T8152_STATE st)
{
    BOOLEAN latched;

    WdfSpinLockAcquire(st->DmaLock);
    latched = (st->Supervisor.tripped || st->Sgv2.hard_fault ||
               st->NeedEmergencyCutoff) ? TRUE : FALSE;
    WdfSpinLockRelease(st->DmaLock);
    return latched;
}

/*
 * Start the halted AOP, attach its audio services and bring up the jack codec
 * and the amplifiers. Only a firmware start failure is returned: a missing
 * subsystem leaves its own ready flag clear.
 */
static NTSTATUS T8152StartFirmware(PNTASI_AOP_T8152_STATE st, BOOLEAN FirstStart)
{
    NTSTATUS status;

    /* Boot AOP (Stage 1 + Stage 2 + Stage 3 AFK EP 0x22). */
    st->Stage = 3u;
    status = (st->Prof.Board == NtasiAopBoardJ813) ? T8142BootAop(st) : T8152BootAop(st);
    if (!NT_SUCCESS(status))
        return status;

    /* Attach AOP audio services. */
    st->Stage = 4u;
    st->SvcHpai.DevId = NTASI_AOP_DEV_HPAI;
    st->SvcHpai.HeldState = NTASI_AOP_POWER_STATE_PW0;
    st->SvcHpai.PwrdParam = 0u;
    st->SvcHpai.IsOutput = FALSE;
    st->SvcHpai.OutputMuteSupported = FALSE;

    st->SvcSpkr.DevId = NTASI_AOP_DEV_SPKR;
    st->SvcSpkr.HeldState = NTASI_AOP_POWER_STATE_PW0;
    st->SvcSpkr.PwrdParam = 0u;
    st->SvcSpkr.IsOutput = TRUE;
    st->SvcSpkr.OutputMuteSupported = TRUE;

    st->SvcCout.DevId = NTASI_AOP_DEV_COUT;
    st->SvcCout.HeldState = NTASI_AOP_POWER_STATE_PW0;
    st->SvcCout.PwrdParam = 0u;
    st->SvcCout.IsOutput = TRUE;
    st->SvcCout.OutputMuteSupported = TRUE;

    st->SvcCin.DevId = NTASI_AOP_DEV_CIN;
    st->SvcCin.HeldState = NTASI_AOP_POWER_STATE_PW0;
    st->SvcCin.PwrdParam = 0u;
    st->SvcCin.IsOutput = FALSE;
    st->SvcCin.OutputMuteSupported = FALSE;

    if ((st->Handoff.flags & J804_AUDIO_FLAG_MIC_READY) != 0u)
        (VOID)T8152AopAttach(st, &st->SvcHpai);
    if ((st->Handoff.flags & J804_AUDIO_FLAG_JACK_READY) != 0u) {
        (VOID)T8152AopAttach(st, &st->SvcCout);
        (VOID)T8152AopAttach(st, &st->SvcCin);
    }
    if ((st->Handoff.flags & J804_AUDIO_FLAG_SPKR_READY) != 0u)
        (VOID)T8152AopAttach(st, &st->SvcSpkr);

    /* Probe & init CS42L84 on I2C1 (non-fatal to mics/speakers if absent). */
    st->Stage = 5u;
    if ((st->Handoff.flags & J804_AUDIO_FLAG_JACK_READY) != 0u)
        (VOID)T8152JackInit(st);

    /* Probe & init SN012776 amps on I2C3 + live ADT identity for speakerguardd v2. */
    st->Stage = 6u;
    if (FirstStart)
        T8152ReadAdtIdentity(st);
    if ((st->Handoff.flags & J804_AUDIO_FLAG_SPKR_READY) != 0u) {
        /* A speaker fault stays latched until the next real boot: hibernation
         * must not be a way to clear it. */
        if (!FirstStart && T8152SpeakerFaultLatched(st))
            T8152_LOG(DPFLTR_ERROR_LEVEL, "speaker fault latched before power loss; amps stay off");
        else
            (VOID)T8152AmpsInit(st);
    }
    return STATUS_SUCCESS;
}

/*
 * Drop everything the previous firmware run and the previous codec and
 * amplifier setup established. Mappings, locks, timers, ACX objects, the broker
 * device and the speaker interlock (owner, profile, latched faults) stay.
 * Caller holds CtrlLock and both timers are stopped.
 */
static VOID T8152ForgetHardware(PNTASI_AOP_T8152_STATE st)
{
    PNTASI_T8152_AOP_SERVICE svc[] = { &st->SvcHpai, &st->SvcSpkr, &st->SvcCout, &st->SvcCin };
    ULONG i;

    WdfSpinLockAcquire(st->DmaLock);

    st->AopBooted = FALSE;
    st->SetupDone = FALSE;
    st->RtkitVersion = 0u;
    st->SystemEpMask = 0u;
    st->AppEpMask = 0u;
    st->AudioEp = 0u;
    st->AudioChannel = 0u;
    st->EpicSubVersion = 0u;
    st->AudioServiceFound = FALSE;
    st->SetupEpMask = 0u;
    st->SetupApState = 0u;
    RtlZeroMemory(&st->SetupEps, sizeof(st->SetupEps));
    st->Ep22MsgCount = 0u;
    st->Ep22LastOpc = 0u;
    st->Ep22GetBufBytes = 0u;
    st->Ep22RxCount = 0u;
    RtlZeroMemory(st->AfkSlots, sizeof(st->AfkSlots));
    RtlZeroMemory(&st->AfkEp, sizeof(st->AfkEp));
    st->AfkSharedVa = NULL;
    st->AfkSharedDva = 0ULL;
    st->AfkSharedLen = 0u;
    st->AfkTxWptr = 0u;
    RtlZeroMemory(&st->Calls, sizeof(st->Calls));
    st->LastReplyLen = 0u;
    st->LastReplyRetcode = 0u;
    st->LastReplyValid = FALSE;
    RtlZeroMemory(&st->LastReplyHdr, sizeof(st->LastReplyHdr));

    RtlZeroMemory(st->BrokerServices, sizeof(st->BrokerServices));
    st->BrokerServiceCount = 0u;
    st->SensorReportHead = 0u;
    st->SensorReportCount = 0u;
    st->BrokerReplyReceived = FALSE;

    for (i = 0u; i < RTL_NUMBER_OF(svc); i++) {
        svc[i]->Sequence = 0u;
        svc[i]->Attached = FALSE;
        svc[i]->Running = FALSE;
    }

    ntasi_t8152_arbiter_init(&st->BaseNsArbiter);
    st->BaseNsCtlCleared = FALSE;
    st->ChHpai.Active = FALSE;
    st->ChSpkr.Active = FALSE;
    st->ChSense.Active = FALSE;
    st->ChCout.Active = FALSE;
    st->ChCin.Active = FALSE;
    st->McaRefCount = 0u;
    st->LeapUp = FALSE;

    st->JackCodecReady = FALSE;
    st->JackChipId = 0u;
    st->JackClockRefCount = 0u;
    st->JackTipState = NTASI_CS42L84_UNPLUG;
    st->JackRingState = NTASI_CS42L84_UNPLUG;
    st->JackHsType = NTASI_CS42L84_HS_NONE;
    st->JackHeadphonePresent = FALSE;
    st->JackHeadsetMicPresent = FALSE;

    st->AmpsReady = FALSE;
    st->AmpsSdzHigh = FALSE;
    st->AmpsSenseArmed = FALSE;
    st->AmpsOutputActive = FALSE;
    st->AmpProbeMask = 0u;
    st->SpeakerRenderRunning = FALSE;
    st->SenseStagingFrames = 0u;

    WdfSpinLockRelease(st->DmaLock);
}

static VOID T8152StartTimers(PNTASI_AOP_T8152_STATE st)
{
    st->WatchdogActive = TRUE;
    (VOID)WdfTimerStart(st->DmaTimer, WDF_REL_TIMEOUT_IN_MS(NTASI_T8152_DMA_TIMER_MS));
    (VOID)WdfTimerStart(st->WatchdogTimer,
                        WDF_REL_TIMEOUT_IN_MS(NTASI_T8152_WATCHDOG_TIMER_MS));
}

/* Neither callback may run once this returns. Caller must not hold CtrlLock. */
static VOID T8152StopTimers(PNTASI_AOP_T8152_STATE st)
{
    if (st->CtrlLock != NULL) {
        /* The watchdog re-arms itself under CtrlLock while this is set. */
        WdfWaitLockAcquire(st->CtrlLock, NULL);
        st->WatchdogActive = FALSE;
        WdfWaitLockRelease(st->CtrlLock);
    }
    if (st->DmaTimer != NULL)
        (VOID)WdfTimerStop(st->DmaTimer, TRUE);
    if (st->WatchdogTimer != NULL)
        (VOID)WdfTimerStop(st->WatchdogTimer, TRUE);
}

NTSTATUS AppleAopT8152PrepareHardware(PNTASI_AOP_ADAPTER Adapter,
                                      WDFCMRESLIST ResourcesTranslated)
{
    PNTASI_AOP_T8152_STATE st;
    WDF_OBJECT_ATTRIBUTES attrs;
    WDF_TIMER_CONFIG timerCfg;
    ULONG count = WdfCmResourceListGetCount(ResourcesTranslated);
    ULONG memIdx = 0u;
    ULONG i;
    NTSTATUS status;

    st = (PNTASI_AOP_T8152_STATE)ExAllocatePool2(POOL_FLAG_NON_PAGED,
                                                 sizeof(*st), NTASI_T8152_POOL_TAG);
    if (st == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;

    RtlZeroMemory(st, sizeof(*st));
    st->Parent = Adapter;
    st->Device = Adapter->Device;
    Adapter->T8152 = st;
    Adapter->IsT8152 = TRUE;
    T8152SelectBoard(st, (T8152FirstWindow(ResourcesTranslated) == NTASI_T8142_ASC_PHYS_BASE)
                             ? NtasiAopBoardJ813 : NtasiAopBoardJ804);
    ntasi_t8152_arbiter_init(&st->BaseNsArbiter);

    /* Allocate locks & timers. */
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

    WDF_TIMER_CONFIG_INIT_PERIODIC(&timerCfg, T8152EvtDmaTimer, NTASI_T8152_DMA_TIMER_MS);
    timerCfg.AutomaticSerialization = FALSE;
    WDF_OBJECT_ATTRIBUTES_INIT(&attrs);
    attrs.ParentObject = Adapter->Device;
    attrs.ExecutionLevel = WdfExecutionLevelDispatch;
    status = WdfTimerCreate(&timerCfg, &attrs, &st->DmaTimer);
    if (!NT_SUCCESS(status))
        goto fail;

    /* KMDF requires Period == 0 (one-shot) for WdfExecutionLevelPassive timers;
     * T8152EvtWatchdogTimer re-arms itself while st->WatchdogActive is TRUE. */
    WDF_TIMER_CONFIG_INIT(&timerCfg, T8152EvtWatchdogTimer);
    timerCfg.AutomaticSerialization = FALSE;
    WDF_OBJECT_ATTRIBUTES_INIT(&attrs);
    attrs.ParentObject = Adapter->Device;
    attrs.ExecutionLevel = WdfExecutionLevelPassive;
    status = WdfTimerCreate(&timerCfg, &attrs, &st->WatchdogTimer);
    if (!NT_SUCCESS(status))
        goto fail;

    /* Map all 12 (J804) / 13 (J813) _CRS QWordMemory resources. */
    st->Stage = 1u;
    for (i = 0u; i < count && memIdx < st->Prof.ResCount; i++) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR desc =
            WdfCmResourceListGetDescriptor(ResourcesTranslated, i);
        ULONGLONG startVal = 0ULL;
        ULONGLONG len;
        PHYSICAL_ADDRESS start;

        if (desc == NULL)
            continue;
        if (desc->Type != CmResourceTypeMemory && desc->Type != CmResourceTypeMemoryLarge)
            continue;

        len = RtlCmDecodeMemIoResource(desc, &startVal);
        if (len == 0ULL) {
            status = STATUS_DEVICE_CONFIGURATION_ERROR;
            goto fail;
        }
        start.QuadPart = (LONGLONG)startVal;
        st->Mapped[memIdx] = MmMapIoSpaceEx(start, (SIZE_T)len,
                                            PAGE_NOCACHE | PAGE_READWRITE);
        if (st->Mapped[memIdx] == NULL) {
            status = STATUS_INSUFFICIENT_RESOURCES;
            goto fail;
        }
        st->MappedLength[memIdx] = (SIZE_T)len;
        st->MappedPhys[memIdx] = startVal;
        memIdx++;
    }
    st->ResourceCount = memIdx;

    if (memIdx < st->Prof.ResCount) {
        T8152_LOG(DPFLTR_ERROR_LEVEL, "expected %u memory windows, got %u",
                  st->Prof.ResCount, memIdx);
        status = STATUS_DEVICE_CONFIGURATION_ERROR;
        goto fail;
    }

    if (st->Prof.Board == NtasiAopBoardJ813) {
        T8152MboxInitAscV4(&st->Mbox, st->Mapped[NTASI_T8152_RES_AOP_MBOX], FALSE);
        T8152MboxInitAscV4(&st->SetupMbox, st->Mapped[NTASI_T8152_RES_SETUP_MBOX], TRUE);
    } else {
        T8152MboxInitCounted(&st->Mbox, st->Mapped[NTASI_T8152_RES_AOP_MBOX]);
        T8152MboxInitCounted(&st->SetupMbox, st->Mapped[NTASI_T8152_RES_SETUP_MBOX]);
    }

    /* Validate RO Audio Handoff page [10] and lay out the arena. */
    st->Stage = 2u;
    status = T8152PrepareFirmwareMemory(st);
    if (!NT_SUCCESS(status))
        goto fail;

    st->SenseStaging = (INT16 *)ExAllocatePool2(
        POOL_FLAG_NON_PAGED,
        (SIZE_T)NTASI_T8152_SENSE_BLOCK_FRAMES * 12u * sizeof(INT16),
        NTASI_T8152_POOL_TAG);
    if (st->SenseStaging == NULL) {
        status = STATUS_INSUFFICIENT_RESOURCES;
        goto fail;
    }

    /* Initialize fail-closed speakerguardd v2 state before opening rundown so
     * concurrent WDM file cleanup/close callbacks always see initialized locks
     * and state even if AOP boot returns early for diagnostics. */
    ntasi_sgv2_init(&st->Sgv2);
    KeMemoryBarrier();
    ExReInitializeRundownProtection(&Adapter->T8152Rundown);
    Adapter->T8152RundownActive = TRUE;

    status = T8152StartFirmware(st, TRUE);
    if (!NT_SUCCESS(status)) {
        st->LastError = (LONG)status;
        T8152PublishStatusRegistry(st, TRUE);
        /* Stay loaded (return STATUS_SUCCESS) so KMDF does not retry PrepareHardware
         * and overwrite Try #1's diagnostic telemetry, and IOCTL stays reachable. */
        return STATUS_SUCCESS;
    }

    /* Publish ACX circuits for all ready subsystems! */
    st->Stage = 7u;
    status = AppleAopT8152AcxCreateCircuits(st);
    if (!NT_SUCCESS(status)) {
        st->LastError = (LONG)status;
        T8152PublishStatusRegistry(st, TRUE);
        return status;
    }

    st->CircuitsCreated = TRUE;

    /* Publish non-ACX control device \Device\AppleAopBroker for AppleAopSensors.sys. */
    T8152CreateBrokerControlDevice(st);

    /* Start periodic DMA poll & re-arming PASSIVE safety/jack watchdog timers. */
    T8152StartTimers(st);

    Adapter->HardwareReady = TRUE;
    st->Stage = 8u;
    st->LastError = (LONG)STATUS_SUCCESS;
    T8152PublishStatusRegistry(st, TRUE);

    {
        ULONG id0 = 0u, id1 = 0u;
        if (st->Prof.Board == NtasiAopBoardJ804) {
            (VOID)T8152GpioRead(st, NTASI_T8152_GPIO_SPKR_ID0, &id0);
            (VOID)T8152GpioRead(st, NTASI_T8152_GPIO_SPKR_ID1, &id1);
        }
        T8152_LOG(DPFLTR_INFO_LEVEL,
                  "T8152 audio bring-up COMPLETE (flags=0x%x spkrId=%u gpioId=%u/%u hpai=%u jack=%u spkr=%u)",
                  st->Handoff.flags, st->Handoff.speaker_id, id0 & 1u, id1 & 1u,
                  st->SvcHpai.Attached, st->JackCodecReady, st->AmpsReady);
    }
    return STATUS_SUCCESS;

fail:
    st->LastError = (LONG)status;
    T8152PublishStatusRegistry(st, TRUE);
    if (st->SenseStaging != NULL) {
        ExFreePoolWithTag(st->SenseStaging, NTASI_T8152_POOL_TAG);
        st->SenseStaging = NULL;
    }
    T8152UnmapResources(st);
    return status;
}

/*
 * Back from hibernation with a halted AOP: the loader staged its firmware as on
 * any boot, the jack codec and the amplifiers are in reset, and this driver
 * still describes the old session. Everything is brought up again in place: the
 * ACX circuits and open streams keep pointers to this state, so restarting the
 * device under them is not an option. Caller holds CtrlLock.
 */
static NTSTATUS T8152ColdRestartLocked(PNTASI_AOP_T8152_STATE st)
{
    NTSTATUS status;

    T8152ForgetHardware(st);
    /* CPU_RUN reads clear, so this is a later boot than the one that set it. */
    g_T8152AopStartedOnce = FALSE;

    st->Stage = 2u;
    st->HandoffValid = FALSE;
    status = T8152PrepareFirmwareMemory(st);
    if (NT_SUCCESS(status))
        status = T8152StartFirmware(st, FALSE);
    st->LastError = (LONG)status;
    return status;
}

VOID AppleAopT8152D0Entry(PNTASI_AOP_ADAPTER Adapter, WDF_POWER_DEVICE_STATE PreviousState)
{
    PNTASI_AOP_T8152_STATE st = (Adapter != NULL) ? Adapter->T8152 : NULL;
    enum ntasi_aop_resume_action action = NTASI_AOP_RESUME_LIVE;
    BOOLEAN headphone;
    BOOLEAN headsetMic;
    NTSTATUS status = STATUS_SUCCESS;

    if (st == NULL)
        return;

    WdfSpinLockAcquire(st->DmaLock);
    ntasi_sgv2_on_resume(&st->Sgv2);
    WdfSpinLockRelease(st->DmaLock);

    /* The first start did everything in PrepareHardware. A bring-up that never
     * got as far as the circuits has nothing to resume. */
    if (PreviousState != WdfPowerDeviceD3 || !st->Suspended || !st->CircuitsCreated)
        return;

    WdfWaitLockAcquire(st->CtrlLock, NULL);
    action = ntasi_aop_resume_plan(
        T8152Read32(st->Mapped[NTASI_T8152_RES_ASC], NTASI_AOP_CPU_CONTROL),
        st->HibernateExit != FALSE);
    if (action == NTASI_AOP_RESUME_RESTART) {
        T8152_LOG(DPFLTR_INFO_LEVEL, "AOP lost power across hibernation; starting it again");
        st->ColdRestarts++;
        status = T8152ColdRestartLocked(st);
    } else if (action == NTASI_AOP_RESUME_LOST) {
        T8152ForgetHardware(st);
        status = STATUS_DEVICE_NOT_READY;
        st->LastError = (LONG)status;
    }
    st->HibernateExit = FALSE;
    st->Suspended = FALSE;
    if (NT_SUCCESS(status) && !st->AopBooted)
        status = STATUS_DEVICE_NOT_READY; /* alive, but an earlier restart failed */
    if (NT_SUCCESS(status)) {
        Adapter->HardwareReady = TRUE;
        st->Stage = 8u;
    }
    headphone = st->JackHeadphonePresent;
    headsetMic = st->JackHeadsetMicPresent;
    WdfWaitLockRelease(st->CtrlLock);

    if (action != NTASI_AOP_RESUME_LIVE) {
        AppleAopT8152AcxNotifyJackState(st, headphone, headsetMic);
        T8152PublishStatusRegistry(st, FALSE);
    }
    if (!NT_SUCCESS(status)) {
        /* The flags are clear, so streams, sensors and the interlock fail
         * cleanly. Reporting a power failure would only remove the endpoints. */
        T8152_LOG(DPFLTR_ERROR_LEVEL, "no audio after resume: stage %u status 0x%08x",
                  st->Stage, (ULONG)status);
        return;
    }
    T8152StartTimers(st);
}

static VOID T8152D0ExitState(PNTASI_AOP_T8152_STATE st)
{
    /* Both locks are the first thing PrepareHardware creates. */
    if (st == NULL || st->DmaLock == NULL || st->CtrlLock == NULL)
        return;

    WdfSpinLockAcquire(st->DmaLock);
    ntasi_sgv2_on_resume(&st->Sgv2);
    WdfSpinLockRelease(st->DmaLock);

    AppleAopT8152StreamStop(st, NtasiT8152StreamSpkr);
    AppleAopT8152StreamStop(st, NtasiT8152StreamCout);
    AppleAopT8152StreamStop(st, NtasiT8152StreamCin);
    AppleAopT8152StreamStop(st, NtasiT8152StreamHpai);
}

VOID AppleAopT8152D0Exit(PNTASI_AOP_ADAPTER Adapter, BOOLEAN Hibernating)
{
    PNTASI_AOP_T8152_STATE st = (Adapter != NULL) ? Adapter->T8152 : NULL;

    if (st == NULL)
        return;

    T8152D0ExitState(st);
    T8152StopTimers(st);

    /* From here to the D0 entry nothing may touch the AOP, the codec or the
     * amplifiers: the broker and file cleanup are not stopped by power. */
    WdfWaitLockAcquire(st->CtrlLock, NULL);
    st->Suspended = TRUE;
    st->HibernateExit = Hibernating;
    Adapter->HardwareReady = FALSE;
    WdfWaitLockRelease(st->CtrlLock);
}

VOID AppleAopT8152ReleaseHardware(PNTASI_AOP_ADAPTER Adapter)
{
    PNTASI_AOP_T8152_STATE st;

    if (Adapter == NULL)
        return;

    /* Block new WDM IRP_MJ_CLEANUP/CLOSE callers and drain in-flight ones
     * before stopping timers, shutting down amps, unmapping MMIO, or freeing st. */
    if (Adapter->T8152RundownActive) {
        ExWaitForRundownProtectionRelease(&Adapter->T8152Rundown);
        ExRundownCompleted(&Adapter->T8152Rundown);
        Adapter->T8152RundownActive = FALSE;
    }

    st = Adapter->T8152;
    Adapter->T8152 = NULL;
    Adapter->HardwareReady = FALSE;
    if (st == NULL)
        return;

    if (st->BrokerDevice != NULL) {
        PNTASI_AOP_BROKER_CTX broker = T8152BrokerGetContext(st->BrokerDevice);

        ExWaitForRundownProtectionRelease(&broker->Rundown);
        ExRundownCompleted(&broker->Rundown);
        broker->State = NULL;
        WdfObjectDelete(st->BrokerDevice);
        st->BrokerDevice = NULL;
    }
    T8152StopTimers(st);
    T8152D0ExitState(st);

    /* Ensure shared SDZ GPIO 202 is safely LOW before unmapping. */
    if (st->AmpsSdzHigh) {
        T8152AmpsShutdown(st);
        (VOID)T8152GpioSetOutput(st, st->Prof.GpioAmpSdz, FALSE);
        st->AmpsSdzHigh = FALSE;
    }

    if (st->SenseStaging != NULL) {
        ExFreePoolWithTag(st->SenseStaging, NTASI_T8152_POOL_TAG);
        st->SenseStaging = NULL;
    }

    T8152UnmapResources(st);
    ExFreePoolWithTag(st, NTASI_T8152_POOL_TAG);
}

/* V3: one render stream's pump state. Caller holds DmaLock. */
static VOID T8152FillRenderDiagLocked(PNTASI_AOP_T8152_STATE State,
                                      NTASI_T8152_STREAM_KIND Kind,
                                      PNTASI_T8152_DMA_CHANNEL Ch,
                                      PNTASI_AOP_RENDER_DIAG D)
{
    PNTASI_T8152_ACX_STREAM_HOOK h = State->StreamHooks[Kind];

    D->DmaPeriods = Ch->PeriodsCompleted;
    if (h == NULL)
        return;
    D->Present = 1u;
    D->Running = h->Running ? 1u : 0u;
    D->ClientPacketValid = h->ClientPacketValid ? 1u : 0u;
    D->EosSeen = h->EosSeen ? 1u : 0u;
    D->RunCount = h->RunCount;
    D->RunStatus = h->RunStatus;
    D->PacketCount = h->PacketCount;
    D->PacketSize = h->PacketSize;
    D->FrameBytes = h->FrameBytes;
    D->CurrentPacket = h->CurrentPacket;
    D->LastClientPacket = h->LastClientPacket;
    D->SetPacketCalls = h->SetPacketCalls;
    D->SetPacketLast = h->SetPacketLast;
    D->SetPacketLastStatus = h->SetPacketLastStatus;
    D->LastFetchFrames = h->LastFetchFrames;
    D->FetchCalls = h->FetchCalls;
    D->FramesTransferred = h->FramesTransferred;
    D->UnderrunFrames = h->UnderrunFrames;
}

VOID AppleAopT8152FillStatusReport(PNTASI_AOP_T8152_STATE State,
                                   PNTASI_AOP_T8152_STATUS_REPORT Report)
{
    ULONG i;

    RtlZeroMemory(Report, sizeof(*Report));
    Report->Version = NTASI_AOP_T8152_STATUS_VERSION;
    Report->Size = sizeof(*Report);
    Report->Signature = NTASI_AOP_T8152_STATUS_SIGNATURE;

    if (State == NULL)
        return;

    Report->Stage = State->Stage;
    Report->LastError = State->LastError;
    Report->ResourceCount = State->ResourceCount;

    Report->HandoffFlags = State->Handoff.flags;
    Report->HandoffSpeakerId = State->Handoff.speaker_id;
    Report->RtkitVersion = State->RtkitVersion;
    Report->SystemEpMask = State->SystemEpMask;
    Report->AppEpMask = State->AppEpMask;
    Report->AudioEp = State->AudioEp;
    Report->AudioChannel = State->AudioChannel;
    Report->HandoffValid = State->HandoffValid ? 1u : 0u;
    Report->AopBooted = State->AopBooted ? 1u : 0u;
    Report->SetupDone = State->SetupDone ? 1u : 0u;
    Report->AudioServiceFound = State->AudioServiceFound ? 1u : 0u;
    Report->EpicSubVersion = State->EpicSubVersion;
    Report->SvcAttachedMask =
        (UCHAR)((State->SvcHpai.Attached ? 1u : 0u) |
                (State->SvcSpkr.Attached ? 2u : 0u) |
                (State->SvcCout.Attached ? 4u : 0u) |
                (State->SvcCin.Attached  ? 8u : 0u));
    Report->CircuitsMask =
        (UCHAR)((State->CircuitHpai != NULL ? 1u : 0u) |
                (State->CircuitCout != NULL ? 2u : 0u) |
                (State->CircuitCin  != NULL ? 4u : 0u) |
                (State->CircuitSpkr != NULL ? 8u : 0u));

    Report->JackChipId = State->JackChipId;
    Report->JackCodecReady = State->JackCodecReady ? 1u : 0u;
    Report->JackTipState = State->JackTipState;
    Report->JackRingState = State->JackRingState;
    Report->JackHsType = (UCHAR)State->JackHsType;
    Report->JackHeadphonePresent = State->JackHeadphonePresent ? 1u : 0u;
    Report->JackHeadsetMicPresent = State->JackHeadsetMicPresent ? 1u : 0u;

    Report->SpeakerAudibleReg = State->SpeakerAudibleReg;
    Report->EffectiveDvcFloor = State->EffectiveDvcFloor;

    WdfSpinLockAcquire(State->DmaLock);
    Report->SupervisorTripMask = State->Supervisor.trip_mask;
    Report->SupervisorTripSpeaker = State->Supervisor.trip_speaker;
    Report->SupervisorVerdict = (ULONG)ntasi_spksafe_supervisor_verdict(&State->Supervisor);
    Report->SenseBlocksSeen = State->Supervisor.blocks_seen;
    Report->SupervisorArmed = State->Supervisor.armed ? 1u : 0u;
    Report->SupervisorTripped = State->Supervisor.tripped ? 1u : 0u;
    Report->SupervisorSenseProven = ntasi_spksafe_sense_proven(&State->Supervisor) ? 1u : 0u;

    Report->HpaiPeriods = State->ChHpai.PeriodsCompleted;
    Report->SpkrPeriods = State->ChSpkr.PeriodsCompleted;
    Report->SensePeriods = State->ChSense.PeriodsCompleted;
    Report->CoutPeriods = State->ChCout.PeriodsCompleted;
    Report->CinPeriods = State->ChCin.PeriodsCompleted;
    Report->DmaTimerTicks = State->DmaTimerTicks;
    Report->BaseNsTxOwner = State->BaseNsArbiter.tx_owner_ch;
    Report->BaseNsRxOwner = State->BaseNsArbiter.rx_owner_ch;
    T8152FillRenderDiagLocked(State, NtasiT8152StreamSpkr, &State->ChSpkr, &Report->RenderDiag[0]);
    T8152FillRenderDiagLocked(State, NtasiT8152StreamCout, &State->ChCout, &Report->RenderDiag[1]);
    WdfSpinLockRelease(State->DmaLock);

    Report->AmpsReady = State->AmpsReady ? 1u : 0u;
    Report->AmpsSdzHigh = State->AmpsSdzHigh ? 1u : 0u;
    Report->AmpsSenseArmed = State->AmpsSenseArmed ? 1u : 0u;
    Report->AmpsOutputActive = State->AmpsOutputActive ? 1u : 0u;
    for (i = 0u; i < State->Prof.AmpCount && i < NTASI_T8152_AMP_COUNT; i++) {
        Report->AmpDvcCurrent[i] = State->AmpDvcCurrent[i];
        Report->AmpDieTempRaw[i] = State->AmpDieTempRaw[i];
        Report->AmpLastFault[i] = State->AmpLastFault[i];
    }

    Report->WatchdogTicks = State->WatchdogTicks;
    if (State->Mapped[NTASI_T8152_RES_PMGR_G1] != NULL) {
        Report->PmgrBaseNsWord = T8152Read32(State->Mapped[NTASI_T8152_RES_PMGR_G1],
                                             State->Prof.PmgrBaseNsA);
    }

    Report->Board = (ULONG)State->Prof.Board;
    Report->AmpCount = State->Prof.AmpCount;
    Report->AuraMediaCaps = State->AuraMediaCaps;
    Report->MboxStatus = T8152MboxStatus(&State->Mbox);
    Report->SetupMboxStatus = T8152MboxStatus(&State->SetupMbox);
    Report->SetupApState = State->SetupApState;
    Report->SetupEpCount = State->SetupEps.count;
    Report->SetupEpReadyMask = State->SetupEps.ready_mask;
    for (i = 0u; i < State->SetupEps.count && i < RTL_NUMBER_OF(Report->SetupEps); i++)
        Report->SetupEps[i] = State->SetupEps.ep[i];
    Report->McaRefCount = State->McaRefCount;
    Report->LeapUp = State->LeapUp ? 1u : 0u;
    Report->SpeakerOutputPermitted = T8152SpeakerOutputPermitted(State) ? 1u : 0u;
    Report->HandoffExtMagic = State->Handoff.ext_magic;
    Report->HandoffDartMappedMask = State->Handoff.ext_dart_mapped_mask;
    Report->HandoffDartProtect = State->Handoff.ext_dart_protect;
    for (i = 0u; i < 4u; i++) {
        Report->HandoffDartTcr[i] = State->Handoff.ext_dart_tcr[i];
        Report->HandoffDartTtbr[i] = State->Handoff.ext_dart_ttbr[i];
    }
    Report->HandoffLeapDva = State->ChHpai.RingDva;
    for (i = 0u; i < 8u; i++)
        Report->StreamDiag[i] = State->StreamDiag[i];
}

/* Fill a report and copy as much as the caller's buffer holds (V1 or V2). */
ULONG AppleAopT8152CopyStatusReport(PNTASI_AOP_T8152_STATE State, PVOID Out, SIZE_T OutLength)
{
    NTASI_AOP_T8152_STATUS_REPORT local;
    ULONG n = (OutLength < sizeof(local)) ? (ULONG)OutLength : (ULONG)sizeof(local);

    AppleAopT8152FillStatusReport(State, &local);
    local.Size = n;
    RtlCopyMemory(Out, &local, n);
    return n;
}

/* ======================================================================== */
/*  AOP Sensor Broker Interface (AppleAopSensors.sys consumer)              */
/* ======================================================================== */

NTSTATUS AppleAopT8152SensorGetInfo(PNTASI_AOP_T8152_STATE State,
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
    if (State->Suspended) {
        /* Not ready until the D0 entry has seen whether the AOP kept running. */
        WdfWaitLockRelease(State->CtrlLock);
        return STATUS_SUCCESS;
    }
    if (State->AopBooted)
        (VOID)T8152PumpMailboxesOnce(State);

    OutInfo->Ready = (State->AopBooted && State->AudioServiceFound) ? 1u : 0u;
    /* T8152 (Setup-Port AOP) sensor services always use EPIC v4 (sub_version=4) even
     * though STD_SERVICE announcements carry sub_version=2 in the outer envelope. */
    OutInfo->EpicSubVersion = 4u;
    OutInfo->ServiceCount = State->BrokerServiceCount;
    if (OutInfo->ServiceCount > NTASI_AOP_BROKER_MAX_SERVICES)
        OutInfo->ServiceCount = NTASI_AOP_BROKER_MAX_SERVICES;
    for (i = 0u; i < OutInfo->ServiceCount; i++)
        OutInfo->Services[i] = State->BrokerServices[i];

    if (State->HandoffValid) {
        OutInfo->DmRingDva = State->Handoff.dva_sid0_base + NTASI_T8152_ARENA_SENSORS_OFF;
        OutInfo->DmRingSize = NTASI_T8152_PAGE_SIZE;
        if ((State->Handoff.flags & J804_AUDIO_FLAG_SENSOR_CAL_VALID) != 0u) {
            OutInfo->SensorCalMask = State->Handoff.sensor_cal_mask;
            for (i = 0u; i < 3u; i++) {
                ULONG aLen = State->Handoff.accel_cal[i].len;
                ULONG gLen = State->Handoff.gyro_cal[i].len;
                if (aLen > NTASI_AOP_BROKER_CAL_MAX_BYTES)
                    aLen = NTASI_AOP_BROKER_CAL_MAX_BYTES;
                if (gLen > NTASI_AOP_BROKER_CAL_MAX_BYTES)
                    gLen = NTASI_AOP_BROKER_CAL_MAX_BYTES;
                OutInfo->AccelCal[i].Len = aLen;
                if (aLen > 0u)
                    RtlCopyMemory(OutInfo->AccelCal[i].Data, State->Handoff.accel_cal[i].data, aLen);
                OutInfo->GyroCal[i].Len = gLen;
                if (gLen > 0u)
                    RtlCopyMemory(OutInfo->GyroCal[i].Data, State->Handoff.gyro_cal[i].data, gLen);
            }
        }
    }
    WdfWaitLockRelease(State->CtrlLock);
    return STATUS_SUCCESS;
}

NTSTATUS AppleAopT8152SensorEpicCall(PNTASI_AOP_T8152_STATE State,
                                     const NTASI_AOP_SENSOR_EPIC_REQ *Req,
                                     PNTASI_AOP_SENSOR_EPIC_RESP Resp)
{
    PNTASI_T8152_AFK_SLOT slot;
    const struct ntasi_aop_afk_ring *tx;
    struct ntasi_aop_afk_tx_plan plan;
    uint8_t qeHdr[NTASI_AOP_QE_SIZE];
    uint8_t epicHdr[NTASI_AOP_EPIC_HEADER_SIZE];
    ULONG rptrOff;
    ULONG wptrOff;
    ULONG dataOff;
    ULONG rptr;
    ULONG wptr;
    ULONG totalPayload;
    ULONGLONG callDeadline;
    ULONGLONG lastAct;
    NTSTATUS status;

    if (State == NULL || Req == NULL || Resp == NULL)
        return STATUS_INVALID_PARAMETER;
    if (KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_DEVICE_STATE;
    if (Req->Ep < 0x20u || (ULONG)(Req->Ep - 0x20u) >= NTASI_T8152_AFK_SLOT_COUNT ||
        Req->BodyLen > NTASI_AOP_BROKER_EPIC_BODY_MAX)
        return STATUS_INVALID_PARAMETER;

    RtlZeroMemory(Resp, sizeof(*Resp));
    Resp->Retcode = 0xFFFFFFFFu;

    WdfWaitLockAcquire(State->CtrlLock, NULL);

    if (State->Suspended || !State->AopBooted) {
        WdfWaitLockRelease(State->CtrlLock);
        return STATUS_DEVICE_NOT_READY;
    }

    (VOID)T8152PumpMailboxesOnce(State);

    slot = &State->AfkSlots[Req->Ep - 0x20u];
    if (!slot->Started || slot->SharedVa == NULL || !slot->Ep.have_tx) {
        WdfWaitLockRelease(State->CtrlLock);
        return STATUS_DEVICE_NOT_READY;
    }

    tx = &slot->Ep.tx;
    totalPayload = NTASI_AOP_EPIC_HEADER_SIZE + Req->BodyLen;
    rptrOff = ntasi_aop_afk_ring_rptr_offset(tx);
    wptrOff = ntasi_aop_afk_ring_wptr_offset(tx);
    dataOff = ntasi_aop_afk_ring_data_offset(tx);
    rptr = *(volatile ULONG *)(slot->SharedVa + rptrOff);
    wptr = *(volatile ULONG *)(slot->SharedVa + wptrOff);

    if (ntasi_aop_afk_tx_plan(tx, rptr, wptr, totalPayload, &plan) != NTASI_AOP_OK ||
        (plan.rewound && wptr + NTASI_AOP_QE_SIZE > tx->buf_size)) {
        WdfWaitLockRelease(State->CtrlLock);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    slot->Ep.seq++;
    {
        const UCHAR subVer = 4u;
        if (ntasi_t8152_epic_build_notify(subVer, slot->Ep.seq,
                                          Req->Subtype, 1u, Req->BodyLen,
                                          epicHdr, sizeof(epicHdr)) != NTASI_AOP_OK ||
            ntasi_aop_afk_qe_pack(Req->Chan, NTASI_AOP_EPIC_TYPE_NOTIFY,
                                  totalPayload, qeHdr, sizeof(qeHdr)) != NTASI_AOP_OK) {
            WdfWaitLockRelease(State->CtrlLock);
            return STATUS_INVALID_PARAMETER;
        }

        epicHdr[0x18u] = 0u;
        epicHdr[0x19u] = 0u;
        epicHdr[0x20u] = 1u;
        epicHdr[0x21u] = 0u;
    }
    epicHdr[0x24u] = (uint8_t)(Req->RetLen & 0xFFu);
    epicHdr[0x25u] = (uint8_t)((Req->RetLen >> 8) & 0xFFu);
    epicHdr[0x26u] = (uint8_t)((Req->RetLen >> 16) & 0xFFu);
    epicHdr[0x27u] = (uint8_t)((Req->RetLen >> 24) & 0xFFu);

    if (plan.rewound)
        RtlCopyMemory(slot->SharedVa + dataOff + wptr, qeHdr, sizeof(qeHdr));
    RtlCopyMemory(slot->SharedVa + dataOff + plan.entry_offset, qeHdr, sizeof(qeHdr));
    RtlCopyMemory(slot->SharedVa + dataOff + plan.payload_offset, epicHdr, sizeof(epicHdr));
    if (Req->BodyLen > 0u) {
        RtlCopyMemory(slot->SharedVa + dataOff + plan.payload_offset +
                          NTASI_AOP_EPIC_HEADER_SIZE,
                      Req->Body, Req->BodyLen);
    }

    State->BrokerReplyReceived = FALSE;
    KeMemoryBarrier();
    *(volatile ULONG *)(slot->SharedVa + wptrOff) = plan.next_wptr;
    if (Req->Ep == State->AudioEp)
        State->AfkTxWptr = plan.next_wptr;
    KeMemoryBarrier();

    status = T8152MboxSend(&State->Mbox, Req->Ep,
                           ntasi_aop_afk_msg_send(plan.next_wptr));
    if (!NT_SUCCESS(status)) {
        WdfWaitLockRelease(State->CtrlLock);
        return status;
    }

    lastAct = T8152Now100ns();
    callDeadline = lastAct + 350ULL * 10000ULL;
    while (T8152Now100ns() < callDeadline) {
        if (T8152PumpMailboxesOnce(State))
            lastAct = T8152Now100ns();
        if (State->BrokerReplyReceived && State->BrokerReplyEp == Req->Ep &&
            State->BrokerReplyChan == Req->Chan) {
            Resp->Retcode = State->BrokerReplyRc;
            Resp->ExtraLen = State->BrokerReplyExtraLen;
            if (Resp->ExtraLen > sizeof(Resp->Extra))
                Resp->ExtraLen = (ULONG)sizeof(Resp->Extra);
            if (Resp->ExtraLen > 0u)
                RtlCopyMemory(Resp->Extra, State->BrokerReplyExtra, Resp->ExtraLen);
            WdfWaitLockRelease(State->CtrlLock);
            return STATUS_SUCCESS;
        }
        T8152PollPause(lastAct);
    }

    WdfWaitLockRelease(State->CtrlLock);
    return STATUS_IO_TIMEOUT;
}

NTSTATUS AppleAopT8152SensorPollReports(PNTASI_AOP_T8152_STATE State,
                                        PNTASI_AOP_SENSOR_POLL_OUT Out)
{
    ULONG i;

    if (State == NULL || Out == NULL)
        return STATUS_INVALID_PARAMETER;
    if (KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_DEVICE_STATE;

    RtlZeroMemory(Out, sizeof(*Out));

    WdfWaitLockAcquire(State->CtrlLock, NULL);
    if (State->Suspended || !State->AopBooted) {
        WdfWaitLockRelease(State->CtrlLock);
        return STATUS_DEVICE_NOT_READY;
    }
    (VOID)T8152PumpMailboxesOnce(State);

    for (i = 0u; i < NTASI_AOP_BROKER_MAX_REPORTS && State->SensorReportCount > 0u; i++) {
        Out->Reports[i] = State->SensorReports[State->SensorReportHead];
        State->SensorReportHead =
            (State->SensorReportHead + 1u) % NTASI_AOP_BROKER_MAX_REPORTS;
        State->SensorReportCount--;
    }
    Out->ReportCount = i;

    /* Snapshot the devmotion6 double-buffered fastpath ring if firmware wrote a sample. */
    if (State->ArenaVa != NULL) {
        PUCHAR dmBase = State->ArenaVa + NTASI_T8152_ARENA_SENSORS_OFF;
        ULONG slot = *(volatile ULONG *)dmBase;
        if (slot >= 64u && slot <= 512u && (slot & 63u) == 0u) {
            ULONGLONG ts;
            ULONG len;
            KeMemoryBarrier();
            ts = *(volatile ULONGLONG *)(dmBase + slot);
            len = *(volatile ULONG *)(dmBase + slot + 8u);
            if (ts != 0ULL && len >= 28u && len <= NTASI_AOP_BROKER_DM_MAX_BYTES &&
                slot + 12u + len <= NTASI_T8152_PAGE_SIZE) {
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
/*  speakerguardd v2 Windows Kernel Interlock (IOCTL 0x810..0x816)          */
/* ======================================================================== */

C_ASSERT(sizeof(NTASI_MCA_SGV2_INFO) == 496u);
C_ASSERT(sizeof(NTASI_MCA_SGV2_PROFILE_PROVISION) == 32u);
C_ASSERT(sizeof(NTASI_MCA_SGV2_CROSSOVER_REQ) == 16u);
C_ASSERT(sizeof(NTASI_MCA_SGV2_LEASE_REQ) == 24u);
C_ASSERT(sizeof(NTASI_MCA_SGV2_LEASE_RESP) == 24u);

static NTSTATUS T8152Sgv2StatusToNt(int Rc)
{
    switch (Rc) {
    case NTASI_SGV2_OK:                return STATUS_SUCCESS;
    case NTASI_SGV2_ERR_ARGUMENT:      return STATUS_INVALID_PARAMETER;
    case NTASI_SGV2_ERR_BUSY:          return STATUS_SHARING_VIOLATION;
    case NTASI_SGV2_ERR_NOT_OWNER:     return STATUS_ACCESS_DENIED;
    case NTASI_SGV2_ERR_LAPSED:        return STATUS_IO_TIMEOUT;
    case NTASI_SGV2_ERR_FAULT:         return STATUS_DEVICE_HARDWARE_ERROR;
    case NTASI_SGV2_ERR_NOT_PROVISIONED:
                                       return STATUS_DEVICE_NOT_READY;
    default:                           return STATUS_UNSUCCESSFUL;
    }
}

VOID AppleAopT8152Sgv2OnFileClose(PNTASI_AOP_T8152_STATE State, uintptr_t OwnerToken)
{
    BOOLEAN revoked = FALSE;

    if (State == NULL || OwnerToken == 0u)
        return;

    WdfSpinLockAcquire(State->DmaLock);
    revoked = ntasi_sgv2_on_owner_close(&State->Sgv2, OwnerToken) ? TRUE : FALSE;
    WdfSpinLockRelease(State->DmaLock);

    if (revoked && KeGetCurrentIrql() == PASSIVE_LEVEL) {
        WdfWaitLockAcquire(State->CtrlLock, NULL);
        (VOID)T8152Sgv2SyncHardwareLocked(State);
        WdfWaitLockRelease(State->CtrlLock);
    }
}

NTSTATUS AppleAopT8152Sgv2GetInfo(PNTASI_AOP_T8152_STATE State, PNTASI_MCA_SGV2_INFO Info)
{
    ULONGLONG now;
    ULONG i;

    if (State == NULL || Info == NULL)
        return STATUS_INVALID_PARAMETER;
    if (KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_DEVICE_STATE;

    WdfWaitLockAcquire(State->CtrlLock, NULL);

    /* Refresh SpeakerAudible at PASSIVE_LEVEL so a registry toggle is visible immediately. */
    State->SpeakerAudibleReg = T8152ReadSpeakerAudibleRegistry(State->Device);
    State->SpeakerguardRequiredReg = T8152ReadSpeakerguardRequiredRegistry(State->Device);

    now = T8152Now100ns();
    RtlZeroMemory(Info, sizeof(*Info));
    Info->Version = NTASI_MCA_SGV2_VERSION;
    Info->Size = sizeof(*Info);

    if (State->AdtBoardValid) {
        RtlCopyMemory(Info->Board, State->AdtBoard, NTASI_MCA_SGV2_BOARD_LEN);
        Info->BoardValid = 1u;
    }
    if (State->AdtUnitIdValid) {
        RtlCopyMemory(Info->UnitIdSha256, State->AdtUnitIdSha256,
                      NTASI_MCA_SGV2_UNIT_ID_LEN);
        Info->UnitIdValid = 1u;
    }
    Info->SpeakerId = State->AdtSpeakerId;
    Info->SpeakerIdValid = State->AdtSpeakerIdValid ? 1u : 0u;

    Info->AmpFamily = NTASI_MCA_SGV2_AMP_SN012776;
    Info->AmpCount = State->Prof.AmpCount;
    Info->AmpProbeMask = State->AmpProbeMask;
    Info->Channels = State->Prof.SpkrSlots;
    Info->SampleRate = 48000u;
    Info->HardwareReady = (State->Parent != NULL && State->Parent->HardwareReady) ? 1u : 0u;
    Info->AmpsInitialised = State->AmpsReady ? 1u : 0u;
    Info->AmpsOutputActive = State->AmpsOutputActive ? 1u : 0u;
    Info->RenderPortConnected = State->AmpsOutputActive ? 1u : 0u;
    Info->SpeakerAudibleOptIn = T8152SpeakerOutputPermitted(State) ? 1u : 0u;
    Info->DvcFloorRaw = State->EffectiveDvcFloor;
    Info->DvcLockedRaw = NTASI_TAS2764_DVC_LOCKED;
    Info->AmpGainCeilingRaw = State->AmpGainMax;

    WdfSpinLockAcquire(State->DmaLock);
    ntasi_sgv2_set_audible_opt_in(&State->Sgv2, Info->SpeakerAudibleOptIn != 0u);
    (VOID)ntasi_sgv2_tick(&State->Sgv2, now);

    Info->RenderPermitted =
        (State->AmpsReady && State->AmpsSdzHigh && !State->Supervisor.tripped &&
         !State->Sgv2.hard_fault) ? 1u : 0u;
    Info->StreamDemand = State->SpeakerRenderRunning ? 1u : 0u;
    Info->OwnerConnected = (State->Sgv2.owner_token != 0u) ? 1u : 0u;
    Info->LeaseActive = ntasi_sgv2_render_lease_valid(&State->Sgv2, now) ? 1u : 0u;
    Info->LeaseAudible = ntasi_sgv2_audible_permitted(&State->Sgv2, now) ? 1u : 0u;
    Info->LeaseLapsed = State->Sgv2.lease_lapsed ? 1u : 0u;
    Info->LeaseRemainingMs = ntasi_sgv2_remaining_ms(&State->Sgv2, now);
    Info->CrossoverDeclared = State->Sgv2.crossover_declared ? 1u : 0u;
    Info->AtspProvisioned = State->Sgv2.atsp_provisioned ? 1u : 0u;
    Info->HardFaultLatched =
        (State->Supervisor.tripped || State->Sgv2.hard_fault || !State->AmpsSdzHigh) ? 1u : 0u;
    Info->ProvisionedCrc = State->Sgv2.provisioned_crc;
    Info->GrantedCeilingCdb = State->Sgv2.granted_ceiling_cdb;
    Info->RenewCount = State->Sgv2.renew_count;
    Info->ReleaseCount = State->Sgv2.release_count;
    Info->LapseCount = State->Sgv2.lapse_count;
    Info->RenderFramesWritten = State->SpeakerFramesWritten;
    Info->RenderAuthDenied = State->SpeakerAuthDenied;
    Info->RenderUnderruns = State->SpeakerUnderruns;
    WdfSpinLockRelease(State->DmaLock);

    for (i = 0u; i < State->Prof.AmpCount && i < NTASI_MCA_SGV2_MAX_AMPS; i++) {
        PNTASI_MCA_SGV2_AMP_STATUS a = &Info->Amps[i];
        ULONG gainRaw = (State->AmpGainReadback[i] & NTASI_TAS2764_CHNL_0_GAIN_MASK) >>
                        NTASI_TAS2764_CHNL_0_GAIN_SHIFT;
        ULONG dvcRaw = State->AmpDvcCurrent[i];
        ULONG ceilDvc = ntasi_t8142_dvc_for_ceiling(Info->GrantedCeilingCdb,
                                                    State->EffectiveDvcFloor);

        a->Index = i;
        a->Probed = ((State->AmpProbeMask >> i) & 1u) ? 1u : 0u;
        a->GainRaw = gainRaw;
        a->GainCentiDb = 1100 + (LONG)(gainRaw * 50u);
        a->GainStepCentiDb = 50;
        a->DvcRaw = dvcRaw;
        a->DvcStepCentiDb = 50;
        a->DvcCeilingCentiDb = -(LONG)(ceilDvc * 50u);
        a->DvcCentiDb = (dvcRaw >= NTASI_TAS2764_DVC_LOCKED)
                            ? NTASI_MCA_SGV2_DVC_MUTED_CDB
                            : -(LONG)(dvcRaw * 50u);
        a->LatchedFaultBits = State->AmpLastFault[i];
        a->TempRaw = State->AmpDieTempRaw[i];
        a->GroupOff = State->AmpsSdzHigh ? 0u : 1u;
    }

    WdfWaitLockRelease(State->CtrlLock);
    return STATUS_SUCCESS;
}

NTSTATUS AppleAopT8152Sgv2Acquire(PNTASI_AOP_T8152_STATE State, uintptr_t OwnerToken)
{
    int rc;

    if (State == NULL || OwnerToken == 0u)
        return STATUS_INVALID_HANDLE;

    WdfSpinLockAcquire(State->DmaLock);
    rc = ntasi_sgv2_acquire(&State->Sgv2, OwnerToken);
    WdfSpinLockRelease(State->DmaLock);
    return T8152Sgv2StatusToNt(rc);
}

NTSTATUS AppleAopT8152Sgv2ProvisionProfile(PNTASI_AOP_T8152_STATE State,
                                          uintptr_t OwnerToken,
                                          const NTASI_MCA_SGV2_PROFILE_PROVISION *Prov)
{
    NTSTATUS status;

    if (State == NULL || Prov == NULL)
        return STATUS_INVALID_PARAMETER;
    if (OwnerToken == 0u)
        return STATUS_INVALID_HANDLE;
    if (KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_DEVICE_STATE;

    if (Prov->Version != NTASI_MCA_SGV2_VERSION ||
        Prov->Size != sizeof(*Prov) ||
        Prov->ParamsCrc == 0u ||
        Prov->Channels != State->Prof.SpkrSlots ||
        Prov->SampleRate != 48000u ||
        (Prov->UnitKind != NTASI_MCA_SGV2_UNIT_ATSP &&
         Prov->UnitKind != NTASI_MCA_SGV2_UNIT_SPP3 &&
         Prov->UnitKind != NTASI_MCA_SGV2_UNIT_LSM2)) {
        return STATUS_INVALID_PARAMETER;
    }

    WdfWaitLockAcquire(State->CtrlLock, NULL);
    if (State->AdtBoardValid &&
        RtlCompareMemory(Prov->Board, State->AdtBoard, NTASI_MCA_SGV2_BOARD_LEN) !=
            NTASI_MCA_SGV2_BOARD_LEN) {
        WdfWaitLockRelease(State->CtrlLock);
        return STATUS_ACCESS_DENIED;
    }

    WdfSpinLockAcquire(State->DmaLock);
    if (State->Sgv2.owner_token != 0u &&
        !ntasi_sgv2_is_owner(&State->Sgv2, OwnerToken)) {
        status = STATUS_ACCESS_DENIED;
    } else if (State->Sgv2.lease_active || State->AmpsOutputActive) {
        status = STATUS_SHARING_VIOLATION;
    } else {
        ntasi_sgv2_set_provisioned(&State->Sgv2, Prov->ParamsCrc, true);
        State->Sgv2ProvisionedUnit = Prov->UnitKind;
        status = STATUS_SUCCESS;
    }
    WdfSpinLockRelease(State->DmaLock);
    WdfWaitLockRelease(State->CtrlLock);
    return status;
}

NTSTATUS AppleAopT8152Sgv2SetCrossover(PNTASI_AOP_T8152_STATE State,
                                      uintptr_t OwnerToken,
                                      const NTASI_MCA_SGV2_CROSSOVER_REQ *Req)
{
    int rc;

    if (State == NULL || Req == NULL)
        return STATUS_INVALID_PARAMETER;
    if (OwnerToken == 0u)
        return STATUS_INVALID_HANDLE;
    if (Req->Version != NTASI_MCA_SGV2_VERSION || Req->Size != sizeof(*Req))
        return STATUS_INVALID_PARAMETER;

    WdfSpinLockAcquire(State->DmaLock);
    rc = ntasi_sgv2_set_crossover(&State->Sgv2, OwnerToken,
                                  (Req->Declared != 0u) ? true : false);
    WdfSpinLockRelease(State->DmaLock);
    return T8152Sgv2StatusToNt(rc);
}

NTSTATUS AppleAopT8152Sgv2RenewLease(PNTASI_AOP_T8152_STATE State,
                                    uintptr_t OwnerToken,
                                    const NTASI_MCA_SGV2_LEASE_REQ *Req,
                                    PNTASI_MCA_SGV2_LEASE_RESP Resp)
{
    ULONGLONG now;
    int rc;
    NTSTATUS status;
    NTSTATUS syncStatus;

    if (State == NULL || Req == NULL || Resp == NULL)
        return STATUS_INVALID_PARAMETER;
    if (OwnerToken == 0u)
        return STATUS_INVALID_HANDLE;
    if (KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_DEVICE_STATE;
    if (Req->Version != NTASI_MCA_SGV2_VERSION || Req->Size != sizeof(*Req))
        return STATUS_INVALID_PARAMETER;

    WdfWaitLockAcquire(State->CtrlLock, NULL);

    /* Re-read SpeakerAudible opt-in at PASSIVE_LEVEL so live changes take effect cleanly. */
    State->SpeakerAudibleReg = T8152ReadSpeakerAudibleRegistry(State->Device);

    WdfSpinLockAcquire(State->DmaLock);
    ntasi_sgv2_set_audible_opt_in(&State->Sgv2,
                                  T8152SpeakerOutputPermitted(State) != FALSE);
    now = T8152Now100ns();
    rc = ntasi_sgv2_renew(
        &State->Sgv2, OwnerToken, now, Req->LeaseMs,
        ((Req->Flags & NTASI_MCA_SGV2_LEASE_FLAG_AUDIBLE) != 0u) ? true : false,
        Req->ParamsCrc, Req->CeilingCentiDb);
    status = T8152Sgv2StatusToNt(rc);
    WdfSpinLockRelease(State->DmaLock);

    syncStatus = T8152Sgv2SyncHardwareLocked(State);
    if (!NT_SUCCESS(status)) {
        WdfWaitLockRelease(State->CtrlLock);
        return status;
    }
    if (!NT_SUCCESS(syncStatus)) {
        WdfWaitLockRelease(State->CtrlLock);
        return syncStatus;
    }

    WdfSpinLockAcquire(State->DmaLock);
    now = T8152Now100ns();
    RtlZeroMemory(Resp, sizeof(*Resp));
    Resp->Version = NTASI_MCA_SGV2_VERSION;
    Resp->Size = sizeof(*Resp);
    Resp->LeaseActive = ntasi_sgv2_render_lease_valid(&State->Sgv2, now) ? 1u : 0u;
    Resp->LeaseAudible = ntasi_sgv2_audible_permitted(&State->Sgv2, now) ? 1u : 0u;
    Resp->LeaseRemainingMs = ntasi_sgv2_remaining_ms(&State->Sgv2, now);
    Resp->ActiveCeilingCentiDb = Resp->LeaseAudible
        ? -(LONG)(ntasi_t8142_dvc_for_ceiling(State->Sgv2.granted_ceiling_cdb,
                                              State->EffectiveDvcFloor) * 50u)
        : NTASI_MCA_SGV2_DVC_MUTED_CDB;
    WdfSpinLockRelease(State->DmaLock);

    WdfWaitLockRelease(State->CtrlLock);
    return STATUS_SUCCESS;
}

NTSTATUS AppleAopT8152Sgv2ReleaseLease(PNTASI_AOP_T8152_STATE State, uintptr_t OwnerToken)
{
    int rc;
    NTSTATUS status;

    if (State == NULL || OwnerToken == 0u)
        return STATUS_INVALID_HANDLE;
    if (KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_DEVICE_STATE;

    WdfWaitLockAcquire(State->CtrlLock, NULL);
    WdfSpinLockAcquire(State->DmaLock);
    rc = ntasi_sgv2_release(&State->Sgv2, OwnerToken);
    WdfSpinLockRelease(State->DmaLock);
    status = T8152Sgv2StatusToNt(rc);
    if (NT_SUCCESS(status)) {
        (VOID)T8152Sgv2SyncHardwareLocked(State);
    }
    WdfWaitLockRelease(State->CtrlLock);
    return status;
}
