/* SPDX-License-Identifier: MIT */
/*
 * J715 (MacBook Air 15" M4, T8132, G16G, firmware 25G83): the WDDM side of the
 * boot probe, selected by AgxwStartMode 'G17B' with AgxwDiagnosticHardwareProfile
 * 23 (AGXW_PROFILE_J715; 3 before upstream took 3..22). Like the J813 probe it is
 * one-shot per arm and once per boot, records
 * what it saw in the driver key, and fails the start on purpose: no adapter is
 * published, so the display driver already on the panel keeps it. The firmware
 * session and its memory stay until reboot.
 *
 * Registry (driver key):
 *   AgxwBootArm (DWORD 'G17B')  consumed before any register access
 *   AgxwJ715Probe (REG_BINARY)   struct agxw_j715_probe
 *   AgxwBootTrace (REG_BINARY)   struct agxw_g17_boot_trace
 *   AgxwBootOutcome (DWORD)      NTSTATUS of the probe
 */
#include "AppleAgxWddm.h"
#include "agxw_agx3_boot.h"
#include "agxw_g16_job.h"
#include "AppleAgxWddmJ715.h"

#define AGXW_J715_ARM_VALUE_NAME L"AgxwBootArm"
#define AGXW_J715_MARKER \
    L"\\Registry\\Machine\\SYSTEM\\CurrentControlSet\\Control\\AppleAgxWddmJ715Probe"
#define AGXW_J715_TAG 'J71A'
/* The J813 probe's outcomes: the firmware runs (the start still fails), or not. */
#define AGXW_J715_STATUS_RUNNING STATUS_NOT_SUPPORTED
#define AGXW_J715_STATUS_FAILED STATUS_DEVICE_HARDWARE_ERROR
#define AGXW_J715_STATUS_NOT_ARMED STATUS_DEVICE_NOT_READY
#define AGXW_J715_STATUS_ARM_STUCK STATUS_ACCESS_DENIED

struct agxw_j715_record {
    struct agxw_j715_probe probe;
    struct agxw_g17_boot_trace trace;
};

static VOID AgxwJ715Persist(PAGXW_ADAPTER Adapter, const struct agxw_j715_record *Record,
                            NTSTATUS Outcome)
{
    HANDLE key = NULL;
    UNICODE_STRING name;
    ULONG outcome = (ULONG)Outcome;

    if (!NT_SUCCESS(IoOpenDeviceRegistryKey(Adapter->PhysicalDeviceObject,
                                            PLUGPLAY_REGKEY_DRIVER, KEY_WRITE, &key)))
        return;
    if (Record != NULL) {
        RtlInitUnicodeString(&name, L"AgxwJ715Probe");
        (VOID)ZwSetValueKey(key, &name, 0, REG_BINARY, (PVOID)&Record->probe,
                            sizeof(Record->probe));
        RtlInitUnicodeString(&name, L"AgxwBootTrace");
        (VOID)ZwSetValueKey(key, &name, 0, REG_BINARY, (PVOID)&Record->trace,
                            sizeof(Record->trace));
    }
    RtlInitUnicodeString(&name, L"AgxwBootOutcome");
    (VOID)ZwSetValueKey(key, &name, 0, REG_DWORD, &outcome, sizeof(outcome));
    (VOID)ZwFlushKey(key);
    ZwClose(key);
}

/* The render start's records (AgxwJ715BootSession): the same values the probe
 * writes. PASSIVE_LEVEL. */
VOID AgxwJ715PersistRecord(PAGXW_ADAPTER Adapter, const struct agxw_j715_probe *Probe,
                           const struct agxw_g17_boot_trace *Trace, NTSTATUS Outcome)
{
    struct agxw_j715_record *record;

    if (Adapter == NULL || Probe == NULL || Trace == NULL)
        return;
    record = (struct agxw_j715_record *)ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*record),
                                                       AGXW_J715_TAG);
    if (record == NULL) {
        AgxwJ715Persist(Adapter, NULL, Outcome);
        return;
    }
    RtlCopyMemory(&record->probe, Probe, sizeof(record->probe));
    RtlCopyMemory(&record->trace, Trace, sizeof(record->trace));
    AgxwJ715Persist(Adapter, record, Outcome);
    ExFreePoolWithTag(record, AGXW_J715_TAG);
}

/* One-shot: the arm is gone (and flushed) before any register access, so a
 * probe that takes the machine down never repeats on the next boot. */
