/* SPDX-License-Identifier: MIT */

#pragma once

#include <ntddk.h>
#include <wdf.h>
#include <initguid.h>
#include <ntddser.h>

#include "AppleSerialCore.h"
#include "AppleHvXfer.h"

#define APPLE_SERIAL_TAG 'SltA'

/* RX is interrupt-driven and must absorb a full 16-byte hardware FIFO burst
 * between DPC services; TX is polled synchronously by EvtIoWrite (see
 * AppleSerial.c), so it only ever needs to hold what has not yet been
 * pushed through UTXH -- kept as a ring for IOCTL_SERIAL_SET_QUEUE_SIZE /
 * IOCTL_SERIAL_GET_COMMSTATUS bookkeeping even though nothing async drains
 * it today. Both are fixed-size, embedded in the device context: no pool
 * allocation, no allocation-failure path to get wrong. */
#define APPLE_SERIAL_RX_RING_CAPACITY 4096
#define APPLE_SERIAL_TX_RING_CAPACITY 4096

/* Fallback COM port name when the INF's `PortName` AddReg value (see
 * AppleSerial.inx, HKR,,PortName) is somehow missing from the device's
 * hardware registry key. \_SB.COM0 is the only UART ACPI publishes on this
 * platform, so COM1 is a reasonable, clearly-documented default -- not a
 * guessed hardware constant, just a port-number convention. */
#define APPLE_SERIAL_DEFAULT_PORT_NAME L"COM1"

/*
 * RX poll-fallback interval, `Parameters\RxPollIntervalMs` (DWORD; see
 * AppleSerial.inx). \_SB.COM0's DSDT publishes its interrupt as the raw
 * physical AIC line 1198, unaliased -- GICv3's SPI space caps at 1019, and
 * this project's own HAL extension documents the GICv3 carrier's
 * registered range as [32, 1024). The one place in this repository that
 * had the identical problem (xHCI) was fixed by publishing a LOW GSIV
 * alias translated to the real line by a CSRT table; COM0 has not
 * received that treatment. RX interrupts may therefore never fire on real
 * hardware. Rather than depend on that, this driver ALWAYS also runs a
 * periodic poll of the same drain path the ISR uses (default every 20 ms,
 * every D0Entry through D0Exit), so RX works whether or not GSIV 1198 is
 * ever actually deliverable. Set to 0 to disable the poll fallback (e.g.
 * once/if a Mu DSDT fix and matching HAL-extension support prove the
 * interrupt path reliable and the CPU cost of redundant polling is not
 * wanted); values are clamped to [1, 1000] otherwise. See AppleSerial's
 * README "GSIV 1198" section for the full evidence trail.
 */
#define APPLE_SERIAL_RX_POLL_INTERVAL_MS_DEFAULT 20u
#define APPLE_SERIAL_RX_POLL_INTERVAL_MS_MIN 1u
#define APPLE_SERIAL_RX_POLL_INTERVAL_MS_MAX 1000u

typedef struct _APPLE_SERIAL_MMIO_CONTEXT {
    PUCHAR Base;
    ULONG Length;
} APPLE_SERIAL_MMIO_CONTEXT, *PAPPLE_SERIAL_MMIO_CONTEXT;

