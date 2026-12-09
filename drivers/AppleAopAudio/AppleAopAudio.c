/* SPDX-License-Identifier: MIT */
/*
 * AppleAopAudio -- J414s (M2 Pro / T6020) internal PDM microphone array.
 *
 * KMDF + ACX driver for ACPI\NTAS0081.  See AppleAopAudio.h for the posture and
 * README.md for what is verified, what is assumed, and what has never run.
 *
 * CAPTURE ONLY.  Nothing in this driver can make a sound.
 */

#include "AppleAopAudio.h"
#include "AppleAopT8152.h"

DRIVER_INITIALIZE DriverEntry;

extern const GUID GUID_DEVINTERFACE_APPLE_AOP_AUDIO;

/* The IOCTL report carries the wire array verbatim; a drift must break the build. */
C_ASSERT(NTASI_AOP_IOCTL_COEFF_BYTES == NTASI_AOP_PDM_COEFF_BYTES);

/* --------------------------------------------------------------- report -- */

/*
 * Copy the three PnP-derived flags out of the adapter and into the telemetry
 * block itself.
 *
 * THIS MUST RUN BEFORE THE BLOCK IS PERSISTED, NOT ONLY BEFORE IT IS RETURNED
 * OVER THE IOCTL.  Until 2026-08-06 the fix-up lived exclusively in
 * AppleAopFillTelemetry, which only the IOCTL path reaches, while
 * AppleAopPublishTelemetry wrote &Adapter->Telemetry raw.  `HardwareReady` is
 * set on the adapter (AppleAopEvtPrepareHardware) and was never written to the
 * telemetry field at all, so the registry record -- the only evidence a boot
 * that dies before a prompt leaves behind -- reported HardwareReady = 0 even
 * at Stage COMPLETE.  It was structurally impossible for the decoder to ever
 * print anything else.
 */
static VOID AppleAopSyncPnpFlags(PNTASI_AOP_ADAPTER Adapter)
{
    Adapter->Telemetry.HardwareReady = Adapter->HardwareReady ? 1 : 0;
    Adapter->Telemetry.CircuitCreated = (Adapter->Circuit != NULL) ? 1 : 0;
    Adapter->Telemetry.CaptureAvailable = Adapter->CaptureAvailable ? 1 : 0;
    Adapter->Telemetry.Sampled |= NTASI_AOP_SAMPLED_PNP_FLAGS;
}

static VOID AppleAopFillTelemetry(PNTASI_AOP_ADAPTER Adapter,
                                  PNTASI_AOP_TELEMETRY_REPORT Report)
{
    AppleAopSyncPnpFlags(Adapter);
    RtlCopyMemory(Report, &Adapter->Telemetry, sizeof(*Report));
    Report->Version = NTASI_AOP_TELEMETRY_VERSION;
    Report->Size = sizeof(*Report);
    Report->Signature = NTASI_AOP_TELEMETRY_SIGNATURE;
}

static VOID AppleAopFillPdmReport(PNTASI_AOP_ADAPTER Adapter,
                                  PNTASI_AOP_PDM_PARAM_REPORT Report)
{
    const struct ntasi_aop_pdm_params *pdm = &Adapter->Pdm;

    RtlZeroMemory(Report, sizeof(*Report));
    Report->Version = NTASI_AOP_TELEMETRY_VERSION;
    Report->Size = sizeof(*Report);

    Report->FromAcpi = Adapter->PdmFromAcpi ? 1 : 0;
    Report->Validated = Adapter->PdmValidated ? 1 : 0;
    Report->ChannelCount = pdm->channel_count;

    Report->BytesPerSample = pdm->bytes_per_sample;
    Report->ClockSource = pdm->clock_source;
    Report->PdmFrequency = pdm->pdm_frequency;
    Report->PdmcFrequency = pdm->pdmc_frequency;
    Report->SlowClockSpeed = pdm->slow_clock_speed;
    Report->FastClockSpeed = pdm->fast_clock_speed;
    Report->ChannelPolaritySelect = pdm->channel_polarity_select;
    Report->ChannelPhaseSelect = pdm->channel_phase_select;
    Report->FilterLengths = pdm->filter_lengths;
    Report->Ratio1 = pdm->ratio1;
    Report->Ratio2 = pdm->ratio2;
    Report->Ratio3 = pdm->ratio3;
    Report->Latency = pdm->latency;
    Report->MicTurnOnTimeMs = pdm->mic_turn_on_time_ms;
    Report->MicSettleTimeMs = pdm->mic_settle_time_ms;

    Report->CoefficientCount = pdm->coefficient_count;
    Report->CoefficientCountFromFilterLengths =
        ntasi_aop_pdm_tap_count(pdm->filter_lengths);

    RtlCopyMemory(Report->Coefficients, pdm->coefficients, sizeof(Report->Coefficients));
}

