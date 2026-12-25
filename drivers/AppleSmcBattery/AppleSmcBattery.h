/* SPDX-License-Identifier: MIT */

#pragma once

#include <ntddk.h>
#include <wdf.h>
#include <initguid.h>
#include <batclass.h>

#include "AppleSmcBatteryCore.h"
#include "AppleSmcBatteryPlan.h"
#include "AppleSmcBatteryLink.h"
#include "AppleSmcBatteryTelemetry.h"

#define APPLE_SMC_BATTERY_TAG 'BbSA'

/*
 * AppleSmcBattery.sys -- the battc.sys battery-class miniport for the J414s.
 *
 * ACPI\NTAS0053 (\_SB.BAT0) --this driver--> battc.sys --> CompBatt.sys
 *                                 |
 *                                 +--IOCTL over GUID_DEVINTERFACE_APPLE_SMC-->
 *                                    AppleSmcGpio.sys (ACPI\NTAS0052)
 *                                    --RTKit ep 0x20--> SMC coprocessor
 *
 * The devnode has NO resources: BAT0's _CRS is an empty resource template, on
 * purpose.  SMCG claims the SMC ASC and SRAM windows exclusively and there is
 * no battery interrupt on this platform, so this driver allocates no MMIO, no
 * DMA and no GSIV.  Its entire transport is an IOCTL to the devnode that owns
 * the mailbox.
 *
 * FAIL-CLOSED PUBLICATION.  Three of the SMC encodings this decoder relies on
 * come from Asahi's macsmc-power.c and have never been observed on T6020
 * firmware (B0RM's byte order, the sign of B0AP/B0AC, and the 3800 mV/cell
 * energy scale).  Each degrades visibly:
 * ntasi_smc_battery_report_is_publishable() is false whenever the cell count,
 * the full-charge capacity or a resolvable remaining charge is missing, and
 * while it is false this driver reports NO battery at all -- QueryTag returns
 * STATUS_NO_SUCH_DEVICE.  Reporting a fabricated charge level is worse than
 * reporting no battery, and an absent battery is the honest rendering of "the
 * transport has not come up yet".
 *
 * NOTHING HERE WRITES.  READ_KEY is the only SMC command reachable from this
 * driver.  SetInformation always returns STATUS_NOT_SUPPORTED and
 * BATTERY_SET_CHARGE_SUPPORTED is deliberately absent from Capabilities: every
 * charge-control key changes real power hardware.
 */

typedef struct _APPLE_SMC_BATTERY_CONTEXT {
    WDFDEVICE Device;

    /* battc.sys handle from BatteryClassInitializeDevice. */
    PVOID ClassHandle;

    APPLE_SMC_BATTERY_LINK Link;

    /*
     * Guards Report/Publishable/Tag against the class driver's callbacks,
     * which arrive on arbitrary threads, and the polling thread that
     * refreshes them.  A fast mutex, not a spin lock: every reader is at
     * PASSIVE_LEVEL and the writer holds it only across a struct copy.
     */
    FAST_MUTEX Lock;
    struct ntasi_smc_battery_report Report;
    BOOLEAN Publishable;
    /*
     * battc's battery identity.  Incremented on every transition from "no
     * battery" to "battery present" so the class driver re-reads
     * BatteryInformation rather than trusting a stale copy.
     */
    ULONG Tag;
    /* The thresholds battc asked to be told about, if it asked. */
    BOOLEAN NotifyArmed;
    BATTERY_NOTIFY Notify;

    /* B0RM byte order from BCF0's width (see AppleSmcBatteryPollOnce). */
    BOOLEAN B0rmOrderKnown;
    BOOLEAN B0rmNative;
    ULONG B0rmOrderAttempts;

    /* Polling thread. */
    PKTHREAD PollThread;
    KEVENT PollStop;
    KEVENT PollWake;
    BOOLEAN PollRunning;

    /* Diagnostics, readable from a debugger without touching the SMC. */
    struct ntasi_smc_battery_poll_stats LastPoll;
    ULONG PollCount;
    ULONG PublishCount;
    volatile LONG DisplayOff;
    PVOID DisplayStateHandle;

    /*
     * The notification path's own bookkeeping.
     *
     * Every other field above is a LEVEL, and levels cannot distinguish a
     * driver that is answering correctly from one that stopped: both look
     * like the last thing they said.  These are the clocks and counters that
     * can, and they are the reason the record has a version 2 -- see
     * AppleSmcBatteryTelemetry.h.  Guarded by Lock, like the report itself.
     *
     * LastGoodPollInterruptTime is the ONLY monotonic one (KeQueryInterruptTime,
     * 100 ns units) because it is the one the staleness rule does arithmetic
     * on; a wall clock that an NTP step moves forwards would make a live
     * battery vanish.  The rest are KeQuerySystemTime so a reader can subtract
     * them from its own clock.
     */
    struct {
        ULONG64 LastGoodPollInterruptTime;
        ULONG64 LastPollStart;
        ULONG64 LastPollComplete;
        ULONG64 LastGoodPoll;
        ULONG64 LastNotify;
        ULONG64 LastPowerStateChange;
        ULONG64 LastQueryStatus;
        ULONG64 LastQueryTag;
        ULONG NotifyCount;
        ULONG NotifySkippedCount;
        ULONG QueryStatusCount;
        ULONG QueryTagCount;
        ULONG SetStatusNotifyCount;
        ULONG DisableStatusNotifyCount;
        ULONG MissedPassCount;
        ULONG StaleRefusalCount;
        ULONG PreviousPowerState;
        NTSTATUS LastNotifyStatus;
    } Trace;

    /*
     * Desktop-readable diagnostics.  The same facts as above, but written to
     * this driver's own software key as a fixed-width REG_BINARY record so
     * they survive without a kernel debugger -- see AppleSmcBatteryTelemetry.h
     * for the layout and for why the gate's inputs are the valuable part.
     * Guarded by Lock, like everything else the poll thread and the class
     * callbacks both touch.
     */
    struct apple_smc_battery_start_telemetry_v1 StartTelemetry;
} APPLE_SMC_BATTERY_CONTEXT, *PAPPLE_SMC_BATTERY_CONTEXT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(APPLE_SMC_BATTERY_CONTEXT,
                                   AppleSmcBatteryGetContext);

DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD AppleSmcBatteryEvtDeviceAdd;
EVT_WDF_DEVICE_PREPARE_HARDWARE AppleSmcBatteryEvtPrepareHardware;
EVT_WDF_DEVICE_D0_ENTRY AppleSmcBatteryEvtD0Entry;
EVT_WDF_DEVICE_D0_EXIT AppleSmcBatteryEvtD0Exit;
EVT_WDF_DEVICE_SELF_MANAGED_IO_CLEANUP
    AppleSmcBatteryEvtSelfManagedIoCleanup;
EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL AppleSmcBatteryEvtIoDeviceControl;
EVT_WDFDEVICE_WDM_IRP_PREPROCESS AppleSmcBatteryEvtWdmPreprocessDeviceControl;

BCLASS_QUERY_TAG_CALLBACK AppleSmcBatteryQueryTag;
BCLASS_QUERY_INFORMATION_CALLBACK AppleSmcBatteryQueryInformation;
BCLASS_QUERY_STATUS_CALLBACK AppleSmcBatteryQueryStatus;
BCLASS_SET_INFORMATION_CALLBACK AppleSmcBatterySetInformation;
BCLASS_SET_STATUS_NOTIFY_CALLBACK AppleSmcBatterySetStatusNotify;
BCLASS_DISABLE_STATUS_NOTIFY_CALLBACK AppleSmcBatteryDisableStatusNotify;
