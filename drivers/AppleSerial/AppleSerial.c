/* SPDX-License-Identifier: MIT */
#include "AppleSerial.h"

/*
 * KMDF standard-serial-class driver for the Apple/Samsung S5L8900-lineage
 * debug UART, ACPI\APPL8900 (\_SB.COM0).
 *
 * DESIGN DECISION: this driver presents as a standard Windows serial port
 * (Class=Ports, SERIAL_* IOCTLs via GUID_DEVINTERFACE_COMPORT, a
 * \DosDevices\COMn symbolic link, and a HKLM\HARDWARE\DEVICEMAP\SERIALCOMM
 * entry) rather than a minimal custom device. The entire value of this
 * driver is that ordinary inbox/third-party serial consumers -- a terminal
 * emulator, a custom logging shim, EMS/SAC's own COM-port model if it is
 * ever pointed at this port -- work completely unmodified against
 * \\.\COM1. A private IOCTL surface would not buy anything: nothing in
 * this repository or on the target machine needs a *different* contract
 * than the one every Win32 program already expects from a COM port.
 *
 * WHAT THIS DOES NOT UNLOCK: kernel debugging (KD) over serial is bound
 * through ACPI DBG2 + kdcom.dll, and EMS/SAC's headless console
 * redirection is likewise configured by the boot loader/kernel directly
 * from that same debug-port descriptor -- both operate below the PnP/WDF
 * driver stack, using their own bit-banged UART access, long before this
 * (or any) miniport driver would load. This driver cannot bind, help, or
 * interfere with either path. What it unlocks is: once Windows has booted
 * far enough to start third-party drivers, \\.\COM1 becomes a real Win32
 * serial device for user-mode (or another kernel-mode) consumer. That is
 * useful in its own right (a live serial log/telemetry channel replacing
 * the current EL2-memory-read workflow) and it is also the first thing
 * that has ever exercised this UART's register semantics against real
 * hardware from Windows.
 *
 * SAM5250-vs-8900 -- SETTLED (see AppleSerialCore.h for the full
 * evidence): Asahi Linux's shipping `apple,s5l-uart` driver
 * (drivers/tty/serial/samsung_tty.c) reads UFSTAT with the plain raw-8900
 * field layout, no SAM5250 quirk. m1n1 `hv_vuart.c`'s "HACK HACK" question
 * is answered: no SAM5250 semantics are needed.
 *
 * GSIV 1198 -- NOT PROVEN DELIVERABLE (see AppleSerialCore.h for the full
 * evidence trail against HalExtAppleInterruptController.c and Mu's own
 * DISP.asl precedent). \_SB.COM0 publishes its interrupt as the raw
 * physical AIC line, unaliased -- unlike xHCI's proven low-GSIV-alias fix
 * for the identical problem. This driver therefore never depends on RX
 * interrupts alone: EvtDeviceD0Entry always also arms a periodic poll
 * timer (AppleSerialEvtRxPollTimer) that runs the exact same drain path
 * the ISR uses, so a working COM port does not require GSIV 1198 to ever
 * actually fire. See APPLE_SERIAL_RX_POLL_INTERVAL_MS_DEFAULT.
 */

#ifndef APPLE_SERIAL_ENABLE_DIAGNOSTICS
#define APPLE_SERIAL_ENABLE_DIAGNOSTICS 1
#endif

#if APPLE_SERIAL_ENABLE_DIAGNOSTICS
#define SERIAL_LOG(_level, _format, ...)                                    \
    KdPrintEx((DPFLTR_IHVDRIVER_ID, (_level),                               \
               "AppleSerial: " _format, __VA_ARGS__))
#else
#define SERIAL_LOG(_level, _format, ...) do { } while (0)
#endif

/* \_SB.COM0's default operating rate. Not a claim about a "correct"
 * hardware-mandated baud -- UBRDIV supports any rate -- just a sane
 * default until an app calls IOCTL_SERIAL_SET_BAUD_RATE. 115200 is the
 * universal serial-terminal default and is well inside the divider's
 * resolution (see AppleSerialCoreTests.c test_baud). */
#define APPLE_SERIAL_DEFAULT_BAUD 115200u

/* Bounded polling budgets for TX. m1n1 and AppleUartSerialPortLib both
 * busy-poll TX with no timeout at all (the only paths anything has run on
 * real hardware); this driver adds a bound purely so a wedged/absent UART
 * cannot hang a kernel thread forever. These are safety caps, not a
 * verified hardware timing constant. */
#define APPLE_SERIAL_POLL_STEP_US   20u
#define APPLE_SERIAL_TX_BYTE_BUDGET_US   250000u  /* ~250 ms per byte */
#define APPLE_SERIAL_TX_FLUSH_BUDGET_US  250000u

static const WCHAR AppleSerialDeviceName[] = L"\\Device\\AppleSerial0";
static const WCHAR AppleSerialSerialCommPath[] =
    L"\\Registry\\Machine\\HARDWARE\\DEVICEMAP\\SERIALCOMM";

static uint32_t
AppleSerialRead32(
    PAPPLE_SERIAL_CONTEXT Context,
    uint32_t Offset
    )
{
    return READ_REGISTER_ULONG((volatile ULONG *)(Context->Mmio.Base + Offset));
}

static VOID
AppleSerialWrite32(
    PAPPLE_SERIAL_CONTEXT Context,
    uint32_t Offset,
    uint32_t Value
    )
{
    WRITE_REGISTER_ULONG((volatile ULONG *)(Context->Mmio.Base + Offset), Value);
}

static VOID
AppleSerialStallUs(
    ULONG Microseconds
    )
{
    if (Microseconds < 1000u) {
        KeStallExecutionProcessor(Microseconds);
    } else {
        LARGE_INTEGER interval;

        interval.QuadPart = -((LONGLONG)Microseconds * 10LL);
        (void)KeDelayExecutionThread(KernelMode, FALSE, &interval);
    }
}

/* Busy-polls until `Predicate(Context)` is true or `BudgetUs` elapses.
 * Matches m1n1's uart_putbyte()/uart_flush() polling loops, just bounded. */
static BOOLEAN
AppleSerialPollUntilTxReady(
    PAPPLE_SERIAL_CONTEXT Context,
    ULONG BudgetUs
    )
{
    ULONG elapsed = 0;

    while (!apple_serial_tx_ready(AppleSerialRead32(Context, APPLE_SERIAL_REG_UTRSTAT))) {
        if (elapsed >= BudgetUs)
            return FALSE;
        AppleSerialStallUs(APPLE_SERIAL_POLL_STEP_US);
        elapsed += APPLE_SERIAL_POLL_STEP_US;
    }
    return TRUE;
}

static BOOLEAN
AppleSerialPollUntilTxIdle(
    PAPPLE_SERIAL_CONTEXT Context,
    ULONG BudgetUs
    )
{
    ULONG elapsed = 0;

    while (!apple_serial_tx_idle(AppleSerialRead32(Context, APPLE_SERIAL_REG_UTRSTAT))) {
        if (elapsed >= BudgetUs)
            return FALSE;
        AppleSerialStallUs(APPLE_SERIAL_POLL_STEP_US);
        elapsed += APPLE_SERIAL_POLL_STEP_US;
    }
    return TRUE;
}

/* Low-level UBRDIV program, used both by D0Entry bring-up and the
 * IOCTL_SERIAL_SET_BAUD_RATE handler. Does not check HardwareReady --
 * callers that run outside of D0Entry must check it themselves. */
static NTSTATUS
AppleSerialSetBaudRegister(
    PAPPLE_SERIAL_CONTEXT Context,
    ULONG Baud
    )
{
    uint32_t divider = apple_serial_ubrdiv(APPLE_SERIAL_CLOCK_HZ, (uint32_t)Baud);

    if (divider == UINT32_MAX)
        return STATUS_INVALID_PARAMETER;

    /* m1n1 uart_setbaud(): flush before reprogramming the divider so a
     * byte mid-flight is not corrupted by a data-rate change. */
    (void)AppleSerialPollUntilTxIdle(Context, APPLE_SERIAL_TX_FLUSH_BUDGET_US);
    AppleSerialWrite32(Context, APPLE_SERIAL_REG_UBRDIV, divider);
    Context->BaudRate = Baud;
    return STATUS_SUCCESS;
}

/* Synchronous, polled transmit -- the only TX path any known-good
 * implementation (m1n1, AppleUartSerialPortLib) has exercised on real
 * hardware. Always reports how much it actually wrote, so a bounded
 * timeout partway through a large buffer is still a well-formed partial
 * write rather than a silently lost tail. */
static NTSTATUS
AppleSerialTransmitBuffer(
    PAPPLE_SERIAL_CONTEXT Context,
    const UCHAR *Buffer,
    size_t Length,
    size_t *Written
    )
{
    size_t i;

    *Written = 0;
    if (!Context->HardwareReady)
        return STATUS_DEVICE_NOT_READY;

    for (i = 0; i < Length; i++) {
        if (!AppleSerialPollUntilTxReady(Context, APPLE_SERIAL_TX_BYTE_BUDGET_US))
            return *Written > 0 ? STATUS_SUCCESS : STATUS_IO_TIMEOUT;
        AppleSerialWrite32(Context, APPLE_SERIAL_REG_UTXH, Buffer[i]);
        (*Written)++;
        Context->BytesTransmitted++;
    }
    return STATUS_SUCCESS;
}