/* ------------------------------------------------------------ resources -- */

static NTSTATUS AppleAopMapResources(PNTASI_AOP_ADAPTER Adapter,
                                     WDFCMRESLIST ResourcesTranslated)
{
    ULONG count = WdfCmResourceListGetCount(ResourcesTranslated);
    ULONG memIndex = 0;
    ULONG i;

    for (i = 0; i < count; i++) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR desc =
            WdfCmResourceListGetDescriptor(ResourcesTranslated, i);

        if (desc == NULL)
            continue;
        if (desc->Type != CmResourceTypeMemory && desc->Type != CmResourceTypeMemoryLarge)
            continue;
        if (memIndex >= NTASI_AOP_RES_MAX)
            break;

        Adapter->Mapped[memIndex] =
            MmMapIoSpaceEx(desc->u.Memory.Start, desc->u.Memory.Length,
                           PAGE_NOCACHE | PAGE_READWRITE);
        if (Adapter->Mapped[memIndex] == NULL)
            return STATUS_INSUFFICIENT_RESOURCES;

        Adapter->MappedLength[memIndex] = desc->u.Memory.Length;
        memIndex++;
    }

    Adapter->ResourceCount = memIndex;

    /*
     * The _CRS order is a contract with
     * integration/hardware/m2-pro/aop-audio/AOPA.asl.  A short list means the
     * SSDT and the driver disagree; guessing which window is missing would be
     * worse than refusing to start.
     */
    if (memIndex < NTASI_AOP_RES_REQUIRED)
        return STATUS_DEVICE_CONFIGURATION_ERROR;

    /*
     * The SRAM window must be big enough for the bootargs pointer pair to mean
     * anything.  A truncated window is a mis-sized _CRS, not a hardware fault,
     * and writing into it would be writing somewhere unknown.
     */
    if (Adapter->MappedLength[NTASI_AOP_RES_SRAM] <= NTASI_AOP_BOOTARGS_PTR_SIZE)
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    if (Adapter->MappedLength[NTASI_AOP_RES_ASC] <
        NTASI_AOP_MBOX_OFFSET + NTASI_AOP_ASC_MMIO_SIZE)
        return STATUS_DEVICE_CONFIGURATION_ERROR;

    return STATUS_SUCCESS;
}

static VOID AppleAopUnmapResources(PNTASI_AOP_ADAPTER Adapter)
{
    ULONG i;

    for (i = 0; i < NTASI_AOP_RES_MAX; i++) {
        if (Adapter->Mapped[i] != NULL) {
            MmUnmapIoSpace(Adapter->Mapped[i], Adapter->MappedLength[i]);
            Adapter->Mapped[i] = NULL;
            Adapter->MappedLength[i] = 0;
        }
    }
    Adapter->Mailbox = NULL;
    Adapter->ResourceCount = 0;
}