static NTSTATUS AgxwJ715ConsumeArm(PAGXW_ADAPTER Adapter)
{
    HANDLE key = NULL;
    UNICODE_STRING name;
    ULONG value = 0, bytes = 0;
    UCHAR buffer[sizeof(KEY_VALUE_PARTIAL_INFORMATION) + sizeof(ULONG)];
    NTSTATUS status;

    if (!AgxwReadDriverKeyDword(Adapter->PhysicalDeviceObject, AGXW_J715_ARM_VALUE_NAME,
                                &value) ||
        value != AGXW_START_MODE_G17_BOOT_PROBE_REGISTRY)
        return AGXW_J715_STATUS_NOT_ARMED;
    status = IoOpenDeviceRegistryKey(Adapter->PhysicalDeviceObject, PLUGPLAY_REGKEY_DRIVER,
                                     KEY_ALL_ACCESS, &key);
    if (!NT_SUCCESS(status))
        return AGXW_J715_STATUS_ARM_STUCK;
    RtlInitUnicodeString(&name, AGXW_J715_ARM_VALUE_NAME);
    status = ZwDeleteValueKey(key, &name);
    if (NT_SUCCESS(status))
        status = ZwFlushKey(key);
    if (NT_SUCCESS(status) &&
        ZwQueryValueKey(key, &name, KeyValuePartialInformation, buffer, sizeof(buffer),
                        &bytes) != STATUS_OBJECT_NAME_NOT_FOUND)
        status = AGXW_J715_STATUS_ARM_STUCK;
    ZwClose(key);
    return NT_SUCCESS(status) ? STATUS_SUCCESS : AGXW_J715_STATUS_ARM_STUCK;
}

NTSTATUS AgxwJ715StartDevice(PAGXW_ADAPTER Adapter)
{
    struct agxw_j715_record *record;
    NTSTATUS status;
    int result;

    if (Adapter == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;
    status = AgxwJ715ConsumeArm(Adapter);
    if (NT_SUCCESS(status) && AgxwClaimUptimeMarkerNamed(AGXW_J715_MARKER))
        status = STATUS_PNP_REBOOT_REQUIRED; /* already probed in this boot */
    if (!NT_SUCCESS(status)) {
        AgxwJ715Persist(Adapter, NULL, status);
        return status;
    }
    /* Kept until reboot: the firmware session it describes is. */
    record = (struct agxw_j715_record *)ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*record),
                                                        AGXW_J715_TAG);
    if (record == NULL) {
        AgxwJ715Persist(Adapter, NULL, STATUS_INSUFFICIENT_RESOURCES);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    result = AgxwJ715Probe(&record->probe, &record->trace);
    status = result == 0 ? AGXW_J715_STATUS_RUNNING : AGXW_J715_STATUS_FAILED;
    AgxwJ715Persist(Adapter, record, status);
    return status;
}

/* ---- G6 (part 2): the render start's experiment gates (FAILURE-MODES-g16g-25g83.md section G) ----------------
 *
 * Driver key, read once per start from AgxwG17PublishParams with the firmware session idle:
 *   AgxwJ715GpuTimestamps (DWORD 'G6TS')  firmware timestamps (the session's ITS per job, converted at 24 MHz, the
 *                                         measurement against CNTVCT) and GET_PARAMS GPU_TIMESTAMPS_PUBLISHED
 *   AgxwJ715SoftFaults (DWORD 'G6SF')     GET_PARAMS SOFT_FAULTS, with the firmware's soft-fault word read at 3
 * Absent or any other value: off, the J715 start as before G6. Each start first deletes what an earlier boot left
 * of the results below, so they always describe this boot:
 *   AgxwJ715GatesApplied (DWORD)          bit 0 timestamps on, bit 1 SOFT_FAULTS advertised (only when a gate is set)
 *   AgxwJ715TsCalib (REG_BINARY)          struct agxw_g16_ts_calib, at every journal flush with timestamps on, and
 *   AgxwJ715TsSamples, ...TsMissing, ...TsBackwards, ...TsOutside, ...TsHzLow, ...TsHzHigh (DWORD) from it
 *   AgxwJ715FaultEvents (DWORD), AgxwJ715FaultEvent (REG_BINARY, 4 words)  with SOFT_FAULTS advertised
 * and, gate or not (part 3, session 191's evidence; diagnostics only), at every journal flush:
 *   AgxwJ715Room (REG_BINARY)             struct agxw_g16_room_record: pass slot 0's growth, the renders that
 *                                         reached it (layers, size), agx16's event records by type
 * Untested on the Air: session 191 sets the gates for its test boot only. */
#define AGXW_J715_GATE_TIMESTAMPS_ON 0x47365453u  /* 'G6TS' */
#define AGXW_J715_GATE_SOFT_FAULTS_ON 0x47365346u /* 'G6SF' */

static const PCWSTR AgxwJ715GateResults[] = {
    L"AgxwJ715GatesApplied", L"AgxwJ715TsCalib",     L"AgxwJ715TsSamples",
    L"AgxwJ715TsMissing",    L"AgxwJ715TsBackwards", L"AgxwJ715TsOutside",
    L"AgxwJ715TsHzLow",      L"AgxwJ715TsHzHigh",    L"AgxwJ715FaultEvents",
    L"AgxwJ715FaultEvent",   L"AgxwJ715Room"};

static VOID AgxwJ715SetValue(HANDLE Key, PCWSTR Name, ULONG Type, PVOID Data, ULONG Bytes)
{
    UNICODE_STRING name;

    RtlInitUnicodeString(&name, Name);
    (VOID)ZwSetValueKey(Key, &name, 0, Type, Data, Bytes);
}