/*
 * Drains every ready byte out of the hardware RX FIFO into the software
 * ring, reading UERSTAT alongside URXH for each byte (Asahi Linux
 * s3c24xx_serial_rx_drain_fifo() ordering: UERSTAT then URXH), then
 * acknowledges whatever UTRSTAT interrupt-status bits are pending. Shared
 * verbatim by AppleSerialEvtInterruptIsr (already running synchronized at
 * DIRQL against this WDFINTERRUPT) and AppleSerialEvtRxPollTimer (which
 * must take WdfInterruptAcquireLock itself before calling this) -- see the
 * GSIV 1198 note at the top of this file for why both paths exist. Callers
 * are responsible for their own synchronization; this function assumes it
 * is already held. Returns the number of bytes received, so a caller can
 * decide whether to try completing a pending read.
 */
static size_t
AppleSerialDrainRxLocked(
    PAPPLE_SERIAL_CONTEXT Context
    )
{
    size_t received = 0;
    uint32_t pending;
    int guard;

    if (!Context->HardwareReady)
        return 0;

    /*
     * Bounded, not "while ready forever": a wedged/misbehaving UART must
     * not be able to hang the ISR or the poll timer. 256 is generous
     * headroom over the 16-byte hardware FIFO for one drain pass.
     */
    for (guard = 0; guard < 256; guard++) {
        uint32_t status = AppleSerialRead32(Context, APPLE_SERIAL_REG_UTRSTAT);
        uint32_t uerstat;
        uint8_t byte;

        if (!apple_serial_rx_ready(status))
            break;

        uerstat = AppleSerialRead32(Context, APPLE_SERIAL_REG_UERSTAT);
        byte = (uint8_t)(AppleSerialRead32(Context, APPLE_SERIAL_REG_URXH) & 0xFFu);

        if (apple_serial_uerstat_overrun(uerstat))
            Context->RxHardwareOverruns++;
        if (apple_serial_uerstat_frame(uerstat))
            Context->FramingErrors++;
        if (apple_serial_uerstat_break(uerstat))
            Context->BreakCount++;

        if (!apple_serial_ring_push(&Context->RxRing, byte)) {
            Context->RxSoftwareOverruns++;
            /* Still counted as received/drained below: leaving it in the
             * hardware FIFO would keep the interrupt line asserted (when
             * it fires at all) and starve every other line sharing this
             * AIC/GIC distributor. Dropping the oldest-unread software
             * byte is the documented tradeoff of a fixed-size ring. */
        }
        Context->BytesReceived++;
        received++;
    }

    /* Ack whatever is pending regardless of whether this pass received a
     * byte -- the poll-timer path in particular may run when the
     * interrupt (if it ever fires at all) already latched a sticky bit
     * this drain's FIFO read raced past. */
    pending = apple_serial_irq_status(AppleSerialRead32(Context, APPLE_SERIAL_REG_UTRSTAT));
    if (pending != 0) {
        AppleSerialWrite32(Context, APPLE_SERIAL_REG_UTRSTAT,
                           apple_serial_irq_clear_value(pending));
    }
    return received;
}

/*
 * Called from both the ISR's DPC and the RX poll-timer fallback whenever
 * data has just been drained into the ring: if a read is pending AND ring
 * data is available, try to WIN the pending_read_take() race and complete
 * it. If the FSM says take() fails, D0Exit/cancel/timeout already claimed
 * this request first -- do not touch it. See AppleSerialCore.h
 * apple_serial_pending_read_t for the race this arbitrates and
 * tests/AppleSerialCoreTests.c test_pending_read_fsm for its coverage.
 */
static VOID
AppleSerialCompletePendingRead(
    PAPPLE_SERIAL_CONTEXT Context,
    BOOLEAN StopTimer
    )
{
    WDFREQUEST request = NULL;
    PUCHAR buffer = NULL;
    size_t length = 0;
    size_t copied = 0;
    NTSTATUS status;

    WdfSpinLockAcquire(Context->PendingReadLock);
    WdfInterruptAcquireLock(Context->Interrupt);
    if (apple_serial_ring_count(&Context->RxRing) > 0 &&
        apple_serial_pending_read_take(&Context->PendingReadState)) {
        request = Context->PendingReadRequest;
        buffer = Context->PendingReadBuffer;
        length = Context->PendingReadLength;
        copied = apple_serial_ring_pop_many(&Context->RxRing, buffer, length);
        Context->PendingReadRequest = NULL;
        if (StopTimer)
            WdfTimerStop(Context->ReadTimeoutTimer, FALSE);
    }
    WdfInterruptReleaseLock(Context->Interrupt);

    if (request == NULL) {
        WdfSpinLockRelease(Context->PendingReadLock);
        return;
    }

    status = WdfRequestUnmarkCancelable(request);
    WdfSpinLockRelease(Context->PendingReadLock);
    if (status == STATUS_CANCELLED) {
        /* Cancellation owns completion. PendingReadLock prevented its
         * callback from completing before UnmarkCancelable; after releasing
         * the lock, this path must never touch that request again. */
        return;
    }
    WdfRequestCompleteWithInformation(request, STATUS_SUCCESS, copied);
}

NTSTATUS
DriverEntry(
    PDRIVER_OBJECT DriverObject,
    PUNICODE_STRING RegistryPath
    )
{
    WDF_DRIVER_CONFIG config;

    WDF_DRIVER_CONFIG_INIT(&config, AppleSerialEvtDeviceAdd);
    return WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES,
                           &config, WDF_NO_HANDLE);
}

/* Reads the `PortName` value the INF's AddReg (see AppleSerial.inx,
 * AppleSerial_PortName) writes under this device's hardware key. Falls
 * back to APPLE_SERIAL_DEFAULT_PORT_NAME ("COM1") if it is somehow
 * missing -- \_SB.COM0 is the only UART ACPI publishes on this platform,
 * so a single fixed fallback is a reasonable, clearly-documented default
 * rather than a guess. */
static NTSTATUS
AppleSerialResolvePortName(
    WDFDEVICE Device,
    PAPPLE_SERIAL_CONTEXT Context
    )
{
    DECLARE_CONST_UNICODE_STRING(valueName, L"PortName");
    DECLARE_CONST_UNICODE_STRING(defaultName, APPLE_SERIAL_DEFAULT_PORT_NAME);
    WDFKEY key;
    NTSTATUS status;

    RtlInitEmptyUnicodeString(&Context->PortName, Context->PortNameBuffer,
                              sizeof(Context->PortNameBuffer));

    status = WdfDeviceOpenRegistryKey(Device, PLUGPLAY_REGKEY_DEVICE, KEY_READ,
                                      WDF_NO_OBJECT_ATTRIBUTES, &key);
    if (NT_SUCCESS(status)) {
        status = WdfRegistryQueryUnicodeString(key, &valueName, NULL,
                                               &Context->PortName);
        WdfRegistryClose(key);
    }
    if (!NT_SUCCESS(status) || Context->PortName.Length == 0) {
        SERIAL_LOG(DPFLTR_WARNING_LEVEL,
                   "stage=port-name PortName registry value missing "
                   "(status=%08lX); defaulting to COM1\n", (ULONG)status);
        RtlCopyUnicodeString(&Context->PortName, &defaultName);
        status = STATUS_SUCCESS;
    }
    /* Defensive NUL terminator: PortNameBuffer always has room (16 WCHARs
     * comfortably covers "COM" + up to 5 digits), and RtlWriteRegistryValue
     * below is handed Length + sizeof(WCHAR) on the assumption one is
     * present immediately after the string content. */
    if (Context->PortName.Length + sizeof(WCHAR) <= Context->PortName.MaximumLength)
        Context->PortName.Buffer[Context->PortName.Length / sizeof(WCHAR)] = L'\0';
    return status;
}

/* Publishes the COM-port identity every standard Win32 serial consumer
 * relies on: a \DosDevices\COMn symlink and the
 * HKLM\HARDWARE\DEVICEMAP\SERIALCOMM entry that lets apps enumerate
 * available ports. The device interface (GUID_DEVINTERFACE_COMPORT) is
 * registered separately in AppleSerialEvtDeviceAdd. This does not set the
 * newer DEVPKEY_DeviceInterface_Serial_PortName device-interface property
 * -- the port fully opens and functions as COM1 without it, but Device
 * Manager's friendly-name "(COM1)" suffix may not appear. Documented gap,
 * not a functional one. */
