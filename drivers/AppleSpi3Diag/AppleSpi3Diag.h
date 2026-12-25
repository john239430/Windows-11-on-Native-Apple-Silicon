/* SPDX-License-Identifier: MIT */

#pragma once

#include <ntddk.h>
#include <wdf.h>
#include <vhf.h>

#include "../AppleMtpHid/AppleKeyboardFn.h"
#include "../AppleSpiHid/AppleGpio.h"
#include "../AppleSpiHid/AppleHidReport.h"
#include "../AppleSpiHid/AppleTrackpadMouse.h"
#include "../AppleSpiHid/AppleTrackpadPrecision.h"
#include "../AppleSpiHid/AppleSpiController.h"
#include "../AppleSpiHid/AppleSpiProtocol.h"
#include "../AppleSpiHid/AppleSpiTransport.h"
#include "AppleSpi3KbdIoctl.h"

#define APPLE_SPI3_DIAG_TAG '3SpA'
#define APPLE_SPI3_TRACKPAD_DESCRIPTOR_MAX \
    (APPLE_TRACKPAD_PRECISION_DESCRIPTOR_MAX_LENGTH + 64U)
#define APPLE_SPI3_KBL_STEP_SIZE 16U

typedef struct _APPLE_SPI3_MMIO_CONTEXT {
    PUCHAR Base;
    ULONG Length;
    LARGE_INTEGER PerformanceFrequency;
} APPLE_SPI3_MMIO_CONTEXT, *PAPPLE_SPI3_MMIO_CONTEXT;

typedef struct _APPLE_SPI3_VHF_CONTEXT {
    struct _APPLE_SPI3_DIAG_CONTEXT *Device;
    UCHAR Interface;
} APPLE_SPI3_VHF_CONTEXT, *PAPPLE_SPI3_VHF_CONTEXT;

typedef struct _APPLE_SPI3_BOARD_PROFILE {
    ULONGLONG SpiPa;
    ULONGLONG ApGpioPa;
    ULONGLONG NubGpioPa;
    ULONG ApGpioMinLength;
    ULONG ClkRefHz;
    ULONG EnablePin;
    ULONG ReadyPin;
    ULONG ReadyInterruptGroup;
} APPLE_SPI3_BOARD_PROFILE, *PAPPLE_SPI3_BOARD_PROFILE;

/* FN-KEYS-FAILURE-MODES.md: keyboard descriptor plus the collections the
 * shared Fn core appends (Consumer Control, 47 bytes; Glass#67 adds a
 * 27-byte Fn/Globe collection).  If the appended descriptor does not fit,
 * the Fn layer stays off and keys pass through unchanged (K9). */
#define APPLE_SPI3_KEYBOARD_DESCRIPTOR_MAX (APPLE_SPI_HID_DESCRIPTOR_MAX + 128U)