/*
 * The boot policy.  AUTO is the default and is what the shipped INF writes.
 * The other three exist so a hardware session can pin the behaviour without a
 * rebuild:
 *   1 FORCE_ATTACH  never write CPU_CONTROL or the bootargs
 *   2 FORCE_COLD    always patch and start, even if CPU_RUN is already set
 *   3 PROBE_ONLY    take the five measurements and stop
 */
static VOID AppleAopReadBootPolicy(PNTASI_AOP_ADAPTER Adapter, WDFDEVICE Device)
{
    WDFKEY key = NULL;
    ULONG value = 0;
    DECLARE_CONST_UNICODE_STRING(name, L"BootPolicy");
    NTSTATUS status;

    Adapter->BootPolicy = NTASI_AOP_BOOT_POLICY_AUTO;

    status = WdfDeviceOpenRegistryKey(Device, PLUGPLAY_REGKEY_DEVICE, KEY_READ,
                                      WDF_NO_OBJECT_ATTRIBUTES, &key);
    if (!NT_SUCCESS(status))
        return;

    status = WdfRegistryQueryULong(key, &name, &value);
    if (NT_SUCCESS(status) && value <= (ULONG)NTASI_AOP_BOOT_POLICY_PROBE_ONLY)
        Adapter->BootPolicy = (enum ntasi_aop_boot_policy)value;

    /*
     * Mirror the effective policy into the telemetry block HERE, next to the
     * bit that vouches for it.  AppleAopProbeBoot also writes this field, but
     * it does not run on every path (a boot that dies in MAP_RESOURCES never
     * reaches it) -- so setting the sampled bit here while leaving the value to
     * ProbeBoot would vouch for a zero that means AUTO by default rather than
     * by measurement.  A missing registry value legitimately means AUTO, and
     * that is what is recorded.
     */
    Adapter->Telemetry.BootPolicy = (ULONG)Adapter->BootPolicy;
    Adapter->Telemetry.Sampled |= NTASI_AOP_SAMPLED_BOOT_POLICY;

    WdfRegistryClose(key);
}

/* --------------------------------------------- persistent start evidence -- */

/*
 * Persist the telemetry block to the devnode's Device Parameters key and, when
 * asked, force it to disk before returning.
 *
 * IRQL GATE. WdfDeviceOpenRegistryKey / WdfRegistryAssignValue / ZwFlushKey all
 * REQUIRE PASSIVE_LEVEL. Every caller below is a PnP callback, which is always
 * PASSIVE. Do NOT call this from the ADMAC poll DPC or from any ACX stream
 * callback that can run at DISPATCH -- that is an immediate
 * IRQL_NOT_LESS_OR_EQUAL, which is the bugcheck AppleBcmWifi took on
 * 2026-08-01 doing exactly this from a DPC.
 */
static VOID AppleAopPublishTelemetry(PNTASI_AOP_ADAPTER Adapter, BOOLEAN Flush)
{
    DECLARE_CONST_UNICODE_STRING(valueName, NTASI_AOP_TELEMETRY_VALUE);
    WDFKEY key;
    NTSTATUS status;

    if (Adapter == NULL || Adapter->Device == NULL)
        return;

    /*
     * Refresh the header and the PnP flags on EVERY publish, so the persisted
     * record and the IOCTL record can never disagree.  The signature is
     * re-stamped here rather than only in AddDevice so that a block zeroed by
     * a partially-completed write is not silently decoded as a valid record.
     */
    Adapter->Telemetry.Version = NTASI_AOP_TELEMETRY_VERSION;
    Adapter->Telemetry.Size = sizeof(Adapter->Telemetry);
    Adapter->Telemetry.Signature = NTASI_AOP_TELEMETRY_SIGNATURE;
    AppleAopSyncPnpFlags(Adapter);

    status = WdfDeviceOpenRegistryKey(Adapter->Device, PLUGPLAY_REGKEY_DEVICE,
                                      KEY_WRITE, WDF_NO_OBJECT_ATTRIBUTES, &key);
    if (!NT_SUCCESS(status))
        return;

    (VOID)WdfRegistryAssignValue(key, &valueName, REG_BINARY,
                                 (ULONG)sizeof(Adapter->Telemetry),
                                 &Adapter->Telemetry);

    if (Flush) {
        HANDLE rawHandle = WdfRegistryWdmGetHandle(key);
        if (rawHandle != NULL)
            (VOID)ZwFlushKey(rawHandle);
    }

    WdfRegistryClose(key);
}

