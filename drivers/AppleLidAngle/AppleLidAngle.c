/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
/*
 * AppleLidAngle KMDF plumbing: DriverEntry, PnP, the registry parameters, and
 * the REG_BINARY start telemetry.
 *
 * The device deliberately STARTS EVEN WHEN THE COPROCESSOR DOES NOT ANSWER.
 * That is not laziness.  A failed start gives the operator one bit -- a yellow
 * bang -- and destroys the context that would explain it; a started device with
 * a telemetry record gives them the five boot measurements, the RTKit status,
 * the endpoint census, the service census and the raw sample range.  The
 * absence of the success marker is what says the sensor never worked, and that
 * is a far more useful failure report than CM_PROB_FAILED_START.
 *
 * The one thing that DOES fail the start is a _CRS that does not match the
 * declared resource contract, because that means the SSDT and this driver
 * disagree about which memory this is, and guessing is how a driver writes
 * CPU_RUN into somebody else's coprocessor.
 */

#include "AppleLidAngle.h"

DRIVER_INITIALIZE DriverEntry;

/* ------------------------------------------------------------ telemetry -- */

/*
 * Stage is monotonic: it records the furthest point ever reached, so a session
 * that binds the service and then loses the ring still says the service was
 * once bound.
 */
VOID AppleLidAngleStageReached(PNTASI_LAS_ADAPTER Adapter,
                               enum apple_lid_angle_stage Stage)
{
    if ((uint32_t)Stage > Adapter->StartTelemetry.stage)
        Adapter->StartTelemetry.stage = (uint32_t)Stage;
}

static VOID AppleLidAngleRefreshTelemetry(PNTASI_LAS_ADAPTER Adapter)
{
    struct apple_lid_angle_start_telemetry_v1 *record = &Adapter->StartTelemetry;
    const struct ntasi_las_sensor *sensor = &Adapter->Sensor;
    uint32_t flags;

    record->signature = APPLE_LID_ANGLE_TELEMETRY_SIGNATURE;
    record->version = APPLE_LID_ANGLE_TELEMETRY_VERSION;
    record->size = (uint32_t)sizeof(*record);

    flags = record->flags & APPLE_LID_ANGLE_TELEMETRY_STICKY_FLAGS;
    flags |= record->flags & ~APPLE_LID_ANGLE_TELEMETRY_STICKY_FLAGS;
    if (Adapter->Mapped[NTASI_LAS_RES_ASC] != NULL)
        flags |= APPLE_LID_ANGLE_FLAG_RESOURCES_MAPPED;
    if (Adapter->Vhf != NULL)
        flags |= APPLE_LID_ANGLE_FLAG_VHF_STARTED;
    else
        flags &= ~APPLE_LID_ANGLE_FLAG_VHF_STARTED;
    if (!ntasi_las_scale_is_identity(&sensor->scale))
        flags |= APPLE_LID_ANGLE_FLAG_SCALE_OVERRIDDEN;
    record->flags = flags;

    record->samples_received = sensor->samples_received;
    record->samples_published = sensor->samples_published;
    record->samples_malformed = sensor->samples_malformed;
    record->samples_clamped = sensor->samples_clamped;
    record->last_publish_ms = sensor->last_publish_ms;

    record->asc_physical = (uint64_t)Adapter->MappedPhysical[NTASI_LAS_RES_ASC].QuadPart;
    record->sram_physical =
        (uint64_t)Adapter->MappedPhysical[NTASI_LAS_RES_SRAM].QuadPart;

    record->endpoints_present = Adapter->EndpointsPresent;
    record->endpoints_started = Adapter->EndpointsStarted;
    record->services_announced = Adapter->ServicesAnnounced;

    record->scale_numerator = sensor->scale.numerator;
    record->scale_denominator = sensor->scale.denominator;
    record->scale_offset_centidegrees = sensor->scale.offset_centidegrees;
    record->last_centidegrees = sensor->last_centidegrees;

    record->announced_name_count = Adapter->AnnouncedNames.count;
    record->announced_names_dropped = Adapter->AnnouncedNames.dropped;
    RtlCopyMemory(record->announced_names, Adapter->AnnouncedNames.names,
                  sizeof(record->announced_names));

    record->observed_raw_min = sensor->observed_raw_min;
    record->observed_raw_max = sensor->observed_raw_max;
    record->last_raw = sensor->last_raw;
    record->sensor_state = (uint8_t)sensor->state;

    /*
     * The success marker is written by the sample path and never cleared here:
     * its ABSENCE is the evidence.  A record with a zero success_marker is a
     * positive statement that no lid angle sample ever reached this driver.
     */
}