typedef struct _APPLE_SPI3_DIAG_CONTEXT {
    WDFDEVICE Device;
    const APPLE_SPI3_BOARD_PROFILE *Board;
    WDFINTERRUPT InputInterrupt;
    WDFINTERRUPT SpiInterrupt;
    WDFWORKITEM VhfWorkItem;
    WDFWORKITEM KblWorkItem;
    WDFWAITLOCK KblLock;
    WDFIOTARGET KblTarget;
    volatile LONG KblPendingDelta;
    WDFWAITLOCK TransportLock;
    VHFHANDLE KeyboardVhf;
    VHFHANDLE TrackpadVhf;
    APPLE_SPI3_VHF_CONTEXT KeyboardVhfContext;
    APPLE_SPI3_VHF_CONTEXT TrackpadVhfContext;
    KSPIN_LOCK VhfOperationLock;
    LIST_ENTRY VhfOperationQueue;
    BOOLEAN VhfWorkItemScheduled;
    BOOLEAN VhfOperationsAccepted;
    BOOLEAN InputEnabled;
    BOOLEAN KeyboardFnEnabled;
    BOOLEAN KeyboardParamsLoaded;
    ULONG FnMode;
    ULONG SwapOptCmd;
    ULONG SwapFnCtrl;
    KEVENT SpiCompletion;
    ULONG SpiInterruptsHandled;
    ULONG SpiInterruptWaits;
    ULONG SpiInterruptTimeouts;
    ULONG InterruptsHandled;
    ULONG SpuriousInterrupts;
    ULONG InterruptWorkItemsQueued;
    ULONG InterruptWorkItemsCoalesced;
    ULONG InterruptWorkItemsRun;
    ULONG ReportsSubmitted;
    ULONG ReportErrors;
    ULONG ConsecutiveReadErrors;
    ULONG KeyboardReportErrors;
    ULONG TrackpadReportErrors;
    ULONG TrackpadResets;
    ULONG SubmitErrors;
    BOOLEAN StatusFirstReportLogged;
    APPLE_HID_INPUT_LAYOUT KeyboardInputLayout;
    APPLE_KBD_FN_STATE KeyboardFn;
    UCHAR KeyboardDescriptor[APPLE_SPI3_KEYBOARD_DESCRIPTOR_MAX];
    USHORT KeyboardDescriptorLength;
    ULONG KeyboardConsumerReports;
    APPLE_TRACKPAD_MOUSE_STATE TrackpadMouse;
    APPLE_TRACKPAD_PRECISION_STATE TrackpadPrecision;
    UCHAR TrackpadDescriptor[APPLE_SPI3_TRACKPAD_DESCRIPTOR_MAX];
    USHORT TrackpadDescriptorLength;
    APPLE_SPI3_MMIO_CONTEXT Spi;
    APPLE_SPI3_MMIO_CONTEXT ApGpio;
    APPLE_SPI3_MMIO_CONTEXT NubGpio;
    APPLE_SPI_CONTROLLER_IO SpiIo;
    APPLE_GPIO_IO ApGpioIo;
    APPLE_GPIO_IO NubGpioIo;
    APPLE_SPI_HID_DEVICE Hid;
} APPLE_SPI3_DIAG_CONTEXT, *PAPPLE_SPI3_DIAG_CONTEXT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(APPLE_SPI3_DIAG_CONTEXT, AppleSpi3GetContext);

DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD AppleSpi3EvtDeviceAdd;
EVT_WDF_DEVICE_PREPARE_HARDWARE AppleSpi3EvtPrepareHardware;
EVT_WDF_DEVICE_RELEASE_HARDWARE AppleSpi3EvtReleaseHardware;
EVT_WDF_DEVICE_D0_ENTRY AppleSpi3EvtD0Entry;
EVT_WDF_DEVICE_D0_ENTRY_POST_INTERRUPTS_ENABLED
    AppleSpi3EvtD0EntryPostInterruptsEnabled;
EVT_WDF_DEVICE_D0_EXIT AppleSpi3EvtD0Exit;
EVT_WDF_INTERRUPT_ISR AppleSpi3EvtInterruptIsr;
EVT_WDF_INTERRUPT_WORKITEM AppleSpi3EvtInterruptWorkItem;
EVT_WDF_INTERRUPT_ENABLE AppleSpi3EvtInterruptEnable;
EVT_WDF_INTERRUPT_DISABLE AppleSpi3EvtInterruptDisable;
EVT_WDF_INTERRUPT_ISR AppleSpi3EvtSpiInterruptIsr;
EVT_WDF_INTERRUPT_DPC AppleSpi3EvtSpiInterruptDpc;
EVT_WDF_WORKITEM AppleSpi3EvtVhfWorkItem;
EVT_WDF_WORKITEM AppleSpi3EvtKblWorkItem;
EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL AppleSpi3EvtIoDeviceControl;
EVT_VHF_ASYNC_OPERATION AppleSpi3EvtVhfGetFeature;
EVT_VHF_ASYNC_OPERATION AppleSpi3EvtVhfSetFeature;
EVT_VHF_ASYNC_OPERATION AppleSpi3EvtVhfWriteReport;
