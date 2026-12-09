/* SPDX-License-Identifier: MIT */
/*
 * FULL-mode hardware startup:
 *   DxgkCbGetDeviceInformation -> translated _CRS contract
 *   -> prove DRAM carveouts are outside OS-managed memory
 *   -> map all eight apertures and prove every virtual page's physical origin
 *   -> validate the dxgkrnl-owned interrupt resource
 *   -> transactionally acquire GPX/AFR/GFX through apple-pmgr-core
 *   -> release the ASC CPU and publish context-0 UAT roots
 *   -> construct RTKit and perform the firmware initdata/endpoint handoff.
 *
 * HardwareOps preflights every callback before callback zero. The backend is
 * complete at source level and remains reachable only in explicit FULL mode;
 * default disabled/caps-probe starts cannot execute any of these routines.
 */

#include "AppleAgxWddm.h"

#include "agx_carveout.h"

#define AGXW_OS_RANGE_POOL_TAG 'CWGA'
#define AGXW_MAX_OS_PHYSICAL_RANGES 4096u
#define AGXW_ASC_POLL_LIMIT 200000u
#define AGXW_ASC_STALE_DRAIN_LIMIT 4096u
#define AGXW_SGX_START_POKE_OFFSET UINT64_C(0xd14000)
#define AGXW_SGX_START_POKE_VALUE UINT32_C(0x70001)
#define AGXW_SGX_ID_VERSION UINT64_C(0xd04000)
#define AGXW_SGX_ID_COUNTS_1 UINT64_C(0xd04010)
#define AGXW_SGX_ID_COUNTS_2 UINT64_C(0xd04014)
#define AGXW_SGX_CORE_MASKS_G14X UINT64_C(0xe01500)

static const enum ntasi_agx_resource_role AgxwDramRoles[] = {
    NTASI_AGX_RESOURCE_TTBS,
    NTASI_AGX_RESOURCE_PAGETABLES,
    NTASI_AGX_RESOURCE_HANDOFF,
    NTASI_AGX_RESOURCE_HWDATA_A,
    NTASI_AGX_RESOURCE_HWDATA_B,
    NTASI_AGX_RESOURCE_GLOBALS,
};

static const PCSTR AgxwResourceNames[NTASI_AGX_RESOURCE_COUNT] = {
    "asc", "sgx", "uat-ttbs", "uat-pagetables", "uat-handoff",
    "hw-data-a", "hw-data-b", "globals",
};

static int32_t AgxwAcquireResourceContract(void *Context)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)Context;
    DXGK_DEVICE_INFO device_info;
    struct agxw_resource_inventory inventory;
    PCM_PARTIAL_RESOURCE_DESCRIPTOR interrupt_resource = NULL;
    uint32_t display_interrupts[ASI_DISP_DCP_INTERRUPT_COUNT] = { 0 };
    size_t display_interrupt_count = 0;
    PCM_RESOURCE_LIST translated;
    struct ntasi_agx_resource_range backing_pool;
    BOOLEAN backing_pool_present = FALSE;
    struct asi_disp_dcp_resource_inventory probe_display;
    uint32_t ordinal = 0;
    ULONG full_index;
    NTSTATUS status;
    int result;

    if (adapter == NULL || adapter->ResourceContractValid ||
        adapter->DxgkInterfaceSize <
            RTL_SIZEOF_THROUGH_FIELD(
                DXGKRNL_INTERFACE, DxgkCbGetDeviceInformation) ||
        adapter->DxgkInterface.DxgkCbGetDeviceInformation == NULL) {
        return (int32_t)STATUS_INVALID_DEVICE_STATE;
    }

    RtlZeroMemory(&device_info, sizeof(device_info));
    RtlZeroMemory(&backing_pool, sizeof(backing_pool));
    agxw_resource_inventory_init(&inventory);
    status = adapter->DxgkInterface.DxgkCbGetDeviceInformation(
        adapter->DxgkInterface.DeviceHandle, &device_info);
    if (!NT_SUCCESS(status)) {
        return (int32_t)status;
    }
    translated = device_info.TranslatedResourceList;
    if (translated == NULL || translated->Count == 0u) {
        return (int32_t)STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    for (full_index = 0; full_index < translated->Count; full_index++) {
        PCM_PARTIAL_RESOURCE_LIST partial =
            &translated->List[full_index].PartialResourceList;
        ULONG partial_index;

        for (partial_index = 0; partial_index < partial->Count;
             partial_index++) {
            PCM_PARTIAL_RESOURCE_DESCRIPTOR descriptor =
                &partial->PartialDescriptors[partial_index];
            enum agxw_resource_descriptor_kind kind =
                AGXW_RESOURCE_DESCRIPTOR_OTHER;
            uint64_t start = 0;
            uint64_t length = 0;

            if (ordinal == UINT32_MAX) {
                return (int32_t)STATUS_INTEGER_OVERFLOW;
            }
            if (descriptor->Type == CmResourceTypeMemory) {
                if (descriptor->u.Memory.Start.QuadPart < 0) {
                    return (int32_t)STATUS_DEVICE_CONFIGURATION_ERROR;
                }
                kind = AGXW_RESOURCE_DESCRIPTOR_MEMORY;
                start = (uint64_t)descriptor->u.Memory.Start.QuadPart;
                length = descriptor->u.Memory.Length;
                if (inventory.memory_count ==
                    AGXW_RESOURCE_BACKING_POOL_MEMORY_INDEX) {
                    backing_pool.start = start;
                    backing_pool.length = length;
                    backing_pool_present = TRUE;
                }
            } else if (descriptor->Type == CmResourceTypeInterrupt) {
                kind = AGXW_RESOURCE_DESCRIPTOR_INTERRUPT;
                if (interrupt_resource == NULL) {
                    /* First vector is the AGX mailbox doorbell. */
                    interrupt_resource = descriptor;
                } else if (display_interrupt_count <
                           ARRAYSIZE(display_interrupts)) {
                    /* Everything after it is the candidate DCP set. */
                    display_interrupts[display_interrupt_count++] =
                        (uint32_t)descriptor->u.Interrupt.Vector;
                } else {
                    return (int32_t)STATUS_DEVICE_CONFIGURATION_ERROR;
                }
            }
            result = agxw_resource_inventory_add(
                &inventory, kind, ordinal, start, length,
                descriptor->Flags);
            if (result != AGXW_RESOURCES_OK) {
                return (int32_t)STATUS_DEVICE_CONFIGURATION_ERROR;
            }
            ordinal++;
        }
    }

    result = agxw_resource_inventory_finalize(
        &inventory, display_interrupts, display_interrupt_count);
    (VOID)InterlockedExchange(
        &AgxwResourceAcquireInterruptCount, (LONG)inventory.interrupt_count);
    (VOID)InterlockedExchange(
        &AgxwResourceAcquireMemoryCount, (LONG)inventory.memory_count);
    (VOID)InterlockedExchange(
        &AgxwResourceAcquireFinalizeResult, (LONG)result);
    /* A display completion source is an OPTIMISATION. Losing the entire GPU
     * because one vector was not recognised is the wrong trade, and it is the
     * trade this path made: publishing 935 on NTAS0024 took the devnode from
     * working to CM_PROB_FAILED_POST_START.
     *
     * So retry without the display vectors. The driver then runs exactly as it
     * did before the grant existed, on bounded polling, and the forensics
     * below still record what was rejected. Never the reverse: an accepted set
     * is never downgraded, and nothing about the by-value match is relaxed. */
    if (result != AGXW_RESOURCES_OK && display_interrupt_count != 0u) {
        struct agxw_resource_inventory polling = inventory;

        polling.interrupt_count = 1u;
        if (agxw_resource_inventory_finalize(&polling, NULL, 0) ==
            AGXW_RESOURCES_OK) {
            (VOID)InterlockedExchange(
                &AgxwResourceAcquireDisplayDegraded, 1);
            inventory = polling;
            result = AGXW_RESOURCES_OK;
        }
    }
    /* Record what this pass actually saw, always, not only on failure: a grant
     * that changes shape is far easier to read against a known-good sample. */
    (VOID)InterlockedExchange(
        &AgxwResourceAcquireDisplayInterruptCount,
        (LONG)display_interrupt_count);
    (VOID)InterlockedExchange(
        &AgxwResourceAcquireFirstDisplayVector,
        display_interrupt_count != 0u ? (LONG)display_interrupts[0] : -1);
    (VOID)InterlockedExchange(
        &AgxwResourceAcquireDisplayResult,
        (LONG)asi_disp_dcp_resources_validate(
            inventory.display_memory, ASI_DISP_DCP_MEMORY_RESOURCE_COUNT,
            display_interrupt_count != 0u ? display_interrupts : NULL,
            display_interrupt_count, &probe_display));
    if (result != AGXW_RESOURCES_OK || interrupt_resource == NULL ||
        !backing_pool_present ||
        backing_pool.length !=
            AGXW_BACKING_POOL_V1_RESERVATION_SIZE) {
        /* Name the failing site rather than collapsing a dozen refusals into
         * one status a stopped devnode cannot explain. */
        (VOID)InterlockedExchange(
            &AgxwResourceAcquireFailureSite,
            result != AGXW_RESOURCES_OK        ? 1
            : interrupt_resource == NULL       ? 2
            : !backing_pool_present            ? 3
                                               : 4);
        return (int32_t)STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    (VOID)InterlockedExchange(&AgxwResourceAcquireFailureSite, 0);
    for (full_index = 0; full_index < NTASI_AGX_RESOURCE_COUNT;
         full_index++) {
        if (inventory.ranges[full_index].length > MAXSIZE_T) {
            return (int32_t)STATUS_INTEGER_OVERFLOW;
        }
    }

    adapter->DeviceInfo = device_info;
    adapter->ResourceInventory = inventory;
    adapter->BackingPoolResource = backing_pool;
    adapter->InterruptResource = interrupt_resource;
    adapter->ResourceContract = &adapter->ResourceInventory;
    adapter->ResourceContractValid = TRUE;
    return 0;
}

static int32_t AgxwReleaseResourceContract(void *Context)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)Context;

    if (adapter == NULL) {
        return (int32_t)STATUS_INVALID_PARAMETER;
    }
    if (adapter->CarveoutsValidated || adapter->AperturesMapped ||
        adapter->InterruptResourceValid) {
        return (int32_t)STATUS_DEVICE_BUSY;
    }
    adapter->ResourceContract = NULL;
    adapter->ResourceContractValid = FALSE;
    adapter->InterruptResource = NULL;
    RtlZeroMemory(&adapter->ResourceInventory,
                  sizeof(adapter->ResourceInventory));
    RtlZeroMemory(&adapter->DeviceInfo, sizeof(adapter->DeviceInfo));
    return 0;
}