static BOOLEAN
AppleLidAngleTelemetryChanged(const struct apple_lid_angle_start_telemetry_v1 *Left,
                              const struct apple_lid_angle_start_telemetry_v1 *Right)
{
    if (Left->stage != Right->stage || Left->flags != Right->flags ||
        Left->success_marker != Right->success_marker ||
        Left->samples_received != Right->samples_received ||
        Left->samples_published != Right->samples_published ||
        Left->samples_malformed != Right->samples_malformed ||
        Left->samples_clamped != Right->samples_clamped ||
        Left->boot_decision != Right->boot_decision ||
        Left->terminal_status != Right->terminal_status ||
        Left->prepare_status != Right->prepare_status ||
        Left->boot_status != Right->boot_status ||
        Left->rtkit_status != Right->rtkit_status ||
        Left->afk_status != Right->afk_status ||
        Left->vhf_status != Right->vhf_status ||
        Left->endpoints_present != Right->endpoints_present ||
        Left->endpoints_started != Right->endpoints_started ||
        Left->services_announced != Right->services_announced ||
        Left->announced_name_count != Right->announced_name_count ||
        Left->announced_names_dropped != Right->announced_names_dropped ||
        Left->las_endpoint != Right->las_endpoint ||
        Left->las_channel != Right->las_channel ||
        Left->observed_raw_min != Right->observed_raw_min ||
        Left->observed_raw_max != Right->observed_raw_max ||
        Left->last_raw != Right->last_raw || Left->sensor_state != Right->sensor_state)
        return TRUE;
    return FALSE;
}

VOID AppleLidAnglePublishTelemetry(PNTASI_LAS_ADAPTER Adapter, BOOLEAN Force)
{
    DECLARE_CONST_UNICODE_STRING(valueName, APPLE_LID_ANGLE_TELEMETRY_VALUE);
    WDFKEY key;
    NTSTATUS status;

    PAGED_CODE();

    AppleLidAngleRefreshTelemetry(Adapter);
    if (!Force && !AppleLidAngleTelemetryChanged(&Adapter->StartTelemetry,
                                                 &Adapter->PublishedTelemetry))
        return;

    if (Adapter->Device == NULL) {
        LAS_LOG(DPFLTR_ERROR_LEVEL, "telemetry not published: no device yet\n");
        return;
    }

    /*
     * PLUGPLAY_REGKEY_DRIVER, never PLUGPLAY_REGKEY_DEVICE.  A device-key open
     * failure was once swallowed by a bare `return;` in this tree's
     * AppleDisplay and the telemetry silently never landed; every failure path
     * below is logged instead.
     */
    status = WdfDeviceOpenRegistryKey(Adapter->Device, PLUGPLAY_REGKEY_DRIVER,
                                      KEY_SET_VALUE, WDF_NO_OBJECT_ATTRIBUTES, &key);
    if (!NT_SUCCESS(status)) {
        LAS_LOG(DPFLTR_ERROR_LEVEL,
                "telemetry not published: cannot open the driver registry key "
                "(%08lX)\n",
                (ULONG)status);
        return;
    }
    status = WdfRegistryAssignValue(key, &valueName, REG_BINARY,
                                    (ULONG)sizeof(Adapter->StartTelemetry),
                                    &Adapter->StartTelemetry);
    if (!NT_SUCCESS(status)) {
        LAS_LOG(DPFLTR_ERROR_LEVEL,
                "telemetry not published: WdfRegistryAssignValue failed (%08lX)\n",
                (ULONG)status);
    } else {
        Adapter->PublishedTelemetry = Adapter->StartTelemetry;
    }
    WdfRegistryClose(key);
}

/* ----------------------------------------------------------- parameters -- */