static NTSTATUS
AppleSerialRegisterComPort(
    WDFDEVICE Device,
    PAPPLE_SERIAL_CONTEXT Context
    )
{
    WCHAR linkBuffer[32];
    UNICODE_STRING symbolicLink;
    DECLARE_CONST_UNICODE_STRING(dosDevicesPrefix, L"\\DosDevices\\");
    UNICODE_STRING deviceName;
    NTSTATUS status;

    RtlInitEmptyUnicodeString(&symbolicLink, linkBuffer, sizeof(linkBuffer));
    status = RtlAppendUnicodeStringToString(&symbolicLink, &dosDevicesPrefix);
    if (NT_SUCCESS(status))
        status = RtlAppendUnicodeStringToString(&symbolicLink, &Context->PortName);
    if (!NT_SUCCESS(status)) {
        SERIAL_LOG(DPFLTR_ERROR_LEVEL,
                   "stage=com-register symlink build failed status=%08lX\n",
                   (ULONG)status);
        return status;
    }

    status = WdfDeviceCreateSymbolicLink(Device, &symbolicLink);
    if (!NT_SUCCESS(status)) {
        SERIAL_LOG(DPFLTR_ERROR_LEVEL,
                   "stage=com-register WdfDeviceCreateSymbolicLink failed "
                   "status=%08lX\n", (ULONG)status);
        return status;
    }

    RtlInitUnicodeString(&deviceName, AppleSerialDeviceName);
    status = RtlWriteRegistryValue(RTL_REGISTRY_ABSOLUTE, AppleSerialSerialCommPath,
                                   AppleSerialDeviceName, REG_SZ,
                                   Context->PortName.Buffer,
                                   Context->PortName.Length + sizeof(WCHAR));
    if (NT_SUCCESS(status)) {
        Context->SerialCommRegistered = TRUE;
    } else {
        SERIAL_LOG(DPFLTR_WARNING_LEVEL,
                   "stage=com-register SERIALCOMM registry write failed "
                   "status=%08lX (symlink still published)\n", (ULONG)status);
        status = STATUS_SUCCESS; /* the symlink alone is enough to open the port */
    }

    SERIAL_LOG(DPFLTR_INFO_LEVEL, "stage=com-register port=%wZ device=%ws\n",
               &Context->PortName, AppleSerialDeviceName);
    return status;
}

static ULONG
AppleSerialReadParameterUlong(
    WDFKEY Key,
    PCWSTR Name,
    ULONG DefaultValue
    )
{
    UNICODE_STRING valueName;
    ULONG value;

    RtlInitUnicodeString(&valueName, Name);
    if (!NT_SUCCESS(WdfRegistryQueryULong(Key, &valueName, &value)))
        return DefaultValue;
    return value;
}

/* Loads `Parameters\RxPollIntervalMs` (see AppleSerial.inx AddReg and the
 * provenance note on APPLE_SERIAL_RX_POLL_INTERVAL_MS_DEFAULT in
 * AppleSerial.h). 0 explicitly disables the poll fallback; any other value
 * outside [MIN, MAX] is rejected in favor of the default rather than
 * silently clamped, so a typo in the registry cannot produce a surprising
 * poll rate. */
static VOID
AppleSerialLoadParameters(
    WDFDRIVER Driver,
    PAPPLE_SERIAL_CONTEXT Context
    )
{
    WDFKEY key = NULL;
    ULONG pollMs;

    Context->RxPollIntervalMs = APPLE_SERIAL_RX_POLL_INTERVAL_MS_DEFAULT;
    if (!NT_SUCCESS(WdfDriverOpenParametersRegistryKey(
            Driver, KEY_READ, WDF_NO_OBJECT_ATTRIBUTES, &key)))
        return;

    pollMs = AppleSerialReadParameterUlong(
        key, L"RxPollIntervalMs", APPLE_SERIAL_RX_POLL_INTERVAL_MS_DEFAULT);
    if (pollMs == 0 ||
        (pollMs >= APPLE_SERIAL_RX_POLL_INTERVAL_MS_MIN &&
         pollMs <= APPLE_SERIAL_RX_POLL_INTERVAL_MS_MAX))
        Context->RxPollIntervalMs = pollMs;
    WdfRegistryClose(key);
    SERIAL_LOG(DPFLTR_INFO_LEVEL, "stage=parameters rx-poll-interval-ms=%lu\n",
               Context->RxPollIntervalMs);
}

VOID
AppleSerialEvtDeviceContextCleanup(
    WDFOBJECT Object
    )
{
    WDFDEVICE device = (WDFDEVICE)Object;
    PAPPLE_SERIAL_CONTEXT context = AppleSerialGetContext(device);

    if (context->SerialCommRegistered) {
        (void)RtlDeleteRegistryValue(RTL_REGISTRY_ABSOLUTE,
                                     AppleSerialSerialCommPath,
                                     AppleSerialDeviceName);
        context->SerialCommRegistered = FALSE;
    }
}

NTSTATUS
AppleSerialEvtDeviceAdd(
    WDFDRIVER Driver,
    PWDFDEVICE_INIT DeviceInit
    )
{
    WDF_OBJECT_ATTRIBUTES attributes;
    WDF_PNPPOWER_EVENT_CALLBACKS callbacks;
    WDF_IO_QUEUE_CONFIG queueConfig;
    WDF_INTERRUPT_CONFIG interruptConfig;
    WDF_TIMER_CONFIG timerConfig;
    WDF_OBJECT_ATTRIBUTES timerAttributes;
    UNICODE_STRING deviceName;
    PAPPLE_SERIAL_CONTEXT context;
    WDFDEVICE device;
    NTSTATUS status;

    WdfDeviceInitSetIoType(DeviceInit, WdfDeviceIoBuffered);

    RtlInitUnicodeString(&deviceName, AppleSerialDeviceName);
    status = WdfDeviceInitAssignName(DeviceInit, &deviceName);
    if (!NT_SUCCESS(status))
        return status;

    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&callbacks);
    callbacks.EvtDevicePrepareHardware = AppleSerialEvtPrepareHardware;
    callbacks.EvtDeviceReleaseHardware = AppleSerialEvtReleaseHardware;
    callbacks.EvtDeviceD0Entry = AppleSerialEvtD0Entry;
    callbacks.EvtDeviceD0Exit = AppleSerialEvtD0Exit;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &callbacks);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes, APPLE_SERIAL_CONTEXT);
    attributes.EvtCleanupCallback = AppleSerialEvtDeviceContextCleanup;
    status = WdfDeviceCreate(&DeviceInit, &attributes, &device);
    if (!NT_SUCCESS(status))
        return status;

    context = AppleSerialGetContext(device);
    RtlZeroMemory(context, sizeof(*context));
    context->Device = device;
    context->BaudRate = APPLE_SERIAL_DEFAULT_BAUD;
    context->LineControl.WordLength = 8;
    context->LineControl.Parity = 0;   /* NO_PARITY */
    context->LineControl.StopBits = 0; /* STOP_BIT_1 */
    context->Chars.XonChar = 0x11;     /* DC1, conventional default */
    context->Chars.XoffChar = 0x13;    /* DC3, conventional default */
    apple_serial_ring_init(&context->RxRing, context->RxRingStorage,
                           sizeof(context->RxRingStorage));
    apple_serial_ring_init(&context->TxRing, context->TxRingStorage,
                           sizeof(context->TxRingStorage));
    apple_serial_pending_read_init(&context->PendingReadState);
    KeInitializeSpinLock(&context->WaitMaskLock);
    AppleSerialLoadParameters(Driver, context);

    status = AppleSerialResolvePortName(device, context);
    if (!NT_SUCCESS(status))
        return status;

    status = WdfDeviceCreateDeviceInterface(device, &GUID_DEVINTERFACE_COMPORT, NULL);
    if (!NT_SUCCESS(status))
        return status;

    WDF_OBJECT_ATTRIBUTES_INIT(&timerAttributes);
    timerAttributes.ParentObject = device;
    status = WdfSpinLockCreate(&timerAttributes, &context->PendingReadLock);
    if (!NT_SUCCESS(status))
        return status;

    status = AppleSerialRegisterComPort(device, context);
    if (!NT_SUCCESS(status))
        return status;

    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&queueConfig, WdfIoQueueDispatchParallel);
    queueConfig.EvtIoRead = AppleSerialEvtIoRead;
    queueConfig.EvtIoWrite = AppleSerialEvtIoWrite;
    queueConfig.EvtIoDeviceControl = AppleSerialEvtIoDeviceControl;
    status = WdfIoQueueCreate(device, &queueConfig, WDF_NO_OBJECT_ATTRIBUTES,
                              WDF_NO_HANDLE);
    if (!NT_SUCCESS(status))
        return status;

    WDF_IO_QUEUE_CONFIG_INIT(&queueConfig, WdfIoQueueDispatchManual);
    queueConfig.PowerManaged = WdfFalse;
    status = WdfIoQueueCreate(device, &queueConfig, WDF_NO_OBJECT_ATTRIBUTES,
                              &context->WaitMaskQueue);
    if (!NT_SUCCESS(status))
        return status;

    /* m1n1 hv_xfer bulk channel: its own sequential PASSIVE_LEVEL queue plus a
     * second symbolic link. Deliberately not error-checked -- it returns void
     * and sets HvXfer.Available itself, because a failure to create a
     * diagnostic side channel must never stop this UART from starting. */
    AppleHvXferInit(device, &context->HvXfer);

    WDF_INTERRUPT_CONFIG_INIT(&interruptConfig, AppleSerialEvtInterruptIsr,
                              AppleSerialEvtInterruptDpc);
    status = WdfInterruptCreate(device, &interruptConfig, WDF_NO_OBJECT_ATTRIBUTES,
                                &context->Interrupt);
    if (!NT_SUCCESS(status))
        return status;

    WDF_OBJECT_ATTRIBUTES_INIT(&timerAttributes);
    timerAttributes.ParentObject = device;
    WDF_TIMER_CONFIG_INIT(&timerConfig, AppleSerialEvtReadTimeout);
    timerConfig.AutomaticSerialization = TRUE;
    status = WdfTimerCreate(&timerConfig, &timerAttributes, &context->ReadTimeoutTimer);
    if (!NT_SUCCESS(status))
        return status;

    /* RX poll-fallback timer: see the GSIV 1198 note at the top of this
     * file. Created unconditionally (cheap); only actually started in
     * D0Entry, and only if RxPollIntervalMs != 0. */
    WDF_OBJECT_ATTRIBUTES_INIT(&timerAttributes);
    timerAttributes.ParentObject = device;
    WDF_TIMER_CONFIG_INIT_PERIODIC(&timerConfig, AppleSerialEvtRxPollTimer,
                                   (LONG)context->RxPollIntervalMs);
    timerConfig.AutomaticSerialization = TRUE;
    return WdfTimerCreate(&timerConfig, &timerAttributes, &context->RxPollTimer);
}