typedef struct _APPLE_SERIAL_CONTEXT {
    WDFDEVICE Device;
    WDFINTERRUPT Interrupt;
    APPLE_SERIAL_MMIO_CONTEXT Mmio;
    BOOLEAN HardwareReady;

    UNICODE_STRING PortName;
    WCHAR PortNameBuffer[16];
    BOOLEAN SerialCommRegistered; /* HKLM\HARDWARE\DEVICEMAP\SERIALCOMM entry */

    /* Current line/comm configuration, all software-shadowed. Baud is the
     * only setting that is ever written to hardware (UBRDIV); line control
     * and handshake are validated (fail closed on anything but the one
     * configuration every known-good implementation actually runs:
     * 8-N-1, no hardware handshake) and otherwise only recorded so
     * GET_* IOCTLs echo back what SET_* accepted. */
    ULONG BaudRate;
    SERIAL_LINE_CONTROL LineControl;
    SERIAL_TIMEOUTS Timeouts;
    SERIAL_CHARS Chars;
    SERIAL_HANDFLOW HandFlow;
    ULONG WaitMask;
    WDFQUEUE WaitMaskQueue;
    KSPIN_LOCK WaitMaskLock;
    ULONG ShadowModemControl; /* SERIAL_DTR_STATE / SERIAL_RTS_STATE bits */

    apple_serial_ring_t RxRing;
    UCHAR RxRingStorage[APPLE_SERIAL_RX_RING_CAPACITY];
    apple_serial_ring_t TxRing;
    UCHAR TxRingStorage[APPLE_SERIAL_TX_RING_CAPACITY];

    /* Single-outstanding cancel-safe pending read. See AppleSerial.c's
     * EvtIoRead/EvtIoReadCancel/EvtReadTimeout for the full contract; this
     * driver intentionally supports only one outstanding blocking read at
     * a time (STATUS_DEVICE_BUSY on a second concurrent read), and does
     * not implement the full per-character ReadIntervalTimeout gap timer
     * -- see AppleSerial's README "What is unverified / incomplete". The
     * PendingReadState FSM (AppleSerialCore.h apple_serial_pending_read_*)
     * decides who is allowed to complete the request; PendingReadRequest/
     * Buffer/Length are the WDF-specific payload that decision acts on. */
    apple_serial_pending_read_t PendingReadState;
    /* DISPATCH_LEVEL lock covering publication, cancel registration and
     * unregistration. The interrupt lock only protects the UART/ring. */
    WDFSPINLOCK PendingReadLock;
    WDFREQUEST PendingReadRequest;
    PUCHAR PendingReadBuffer;
    size_t PendingReadLength;
    WDFTIMER ReadTimeoutTimer;

    /* RX poll-fallback timer: always armed while in D0 (see
     * APPLE_SERIAL_RX_POLL_INTERVAL_MS_DEFAULT above) unless the registry
     * disables it. Runs the exact same AppleSerialDrainRxLocked() the ISR
     * uses, so it is a correctness fallback, not a separate code path to
     * keep in sync. */
    WDFTIMER RxPollTimer;
    ULONG RxPollIntervalMs;
    volatile LONG DisplayOff;
    PVOID DisplayStateHandle;

    /* Diagnostics / IOCTL_SERIAL_GET_STATS. */
    ULONG BytesTransmitted;
    ULONG BytesReceived;
    ULONG RxSoftwareOverruns;  /* ring was full when hardware had more */
    ULONG RxHardwareOverruns;  /* UERSTAT_OVERRUN observed at drain time */
    ULONG FramingErrors;       /* UERSTAT_FRAME observed at drain time */
    ULONG BreakCount;          /* UERSTAT_BREAK observed at drain time */
    ULONG ParityErrorsCount;   /* always 0: parity is never enabled, and
                                 * UERSTAT's parity-bit position is itself
                                 * ambiguous in Linux's own source -- see
                                 * AppleSerialCore.h UERSTAT note. */
    ULONG InterruptsHandled;
    ULONG SpuriousInterrupts;
    ULONG PollTimerFires;         /* how many times the poll fallback ran */
    ULONG PollTimerBytesReceived; /* bytes the poll path drained (vs. the
                                    * ISR) -- the on-hardware signal for
                                    * whether GSIV 1198 is actually firing */

    /* m1n1 hv_xfer bulk channel. Shares this devnode and nothing else: it
     * touches no UART register, no ring and no timer, and is inert until a
     * client sends IOCTL_APPLE_HVXFER_ATTACH with an explicit doorbell base.
     * It lives here because a NEW devnode costs a boot to validate on this
     * project and ACPI\APPL8900 already binds, starts and is proven. See
     * AppleHvXfer.c. */
    APPLE_HVXFER_CONTEXT HvXfer;
} APPLE_SERIAL_CONTEXT, *PAPPLE_SERIAL_CONTEXT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(APPLE_SERIAL_CONTEXT, AppleSerialGetContext);

DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD AppleSerialEvtDeviceAdd;
EVT_WDF_DEVICE_PREPARE_HARDWARE AppleSerialEvtPrepareHardware;
EVT_WDF_DEVICE_RELEASE_HARDWARE AppleSerialEvtReleaseHardware;
EVT_WDF_DEVICE_D0_ENTRY AppleSerialEvtD0Entry;
EVT_WDF_DEVICE_D0_EXIT AppleSerialEvtD0Exit;

EVT_WDF_INTERRUPT_ISR AppleSerialEvtInterruptIsr;
EVT_WDF_INTERRUPT_DPC AppleSerialEvtInterruptDpc;

EVT_WDF_IO_QUEUE_IO_READ AppleSerialEvtIoRead;
EVT_WDF_IO_QUEUE_IO_WRITE AppleSerialEvtIoWrite;
EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL AppleSerialEvtIoDeviceControl;
EVT_WDF_REQUEST_CANCEL AppleSerialEvtIoReadCancel;
EVT_WDF_TIMER AppleSerialEvtReadTimeout;
EVT_WDF_TIMER AppleSerialEvtRxPollTimer;
EVT_WDF_OBJECT_CONTEXT_CLEANUP AppleSerialEvtDeviceContextCleanup;