static int32_t AgxwAcquireCarveoutContract(void *Context)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)Context;
    PPHYSICAL_MEMORY_RANGE os_ranges;
    struct ntasi_agx_carveout_range *os_list = NULL;
    SIZE_T os_count = 0;
    ULONG unsafe_count = 0;
    ULONG role_index;
    NTSTATUS status = STATUS_SUCCESS;

    if (adapter == NULL || !adapter->ResourceContractValid ||
        adapter->CarveoutsValidated) {
        return (int32_t)STATUS_INVALID_DEVICE_STATE;
    }
    os_ranges = MmGetPhysicalMemoryRanges();
    if (os_ranges == NULL) {
        return (int32_t)STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    while (os_count < AGXW_MAX_OS_PHYSICAL_RANGES &&
           (os_ranges[os_count].BaseAddress.QuadPart != 0 ||
            os_ranges[os_count].NumberOfBytes.QuadPart != 0)) {
        os_count++;
    }
    if (os_count == 0u || os_count == AGXW_MAX_OS_PHYSICAL_RANGES ||
        os_count > MAXSIZE_T / sizeof(*os_list)) {
        ExFreePool(os_ranges);
        return (int32_t)STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    os_list = (struct ntasi_agx_carveout_range *)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, os_count * sizeof(*os_list),
        AGXW_OS_RANGE_POOL_TAG);
    if (os_list == NULL) {
        ExFreePool(os_ranges);
        return (int32_t)STATUS_INSUFFICIENT_RESOURCES;
    }
    for (SIZE_T index = 0; index < os_count; index++) {
        LONGLONG base = os_ranges[index].BaseAddress.QuadPart;
        LONGLONG length = os_ranges[index].NumberOfBytes.QuadPart;

        if (base < 0 || length <= 0) {
            status = STATUS_DEVICE_CONFIGURATION_ERROR;
            break;
        }
        os_list[index].start = (uint64_t)base;
        os_list[index].length = (uint64_t)length;
    }
    ExFreePool(os_ranges);
    if (!NT_SUCCESS(status)) {
        goto done;
    }

    for (role_index = 0; role_index < ARRAYSIZE(AgxwDramRoles);
         role_index++) {
        enum ntasi_agx_resource_role role = AgxwDramRoles[role_index];
        const struct ntasi_agx_resource_range *range =
            &adapter->ResourceInventory.ranges[role];
        struct ntasi_agx_carveout_range carveout;
        struct ntasi_agx_carveout_conflict conflict;
        enum ntasi_agx_carveout_verdict verdict;
        int result;

        carveout.start = range->start;
        carveout.length = range->length;
        RtlZeroMemory(&conflict, sizeof(conflict));
        result = ntasi_agx_carveout_classify(
            &carveout, os_list, os_count, &verdict, &conflict);
        if (result != NTASI_AGX_CARVEOUT_OK) {
            status = STATUS_DEVICE_CONFIGURATION_ERROR;
            break;
        }
        if (ntasi_agx_carveout_verdict_is_safe(verdict)) {
            continue;
        }
        unsafe_count++;
        DbgPrintEx(
            DPFLTR_IHVVIDEO_ID, DPFLTR_ERROR_LEVEL,
            "AppleAgxWddm: carveout %s [0x%llx +0x%llx] is %s; "
            "conflict [0x%llx +0x%llx]\n",
            AgxwResourceNames[role],
            (unsigned long long)carveout.start,
            (unsigned long long)carveout.length,
            ntasi_agx_carveout_verdict_name(verdict),
            (unsigned long long)conflict.start,
            (unsigned long long)conflict.length);
    }
    if (NT_SUCCESS(status)) {
        const struct ntasi_agx_resource_range *range =
            &adapter->BackingPoolResource;
        struct ntasi_agx_carveout_range carveout;
        struct ntasi_agx_carveout_conflict conflict;
        enum ntasi_agx_carveout_verdict verdict;
        int result;

        carveout.start = range->start;
        carveout.length = range->length;
        RtlZeroMemory(&conflict, sizeof(conflict));
        result = ntasi_agx_carveout_classify(
            &carveout, os_list, os_count, &verdict, &conflict);
        if (result != NTASI_AGX_CARVEOUT_OK) {
            status = STATUS_DEVICE_CONFIGURATION_ERROR;
        } else if (!ntasi_agx_carveout_verdict_is_safe(verdict)) {
            unsafe_count++;
            DbgPrintEx(
                DPFLTR_IHVVIDEO_ID, DPFLTR_ERROR_LEVEL,
                "AppleAgxWddm: carveout gpu-backing-pool "
                "[0x%llx +0x%llx] is %s; conflict "
                "[0x%llx +0x%llx]\n",
                (unsigned long long)carveout.start,
                (unsigned long long)carveout.length,
                ntasi_agx_carveout_verdict_name(verdict),
                (unsigned long long)conflict.start,
                (unsigned long long)conflict.length);
        }
    }
    if (NT_SUCCESS(status) && unsafe_count != 0u) {
        status = STATUS_DEVICE_CONFIGURATION_ERROR;
    }
done:
    RtlZeroMemory(os_list, os_count * sizeof(*os_list));
    ExFreePoolWithTag(os_list, AGXW_OS_RANGE_POOL_TAG);
    if (!NT_SUCCESS(status)) {
        return (int32_t)status;
    }
    status = AgxwAcquireBackingPool(
        adapter, &adapter->BackingPoolResource);
    if (!NT_SUCCESS(status))
        return (int32_t)status;
    adapter->CarveoutsValidated = TRUE;
    return 0;
}

static int32_t AgxwReleaseCarveoutContract(void *Context)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)Context;

    if (adapter == NULL) {
        return (int32_t)STATUS_INVALID_PARAMETER;
    }
    if (adapter->AperturesMapped) {
        return (int32_t)STATUS_DEVICE_BUSY;
    }
    adapter->CarveoutsValidated = FALSE;
    return 0;
}

static ULONG AgxwApertureProtection(uint32_t Role)
{
    switch (Role) {
    case NTASI_AGX_RESOURCE_ASC:
    case NTASI_AGX_RESOURCE_SGX:
        return PAGE_READWRITE | PAGE_NOCACHE;
    case NTASI_AGX_RESOURCE_TTBS:
    case NTASI_AGX_RESOURCE_PAGETABLES:
    case NTASI_AGX_RESOURCE_HANDOFF:
        return PAGE_READWRITE;
    case NTASI_AGX_RESOURCE_HWDATA_A:
    case NTASI_AGX_RESOURCE_HWDATA_B:
    case NTASI_AGX_RESOURCE_GLOBALS:
        return PAGE_READONLY;
    default:
        return 0;
    }
}

static PVOID AgxwMapAperture(
    uint32_t Role,
    const struct ntasi_agx_resource_range *Range)
{
    PHYSICAL_ADDRESS physical;

    if (Range == NULL || AgxwApertureProtection(Role) == 0) {
        return NULL;
    }

    physical.QuadPart = (LONGLONG)Range->start;
    /* Match the proven AppleAgxGpu memory-type contract exactly. ASC/SGX are
     * device registers and remain uncached. The firmware-shared UAT control
     * ranges are normal cacheable memory so ARM64 exclusive atomics used for
     * TTBAT publication are legal. The stamped initdata ranges are read-only.
     * The preceding carveout gate proves Windows has no conflicting alias. */
    return MmMapIoSpaceEx(
        physical, (SIZE_T)Range->length,
        AgxwApertureProtection(Role));
}

static VOID AgxwUnmapApertures(PAGXW_ADAPTER Adapter)
{
    uint32_t role = NTASI_AGX_RESOURCE_COUNT;

    Adapter->UatTtbat = NULL;
    Adapter->UatTtbatLength = 0;
    Adapter->UatHandoff = NULL;
    Adapter->UatHandoffLength = 0;
    Adapter->KernelTtbr1Physical = 0;
    Adapter->HandoffValidated = FALSE;
    while (role != 0u) {
        uint32_t current = role - 1u;

        if (Adapter->ApertureBases[current] != NULL) {
            MmUnmapIoSpace(Adapter->ApertureBases[current],
                           Adapter->ApertureLengths[current]);
        }
        Adapter->ApertureBases[current] = NULL;
        Adapter->ApertureLengths[current] = 0;
        role = current;
    }
    Adapter->AperturesMapped = FALSE;
}

static int AgxwObserveMappedPhysical(
    void *Context,
    uint32_t Role,
    uint64_t Offset,
    uint64_t *OutPhysicalAddress)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)Context;
    PHYSICAL_ADDRESS physical;

    if (adapter == NULL || Role >= NTASI_AGX_RESOURCE_COUNT ||
        adapter->ApertureBases[Role] == NULL ||
        adapter->ApertureLengths[Role] < PAGE_SIZE ||
        Offset > adapter->ApertureLengths[Role] - PAGE_SIZE ||
        OutPhysicalAddress == NULL) {
        return -1;
    }
    physical = MmGetPhysicalAddress(
        (PUCHAR)adapter->ApertureBases[Role] + (SIZE_T)Offset);
    if (physical.QuadPart < 0) {
        return -1;
    }
    *OutPhysicalAddress = (uint64_t)physical.QuadPart;
    return 0;
}