/* {6fe69556-704a-47a0-8f24-c28d936fda47} GUID_CONSOLE_DISPLAY_STATE */
static const GUID kSerialGuidConsoleDisplayState = {
    0x6fe69556u, 0x704au, 0x47a0u,
    { 0x8fu, 0x24u, 0xc2u, 0x8du, 0x93u, 0x6fu, 0xdau, 0x47u }
};

static NTSTATUS
AppleSerialDisplayStateCallback(
    _In_ LPCGUID SettingGuid,
    _In_reads_bytes_(ValueLength) PVOID Value,
    _In_ ULONG ValueLength,
    _Inout_opt_ PVOID Context
    )
{
    PAPPLE_SERIAL_CONTEXT context = (PAPPLE_SERIAL_CONTEXT)Context;
    LONG off;
    LONG prev;

    if (context == NULL || SettingGuid == NULL || Value == NULL ||
        ValueLength < sizeof(ULONG))
        return STATUS_SUCCESS;
    if (!RtlEqualMemory(SettingGuid, &kSerialGuidConsoleDisplayState, sizeof(GUID)))
        return STATUS_SUCCESS;

    off = (*(const ULONG *)Value == 0u) ? 1 : 0;
    prev = InterlockedExchange(&context->DisplayOff, off);
    if (context->RxPollTimer == NULL)
        return STATUS_SUCCESS;

    if (off != 0) {
        WdfTimerStop(context->RxPollTimer, FALSE);
    } else if (prev != 0 && context->HardwareReady &&
               context->RxPollIntervalMs != 0) {
        (void)WdfTimerStart(context->RxPollTimer,
                            -((LONGLONG)context->RxPollIntervalMs * 10000LL));
    }
    return STATUS_SUCCESS;
}

NTSTATUS
AppleSerialEvtPrepareHardware(
    WDFDEVICE Device,
    WDFCMRESLIST ResourcesRaw,
    WDFCMRESLIST ResourcesTranslated
    )
{
    PAPPLE_SERIAL_CONTEXT context = AppleSerialGetContext(Device);
    ULONG count = WdfCmResourceListGetCount(ResourcesTranslated);
    ULONG interruptResources = 0;
    ULONG index;
    NTSTATUS status = STATUS_SUCCESS;

    UNREFERENCED_PARAMETER(ResourcesRaw);
    context->HardwareReady = FALSE;
    RtlZeroMemory(&context->Mmio, sizeof(context->Mmio));

    /* \_SB.COM0's _CRS publishes one QWordMemory descriptor (0x39b200000,
     * length 0x1000). It USED to also publish an Interrupt descriptor (GSIV
     * 1198), but that GSIV is unroutable on this platform: the GICv3 carrier
     * registers SPIs [32, 1024) and the architecture caps SPI at 1019, so 1198
     * falls in the reserved gap. The identical situation on XHC1 (GSIV 1274)
     * produced CM_PROB_NORMAL_CONFLICT, and the proven fix there was removing
     * the Interrupt descriptor. Mu therefore no longer publishes one for COM0.
     *
     * The interrupt is not needed: TX is synchronous polled, and RX runs off
     * RxPollTimer (see AppleSerialCreateRxPollTimer above). So accept zero
     * interrupt descriptors, and only reject MORE than one -- which would mean
     * the _CRS is not what we think it is. */
    for (index = 0; index < count; index++) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR descriptor =
            WdfCmResourceListGetDescriptor(ResourcesTranslated, index);

        if (descriptor == NULL)
            continue;
        if (descriptor->Type == CmResourceTypeInterrupt) {
            interruptResources++;
            continue;
        }
        if (descriptor->Type != CmResourceTypeMemory || context->Mmio.Base != NULL)
            continue;
        if (descriptor->u.Memory.Length < APPLE_SERIAL_MMIO_LENGTH) {
            SERIAL_LOG(DPFLTR_ERROR_LEVEL,
                       "stage=resources memory window too small: 0x%lx < 0x%x\n",
                       descriptor->u.Memory.Length, APPLE_SERIAL_MMIO_LENGTH);
            status = STATUS_DEVICE_CONFIGURATION_ERROR;
            goto Exit;
        }

        context->Mmio.Length = descriptor->u.Memory.Length;
        context->Mmio.Base = MmMapIoSpaceEx(descriptor->u.Memory.Start,
                                            descriptor->u.Memory.Length,
                                            PAGE_READWRITE | PAGE_NOCACHE);
        status = context->Mmio.Base != NULL ? STATUS_SUCCESS :
            STATUS_INSUFFICIENT_RESOURCES;
        SERIAL_LOG(NT_SUCCESS(status) ? DPFLTR_INFO_LEVEL : DPFLTR_ERROR_LEVEL,
                   "stage=resources PA=%08lx:%08lx length=0x%lx status=%08lX\n",
                   descriptor->u.Memory.Start.HighPart,
                   descriptor->u.Memory.Start.LowPart,
                   descriptor->u.Memory.Length, (ULONG)status);
        if (!NT_SUCCESS(status))
            goto Exit;
    }

    if (context->Mmio.Base == NULL || interruptResources > 1) {
        SERIAL_LOG(DPFLTR_ERROR_LEVEL,
                   "stage=resources missing resources mmio=%u "
                   "interrupt-count=%lu\n", context->Mmio.Base != NULL,
                   interruptResources);
        status = STATUS_DEVICE_CONFIGURATION_ERROR;
        goto Exit;
    }
    if (interruptResources == 0) {
        SERIAL_LOG(DPFLTR_INFO_LEVEL,
                   "stage=resources no interrupt assigned; running polled "
                   "(expected: COM0's unroutable GSIV 1198 was removed)\n");
    }

Exit:
    if (NT_SUCCESS(status) && context->DisplayStateHandle == NULL) {
        if (!NT_SUCCESS(PoRegisterPowerSettingCallback(
                WdfDeviceWdmGetDeviceObject(Device),
                &kSerialGuidConsoleDisplayState,
                AppleSerialDisplayStateCallback,
                context,
                &context->DisplayStateHandle))) {
            context->DisplayStateHandle = NULL;
        }
    }
    if (!NT_SUCCESS(status) && context->Mmio.Base != NULL) {
        MmUnmapIoSpace(context->Mmio.Base, context->Mmio.Length);
        context->Mmio.Base = NULL;
        context->Mmio.Length = 0;
    }
    return status;
}

NTSTATUS
AppleSerialEvtReleaseHardware(
    WDFDEVICE Device,
    WDFCMRESLIST ResourcesTranslated
    )
{
    PAPPLE_SERIAL_CONTEXT context = AppleSerialGetContext(Device);

    UNREFERENCED_PARAMETER(ResourcesTranslated);
    context->HardwareReady = FALSE;
    if (context->DisplayStateHandle != NULL) {
        PoUnregisterPowerSettingCallback(context->DisplayStateHandle);
        context->DisplayStateHandle = NULL;
    }
    if (context->RxPollTimer != NULL)
        WdfTimerStop(context->RxPollTimer, TRUE);
    if (context->Mmio.Base != NULL) {
        MmUnmapIoSpace(context->Mmio.Base, context->Mmio.Length);
        context->Mmio.Base = NULL;
        context->Mmio.Length = 0;
    }
    /* The hv_xfer queue is power-managed, so the framework has already drained
     * and stopped it by the time this runs: no command can be in flight, and
     * the teardown order (RESET_WINDOW, free the buffer, unmap the doorbell)
     * needs no lock. Doing it here rather than in the context cleanup means
     * EL2 stops pointing at this driver's buffer while the driver is still
     * loaded. */
    AppleHvXferTeardown(&context->HvXfer);
    return STATUS_SUCCESS;
}