/*
 * Stamp the stage the driver is ABOUT TO ATTEMPT and flush it before attempting
 * it. If the machine dies during that attempt, the value left in the registry
 * names the operation that killed it -- which is the only thing that makes a
 * boot ending in a data abort worth anything.
 */
static VOID AppleAopSetStage(PNTASI_AOP_ADAPTER Adapter, ULONG Stage)
{
    Adapter->Telemetry.Stage = (UCHAR)Stage;
    AppleAopPublishTelemetry(Adapter, TRUE);
}

/* ------------------------------------------------------------- PnP path -- */

NTSTATUS AppleAopEvtPrepareHardware(WDFDEVICE Device, WDFCMRESLIST ResourcesRaw,
                                    WDFCMRESLIST ResourcesTranslated)
{
    PNTASI_AOP_ADAPTER adapter = AppleAopGetContext(Device);
    NTSTATUS status;

    UNREFERENCED_PARAMETER(ResourcesRaw);

    /*
     * FIRST STATEMENT, BEFORE A SINGLE WINDOW IS MAPPED. A boot that finds
     * ENTRY and nothing else proves the devnode started and the driver ran --
     * which distinguishes "the ACPI node was never published" from "the node
     * was published and the driver died on its first access", and those two
     * failures look identical from a machine that will not boot.
     */
    AppleAopSetStage(adapter, NTASI_AOP_STAGE_ENTRY);

    /* Detect T8152 / J804 (M6) by its locked ASC physical base 0x310600000ULL. */
    if (AppleAopT8152DetectResources(ResourcesTranslated)) {
        AppleAopSetStage(adapter, NTASI_AOP_STAGE_BRINGUP);
        status = AppleAopT8152PrepareHardware(adapter, ResourcesTranslated);
        adapter->Telemetry.LastError = (LONG)status;
        adapter->Telemetry.Sampled |= NTASI_AOP_SAMPLED_LAST_ERROR;
        if (NT_SUCCESS(status)) {
            AppleAopSetStage(adapter, NTASI_AOP_STAGE_COMPLETE);
        } else {
            AppleAopPublishTelemetry(adapter, TRUE);
        }
        return status;
    }

    AppleAopSetStage(adapter, NTASI_AOP_STAGE_MAP_RESOURCES);
    status = AppleAopMapResources(adapter, ResourcesTranslated);
    if (!NT_SUCCESS(status)) {
        adapter->Telemetry.LastError = (LONG)status;
        adapter->Telemetry.Sampled |= NTASI_AOP_SAMPLED_LAST_ERROR;
        AppleAopPublishTelemetry(adapter, TRUE);
        return status;
    }

    adapter->Mailbox = (PUCHAR)adapter->Mapped[NTASI_AOP_RES_ASC] + NTASI_AOP_MBOX_OFFSET;

    /*
     * Inspect aop_dart FIRST and unconditionally, because its answer is worth a
     * boot on its own and does not depend on the coprocessor coming up.  A
     * translating DART is not fatal here: the AOP still gets brought up, the
     * capture path just never arms.
     */
    AppleAopSetStage(adapter, NTASI_AOP_STAGE_DART_INSPECT);
    (VOID)AppleAopDartInspect(adapter);

    if (adapter->BootPolicy == NTASI_AOP_BOOT_POLICY_PROBE_ONLY) {
        /*
         * Measure and stop.  This is the mode that answers "was the AOP already
         * running?" with certainty and without writing a single register.
         */
        AppleAopSetStage(adapter, NTASI_AOP_STAGE_PROBE_BOOT);
        status = AppleAopProbeBoot(adapter);
        adapter->Telemetry.LastError = (LONG)status;
        adapter->Telemetry.Sampled |= NTASI_AOP_SAMPLED_LAST_ERROR;
        AppleAopPublishTelemetry(adapter, TRUE);
        return NT_SUCCESS(status) ? STATUS_SUCCESS : status;
    }

    /*
     * The first WRITE of the whole driver is inside AppleAopBringUp(). Flush
     * before it, not after.
     */
    AppleAopSetStage(adapter, NTASI_AOP_STAGE_BRINGUP);
    status = AppleAopBringUp(adapter);
    if (!NT_SUCCESS(status)) {
        adapter->Telemetry.LastError = (LONG)status;
        adapter->Telemetry.Sampled |= NTASI_AOP_SAMPLED_LAST_ERROR;
        AppleAopPublishTelemetry(adapter, TRUE);
        /*
         * Keep the windows mapped on failure so the telemetry IOCTL can still
         * be served: a failed start whose evidence is unreadable is a wasted
         * boot.  ReleaseHardware unmaps.
         */
        return status;
    }

    adapter->HardwareReady = TRUE;
    AppleAopSetStage(adapter, NTASI_AOP_STAGE_REFRESH_VOLATILE);
    AppleAopRefreshVolatile(adapter);

    /*
     * The ACX circuit is created only once the coprocessor has actually
     * answered and the PDM front end has been configured.  Publishing a capture
     * endpoint that cannot produce samples would be worse than publishing none:
     * Windows would select it as the default microphone and every recording
     * would be silence with no error anywhere.
     */
    if (adapter->Telemetry.DataPathState == NtasiAopDataPathBypass) {
        AppleAopSetStage(adapter, NTASI_AOP_STAGE_CREATE_CIRCUIT);
        status = AppleAopAcxCreateCircuit(adapter);
        if (!NT_SUCCESS(status)) {
            adapter->Telemetry.LastError = (LONG)status;
            adapter->Telemetry.Sampled |= NTASI_AOP_SAMPLED_LAST_ERROR;
            AppleAopPublishTelemetry(adapter, TRUE);
            return status;
        }
    }

    adapter->Telemetry.LastError = (LONG)STATUS_SUCCESS;
    adapter->Telemetry.Sampled |= NTASI_AOP_SAMPLED_LAST_ERROR;
    AppleAopSetStage(adapter, NTASI_AOP_STAGE_COMPLETE);
    return STATUS_SUCCESS;
}