static int32_t AgxwAcquireApertures(void *Context)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)Context;
    struct agxw_provenance_failure failure;
    uint32_t role;
    int result;

    if (adapter == NULL || !adapter->ResourceContractValid ||
        !adapter->CarveoutsValidated || adapter->AperturesMapped) {
        return (int32_t)STATUS_INVALID_DEVICE_STATE;
    }
    for (role = 0; role < NTASI_AGX_RESOURCE_COUNT; role++) {
        const struct ntasi_agx_resource_range *range =
            &adapter->ResourceInventory.ranges[role];

        adapter->ApertureBases[role] = AgxwMapAperture(role, range);
        adapter->ApertureLengths[role] = (SIZE_T)range->length;
        if (adapter->ApertureBases[role] == NULL) {
            AgxwUnmapApertures(adapter);
            return (int32_t)STATUS_INSUFFICIENT_RESOURCES;
        }
    }

    result = agxw_resource_validate_provenance(
        adapter->ResourceInventory.ranges, NTASI_AGX_RESOURCE_COUNT,
        PAGE_SIZE, AgxwObserveMappedPhysical, adapter, &failure);
    if (result != AGXW_RESOURCES_OK) {
        DbgPrintEx(
            DPFLTR_IHVVIDEO_ID, DPFLTR_ERROR_LEVEL,
            "AppleAgxWddm: aperture %s provenance failed at +0x%llx: "
            "expected 0x%llx observed 0x%llx\n",
            failure.role < NTASI_AGX_RESOURCE_COUNT
                ? AgxwResourceNames[failure.role]
                : "unknown",
            (unsigned long long)failure.offset,
            (unsigned long long)failure.expected_physical,
            (unsigned long long)failure.observed_physical);
        AgxwUnmapApertures(adapter);
        return (int32_t)STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    /* Validate the m1n1/Mu handoff while the apertures are mapped but before
     * PMGR can touch hardware. Placeholder, wrong-variant, incoherent, and
     * CRC-corrupt graphs consequently fail as inert starts before ASC release. */
    result = ntasi_agx_initdata_g14x_v13_5_handoff_validate(
        adapter->ApertureBases[NTASI_AGX_RESOURCE_HWDATA_A],
        adapter->ApertureLengths[NTASI_AGX_RESOURCE_HWDATA_A],
        adapter->ApertureBases[NTASI_AGX_RESOURCE_HWDATA_B],
        adapter->ApertureLengths[NTASI_AGX_RESOURCE_HWDATA_B],
        adapter->ApertureBases[NTASI_AGX_RESOURCE_GLOBALS],
        adapter->ApertureLengths[NTASI_AGX_RESOURCE_GLOBALS], NULL);
    if (result != NTASI_AGX_INITDATA_HANDOFF_OK) {
        DbgPrintEx(
            DPFLTR_IHVVIDEO_ID, DPFLTR_ERROR_LEVEL,
            "AppleAgxWddm: preboot G14X/13.5 handoff rejected before "
            "PMGR (rc=%d; -2 placeholder, -4 wrong variant)\n",
            result);
        AgxwUnmapApertures(adapter);
        return (int32_t)STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    adapter->HandoffValidated = TRUE;

    adapter->UatTtbat =
        (volatile struct ntasi_agx_uat_slot_ttbs *)
            adapter->ApertureBases[NTASI_AGX_RESOURCE_TTBS];
    adapter->UatTtbatLength =
        adapter->ApertureLengths[NTASI_AGX_RESOURCE_TTBS];
    adapter->UatHandoff =
        (volatile struct ntasi_agx_uat_handoff *)
            adapter->ApertureBases[NTASI_AGX_RESOURCE_HANDOFF];
    adapter->UatHandoffLength =
        adapter->ApertureLengths[NTASI_AGX_RESOURCE_HANDOFF];
    adapter->KernelTtbr1Physical =
        adapter->ResourceInventory.ranges[
            NTASI_AGX_RESOURCE_PAGETABLES].start;
    adapter->AperturesMapped = TRUE;
    return 0;
}

static int32_t AgxwReleaseApertures(void *Context)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)Context;

    if (adapter == NULL) {
        return (int32_t)STATUS_INVALID_PARAMETER;
    }
    if (adapter->AscCpuStarted || adapter->RtkitInitialized ||
        adapter->Context0State.root_allocated != 0u ||
        adapter->Context0State.published != 0u ||
        adapter->UserUat.live_count != 0u ||
        adapter->UserUat.kernel_root_configured != 0u) {
        return (int32_t)STATUS_DEVICE_BUSY;
    }
    AgxwUnmapApertures(adapter);
    return 0;
}

static int32_t AgxwAcquireInterruptResource(void *Context)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)Context;

    if (adapter == NULL || !adapter->ResourceContractValid ||
        adapter->InterruptResource == NULL ||
        adapter->InterruptResource->Type != CmResourceTypeInterrupt ||
        adapter->InterruptResourceValid ||
        adapter->DxgkInterfaceSize < RTL_SIZEOF_THROUGH_FIELD(
            DXGKRNL_INTERFACE, DxgkCbNotifyDpc) ||
        adapter->DxgkInterface.DxgkCbSynchronizeExecution == NULL ||
        adapter->DxgkInterface.DxgkCbQueueDpc == NULL ||
        adapter->DxgkInterface.DxgkCbNotifyDpc == NULL) {
        return (int32_t)STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    /* dxgkrnl owns connection for a display miniport and invokes the ISR/DPC
     * registered in DRIVER_INITIALIZATION_DATA. There is no WDF interrupt
     * object to create here; this stage proves the translated descriptor. */
    adapter->InterruptResourceValid = TRUE;
    return 0;
}

static int32_t AgxwReleaseInterruptResource(void *Context)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)Context;

    if (adapter == NULL) {
        return (int32_t)STATUS_INVALID_PARAMETER;
    }
    adapter->InterruptResourceValid = FALSE;
    return 0;
}

static volatile ULONG *AgxwPmgrRegister(
    PAGXW_ADAPTER Adapter,
    enum apple_pmgr_gpu_domain Domain)
{
    uint64_t domain_offset;
    uint64_t register_offset;

    switch (Domain) {
    case APPLE_PMGR_GPU_GPX:
        domain_offset = NTASI_AGX_T6020_PMGR_GPX_PS_OFFSET;
        break;
    case APPLE_PMGR_GPU_AFR:
        domain_offset = NTASI_AGX_T6020_PMGR_AFR_PS_OFFSET;
        break;
    case APPLE_PMGR_GPU_GFX:
        domain_offset = NTASI_AGX_T6020_PMGR_GFX_PS_OFFSET;
        break;
    default:
        return NULL;
    }

    register_offset = NTASI_AGX_T6020_PMGR_OFFSET + domain_offset;
    if (Adapter == NULL || !Adapter->AperturesMapped ||
        Adapter->ApertureBases[NTASI_AGX_RESOURCE_SGX] == NULL ||
        register_offset > MAXSIZE_T ||
        Adapter->ApertureLengths[NTASI_AGX_RESOURCE_SGX] < sizeof(ULONG) ||
        (SIZE_T)register_offset >
            Adapter->ApertureLengths[NTASI_AGX_RESOURCE_SGX] -
                sizeof(ULONG)) {
        return NULL;
    }
    return (volatile ULONG *)(
        (PUCHAR)Adapter->ApertureBases[NTASI_AGX_RESOURCE_SGX] +
        (SIZE_T)register_offset);
}

static int AgxwPmgrRead(void *Context,
                        enum apple_pmgr_gpu_domain Domain,
                        uint32_t *Value)
{
    volatile ULONG *reg;

    if (Value == NULL) {
        return -1;
    }
    reg = AgxwPmgrRegister((PAGXW_ADAPTER)Context, Domain);
    if (reg == NULL) {
        return -1;
    }
    *Value = READ_REGISTER_ULONG(reg);
    return 0;
}

static int AgxwPmgrWrite(void *Context,
                         enum apple_pmgr_gpu_domain Domain,
                         uint32_t Value)
{
    volatile ULONG *reg =
        AgxwPmgrRegister((PAGXW_ADAPTER)Context, Domain);

    if (reg == NULL) {
        return -1;
    }
    WRITE_REGISTER_ULONG(reg, Value);
    return 0;
}

static void AgxwPmgrStall(void *Context, uint32_t Usec)
{
    AGXW_UNUSED(Context);
    KeStallExecutionProcessor(Usec);
}

static void AgxwPmgrInitializeIo(PAGXW_ADAPTER Adapter,
                                 struct apple_pmgr_gpu_io *Io)
{
    RtlZeroMemory(Io, sizeof(*Io));
    Io->opaque = Adapter;
    Io->read = AgxwPmgrRead;
    Io->write = AgxwPmgrWrite;
    Io->stall_us = AgxwPmgrStall;
}

static int32_t AgxwPmgrStatus(int Result)
{
    switch (Result) {
    case APPLE_PMGR_TRANSITION_OK:
        return 0;
    case APPLE_PMGR_TRANSITION_BLOCKED:
        return (int32_t)STATUS_DEVICE_NOT_READY;
    case APPLE_PMGR_TRANSITION_TIMEOUT:
        return (int32_t)STATUS_IO_TIMEOUT;
    case APPLE_PMGR_TRANSITION_IO:
        return (int32_t)STATUS_IO_DEVICE_ERROR;
    case APPLE_PMGR_TRANSITION_RECOVERY_REQUIRED:
        return (int32_t)STATUS_DEVICE_HARDWARE_ERROR;
    default:
        return (int32_t)STATUS_INVALID_DEVICE_STATE;
    }
}

static volatile ULONG *AgxwSgxRegister(PAGXW_ADAPTER Adapter,
                                       uint64_t Offset)
{
    if (Adapter == NULL ||
        Adapter->ApertureBases[NTASI_AGX_RESOURCE_SGX] == NULL ||
        Offset > MAXSIZE_T ||
        Adapter->ApertureLengths[NTASI_AGX_RESOURCE_SGX] < sizeof(ULONG) ||
        (SIZE_T)Offset >
            Adapter->ApertureLengths[NTASI_AGX_RESOURCE_SGX] -
                sizeof(ULONG)) {
        return NULL;
    }
    return (volatile ULONG *)(
        (PUCHAR)Adapter->ApertureBases[NTASI_AGX_RESOURCE_SGX] +
        (SIZE_T)Offset);
}

/* Read the same powered T6020 identity registers and run the same portable
 * decoder as AppleAgxGpu.  The board maximum is the exact J414s _DSD value
 * emitted by Mu; this miniport binds only that board/HID today. */