static ULONG AppleLidAngleReadParameter(WDFDEVICE Device, PCWSTR Name, ULONG Default,
                                        ULONG Minimum, ULONG Maximum)
{
    WDFKEY key;
    WDFKEY parameters;
    UNICODE_STRING name;
    DECLARE_CONST_UNICODE_STRING(subkey, L"Parameters");
    ULONG value = Default;
    NTSTATUS status;

    PAGED_CODE();

    status = WdfDeviceOpenRegistryKey(Device, PLUGPLAY_REGKEY_DRIVER, KEY_READ,
                                      WDF_NO_OBJECT_ATTRIBUTES, &key);
    if (!NT_SUCCESS(status))
        return Default;

    status = WdfRegistryOpenKey(key, &subkey, KEY_READ, WDF_NO_OBJECT_ATTRIBUTES,
                                &parameters);
    if (!NT_SUCCESS(status)) {
        WdfRegistryClose(key);
        return Default;
    }

    RtlInitUnicodeString(&name, Name);
    status = WdfRegistryQueryULong(parameters, &name, &value);
    if (!NT_SUCCESS(status) || value < Minimum || value > Maximum)
        value = Default;

    WdfRegistryClose(parameters);
    WdfRegistryClose(key);
    return value;
}

/*
 * The unit of the angle byte is an assumption (AppleLidAngleCore.h).  These
 * three values are how an operator corrects it after one hardware session
 * without a rebuild.  A triple the core refuses leaves the identity scale in
 * place and is logged, rather than silently half-applied.
 */
static VOID AppleLidAngleReadSettings(PNTASI_LAS_ADAPTER Adapter)
{
    WDFDEVICE device = Adapter->Device;
    struct ntasi_las_scale scale;
    ULONG interval;
    ULONG sensitivity;
    ULONG policy;

    PAGED_CODE();

    policy = AppleLidAngleReadParameter(device, L"BootPolicy",
                                        (ULONG)NTASI_AOP_BOOT_POLICY_AUTO, 0u, 3u);
    Adapter->BootPolicy = (enum ntasi_aop_boot_policy)policy;

    /*
     * DANGER GATE.  Programming the aop_dart and cold-booting the AOP disrupts
     * the AOP -- a SHARED coprocessor that also backs keyboard/trackpad input --
     * so it must NEVER run unbidden on a live desktop.  Off by default; a
     * deliberate test sets EnableAopBringup=1 (and expects input to drop until
     * the next reboot).
     */
    Adapter->AopBringupEnabled =
        AppleLidAngleReadParameter(device, L"EnableAopBringup", 0u, 0u, 1u) != 0;

    ntasi_las_scale_default(&scale);
    scale.numerator = (int32_t)AppleLidAngleReadParameter(
        device, L"ScaleNumerator", (ULONG)scale.numerator, 0u, 1000000u);
    scale.denominator = (int32_t)AppleLidAngleReadParameter(
        device, L"ScaleDenominator", (ULONG)scale.denominator, 1u, 1000000u);
    scale.offset_centidegrees = (int32_t)AppleLidAngleReadParameter(
        device, L"ScaleOffsetCentidegrees", 0u, 0u, (ULONG)NTASI_LAS_MAX_CENTIDEGREES);

    if (ntasi_las_sensor_set_scale(&Adapter->Sensor, &scale) != NTASI_LAS_OK) {
        LAS_LOG(DPFLTR_ERROR_LEVEL,
                "the configured scale (%ld/%ld+%ld) is not usable; the shipped "
                "identity scale is kept\n",
                (LONG)scale.numerator, (LONG)scale.denominator,
                (LONG)scale.offset_centidegrees);
    }

    interval = AppleLidAngleReadParameter(device, L"ReportIntervalMs", 0u, 0u,
                                          NTASI_LAS_REPORT_INTERVAL_MAX_MS);
    (VOID)ntasi_las_sensor_set_report_interval(&Adapter->Sensor, interval);

    sensitivity = AppleLidAngleReadParameter(device, L"ChangeSensitivityCentidegrees",
                                             0u, 0u, NTASI_LAS_SENSITIVITY_MAX_CENTI);
    (VOID)ntasi_las_sensor_set_sensitivity(&Adapter->Sensor, sensitivity);
}

/* ------------------------------------------------------------- resources -- */

/*
 * Fail closed.  The window order is a contract with LIDA.asl; a translated
 * resource list that does not match it means the SSDT and this driver disagree
 * about which memory this is, and the very first thing bring-up does with
 * window 0 is write CPU_RUN.
 */
