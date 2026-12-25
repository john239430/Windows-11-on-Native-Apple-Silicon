/* SPDX-License-Identifier: MIT */
/* Unified-owner admission (stage E, FULL-NO-PRODUCER-FAILURES.md). The resource
 * shape is admitted first; then each blocker is admitted on its own
 * (agxw_unified_admission.c) for the one mode that may start: the FULL start
 * with no GPU producer. Anything else refuses exactly as before. The arms are
 * only read here; the start consumes them. */
#include "AppleAgxWddm.h"
#include "agxw_unified_resources.h"
#include "agxw_agx3_boot.h"
#include "agxw_unified_noprod.h"
#include "agxw_unified_admission.h"
#include "../../../common/adt/AppleAdtCore.h"

/* Pin AppleAdtSelectAgxwProfileId() return codes to enum agxw_profile_id. */
_Static_assert(AGXW_PROFILE_J813 == 1u && AGXW_PROFILE_J516C == 2u &&
               AGXW_PROFILE_J313 == 4u && AGXW_PROFILE_J514S == 5u &&
               AGXW_PROFILE_J804 == 6u && AGXW_PROFILE_T8112 == 7u &&
               AGXW_PROFILE_T6000_V27 == 8u && AGXW_PROFILE_T6001 == 9u &&
               AGXW_PROFILE_T6002 == 10u && AGXW_PROFILE_T8122 == 11u &&
               AGXW_PROFILE_T8132 == 12u && AGXW_PROFILE_T6020 == 13u &&
               AGXW_PROFILE_T6021 == 14u && AGXW_PROFILE_T6022 == 15u &&
               AGXW_PROFILE_T8140 == 16u && AGXW_PROFILE_J704 == 17u &&
               AGXW_PROFILE_T6050_S == 18u && AGXW_PROFILE_T6050_C == 19u &&
               AGXW_PROFILE_T6050_D == 20u && AGXW_PROFILE_T6040 == 21u &&
               AGXW_PROFILE_T6041 == 22u,
               "AppleAdtSelectAgxwProfileId enum agxw_profile_id alignment");

/* Read-only: a DWORD under the driver key's Parameters subkey (where the
 * display core keeps DcpSessionArm/DcpProbeArm). */
static BOOLEAN AgxwUnifiedReadParameter(PDEVICE_OBJECT Pdo, PCWSTR Name, ULONG *Value)
{
    UCHAR buffer[sizeof(KEY_VALUE_PARTIAL_INFORMATION) + sizeof(ULONG)];
    PKEY_VALUE_PARTIAL_INFORMATION info = (PKEY_VALUE_PARTIAL_INFORMATION)buffer;
    OBJECT_ATTRIBUTES attributes;
    UNICODE_STRING subkey, value;
    HANDLE key = NULL, parameters = NULL;
    ULONG bytes = 0;
    NTSTATUS status;
    BOOLEAN found = FALSE;

    if (!NT_SUCCESS(IoOpenDeviceRegistryKey(Pdo, PLUGPLAY_REGKEY_DRIVER, KEY_READ, &key)))
        return FALSE;
    RtlInitUnicodeString(&subkey, L"Parameters");
    InitializeObjectAttributes(&attributes, &subkey, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, key, NULL);
    status = ZwOpenKey(&parameters, KEY_QUERY_VALUE, &attributes);
    ZwClose(key);
    if (!NT_SUCCESS(status))
        return FALSE;
    RtlInitUnicodeString(&value, Name);
    status = ZwQueryValueKey(parameters, &value, KeyValuePartialInformation, info, sizeof(buffer), &bytes);
    if (NT_SUCCESS(status) && info->Type == REG_DWORD && info->DataLength == sizeof(ULONG)) {
        *Value = *(UNALIGNED ULONG *)info->Data;
        found = TRUE;
    }
    ZwClose(parameters);
    return found;
}

/* FP23: after the unified arm was consumed, a failed start leaves no DCP arm
 * set either. The display core consumes them itself when its start runs;
 * deleting an absent value is harmless. */