static int32_t AgxwMeasureGpuParams(PAGXW_ADAPTER Adapter)
{
    struct agxkmd_t6020_id_registers registers;
    volatile ULONG *reg;
    uint32_t index;
    int result;

    if (Adapter == NULL || !Adapter->GpuPower.active) {
        return (int32_t)STATUS_DEVICE_NOT_READY;
    }
    RtlZeroMemory(&registers, sizeof(registers));
    RtlZeroMemory(&Adapter->MeasuredParams,
                  sizeof(Adapter->MeasuredParams));
    Adapter->MeasuredParamsValid = FALSE;

    reg = AgxwSgxRegister(Adapter, AGXW_SGX_ID_VERSION);
    if (reg == NULL) {
        return (int32_t)STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    registers.id_version = READ_REGISTER_ULONG(reg);
    reg = AgxwSgxRegister(Adapter, AGXW_SGX_ID_COUNTS_1);
    if (reg == NULL) {
        return (int32_t)STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    registers.id_counts_1 = READ_REGISTER_ULONG(reg);
    reg = AgxwSgxRegister(Adapter, AGXW_SGX_ID_COUNTS_2);
    if (reg == NULL) {
        return (int32_t)STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    registers.id_counts_2 = READ_REGISTER_ULONG(reg);
    for (index = 0; index < ARRAYSIZE(registers.core_masks_g14x); index++) {
        reg = AgxwSgxRegister(
            Adapter,
            AGXW_SGX_CORE_MASKS_G14X +
                (uint64_t)index * sizeof(uint32_t));
        if (reg == NULL) {
            return (int32_t)STATUS_DEVICE_CONFIGURATION_ERROR;
        }
        registers.core_masks_g14x[index] = READ_REGISTER_ULONG(reg);
    }

    result = agxkmd_t6020_params_measured(
        &registers, AGXW_J414S_MAX_FREQUENCY_KHZ, false,
        &Adapter->MeasuredParams);
    if (result != AGXKMD_T6020_ID_OK) {
        RtlZeroMemory(&Adapter->MeasuredParams,
                      sizeof(Adapter->MeasuredParams));
        return (int32_t)STATUS_DEVICE_HARDWARE_ERROR;
    }
    KeMemoryBarrier();
    Adapter->MeasuredParamsValid = TRUE;
    return 0;
}

/* Defined below; the restart quiesce in AgxwAcquirePowerDomains needs the ASC
 * aperture accessor and ops before the ASC stage's own definitions. */
static PUCHAR AgxwAscAddress(PAGXW_ADAPTER Adapter, uint64_t Offset,
                             SIZE_T Width);
static const struct ntasi_asc_ops AgxwAscOps;

volatile LONG AgxwPowerGateRefuseMask = 0;
volatile LONG AgxwRestartAdoptedCount = 0;
volatile LONG AgxwRestartAdoptDownStatus = 0;
volatile LONG AgxwRestartRecoveryCleared = 0;
volatile LONG AgxwResourceAcquireFailureSite = -1;
volatile LONG AgxwResourceAcquireInterruptCount = -1;
volatile LONG AgxwResourceAcquireDisplayInterruptCount = -1;
volatile LONG AgxwResourceAcquireFirstDisplayVector = -1;
volatile LONG AgxwResourceAcquireFinalizeResult = -1;
volatile LONG AgxwResourceAcquireMemoryCount = -1;
volatile LONG AgxwResourceAcquireDisplayResult = -1;
volatile LONG AgxwResourceAcquireDisplayDegraded = 0;
volatile LONG AgxwRestartAscInherited = 0;
volatile LONG AgxwRestartAscStopStatus = 0;
volatile LONG AgxwRestartEscalatedCount = 0;
volatile LONG AgxwRestartDriveAfrStatus = 0;
volatile LONG AgxwRestartDriveAfrObserved = 0;
volatile LONG AgxwRestartDriveGfxStatus = 0;
volatile LONG AgxwRestartDriveGfxObserved = 0;
volatile LONG AgxwRestartGfxDownStatus = 0;
volatile LONG AgxwRestartGfxDownObserved = 0;
volatile LONG AgxwRestartGfxCycleStatus = 0;
volatile LONG AgxwRestartGfxCycleObserved = 0;
volatile LONG AgxwPowerAcquireCount = 0;
volatile LONG AgxwFirstAcquireAfr = 0;
volatile LONG AgxwFirstAcquireGfx = 0;
volatile LONG AgxwLastUatResult = 0;
volatile LONG AgxwFirmwareStartFlags = 0;
volatile LONG AgxwFirmwareStartResult = 0;
volatile LONG AgxwFirmwarePlatformStatus = 0;
volatile LONG AgxwStartIsRestart = 0;
volatile LONG AgxwRestartKernelRootCleared = 0;
volatile LONG AgxwPowerAutoSkipped = 0;
volatile LONG AgxwLiveRestartRefusedCount = 0;

static int32_t AgxwAcquirePowerDomains(void *Context)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)Context;
    struct apple_pmgr_gpu_io io;
    int result;
    bool adopted;
    BOOLEAN restart;

    /* recovery_required means "a previous transition could not restore a
     * register it changed".  It is sticky and it survives Stop/Start, because
     * a PnP disable/enable does not necessarily rebuild this adapter object --
     * so one failed attempt made every later acquire refuse at the gate below
     * with STATUS_INVALID_DEVICE_STATE, before power_up was even called
     * (measured: failed_stage=4 POWER_DOMAINS, backend 0xC0000184, pmgr trace
     * all zero because it never ran).
     *
     * A full power cycle IS the recovery that flag is asking for: the adopt +
     * power_down + power_up sequence below reads the domains' real state out
     * of the PS registers and drives them, so nothing here depends on the
     * stale software belief.  Clear it and let the cycle run; if the hardware
     * really is wedged the adopt/read path fails honestly on its own. */
    if (adapter != NULL && adapter->GpuPower.recovery_required) {
        RtlZeroMemory(&adapter->GpuPower, sizeof(adapter->GpuPower));
        (VOID)InterlockedIncrement(&AgxwRestartRecoveryCleared);
    }

    /* One combined refusal told us only "INVALID_DEVICE_STATE", which on a
     * restart is the whole question: fourteen different leftovers from the
     * previous instance produce the identical status.  Latch which ones. */
    {
        ULONG mask = 0u;

        if (adapter == NULL) {
            mask |= 1u << 0;
        } else {
            if (!adapter->AperturesMapped)            mask |= 1u << 1;
            if (!adapter->HandoffValidated)           mask |= 1u << 2;
            if (!adapter->InterruptResourceValid)     mask |= 1u << 3;
            if (adapter->PowerDomainsAcquired)        mask |= 1u << 4;
            if (adapter->GpuPower.active)             mask |= 1u << 5;
            if (adapter->GpuPower.recovery_required)  mask |= 1u << 6;
            if (adapter->FirmwareBooted)              mask |= 1u << 7;
            if (adapter->AscCpuStarted)               mask |= 1u << 8;
            if (adapter->RtkitInitialized)            mask |= 1u << 9;
            if (adapter->Context0State.root_allocated != 0u)      mask |= 1u << 10;
            if (adapter->UserUat.live_count != 0u)                mask |= 1u << 11;
            if (adapter->UserUat.kernel_root_configured != 0u)    mask |= 1u << 12;
            if (AgxwPmgrRegister(adapter, APPLE_PMGR_GPU_GPX) == NULL) mask |= 1u << 13;
            if (AgxwPmgrRegister(adapter, APPLE_PMGR_GPU_AFR) == NULL) mask |= 1u << 14;
            if (AgxwPmgrRegister(adapter, APPLE_PMGR_GPU_GFX) == NULL) mask |= 1u << 15;
        }
        (VOID)InterlockedExchange(&AgxwPowerGateRefuseMask, (LONG)mask);
        if (mask != 0u) {
            return (int32_t)STATUS_INVALID_DEVICE_STATE;
        }
    }

    RtlZeroMemory(&adapter->GpuPowerTrace,
                  sizeof(adapter->GpuPowerTrace));
    AgxwPmgrInitializeIo(adapter, &io);

    /* Is this a restart, or the first acquire since the image loaded?
     *
     * "Are the domains already ACTIVE?" is NOT the test.  m1n1 hands the GPU
     * off powered, so a cold boot sees ACTIVE too -- and reconciling there
     * power-cycles a perfectly good GPU into the state this whole path exists
     * to avoid (measured: AgxwRestartAdopted=1 on a cold boot, which then
     * failed POWER_DOMAINS).  A PnP stop/start unloads and reloads the image,
     * so the durable answer is a volatile registry marker that outlives the
     * image and dies at reboot; the in-load counter still catches repeated
     * attempts inside one start, where the reconcile is also wanted. */
    restart = AgxwClaimUptimeStartMarker() ||
              InterlockedIncrement(&AgxwPowerAcquireCount) > 1;
    /* Later stages need the same answer, and by then the marker always
     * reports "already started" -- this start created it. */
    (VOID)InterlockedExchange(&AgxwStartIsRestart, restart ? 1 : 0);
    if (!restart) {
        uint32_t snapshot = 0u;

        if (io.read(io.opaque, APPLE_PMGR_GPU_AFR, &snapshot) == 0)
            (VOID)InterlockedExchange(&AgxwFirstAcquireAfr, (LONG)snapshot);
        if (io.read(io.opaque, APPLE_PMGR_GPU_GFX, &snapshot) == 0)
            (VOID)InterlockedExchange(&AgxwFirstAcquireGfx, (LONG)snapshot);
    }

    /* A PnP restart arrives here with a FRESH adapter object but domains that
     * the previous instance left ACTIVE, and power_up() cannot survive that:
     * it runs its activate sequence against already-active domains and ends in
     * a rollback it cannot complete (measured trace step 14 ROLLBACK, rc -6
     * RECOVERY_REQUIRED -> CM_PROB_FAILED_POST_START on every disable/enable,
     * while the display half restarts perfectly).
     *
     * Adopt the live domains, then power-cycle them.  The AGX firmware boots
     * once per power cycle -- ASC out of reset, RTKit HELLO, initdata publish
     * -- so a restart must gate GFX and bring it back rather than reuse a
     * firmware that never saw reset.  This is the same sequence a cold boot
     * performs, which is the one sequence known to work on this hardware. */
    /* Halt a coprocessor the previous instance left running BEFORE touching
     * the domains.  power_down() gates GFX first, and GFX does not gate out
     * from under a live ASC executing firmware -- so without this the gate
     * times out, its rollback runs, and the restart dies in POWER_DOMAINS.
     * The apertures needed for this are stage 2 state, already acquired here;
     * the transport is a local probe so no adapter ASC state is implied. */
    if (restart) {
        struct ntasi_asc_transport probe;

        RtlZeroMemory(&probe, sizeof(probe));
        if (AgxwAscAddress(adapter, NTASI_ASC_CPU_STATUS,
                           sizeof(ULONG)) != NULL &&
            ntasi_asc_init_variant(&probe, &AgxwAscOps, &ntasi_asc_hw_v4,
                                   adapter, AGXW_ASC_POLL_LIMIT) ==
                NTASI_ASC_OK &&
            ntasi_asc_cpu_running(&probe)) {
            (VOID)InterlockedIncrement(&AgxwRestartAscInherited);
            (VOID)InterlockedExchange(
                &AgxwRestartAscStopStatus,
                (LONG)ntasi_asc_cpu_stop_bounded(&probe,
                                                 AGXW_ASC_RESET_SETTLE_POLLS));
        }
    }

    adopted = FALSE;
    result = restart ? apple_pmgr_gpu_power_adopt_active(&io,
                                                         &adapter->GpuPower,
                                                         &adopted)
                     : APPLE_PMGR_TRANSITION_OK;
    if (result != APPLE_PMGR_TRANSITION_OK) {
        /* A read failure here is a real hardware problem, not the restart
         * shape; report it rather than proceeding into power_up blind. */
        return AgxwPmgrStatus(result);
    }
    if (adopted) {
        (VOID)InterlockedIncrement(&AgxwRestartAdoptedCount);
        result = apple_pmgr_gpu_power_down(&io, &adapter->GpuPower);
        if (result != APPLE_PMGR_TRANSITION_OK) {
            (VOID)InterlockedExchange(
                &AgxwRestartAdoptDownStatus, (LONG)result);
            adapter->Pmgr = &adapter->GpuPower;
            adapter->PowerDomainsAcquired = TRUE;
            return AGXW_HW_BACKEND_ACQUIRE_RETAINED;
        }
        (VOID)InterlockedExchange(
            &AgxwRestartAdoptDownStatus, (LONG)APPLE_PMGR_TRANSITION_OK);
    }

    result = apple_pmgr_gpu_power_up_traced(
        &io, &adapter->GpuPower, &adapter->GpuPowerTrace);

    /* Restart escalation.  A domain the AGX firmware left under auto-PM does
     * not come back inside the Linux-parity 100us budget, so the activate
     * times out and takes its own rollback down with it.  Give the domains a
     * far larger budget once, then retry the parity path -- which now finds
     * them ACTIVE and simply agrees.  Cold boot never reaches this code. */
    if (restart && (result == APPLE_PMGR_TRANSITION_RECOVERY_REQUIRED ||
                    result == APPLE_PMGR_TRANSITION_TIMEOUT)) {
        uint32_t observed = 0u;
        int afr_rc;
        int gfx_rc;

        RtlZeroMemory(&adapter->GpuPower, sizeof(adapter->GpuPower));
        afr_rc = apple_pmgr_gpu_drive_bounded(
            &io, APPLE_PMGR_GPU_AFR, APPLE_PMGR_PS_ACTIVE,
            AGXW_PMGR_ESCALATED_DRIVE_US, AGXW_PMGR_ESCALATED_INTERVAL_US,
            &observed);
        (VOID)InterlockedExchange(&AgxwRestartDriveAfrStatus, (LONG)afr_rc);
        (VOID)InterlockedExchange(&AgxwRestartDriveAfrObserved, (LONG)observed);
        gfx_rc = apple_pmgr_gpu_drive_bounded(
            &io, APPLE_PMGR_GPU_GFX, APPLE_PMGR_PS_ACTIVE,
            AGXW_PMGR_ESCALATED_DRIVE_US, AGXW_PMGR_ESCALATED_INTERVAL_US,
            &observed);
        (VOID)InterlockedExchange(&AgxwRestartDriveGfxStatus, (LONG)gfx_rc);
        (VOID)InterlockedExchange(&AgxwRestartDriveGfxObserved, (LONG)observed);

        /* GFX will not come UP: the firmware left it under auto-PM at
         * target=ACTIVE/actual=CLKGATE with BUSY asserted (measured
         * 0x0f00084f, unchanged across 40ms), because completing an un-gate
         * handshake needs the coprocessor that this restart has halted.
         *
         * Going DOWN needs no such handshake.  Power-gate the domain, which
         * resets its state machine, and bring it back from PWRGATE -- the
         * same edge a cold boot takes, and the only one the hardware will
         * follow with no firmware running. */
        if (gfx_rc != APPLE_PMGR_TRANSITION_OK) {
            int down_rc = apple_pmgr_gpu_drive_bounded(
                &io, APPLE_PMGR_GPU_GFX, APPLE_PMGR_PS_PWRGATE,
                AGXW_PMGR_ESCALATED_DRIVE_US, AGXW_PMGR_ESCALATED_INTERVAL_US,
                &observed);

            (VOID)InterlockedExchange(&AgxwRestartGfxDownStatus, (LONG)down_rc);
            (VOID)InterlockedExchange(&AgxwRestartGfxDownObserved,
                                      (LONG)observed);
            if (down_rc == APPLE_PMGR_TRANSITION_OK) {
                gfx_rc = apple_pmgr_gpu_drive_bounded(
                    &io, APPLE_PMGR_GPU_GFX, APPLE_PMGR_PS_ACTIVE,
                    AGXW_PMGR_ESCALATED_DRIVE_US,
                    AGXW_PMGR_ESCALATED_INTERVAL_US, &observed);
                (VOID)InterlockedExchange(&AgxwRestartGfxCycleStatus,
                                          (LONG)gfx_rc);
                (VOID)InterlockedExchange(&AgxwRestartGfxCycleObserved,
                                          (LONG)observed);
            }
        }
        (VOID)InterlockedIncrement(&AgxwRestartEscalatedCount);
        result = apple_pmgr_gpu_power_up_traced(
            &io, &adapter->GpuPower, &adapter->GpuPowerTrace);
    }

    if (result == APPLE_PMGR_TRANSITION_RECOVERY_REQUIRED) {
        /* The core could not restore a register it changed. Tell the hardware
         * orchestrator this failed stage still owns state; its release will
         * fail closed and preserve all mapped prerequisites for diagnosis. */
        adapter->Pmgr = &adapter->GpuPower;
        adapter->PowerDomainsAcquired = TRUE;
        return AGXW_HW_BACKEND_ACQUIRE_RETAINED;
    }
    if (result != APPLE_PMGR_TRANSITION_OK) {
        return AgxwPmgrStatus(result);
    }

    /* GET_PARAMS must never expose the architecture-only provisional record:
     * Honeykrisp classifies zero clusters as AGX_CHIP_UNKNOWN and silently
     * omits the physical device.  Treat a failed fuse/topology read as a real
     * hardware-start failure and roll the power transaction back locally. */
    {
        int32_t measure_status = AgxwMeasureGpuParams(adapter);

        if (measure_status != 0) {
            result = apple_pmgr_gpu_power_down(&io, &adapter->GpuPower);
            if (result != APPLE_PMGR_TRANSITION_OK) {
                adapter->Pmgr = &adapter->GpuPower;
                adapter->PowerDomainsAcquired = TRUE;
                return AGXW_HW_BACKEND_ACQUIRE_RETAINED;
            }
            return measure_status;
        }
    }

    adapter->Pmgr = &adapter->GpuPower;
    adapter->PowerDomainsAcquired = TRUE;
    return 0;
}

static int32_t AgxwReleasePowerDomains(void *Context)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)Context;
    struct apple_pmgr_gpu_io io;
    int result;

    if (adapter == NULL) {
        return (int32_t)STATUS_INVALID_PARAMETER;
    }
    if (!adapter->PowerDomainsAcquired) {
        return adapter->GpuPower.active ||
                       adapter->GpuPower.recovery_required
                   ? (int32_t)STATUS_INVALID_DEVICE_STATE
                   : 0;
    }
    if (adapter->FirmwareBooted || adapter->AscCpuStarted ||
        adapter->RtkitInitialized ||
        adapter->Context0State.root_allocated != 0u ||
        adapter->UserUat.live_count != 0u ||
        adapter->UserUat.kernel_root_configured != 0u) {
        return (int32_t)STATUS_DEVICE_BUSY;
    }
    if (adapter->GpuPower.recovery_required) {
        return (int32_t)STATUS_DEVICE_HARDWARE_ERROR;
    }

    AgxwPmgrInitializeIo(adapter, &io);
    result = apple_pmgr_gpu_power_down(&io, &adapter->GpuPower);
    if (result != APPLE_PMGR_TRANSITION_OK) {
        return AgxwPmgrStatus(result);
    }
    adapter->PowerDomainsAcquired = FALSE;
    adapter->Pmgr = NULL;
    return 0;
}