uint64_t AgxwJ715ApplyGates(PAGXW_ADAPTER Adapter, struct agxw_g17_boot *Boot)
{
    HANDLE key = NULL;
    UNICODE_STRING name;
    ULONG value = 0, applied;
    uint32_t gates = 0u;
    uint64_t features = 0u;
    BOOLEAN changed = FALSE;

    if (Adapter == NULL || Boot == NULL || Adapter->PhysicalDeviceObject == NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL)
        return 0u;
    if (AgxwReadDriverKeyDword(Adapter->PhysicalDeviceObject, L"AgxwJ715GpuTimestamps", &value) &&
        value == AGXW_J715_GATE_TIMESTAMPS_ON)
        gates |= AGXW_G16_GATE_TIMESTAMPS;
    value = 0;
    if (AgxwReadDriverKeyDword(Adapter->PhysicalDeviceObject, L"AgxwJ715SoftFaults", &value) &&
        value == AGXW_J715_GATE_SOFT_FAULTS_ON)
        gates |= AGXW_G16_GATE_SOFT_FAULTS;
    if ((gates & AGXW_G16_GATE_TIMESTAMPS) != 0u)
        (VOID)agxw_g16_job_enable_firmware_timestamps(Boot); /* idle: the carrier job retired */
    features = agxw_g16_job_gated_features(Boot, gates);
    if (!NT_SUCCESS(IoOpenDeviceRegistryKey(Adapter->PhysicalDeviceObject, PLUGPLAY_REGKEY_DRIVER,
                                            KEY_WRITE, &key)))
        return features;
    for (ULONG i = 0; i < RTL_NUMBER_OF(AgxwJ715GateResults); i++)
    {
        RtlInitUnicodeString(&name, AgxwJ715GateResults[i]);
        if (NT_SUCCESS(ZwDeleteValueKey(key, &name)))
            changed = TRUE; /* an earlier boot's */
    }
    if (gates != 0u)
    {
        applied = ((features & AGXW_G17_FEATURE_GPU_TIMESTAMPS_PUBLISHED) != 0u ? 1u : 0u) |
                  ((features & AGXW_G17_FEATURE_SOFT_FAULTS) != 0u ? 2u : 0u);
        AgxwJ715SetValue(key, L"AgxwJ715GatesApplied", REG_DWORD, &applied, sizeof(applied));
        changed = TRUE;
    }
    if (changed)
        (VOID)ZwFlushKey(key);
    ZwClose(key);
    return features;
}

VOID AgxwJ715PersistGated(PAGXW_ADAPTER Adapter, HANDLE Key, struct agxw_g17_boot *Boot,
                          const struct agxw_g17_job *Job)
{
    static const PCWSTR names[6] = {L"AgxwJ715TsSamples",   L"AgxwJ715TsMissing",
                                    L"AgxwJ715TsBackwards", L"AgxwJ715TsOutside",
                                    L"AgxwJ715TsHzLow",     L"AgxwJ715TsHzHigh"};
    struct agxw_g16_ts_calib cal;

    if (Adapter == NULL || Key == NULL || Boot == NULL || Boot->config.g16 == NULL)
        return;
    /* BUSY (a sample was being written): the next flush writes it */
    if (Job != NULL && agxw_g16_job_timestamp_calibration(Job, &cal) == 0)
    {
        ULONG v[6];
        v[0] = cal.samples;
        v[1] = cal.missing;
        v[2] = cal.backwards;
        v[3] = cal.outside;
        v[4] = cal.hz_low > MAXULONG ? MAXULONG : (ULONG)cal.hz_low;
        v[5] = cal.hz_high > MAXULONG ? MAXULONG : (ULONG)cal.hz_high;
        AgxwJ715SetValue(Key, L"AgxwJ715TsCalib", REG_BINARY, &cal, (ULONG)sizeof(cal));
        for (ULONG i = 0; i < RTL_NUMBER_OF(names); i++)
            AgxwJ715SetValue(Key, names[i], REG_DWORD, &v[i], (ULONG)sizeof(v[i]));
    }
    if ((Adapter->G17Params.features & AGXW_G17_FEATURE_SOFT_FAULTS) != 0u)
    {
        uint32_t last[4];
        ULONG events = agxw_g16_job_fault_events(Boot, last);
        AgxwJ715SetValue(Key, L"AgxwJ715FaultEvents", REG_DWORD, &events, (ULONG)sizeof(events));
        AgxwJ715SetValue(Key, L"AgxwJ715FaultEvent", REG_BINARY, last, (ULONG)sizeof(last));
    }
    /* part 3: the render room and the event kinds, whatever the gates say (diagnostics only) */
    {
        struct agxw_g16_room_record room;
        if (Job != NULL && agxw_g16_job_room_record(Job, &room) == 0)
            AgxwJ715SetValue(Key, L"AgxwJ715Room", REG_BINARY, &room, (ULONG)sizeof(room));
    }
}