NTSTATUS
AppleSerialEvtD0Entry(
    WDFDEVICE Device,
    WDF_POWER_DEVICE_STATE PreviousState
    )
{
    PAPPLE_SERIAL_CONTEXT context = AppleSerialGetContext(Device);
    NTSTATUS status;

    UNREFERENCED_PARAMETER(PreviousState);

    apple_serial_ring_reset(&context->RxRing);
    apple_serial_ring_reset(&context->TxRing);

    status = AppleSerialSetBaudRegister(context, context->BaudRate);
    if (!NT_SUCCESS(status)) {
        SERIAL_LOG(DPFLTR_ERROR_LEVEL,
                   "stage=d0-entry baud program failed baud=%lu status=%08lX\n",
                   context->BaudRate, (ULONG)status);
        return status;
    }

    /* Clear stale sticky interrupt-status bits (Linux ALL_FLAGS, matching
     * apple_s5l_serial_startup() exactly: GENMASK(9,3), not just the two
     * bit groups this driver acks per-interrupt) before enabling RX
     * interrupts. */
    AppleSerialWrite32(context, APPLE_SERIAL_REG_UTRSTAT,
                       APPLE_SERIAL_UTRSTAT_ALL_FLAGS);
    AppleSerialWrite32(context, APPLE_SERIAL_REG_UCON,
                       apple_serial_build_ucon(TRUE));

    context->HardwareReady = TRUE;

    /* Always also poll: GSIV 1198 is not proven deliverable (see the note
     * at the top of this file). RxPollIntervalMs == 0 is the explicit
     * opt-out via Parameters\RxPollIntervalMs. */
    if (context->RxPollIntervalMs != 0 &&
        InterlockedCompareExchange(&context->DisplayOff, 0, 0) == 0) {
        (void)WdfTimerStart(context->RxPollTimer,
                            -((LONGLONG)context->RxPollIntervalMs * 10000LL));
    }

    SERIAL_LOG(DPFLTR_INFO_LEVEL,
               "stage=d0-entry ready baud=%lu port=%wZ rx-poll-interval-ms=%lu\n",
               context->BaudRate, &context->PortName, context->RxPollIntervalMs);
    return STATUS_SUCCESS;
}

static VOID
AppleSerialCompleteWaitOnMask(
    PAPPLE_SERIAL_CONTEXT Context,
    ULONG EventBits,
    BOOLEAN ForceZero
    )
{
    WDFREQUEST waitReq = NULL;
    KIRQL oldIrql;
    ULONG fired = 0;

    if (Context->WaitMaskQueue == NULL)
        return;

    KeAcquireSpinLock(&Context->WaitMaskLock, &oldIrql);
    if (ForceZero) {
        fired = 0;
        (void)WdfIoQueueRetrieveNextRequest(Context->WaitMaskQueue, &waitReq);
    } else {
        fired = EventBits & Context->WaitMask;
        if (fired != 0)
            (void)WdfIoQueueRetrieveNextRequest(Context->WaitMaskQueue, &waitReq);
    }
    KeReleaseSpinLock(&Context->WaitMaskLock, oldIrql);

    if (waitReq != NULL) {
        PULONG out = NULL;
        NTSTATUS st = WdfRequestRetrieveOutputBuffer(waitReq, sizeof(*out),
                                                     (PVOID *)&out, NULL);
        if (NT_SUCCESS(st) && out != NULL) {
            *out = fired;
            WdfRequestCompleteWithInformation(waitReq, STATUS_SUCCESS, sizeof(*out));
        } else {
            WdfRequestComplete(waitReq, NT_SUCCESS(st) ? STATUS_BUFFER_TOO_SMALL : st);
        }
    }
}

NTSTATUS
AppleSerialEvtD0Exit(
    WDFDEVICE Device,
    WDF_POWER_DEVICE_STATE TargetState
    )
{
    PAPPLE_SERIAL_CONTEXT context = AppleSerialGetContext(Device);
    WDFREQUEST pendingRequest = NULL;
    NTSTATUS status;

    UNREFERENCED_PARAMETER(TargetState);

    /* Stop the poll fallback before anything else -- it independently
     * takes the interrupt lock and touches MMIO, so it must not still be
     * armed while HardwareReady flips false below. Wait=FALSE: this may
     * run at an IRQL where blocking for the timer's DPC to finish is not
     * guaranteed safe, and the drain path is idempotent/lock-guarded
     * regardless. */
    WdfTimerStop(context->RxPollTimer, FALSE);

    if (context->HardwareReady) {
        /* Best-effort: fall back to poll-only mode and re-latch the full
         * sticky-flag clear before leaving D0, matching Linux's
         * apple_s5l_serial_shutdown() ordering. If this is a
         * surprise-remove path the MMIO window may already be gone;
         * HardwareReady guards every register touch. */
        AppleSerialWrite32(context, APPLE_SERIAL_REG_UCON,
                           apple_serial_build_ucon(FALSE));
        AppleSerialWrite32(context, APPLE_SERIAL_REG_UTRSTAT,
                           APPLE_SERIAL_UTRSTAT_ALL_FLAGS);
    }
    context->HardwareReady = FALSE;

    /*
     * A blocking read parked outside the WDF queue (WdfRequestMarkCancelableEx)
     * is not automatically drained by the power framework's queue-stop
     * machinery; fail it explicitly here so D0 exit cannot leave an
     * un-completable IRP behind. Ownership of "may I complete this
     * request" is arbitrated by the PendingReadState FSM
     * (apple_serial_pending_read_take) exactly the same way the DPC/poll
     * timer/timeout/cancel paths are -- see test_pending_read_fsm in
     * tests/AppleSerialCoreTests.c for the race this covers (D0Exit vs.
     * a concurrent data-arrival/timeout/cancel all trying to complete the
     * same request). The WDF plumbing itself (WdfRequestUnmarkCancelable,
     * actual completion) remains UNVERIFIED against a real PnP power
     * transition -- no WDF runtime available to exercise it on host.
     */
    WdfSpinLockAcquire(context->PendingReadLock);
    WdfInterruptAcquireLock(context->Interrupt);
    if (apple_serial_pending_read_take(&context->PendingReadState)) {
        pendingRequest = context->PendingReadRequest;
        context->PendingReadRequest = NULL;
        WdfTimerStop(context->ReadTimeoutTimer, FALSE);
    }
    WdfInterruptReleaseLock(context->Interrupt);

    if (pendingRequest != NULL) {
        status = WdfRequestUnmarkCancelable(pendingRequest);
        WdfSpinLockRelease(context->PendingReadLock);
        if (status != STATUS_CANCELLED)
            WdfRequestComplete(pendingRequest, STATUS_DEVICE_NOT_READY);
    } else {
        WdfSpinLockRelease(context->PendingReadLock);
    }
    AppleSerialCompleteWaitOnMask(context, 0, TRUE);

    SERIAL_LOG(DPFLTR_INFO_LEVEL,
               "stage=d0-exit tx=%lu rx=%lu rx-sw-overrun=%lu "
               "rx-hw-overrun=%lu frame-errors=%lu break=%lu irqs=%lu "
               "spurious=%lu poll-fires=%lu poll-bytes=%lu\n",
               context->BytesTransmitted, context->BytesReceived,
               context->RxSoftwareOverruns, context->RxHardwareOverruns,
               context->FramingErrors, context->BreakCount,
               context->InterruptsHandled, context->SpuriousInterrupts,
               context->PollTimerFires, context->PollTimerBytesReceived);
    return STATUS_SUCCESS;
}

BOOLEAN
AppleSerialEvtInterruptIsr(
    WDFINTERRUPT Interrupt,
    ULONG MessageId
    )
{
    WDFDEVICE device = WdfInterruptGetDevice(Interrupt);
    PAPPLE_SERIAL_CONTEXT context = AppleSerialGetContext(device);
    uint32_t utrstat;
    uint32_t pending;

    UNREFERENCED_PARAMETER(MessageId);

    if (!context->HardwareReady)
        return FALSE;

    utrstat = AppleSerialRead32(context, APPLE_SERIAL_REG_UTRSTAT);
    pending = apple_serial_irq_status(utrstat);
    if (pending == 0 && !apple_serial_rx_ready(utrstat)) {
        context->SpuriousInterrupts++;
        return FALSE;
    }

    /*
     * Drain and deassert here, at DIRQL -- not in the DPC. A level
     * interrupt must not be left asserted waiting for a passive/DPC
     * poller (see the source-level contract, "A level interrupt cannot wait
     * for a passive poller"): AppleSerialDrainRxLocked() pulls every
     * ready byte out of URXH and clears the sticky UTRSTAT bits before
     * this ISR returns, so the line is deasserted before HAL EOI
     * regardless of when the queued DPC actually runs. Safe to call
     * without an explicit WdfInterruptAcquireLock here: KMDF's
     * AutomaticSerialization already synchronizes the ISR against every
     * other Evt* callback of this same WDFINTERRUPT (the DPC) at the
     * interrupt's own IRQL; code outside those callbacks (EvtIoRead,
     * D0Exit, the poll timer) must and does take the lock explicitly.
     */
    (void)AppleSerialDrainRxLocked(context);

    context->InterruptsHandled++;
    (void)WdfInterruptQueueDpcForIsr(Interrupt);
    return TRUE;
}

/*
 * RX poll-fallback: unconditionally armed in D0 (see the GSIV 1198 note at
 * the top of this file) at Parameters\RxPollIntervalMs. Runs the identical
 * drain path the ISR uses, so it is a correctness fallback rather than a
 * second implementation to keep in sync -- and PollTimerBytesReceived vs.
 * InterruptsHandled/BytesReceived (see IOCTL_SERIAL_GET_STATS) is the
 * on-hardware signal for whether GSIV 1198 is actually contributing
 * anything.
 */
VOID
AppleSerialEvtRxPollTimer(
    WDFTIMER Timer
    )
{
    WDFDEVICE device = (WDFDEVICE)WdfTimerGetParentObject(Timer);
    PAPPLE_SERIAL_CONTEXT context = AppleSerialGetContext(device);
    size_t received;

    WdfInterruptAcquireLock(context->Interrupt);
    context->PollTimerFires++;
    received = AppleSerialDrainRxLocked(context);
    context->PollTimerBytesReceived += (ULONG)received;
    WdfInterruptReleaseLock(context->Interrupt);

    if (received > 0) {
        AppleSerialCompletePendingRead(context, TRUE);
        AppleSerialCompleteWaitOnMask(context, SERIAL_EV_RXCHAR, FALSE);
    }
}