VOID AgxwUnifiedDeleteDcpArms(PAGXW_ADAPTER Adapter)
{
    static const PCWSTR names[] = {L"DcpSessionArm", L"DcpProbeArm"};
    OBJECT_ATTRIBUTES attributes;
    UNICODE_STRING subkey, value;
    HANDLE key = NULL, parameters = NULL;
    NTSTATUS status;

    if (Adapter == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL ||
        !NT_SUCCESS(IoOpenDeviceRegistryKey(Adapter->PhysicalDeviceObject, PLUGPLAY_REGKEY_DRIVER,
                                            KEY_READ, &key)))
        return;
    RtlInitUnicodeString(&subkey, L"Parameters");
    InitializeObjectAttributes(&attributes, &subkey, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, key, NULL);
    status = ZwOpenKey(&parameters, KEY_SET_VALUE, &attributes);
    ZwClose(key);
    if (!NT_SUCCESS(status))
        return;
    for (ULONG i = 0; i < RTL_NUMBER_OF(names); i++) {
        RtlInitUnicodeString(&value, names[i]);
        (VOID)ZwDeleteValueKey(parameters, &value);
    }
    (VOID)ZwFlushKey(parameters);
    ZwClose(parameters);
}

/* RW9: the core walks the list's bytes; this is the layout it reads. */
_Static_assert(sizeof(CM_PARTIAL_RESOURCE_DESCRIPTOR) == AGXW_UNIFIED_CM_DESCRIPTOR_BYTES &&
               offsetof(CM_RESOURCE_LIST, List[0].PartialResourceList.PartialDescriptors) ==
                   AGXW_UNIFIED_CM_LIST_HEADER_BYTES &&
               offsetof(CM_RESOURCE_LIST, List[0].PartialResourceList.Count) == 16 &&
               offsetof(CM_PARTIAL_RESOURCE_DESCRIPTOR, Flags) == 2 &&
               offsetof(CM_PARTIAL_RESOURCE_DESCRIPTOR, u.Memory.Start) == 4 &&
               offsetof(CM_PARTIAL_RESOURCE_DESCRIPTOR, u.Memory.Length) == 12 &&
               CmResourceTypeInterrupt == AGXW_UNIFIED_CM_TYPE_INTERRUPT &&
               CmResourceTypeMemory == AGXW_UNIFIED_CM_TYPE_MEMORY &&
               CmResourceTypeDevicePrivate == AGXW_UNIFIED_CM_TYPE_DEVICE_PRIVATE &&
               CM_RESOURCE_MEMORY_COMBINEDWRITE == AGXW_UNIFIED_MEMORY_COMBINEDWRITE &&
               CM_RESOURCE_MEMORY_CACHEABLE == AGXW_UNIFIED_MEMORY_CACHEABLE,
               "CM_RESOURCE_LIST layout the resource walk reads");

static int AgxwUnifiedRamOverlap(void *Context, uint64_t Base, uint64_t Bytes)
{
    PPHYSICAL_MEMORY_RANGE p = Context;
    if (p == NULL || Bytes == 0 || Base > UINT64_MAX - Bytes) return -1;
    for (; p->BaseAddress.QuadPart || p->NumberOfBytes.QuadPart; p++) {
        uint64_t b = (uint64_t)p->BaseAddress.QuadPart;
        uint64_t n = (uint64_t)p->NumberOfBytes.QuadPart;
        if (n > UINT64_MAX - b) return -1;
        if (Base < b + n && b < Base + Bytes) return 1;
    }
    return 0;
}

/* Resolve unified GPU profile dynamically from live Aura EL2 ADT for generic
 * ACPI\AURAAGX0 devnodes. Explicitly refuses T6032 and unrecognized SoCs. */
