/* SPDX-License-Identifier: MIT */

#include "AppleSmcBattery.h"

/*
 * KMDF binding for the SMC-backed battery.  Everything decidable offline lives
 * in AppleSmcBatteryCore.c (what a payload means) and AppleSmcBatteryPlan.c
 * (which keys, how often, when to notify), both host-tested.  This file is the
 * part that needs Windows: PnP/power, the battc registration, the class
 * callbacks, and the polling thread.
 *
 * See AppleSmcBattery.h for the architecture and the fail-closed rule, and
 * drivers/AppleSmcBattery/README.md for why this is a miniport and not a PNP0C0A
 * control-method battery.
 */

#ifndef APPLE_SMC_BATTERY_ENABLE_DIAGNOSTICS
#define APPLE_SMC_BATTERY_ENABLE_DIAGNOSTICS 1
#endif

#if APPLE_SMC_BATTERY_ENABLE_DIAGNOSTICS
#define BATT_LOG(_level, _format, ...)                                      \
    KdPrintEx((DPFLTR_IHVDRIVER_ID, (_level),                               \
               "AppleSmcBattery: " _format, __VA_ARGS__))
#else
#define BATT_LOG(_level, _format, ...) do { } while (0)
#endif

/* Manufacturer and model strings.  Static and honest: BMDN/BMSN are ch8*
 * keys whose contents have never been read on this machine, and inventing a
 * serial number is worse than declining to report one. */
static const WCHAR AppleSmcBatteryManufacturer[] = L"Apple";
static const WCHAR AppleSmcBatteryDeviceName[] = L"Apple Battery";
static const WCHAR AppleSmcBatteryUniqueId[] = L"AppleSmcBattery0";

static KSTART_ROUTINE AppleSmcBatteryPollThread;

/* -- telemetry ------------------------------------------------------------- *
 *
 * A fixed-width REG_BINARY record on this driver's OWN software key
 * (PLUGPLAY_REGKEY_DRIVER), never the device key -- a real defect in this
 * tree's AppleDisplay implementation lost device-key telemetry silently, and
 * every failure below is logged rather than swallowed.  See
 * AppleSmcBatteryTelemetry.h for the layout and for why the publication
 * gate's inputs are the valuable part: from the desktop, "no battery" is
 * indistinguishable from "driver never loaded", and this record is the only
 * thing that tells them apart.
 */

/*
 * Flags that are statements about history rather than about the present, so
 * a refresh must not clear them.  "This driver was once publishable" and
 * "battc was once handed a tag" are exactly the facts that would otherwise be
 * erased by the next failing poll.
 */
#define APPLE_SMC_BATTERY_TELEMETRY_STICKY_FLAGS                             \
    (APPLE_SMC_BATTERY_TELEMETRY_FLAG_EVER_PUBLISHABLE |                     \
     APPLE_SMC_BATTERY_TELEMETRY_FLAG_TAG_SERVED |                           \
     APPLE_SMC_BATTERY_TELEMETRY_FLAG_TAG_REFUSED |                          \
     APPLE_SMC_BATTERY_TELEMETRY_FLAG_STALE |                                \
     APPLE_SMC_BATTERY_TELEMETRY_FLAG_UNEXPECTED_CRS)

/*
 * Two clocks, deliberately.
 *
 * The record's timestamps are KeQuerySystemTime (100 ns since 1601, i.e. a
 * FILETIME) so that one registry read plus the reader's own clock gives an age
 * in seconds with no second sample and no correlation.
 *
 * The staleness RULE runs on KeQueryInterruptTime, which is monotonic.  A wall
 * clock that an NTP step moves forwards would otherwise make a perfectly live
 * battery disappear off the taskbar.
 */
static ULONG64
AppleSmcBatterySystemTime(
    VOID
    )
{
    LARGE_INTEGER now;

    KeQuerySystemTime(&now);
    return (ULONG64)now.QuadPart;
}

static ULONG64
AppleSmcBatteryMonotonicMs(
    VOID
    )
{
    return KeQueryInterruptTime() / 10000ull;
}

/* Stage is monotonic: it records the furthest point ever reached, so a link
 * that comes up and then drops still says the transport once worked. */
static VOID
AppleSmcBatteryStageReached(
    PAPPLE_SMC_BATTERY_CONTEXT Context,
    enum apple_smc_battery_stage Stage
    )
{
    if ((uint32_t)Stage > Context->StartTelemetry.stage)
        Context->StartTelemetry.stage = (uint32_t)Stage;
}