_Use_decl_annotations_
int32_t AgxwEnablePowerAuto(void *Context)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)Context;
    struct apple_pmgr_gpu_io io;

    if (adapter == NULL || !adapter->PowerDomainsAcquired ||
        !adapter->GpuPower.active || adapter->GpuPower.recovery_required) {
        return (int32_t)STATUS_INVALID_DEVICE_STATE;
    }
    /* A retained ASC-only restart deliberately leaves the already committed
     * GFX/AFR transaction untouched.  The portable firmware transaction still
     * calls this stage, so treat that exact proven state as idempotent. */
    if (adapter->GpuPower.committed && adapter->GpuPower.auto_enabled)
        return 0;
    if (adapter->GpuPower.committed || adapter->GpuPower.auto_enabled)
        return (int32_t)STATUS_INVALID_DEVICE_STATE;

    /*
     * PMGR auto-PM on the GPU domains, made optional.
     *
     * This sets APPLE_PMGR_AUTO_ENABLE on AFR/GFX, which lets the hardware
     * clock/power-gate the GPU by itself once it goes idle.  That bit is
     * exactly what a wedged GFX domain was measured holding (0x1f00084f:
     * target ACTIVE, actual CLKGATE, AUTO_ENABLE set) after a restart, and the
     * timing of this machine's failure matches an idle transition rather than
     * any workload: in FULL start mode it bugchecks about eighty seconds after
     * the GPU comes up, with or without a compositor, with or without GPU
     * work, while a CAPS_PROBE start (which never reaches this stage) and a
     * stopped devnode both run indefinitely.
     *
     * MEASURED, AND IT IS NOT THE CAUSE: with the bit withheld the machine
     * still died, sooner rather than later (2026-08-17).  So auto-PM stays ON
     * by default, exactly as before, and this knob exists only to re-run the
     * experiment: AgxwPowerAuto=0 in the devnode's driver key withholds the
     * hardware bit, absent or 1 programs it.  The software flag is set either
     * way when withheld, because later stages -- the power commit and the
     * retained ASC restart -- require this transaction to have reached the
     * auto-enabled state; only the hardware bit is withheld.
     */
    {
        ULONG enable = 1;

        if (!AgxwReadDriverKeyDword(adapter->PhysicalDeviceObject,
                                    L"AgxwPowerAuto", &enable))
            enable = 1;
        if (enable == 0u) {
            adapter->GpuPower.auto_enabled = true;
            (VOID)InterlockedIncrement(&AgxwPowerAutoSkipped);
            return 0;
        }
    }
    AgxwPmgrInitializeIo(adapter, &io);
    return AgxwPmgrStatus(
        apple_pmgr_gpu_enable_auto(&io, &adapter->GpuPower));
}

_Use_decl_annotations_
int32_t AgxwCommitPower(void *Context)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)Context;

    if (adapter == NULL || !adapter->PowerDomainsAcquired ||
        !adapter->GpuPower.active || adapter->GpuPower.recovery_required) {
        return (int32_t)STATUS_INVALID_DEVICE_STATE;
    }
    /* Matching idempotence for a non-destructive retained firmware epoch. */
    if (adapter->GpuPower.committed && adapter->GpuPower.auto_enabled)
        return 0;
    return AgxwPmgrStatus(
        apple_pmgr_gpu_power_commit(&adapter->GpuPower));
}

static PUCHAR AgxwAscAddress(PAGXW_ADAPTER Adapter,
                             uint64_t Offset,
                             SIZE_T Width)
{
    SIZE_T length;

    if (Adapter == NULL || !Adapter->AperturesMapped || Width == 0u ||
        Adapter->ApertureBases[NTASI_AGX_RESOURCE_ASC] == NULL ||
        Offset > MAXSIZE_T) {
        return NULL;
    }
    length = Adapter->ApertureLengths[NTASI_AGX_RESOURCE_ASC];
    if ((SIZE_T)Offset > length || Width > length - (SIZE_T)Offset) {
        return NULL;
    }
    return (PUCHAR)Adapter->ApertureBases[NTASI_AGX_RESOURCE_ASC] +
           (SIZE_T)Offset;
}

static PUCHAR AgxwAscMailboxAddress(PAGXW_ADAPTER Adapter,
                                    uint32_t Offset,
                                    SIZE_T Width)
{
    uint64_t absolute = NTASI_AGX_T6020_MAILBOX_OFFSET + (uint64_t)Offset;

    if (absolute < NTASI_AGX_T6020_MAILBOX_OFFSET) {
        return NULL;
    }
    return AgxwAscAddress(Adapter, absolute, Width);
}

static uint32_t AgxwAscCpuRead32(void *Context, uint32_t Offset)
{
    volatile ULONG *reg = (volatile ULONG *)AgxwAscAddress(
        (PAGXW_ADAPTER)Context, (uint64_t)Offset, sizeof(ULONG));

    return reg != NULL ? READ_REGISTER_ULONG(reg) : 0u;
}