static BOOLEAN AgxwResolveProfileFromLiveAdt(uint32_t *ProfileIdOut)
{
    PHYSICAL_ADDRESS adtPhys;
    uint64_t mmfr0 = (uint64_t)_ReadStatusReg(ARM64_SYSREG(3, 0, 0, 7, 0));
    uint64_t adtPa = AppleAdtAuraEl2PaFromMmfr0(mmfr0);
    const uint8_t *probe;
    const uint8_t *full;
    uint32_t chipId;
    uint32_t mapBytes;
    APPLE_ADT_GPU_IDENTITY id;
    uint32_t resolved = 0u;

    if (ProfileIdOut == NULL)
        return FALSE;
    *ProfileIdOut = AGXW_PROFILE_G14;

    adtPhys.QuadPart = (LONGLONG)adtPa;
    probe = (const uint8_t *)MmMapIoSpaceEx(adtPhys, APPLE_ADT_PROBE_BYTES, PAGE_READONLY);
    if (probe == NULL)
        return FALSE;
    chipId = AppleAdtDetectChipId(probe, APPLE_ADT_PROBE_BYTES);
    MmUnmapIoSpace((PVOID)probe, APPLE_ADT_PROBE_BYTES);
    if (chipId == 0u || chipId == 0x6032u)
        return FALSE;

    mapBytes = AppleAdtMapBytesForChip(chipId);
    full = (const uint8_t *)MmMapIoSpaceEx(adtPhys, mapBytes, PAGE_READONLY);
    if (full == NULL)
        return FALSE;
    if (AppleAdtQueryGpuIdentity(full, mapBytes, &id)) {
        resolved = AppleAdtSelectAgxwProfileId(&id);
    }
    MmUnmapIoSpace((PVOID)full, mapBytes);

    if (resolved == 0u)
        return FALSE;
    *ProfileIdOut = resolved;
    return TRUE;
}

/* Bounded exact hardware ID lookup across all supported unified Apple Silicon
 * GPU+DCP ACPI devnodes, plus generic ACPI\AURAAGX0 live-ADT identity discovery.
 * T6032 (M3 Ultra) is intentionally omitted and refused. */
static NTSTATUS AgxwUnifiedIdentity(PDEVICE_OBJECT Pdo, PBOOLEAN Match, uint32_t *ProfileId)
{
    static const struct {
        PCWSTR Hwid;
        uint32_t ProfileId;
    } kTable[] = {
        { L"ACPI\\AURA8171", AGXW_PROFILE_J813 },
        { L"ACPI\\AURA8174", AGXW_PROFILE_J704 },
        { L"ACPI\\AURA6031", AGXW_PROFILE_J516C },
        { L"ACPI\\AURA8101", AGXW_PROFILE_J313 },
        { L"ACPI\\AURA8151", AGXW_PROFILE_J804 },
        { L"ACPI\\AURA8112", AGXW_PROFILE_T8112 },
        { L"ACPI\\AURA6000", AGXW_PROFILE_T6000_V27 },
        { L"ACPI\\AURA6001", AGXW_PROFILE_T6001 },
        { L"ACPI\\AURA6002", AGXW_PROFILE_T6002 },
        { L"ACPI\\AURA6020", AGXW_PROFILE_T6020 },
        { L"ACPI\\AURA6021", AGXW_PROFILE_T6021 },
        { L"ACPI\\AURA6022", AGXW_PROFILE_T6022 },
        { L"ACPI\\AURA8122", AGXW_PROFILE_T8122 },
        { L"ACPI\\AURA6030", AGXW_PROFILE_J514S },
        { L"ACPI\\AURA8132", AGXW_PROFILE_T8132 },
        { L"ACPI\\AURA6040", AGXW_PROFILE_T6040 },
        { L"ACPI\\AURA6041", AGXW_PROFILE_T6041 },
        { L"ACPI\\AURA8140", AGXW_PROFILE_T8140 },
        { L"ACPI\\AURA6050", AGXW_PROFILE_T6050_S },
        { L"ACPI\\AURA6051", AGXW_PROFILE_T6050_C },
        { L"ACPI\\AURA6052", AGXW_PROFILE_T6050_D },
    };
    WCHAR ids[256];
    ULONG bytes = 0;
    NTSTATUS status;
    BOOLEAN genericMatch = FALSE;
    *Match = FALSE;
    *ProfileId = AGXW_PROFILE_G14;
    RtlZeroMemory(ids, sizeof(ids));
    status = IoGetDeviceProperty(Pdo, DevicePropertyHardwareID, sizeof(ids), ids, &bytes);
    if (!NT_SUCCESS(status)) return status;
    if (bytes < 2 * sizeof(WCHAR) || bytes > sizeof(ids) || bytes % sizeof(WCHAR))
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    ULONG count = bytes / sizeof(WCHAR);
    if (ids[count - 1] != 0 || ids[count - 2] != 0)
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    for (ULONG i = 0; i + 1 < count && ids[i] != 0;) {
        ULONG end = i;
        UNICODE_STRING current;
        UNICODE_STRING genericExpected;
        while (end < count && ids[end]) end++;
        if (end == count) return STATUS_DEVICE_CONFIGURATION_ERROR;
        current.Buffer = ids + i;
        current.Length = current.MaximumLength = (USHORT)((end - i) * sizeof(WCHAR));
        for (ULONG t = 0; t < RTL_NUMBER_OF(kTable); t++) {
            UNICODE_STRING expected;
            RtlInitUnicodeString(&expected, kTable[t].Hwid);
            if (RtlEqualUnicodeString(&current, &expected, TRUE)) {
                *Match = TRUE;
                *ProfileId = kTable[t].ProfileId;
                break;
            }
        }
        RtlInitUnicodeString(&genericExpected, L"ACPI\\AURAAGX0");
        if (RtlEqualUnicodeString(&current, &genericExpected, TRUE)) {
            genericMatch = TRUE;
        }
        i = end + 1;
    }
    if (!*Match && genericMatch) {
        uint32_t adtProfile = 0u;
        if (AgxwResolveProfileFromLiveAdt(&adtProfile)) {
            *Match = TRUE;
            *ProfileId = adtProfile;
        } else {
            return STATUS_NOT_SUPPORTED;
        }
    }
    return STATUS_SUCCESS;
}