/* Caller holds Context->Lock (or is still single-threaded in EvtDeviceAdd). */
static VOID
AppleSmcBatteryRefreshTelemetry(
    PAPPLE_SMC_BATTERY_CONTEXT Context
    )
{
    struct apple_smc_battery_start_telemetry_v1 *record =
        &Context->StartTelemetry;
    uint32_t flags;

    record->signature = APPLE_SMC_BATTERY_TELEMETRY_SIGNATURE;
    record->version = APPLE_SMC_BATTERY_TELEMETRY_VERSION;
    record->size = (uint32_t)sizeof(*record);

    flags = record->flags & APPLE_SMC_BATTERY_TELEMETRY_STICKY_FLAGS;
    if (Context->ClassHandle != NULL)
        flags |= APPLE_SMC_BATTERY_TELEMETRY_FLAG_CLASS_REGISTERED;
    if (Context->PollRunning)
        flags |= APPLE_SMC_BATTERY_TELEMETRY_FLAG_POLL_RUNNING;
    if (Context->Link.Open)
        flags |= APPLE_SMC_BATTERY_TELEMETRY_FLAG_LINK_OPEN;
    if (Context->Link.SessionUp != 0)
        flags |= APPLE_SMC_BATTERY_TELEMETRY_FLAG_SESSION_UP;
    if (Context->Link.Crashed != 0)
        flags |= APPLE_SMC_BATTERY_TELEMETRY_FLAG_SESSION_CRASHED;
    if (Context->Publishable) {
        flags |= APPLE_SMC_BATTERY_TELEMETRY_FLAG_PUBLISHABLE |
                 APPLE_SMC_BATTERY_TELEMETRY_FLAG_EVER_PUBLISHABLE;
    }
    if (Context->Report.remaining_used_big_endian)
        flags |= APPLE_SMC_BATTERY_TELEMETRY_FLAG_REMAINING_SWAPPED;
    if (Context->Report.temperature_valid)
        flags |= APPLE_SMC_BATTERY_TELEMETRY_FLAG_TEMPERATURE_VALID;
    /*
     * Recomputed from the recorded statuses rather than latched, so a
     * transport that starts answering (a fixed AppleSmcGpio deployed under a
     * running system) clears it on the next pass.  The verdict logic is
     * host-tested; see AppleSmcBatteryPlan.h for why this one status can
     * only mean GpioClx refused to route the call.
     */
    if (ntasi_smc_battery_link_classify(
            Context->Link.OpenCount,
            (int32_t)Context->Link.LastOpenStatus,
            (int32_t)Context->Link.LastQueryStatus) ==
        NTASI_SMC_BATTERY_LINK_UNROUTABLE)
        flags |= APPLE_SMC_BATTERY_TELEMETRY_FLAG_TRANSPORT_UNROUTABLE;
    record->flags = flags;

    /* Transport, all four statuses as the link itself produced them. */
    record->shmem_address = Context->Link.ShmemAddress;
    record->link_open_status = (int32_t)Context->Link.LastOpenStatus;
    record->link_query_status = (int32_t)Context->Link.LastQueryStatus;
    record->last_key_info_status = (int32_t)Context->Link.LastKeyInfoStatus;
    record->last_read_key_status = (int32_t)Context->Link.LastReadKeyStatus;
    record->last_result_code = Context->Link.LastResultCode;
    record->consecutive_failures = Context->Link.ConsecutiveFailures;
    record->link_open_count = Context->Link.OpenCount;

    /*
     * The publication gate's inputs, verbatim.  Together these four say which
     * of the three fatal warnings fired, or which of the two capacity
     * sentinels is still unknown -- which is the whole reason Windows is
     * being told there is no battery.
     */
    record->gate_warnings = Context->Report.warnings;
    record->gate_fatal_warnings =
        Context->Report.warnings & NTASI_SMC_BATTERY_FATAL_MASK;
    record->gate_capacity_mwh = Context->Report.capacity_mwh;
    record->gate_full_charged_capacity_mwh =
        Context->Report.full_charged_capacity_mwh;
    record->gate_designed_capacity_mwh =
        Context->Report.designed_capacity_mwh;
    record->gate_remaining_mah = Context->Report.remaining_mah;
    record->gate_charge_state = (uint32_t)Context->Report.charge_state;
    record->gate_power_state = Context->Report.power_state;
    record->gate_nominal_pack_voltage_mv =
        Context->Report.nominal_pack_voltage_mv;

    record->poll_attempted = Context->LastPoll.attempted;
    record->poll_decoded = Context->LastPoll.decoded;
    record->poll_unreadable = Context->LastPoll.unreadable;
    record->poll_width_refused = Context->LastPoll.width_refused;
    record->poll_required_missing = Context->LastPoll.required_missing;
    record->poll_count = Context->PollCount;
    record->publish_count = Context->PublishCount;
    record->battery_tag = Context->Tag;

    /* Version 2: the notification path.  Levels above, clocks and rates here;
     * see AppleSmcBatteryTelemetry.h for why a level cannot tell a driver that
     * is answering correctly from one that stopped. */
    record->last_poll_start_time = Context->Trace.LastPollStart;
    record->last_poll_complete_time = Context->Trace.LastPollComplete;
    record->last_good_poll_time = Context->Trace.LastGoodPoll;
    record->last_notify_time = Context->Trace.LastNotify;
    record->last_power_state_change_time = Context->Trace.LastPowerStateChange;
    record->last_query_status_time = Context->Trace.LastQueryStatus;
    record->last_query_tag_time = Context->Trace.LastQueryTag;
    record->driver_version = APPLE_SMC_BATTERY_TELEMETRY_DRIVER_VERSION;
    record->last_notify_status = (int32_t)Context->Trace.LastNotifyStatus;
    record->notify_count = Context->Trace.NotifyCount;
    record->notify_skipped_count = Context->Trace.NotifySkippedCount;
    record->query_status_count = Context->Trace.QueryStatusCount;
    record->query_tag_count = Context->Trace.QueryTagCount;
    record->set_status_notify_count = Context->Trace.SetStatusNotifyCount;
    record->disable_status_notify_count =
        Context->Trace.DisableStatusNotifyCount;
    record->missed_pass_count = Context->Trace.MissedPassCount;
    record->stale_refusal_count = Context->Trace.StaleRefusalCount;
    record->previous_power_state = Context->Trace.PreviousPowerState;
    /* What battc asked to be woken for, verbatim, whether or not it is armed
     * right now -- DisableStatusNotify zeroes the criteria, and "battc asked
     * for nothing" and "battc never asked" must not look alike. */
    record->notify_power_state = Context->Notify.PowerState;
    record->notify_low_capacity_mwh = Context->Notify.LowCapacity;
    record->notify_high_capacity_mwh = Context->Notify.HighCapacity;
    record->stale_limit_ms = NTASI_SMC_BATTERY_STALE_LIMIT_MS;

    /*
     * The success marker is written once and never cleared: its ABSENCE is
     * the evidence.  A record whose success_marker is zero is a positive
     * statement that this driver never once had a publishable report, which
     * nothing else in the system records.
     */
    if (Context->Publishable &&
        record->success_marker !=
            APPLE_SMC_BATTERY_TELEMETRY_SUCCESS_MARKER) {
        record->success_marker = APPLE_SMC_BATTERY_TELEMETRY_SUCCESS_MARKER;
    }
}

static VOID
AppleSmcBatteryWriteTelemetry(
    WDFDEVICE Device,
    struct apple_smc_battery_start_telemetry_v1 *Record
    )
{
    DECLARE_CONST_UNICODE_STRING(valueName,
                                 APPLE_SMC_BATTERY_TELEMETRY_VALUE);
    WDFKEY key;
    NTSTATUS status;

    PAGED_CODE();

    status = WdfDeviceOpenRegistryKey(Device, PLUGPLAY_REGKEY_DRIVER,
                                      KEY_SET_VALUE, WDF_NO_OBJECT_ATTRIBUTES,
                                      &key);
    if (!NT_SUCCESS(status)) {
        BATT_LOG(DPFLTR_ERROR_LEVEL,
                 "telemetry not published: cannot open the driver registry "
                 "key (%08lX)\n", (ULONG)status);
        return;
    }
    status = WdfRegistryAssignValue(key, &valueName, REG_BINARY,
                                    (ULONG)sizeof(*Record), Record);
    if (!NT_SUCCESS(status)) {
        BATT_LOG(DPFLTR_ERROR_LEVEL,
                 "telemetry not published: WdfRegistryAssignValue failed "
                 "(%08lX)\n", (ULONG)status);
    }
    WdfRegistryClose(key);
}

/*
 * Assemble under the lock, write outside it.
 *
 * ExAcquireFastMutex raises IRQL to APC_LEVEL and every registry operation
 * requires PASSIVE_LEVEL, so the record is snapshotted into a local and the
 * write happens after the mutex is dropped.  Doing it the other way round
 * would be a bug that only shows up as a checked-build assertion.
 */
static VOID
AppleSmcBatteryPublishTelemetry(
    PAPPLE_SMC_BATTERY_CONTEXT Context
    )
{
    struct apple_smc_battery_start_telemetry_v1 snapshot;

    PAGED_CODE();

    ExAcquireFastMutex(&Context->Lock);
    AppleSmcBatteryRefreshTelemetry(Context);
    snapshot = Context->StartTelemetry;
    ExReleaseFastMutex(&Context->Lock);

    AppleSmcBatteryWriteTelemetry(Context->Device, &snapshot);
}

/* -- driver / device ------------------------------------------------------- */

NTSTATUS
DriverEntry(
    PDRIVER_OBJECT DriverObject,
    PUNICODE_STRING RegistryPath
    )
{
    WDF_DRIVER_CONFIG config;

    WDF_DRIVER_CONFIG_INIT(&config, AppleSmcBatteryEvtDeviceAdd);
    return WdfDriverCreate(DriverObject, RegistryPath,
                           WDF_NO_OBJECT_ATTRIBUTES, &config, WDF_NO_HANDLE);
}