static void AgxwAscCpuWrite32(void *Context, uint32_t Offset, uint32_t Value)
{
    volatile ULONG *reg = (volatile ULONG *)AgxwAscAddress(
        (PAGXW_ADAPTER)Context, (uint64_t)Offset, sizeof(ULONG));

    if (reg != NULL) {
        WRITE_REGISTER_ULONG(reg, Value);
    }
}

static BOOLEAN AgxwMailboxSynchronizedReceive(PVOID Context);

static uint32_t AgxwAscMailboxRead32(void *Context, uint32_t Offset)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)Context;
    volatile ULONG *reg;

    if (adapter != NULL && Offset == ntasi_asc_hw_v4.i2a_control) {
        BOOLEAN received = FALSE;
        NTSTATUS status;

        if (adapter->MailboxReplayActive) {
            if (!adapter->MailboxReplayConsumed) {
                return 0u;
            }
            adapter->MailboxReplayActive = FALSE;
            adapter->MailboxReplayConsumed = FALSE;
        }
        if (AgxwMailboxRingPop(adapter,
                               &adapter->MailboxReplayMessage)) {
            adapter->MailboxReplayActive = TRUE;
            return 0u;
        }
        /* Never race a PASSIVE RTKit poll against the level-triggered ISR's
         * RECV0/RECV1 pair. dxgkrnl raises this callback to the interrupt's
         * synchronization IRQL and excludes our ISR while it snapshots one
         * complete FIFO entry into the replay slot. */
        if (adapter->DxgkInterfaceSize >= RTL_SIZEOF_THROUGH_FIELD(
                DXGKRNL_INTERFACE, DxgkCbSynchronizeExecution) &&
            adapter->DxgkInterface.DxgkCbSynchronizeExecution != NULL) {
            status = AgxwSynchronizeDxgkInterrupt(
                adapter, AgxwMailboxSynchronizedReceive, adapter, 0u,
                &received);
            if (InterlockedCompareExchange(
                    &adapter->MailboxBootPolling, 0, 0) != 0) {
                adapter->FirmwareBootTrace.sync_calls++;
                adapter->FirmwareBootTrace.last_sync_status =
                    (int32_t)status;
                if (!NT_SUCCESS(status)) {
                    adapter->FirmwareBootTrace.sync_failures++;
                }
            }
            if (NT_SUCCESS(status) && received) {
                return 0u;
            }
            if (NT_SUCCESS(status)) {
                return NTASI_ASC_MBOX_CONTROL_EMPTY;
            }
        }
        /* During DxgkDdiStartDevice, dxgkrnl may reject interrupt
         * synchronization before the adapter has completed its first start.
         * At that lifecycle point no display-miniport ISR can be live. Poll
         * one raw message directly so the synchronous HELLO handshake cannot
         * be converted into 200,000 fabricated EMPTY reads. This path is
         * closed before boot returns and is never available at runtime. */
        if (InterlockedCompareExchange(
                &adapter->MailboxBootPolling, 0, 0) != 0 &&
            AgxwMailboxReceiveRaw(
                adapter, &adapter->MailboxReplayMessage)) {
            adapter->MailboxReplayConsumed = FALSE;
            adapter->MailboxReplayActive = TRUE;
            adapter->FirmwareBootTrace.direct_fallback_messages++;
            return 0u;
        }
        /* FULL preflight requires synchronization. Returning EMPTY here is a
         * fail-closed fallback for partial lifecycle states, never a direct
         * unsynchronized FIFO read outside the bounded initial boot. */
        return NTASI_ASC_MBOX_CONTROL_EMPTY;
    }
    reg = (volatile ULONG *)AgxwAscMailboxAddress(
        adapter, Offset, sizeof(ULONG));

    return reg != NULL ? READ_REGISTER_ULONG(reg) : 0u;
}

static uint64_t AgxwAscMailboxRead64(void *Context, uint32_t Offset)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)Context;
    volatile ULONG64 *reg;

    if (adapter != NULL && adapter->MailboxReplayActive) {
        if (Offset == ntasi_asc_hw_v4.i2a_recv0) {
            return adapter->MailboxReplayMessage.payload;
        }
        if (Offset == ntasi_asc_hw_v4.i2a_recv1) {
            adapter->MailboxReplayConsumed = TRUE;
            return adapter->MailboxReplayMessage.endpoint;
        }
    }
    reg = (volatile ULONG64 *)AgxwAscMailboxAddress(
        adapter, Offset, sizeof(ULONG64));

    return reg != NULL ? READ_REGISTER_ULONG64(reg) : 0u;
}

static void AgxwAscMailboxWrite64(void *Context,
                                  uint32_t Offset,
                                  uint64_t Value)
{
    volatile ULONG64 *reg = (volatile ULONG64 *)AgxwAscMailboxAddress(
        (PAGXW_ADAPTER)Context, Offset, sizeof(ULONG64));

    if (reg != NULL) {
        WRITE_REGISTER_ULONG64(reg, Value);
    }
}

static void AgxwAscBarrier(void *Context)
{
    AGXW_UNUSED(Context);
    KeMemoryBarrier();
}

static void AgxwAscService(void *Context)
{
    AGXW_UNUSED(Context);
    KeStallExecutionProcessor(1u);
}

/* The ASC register transport has to be reconstructed after a real GFX power
 * loss: ntasi_asc_transport contains poll/runtime state from the old silicon
 * epoch, even though its accessors and backing address remain unchanged. */
static const struct ntasi_asc_ops AgxwAscOps = {
    .cpu_read32 = AgxwAscCpuRead32,
    .cpu_write32 = AgxwAscCpuWrite32,
    .mailbox_read32 = AgxwAscMailboxRead32,
    .mailbox_read64 = AgxwAscMailboxRead64,
    .mailbox_write64 = AgxwAscMailboxWrite64,
    .dma_write_barrier = AgxwAscBarrier,
    .dma_read_barrier = AgxwAscBarrier,
    .service = AgxwAscService,
};

_Use_decl_annotations_
/* Drain the I2A FIFO for the sole purpose of DEASSERTING THE LINE.
 *
 * AgxwMailboxReceiveRaw refuses when AscCpuStarted is clear, and the ISR's own
 * comment used to reason that such a state "drains nothing and claims nothing
 * -- and asserts nothing". The last clause is false, and it costs the machine.
 *
 * Vector 46 is the AGX ASC doorbell and it is LEVEL triggered: it stays
 * asserted while the I2A FIFO is non-empty, and this driver cannot mask it at
 * the mailbox (apple_mbox_asc_hw has no irq controls, which is why Linux masks
 * the equivalent line at the interrupt controller instead). Failed in-place TDR
 * recovery leaves the ASC CPU stopped with the FIFO still non-empty. Refusing
 * to read it then means nothing on the machine can ever deassert 46.
 *
 * Measured on 0.1.774 after a full VDM power cycle: ISR_GATE mask=0x94
 * (!fw_booted | !asc_cpu | quiescing), ISR_SOURCE unclaimed=445454 of 446135
 * entries, all msg0, mailbox_messages frozen at 1060 -- about 22k interrupts a
 * second, forever, with two CPUs parked in the AIC HAL extension's event read.
 *
 * AscCpuStarted is a software liveness claim about the FIRMWARE, not a
 * statement about power or mapping. The conditions that make an MMIO read
 * unsafe are PowerDomainsAcquired and GpuPower.active, and those are still
 * checked. A stopped-but-powered ASC is safe to read, so read it and throw the
 * bytes away: there is no consumer left, and silence is the entire point. */
BOOLEAN AgxwMailboxReceiveForSilence(PAGXW_ADAPTER Adapter,
                                     struct ntasi_asc_message *Message)
{
    volatile ULONG *control;
    volatile ULONG64 *receive0;
    volatile ULONG64 *receive1;

    if (Adapter == NULL || Message == NULL ||
        !Adapter->PowerDomainsAcquired || !Adapter->GpuPower.active ||
        Adapter->AscTransport.hw != &ntasi_asc_hw_v4) {
        return FALSE;
    }
    control = (volatile ULONG *)AgxwAscMailboxAddress(
        Adapter, ntasi_asc_hw_v4.i2a_control, sizeof(*control));
    receive0 = (volatile ULONG64 *)AgxwAscMailboxAddress(
        Adapter, ntasi_asc_hw_v4.i2a_recv0, sizeof(*receive0));
    receive1 = (volatile ULONG64 *)AgxwAscMailboxAddress(
        Adapter, ntasi_asc_hw_v4.i2a_recv1, sizeof(*receive1));
    if (control == NULL || receive0 == NULL || receive1 == NULL) {
        return FALSE;
    }
    if ((READ_REGISTER_ULONG(control) & NTASI_ASC_MBOX_CONTROL_EMPTY) != 0u) {
        return FALSE;
    }
    Message->payload = READ_REGISTER_ULONG64(receive0);
    Message->endpoint = (uint32_t)READ_REGISTER_ULONG64(receive1);
    KeMemoryBarrier();
    return TRUE;
}

BOOLEAN AgxwMailboxReceiveRaw(PAGXW_ADAPTER Adapter,
                              struct ntasi_asc_message *Message)
{
    volatile ULONG *control;
    volatile ULONG64 *receive0;
    volatile ULONG64 *receive1;
    ULONG raw_control;

    if (Adapter == NULL || Message == NULL || !Adapter->AscCpuStarted ||
        !Adapter->PowerDomainsAcquired || !Adapter->GpuPower.active ||
        Adapter->AscTransport.hw != &ntasi_asc_hw_v4) {
        return FALSE;
    }
    control = (volatile ULONG *)AgxwAscMailboxAddress(
        Adapter, ntasi_asc_hw_v4.i2a_control, sizeof(*control));
    receive0 = (volatile ULONG64 *)AgxwAscMailboxAddress(
        Adapter, ntasi_asc_hw_v4.i2a_recv0, sizeof(*receive0));
    receive1 = (volatile ULONG64 *)AgxwAscMailboxAddress(
        Adapter, ntasi_asc_hw_v4.i2a_recv1, sizeof(*receive1));
    if (control == NULL || receive0 == NULL || receive1 == NULL) {
        return FALSE;
    }
    raw_control = READ_REGISTER_ULONG(control);
    if (InterlockedCompareExchange(
            &Adapter->MailboxBootPolling, 0, 0) != 0) {
        Adapter->FirmwareBootTrace.raw_i2a_control = raw_control;
    }
    if ((raw_control & NTASI_ASC_MBOX_CONTROL_EMPTY) != 0u) {
        return FALSE;
    }
    Message->payload = READ_REGISTER_ULONG64(receive0);
    Message->endpoint = (uint32_t)READ_REGISTER_ULONG64(receive1);
    KeMemoryBarrier();
    return TRUE;
}