NTSTATUS AgxwUnifiedPreflight(PAGXW_ADAPTER Adapter,
    const DXGKRNL_INTERFACE *Dxgk, PBOOLEAN Handled)
{
    struct agxw_unified_resource memory[AGXW_UNIFIED_MAX_RESOURCES];
    struct agxw_unified_inventory inventory;
    struct agxw_j804_extra_resources j804_extra;
    struct agxw_unified_resource local_pool;
    uint32_t has_local_pool = 0u;
    DXGK_DEVICE_INFO info;
    PPHYSICAL_MEMORY_RANGE ram = NULL;
    BOOLEAN match = FALSE;
    uint32_t profileId = AGXW_PROFILE_G14;
    const struct agxw_hardware_profile *profile = NULL;
    BOOLEAN isJ516c = FALSE;
    BOOLEAN isJ514s = FALSE;
    BOOLEAN isJ313 = FALSE;
    BOOLEAN isJ804 = FALSE;
    BOOLEAN admitted = FALSE;
    ULONG count = 0;
    ULONG irqCount = 0;
    ULONG irqLevels[AGXW_UNIFIED_MAX_INTERRUPTS] = { 0u, 0u, 0u };
    ULONG irqVectors[AGXW_UNIFIED_MAX_INTERRUPTS] = { 0u, 0u, 0u };
    NTSTATUS status;
    HANDLE key = NULL;
    UNICODE_STRING value;
    struct agxw_unified_arms arms;
    struct agxw_unified_admission admission;
    struct agxw_unified_admission_v2 recordV2;
    /* RESOURCE-WALK-FAILURES.md DG1: AgxwResourceWalkV1, beside V1/V2. */
    struct {
        ULONG magic, version, bytes;
        struct agxw_unified_walk_report report;
    } walk;
    BOOLEAN walked_list = FALSE;
    struct {
        ULONG magic, version, bytes, blocked;
        LONG status;
        ULONG resource_count;
        struct agxw_unified_inventory inventory;
    } record;
    if (Adapter == NULL || Dxgk == NULL || Handled == NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL) return STATUS_INVALID_PARAMETER;
    *Handled = FALSE;
    status = AgxwUnifiedIdentity(Adapter->PhysicalDeviceObject, &match, &profileId);
    if (!NT_SUCCESS(status)) return status;
    if (!match) return STATUS_SUCCESS;
    profile = agxw_profile_lookup(profileId);
    if (profile == NULL || !agxw_profile_is_unified(profile))
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    isJ516c = (profileId == AGXW_PROFILE_J516C);
    isJ514s = (profileId == AGXW_PROFILE_J514S);
    isJ313 = (profileId == AGXW_PROFILE_J313);
    isJ804 = (profileId == AGXW_PROFILE_J804);
    *Handled = TRUE;
    /* A retained owner cannot replace either half of its snapshot. */
    if (Adapter->J813UnifiedResourcesReady || Adapter->Started ||
        Adapter->HardwarePrepared || Adapter->FirmwareBooted ||
        Adapter->G17Session != NULL)
        return STATUS_INVALID_DEVICE_STATE;
    RtlZeroMemory(&inventory, sizeof(inventory));
    RtlZeroMemory(&j804_extra, sizeof(j804_extra));
    RtlZeroMemory(&local_pool, sizeof(local_pool));
    RtlZeroMemory(&record, sizeof(record));
    RtlZeroMemory(&walk, sizeof(walk));
    walk.magic = 0x5733314au; /* 'J13W' */
    walk.version = 1;
    walk.bytes = sizeof(walk);
    if (AgxwReadStartMode(Adapter->PhysicalDeviceObject) != AGXW_START_MODE_FULL)
        return STATUS_DEVICE_NOT_READY;
    if (Dxgk->Size < RTL_SIZEOF_THROUGH_FIELD(DXGKRNL_INTERFACE, DxgkCbGetDeviceInformation) ||
        Dxgk->DxgkCbGetDeviceInformation == NULL) return STATUS_REVISION_MISMATCH;
    RtlZeroMemory(&info, sizeof(info));
    status = Dxgk->DxgkCbGetDeviceInformation(Dxgk->DeviceHandle, &info);
    if (!NT_SUCCESS(status)) goto Done;
    if (info.TranslatedResourceList == NULL || info.TranslatedResourceList->Count != 1) {
        status = STATUS_DEVICE_CONFIGURATION_ERROR; goto Done;
    }
    /* RESOURCE-WALK-FAILURES.md (boot 158): Windows' ACPI driver follows each
     * of the 16 memory entries with a device-private entry (32 in all). The
     * core walks the list's own bytes: device-private entries skipped where
     * they are, exactly 16 memory entries in declared order, any other type
     * refused. Everything after this point reads the filtered array. */
    {
        SIZE_T walked = 0;
        SIZE_T walkedIrqs = 0;
        SIZE_T bytes = AGXW_UNIFIED_CM_LIST_HEADER_BYTES +
            (SIZE_T)info.TranslatedResourceList->List[0].PartialResourceList.Count *
                AGXW_UNIFIED_CM_DESCRIPTOR_BYTES;
        walked_list = TRUE;
        if ((isJ804
                 ? agxw_unified_resource_walk_j804(
                       (const uint8_t *)info.TranslatedResourceList, bytes,
                       memory, &walked, &walkedIrqs, &walk.report)
                 : agxw_unified_resource_walk_ex(
                       (const uint8_t *)info.TranslatedResourceList, bytes,
                       memory, &walked, &walkedIrqs, &walk.report)) != 0) {
            status = STATUS_DEVICE_CONFIGURATION_ERROR; goto Done;
        }
        count = (ULONG)walked;
        irqCount = (ULONG)walkedIrqs;
        {
            ULONG pi;
            ULONG irqIdx = 0u;
            const CM_PARTIAL_RESOURCE_LIST *plist =
                &info.TranslatedResourceList->List[0].PartialResourceList;
            for (pi = 0u; pi < plist->Count && irqIdx < AGXW_UNIFIED_MAX_INTERRUPTS; pi++) {
                const CM_PARTIAL_RESOURCE_DESCRIPTOR *pd = &plist->PartialDescriptors[pi];
                if (pd->Type == CmResourceTypeInterrupt) {
                    irqLevels[irqIdx] = pd->u.Interrupt.Level;
                    irqVectors[irqIdx] = pd->u.Interrupt.Vector;
                    irqIdx++;
                }
            }
        }
    }
    ram = MmGetPhysicalMemoryRanges();
    if (isJ804) {
        if (agxw_j804_unified_resources(
                memory, count, irqCount, AgxwUnifiedRamOverlap, ram,
                &inventory, &j804_extra) != 0) {
            status = STATUS_DEVICE_CONFIGURATION_ERROR; goto Done;
        }
    } else if (isJ514s) {
        if (agxw_j514s_unified_resources(
                memory, count, irqCount, AgxwUnifiedRamOverlap, ram,
                &inventory) != 0) {
            status = STATUS_DEVICE_CONFIGURATION_ERROR; goto Done;
        }
    } else if (isJ516c) {
        if (agxw_j516c_unified_resources(
                memory, count, irqCount, AgxwUnifiedRamOverlap, ram,
                &inventory) != 0) {
            status = STATUS_DEVICE_CONFIGURATION_ERROR; goto Done;
        }
    } else if (isJ313) {
        if (agxw_j313_unified_resources(
                memory, count, irqCount, AgxwUnifiedRamOverlap, ram,
                &inventory) != 0) {
            status = STATUS_DEVICE_CONFIGURATION_ERROR; goto Done;
        }
    } else if (profileId == AGXW_PROFILE_J813 || profileId == AGXW_PROFILE_J704) {
        if (agxw_unified_resources_with_pool(
                memory, count, irqCount, AgxwUnifiedRamOverlap, ram,
                &inventory, &local_pool, &has_local_pool) != 0) {
            status = STATUS_DEVICE_CONFIGURATION_ERROR; goto Done;
        }
    } else if (agxw_multi_unified_resources(
            memory, count, irqCount, agxw_profile_is_single_asc(profile),
            profile->uat.oas, AgxwUnifiedRamOverlap, ram,
            &inventory, &local_pool, &has_local_pool) != 0) {
        status = STATUS_DEVICE_CONFIGURATION_ERROR; goto Done;
    }
    /* Establish which backend owns the normalized snapshot. No MMIO, arm
     * consumption, POST acquisition, firmware boot or adapter publication.
     * The future start transaction must reuse this snapshot, never re-query. */
    status = AppleDisplayLibrarySetDirectResourceInventory(&Adapter->Display,
                         inventory.display, ASI_DIRECT_RESOURCE_COUNT);
    if (NT_SUCCESS(status)) {
        Adapter->J813UnifiedResources = inventory;
        Adapter->J804ExtraResources = j804_extra;
        Adapter->UnifiedProfileId = profileId;
        Adapter->IsJ516cUnified = isJ516c;
        Adapter->IsJ313Unified = isJ313;
        Adapter->IsJ804Unified = isJ804;
        Adapter->J813LocalPool = local_pool;
        Adapter->J813HasLocalPool = has_local_pool;
        Adapter->J813InterruptCount = irqCount;
        Adapter->J813InterruptLevel[0] = irqLevels[0];
        Adapter->J813InterruptLevel[1] = irqLevels[1];
        Adapter->J813InterruptVector[0] = irqVectors[0];
        Adapter->J813InterruptVector[1] = irqVectors[1];
        {
            ULONG bestMsg = 0u;
            ULONG bestLevel = irqLevels[0];
            for (ULONG i = 1u; i < irqCount && i < AGXW_UNIFIED_MAX_INTERRUPTS; i++) {
                if (irqLevels[i] > bestLevel) {
                    bestLevel = irqLevels[i];
                    bestMsg = i;
                }
            }
            Adapter->J813SyncMessageNumber = bestMsg;
        }
        Adapter->J813SyncProbeIrqlMask = 0u;
        (VOID)InterlockedExchange(&Adapter->J813IsrIrqlMask, 0);
        (VOID)InterlockedExchange(&Adapter->J813SyncProbed, 0);
        KeMemoryBarrier();
        Adapter->J813UnifiedResourcesReady = TRUE;
    }
Done:
    if (ram != NULL) ExFreePool(ram);
    /* Per-blocker admission (primary=1, GPU lease=2, cadence=4), only after
     * the resource shape was admitted. The arms are read, never consumed. */
    RtlZeroMemory(&arms, sizeof(arms));
    RtlZeroMemory(&admission, sizeof(admission));
    if (NT_SUCCESS(status)) {
        ULONG armValue = 0;
        if (AgxwReadDriverKeyDword(Adapter->PhysicalDeviceObject, L"AgxwUnifiedArm", &armValue))
            arms.unified_arm = armValue;
        armValue = 0;
        if (AgxwUnifiedReadParameter(Adapter->PhysicalDeviceObject, L"DcpSessionArm", &armValue))
            arms.dcp_session_arm = armValue;
        admitted = agxw_unified_admit(&arms, &admission) == AGXW_UNIFIED_MODE_FULL_NO_PRODUCER;
        agxw_unified_admission_v2_fill(&admission, status, count, &arms, &recordV2);
    } else {
        agxw_unified_admission_v2_fill(NULL, status, count, &arms, &recordV2);
    }
    record.magic = 0x5533314au; /* J13U */
    record.version = 1;
    record.bytes = sizeof(record);
    /* V1 layout unchanged; `blocked` is the mask after admission: 7 for every
     * refusal (as before), 0 only when the full-no-producer start is admitted. */
    record.blocked = NT_SUCCESS(status) ? admission.blocked_after : 7;
    record.status = status;
    record.resource_count = count;
    record.inventory = inventory;
    if (NT_SUCCESS(IoOpenDeviceRegistryKey(Adapter->PhysicalDeviceObject,
            PLUGPLAY_REGKEY_DRIVER, KEY_WRITE, &key))) {
        RtlInitUnicodeString(&value, L"AgxwUnifiedAdmissionV1");
        (VOID)ZwSetValueKey(key, &value, 0, REG_BINARY, &record, sizeof(record));
        RtlInitUnicodeString(&value, L"AgxwUnifiedAdmissionV2");
        (VOID)ZwSetValueKey(key, &value, 0, REG_BINARY, &recordV2, sizeof(recordV2));
        if (walked_list) {
            RtlInitUnicodeString(&value, L"AgxwResourceWalkV1");
            (VOID)ZwSetValueKey(key, &value, 0, REG_BINARY, &walk, sizeof(walk));
        }
        (VOID)ZwFlushKey(key);
        ZwClose(key);
    }
    if (admitted) {
        /* FP14: no GPU producer for this boot, fixed before the start; the
         * preflight is its only writer (FP8). */
        KeMemoryBarrier();
        Adapter->J813NoGpuProducer = TRUE;
        return STATUS_SUCCESS;
    }
    /* Unarmed, unknown mode or a blocker not admitted: refuse as before. */
    return NT_SUCCESS(status) ? STATUS_NOT_SUPPORTED : status;
}