VOID
AppleSerialEvtInterruptDpc(
    WDFINTERRUPT Interrupt,
    WDFOBJECT AssociatedObject
    )
{
    WDFDEVICE device = WdfInterruptGetDevice(Interrupt);
    PAPPLE_SERIAL_CONTEXT context = AppleSerialGetContext(device);
    BOOLEAN hasRx;

    UNREFERENCED_PARAMETER(AssociatedObject);
    WdfInterruptAcquireLock(context->Interrupt);
    hasRx = apple_serial_ring_count(&context->RxRing) > 0;
    WdfInterruptReleaseLock(context->Interrupt);
    AppleSerialCompletePendingRead(context, TRUE);
    if (hasRx)
        AppleSerialCompleteWaitOnMask(context, SERIAL_EV_RXCHAR, FALSE);
}

VOID
AppleSerialEvtReadTimeout(
    WDFTIMER Timer
    )
{
    WDFDEVICE device = (WDFDEVICE)WdfTimerGetParentObject(Timer);
    PAPPLE_SERIAL_CONTEXT context = AppleSerialGetContext(device);
    WDFREQUEST request = NULL;
    PUCHAR buffer = NULL;
    size_t length = 0;
    size_t copied = 0;
    NTSTATUS status;

    /* Total-timeout expiry completes the read with whatever has arrived
     * so far (possibly zero bytes) at STATUS_SUCCESS -- matching
     * SERIAL_TIMEOUTS semantics: a total-timeout is not an error.
     * apple_serial_pending_read_take() arbitrates against a concurrent
     * DPC/poll-timer/cancel/D0Exit racing to complete the same request;
     * see test_pending_read_fsm. */
    WdfSpinLockAcquire(context->PendingReadLock);
    WdfInterruptAcquireLock(context->Interrupt);
    if (apple_serial_pending_read_take(&context->PendingReadState)) {
        request = context->PendingReadRequest;
        buffer = context->PendingReadBuffer;
        length = context->PendingReadLength;
        copied = apple_serial_ring_pop_many(&context->RxRing, buffer, length);
        context->PendingReadRequest = NULL;
    }
    WdfInterruptReleaseLock(context->Interrupt);

    if (request == NULL) {
        WdfSpinLockRelease(context->PendingReadLock);
        return;
    }

    status = WdfRequestUnmarkCancelable(request);
    WdfSpinLockRelease(context->PendingReadLock);
    if (status == STATUS_CANCELLED)
        return;
    WdfRequestCompleteWithInformation(request, STATUS_SUCCESS, copied);
}

VOID
AppleSerialEvtIoReadCancel(
    WDFREQUEST Request
    )
{
    WDFDEVICE device = WdfIoQueueGetDevice(WdfRequestGetIoQueue(Request));
    PAPPLE_SERIAL_CONTEXT context = AppleSerialGetContext(device);

    /* A normal completion can lose UnmarkCancelable to cancellation and
     * release its slot before this callback executes. A newer read may
     * already occupy that slot: only clear the matching request/timer. */
    WdfSpinLockAcquire(context->PendingReadLock);
    WdfInterruptAcquireLock(context->Interrupt);
    if (context->PendingReadRequest == Request &&
        apple_serial_pending_read_take(&context->PendingReadState)) {
        context->PendingReadRequest = NULL;
        WdfTimerStop(context->ReadTimeoutTimer, FALSE);
    }
    WdfInterruptReleaseLock(context->Interrupt);
    WdfSpinLockRelease(context->PendingReadLock);

    WdfRequestComplete(Request, STATUS_CANCELLED);
}

/*
 * IOCTL_SERIAL_* read handler.
 *
 * KNOWN, DOCUMENTED SIMPLIFICATION: this does not implement the full
 * per-character ReadIntervalTimeout inter-byte-gap timer that inbox
 * serial.sys uses. A pending read completes as soon as at least one byte
 * is available (up to the caller's buffer length), or when
 * ReadTotalTimeoutConstant/Multiplier elapses (possibly with zero bytes),
 * or on cancel. Only one blocking read may be outstanding at a time
 * (STATUS_DEVICE_BUSY on a second concurrent one). This is sufficient for
 * interactive terminal/kernel-debug-log consumers; it is not a
 * byte-for-byte reimplementation of serial.sys's read state machine.
 */
VOID
AppleSerialEvtIoRead(
    WDFQUEUE Queue,
    WDFREQUEST Request,
    size_t Length
    )
{
    WDFDEVICE device = WdfIoQueueGetDevice(Queue);
    PAPPLE_SERIAL_CONTEXT context = AppleSerialGetContext(device);
    PUCHAR buffer = NULL;
    size_t copied;
    ULONGLONG totalTimeoutMs;
    NTSTATUS status;

    if (Length == 0) {
        WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS, 0);
        return;
    }

    status = WdfRequestRetrieveOutputBuffer(Request, 1, (PVOID *)&buffer, NULL);
    if (!NT_SUCCESS(status)) {
        WdfRequestComplete(Request, status);
        return;
    }

    /* Keep cancellation registration and publication atomic with respect
     * to data, timeout, cancel, purge and power-down completion paths.
     * Do not use the interrupt lock across WDF cancellation APIs: a real
     * interrupt can raise that lock above their DISPATCH_LEVEL limit. */
    WdfSpinLockAcquire(context->PendingReadLock);
    WdfInterruptAcquireLock(context->Interrupt);
    if (apple_serial_ring_count(&context->RxRing) > 0) {
        copied = apple_serial_ring_pop_many(&context->RxRing, buffer, Length);
        WdfInterruptReleaseLock(context->Interrupt);
        WdfSpinLockRelease(context->PendingReadLock);
        WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS, copied);
        return;
    }

    /* Classic "return immediately, even with zero bytes" contract. */
    if (context->Timeouts.ReadIntervalTimeout == MAXULONG &&
        context->Timeouts.ReadTotalTimeoutMultiplier == 0 &&
        context->Timeouts.ReadTotalTimeoutConstant == 0) {
        WdfInterruptReleaseLock(context->Interrupt);
        WdfSpinLockRelease(context->PendingReadLock);
        WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS, 0);
        return;
    }

    if (!apple_serial_pending_read_arm(&context->PendingReadState)) {
        WdfInterruptReleaseLock(context->Interrupt);
        WdfSpinLockRelease(context->PendingReadLock);
        WdfRequestComplete(Request, STATUS_DEVICE_BUSY);
        return;
    }

    context->PendingReadRequest = Request;
    context->PendingReadBuffer = buffer;
    context->PendingReadLength = Length;
    WdfInterruptReleaseLock(context->Interrupt);

    /* Ex variant: returns NTSTATUS instead of unconditionally invoking the
     * cancel callback on failure, so this driver keeps explicit control of
     * request completion in every branch (matches the DPC/timer/cancel
     * completion pattern in AppleSerialCompletePendingRead). */
    status = WdfRequestMarkCancelableEx(Request, AppleSerialEvtIoReadCancel);
    if (!NT_SUCCESS(status)) {
        WdfInterruptAcquireLock(context->Interrupt);
        (void)apple_serial_pending_read_take(&context->PendingReadState);
        context->PendingReadRequest = NULL;
        WdfInterruptReleaseLock(context->Interrupt);
        WdfSpinLockRelease(context->PendingReadLock);
        WdfRequestComplete(Request, status);
        return;
    }

    totalTimeoutMs = (ULONGLONG)context->Timeouts.ReadTotalTimeoutConstant +
        (ULONGLONG)context->Timeouts.ReadTotalTimeoutMultiplier * (ULONGLONG)Length;
    if (totalTimeoutMs != 0) {
        LARGE_INTEGER due;
        ULONGLONG cappedMs = totalTimeoutMs;

        if (cappedMs > (ULONGLONG)(MAXLONGLONG / 10000LL))
            cappedMs = (ULONGLONG)(MAXLONGLONG / 10000LL);
        due.QuadPart = -((LONGLONG)cappedMs * 10000LL);

        WdfInterruptAcquireLock(context->Interrupt);
        if (context->PendingReadRequest == Request)
            WdfTimerStart(context->ReadTimeoutTimer, due.QuadPart);
        WdfInterruptReleaseLock(context->Interrupt);
    }
    WdfSpinLockRelease(context->PendingReadLock);
}

VOID
AppleSerialEvtIoWrite(
    WDFQUEUE Queue,
    WDFREQUEST Request,
    size_t Length
    )
{
    WDFDEVICE device = WdfIoQueueGetDevice(Queue);
    PAPPLE_SERIAL_CONTEXT context = AppleSerialGetContext(device);
    PVOID buffer;
    NTSTATUS status;
    size_t written = 0;

    if (Length == 0) {
        WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS, 0);
        return;
    }

    status = WdfRequestRetrieveInputBuffer(Request, Length, &buffer, NULL);
    if (!NT_SUCCESS(status)) {
        WdfRequestComplete(Request, status);
        return;
    }

    status = AppleSerialTransmitBuffer(context, (const UCHAR *)buffer, Length,
                                       &written);
    if (NT_SUCCESS(status) && written > 0)
        AppleSerialCompleteWaitOnMask(context, SERIAL_EV_TXEMPTY, FALSE);
    WdfRequestCompleteWithInformation(Request, status, written);
}