static BOOLEAN AgxwMailboxSynchronizedReceive(PVOID Context)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)Context;

    if (adapter == NULL || adapter->MailboxReplayActive) {
        return FALSE;
    }
    /*
     * Ring before FIFO.  The ISR drains the FIFO in every state now, so
     * anything that arrived while this poll was between its own ring check and
     * this call is already in the ring; reading the FIFO first would hand the
     * handshake a later message before an earlier one.  dxgkrnl runs this with
     * the ISR excluded, so the ring cannot grow underneath the check.
     */
    if (AgxwMailboxRingPop(adapter, &adapter->MailboxReplayMessage)) {
        adapter->MailboxReplayConsumed = FALSE;
        adapter->MailboxReplayActive = TRUE;
        return TRUE;
    }
    if (!AgxwMailboxReceiveRaw(adapter, &adapter->MailboxReplayMessage)) {
        return FALSE;
    }
    adapter->MailboxReplayConsumed = FALSE;
    adapter->MailboxReplayActive = TRUE;
    return TRUE;
}

static volatile ULONG *AgxwSgxStartPoke(PAGXW_ADAPTER Adapter)
{
    if (Adapter == NULL || !Adapter->AperturesMapped ||
        Adapter->ApertureBases[NTASI_AGX_RESOURCE_SGX] == NULL ||
        Adapter->ApertureLengths[NTASI_AGX_RESOURCE_SGX] < sizeof(ULONG) ||
        AGXW_SGX_START_POKE_OFFSET > MAXSIZE_T ||
        (SIZE_T)AGXW_SGX_START_POKE_OFFSET >
            Adapter->ApertureLengths[NTASI_AGX_RESOURCE_SGX] -
                sizeof(ULONG)) {
        return NULL;
    }
    return (volatile ULONG *)(
        (PUCHAR)Adapter->ApertureBases[NTASI_AGX_RESOURCE_SGX] +
        (SIZE_T)AGXW_SGX_START_POKE_OFFSET);
}

static uint32_t AgxwAscMailboxControlReadRaw(PAGXW_ADAPTER Adapter,
                                             uint32_t Offset)
{
    volatile ULONG *reg = (volatile ULONG *)AgxwAscMailboxAddress(
        Adapter, Offset, sizeof(ULONG));

    /* Reading a control word is observational: unlike RECV0/RECV1 it cannot
     * consume a FIFO entry. Do not use AgxwAscMailboxRead32 here; its I2A
     * path intentionally asks the synchronized receive callback to drain one
     * message for RTKit replay. Telemetry must never change the mailbox. */
    return reg != NULL ? READ_REGISTER_ULONG(reg) : 0u;
}

static uint32_t AgxwPmgrReadForTrace(
    PAGXW_ADAPTER Adapter,
    enum apple_pmgr_gpu_domain Domain)
{
    volatile ULONG *reg = AgxwPmgrRegister(Adapter, Domain);

    return reg != NULL ? READ_REGISTER_ULONG(reg) : 0u;
}

static VOID AgxwAscBootTraceBegin(PAGXW_ADAPTER Adapter,
                                  uint32_t SgxPokeBefore)
{
    struct agxw_asc_boot_trace *trace;

    if (Adapter == NULL) {
        return;
    }
    trace = &Adapter->AscBootTrace;
    RtlZeroMemory(trace, sizeof(*trace));
    trace->magic = AGXW_ASC_BOOT_TRACE_MAGIC;
    trace->version = AGXW_ASC_BOOT_TRACE_VERSION;
    trace->struct_size = (uint32_t)sizeof(*trace);
    trace->cpu_control_before =
        AgxwAscCpuRead32(Adapter, NTASI_ASC_CPU_CONTROL);
    trace->cpu_status_before =
        AgxwAscCpuRead32(Adapter, NTASI_ASC_CPU_STATUS);
    trace->a2i_control_before = AgxwAscMailboxControlReadRaw(
        Adapter, ntasi_asc_hw_v4.a2i_control);
    trace->i2a_control_before = AgxwAscMailboxControlReadRaw(
        Adapter, ntasi_asc_hw_v4.i2a_control);
    trace->pmgr_gpx_before =
        AgxwPmgrReadForTrace(Adapter, APPLE_PMGR_GPU_GPX);
    trace->pmgr_afr_before =
        AgxwPmgrReadForTrace(Adapter, APPLE_PMGR_GPU_AFR);
    trace->pmgr_gfx_before =
        AgxwPmgrReadForTrace(Adapter, APPLE_PMGR_GPU_GFX);
    trace->sgx_poke_before = SgxPokeBefore;
    trace->sample_flags = AGXW_ASC_BOOT_TRACE_FLAG_PRE_RELEASE;
    KeMemoryBarrier();
    trace->valid = 1u;
}

static VOID AgxwAscBootTraceCapturePostRelease(PAGXW_ADAPTER Adapter,
                                               volatile ULONG *SgxPoke)
{
    struct agxw_asc_boot_trace *trace;

    if (Adapter == NULL || SgxPoke == NULL) {
        return;
    }
    trace = &Adapter->AscBootTrace;
    if (trace->magic != AGXW_ASC_BOOT_TRACE_MAGIC ||
        trace->version != AGXW_ASC_BOOT_TRACE_VERSION ||
        trace->struct_size != sizeof(*trace) ||
        (trace->sample_flags & AGXW_ASC_BOOT_TRACE_FLAG_PRE_RELEASE) == 0u) {
        return;
    }
    trace->valid = 0u;
    KeMemoryBarrier();
    trace->cpu_control_after =
        AgxwAscCpuRead32(Adapter, NTASI_ASC_CPU_CONTROL);
    trace->cpu_status_after =
        AgxwAscCpuRead32(Adapter, NTASI_ASC_CPU_STATUS);
    trace->a2i_control_after = AgxwAscMailboxControlReadRaw(
        Adapter, ntasi_asc_hw_v4.a2i_control);
    trace->i2a_control_after = AgxwAscMailboxControlReadRaw(
        Adapter, ntasi_asc_hw_v4.i2a_control);
    trace->sgx_poke_after = READ_REGISTER_ULONG(SgxPoke);
    trace->sample_flags |= AGXW_ASC_BOOT_TRACE_FLAG_POST_RELEASE;
    KeMemoryBarrier();
    trace->valid = 1u;
}

_Use_decl_annotations_
VOID AgxwAscBootTraceCaptureTerminal(PAGXW_ADAPTER Adapter)
{
    struct agxw_asc_boot_trace *trace;
    volatile ULONG *sgx_poke;

    if (Adapter == NULL ||
        (sgx_poke = AgxwSgxStartPoke(Adapter)) == NULL) {
        return;
    }
    trace = &Adapter->AscBootTrace;
    if (trace->magic != AGXW_ASC_BOOT_TRACE_MAGIC ||
        trace->version != AGXW_ASC_BOOT_TRACE_VERSION ||
        trace->struct_size != sizeof(*trace) ||
        (trace->sample_flags & AGXW_ASC_BOOT_TRACE_FLAG_POST_RELEASE) == 0u) {
        return;
    }
    trace->valid = 0u;
    KeMemoryBarrier();
    trace->cpu_control_terminal =
        AgxwAscCpuRead32(Adapter, NTASI_ASC_CPU_CONTROL);
    trace->cpu_status_terminal =
        AgxwAscCpuRead32(Adapter, NTASI_ASC_CPU_STATUS);
    trace->a2i_control_terminal = AgxwAscMailboxControlReadRaw(
        Adapter, ntasi_asc_hw_v4.a2i_control);
    trace->i2a_control_terminal = AgxwAscMailboxControlReadRaw(
        Adapter, ntasi_asc_hw_v4.i2a_control);
    trace->pmgr_gpx_terminal =
        AgxwPmgrReadForTrace(Adapter, APPLE_PMGR_GPU_GPX);
    trace->pmgr_afr_terminal =
        AgxwPmgrReadForTrace(Adapter, APPLE_PMGR_GPU_AFR);
    trace->pmgr_gfx_terminal =
        AgxwPmgrReadForTrace(Adapter, APPLE_PMGR_GPU_GFX);
    trace->sgx_poke_terminal = READ_REGISTER_ULONG(sgx_poke);
    trace->sample_flags |= AGXW_ASC_BOOT_TRACE_FLAG_BOOT_TERMINAL;
    KeMemoryBarrier();
    trace->valid = 1u;
}

static int32_t AgxwAcquireAscCpu(void *Context)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)Context;
    volatile ULONG *sgx_poke;
    int result;

    if (adapter == NULL || !adapter->PowerDomainsAcquired ||
        !adapter->GpuPower.active || adapter->AscCpuStarted ||
        adapter->Context0State.root_allocated != 0u ||
        AgxwAscAddress(adapter, NTASI_ASC_CPU_STATUS, sizeof(ULONG)) == NULL ||
        AgxwAscMailboxAddress(adapter, ntasi_asc_hw_v4.a2i_send1,
                              sizeof(ULONG64)) == NULL ||
        AgxwAscMailboxAddress(adapter, ntasi_asc_hw_v4.i2a_recv1,
                              sizeof(ULONG64)) == NULL ||
        (sgx_poke = AgxwSgxStartPoke(adapter)) == NULL) {
        return (int32_t)STATUS_DEVICE_NOT_READY;
    }

    result = ntasi_asc_init_variant(
        &adapter->AscTransport, &AgxwAscOps, &ntasi_asc_hw_v4, adapter,
        AGXW_ASC_POLL_LIMIT);
    if (result != NTASI_ASC_OK) {
        return (int32_t)STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    if (ntasi_asc_cpu_running(&adapter->AscTransport)) {
        RtlZeroMemory(&adapter->AscTransport,
                      sizeof(adapter->AscTransport));
        return (int32_t)STATUS_DEVICE_BUSY;
    }

    /* Measured macOS/m1n1 release sequence. Preserve the inherited word so a
     * failed higher stage can restore it after ASC quiescence. */
    adapter->SgxPokeOriginal = READ_REGISTER_ULONG(sgx_poke);
    /* Mirror AppleAgxGpu's proven release-boundary observation without
     * changing the boundary or adding a second read of the SGX poke: snapshot
     * inherited CPU/mailbox/PMGR state after the original preservation read,
     * program SGX+0xd14000, assert START, then snapshot immediate readback.
     * CPU_STATUS is diagnostic only and never gates startup. */
    AgxwAscBootTraceBegin(adapter, adapter->SgxPokeOriginal);
    WRITE_REGISTER_ULONG(sgx_poke, AGXW_SGX_START_POKE_VALUE);
    adapter->SgxPokeWritten = TRUE;
    ntasi_asc_cpu_start(&adapter->AscTransport);
    adapter->AscCpuStarted = TRUE;
    AgxwAscBootTraceCapturePostRelease(adapter, sgx_poke);
    if (!ntasi_asc_cpu_running(&adapter->AscTransport)) {
        ntasi_asc_cpu_stop(&adapter->AscTransport);
        if (ntasi_asc_cpu_running(&adapter->AscTransport)) {
            return AGXW_HW_BACKEND_ACQUIRE_RETAINED;
        }
        adapter->AscCpuStarted = FALSE;
        WRITE_REGISTER_ULONG(sgx_poke, adapter->SgxPokeOriginal);
        adapter->SgxPokeWritten = FALSE;
        RtlZeroMemory(&adapter->AscTransport,
                      sizeof(adapter->AscTransport));
        return (int32_t)STATUS_DEVICE_HARDWARE_ERROR;
    }
    return 0;
}