NTSTATUS
AppleSmcBatteryEvtDeviceAdd(
    WDFDRIVER Driver,
    PWDFDEVICE_INIT DeviceInit
    )
{
    WDF_OBJECT_ATTRIBUTES attributes;
    WDF_PNPPOWER_EVENT_CALLBACKS callbacks;
    WDF_IO_QUEUE_CONFIG queueConfig;
    PAPPLE_SMC_BATTERY_CONTEXT context;
    WDFDEVICE device;
    NTSTATUS status;

    UNREFERENCED_PARAMETER(Driver);

    PAGED_CODE();

    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&callbacks);
    callbacks.EvtDevicePrepareHardware = AppleSmcBatteryEvtPrepareHardware;
    callbacks.EvtDeviceD0Entry = AppleSmcBatteryEvtD0Entry;
    callbacks.EvtDeviceD0Exit = AppleSmcBatteryEvtD0Exit;
    callbacks.EvtDeviceSelfManagedIoCleanup =
        AppleSmcBatteryEvtSelfManagedIoCleanup;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &callbacks);

    /*
     * Battery IOCTLs go to battc as raw IRPs, before KMDF makes a WDFREQUEST
     * out of them.  battc completes (or pends, with its own cancel routine)
     * every IRP it accepts, so a WDFREQUEST wrapped around one is never
     * returned to the framework and KMDF counts it as driver-owned forever.
     * J815 boot 23: a driver update sent IRP_MN_QUERY_REMOVE to NTAS0053 and
     * it never completed ("Detected driver hang while installing device"),
     * which held the PnP engine until power-off; Windows shutdown spins on
     * the same kind of wait.  Only what battc refuses (STATUS_NOT_SUPPORTED)
     * reaches the queue below.
     */
    {
        UCHAR major = IRP_MJ_DEVICE_CONTROL;

        status = WdfDeviceInitAssignWdmIrpPreprocessCallback(
            DeviceInit, AppleSmcBatteryEvtWdmPreprocessDeviceControl,
            major, NULL, 0);
        if (!NT_SUCCESS(status))
            return status;
    }

    /* battc's IOCTL contract is METHOD_BUFFERED throughout (poclass.h). */
    WdfDeviceInitSetIoType(DeviceInit, WdfDeviceIoBuffered);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes,
                                            APPLE_SMC_BATTERY_CONTEXT);
    /* Every callback here blocks on a bounded SMC mailbox poll in another
     * driver, so none of them may run above PASSIVE_LEVEL. */
    attributes.ExecutionLevel = WdfExecutionLevelPassive;
    status = WdfDeviceCreate(&DeviceInit, &attributes, &device);
    if (!NT_SUCCESS(status))
        return status;

    context = AppleSmcBatteryGetContext(device);
    RtlZeroMemory(context, sizeof(*context));
    context->Device = device;
    ExInitializeFastMutex(&context->Lock);
    KeInitializeEvent(&context->PollStop, NotificationEvent, FALSE);
    KeInitializeEvent(&context->PollWake, SynchronizationEvent, FALSE);
    AppleSmcBatteryLinkInit(&context->Link);
    ntasi_smc_battery_poll_stats_init(&context->LastPoll);
    ntasi_smc_battery_derive(NULL, &context->Report);
    context->Publishable = FALSE;
    context->Tag = BATTERY_TAG_INVALID;

    /* GUID_DEVICE_BATTERY is what CompBatt enumerates (poclass.h:47). */
    status = WdfDeviceCreateDeviceInterface(device, &GUID_DEVICE_BATTERY,
                                            NULL);
    if (!NT_SUCCESS(status))
        return status;

    /*
     * PARALLEL, AND NOT POWER-MANAGED.  Both are load-bearing.  Do not
     * "simplify" either back -- a sequential queue here hangs the whole
     * machine's boot, and it was measured doing exactly that on J414s.
     *
     * WHY PARALLEL IS MANDATORY.  battc completes the IRP OUTSIDE KMDF.
     * BatteryClassIoctl() calls IoCompleteRequest() itself for every control
     * code it handles, and returns STATUS_NOT_SUPPORTED (leaving the IRP
     * untouched) only for the codes it does not.  So on the handled path --
     * the normal path -- the WDFREQUEST is never completed, forwarded or
     * requeued through any KMDF API, and those three are the ONLY things that
     * let a WdfIoQueueDispatchSequential queue present its next request.  A
     * sequential queue therefore stops dispatching forever after the FIRST
     * battery IOCTL, and every battery client sends at least
     * IOCTL_BATTERY_QUERY_TAG and then QUERY_INFORMATION/QUERY_STATUS.
     *
     * That is not "a slow battery".  The second caller blocks in a
     * synchronous IOCTL that can never complete, and a battery's callers
     * include drivers that enumerate GUID_DEVICE_BATTERY from inside an
     * IoRegisterPlugPlayNotification callback -- which the kernel delivers
     * while holding the PnP notification ERESOURCE exclusive.  Blocking there
     * stops ALL PnP enumeration on the machine.  Measured: with NTAS0053
     * published, boot hung with all 10 CPUs in HalProcessorIdle, CAD.sys stuck
     * at DeviceNodeInitialized under PnpNotifyDriverCallback, and nothing
     * enumerated after it (no Wi-Fi, no Bluetooth, no display).
     *
     * WHY CONCURRENCY IS SAFE.  The IOCTL path never touches the SMC.  The
     * class callbacks below read only Report/Publishable/Tag/Notify, every one
     * of them under Context->Lock, and AppleSmcBatteryCore/Plan are pure
     * functions over caller-supplied storage with no file-scope mutable state.
     * The SMC session (Context->Link) has exactly one user, the poll thread;
     * the only two places that close it (D0Exit, SelfManagedIoCleanup) join
     * that thread first via AppleSmcBatteryStopPolling.  Nothing on the IOCTL
     * side can reach the mailbox, so there is nothing here to serialise.
     *
     * WHY NOT POWER-MANAGED.  A power-managed default queue on an FDO
     * withholds requests whenever the device is not in D0 and is drained on
     * every D0Exit.  Battery state has to be answerable across power
     * transitions, and the drain would additionally wait on requests that
     * battc completed behind KMDF's back and that therefore never come back.
     */
    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&queueConfig,
                                           WdfIoQueueDispatchParallel);
    queueConfig.PowerManaged = WdfFalse;
    queueConfig.EvtIoDeviceControl = AppleSmcBatteryEvtIoDeviceControl;
    status = WdfIoQueueCreate(device, &queueConfig, WDF_NO_OBJECT_ATTRIBUTES,
                              WDF_NO_HANDLE);
    context->StartTelemetry.terminal_status = (int32_t)status;
    if (!NT_SUCCESS(status))
        return status;

    /*
     * Publish once here, before anything can fail.  A record that exists with
     * stage == DEVICE_ADD is proof the INF bound and DriverEntry ran; no
     * record at all means the package never reached the devnode.  Those are
     * the same picture in Device Manager.
     */
    AppleSmcBatteryStageReached(context, APPLE_SMC_BATTERY_STAGE_DEVICE_ADD);
    AppleSmcBatteryPublishTelemetry(context);
    return STATUS_SUCCESS;
}

/* {6fe69556-704a-47a0-8f24-c28d936fda47} GUID_CONSOLE_DISPLAY_STATE */
static const GUID kBattGuidConsoleDisplayState = {
    0x6fe69556u, 0x704au, 0x47a0u,
    { 0x8fu, 0x24u, 0xc2u, 0x8du, 0x93u, 0x6fu, 0xdau, 0x47u }
};

static NTSTATUS
AppleSmcBatteryDisplayStateCallback(
    _In_ LPCGUID SettingGuid,
    _In_reads_bytes_(ValueLength) PVOID Value,
    _In_ ULONG ValueLength,
    _Inout_opt_ PVOID Context
    )
{
    PAPPLE_SMC_BATTERY_CONTEXT context = (PAPPLE_SMC_BATTERY_CONTEXT)Context;
    LONG off;
    LONG prev;

    if (context == NULL || SettingGuid == NULL || Value == NULL ||
        ValueLength < sizeof(ULONG))
        return STATUS_SUCCESS;
    if (!RtlEqualMemory(SettingGuid, &kBattGuidConsoleDisplayState, sizeof(GUID)))
        return STATUS_SUCCESS;

    off = (*(const ULONG *)Value == 0u) ? 1 : 0;
    prev = InterlockedExchange(&context->DisplayOff, off);
    if (off == 0 && prev != 0 && context->PollRunning)
        KeSetEvent(&context->PollWake, IO_NO_INCREMENT, FALSE);
    return STATUS_SUCCESS;
}