/* Stage E, section C (FULL-NO-PRODUCER-FAILURES.md FP15-FP17): the
 * no-GPU-producer gate. AgxwG17RenderSubmitLocked calls it first, under
 * DeviceLock, before any job open, hand-off rebind, compute check, write set
 * or publish, so in the state no job, pending entry or G17 fence exists for a
 * refused submit. STATUS_NOT_SUPPORTED is internal: AgxwSubmitCommandVirtual-
 * Inner returns STATUS_INVALID_PARAMETER for every failure, the DDI's only
 * legal rejection; dxgkrnl then puts the device in error and treats the
 * SubmissionFenceId as completed after the earlier packets, and the
 * driver's LastCompletedFence follows it there (AgxwSubmitVirtualAnswer,
 * AgxwCompletionRefuseFence; FAILURE-MODES-178-fence.md). The byte
 * offsets agxw_unified_np_classify reads are asserted in AppleAgxWddmUnifiedRender.c. */
/* Producer S1: the GPU-producer mode predicate. FALSE until step S4 admits
 * mode 2 (AGXW_UNIFIED_MODE_FULL_PRODUCER); every S1 rule gated on it (the
 * never-written completion with retained content, I1.9 (a)) is inert. */
BOOLEAN AgxwUnifiedProducerMode(PAGXW_ADAPTER Adapter)
{
    AGXW_UNUSED(Adapter);
    return FALSE;
}