NTSTATUS AppleAopEvtReleaseHardware(WDFDEVICE Device, WDFCMRESLIST ResourcesTranslated)
{
    PNTASI_AOP_ADAPTER adapter = AppleAopGetContext(Device);

    UNREFERENCED_PARAMETER(ResourcesTranslated);

    if (adapter->IsT8152) {
        AppleAopT8152ReleaseHardware(adapter);
        adapter->Telemetry.Stage = (UCHAR)NTASI_AOP_STAGE_RELEASED;
        AppleAopPublishTelemetry(adapter, TRUE);
        return STATUS_SUCCESS;
    }

    if (adapter->HardwareReady) {
        AppleAopTearDown(adapter);
        adapter->HardwareReady = FALSE;
    }

    AppleAopUnmapResources(adapter);

    /*
     * Publish the final block AFTER unmapping rather than before: this is the
     * only stage that is a report rather than a warning, because by the time it
     * is written every hardware window is gone and nothing further can fault.
     * A devnode that reached RELEASED had an orderly teardown; one whose last
     * persisted stage is BRINGUP did not.
     */
    adapter->Telemetry.Stage = (UCHAR)NTASI_AOP_STAGE_RELEASED;
    AppleAopPublishTelemetry(adapter, TRUE);
    return STATUS_SUCCESS;
}