NTSTATUS
AppleSmcBatteryEvtPrepareHardware(
    WDFDEVICE Device,
    WDFCMRESLIST ResourcesRaw,
    WDFCMRESLIST ResourcesTranslated
    )
{
    PAPPLE_SMC_BATTERY_CONTEXT context = AppleSmcBatteryGetContext(Device);
    ULONG count;
    ULONG index;

    UNREFERENCED_PARAMETER(ResourcesRaw);

    PAGED_CODE();

    /*
     * BAT0's _CRS is an empty resource template and this driver depends on
     * that.  Anything at all in the translated list means the firmware and
     * the driver disagree about what this devnode is -- most plausibly a
     * future edit that gave BAT0 the SMC windows, which would take them from
     * SMCG and break the MTP reset lines.  Fail closed and say so.
     */
    count = WdfCmResourceListGetCount(ResourcesTranslated);
    if (count != 0) {
        for (index = 0; index < count; index++) {
            BATT_LOG(DPFLTR_ERROR_LEVEL,
                     "unexpected _CRS resource %u type %u\n",
                     index,
                     (unsigned)WdfCmResourceListGetDescriptor(
                                   ResourcesTranslated, index)->Type);
        }
        /*
         * PnP renders this as problem=10 / 0xC0000182 on the devnode, the
         * same code half a dozen unrelated failures produce.  Keep the real
         * one, and say which check refused, before returning.
         */
        context->StartTelemetry.flags |=
            APPLE_SMC_BATTERY_TELEMETRY_FLAG_UNEXPECTED_CRS;
        context->StartTelemetry.prepare_hardware_status =
            (int32_t)STATUS_DEVICE_CONFIGURATION_ERROR;
        context->StartTelemetry.terminal_status =
            (int32_t)STATUS_DEVICE_CONFIGURATION_ERROR;
        AppleSmcBatteryPublishTelemetry(context);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    if (context->DisplayStateHandle == NULL) {
        if (!NT_SUCCESS(PoRegisterPowerSettingCallback(
                WdfDeviceWdmGetDeviceObject(Device),
                &kBattGuidConsoleDisplayState,
                AppleSmcBatteryDisplayStateCallback,
                context,
                &context->DisplayStateHandle))) {
            context->DisplayStateHandle = NULL;
        }
    }

    context->StartTelemetry.prepare_hardware_status = (int32_t)STATUS_SUCCESS;
    context->StartTelemetry.terminal_status = (int32_t)STATUS_SUCCESS;
    AppleSmcBatteryStageReached(context,
                                APPLE_SMC_BATTERY_STAGE_PREPARE_HARDWARE);
    AppleSmcBatteryPublishTelemetry(context);
    return STATUS_SUCCESS;
}

/* -- battc registration ---------------------------------------------------- */

static NTSTATUS
AppleSmcBatteryRegisterClass(
    PAPPLE_SMC_BATTERY_CONTEXT Context
    )
{
    BATTERY_MINIPORT_INFO info;

    PAGED_CODE();

    if (Context->ClassHandle != NULL)
        return STATUS_SUCCESS;

    RtlZeroMemory(&info, sizeof(info));
    info.MajorVersion = BATTERY_CLASS_MAJOR_VERSION;
    info.MinorVersion = BATTERY_CLASS_MINOR_VERSION;
    info.Context = Context;
    info.QueryTag = AppleSmcBatteryQueryTag;
    info.QueryInformation = AppleSmcBatteryQueryInformation;
    info.SetInformation = AppleSmcBatterySetInformation;
    info.QueryStatus = AppleSmcBatteryQueryStatus;
    info.SetStatusNotify = AppleSmcBatterySetStatusNotify;
    info.DisableStatusNotify = AppleSmcBatteryDisableStatusNotify;
    info.Pdo = WdfDeviceWdmGetPhysicalDevice(Context->Device);
    info.DeviceName = NULL;

    return BatteryClassInitializeDevice(&info, &Context->ClassHandle);
}

NTSTATUS
AppleSmcBatteryEvtD0Entry(
    WDFDEVICE Device,
    WDF_POWER_DEVICE_STATE PreviousState
    )
{
    PAPPLE_SMC_BATTERY_CONTEXT context = AppleSmcBatteryGetContext(Device);
    OBJECT_ATTRIBUTES threadAttributes;
    HANDLE threadHandle;
    NTSTATUS status;

    UNREFERENCED_PARAMETER(PreviousState);

    PAGED_CODE();

    status = AppleSmcBatteryRegisterClass(context);
    /*
     * battc's own result, kept before KMDF turns a D0Entry failure into a
     * devnode problem code that names neither the callee nor the reason.
     */
    context->StartTelemetry.class_register_status = (int32_t)status;
    if (!NT_SUCCESS(status)) {
        BATT_LOG(DPFLTR_ERROR_LEVEL,
                 "BatteryClassInitializeDevice failed (%08lX)\n",
                 (ULONG)status);
        context->StartTelemetry.terminal_status = (int32_t)status;
        AppleSmcBatteryPublishTelemetry(context);
        return status;
    }
    AppleSmcBatteryStageReached(context,
                                APPLE_SMC_BATTERY_STAGE_CLASS_REGISTERED);

    /*
     * A dedicated system thread, not a WDF timer.  One poll is up to 22
     * bounded mailbox round trips against a coprocessor that is also the
     * system PMU; parking that on a shared KMDF worker would make an SMC that
     * is slow to answer everyone else's problem.
     */
    if (context->PollRunning) {
        context->StartTelemetry.terminal_status = (int32_t)STATUS_SUCCESS;
        AppleSmcBatteryPublishTelemetry(context);
        return STATUS_SUCCESS;
    }

    KeClearEvent(&context->PollStop);
    InitializeObjectAttributes(&threadAttributes, NULL, OBJ_KERNEL_HANDLE,
                               NULL, NULL);
    status = PsCreateSystemThread(&threadHandle, THREAD_ALL_ACCESS,
                                  &threadAttributes, NULL, NULL,
                                  AppleSmcBatteryPollThread, context);
    context->StartTelemetry.poll_thread_status = (int32_t)status;
    if (!NT_SUCCESS(status)) {
        BATT_LOG(DPFLTR_ERROR_LEVEL, "poll thread not created (%08lX)\n",
                 (ULONG)status);
        context->StartTelemetry.terminal_status = (int32_t)status;
        AppleSmcBatteryPublishTelemetry(context);
        return status;
    }

    status = ObReferenceObjectByHandle(threadHandle, THREAD_ALL_ACCESS,
                                       *PsThreadType, KernelMode,
                                       (PVOID *)&context->PollThread, NULL);
    (VOID)ZwClose(threadHandle);
    context->StartTelemetry.poll_thread_status = (int32_t)status;
    if (!NT_SUCCESS(status)) {
        /* The thread is already running; stop it rather than leak it. */
        KeSetEvent(&context->PollStop, IO_NO_INCREMENT, FALSE);
        context->PollThread = NULL;
        context->StartTelemetry.terminal_status = (int32_t)status;
        AppleSmcBatteryPublishTelemetry(context);
        return status;
    }

    context->PollRunning = TRUE;
    context->StartTelemetry.terminal_status = (int32_t)STATUS_SUCCESS;
    AppleSmcBatteryStageReached(context, APPLE_SMC_BATTERY_STAGE_POLL_RUNNING);
    AppleSmcBatteryPublishTelemetry(context);
    return STATUS_SUCCESS;
}

static VOID
AppleSmcBatteryStopPolling(
    PAPPLE_SMC_BATTERY_CONTEXT Context
    )
{
    PAGED_CODE();

    if (!Context->PollRunning)
        return;

    KeSetEvent(&Context->PollStop, IO_NO_INCREMENT, FALSE);
    KeSetEvent(&Context->PollWake, IO_NO_INCREMENT, FALSE);
    if (Context->PollThread != NULL) {
        (VOID)KeWaitForSingleObject(Context->PollThread, Executive,
                                    KernelMode, FALSE, NULL);
        ObDereferenceObject(Context->PollThread);
        Context->PollThread = NULL;
    }
    Context->PollRunning = FALSE;
}

NTSTATUS
AppleSmcBatteryEvtD0Exit(
    WDFDEVICE Device,
    WDF_POWER_DEVICE_STATE TargetState
    )
{
    PAPPLE_SMC_BATTERY_CONTEXT context = AppleSmcBatteryGetContext(Device);

    UNREFERENCED_PARAMETER(TargetState);

    PAGED_CODE();

    AppleSmcBatteryStopPolling(context);
    AppleSmcBatteryLinkClose(&context->Link);
    /* Last write while the device still exists, so the final state survives a
     * clean power-down rather than whatever the last poll happened to see. */
    context->StartTelemetry.terminal_status = (int32_t)STATUS_SUCCESS;
    AppleSmcBatteryPublishTelemetry(context);
    return STATUS_SUCCESS;
}

VOID
AppleSmcBatteryEvtSelfManagedIoCleanup(
    WDFDEVICE Device
    )
{
    PAPPLE_SMC_BATTERY_CONTEXT context = AppleSmcBatteryGetContext(Device);

    PAGED_CODE();

    if (context->DisplayStateHandle != NULL) {
        PoUnregisterPowerSettingCallback(context->DisplayStateHandle);
        context->DisplayStateHandle = NULL;
    }
    AppleSmcBatteryStopPolling(context);
    AppleSmcBatteryLinkClose(&context->Link);
    if (context->ClassHandle != NULL) {
        (VOID)BatteryClassUnload(context->ClassHandle);
        context->ClassHandle = NULL;
    }
}

/* -- polling --------------------------------------------------------------- */

/*
 * Is the report still an answer?
 *
 * Caller holds Context->Lock.  This is the second half of the fail-closed
 * rule: ntasi_smc_battery_report_is_publishable() refuses a report that is
 * INCOMPLETE, and this refuses one that is merely OLD.  They are the same
 * defect -- presenting a number nobody has verified -- separated only by a
 * delay, and the old one is the more dangerous of the two because it looks
 * exactly like a working battery.  A poll loop that stops (the SMC link goes
 * away, or the owning devnode's IOCTL never returns) would otherwise leave the
 * last charge level, the last AC state and the last charging state on the
 * taskbar for as long as the machine runs.
 */
static BOOLEAN
AppleSmcBatteryReportIsLive(
    PAPPLE_SMC_BATTERY_CONTEXT Context
    )
{
    if (!Context->Publishable || Context->Tag == BATTERY_TAG_INVALID)
        return FALSE;

    if (!ntasi_smc_battery_report_is_stale(
            Context->Trace.LastGoodPollInterruptTime / 10000ull,
            AppleSmcBatteryMonotonicMs(),
            NTASI_SMC_BATTERY_STALE_LIMIT_MS))
        return TRUE;

    /*
     * Recorded, because this is the one refusal whose inputs all look healthy:
     * the gate passed, the capacities are real, and Windows is being told
     * there is no battery anyway.  Without the flag and the count that is
     * indistinguishable from the transport never having come up.
     */
    Context->StartTelemetry.flags |= APPLE_SMC_BATTERY_TELEMETRY_FLAG_STALE;
    if (Context->Trace.StaleRefusalCount != MAXULONG)
        Context->Trace.StaleRefusalCount++;
    return FALSE;
}

/*
 * Commit one pass's result, and tell Windows if it matters.
 *
 * `Sampled` is FALSE for a pass that never reached the SMC at all.  Such a
 * pass still commits, with an empty report, and that is the point: leaving the
 * previous report in place would keep serving a charge level and an AC state
 * that stopped being observations.  Every pass therefore moves the state
 * machine, so there is no path through this driver that freezes it.
 */
static VOID
AppleSmcBatteryCommit(
    PAPPLE_SMC_BATTERY_CONTEXT Context,
    const struct ntasi_smc_battery_report *Report,
    const struct ntasi_smc_battery_poll_stats *Stats,
    BOOLEAN Sampled,
    const struct ntasi_smc_battery_key *FailedRequired,
    UCHAR FailedRequiredFirmwareSize
    )
{
    struct ntasi_smc_battery_report previous;
    BOOLEAN wasPublishable;
    BOOLEAN publishable;
    BOOLEAN notify;
    ULONG64 now;
    NTSTATUS status;

    PAGED_CODE();

    publishable = ntasi_smc_battery_report_is_publishable(Report) ? TRUE
                                                                  : FALSE;
    now = AppleSmcBatterySystemTime();

    ExAcquireFastMutex(&Context->Lock);
    previous = Context->Report;
    wasPublishable = Context->Publishable;
    Context->Report = *Report;
    Context->Publishable = publishable;
    Context->LastPoll = *Stats;
    Context->PollCount++;
    Context->Trace.LastPollComplete = now;
    /*
     * Freshness is measured from the last PUBLISHABLE pass, not from the last
     * pass that ran: a pass that ran and decoded nothing has already made the
     * report unpublishable, so there is nothing left for staleness to protect.
     */
    if (publishable) {
        Context->Trace.LastGoodPoll = now;
        Context->Trace.LastGoodPollInterruptTime = KeQueryInterruptTime();
    }
    if (!Sampled && Context->Trace.MissedPassCount != MAXULONG)
        Context->Trace.MissedPassCount++;
    if (previous.power_state != Report->power_state) {
        Context->Trace.PreviousPowerState = previous.power_state;
        Context->Trace.LastPowerStateChange = now;
    }
    if (publishable && !wasPublishable) {
        /*
         * A battery that was absent is now present.  battc caches
         * BatteryInformation per tag, so the tag must change or the class
         * driver will keep serving whatever it last read.  BATTERY_TAG_INVALID
         * is 0 and must never be handed out as a live tag.
         */
        Context->Tag++;
        if (Context->Tag == BATTERY_TAG_INVALID)
            Context->Tag++;
        Context->PublishCount++;
    }
    notify = (BOOLEAN)(publishable != wasPublishable);
    if (!notify && publishable) {
        notify = ntasi_smc_battery_status_changed(
                     &previous, Report,
                     NTASI_SMC_BATTERY_CAPACITY_GRANULARITY_MWH)
                     ? TRUE
                     : FALSE;
    }
    if (!notify && Context->Trace.NotifySkippedCount != MAXULONG)
        Context->Trace.NotifySkippedCount++;
    /* Telemetry stages and the failed-key detail, under the same lock that
     * guards the report they describe. */
    if (Stats->decoded != 0)
        AppleSmcBatteryStageReached(Context,
                                    APPLE_SMC_BATTERY_STAGE_KEY_DECODED);
    AppleSmcBatteryStageReached(Context,
                                APPLE_SMC_BATTERY_STAGE_REPORT_DERIVED);
    if (publishable)
        AppleSmcBatteryStageReached(Context,
                                    APPLE_SMC_BATTERY_STAGE_PUBLISHABLE);
    if (FailedRequired != NULL) {
        RtlCopyMemory(Context->StartTelemetry.last_failed_key,
                      FailedRequired->name,
                      sizeof(Context->StartTelemetry.last_failed_key));
        Context->StartTelemetry.last_failed_key_firmware_size =
            FailedRequiredFirmwareSize;
        Context->StartTelemetry.last_failed_key_expected_size =
            FailedRequired->size;
    }
    ExReleaseFastMutex(&Context->Lock);

    if (Stats->required_missing != 0) {
        BATT_LOG(DPFLTR_INFO_LEVEL,
                 "no battery published: %u/%u keys decoded, %u required "
                 "missing, warnings %04X\n",
                 Stats->decoded, Stats->attempted, Stats->required_missing,
                 (unsigned)Report->warnings);
    }

    if (!notify || Context->ClassHandle == NULL)
        return;

    /*
     * OUTSIDE the lock.  BatteryClassStatusNotify calls straight back into
     * this driver's QueryStatus/QueryTag on this thread, and both of those
     * take Context->Lock.
     */
    status = BatteryClassStatusNotify(Context->ClassHandle);
    ExAcquireFastMutex(&Context->Lock);
    Context->Trace.LastNotify = AppleSmcBatterySystemTime();
    Context->Trace.LastNotifyStatus = status;
    if (Context->Trace.NotifyCount != MAXULONG)
        Context->Trace.NotifyCount++;
    ExReleaseFastMutex(&Context->Lock);
}

/*
 * A pass that could not be taken: the SMC link is not open.
 *
 * Committed exactly like a pass that read nothing, because that is what it is.
 * Before 0.4.0.0 this case simply skipped the commit, which is how a battery
 * could stay on the taskbar reporting a charge, an AC state and a charging
 * state from minutes or hours earlier.
 */
static VOID
AppleSmcBatteryPollMissed(
    PAPPLE_SMC_BATTERY_CONTEXT Context
    )
{
    struct ntasi_smc_battery_report report;
    struct ntasi_smc_battery_poll_stats stats;

    PAGED_CODE();

    ntasi_smc_battery_poll_stats_init(&stats);
    ntasi_smc_battery_derive(NULL, &report);
    AppleSmcBatteryCommit(Context, &report, &stats, FALSE, NULL, 0);
}

/*
 * One pass over the catalogue.  Widths come from the firmware (GET_KEY_INFO)
 * and are checked against the catalogue before the read, so a key whose width
 * changed is refused rather than decoded through a stale assumption.
 */
static VOID
AppleSmcBatteryPollOnce(
    PAPPLE_SMC_BATTERY_CONTEXT Context
    )
{
    struct ntasi_smc_battery_sample sample;
    struct ntasi_smc_battery_report report;
    struct ntasi_smc_battery_poll_stats stats;
    /* The last REQUIRED key that did not decode, kept for the telemetry
     * record: "which of BNCB/B0FC/B0RM is missing" is the whole answer to
     * "why is there no battery", and it is not recoverable afterwards. */
    const struct ntasi_smc_battery_key *failedRequired = NULL;
    UCHAR failedRequiredFirmwareSize = 0;
    size_t index;
    NTSTATUS status;

    PAGED_CODE();

    ntasi_smc_battery_sample_init(&sample);
    ntasi_smc_battery_poll_stats_init(&stats);

    for (index = 0; index < ntasi_smc_battery_plan_count(); index++) {
        const struct ntasi_smc_battery_key *entry =
            ntasi_smc_battery_plan_at(index);
        UCHAR raw[APPLE_SMCGPIO_DIAG_MAX_READ];
        UCHAR firmwareSize = 0;
        BOOLEAN ok = FALSE;
        BOOLEAN accepted = FALSE;

        status = AppleSmcBatteryLinkGetKeyInfo(
            &Context->Link, (const UCHAR *)entry->name, &firmwareSize);
        if (NT_SUCCESS(status) && firmwareSize == entry->size) {
            status = AppleSmcBatteryLinkReadKey(
                &Context->Link, (const UCHAR *)entry->name, entry->size, raw);
            if (NT_SUCCESS(status)) {
                ok = TRUE;
                accepted = ntasi_smc_battery_ingest(&sample, entry->key, raw,
                                                    entry->size);
            }
        } else if (NT_SUCCESS(status)) {
            /* Read nothing: a width we do not recognise is a key whose
             * meaning we no longer know. */
            ok = TRUE;
            BATT_LOG(DPFLTR_ERROR_LEVEL,
                     "key %c%c%c%c width %u, expected %u; refusing it\n",
                     entry->name[0], entry->name[1], entry->name[2],
                     entry->name[3], (unsigned)firmwareSize,
                     (unsigned)entry->size);
        }

        ntasi_smc_battery_poll_stats_record(&stats, entry, ok != FALSE,
                                            firmwareSize, accepted != FALSE);
        if (!accepted && entry->required) {
            failedRequired = entry;
            failedRequiredFirmwareSize = firmwareSize;
        }
    }

    /*
     * B0RM's byte order from the firmware generation (macsmc-power.c:
     * b0rm_native = BCF0 is 1 byte).  Learned once per driver start; until
     * GET_KEY_INFO answers for BCF0, plausibility decides as before.
     *
     * Only probe and consume retry budget once the SMC session is actually
     * answering key reads (stats.decoded > 0), and preserve the main key
     * loop's LastKeyInfoStatus and ConsecutiveFailures so Macs without BCF0
     * do not log a spurious key-info error or churn the link.
     */
    if (!Context->B0rmOrderKnown && Context->B0rmOrderAttempts < 5 &&
        stats.decoded > 0) {
        NTSTATUS savedKeyInfoStatus = Context->Link.LastKeyInfoStatus;
        ULONG savedConsecutiveFailures = Context->Link.ConsecutiveFailures;
        UCHAR bcf0Size = 0;

        status = AppleSmcBatteryLinkGetKeyInfo(
            &Context->Link, (const UCHAR *)"BCF0", &bcf0Size);
        Context->Link.LastKeyInfoStatus = savedKeyInfoStatus;
        Context->Link.ConsecutiveFailures = savedConsecutiveFailures;
        if (NT_SUCCESS(status)) {
            if (bcf0Size == 1 || bcf0Size == 4) {
                Context->B0rmOrderKnown = TRUE;
                Context->B0rmNative = (bcf0Size == 1);
                BATT_LOG(DPFLTR_INFO_LEVEL, "BCF0 width %u: B0RM %s order\n",
                         (unsigned)bcf0Size,
                         Context->B0rmNative ? "native" : "big-endian");
            } else {
                Context->B0rmOrderAttempts++;
            }
        } else if (status != STATUS_DEVICE_NOT_READY &&
                   status != STATUS_IO_TIMEOUT &&
                   status != STATUS_INVALID_DEVICE_REQUEST &&
                   status != STATUS_REVISION_MISMATCH) {
            Context->B0rmOrderAttempts++;
        }
    }
    if (Context->B0rmOrderKnown) {
        sample.b0rm_native.present = true;
        sample.b0rm_native.value = Context->B0rmNative != FALSE;
    }

    ntasi_smc_battery_derive(&sample, &report);
    AppleSmcBatteryCommit(Context, &report, &stats, TRUE, failedRequired,
                          failedRequiredFirmwareSize);
}

static VOID
AppleSmcBatteryPollThread(
    PVOID StartContext
    )
{
    PAPPLE_SMC_BATTERY_CONTEXT context = StartContext;
    PVOID waitObjects[2];
    LARGE_INTEGER timeout;
    NTSTATUS status;

    waitObjects[0] = &context->PollStop;
    waitObjects[1] = &context->PollWake;

    for (;;) {
        struct ntasi_smc_battery_report snapshot;
        BOOLEAN publishable;
        ULONG intervalMs;

        /*
         * Stamped before the pass, so a record whose last_poll_start_time is
         * far ahead of its last_poll_complete_time names a pass that went into
         * the owning devnode's IOCTL and did not come back.  That is a
         * different failure from a loop that stopped being scheduled, and
         * without the pair they look identical from the desktop.
         */
        ExAcquireFastMutex(&context->Lock);
        context->Trace.LastPollStart = AppleSmcBatterySystemTime();
        ExReleaseFastMutex(&context->Lock);

        /*
         * The link is opened lazily and reopened after a run of failures:
         * AppleSmcGpio may not have started yet when this driver does, and
         * its devnode can be restarted underneath us.
         */
        if (!context->Link.Open ||
            context->Link.ConsecutiveFailures >= 3) {
            AppleSmcBatteryLinkClose(&context->Link);
            status = AppleSmcBatteryLinkOpen(&context->Link);
            if (NT_SUCCESS(status)) {
                context->B0rmOrderAttempts = 0;
                AppleSmcBatteryStageReached(context,
                                            APPLE_SMC_BATTERY_STAGE_LINK_OPEN);
                (VOID)AppleSmcBatteryLinkQueryStatus(&context->Link);
                if (context->Link.SessionUp != 0)
                    AppleSmcBatteryStageReached(
                        context, APPLE_SMC_BATTERY_STAGE_SESSION_UP);
            }
        }

        if (context->Link.Open)
            AppleSmcBatteryPollOnce(context);
        else
            AppleSmcBatteryPollMissed(context);

        /*
         * Publish every pass, INCLUDING the passes where the link never
         * opened -- that is the state this record exists to explain, and it
         * is the one state PollOnce is never reached in.  The cadence is
         * bounded by the poll interval itself (3 s while unpublishable, up to
         * 30 s once a battery is present), i.e. by the same budget as the SMC
         * traffic, so this cannot become a hot registry writer.
         */
        AppleSmcBatteryPublishTelemetry(context);

        ExAcquireFastMutex(&context->Lock);
        snapshot = context->Report;
        publishable = context->Publishable;
        ExReleaseFastMutex(&context->Lock);

        intervalMs = ntasi_smc_battery_poll_interval_ms(
            &snapshot, publishable != FALSE);
        if (InterlockedCompareExchange(&context->DisplayOff, 0, 0) != 0 &&
            intervalMs < 30000u)
            intervalMs = 30000u;

        /* Relative timeout, 100 ns units. */
        timeout.QuadPart = -((LONGLONG)intervalMs * 10000);
        status = KeWaitForMultipleObjects(2, waitObjects, WaitAny, Executive,
                                          KernelMode, FALSE, &timeout, NULL);
        if (status == STATUS_WAIT_0)
            break; /* PollStop */
        /* STATUS_WAIT_1 (PollWake) and STATUS_TIMEOUT both mean "poll now". */
    }

    PsTerminateSystemThread(STATUS_SUCCESS);
}

/* -- battc class callbacks ------------------------------------------------- */

NTSTATUS
AppleSmcBatteryQueryTag(
    PVOID Context,
    PULONG BatteryTag
    )
{
    PAPPLE_SMC_BATTERY_CONTEXT context = Context;
    NTSTATUS status;

    PAGED_CODE();

    ExAcquireFastMutex(&context->Lock);
    context->Trace.LastQueryTag = AppleSmcBatterySystemTime();
    if (context->Trace.QueryTagCount != MAXULONG)
        context->Trace.QueryTagCount++;
    if (AppleSmcBatteryReportIsLive(context)) {
        *BatteryTag = context->Tag;
        status = STATUS_SUCCESS;
        /*
         * Windows has now been told a battery exists.  Recorded as a flag
         * only: this runs under the fast mutex (APC_LEVEL) and a registry
         * write needs PASSIVE_LEVEL, so the next poll pass publishes it.
         */
        context->StartTelemetry.flags |=
            APPLE_SMC_BATTERY_TELEMETRY_FLAG_TAG_SERVED;
        AppleSmcBatteryStageReached(context,
                                    APPLE_SMC_BATTERY_STAGE_COMPLETE);
    } else {
        /*
         * The documented way to say "there is no battery in this bay".  It is
         * the whole fail-closed mechanism: until the SMC transport comes up
         * and the decoder resolves a cell count, a full-charge capacity and a
         * remaining charge -- and while what it resolved is still recent
         * enough to be an observation -- Windows is told there is nothing here
         * rather than being handed a number nobody has verified.
         */
        *BatteryTag = BATTERY_TAG_INVALID;
        status = STATUS_NO_SUCH_DEVICE;
        /* The refusal itself is evidence: it says battc asked and this driver
         * declined, which is a different picture from battc never asking. */
        context->StartTelemetry.flags |=
            APPLE_SMC_BATTERY_TELEMETRY_FLAG_TAG_REFUSED;
    }
    ExReleaseFastMutex(&context->Lock);
    return status;
}

/* Copy a static wide string out to the class driver in the documented shape. */
static NTSTATUS
AppleSmcBatteryReturnString(
    const WCHAR *String,
    size_t Bytes,
    PVOID Buffer,
    ULONG BufferLength,
    PULONG ReturnedLength
    )
{
    *ReturnedLength = (ULONG)Bytes;
    if (Buffer == NULL)
        return STATUS_BUFFER_TOO_SMALL;
    if (BufferLength < Bytes)
        return STATUS_BUFFER_TOO_SMALL;
    RtlCopyMemory(Buffer, String, Bytes);
    return STATUS_SUCCESS;
}

NTSTATUS
AppleSmcBatteryQueryInformation(
    PVOID Context,
    ULONG BatteryTag,
    BATTERY_QUERY_INFORMATION_LEVEL Level,
    LONG AtRate,
    PVOID Buffer,
    ULONG BufferLength,
    PULONG ReturnedLength
    )
{
    PAPPLE_SMC_BATTERY_CONTEXT context = Context;
    struct ntasi_smc_battery_report report;
    BOOLEAN live;
    ULONG tag;
    NTSTATUS status;

    UNREFERENCED_PARAMETER(AtRate);

    PAGED_CODE();

    *ReturnedLength = 0;

    ExAcquireFastMutex(&context->Lock);
    report = context->Report;
    live = AppleSmcBatteryReportIsLive(context);
    tag = context->Tag;
    ExReleaseFastMutex(&context->Lock);

    if (!live || BatteryTag != tag)
        return STATUS_NO_SUCH_DEVICE;

    switch (Level) {
    case BatteryInformation: {
        BATTERY_INFORMATION information;

        RtlZeroMemory(&information, sizeof(information));
        /*
         * BATTERY_SET_CHARGE_SUPPORTED is deliberately absent: this driver
         * has no write path and must not advertise one.  CAPACITY_RELATIVE is
         * absent too, because the capacities below are real milliwatt-hours.
         */
        information.Capabilities = report.capabilities;
        information.Technology = report.technology;
        RtlCopyMemory(information.Chemistry, report.chemistry, 4);
        information.DesignedCapacity = report.designed_capacity_mwh;
        information.FullChargedCapacity = report.full_charged_capacity_mwh;
        information.DefaultAlert1 = report.default_alert1_mwh;
        information.DefaultAlert2 = report.default_alert2_mwh;
        information.CriticalBias = report.critical_bias;
        information.CycleCount = report.cycle_count;

        *ReturnedLength = sizeof(information);
        if (Buffer == NULL || BufferLength < sizeof(information))
            return STATUS_BUFFER_TOO_SMALL;
        RtlCopyMemory(Buffer, &information, sizeof(information));
        return STATUS_SUCCESS;
    }

    case BatteryGranularityInformation: {
        /*
         * One scale over the whole range.  The SMC reports charge in whole
         * mAh, which at this pack's nominal voltage is ~11 mWh; rounding that
         * up to the notification granularity keeps the two consistent.
         */
        BATTERY_REPORTING_SCALE scale;

        scale.Granularity = NTASI_SMC_BATTERY_CAPACITY_GRANULARITY_MWH;
        scale.Capacity = report.full_charged_capacity_mwh;

        *ReturnedLength = sizeof(scale);
        if (Buffer == NULL || BufferLength < sizeof(scale))
            return STATUS_BUFFER_TOO_SMALL;
        RtlCopyMemory(Buffer, &scale, sizeof(scale));
        return STATUS_SUCCESS;
    }

    case BatteryEstimatedTime: {
        ULONG seconds = report.estimated_time_s;

        *ReturnedLength = sizeof(seconds);
        if (Buffer == NULL || BufferLength < sizeof(seconds))
            return STATUS_BUFFER_TOO_SMALL;
        RtlCopyMemory(Buffer, &seconds, sizeof(seconds));
        return STATUS_SUCCESS;
    }

    case BatteryTemperature: {
        ULONG deciKelvin;

        if (!report.temperature_valid)
            return STATUS_NOT_SUPPORTED;
        deciKelvin = report.temperature_dk;
        *ReturnedLength = sizeof(deciKelvin);
        if (Buffer == NULL || BufferLength < sizeof(deciKelvin))
            return STATUS_BUFFER_TOO_SMALL;
        RtlCopyMemory(Buffer, &deciKelvin, sizeof(deciKelvin));
        return STATUS_SUCCESS;
    }

    case BatteryManufactureName:
        return AppleSmcBatteryReturnString(
            AppleSmcBatteryManufacturer,
            sizeof(AppleSmcBatteryManufacturer) - sizeof(WCHAR), Buffer,
            BufferLength, ReturnedLength);

    case BatteryDeviceName:
        return AppleSmcBatteryReturnString(
            AppleSmcBatteryDeviceName,
            sizeof(AppleSmcBatteryDeviceName) - sizeof(WCHAR), Buffer,
            BufferLength, ReturnedLength);

    case BatteryUniqueID:
        return AppleSmcBatteryReturnString(
            AppleSmcBatteryUniqueId,
            sizeof(AppleSmcBatteryUniqueId) - sizeof(WCHAR), Buffer,
            BufferLength, ReturnedLength);

    /*
     * BatterySerialNumber and BatteryManufactureDate are NOT reported.  Their
     * SMC sources (BMSN, BMDT) are ch8* keys that have never been read on this
     * machine, and BMDT additionally needs a year fixup that exists to work
     * around a firmware bug nobody here has observed.  Declining is honest;
     * synthesising a serial number is not.
     */
    default:
        status = STATUS_NOT_SUPPORTED;
        break;
    }
    return status;
}

NTSTATUS
AppleSmcBatteryQueryStatus(
    PVOID Context,
    ULONG BatteryTag,
    PBATTERY_STATUS BatteryStatus
    )
{
    PAPPLE_SMC_BATTERY_CONTEXT context = Context;
    struct ntasi_smc_battery_report report;
    BOOLEAN live;
    ULONG tag;

    PAGED_CODE();

    ExAcquireFastMutex(&context->Lock);
    /* Stamped even when the answer is a refusal: "battc stopped asking" and
     * "battc asked and was refused" are different defects, and after the fact
     * nothing else can tell them apart. */
    context->Trace.LastQueryStatus = AppleSmcBatterySystemTime();
    if (context->Trace.QueryStatusCount != MAXULONG)
        context->Trace.QueryStatusCount++;
    report = context->Report;
    live = AppleSmcBatteryReportIsLive(context);
    tag = context->Tag;
    ExReleaseFastMutex(&context->Lock);

    if (!live || BatteryTag != tag)
        return STATUS_NO_SUCH_DEVICE;

    RtlZeroMemory(BatteryStatus, sizeof(*BatteryStatus));
    BatteryStatus->PowerState = report.power_state;
    BatteryStatus->Capacity = report.capacity_mwh;
    BatteryStatus->Voltage = report.voltage_mv;
    BatteryStatus->Rate = report.rate_mw;
    return STATUS_SUCCESS;
}

NTSTATUS
AppleSmcBatterySetInformation(
    PVOID Context,
    ULONG BatteryTag,
    BATTERY_SET_INFORMATION_LEVEL Level,
    PVOID Buffer
    )
{
    UNREFERENCED_PARAMETER(Context);
    UNREFERENCED_PARAMETER(BatteryTag);
    UNREFERENCED_PARAMETER(Level);
    UNREFERENCED_PARAMETER(Buffer);

    PAGED_CODE();

    /*
     * Every BATTERY_SET_INFORMATION_LEVEL (charging source, charge, discharge,
     * critical bias) would require writing an SMC charge-control key, and
     * those keys change real power hardware.  Permanently out of scope; the
     * absence of BATTERY_SET_CHARGE_SUPPORTED from Capabilities says the same
     * thing to anyone who asks first.
     */
    return STATUS_NOT_SUPPORTED;
}

NTSTATUS
AppleSmcBatterySetStatusNotify(
    PVOID Context,
    ULONG BatteryTag,
    PBATTERY_NOTIFY BatteryNotify
    )
{
    PAPPLE_SMC_BATTERY_CONTEXT context = Context;
    ULONG tag;

    PAGED_CODE();

    ExAcquireFastMutex(&context->Lock);
    tag = context->Tag;
    if (context->Trace.SetStatusNotifyCount != MAXULONG)
        context->Trace.SetStatusNotifyCount++;
    if (BatteryTag == tag && tag != BATTERY_TAG_INVALID) {
        context->Notify = *BatteryNotify;
        context->NotifyArmed = TRUE;
    }
    ExReleaseFastMutex(&context->Lock);

    if (BatteryTag != tag || tag == BATTERY_TAG_INVALID)
        return STATUS_NO_SUCH_DEVICE;

    /*
     * Recorded, but this driver notifies on its own schedule regardless: there
     * is no interrupt to arm and there must not be one, so the poll loop is
     * the only thing that can ever notice a threshold crossing.  Waking the
     * poll now makes the first answer after a fresh arm prompt rather than up
     * to one full idle interval stale.
     */
    KeSetEvent(&context->PollWake, IO_NO_INCREMENT, FALSE);
    return STATUS_SUCCESS;
}

NTSTATUS
AppleSmcBatteryDisableStatusNotify(
    PVOID Context
    )
{
    PAPPLE_SMC_BATTERY_CONTEXT context = Context;

    PAGED_CODE();

    ExAcquireFastMutex(&context->Lock);
    if (context->Trace.DisableStatusNotifyCount != MAXULONG)
        context->Trace.DisableStatusNotifyCount++;
    context->NotifyArmed = FALSE;
    RtlZeroMemory(&context->Notify, sizeof(context->Notify));
    ExReleaseFastMutex(&context->Lock);
    return STATUS_SUCCESS;
}

/* -- IOCTL ----------------------------------------------------------------- */

NTSTATUS
AppleSmcBatteryEvtWdmPreprocessDeviceControl(
    WDFDEVICE Device,
    PIRP Irp
    )
{
    PAPPLE_SMC_BATTERY_CONTEXT context = AppleSmcBatteryGetContext(Device);
    PVOID classHandle = context->ClassHandle;
    NTSTATUS status;

    if (classHandle != NULL) {
        /* battc owns the IRP unless it says STATUS_NOT_SUPPORTED. */
        status = BatteryClassIoctl(classHandle, Irp);
        if (status != STATUS_NOT_SUPPORTED)
            return status;
    }
    /* Not a battery IOCTL (or no battc registration yet): KMDF's queue
     * completes it with a real WDFREQUEST. */
    IoSkipCurrentIrpStackLocation(Irp);
    return WdfDeviceWdmDispatchPreprocessedIrp(Device, Irp);
}

VOID
AppleSmcBatteryEvtIoDeviceControl(
    WDFQUEUE Queue,
    WDFREQUEST Request,
    size_t OutputBufferLength,
    size_t InputBufferLength,
    ULONG IoControlCode
    )
{
    WDFDEVICE device = WdfIoQueueGetDevice(Queue);
    PAPPLE_SMC_BATTERY_CONTEXT context = AppleSmcBatteryGetContext(device);
    PVOID classHandle;
    NTSTATUS status;

    UNREFERENCED_PARAMETER(OutputBufferLength);
    UNREFERENCED_PARAMETER(InputBufferLength);
    UNREFERENCED_PARAMETER(IoControlCode);

    /*
     * Read the handle ONCE.  The queue is not power-managed (see
     * EvtDeviceAdd), so a request can arrive before D0Entry has registered
     * with battc and after SelfManagedIoCleanup has unregistered; testing one
     * load and using another would be a window this driver does not need.
     */
    classHandle = context->ClassHandle;
    if (classHandle == NULL) {
        WdfRequestComplete(Request, STATUS_DEVICE_NOT_READY);
        return;
    }

    /*
     * battc owns the IOCTL_BATTERY_* contract.  When it handles a request it
     * completes the underlying IRP itself, so the WDFREQUEST must not be
     * touched afterwards; only STATUS_NOT_SUPPORTED means the IRP came back
     * untouched and is ours to finish.  This is the documented battc/KMDF
     * pattern (the WDK simbatt sample does exactly this).
     *
     * The consequence is that on the handled path the WDFREQUEST is never
     * returned to the framework at all.  That is why the queue must be
     * parallel and must not be power-managed, and it is also why nothing here
     * may ever wait on a queue drain: KMDF still counts those requests as
     * driver-owned, so a synchronous purge/drain would wait forever.  This
     * driver's teardown path (StopPolling, LinkClose, BatteryClassUnload) does
     * not drain, on purpose.
     */
    /* Since 0.5.2.0 battc sees every IOCTL first, in the WDM preprocess
     * callback; what reaches the queue is what battc already refused. */
    UNREFERENCED_PARAMETER(classHandle);
    status = STATUS_INVALID_DEVICE_REQUEST;
    WdfRequestComplete(Request, status);
}
