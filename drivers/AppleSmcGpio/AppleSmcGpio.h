/* SPDX-License-Identifier: MIT */

#pragma once

#include <ntddk.h>
#include <wdf.h>
/* IOCTL_GPIO_CONTROLLER_SPECIFIC_FUNCTION, which the DEVICE_CONTROL
 * preprocess must recognize; gpioclx.h does not pull it in. */
#include <gpio.h>
#include <gpioclx.h>
/* Defines GUID_DEVINTERFACE_APPLE_SMC's storage in this driver, so the SMC
 * device interface below is a real symbol and not just a declaration. */
#include <initguid.h>

#include "AppleSmcGpioHw.h"
/* GUID_DEVINTERFACE_APPLE_SMC: the interface this miniport publishes so
 * AppleSmcBattery.sys, which lives on a different devnode and owns no SMC
 * resources, can reach the read-only diagnostic surface. */
#include "../AppleSmc/AppleSmcIoctl.h"
#include "AppleSmcGpioCore.h"
#include "AppleSmcGpioIoctl.h"
#include "AppleSmcGpioTelemetry.h"

/*
 * GpioClx client miniport for the SMC GPIO block (\_SB.SMCG,
 * ACPI\NTAS0052). One bank of NTASI_SMCGPIO_TOTAL_PINS pins, output-only,
 * no interrupts; the only two servable pins are the J414s MTP reset lines
 * (25 = afe-reset, 26 = stm-reset). See AppleSmcGpioCore.h for the pinned
 * key map and README.md for the architecture.
 */
typedef struct _APPLE_SMCGPIO_CONTEXT {
    WDFDEVICE Device;
    APPLE_SMC_HW Hw;
    UINT64 ConnectedMask;

    /*
     * Counters behind the desktop-readable record.  key_reads_* is the point:
     * no SMC key has ever been read from Windows on this machine, and the
     * miniport is the only place that can observe one.
     */
    UINT32 BootAttempts;
    UINT32 BootSuccesses;
    UINT32 KeyReadsAttempted;
    UINT32 KeyReadsSucceeded;
    UINT32 PinWrites;
    /* Diagnostic calls serviced by the DEVICE_CONTROL preprocess -- the
     * battery transport's delivery path, since GpioClx never routes the
     * diagnostic IOCTL for a device-interface handle. */
    UINT32 DiagPreprocessServed;

    /*
     * Reset-line release at start (Parameters\ReleaseResetPinsAtStart, a
     * pin mask) and the connect-path counters behind the plain DWORD
     * diagnostics in the driver key (AppleSmcGpioPinDiag*).
     */
    UINT32 ReleaseAtStartMask;
    NTSTATUS ReleaseAtStartStatus;
    UINT32 ConnectCalls;
    UINT32 DisconnectCalls;
    NTSTATUS LastConnectRefusal;
    /* APPLE_SMCGPIO_DIAG_SET_MTP_RESET: the lines it drives (from the SMCG
     * _DSD "ntasp,smc-gpio-pin-afe-reset", read at prepare; 0 = none), the
     * status of that read, pin drives and the last level (0 asserted,
     * 1 released; 0xFFFFFFFF until first use). */
    UINT32 MtpResetMask;
    NTSTATUS MtpResetMaskStatus;
    UINT32 MtpResetDrives;
    UINT32 MtpResetLastLevel;
    /* The key family of every pin this driver writes
     * (NTASI_SMCGPIO_KEY_FORMAT_*), from the SMCG _DSD
     * "ntasp,smc-gpio-key-format" read at prepare, and the status of that
     * read.  "gP%02x" (apple,smc-gpio) unless the board says otherwise. */
    UINT32 KeyFormat;
    NTSTATUS KeyFormatStatus;

    /* Allow-listed DP-to-HDMI PCON / HDMI +5 V SMC keys from live ADT
     * /arm-io/dp2hdmi-gpio0 (APPLE_SMCGPIO_DIAG_SET_DP2HDMI_POWER). */
    BOOLEAN Dp2HdmiValid;
    BOOLEAN Dp2HdmiPwrIs64;
    UINT64  AllowedPinMask;
    UINT32  Dp2HdmiPwrKey;
    UINT32  Dp2HdmiPwrLo;
    UINT32  Dp2HdmiPwrHi;
    BOOLEAN HdmiPwrIs64;
    UINT32  HdmiPwrKey;
    UINT32  HdmiPwrLo;
    UINT32  HdmiPwrHi;

    /*
     * The record itself, plus the copy last written, so the IOCTL path only
     * rewrites the registry when something material actually changed.  See
     * AppleSmcGpioTelemetry.h for the layout and for why session_boot_status
     * and shmem_address exist nowhere else.
     */
    struct apple_smc_gpio_start_telemetry_v1 StartTelemetry;
    struct apple_smc_gpio_start_telemetry_v1 PublishedTelemetry;

    /*
     * 0.7.0.0 / 0.7.7.0: Ftst system-mode fan unlock tracking and autonomous
     * kernel thermal/fan watchdog with smoothed piecewise curve and overheat
     * shutdown protection.
     */
    BOOLEAN FtstProbed;
    BOOLEAN FtstSupported;
    BOOLEAN FtstUnlocked;
    UINT32 FanUserManualMask;
    UINT32 FanKernelManualMask;
    UINT32 FanCount;
    UINT32 FanMinRpm[4];
    UINT32 FanMaxRpm[4];
    UINT32 FanLastTargetRpm[4];
    UINT32 FanLastActualRpm[4];
    struct ntasi_smc_fan_curve_state FanCurve;
    UINT32 FanCurvePermille;
    LONG ThermalHotspotDeciC;
    LONG ThermalSmoothedDeciC;
    LONG ThermalPressure;
    UINT32 ThermalCriticalStreak;
    UINT32 ThermalOverheatTrips;
    ULONGLONG LastThermalPoll100ns;
    BOOLEAN ThermalCurveActive;
    BOOLEAN ThermalThreadStarted;
    KEVENT ThermalStopEvent;
    KEVENT ThermalDisplayWakeEvent;
    PVOID DisplayStateHandle;
    volatile LONG DisplayOff;
    PKTHREAD ThermalThread;
    ULONGLONG LastThermalRegWrite100ns;
    /* Set in StopController (under AppleSmcGpioHwLock) so preprocessed SMC
     * diag IOCTLs cannot re-boot Hw.SessionUp in D3 before hibernate power-off. */
    BOOLEAN ControllerStopped;
} APPLE_SMCGPIO_CONTEXT, *PAPPLE_SMCGPIO_CONTEXT;

DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD AppleSmcGpioEvtDeviceAdd;
EVT_WDF_DRIVER_UNLOAD AppleSmcGpioEvtDriverUnload;
/* Serves the diagnostic surface on the device-interface handle ahead of
 * GpioClx's queues; passes everything else down unchanged. */
EVT_WDFDEVICE_WDM_IRP_PREPROCESS AppleSmcGpioEvtWdmIoctlPreprocess;

GPIO_CLIENT_PREPARE_CONTROLLER AppleSmcGpioPrepareController;
GPIO_CLIENT_RELEASE_CONTROLLER AppleSmcGpioReleaseController;
GPIO_CLIENT_START_CONTROLLER AppleSmcGpioStartController;
GPIO_CLIENT_STOP_CONTROLLER AppleSmcGpioStopController;
GPIO_CLIENT_QUERY_CONTROLLER_BASIC_INFORMATION
    AppleSmcGpioQueryControllerBasicInformation;
GPIO_CLIENT_ENABLE_INTERRUPT AppleSmcGpioEnableInterrupt;
GPIO_CLIENT_DISABLE_INTERRUPT AppleSmcGpioDisableInterrupt;
GPIO_CLIENT_MASK_INTERRUPTS AppleSmcGpioMaskInterrupts;
GPIO_CLIENT_UNMASK_INTERRUPT AppleSmcGpioUnmaskInterrupt;
GPIO_CLIENT_QUERY_ACTIVE_INTERRUPTS AppleSmcGpioQueryActiveInterrupts;
GPIO_CLIENT_CLEAR_ACTIVE_INTERRUPTS AppleSmcGpioClearActiveInterrupts;
GPIO_CLIENT_CONNECT_IO_PINS AppleSmcGpioConnectIoPins;
GPIO_CLIENT_DISCONNECT_IO_PINS AppleSmcGpioDisconnectIoPins;
GPIO_CLIENT_READ_PINS_MASK AppleSmcGpioReadGpioPinsUsingMask;
GPIO_CLIENT_WRITE_PINS_MASK AppleSmcGpioWriteGpioPinsUsingMask;
GPIO_CLIENT_CONTROLLER_SPECIFIC_FUNCTION
    AppleSmcGpioControllerSpecificFunction;