static NTSTATUS AppleLidAngleMapResources(PNTASI_LAS_ADAPTER Adapter,
                                          WDFCMRESLIST ResourcesTranslated)
{
    ULONG count = WdfCmResourceListGetCount(ResourcesTranslated);
    ULONG index;
    ULONG memoryIndex = 0;

    PAGED_CODE();

    for (index = 0; index < count; index++) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR descriptor =
            WdfCmResourceListGetDescriptor(ResourcesTranslated, index);

        if (descriptor == NULL)
            continue;
        if (descriptor->Type != CmResourceTypeMemory &&
            descriptor->Type != CmResourceTypeMemoryLarge)
            continue;
        if (memoryIndex >= NTASI_LAS_RES_MAX)
            return STATUS_DEVICE_CONFIGURATION_ERROR;

        Adapter->Mapped[memoryIndex] =
            MmMapIoSpaceEx(descriptor->u.Memory.Start, descriptor->u.Memory.Length,
                           PAGE_READWRITE | PAGE_NOCACHE);
        if (Adapter->Mapped[memoryIndex] == NULL)
            return STATUS_INSUFFICIENT_RESOURCES;
        Adapter->MappedLength[memoryIndex] = descriptor->u.Memory.Length;
        Adapter->MappedPhysical[memoryIndex] = descriptor->u.Memory.Start;
        memoryIndex++;
    }

    Adapter->ResourceCount = memoryIndex;
    if (memoryIndex != NTASI_LAS_RES_REQUIRED) {
        LAS_LOG(DPFLTR_ERROR_LEVEL,
                "_CRS published %lu memory windows; exactly %u are required "
                "(ASC, SRAM, DART)\n",
                memoryIndex, NTASI_LAS_RES_REQUIRED);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    if (Adapter->MappedLength[NTASI_LAS_RES_ASC] < NTASI_LAS_MBOX_OFFSET + 0x1000u ||
        Adapter->MappedLength[NTASI_LAS_RES_SRAM] < NTASI_AOP_BOOTARGS_PTR_SIZE + 4u) {
        LAS_LOG(DPFLTR_ERROR_LEVEL, "a published window is too short to be its block\n");
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    Adapter->Mailbox =
        (PVOID)((PUCHAR)Adapter->Mapped[NTASI_LAS_RES_ASC] + NTASI_LAS_MBOX_OFFSET);
    return STATUS_SUCCESS;
}

static VOID AppleLidAngleUnmapResources(PNTASI_LAS_ADAPTER Adapter)
{
    ULONG index;

    PAGED_CODE();

    for (index = 0; index < NTASI_LAS_RES_MAX; index++) {
        if (Adapter->Mapped[index] != NULL) {
            MmUnmapIoSpace(Adapter->Mapped[index], Adapter->MappedLength[index]);
            Adapter->Mapped[index] = NULL;
        }
        Adapter->MappedLength[index] = 0;
        Adapter->MappedPhysical[index].QuadPart = 0;
    }
    Adapter->Mailbox = NULL;
    Adapter->ResourceCount = 0;
}

/* ------------------------------------------------------------------ PnP -- */

/* {6fe69556-704a-47a0-8f24-c28d936fda47} GUID_CONSOLE_DISPLAY_STATE */
static const GUID kLasGuidConsoleDisplayState = {
    0x6fe69556u, 0x704au, 0x47a0u,
    { 0x8fu, 0x24u, 0xc2u, 0x8du, 0x93u, 0x6fu, 0xdau, 0x47u }
};

static NTSTATUS
AppleLidAngleDisplayStateCallback(
    _In_ LPCGUID SettingGuid,
    _In_reads_bytes_(ValueLength) PVOID Value,
    _In_ ULONG ValueLength,
    _Inout_opt_ PVOID Context
    )
{
    PNTASI_LAS_ADAPTER adapter = (PNTASI_LAS_ADAPTER)Context;
    LONG off;
    LONG prev;

    if (adapter == NULL || SettingGuid == NULL || Value == NULL ||
        ValueLength < sizeof(ULONG))
        return STATUS_SUCCESS;
    if (!RtlEqualMemory(SettingGuid, &kLasGuidConsoleDisplayState, sizeof(GUID)))
        return STATUS_SUCCESS;

    off = (*(const ULONG *)Value == 0u) ? 1 : 0;
    prev = InterlockedExchange(&adapter->DisplayOff, off);
    if (adapter->PollTimer == NULL)
        return STATUS_SUCCESS;

    if (off != 0) {
        WdfTimerStop(adapter->PollTimer, FALSE);
    } else if (prev != 0 && adapter->HardwareReady) {
        WdfTimerStart(adapter->PollTimer,
                      WDF_REL_TIMEOUT_IN_MS(NTASI_LAS_POLL_INTERVAL_MS));
    }
    return STATUS_SUCCESS;
}

NTSTATUS AppleLidAngleEvtPrepareHardware(WDFDEVICE Device, WDFCMRESLIST ResourcesRaw,
                                         WDFCMRESLIST ResourcesTranslated)
{
    PNTASI_LAS_ADAPTER adapter = AppleLidAngleGetContext(Device);
    NTSTATUS status;

    UNREFERENCED_PARAMETER(ResourcesRaw);
    PAGED_CODE();

    status = AppleLidAngleMapResources(adapter, ResourcesTranslated);
    adapter->StartTelemetry.prepare_status = (int32_t)status;
    if (!NT_SUCCESS(status)) {
        /*
         * The ONE failure that is fatal.  Publish first: a resource mismatch
         * is exactly the thing an operator needs to see, and after the return
         * there is no device to read it from.
         */
        AppleLidAnglePublishTelemetry(adapter, TRUE);
        AppleLidAngleUnmapResources(adapter);
        return status;
    }
    AppleLidAngleStageReached(adapter, APPLE_LID_ANGLE_STAGE_RESOURCES_MAPPED);

    AppleLidAngleReadSettings(adapter);

    /* Five reads, no writes, before anything else touches the coprocessor. */
    status = AppleLidAngleProbeBoot(adapter);
    if (!NT_SUCCESS(status)) {
        LAS_LOG(DPFLTR_ERROR_LEVEL,
                "the AOP boot probe refused to produce a plan (%08lX); the "
                "coprocessor is untouched\n",
                (ULONG)status);
    }

    if (adapter->DisplayStateHandle == NULL) {
        if (!NT_SUCCESS(PoRegisterPowerSettingCallback(
                WdfDeviceWdmGetDeviceObject(Device),
                &kLasGuidConsoleDisplayState,
                AppleLidAngleDisplayStateCallback,
                adapter,
                &adapter->DisplayStateHandle))) {
            adapter->DisplayStateHandle = NULL;
        }
    }

    AppleLidAnglePublishTelemetry(adapter, TRUE);
    return STATUS_SUCCESS;
}

NTSTATUS AppleLidAngleEvtReleaseHardware(WDFDEVICE Device,
                                         WDFCMRESLIST ResourcesTranslated)
{
    PNTASI_LAS_ADAPTER adapter = AppleLidAngleGetContext(Device);

    UNREFERENCED_PARAMETER(ResourcesTranslated);
    PAGED_CODE();

    if (adapter->DisplayStateHandle != NULL) {
        PoUnregisterPowerSettingCallback(adapter->DisplayStateHandle);
        adapter->DisplayStateHandle = NULL;
    }
    AppleLidAngleUnmapResources(adapter);
    return STATUS_SUCCESS;
}

NTSTATUS AppleLidAngleEvtD0Entry(WDFDEVICE Device, WDF_POWER_DEVICE_STATE PreviousState)
{
    PNTASI_LAS_ADAPTER adapter = AppleLidAngleGetContext(Device);
    NTSTATUS status;

    UNREFERENCED_PARAMETER(PreviousState);
    PAGED_CODE();

    WdfWaitLockAcquire(adapter->TransportLock, NULL);
    status = AppleLidAngleBringUp(adapter);
    adapter->StartTelemetry.terminal_status = (int32_t)status;
    WdfWaitLockRelease(adapter->TransportLock);

    if (NT_SUCCESS(status)) {
        if (InterlockedCompareExchange(&adapter->DisplayOff, 0, 0) == 0) {
            WdfTimerStart(adapter->PollTimer,
                          WDF_REL_TIMEOUT_IN_MS(NTASI_LAS_POLL_INTERVAL_MS));
        }
    } else {
        /*
         * D0 succeeds anyway.  See the file header: a started device with a
         * telemetry record explains itself; a yellow bang does not.
         */
        LAS_LOG(DPFLTR_ERROR_LEVEL,
                "the lid angle sensor did not come up (%08lX); the device stays "
                "started so its telemetry can be read\n",
                (ULONG)status);
    }

    AppleLidAnglePublishTelemetry(adapter, TRUE);
    return STATUS_SUCCESS;
}

NTSTATUS AppleLidAngleEvtD0Exit(WDFDEVICE Device, WDF_POWER_DEVICE_STATE TargetState)
{
    PNTASI_LAS_ADAPTER adapter = AppleLidAngleGetContext(Device);

    UNREFERENCED_PARAMETER(TargetState);
    PAGED_CODE();

    /*
     * Stop the timer synchronously BEFORE taking the transport lock: the timer
     * routine takes that same lock, and stopping it while holding the lock
     * would deadlock against a tick already in flight.
     */
    WdfTimerStop(adapter->PollTimer, TRUE);

    WdfWaitLockAcquire(adapter->TransportLock, NULL);
    AppleLidAngleTearDown(adapter);
    WdfWaitLockRelease(adapter->TransportLock);

    AppleLidAnglePublishTelemetry(adapter, TRUE);
    return STATUS_SUCCESS;
}

/*
 * The read-only consumer interface.  See AppleLidAngleIoctl.h for why it
 * exists and why it carries no timestamp and no write path.
 *
 * The queue is NOT power managed.  A consumer -- drivers/AuroraPlatformPower --
 * polls this to decide whether the lid is shut, and the honest answer to
 * "what is the angle" when this device is out of D0 is "the counter has
 * stopped", not "your request is parked until I come back".  A parked request
 * would make the policy driver's staleness detector see a stall it cannot
 * distinguish from a wedged coprocessor, and staleness is the thing that
 * decides whether the angle is allowed to sleep the machine.
 */
VOID AppleLidAngleEvtIoDeviceControl(WDFQUEUE Queue, WDFREQUEST Request,
                                     size_t OutputBufferLength, size_t InputBufferLength,
                                     ULONG IoControlCode)
{
    PNTASI_LAS_ADAPTER adapter;
    PAPPLE_LID_ANGLE_STATE_OUT out;
    NTSTATUS status;
    size_t written = 0;

    UNREFERENCED_PARAMETER(InputBufferLength);
    UNREFERENCED_PARAMETER(OutputBufferLength);
    PAGED_CODE();

    adapter = AppleLidAngleGetContext(WdfIoQueueGetDevice(Queue));

    if (IoControlCode != IOCTL_APPLE_LID_ANGLE_GET_STATE) {
        WdfRequestComplete(Request, STATUS_INVALID_DEVICE_REQUEST);
        return;
    }

    status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*out), (PVOID *)&out, NULL);
    if (!NT_SUCCESS(status)) {
        WdfRequestComplete(Request, status);
        return;
    }

    RtlZeroMemory(out, sizeof(*out));
    out->Version = APPLE_LID_ANGLE_STATE_VERSION;

    if (adapter->HardwareReady)
        out->Flags |= APPLE_LID_ANGLE_STATE_FLAG_HARDWARE_READY;
    if (adapter->LasServiceFound)
        out->Flags |= APPLE_LID_ANGLE_STATE_FLAG_SERVICE_BOUND;
    if (adapter->Sensor.have_sample)
        out->Flags |= APPLE_LID_ANGLE_STATE_FLAG_HAVE_SAMPLE;
    if (ntasi_las_scale_is_identity(&adapter->Sensor.scale))
        out->Flags |= APPLE_LID_ANGLE_STATE_FLAG_SCALE_DEFAULT;
    if (adapter->Sensor.samples_clamped != 0u)
        out->Flags |= APPLE_LID_ANGLE_STATE_FLAG_EVER_CLAMPED;

    out->RawAngle = adapter->Sensor.last_raw;
    out->Centidegrees = adapter->Sensor.last_centidegrees;
    out->SamplesReceived = adapter->Sensor.samples_received;
    out->SamplesPublished = adapter->Sensor.samples_published;
    out->SamplesMalformed = adapter->Sensor.samples_malformed;
    if (adapter->Sensor.observed_any) {
        out->ObservedRawMin = adapter->Sensor.observed_raw_min;
        out->ObservedRawMax = adapter->Sensor.observed_raw_max;
    }
    out->ScaleNumerator = adapter->Sensor.scale.numerator;
    out->ScaleDenominator = adapter->Sensor.scale.denominator;
    out->ScaleOffsetCentidegrees = adapter->Sensor.scale.offset_centidegrees;
    out->SensorState = (ULONG)adapter->Sensor.state;
    out->LasEndpoint = adapter->LasEndpoint;
    out->LasChannel = adapter->LasChannel;
    out->ServicesAnnounced = adapter->ServicesAnnounced;

    written = sizeof(*out);
    WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS, written);
}

