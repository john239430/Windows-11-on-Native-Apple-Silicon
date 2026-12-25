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