NTSTATUS AppleAopEvtD0Entry(WDFDEVICE Device, WDF_POWER_DEVICE_STATE PreviousState)
{
    UNREFERENCED_PARAMETER(Device);
    UNREFERENCED_PARAMETER(PreviousState);
    /*
     * All bring-up happens in PrepareHardware.  There is nothing to resume:
     * no stream is running at D0 entry, and the AOP is never stopped on the way
     * down, so its firmware state survives.
     */
    return STATUS_SUCCESS;
}

NTSTATUS AppleAopEvtD0Exit(WDFDEVICE Device, WDF_POWER_DEVICE_STATE TargetState)
{
    PNTASI_AOP_ADAPTER adapter = AppleAopGetContext(Device);

    UNREFERENCED_PARAMETER(TargetState);

    if (adapter->IsT8152) {
        AppleAopT8152D0Exit(adapter);
        return STATUS_SUCCESS;
    }

    WdfWaitLockAcquire(adapter->TransportLock, NULL);
    AppleAopCaptureStop(adapter);
    WdfWaitLockRelease(adapter->TransportLock);
    return STATUS_SUCCESS;
}

/* ---------------------------------------------------------------- IOCTL -- */

VOID AppleAopEvtIoDeviceControl(WDFQUEUE Queue, WDFREQUEST Request, size_t OutputLength,
                                size_t InputLength, ULONG IoControlCode)
{
    WDFDEVICE device = WdfIoQueueGetDevice(Queue);
    PNTASI_AOP_ADAPTER adapter = AppleAopGetContext(device);
    NTSTATUS status = STATUS_INVALID_DEVICE_REQUEST;
    size_t written = 0;

    UNREFERENCED_PARAMETER(InputLength);

    switch (IoControlCode) {
    case IOCTL_NTASI_AOP_REFRESH_STATE:
    case IOCTL_NTASI_AOP_GET_TELEMETRY: {
        PNTASI_AOP_TELEMETRY_REPORT report = NULL;

        if (OutputLength < sizeof(*report)) {
            status = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*report),
                                                (PVOID *)&report, NULL);
        if (!NT_SUCCESS(status))
            break;

        if (IoControlCode == IOCTL_NTASI_AOP_REFRESH_STATE &&
            adapter->ResourceCount >= NTASI_AOP_RES_REQUIRED) {
            WdfSpinLockAcquire(adapter->HwLock);
            AppleAopRefreshVolatile(adapter);
            WdfSpinLockRelease(adapter->HwLock);
        }

        AppleAopFillTelemetry(adapter, report);
        written = sizeof(*report);
        status = STATUS_SUCCESS;
        break;
    }

    case IOCTL_NTASI_AOP_GET_PDM_PARAMS: {
        PNTASI_AOP_PDM_PARAM_REPORT report = NULL;

        if (OutputLength < sizeof(*report)) {
            status = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*report),
                                                (PVOID *)&report, NULL);
        if (!NT_SUCCESS(status))
            break;

        AppleAopFillPdmReport(adapter, report);
        written = sizeof(*report);
        status = STATUS_SUCCESS;
        break;
    }

    case IOCTL_NTASI_AOP_GET_T8152_STATUS: {
        PNTASI_AOP_T8152_STATUS_REPORT report = NULL;

        if (!adapter->IsT8152 || adapter->T8152 == NULL) {
            status = STATUS_NOT_SUPPORTED;
            break;
        }
        if (OutputLength < sizeof(*report)) {
            status = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*report),
                                                (PVOID *)&report, NULL);
        if (!NT_SUCCESS(status))
            break;

        AppleAopT8152FillStatusReport(adapter->T8152, report);
        written = sizeof(*report);
        status = STATUS_SUCCESS;
        break;
    }

    case IOCTL_NTASI_AOP_SENSOR_GET_INFO: {
        PNTASI_AOP_SENSOR_BROKER_INFO info = NULL;

        if (!adapter->IsT8152 || adapter->T8152 == NULL) {
            status = STATUS_NOT_SUPPORTED;
            break;
        }
        if (OutputLength < sizeof(*info)) {
            status = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*info),
                                                (PVOID *)&info, NULL);
        if (!NT_SUCCESS(status))
            break;

        status = AppleAopT8152SensorGetInfo(adapter->T8152, info);
        if (NT_SUCCESS(status))
            written = sizeof(*info);
        break;
    }

    case IOCTL_NTASI_AOP_SENSOR_EPIC_CALL: {
        PNTASI_AOP_SENSOR_EPIC_REQ req = NULL;
        PNTASI_AOP_SENSOR_EPIC_RESP resp = NULL;
        NTASI_AOP_SENSOR_EPIC_REQ reqCopy;
        NTASI_AOP_SENSOR_EPIC_RESP respCopy;

        if (!adapter->IsT8152 || adapter->T8152 == NULL) {
            status = STATUS_NOT_SUPPORTED;
            break;
        }
        if (InputLength < sizeof(*req) || OutputLength < sizeof(*resp)) {
            status = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        status = WdfRequestRetrieveInputBuffer(Request, sizeof(*req),
                                               (PVOID *)&req, NULL);
        if (!NT_SUCCESS(status))
            break;
        status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*resp),
                                                (PVOID *)&resp, NULL);
        if (!NT_SUCCESS(status))
            break;

        reqCopy = *req;
        RtlZeroMemory(&respCopy, sizeof(respCopy));
        status = AppleAopT8152SensorEpicCall(adapter->T8152, &reqCopy, &respCopy);
        if (NT_SUCCESS(status)) {
            *resp = respCopy;
            written = sizeof(*resp);
        }
        break;
    }

    case IOCTL_NTASI_AOP_SENSOR_POLL_REPORTS: {
        PNTASI_AOP_SENSOR_POLL_OUT out = NULL;

        if (!adapter->IsT8152 || adapter->T8152 == NULL) {
            status = STATUS_NOT_SUPPORTED;
            break;
        }
        if (OutputLength < sizeof(*out)) {
            status = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*out),
                                                (PVOID *)&out, NULL);
        if (!NT_SUCCESS(status))
            break;

        status = AppleAopT8152SensorPollReports(adapter->T8152, out);
        if (NT_SUCCESS(status))
            written = sizeof(*out);
        break;
    }

    default:
        break;
    }

    WdfRequestCompleteWithInformation(Request, status, written);
}