NTSTATUS AppleLidAngleEvtDeviceAdd(WDFDRIVER Driver, PWDFDEVICE_INIT DeviceInit)
{
    WDF_OBJECT_ATTRIBUTES attributes;
    WDF_PNPPOWER_EVENT_CALLBACKS pnpPower;
    WDF_TIMER_CONFIG timerConfig;
    WDF_IO_QUEUE_CONFIG queueConfig;
    WDFQUEUE queue;
    WDFDEVICE device;
    PNTASI_LAS_ADAPTER adapter;
    NTSTATUS status;

    UNREFERENCED_PARAMETER(Driver);
    PAGED_CODE();

    WdfDeviceInitSetDeviceType(DeviceInit, FILE_DEVICE_UNKNOWN);
    WdfDeviceInitSetExclusive(DeviceInit, FALSE);

    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnpPower);
    pnpPower.EvtDevicePrepareHardware = AppleLidAngleEvtPrepareHardware;
    pnpPower.EvtDeviceReleaseHardware = AppleLidAngleEvtReleaseHardware;
    pnpPower.EvtDeviceD0Entry = AppleLidAngleEvtD0Entry;
    pnpPower.EvtDeviceD0Exit = AppleLidAngleEvtD0Exit;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &pnpPower);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes, NTASI_LAS_ADAPTER);
    status = WdfDeviceCreate(&DeviceInit, &attributes, &device);
    if (!NT_SUCCESS(status))
        return status;

    adapter = AppleLidAngleGetContext(device);
    RtlZeroMemory(adapter, sizeof(*adapter));
    adapter->Device = device;
    adapter->BootPolicy = NTASI_AOP_BOOT_POLICY_AUTO;
    ntasi_las_sensor_init(&adapter->Sensor);
    ntasi_las_name_table_init(&adapter->AnnouncedNames);
    AppleLidAngleStageReached(adapter, APPLE_LID_ANGLE_STAGE_DEVICE_ADD);

    WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
    attributes.ParentObject = device;
    status = WdfWaitLockCreate(&attributes, &adapter->TransportLock);
    if (!NT_SUCCESS(status))
        return status;

    /*
     * A passive-level timer: the drain path copies out of a cached DMA buffer,
     * calls VhfReadReportSubmit and writes the registry, none of which is legal
     * at DISPATCH_LEVEL.
     */
    WDF_TIMER_CONFIG_INIT(&timerConfig, AppleLidAngleEvtPollTimer);
    timerConfig.AutomaticSerialization = FALSE;
    WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
    attributes.ParentObject = device;
    attributes.ExecutionLevel = WdfExecutionLevelPassive;
    status = WdfTimerCreate(&timerConfig, &attributes, &adapter->PollTimer);
    if (!NT_SUCCESS(status))
        return status;

    /*
     * The consumer interface.  A failure here is NOT fatal to the start, for
     * the same reason a refused boot plan is not: this driver's first job is
     * to publish evidence about a coprocessor nobody has talked to yet, and a
     * device that refuses to start destroys the context that would explain
     * why.  Losing the interface costs the lid policy; it does not cost the
     * sensor or the telemetry record.
     */
    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&queueConfig, WdfIoQueueDispatchSequential);
    queueConfig.PowerManaged = WdfFalse;
    queueConfig.EvtIoDeviceControl = AppleLidAngleEvtIoDeviceControl;
    status = WdfIoQueueCreate(device, &queueConfig, WDF_NO_OBJECT_ATTRIBUTES, &queue);
    if (NT_SUCCESS(status)) {
        status = WdfDeviceCreateDeviceInterface(device, &GUID_DEVINTERFACE_APPLE_LID_ANGLE,
                                                NULL);
    }
    if (!NT_SUCCESS(status)) {
        LAS_LOG(DPFLTR_WARNING_LEVEL,
                "consumer interface unavailable (%08lX); the sensor and the start "
                "telemetry are unaffected, the lid policy is not\n",
                status);
    }

    AppleLidAnglePublishTelemetry(adapter, TRUE);
    return STATUS_SUCCESS;
}

NTSTATUS DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath)
{
    WDF_DRIVER_CONFIG config;

    WDF_DRIVER_CONFIG_INIT(&config, AppleLidAngleEvtDeviceAdd);
    return WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES, &config,
                           WDF_NO_HANDLE);
}