VOID
AppleSerialEvtIoDeviceControl(
    WDFQUEUE Queue,
    WDFREQUEST Request,
    size_t OutputBufferLength,
    size_t InputBufferLength,
    ULONG IoControlCode
    )
{
    WDFDEVICE device = WdfIoQueueGetDevice(Queue);
    PAPPLE_SERIAL_CONTEXT context = AppleSerialGetContext(device);
    size_t bytes = 0;
    NTSTATUS status;

    UNREFERENCED_PARAMETER(OutputBufferLength);
    UNREFERENCED_PARAMETER(InputBufferLength);

    switch (IoControlCode) {
    case IOCTL_SERIAL_SET_BAUD_RATE: {
        PSERIAL_BAUD_RATE in;

        status = WdfRequestRetrieveInputBuffer(Request, sizeof(*in), (PVOID *)&in,
                                               NULL);
        if (!NT_SUCCESS(status))
            break;
        if (!context->HardwareReady) {
            status = STATUS_DEVICE_NOT_READY;
            break;
        }
        status = AppleSerialSetBaudRegister(context, in->BaudRate);
        break;
    }

    case IOCTL_SERIAL_GET_BAUD_RATE: {
        PSERIAL_BAUD_RATE out;

        status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*out),
                                                (PVOID *)&out, NULL);
        if (!NT_SUCCESS(status))
            break;
        out->BaudRate = context->BaudRate;
        bytes = sizeof(*out);
        status = STATUS_SUCCESS;
        break;
    }

    case IOCTL_SERIAL_SET_LINE_CONTROL: {
        PSERIAL_LINE_CONTROL in;

        status = WdfRequestRetrieveInputBuffer(Request, sizeof(*in), (PVOID *)&in,
                                               NULL);
        if (!NT_SUCCESS(status))
            break;
        if (!apple_serial_line_control_supported(in->WordLength, in->Parity,
                                                 in->StopBits)) {
            status = STATUS_NOT_SUPPORTED;
            break;
        }
        context->LineControl = *in;
        status = STATUS_SUCCESS;
        break;
    }

    case IOCTL_SERIAL_GET_LINE_CONTROL: {
        PSERIAL_LINE_CONTROL out;

        status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*out),
                                                (PVOID *)&out, NULL);
        if (!NT_SUCCESS(status))
            break;
        *out = context->LineControl;
        bytes = sizeof(*out);
        status = STATUS_SUCCESS;
        break;
    }

    case IOCTL_SERIAL_SET_TIMEOUTS: {
        PSERIAL_TIMEOUTS in;

        status = WdfRequestRetrieveInputBuffer(Request, sizeof(*in), (PVOID *)&in,
                                               NULL);
        if (!NT_SUCCESS(status))
            break;
        context->Timeouts = *in;
        status = STATUS_SUCCESS;
        break;
    }

    case IOCTL_SERIAL_GET_TIMEOUTS: {
        PSERIAL_TIMEOUTS out;

        status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*out),
                                                (PVOID *)&out, NULL);
        if (!NT_SUCCESS(status))
            break;
        *out = context->Timeouts;
        bytes = sizeof(*out);
        status = STATUS_SUCCESS;
        break;
    }

    case IOCTL_SERIAL_SET_QUEUE_SIZE: {
        PSERIAL_QUEUE_SIZE in;

        status = WdfRequestRetrieveInputBuffer(Request, sizeof(*in), (PVOID *)&in,
                                               NULL);
        if (!NT_SUCCESS(status))
            break;
        if (in->InSize > sizeof(context->RxRingStorage) ||
            in->OutSize > sizeof(context->TxRingStorage)) {
            status = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        status = STATUS_SUCCESS; /* fixed capacity already covers the request */
        break;
    }

    case IOCTL_SERIAL_SET_DTR:
        context->ShadowModemControl |= SERIAL_DTR_STATE;
        status = STATUS_SUCCESS;
        break;
    case IOCTL_SERIAL_CLR_DTR:
        context->ShadowModemControl &= ~(ULONG)SERIAL_DTR_STATE;
        status = STATUS_SUCCESS;
        break;
    case IOCTL_SERIAL_SET_RTS:
        context->ShadowModemControl |= SERIAL_RTS_STATE;
        status = STATUS_SUCCESS;
        break;
    case IOCTL_SERIAL_CLR_RTS:
        context->ShadowModemControl &= ~(ULONG)SERIAL_RTS_STATE;
        status = STATUS_SUCCESS;
        break;

    case IOCTL_SERIAL_GET_DTRRTS: {
        PULONG out;

        status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*out),
                                                (PVOID *)&out, NULL);
        if (!NT_SUCCESS(status))
            break;
        /* Software-shadowed only: this UART has no physical DTR/RTS
         * output pins (see AppleSerialCore.h handshake note). */
        *out = context->ShadowModemControl;
        bytes = sizeof(*out);
        status = STATUS_SUCCESS;
        break;
    }

    case IOCTL_SERIAL_GET_MODEMSTATUS: {
        PULONG out;

        status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*out),
                                                (PVOID *)&out, NULL);
        if (!NT_SUCCESS(status))
            break;
        /* No CTS/DSR/RI/DCD lines exist on this UART -- always report
         * every modem signal deasserted rather than fabricate a state. */
        *out = 0;
        bytes = sizeof(*out);
        status = STATUS_SUCCESS;
        break;
    }

    case IOCTL_SERIAL_GET_COMMSTATUS: {
        PSERIAL_STATUS out;

        status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*out),
                                                (PVOID *)&out, NULL);
        if (!NT_SUCCESS(status))
            break;
        RtlZeroMemory(out, sizeof(*out));
        WdfInterruptAcquireLock(context->Interrupt);
        out->AmountInInQueue = (ULONG)apple_serial_ring_count(&context->RxRing);
        WdfInterruptReleaseLock(context->Interrupt);
        out->AmountInOutQueue = 0; /* writes are synchronous/polled to completion */
        bytes = sizeof(*out);
        status = STATUS_SUCCESS;
        break;
    }

    case IOCTL_SERIAL_GET_PROPERTIES: {
        PSERIAL_COMMPROP out;

        status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*out),
                                                (PVOID *)&out, NULL);
        if (!NT_SUCCESS(status))
            break;
        RtlZeroMemory(out, sizeof(*out));
        out->PacketLength = sizeof(*out);
        out->PacketVersion = 2;
        out->ServiceMask = SERIAL_SP_SERIALCOMM;
        out->MaxTxQueue = sizeof(context->TxRingStorage);
        out->MaxRxQueue = sizeof(context->RxRingStorage);
        out->MaxBaud = SERIAL_BAUD_USER; /* UBRDIV supports arbitrary rates */
        out->ProvSubType = SERIAL_SP_RS232;
        out->ProvCapabilities = SERIAL_PCF_SETXCHAR | SERIAL_PCF_TOTALTIMEOUTS |
            SERIAL_PCF_INTTIMEOUTS | SERIAL_PCF_SPECIALCHARS;
        out->SettableParams = SERIAL_SP_BAUD; /* only baud is truly settable: see
                                                 * apple_serial_line_control_supported */
        out->SettableBaud = SERIAL_BAUD_075 | SERIAL_BAUD_110 | SERIAL_BAUD_134_5 |
            SERIAL_BAUD_150 | SERIAL_BAUD_300 | SERIAL_BAUD_600 |
            SERIAL_BAUD_1200 | SERIAL_BAUD_1800 | SERIAL_BAUD_2400 |
            SERIAL_BAUD_4800 | SERIAL_BAUD_7200 | SERIAL_BAUD_9600 |
            SERIAL_BAUD_14400 | SERIAL_BAUD_19200 | SERIAL_BAUD_38400 |
            SERIAL_BAUD_56K | SERIAL_BAUD_128K | SERIAL_BAUD_115200 |
            SERIAL_BAUD_57600 | SERIAL_BAUD_USER;
        out->SettableData = SERIAL_DATABITS_8;
        out->SettableStopParity = SERIAL_STOPBITS_10 | SERIAL_PARITY_NONE;
        out->CurrentTxQueue = 0;
        WdfInterruptAcquireLock(context->Interrupt);
        out->CurrentRxQueue = (ULONG)apple_serial_ring_count(&context->RxRing);
        WdfInterruptReleaseLock(context->Interrupt);
        bytes = sizeof(*out);
        status = STATUS_SUCCESS;
        break;
    }

    case IOCTL_SERIAL_GET_CHARS: {
        PSERIAL_CHARS out;

        status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*out),
                                                (PVOID *)&out, NULL);
        if (!NT_SUCCESS(status))
            break;
        *out = context->Chars;
        bytes = sizeof(*out);
        status = STATUS_SUCCESS;
        break;
    }

    case IOCTL_SERIAL_SET_CHARS: {
        PSERIAL_CHARS in;

        status = WdfRequestRetrieveInputBuffer(Request, sizeof(*in), (PVOID *)&in,
                                               NULL);
        if (!NT_SUCCESS(status))
            break;
        if (in->XonChar == in->XoffChar) {
            status = STATUS_INVALID_PARAMETER;
            break;
        }
        context->Chars = *in;
        status = STATUS_SUCCESS;
        break;
    }

    case IOCTL_SERIAL_GET_HANDFLOW: {
        PSERIAL_HANDFLOW out;

        status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*out),
                                                (PVOID *)&out, NULL);
        if (!NT_SUCCESS(status))
            break;
        *out = context->HandFlow;
        bytes = sizeof(*out);
        status = STATUS_SUCCESS;
        break;
    }

    case IOCTL_SERIAL_SET_HANDFLOW: {
        PSERIAL_HANDFLOW in;

        status = WdfRequestRetrieveInputBuffer(Request, sizeof(*in), (PVOID *)&in,
                                               NULL);
        if (!NT_SUCCESS(status))
            break;
        if (!apple_serial_handshake_supported(in->ControlHandShake,
                                              in->FlowReplace)) {
            status = STATUS_NOT_SUPPORTED;
            break;
        }
        context->HandFlow = *in;
        status = STATUS_SUCCESS;
        break;
    }

    case IOCTL_SERIAL_PURGE: {
        PULONG in;
        WDFREQUEST abortedRead = NULL;

        status = WdfRequestRetrieveInputBuffer(Request, sizeof(*in), (PVOID *)&in,
                                               NULL);
        if (!NT_SUCCESS(status))
            break;

        WdfSpinLockAcquire(context->PendingReadLock);
        WdfInterruptAcquireLock(context->Interrupt);
        if (*in & SERIAL_PURGE_RXCLEAR)
            apple_serial_ring_reset(&context->RxRing);
        if (*in & SERIAL_PURGE_TXCLEAR)
            apple_serial_ring_reset(&context->TxRing);
        if ((*in & SERIAL_PURGE_RXABORT) &&
            apple_serial_pending_read_take(&context->PendingReadState)) {
            abortedRead = context->PendingReadRequest;
            context->PendingReadRequest = NULL;
            WdfTimerStop(context->ReadTimeoutTimer, FALSE);
        }
        WdfInterruptReleaseLock(context->Interrupt);

        if (abortedRead != NULL) {
            NTSTATUS cancelStatus = WdfRequestUnmarkCancelable(abortedRead);

            WdfSpinLockRelease(context->PendingReadLock);
            if (cancelStatus != STATUS_CANCELLED)
                WdfRequestComplete(abortedRead, STATUS_CANCELLED);
        } else {
            WdfSpinLockRelease(context->PendingReadLock);
        }
        status = STATUS_SUCCESS;
        break;
    }

    case IOCTL_SERIAL_IMMEDIATE_CHAR: {
        PUCHAR in;
        size_t written = 0;

        status = WdfRequestRetrieveInputBuffer(Request, sizeof(*in), (PVOID *)&in,
                                               NULL);
        if (!NT_SUCCESS(status))
            break;
        status = AppleSerialTransmitBuffer(context, in, 1, &written);
        break;
    }

    case IOCTL_SERIAL_GET_WAIT_MASK: {
        PULONG out;

        status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*out),
                                                (PVOID *)&out, NULL);
        if (!NT_SUCCESS(status))
            break;
        *out = context->WaitMask;
        bytes = sizeof(*out);
        status = STATUS_SUCCESS;
        break;
    }

    case IOCTL_SERIAL_SET_WAIT_MASK: {
        PULONG in;
        WDFREQUEST oldWait = NULL;
        KIRQL oldIrql;

        status = WdfRequestRetrieveInputBuffer(Request, sizeof(*in), (PVOID *)&in,
                                               NULL);
        if (!NT_SUCCESS(status))
            break;

        KeAcquireSpinLock(&context->WaitMaskLock, &oldIrql);
        context->WaitMask = *in;
        if (context->WaitMaskQueue != NULL)
            (void)WdfIoQueueRetrieveNextRequest(context->WaitMaskQueue, &oldWait);
        KeReleaseSpinLock(&context->WaitMaskLock, oldIrql);

        if (oldWait != NULL) {
            PULONG out = NULL;
            NTSTATUS waitSt = WdfRequestRetrieveOutputBuffer(oldWait, sizeof(*out),
                                                             (PVOID *)&out, NULL);
            if (NT_SUCCESS(waitSt) && out != NULL) {
                *out = 0;
                WdfRequestCompleteWithInformation(oldWait, STATUS_SUCCESS, sizeof(*out));
            } else {
                WdfRequestComplete(oldWait, NT_SUCCESS(waitSt) ? STATUS_BUFFER_TOO_SMALL : waitSt);
            }
        }
        status = STATUS_SUCCESS;
        break;
    }

    case IOCTL_SERIAL_WAIT_ON_MASK: {
        PULONG out = NULL;
        ULONG queued = 0;
        KIRQL oldIrql;

        status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*out),
                                                (PVOID *)&out, NULL);
        if (!NT_SUCCESS(status))
            break;

        if (context->WaitMaskQueue == NULL) {
            status = STATUS_INVALID_DEVICE_STATE;
            break;
        }

        KeAcquireSpinLock(&context->WaitMaskLock, &oldIrql);
        if (context->WaitMask == 0) {
            KeReleaseSpinLock(&context->WaitMaskLock, oldIrql);
            status = STATUS_INVALID_PARAMETER;
            break;
        }
        (void)WdfIoQueueGetState(context->WaitMaskQueue, &queued, NULL);
        if (queued > 0) {
            KeReleaseSpinLock(&context->WaitMaskLock, oldIrql);
            status = STATUS_INVALID_PARAMETER;
            break;
        }
        status = WdfRequestForwardToIoQueue(Request, context->WaitMaskQueue);
        KeReleaseSpinLock(&context->WaitMaskLock, oldIrql);
        if (NT_SUCCESS(status))
            return;
        break;
    }

    case IOCTL_SERIAL_SET_BREAK_ON:
    case IOCTL_SERIAL_SET_BREAK_OFF:
        /* No break-control bit is documented anywhere in this driver's
         * source evidence (m1n1, AppleUartSerialPortLib); UCON/ULCON do
         * not expose one in any reviewed implementation. Fails closed
         * rather than guessing a hardware bit. */
        status = STATUS_NOT_SUPPORTED;
        break;

    case IOCTL_SERIAL_XOFF_COUNTER:
        status = STATUS_NOT_SUPPORTED;
        break;

    case IOCTL_SERIAL_RESET_DEVICE:
        if (!context->HardwareReady) {
            status = STATUS_DEVICE_NOT_READY;
            break;
        }
        WdfInterruptAcquireLock(context->Interrupt);
        apple_serial_ring_reset(&context->RxRing);
        apple_serial_ring_reset(&context->TxRing);
        WdfInterruptReleaseLock(context->Interrupt);
        status = AppleSerialSetBaudRegister(context, context->BaudRate);
        if (NT_SUCCESS(status)) {
            AppleSerialWrite32(context, APPLE_SERIAL_REG_UTRSTAT,
                               APPLE_SERIAL_UTRSTAT_IRQ_CLEAR_MASK);
            AppleSerialWrite32(context, APPLE_SERIAL_REG_UCON,
                               apple_serial_build_ucon(TRUE));
        }
        break;

    case IOCTL_SERIAL_GET_STATS: {
        PSERIALPERF_STATS out;

        status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*out),
                                                (PVOID *)&out, NULL);
        if (!NT_SUCCESS(status))
            break;
        out->ReceivedCount = context->BytesReceived;
        out->TransmittedCount = context->BytesTransmitted;
        /* Settled against Asahi Linux: UERSTAT_FRAME/OVERRUN are real,
         * read per received byte (AppleSerialDrainRxLocked). Parity
         * remains always 0 -- see the UERSTAT provenance note in
         * AppleSerialCore.h for why that bit position is not modeled. */
        out->FrameErrorCount = context->FramingErrors;
        out->SerialOverrunErrorCount =
            context->RxHardwareOverruns + context->RxSoftwareOverruns;
        out->BufferOverrunErrorCount = context->RxSoftwareOverruns;
        out->ParityErrorCount = context->ParityErrorsCount;
        bytes = sizeof(*out);
        status = STATUS_SUCCESS;
        break;
    }

    case IOCTL_SERIAL_CLEAR_STATS:
        context->BytesReceived = 0;
        context->BytesTransmitted = 0;
        context->RxSoftwareOverruns = 0;
        context->RxHardwareOverruns = 0;
        context->FramingErrors = 0;
        context->BreakCount = 0;
        context->ParityErrorsCount = 0;
        context->InterruptsHandled = 0;
        context->SpuriousInterrupts = 0;
        /* PollTimerFires/PollTimerBytesReceived deliberately survive a
         * stats clear: they answer a boot-lifetime question (did GSIV
         * 1198 ever actually fire) rather than a resettable perf counter. */
        status = STATUS_SUCCESS;
        break;

    default:
        /*
         * The hv_xfer bulk channel shares this device object but not this
         * queue: its commands block inside EL2 for tens of milliseconds and
         * must be serialised against each other, so they are forwarded to a
         * sequential PASSIVE_LEVEL queue (AppleHvXfer.c). Forwarding transfers
         * ownership of the request, so this must return without completing it.
         * Everything the serial port itself does is unaffected.
         */
        if (AppleHvXferOwnsIoctl(IoControlCode) &&
            AppleHvXferForward(&context->HvXfer, Request))
            return;
        status = STATUS_INVALID_DEVICE_REQUEST;
        break;
    }

    WdfRequestCompleteWithInformation(Request, status, bytes);
}