/* ------------------------------------------------------------------ PnP -- */

NTSTATUS AppleAopEvtDeviceAdd(WDFDRIVER Driver, PWDFDEVICE_INIT DeviceInit)
{
    WDF_PNPPOWER_EVENT_CALLBACKS pnp;
    WDF_OBJECT_ATTRIBUTES attributes;
    WDF_IO_QUEUE_CONFIG queueConfig;
    WDF_TIMER_CONFIG timerConfig;
    ACX_DEVICEINIT_CONFIG acxDeviceInit;
    WDFDEVICE device = NULL;
    WDFQUEUE queue = NULL;
    PNTASI_AOP_ADAPTER adapter;
    NTSTATUS status;

    UNREFERENCED_PARAMETER(Driver);

    /*
     * ACX has to see the DEVICE_INIT before WdfDeviceCreate: it inserts its own
     * IRP preprocessing and its own file-object handling.  Calling this after
     * WdfDeviceCreate is the classic ACX mistake and shows up as a device that
     * enumerates but has no audio endpoint.
     */
    ACX_DEVICEINIT_CONFIG_INIT(&acxDeviceInit);
    status = AcxDeviceInitInitialize(DeviceInit, &acxDeviceInit);
    if (!NT_SUCCESS(status))
        return status;

    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDevicePrepareHardware = AppleAopEvtPrepareHardware;
    pnp.EvtDeviceReleaseHardware = AppleAopEvtReleaseHardware;
    pnp.EvtDeviceD0Entry = AppleAopEvtD0Entry;
    pnp.EvtDeviceD0Exit = AppleAopEvtD0Exit;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &pnp);

    WdfDeviceInitSetIoType(DeviceInit, WdfDeviceIoBuffered);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes, NTASI_AOP_ADAPTER);
    status = WdfDeviceCreate(&DeviceInit, &attributes, &device);
    if (!NT_SUCCESS(status))
        return status;

    adapter = AppleAopGetContext(device);
    RtlZeroMemory(adapter, sizeof(*adapter));
    adapter->Device = device;
    adapter->Telemetry.Version = NTASI_AOP_TELEMETRY_VERSION;
    adapter->Telemetry.Size = sizeof(adapter->Telemetry);
    adapter->Telemetry.AdmacChannel = NTASI_AOP_MIC_ADMAC_CHANNEL;
    adapter->Telemetry.AdmacIrqIndex = NTASI_AOP_ADMAC_IRQ_INDEX;
    /*
     * Signature stamped at AddDevice so a record persisted from the very first
     * stage is locatable.  AdmacChannel/AdmacIrqIndex above are compile-time
     * constants and get NO sampled bit -- see AppleAopIoctl.h.
     */
    adapter->Telemetry.Signature = NTASI_AOP_TELEMETRY_SIGNATURE;

    status = AppleAopAcxAddDevice(device);
    if (!NT_SUCCESS(status))
        return status;

    WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
    attributes.ParentObject = device;
    status = WdfSpinLockCreate(&attributes, &adapter->HwLock);
    if (!NT_SUCCESS(status))
        return status;

    WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
    attributes.ParentObject = device;
    status = WdfWaitLockCreate(&attributes, &adapter->TransportLock);
    if (!NT_SUCCESS(status))
        return status;

    /*
     * The capture ring is advanced by this timer, not by an interrupt.  See
     * AppleAopAudio.h: AIC 631 is a legal GSIV but nothing publishes it yet,
     * and the whole driver is written so that first light does not wait on it.
     */
    WDF_TIMER_CONFIG_INIT_PERIODIC(&timerConfig, AppleAopEvtCaptureTimer,
                                   NTASI_AOP_CAPTURE_POLL_MS);
    timerConfig.AutomaticSerialization = FALSE;
    WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
    attributes.ParentObject = device;
    attributes.ExecutionLevel = WdfExecutionLevelDispatch;
    status = WdfTimerCreate(&timerConfig, &attributes, &adapter->CaptureTimer);
    if (!NT_SUCCESS(status))
        return status;

    AppleAopReadBootPolicy(adapter, device);

    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&queueConfig, WdfIoQueueDispatchSequential);
    queueConfig.EvtIoDeviceControl = AppleAopEvtIoDeviceControl;
    status = WdfIoQueueCreate(device, &queueConfig, WDF_NO_OBJECT_ATTRIBUTES, &queue);
    if (!NT_SUCCESS(status))
        return status;

    status = WdfDeviceCreateDeviceInterface(device, &GUID_DEVINTERFACE_APPLE_AOP_AUDIO,
                                            NULL);
    if (!NT_SUCCESS(status))
        return status;

    return STATUS_SUCCESS;
}

NTSTATUS DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath)
{
    WDF_DRIVER_CONFIG config;
    ACX_DRIVER_CONFIG acxConfig;
    WDFDRIVER driver = NULL;
    NTSTATUS status;

    WDF_DRIVER_CONFIG_INIT(&config, AppleAopEvtDeviceAdd);
    status = WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES, &config,
                             &driver);
    if (!NT_SUCCESS(status))
        return status;

    ACX_DRIVER_CONFIG_INIT(&acxConfig);
    return AcxDriverInitialize(driver, &acxConfig);
}
