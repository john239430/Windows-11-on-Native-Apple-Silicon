/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
#pragma once

#include <ntddk.h>
#include <wdf.h>
#include <initguid.h>
#include <vhf.h>

#include "AppleKbdBacklightCore.h"
#include "AppleKbdBacklightIoctl.h"
#include "AppleKbdBacklightLampArray.h"

/*
 * ACPI\NTAS0051 (\_SB.KBL0) publishes memory resources in this order:
 *   0: the board's keyboard FPWM register block
 *   1: the four-byte FPWM leaf PS register
 *   2: the optional four-byte parent PS register
 * Existing J414s and J614s/J616s firmware may instead publish the audited
 * PMGR page as resource 1 and omit resource 2.
 * The driver maps only what ACPI hands it and never fabricates an address;
 * the exact address pair selects audited PS offsets from
 * AppleKbdBacklightCore.c.  Unknown or mismatched pairs fail device start.
 */
#define APPLE_KBL_MIN_MEMORY_RESOURCE_COUNT 2u
#define APPLE_KBL_MAX_MEMORY_RESOURCE_COUNT 3u

/* m1n1 pmgr.c poll budget: bounded iterations, 1us stall per iteration. */
#define APPLE_KBL_PMGR_POLL_ITERATIONS 10000u
#define APPLE_KBL_PMGR_POLL_STALL_US   1u

#define APPLE_KBL_DEFAULT_BRIGHTNESS 128u
#define APPLE_KBL_PARAMETER_NAME     L"DefaultBrightness"
/* Seconds without key/trackpad activity before the backlight goes dark;
 * 0 keeps it on.  The screen turning off always darkens it. */
#define APPLE_KBL_DEFAULT_IDLE_OFF_SECONDS 30u
#define APPLE_KBL_IDLE_PARAMETER_NAME      L"IdleOffSeconds"
#define APPLE_KBL_MAX_IDLE_OFF_SECONDS     3600u

typedef struct _APPLE_KBL_MMIO {
    PUCHAR Base;
    ULONG Length;
    ULONGLONG PhysicalBase;
} APPLE_KBL_MMIO, *PAPPLE_KBL_MMIO;

typedef struct _APPLE_KBL_DEVICE_CONTEXT {
    APPLE_KBL_MMIO Pwm;
    APPLE_KBL_MMIO Pmgr;
    APPLE_KBL_MMIO PmgrParent;
    APPLE_KBL_PLATFORM_LAYOUT Platform;
    /*
     * StateLock serializes every FPWM register write and the state below
     * between the PnP/power callbacks (PASSIVE), the IOCTL queue (PASSIVE)
     * and the VHF feature callbacks (<= DISPATCH).  It is never held across
     * a PMGR power-state poll.
     */
    KSPIN_LOCK StateLock;
    /* Level the driver owns: DefaultBrightness at boot, then IOCTL sets.
     * Shown whenever the LampArray is autonomous. */
    ULONG AutonomousBrightness;
    /* Level last programmed (or to program on D0 entry). */
    ULONG Brightness;
    /* Windows Dynamic Lighting view of the backlight (HID LampArray). */
    APPLE_KBL_LAMPARRAY LampArray;
    VHFHANDLE Vhf;
    /* PS snapshot of ps_fpwm0 before this driver's first power-up, so D0
     * exit can put the domain back instead of leaking it on. */
    ULONG InitialLeafPs;
    BOOLEAN InitialLeafPsValid;
    /* Set only after the PMGR chain has settled ACTIVE; every FPWM MMIO
     * access is gated on it. */
    BOOLEAN PoweredOn;
    /* Set when GUID_CONSOLE_DISPLAY_STATE reports monitor off (0), forcing
     * PWM stopped during Modern Standby / display sleep without losing the
     * user's saved brightness. */
    BOOLEAN DisplayOff;
    /* Dark after IdleOffSeconds without input; only overrides what is shown. */
    BOOLEAN Idle;
    ULONG IdleOffSeconds;
    WDFTIMER IdleTimer;
    PVOID DisplayPowerCallback;
} APPLE_KBL_DEVICE_CONTEXT, *PAPPLE_KBL_DEVICE_CONTEXT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(
    APPLE_KBL_DEVICE_CONTEXT,
    AppleKblGetDeviceContext
    );

DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD AppleKblEvtDeviceAdd;
EVT_WDF_DEVICE_PREPARE_HARDWARE AppleKblEvtPrepareHardware;
EVT_WDF_DEVICE_RELEASE_HARDWARE AppleKblEvtReleaseHardware;
EVT_WDF_DEVICE_D0_ENTRY AppleKblEvtD0Entry;
EVT_WDF_DEVICE_D0_EXIT AppleKblEvtD0Exit;
EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL AppleKblEvtIoDeviceControl;
EVT_WDF_DEVICE_CONTEXT_CLEANUP AppleKblEvtDeviceCleanup;
EVT_VHF_ASYNC_OPERATION AppleKblEvtVhfGetFeature;
EVT_VHF_ASYNC_OPERATION AppleKblEvtVhfSetFeature;
EVT_WDF_TIMER AppleKblEvtIdleTimer;