NTSTATUS AgxwUnifiedNoProducerRefuse(PAGXW_ADAPTER Adapter, const uint8_t *Cmdbuf, uint32_t CmdbufSize,
                                  const struct agxw_submit_private *Private, uint32_t PrivateBytes,
                                  UINT SubmissionFenceId)
{
    uint32_t declares_writes = 0u;
    uint32_t kind;

    /* Fail safe, one condition: no GPU-producer mode exists for the J813
     * unified owner (AgxwIsUnifiedOwner: StartMode FULL, set by
     * AgxwG17BackendStart; J813UnifiedResourcesReady, set by
     * AgxwUnifiedPreflight; the J813 profile), so its every submit is
     * refused whatever J813NoGpuProducer says. That field is only recorded
     * (journal where bit AGXW_UNIFIED_NP_WHERE_STATE_SET); a zeroed FALSE can
     * never open the gate. Every other adapter is unchanged. */
    if (!AgxwIsUnifiedOwner(Adapter))
        return STATUS_SUCCESS;
    /* First-draw experiment (FAILURE-MODES-first-draw-lift.md): under the
     * lift every submit goes on to the split path's own checks. The first one
     * leaves a NO_PRODUCER entry with status 0 and AGXW_UNIFIED_NP_WHERE_LIFTED
     * (same where/detail layout as a refusal); nothing is counted as refused. */
    if (Adapter->J813FirstDrawLift) {
        if (AgxwG17RenderFirstDrawPassFirst(Adapter)) {
            kind = agxw_unified_np_classify(Cmdbuf, CmdbufSize, (const uint8_t *)Private,
                                         PrivateBytes, &declares_writes);
            if (kind >= AGXW_UNIFIED_NP_KINDS)
                kind = AGXW_UNIFIED_NP_OTHER;
            AgxwG17RenderJournal(Adapter, AGXW_G17_DDI_SUBMIT, AGXW_G17_REASON_NO_PRODUCER,
                                 STATUS_SUCCESS,
                                 kind | AGXW_UNIFIED_NP_WHERE_LIFTED |
                                     (declares_writes != 0u ? AGXW_UNIFIED_NP_WHERE_DECLARES_WRITES : 0u) |
                                     (Adapter->J813NoGpuProducer ? AGXW_UNIFIED_NP_WHERE_STATE_SET : 0u),
                                 ((ULONGLONG)CmdbufSize << 32) | SubmissionFenceId);
        }
        return STATUS_SUCCESS;
    }
    kind = agxw_unified_np_classify(Cmdbuf, CmdbufSize, (const uint8_t *)Private, PrivateBytes,
                                 &declares_writes);
    /* Range-checked against the array itself: any kind out of range is "other". */
    if (kind >= sizeof(Adapter->J813NoProducerRefused) / sizeof(Adapter->J813NoProducerRefused[0]))
        kind = AGXW_UNIFIED_NP_OTHER;
    (VOID)InterlockedIncrement(&Adapter->J813NoProducerRefused[kind]);
    if (declares_writes != 0u)
        (VOID)InterlockedIncrement(&Adapter->J813NoProducerRefused[AGXW_UNIFIED_NP_GPU_WRITE]);
    /* status = kind, where = kind | declares-writes flag (agxw_agx3_boot.h) |
     * state-recorded flag (agxw_unified_noprod.h), detail = command bytes << 32 |
     * fence. Counts and sizes only. */
    AgxwG17RenderJournal(Adapter, AGXW_G17_DDI_SUBMIT, AGXW_G17_REASON_NO_PRODUCER, (LONG)kind,
                         kind | (declares_writes != 0u ? AGXW_UNIFIED_NP_WHERE_DECLARES_WRITES : 0u) |
                             (Adapter->J813NoGpuProducer ? AGXW_UNIFIED_NP_WHERE_STATE_SET : 0u),
                         ((ULONGLONG)CmdbufSize << 32) | SubmissionFenceId);
    return STATUS_NOT_SUPPORTED;
}