static int32_t AgxwReleaseAscCpu(void *Context)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)Context;
    volatile ULONG *sgx_poke;

    if (adapter == NULL) {
        return (int32_t)STATUS_INVALID_PARAMETER;
    }
    if (adapter->FirmwareBooted || adapter->RtkitInitialized ||
        adapter->Context0State.root_allocated != 0u ||
        adapter->Context0State.published != 0u ||
        adapter->UserUat.live_count != 0u ||
        adapter->UserUat.kernel_root_configured != 0u) {
        return (int32_t)STATUS_DEVICE_BUSY;
    }
    if (!adapter->AscCpuStarted) {
        if (!adapter->SgxPokeWritten) {
            return 0;
        }
        sgx_poke = AgxwSgxStartPoke(adapter);
        if (sgx_poke == NULL) {
            return (int32_t)STATUS_DEVICE_HARDWARE_ERROR;
        }
        WRITE_REGISTER_ULONG(sgx_poke, adapter->SgxPokeOriginal);
        adapter->SgxPokeWritten = FALSE;
        RtlZeroMemory(&adapter->AscTransport,
                      sizeof(adapter->AscTransport));
        return 0;
    }

    ntasi_asc_cpu_stop(&adapter->AscTransport);
    if (ntasi_asc_cpu_running(&adapter->AscTransport)) {
        return (int32_t)STATUS_DEVICE_HARDWARE_ERROR;
    }
    adapter->AscCpuStarted = FALSE;
    if (adapter->SgxPokeWritten) {
        sgx_poke = AgxwSgxStartPoke(adapter);
        if (sgx_poke == NULL) {
            return (int32_t)STATUS_DEVICE_HARDWARE_ERROR;
        }
        WRITE_REGISTER_ULONG(sgx_poke, adapter->SgxPokeOriginal);
        adapter->SgxPokeWritten = FALSE;
    }
    RtlZeroMemory(&adapter->AscTransport, sizeof(adapter->AscTransport));
    return 0;
}

_Use_decl_annotations_
NTSTATUS AgxwRestartAscCpuRetained(PAGXW_ADAPTER Adapter)
{
    volatile ULONG *a2i_control;
    volatile ULONG *i2a_control;
    volatile ULONG64 *i2a_receive0;
    volatile ULONG64 *i2a_receive1;
    uint32_t discarded;
    int result;

    if (Adapter == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL ||
        !Adapter->PowerDomainsAcquired || !Adapter->GpuPower.active ||
        !Adapter->GpuPower.committed || !Adapter->GpuPower.auto_enabled ||
        Adapter->GpuPower.recovery_required ||
        !Adapter->RtkitInitialized || Adapter->FirmwareBooted ||
        Adapter->AscCpuStarted || !Adapter->SgxPokeWritten ||
        InterlockedCompareExchange(
            &Adapter->TdrDmaQuiesced, 0, 0) == 0 ||
        AgxwSgxStartPoke(Adapter) == NULL)
        return STATUS_INVALID_DEVICE_STATE;

    /* The verified ASC STOP cleared CPU_CONTROL.START while the outer GPU
     * power transaction and SGX release poke remained continuously owned.
     * Rebuild only the host ASC transport and assert START again.  RTKit points
     * at this stable embedded address and its next boot must observe a fresh
     * HELLO; no undocumented PMGR GFX/AFR reset is involved. */
    RtlZeroMemory(&Adapter->AscTransport, sizeof(Adapter->AscTransport));
    result = ntasi_asc_init_variant(
        &Adapter->AscTransport, &AgxwAscOps, &ntasi_asc_hw_v4, Adapter,
        AGXW_ASC_POLL_LIMIT);
    if (result != NTASI_ASC_OK)
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    if (ntasi_asc_cpu_running(&Adapter->AscTransport)) {
        RtlZeroMemory(&Adapter->AscTransport,
                      sizeof(Adapter->AscTransport));
        return STATUS_DEVICE_BUSY;
    }
    Adapter->MailboxReplayActive = FALSE;
    Adapter->MailboxReplayConsumed = FALSE;
    RtlZeroMemory(&Adapter->MailboxReplayMessage,
                  sizeof(Adapter->MailboxReplayMessage));
    (VOID)InterlockedExchange(&Adapter->MailboxRingHead, 0);
    (VOID)InterlockedExchange(&Adapter->MailboxRingTail, 0);
    (VOID)InterlockedExchange(&Adapter->ApplicationRingHead, 0);
    (VOID)InterlockedExchange(&Adapter->ApplicationRingTail, 0);
    (VOID)InterlockedExchange(&Adapter->MailboxOverflow, 0);
    KeMemoryBarrier();

    /* CPU_CONTROL.START is clear and every AP producer is poisoned.  Prove
     * that no AP->IOP message survived the old epoch (there is no safe AP-side
     * operation that can consume that FIFO), then discard the bounded stale
     * IOP->AP tail while the stopped ASC cannot race us.  Otherwise an old
     * message could be mistaken for the fresh RTKit HELLO below. */
    a2i_control = (volatile ULONG *)AgxwAscMailboxAddress(
        Adapter, ntasi_asc_hw_v4.a2i_control, sizeof(*a2i_control));
    i2a_control = (volatile ULONG *)AgxwAscMailboxAddress(
        Adapter, ntasi_asc_hw_v4.i2a_control, sizeof(*i2a_control));
    i2a_receive0 = (volatile ULONG64 *)AgxwAscMailboxAddress(
        Adapter, ntasi_asc_hw_v4.i2a_recv0, sizeof(*i2a_receive0));
    i2a_receive1 = (volatile ULONG64 *)AgxwAscMailboxAddress(
        Adapter, ntasi_asc_hw_v4.i2a_recv1, sizeof(*i2a_receive1));
    if (a2i_control == NULL || i2a_control == NULL ||
        i2a_receive0 == NULL || i2a_receive1 == NULL)
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    if ((READ_REGISTER_ULONG(a2i_control) &
         NTASI_ASC_MBOX_CONTROL_EMPTY) == 0u)
        return STATUS_DEVICE_BUSY;
    for (discarded = 0u; discarded < AGXW_ASC_STALE_DRAIN_LIMIT;
         discarded++) {
        if ((READ_REGISTER_ULONG(i2a_control) &
             NTASI_ASC_MBOX_CONTROL_EMPTY) != 0u)
            break;
        (VOID)READ_REGISTER_ULONG64(i2a_receive0);
        (VOID)READ_REGISTER_ULONG64(i2a_receive1);
        KeMemoryBarrier();
    }
    if ((READ_REGISTER_ULONG(i2a_control) &
         NTASI_ASC_MBOX_CONTROL_EMPTY) == 0u ||
        (READ_REGISTER_ULONG(a2i_control) &
         NTASI_ASC_MBOX_CONTROL_EMPTY) == 0u)
        return STATUS_DEVICE_PROTOCOL_ERROR;

    (VOID)InterlockedExchange(
        &Adapter->TdrInPlaceRecoveryStage,
        AGXW_TDR_RECOVERY_STAGE_ASC_START);
    KeMemoryBarrier();
    ntasi_asc_cpu_start(&Adapter->AscTransport);
    if (!ntasi_asc_cpu_running(&Adapter->AscTransport)) {
        ntasi_asc_cpu_stop(&Adapter->AscTransport);
        return STATUS_DEVICE_HARDWARE_ERROR;
    }
    Adapter->AscCpuStarted = TRUE;
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS AgxwStopRestartedAscCpu(PAGXW_ADAPTER Adapter)
{
    if (Adapter == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;
    if (!Adapter->AscCpuStarted)
        return ntasi_asc_cpu_running(&Adapter->AscTransport)
                   ? STATUS_DEVICE_HARDWARE_ERROR
                   : STATUS_SUCCESS;
    ntasi_asc_cpu_stop(&Adapter->AscTransport);
    if (ntasi_asc_cpu_running(&Adapter->AscTransport))
        return STATUS_DEVICE_HARDWARE_ERROR;
    Adapter->AscCpuStarted = FALSE;
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
VOID AgxwInitializeHardwareBackend(PAGXW_ADAPTER Adapter)
{
    Adapter->HardwareOps.context = Adapter;
    Adapter->HardwareOps.acquire[AGXW_HW_STAGE_RESOURCE_CONTRACT] =
        AgxwAcquireResourceContract;
    Adapter->HardwareOps.release[AGXW_HW_STAGE_RESOURCE_CONTRACT] =
        AgxwReleaseResourceContract;
    Adapter->HardwareOps.acquire[AGXW_HW_STAGE_CARVEOUT_CONTRACT] =
        AgxwAcquireCarveoutContract;
    Adapter->HardwareOps.release[AGXW_HW_STAGE_CARVEOUT_CONTRACT] =
        AgxwReleaseCarveoutContract;
    Adapter->HardwareOps.acquire[AGXW_HW_STAGE_APERTURES] =
        AgxwAcquireApertures;
    Adapter->HardwareOps.release[AGXW_HW_STAGE_APERTURES] =
        AgxwReleaseApertures;
    Adapter->HardwareOps.acquire[AGXW_HW_STAGE_INTERRUPT_RESOURCE] =
        AgxwAcquireInterruptResource;
    Adapter->HardwareOps.release[AGXW_HW_STAGE_INTERRUPT_RESOURCE] =
        AgxwReleaseInterruptResource;
    Adapter->HardwareOps.acquire[AGXW_HW_STAGE_POWER_DOMAINS] =
        AgxwAcquirePowerDomains;
    Adapter->HardwareOps.release[AGXW_HW_STAGE_POWER_DOMAINS] =
        AgxwReleasePowerDomains;
    Adapter->HardwareOps.acquire[AGXW_HW_STAGE_ASC_CPU] =
        AgxwAcquireAscCpu;
    Adapter->HardwareOps.release[AGXW_HW_STAGE_ASC_CPU] =
        AgxwReleaseAscCpu;
    Adapter->HardwareOps.acquire[AGXW_HW_STAGE_KERNEL_UAT] =
        AgxwAcquireKernelUat;
    Adapter->HardwareOps.release[AGXW_HW_STAGE_KERNEL_UAT] =
        AgxwReleaseKernelUat;
    Adapter->HardwareOps.acquire[AGXW_HW_STAGE_RTKIT_TRANSPORT] =
        AgxwAcquireRtkitTransport;
    Adapter->HardwareOps.release[AGXW_HW_STAGE_RTKIT_TRANSPORT] =
        AgxwReleaseRtkitTransport;
    Adapter->HardwareOps.acquire[AGXW_HW_STAGE_FIRMWARE_HANDOFF] =
        AgxwAcquireFirmwareHandoff;
    Adapter->HardwareOps.release[AGXW_HW_STAGE_FIRMWARE_HANDOFF] =
        AgxwReleaseFirmwareHandoff;
}
