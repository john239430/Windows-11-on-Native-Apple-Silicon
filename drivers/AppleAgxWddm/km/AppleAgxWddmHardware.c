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

#include <acpiioct.h>

#include "agx_carveout.h"
#include "agx_dsd.h"
#include "agxw_tdr_policy.h"

#define AGXW_OS_RANGE_POOL_TAG 'CWGA'
#define AGXW_MAX_OS_PHYSICAL_RANGES 4096u
#define AGXW_ASC_POLL_LIMIT 200000u
#define AGXW_SGX_START_POKE_OFFSET UINT64_C(0xd14000)
#define AGXW_SGX_START_POKE_VALUE UINT32_C(0x70001)
#define AGXW_SGX_ID_VERSION UINT64_C(0xd04000)
#define AGXW_SGX_ID_COUNTS_1 UINT64_C(0xd04010)
#define AGXW_SGX_ID_COUNTS_2 UINT64_C(0xd04014)
#define AGXW_SGX_ID_CLUSTERS UINT64_C(0xd0401c)
#define AGXW_SGX_CORE_MASKS_G14X UINT64_C(0xe01500)
#define AGXW_SGX_CORE_MASKS_G13 UINT64_C(0xd01500)
#define AGXW_SGX_CORE_MASKS_G13_1 UINT64_C(0xd01514)
/* ID_VERSION[31:24], drm/asahi regs.rs get_gpu_id(): 4 selects the G13
 * core-mask words at 0xd01500, 6 selects the packed G14X array at 0xe01500.
 * These are register encodings, not the UAPI gpu_generation field. */
#define AGXW_SGX_ID_GEN_G13 4u
#define AGXW_SGX_ID_GEN_G14X 6u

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
        backing_pool.length < AGXW_BACKING_POOL_V1_RESERVATION_SIZE ||
        backing_pool.length > AGXW_BACKING_POOL_V1_HEADER_SIZE +
            AGXW_BACKING_POOL_V1_MAX_DATA_SIZE ||
        ((backing_pool.length - AGXW_BACKING_POOL_V1_HEADER_SIZE) &
         (AGXW_BACKING_POOL_V1_PAGE_SIZE - 1u)) != 0u) {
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
    if (Adapter->T6000PmgrGfxPage != NULL) {
        MmUnmapIoSpace(Adapter->T6000PmgrGfxPage,
                       (SIZE_T)NTASI_AGX_T6000_PMGR_PAGE_SIZE);
        Adapter->T6000PmgrGfxPage = NULL;
    }
    if (Adapter->T6000PmgrAfrPage != NULL) {
        MmUnmapIoSpace(Adapter->T6000PmgrAfrPage,
                       (SIZE_T)NTASI_AGX_T6000_PMGR_PAGE_SIZE);
        Adapter->T6000PmgrAfrPage = NULL;
    }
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
    /* The stamp identifies its own graph, so the pre-PMGR check does not
     * need the powered ID registers. G14X apertures use a 0x18000 Globals
     * map and G13 uses 0x14000, which makes the G14X validator reject a G13
     * graph as ERR_ARGUMENT before it ever reads a stamp; try G13 on any
     * G14X failure and accept only a graph whose own stamp says G13. */
    result = ntasi_agx_initdata_g14x_v13_5_handoff_validate(
        adapter->ApertureBases[NTASI_AGX_RESOURCE_HWDATA_A],
        adapter->ApertureLengths[NTASI_AGX_RESOURCE_HWDATA_A],
        adapter->ApertureBases[NTASI_AGX_RESOURCE_HWDATA_B],
        adapter->ApertureLengths[NTASI_AGX_RESOURCE_HWDATA_B],
        adapter->ApertureBases[NTASI_AGX_RESOURCE_GLOBALS],
        adapter->ApertureLengths[NTASI_AGX_RESOURCE_GLOBALS], NULL);
    if (result != NTASI_AGX_INITDATA_HANDOFF_OK) {
        int g13_result = ntasi_agx_initdata_g13_v13_5_handoff_validate(
            adapter->ApertureBases[NTASI_AGX_RESOURCE_HWDATA_A],
            adapter->ApertureLengths[NTASI_AGX_RESOURCE_HWDATA_A],
            adapter->ApertureBases[NTASI_AGX_RESOURCE_HWDATA_B],
            adapter->ApertureLengths[NTASI_AGX_RESOURCE_HWDATA_B],
            adapter->ApertureBases[NTASI_AGX_RESOURCE_GLOBALS],
            adapter->ApertureLengths[NTASI_AGX_RESOURCE_GLOBALS], NULL);
        if (g13_result == NTASI_AGX_INITDATA_HANDOFF_OK) {
            adapter->Identity.gpu_generation = AGXW_T6000_GPU_GENERATION;
            adapter->Identity.chip_id = AGXW_T6000_CHIP_ID;
            adapter->Identity.gpu_variant = AGXW_T6000_GPU_VARIANT;
            result = NTASI_AGX_INITDATA_HANDOFF_OK;
        } else {
            result = g13_result;
        }
    }
    if (result != NTASI_AGX_INITDATA_HANDOFF_OK) {
        DbgPrintEx(
            DPFLTR_IHVVIDEO_ID, DPFLTR_ERROR_LEVEL,
            "AppleAgxWddm: preboot 13.5 handoff rejected before "
            "PMGR (rc=%d; -2 placeholder, -4 wrong variant)\n",
            result);
        AgxwUnmapApertures(adapter);
        return (int32_t)STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    adapter->HandoffValidated = TRUE;

    if (adapter->Identity.chip_id == AGXW_T6000_CHIP_ID) {
        PHYSICAL_ADDRESS physical;

        physical.QuadPart = (LONGLONG)NTASI_AGX_T6000_PMGR_AFR_PAGE;
        adapter->T6000PmgrAfrPage = (PUCHAR)MmMapIoSpaceEx(
            physical, (SIZE_T)NTASI_AGX_T6000_PMGR_PAGE_SIZE,
            PAGE_READWRITE | PAGE_NOCACHE);
        physical.QuadPart = (LONGLONG)NTASI_AGX_T6000_PMGR_GFX_PAGE;
        adapter->T6000PmgrGfxPage = (PUCHAR)MmMapIoSpaceEx(
            physical, (SIZE_T)NTASI_AGX_T6000_PMGR_PAGE_SIZE,
            PAGE_READWRITE | PAGE_NOCACHE);
        if (adapter->T6000PmgrAfrPage == NULL ||
            adapter->T6000PmgrGfxPage == NULL) {
            AgxwUnmapApertures(adapter);
            return (int32_t)STATUS_INSUFFICIENT_RESOURCES;
        }
    }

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

    if (Adapter != NULL && Adapter->Identity.chip_id == AGXW_T6000_CHIP_ID) {
        if (!Adapter->AperturesMapped)
            return NULL;
        switch (Domain) {
        case APPLE_PMGR_GPU_AFR:
            return Adapter->T6000PmgrAfrPage == NULL
                       ? NULL
                       : (volatile ULONG *)(
                             Adapter->T6000PmgrAfrPage +
                             NTASI_AGX_T6000_PMGR_AFR_PS_OFFSET);
        case APPLE_PMGR_GPU_GFX:
            return Adapter->T6000PmgrGfxPage == NULL
                       ? NULL
                       : (volatile ULONG *)(
                             Adapter->T6000PmgrGfxPage +
                             NTASI_AGX_T6000_PMGR_GFX_PS_OFFSET);
        default:
            return NULL;
        }
    }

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
    if (Adapter->Identity.chip_id == AGXW_T6000_CHIP_ID)
        Io->flags = APPLE_PMGR_GPU_IO_NO_GPX | APPLE_PMGR_GPU_IO_AFR_SHARED;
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

#define AGXW_DSD_POOL_TAG 'DSDA'
#define AGXW_DSD_OUTPUT_BYTES (16u * 1024u)

/* Mu publishes ntasp,gpu-max-frequency-khz from the board's ADT perf table.
 * The portable parser validates the whole ACPI package before the value is
 * used; an absent or malformed property leaves zero, and the generation's
 * ioreg-derived fallback applies. */
static uint32_t AgxwReadDsdMaxFrequency(PAGXW_ADAPTER Adapter)
{
    ACPI_EVAL_INPUT_BUFFER input;
    PACPI_EVAL_OUTPUT_BUFFER output;
    KEVENT event;
    IO_STATUS_BLOCK iosb;
    PIRP irp;
    PDEVICE_OBJECT target;
    PVOID buffer;
    uint32_t value = 0;
    size_t argument_offset;
    NTSTATUS status;

    if (Adapter == NULL || Adapter->PhysicalDeviceObject == NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL)
        return 0;
    buffer = ExAllocatePool2(POOL_FLAG_NON_PAGED, AGXW_DSD_OUTPUT_BYTES,
                             AGXW_DSD_POOL_TAG);
    if (buffer == NULL)
        return 0;
    RtlZeroMemory(buffer, AGXW_DSD_OUTPUT_BYTES);
    RtlZeroMemory(&input, sizeof(input));
    input.Signature = ACPI_EVAL_INPUT_BUFFER_SIGNATURE;
    input.MethodName[0] = '_';
    input.MethodName[1] = 'D';
    input.MethodName[2] = 'S';
    input.MethodName[3] = 'D';
    KeInitializeEvent(&event, NotificationEvent, FALSE);
    RtlZeroMemory(&iosb, sizeof(iosb));
    irp = IoBuildDeviceIoControlRequest(
        IOCTL_ACPI_EVAL_METHOD, Adapter->PhysicalDeviceObject, &input,
        sizeof(input), buffer, AGXW_DSD_OUTPUT_BYTES, FALSE, &event, &iosb);
    if (irp == NULL) {
        ExFreePoolWithTag(buffer, AGXW_DSD_POOL_TAG);
        return 0;
    }
    target = IoGetAttachedDeviceReference(Adapter->PhysicalDeviceObject);
    if (target == NULL) {
        IoFreeIrp(irp);
        ExFreePoolWithTag(buffer, AGXW_DSD_POOL_TAG);
        return 0;
    }
    status = IoCallDriver(target, irp);
    if (status == STATUS_PENDING) {
        KeWaitForSingleObject(&event, Executive, KernelMode, FALSE, NULL);
        status = iosb.Status;
    }
    ObDereferenceObject(target);
    output = (PACPI_EVAL_OUTPUT_BUFFER)buffer;
    argument_offset = FIELD_OFFSET(ACPI_EVAL_OUTPUT_BUFFER, Argument);
    if (!NT_SUCCESS(status) ||
        output->Signature != ACPI_EVAL_OUTPUT_BUFFER_SIGNATURE ||
        output->Length < argument_offset ||
        output->Length > AGXW_DSD_OUTPUT_BYTES || output->Count == 0u ||
        ntasi_agx_dsd_parse_named_u32(
            (const UCHAR *)buffer + argument_offset,
            output->Length - argument_offset, output->Count,
            "ntasp,gpu-max-frequency-khz", &value) != NTASI_AGX_DSD_OK ||
        value == 0u || value > NTASI_AGX_DSD_MAX_FREQUENCY_KHZ)
        value = 0;
    ExFreePoolWithTag(buffer, AGXW_DSD_POOL_TAG);
    return value;
}

/* Read the powered SGX identity registers. ID_VERSION[31:24] names the
 * command-stream generation (4 = G13, 6 = G14X), which also selects the
 * core-mask register layout; the portable decoders own the topology checks.
 * The T6000 fallback maximum is this J316s's last /arm-io/sgx perf state. */
static int32_t AgxwMeasureGpuParams(PAGXW_ADAPTER Adapter)
{
    struct agxkmd_t6020_id_registers registers;
    struct agxkmd_t6000_id_registers g13_registers;
    volatile ULONG *reg;
    uint32_t generation;
    uint32_t max_frequency_khz;
    uint32_t index;
    int result;

    if (Adapter == NULL || !Adapter->GpuPower.active) {
        return (int32_t)STATUS_DEVICE_NOT_READY;
    }
    RtlZeroMemory(&registers, sizeof(registers));
    RtlZeroMemory(&g13_registers, sizeof(g13_registers));
    RtlZeroMemory(&Adapter->MeasuredParams,
                  sizeof(Adapter->MeasuredParams));
    Adapter->MeasuredParamsValid = FALSE;

    reg = AgxwSgxRegister(Adapter, AGXW_SGX_ID_VERSION);
    if (reg == NULL) {
        return (int32_t)STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    registers.id_version = READ_REGISTER_ULONG(reg);
    g13_registers.id_version = registers.id_version;
    generation = (registers.id_version >> 24) & 0xffu;

    max_frequency_khz = AgxwReadDsdMaxFrequency(Adapter);
    if (max_frequency_khz == 0u) {
        max_frequency_khz = generation == AGXW_SGX_ID_GEN_G13
                                ? AGXW_T6000_MAX_FREQUENCY_KHZ
                                : AGXW_J414S_MAX_FREQUENCY_KHZ;
    }
    reg = AgxwSgxRegister(Adapter, AGXW_SGX_ID_COUNTS_1);
    if (reg == NULL) {
        return (int32_t)STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    registers.id_counts_1 = READ_REGISTER_ULONG(reg);
    g13_registers.id_counts_1 = registers.id_counts_1;
    reg = AgxwSgxRegister(Adapter, AGXW_SGX_ID_COUNTS_2);
    if (reg == NULL) {
        return (int32_t)STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    registers.id_counts_2 = READ_REGISTER_ULONG(reg);
    g13_registers.id_counts_2 = registers.id_counts_2;

    if (generation == AGXW_SGX_ID_GEN_G13) {
        reg = AgxwSgxRegister(Adapter, AGXW_SGX_ID_CLUSTERS);
        if (reg == NULL) {
            return (int32_t)STATUS_DEVICE_CONFIGURATION_ERROR;
        }
        g13_registers.id_clusters = READ_REGISTER_ULONG(reg);
        reg = AgxwSgxRegister(Adapter, AGXW_SGX_CORE_MASKS_G13);
        if (reg == NULL) {
            return (int32_t)STATUS_DEVICE_CONFIGURATION_ERROR;
        }
        g13_registers.core_masks[0] = READ_REGISTER_ULONG(reg);
        reg = AgxwSgxRegister(Adapter, AGXW_SGX_CORE_MASKS_G13_1);
        if (reg == NULL) {
            return (int32_t)STATUS_DEVICE_CONFIGURATION_ERROR;
        }
        g13_registers.core_masks[1] = READ_REGISTER_ULONG(reg);
        result = agxkmd_t6000_params_measured(
            &g13_registers, max_frequency_khz, false,
            &Adapter->MeasuredParams);
    } else if (generation == AGXW_SGX_ID_GEN_G14X) {
        for (index = 0; index < ARRAYSIZE(registers.core_masks_g14x);
             index++) {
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
            &registers, max_frequency_khz, false,
            &Adapter->MeasuredParams);
    } else {
        return (int32_t)STATUS_DEVICE_HARDWARE_ERROR;
    }
    if (result != AGXKMD_T6020_ID_OK ||
        !NT_SUCCESS(AgxwAdoptMeasuredGpuProfile(
            Adapter, Adapter->MeasuredParams.gpu_generation))) {
        RtlZeroMemory(&Adapter->MeasuredParams,
                      sizeof(Adapter->MeasuredParams));
        return (int32_t)STATUS_DEVICE_HARDWARE_ERROR;
    }
    Adapter->Identity.chip_id = Adapter->MeasuredParams.chip_id;
    Adapter->Identity.gpu_generation = Adapter->MeasuredParams.gpu_generation;
    Adapter->Identity.gpu_variant = Adapter->MeasuredParams.gpu_variant;
    Adapter->Identity.gpu_revision = Adapter->MeasuredParams.gpu_revision;
    /* The unified-windows UMD rejects a 592-byte GET_PARAMS reply. G13
     * answers the same record with the 616-byte tail; G14 keeps 592. */
    Adapter->Identity.params_blob_size =
        Adapter->MeasuredParams.gpu_generation == AGXW_T6000_GPU_GENERATION
            ? AGXW_PARAMS_GLOBAL_G17_SIZE
            : AGXW_PARAMS_GLOBAL_SIZE;
    if (Adapter->MeasuredParams.gpu_generation == AGXW_T6000_GPU_GENERATION) {
        Adapter->Identity.submit_private_max_version =
            AGXW_SUBMIT_PRIVATE_VERSION_V6;
    }
    /* AcquireBackingPool runs before PMGR power, so it admits either boot
     * identity. Once the fuses are readable, close that gap. */
    if (Adapter->BackingPoolReady &&
        (Adapter->BackingPoolHeader.chip_id != Adapter->Identity.chip_id ||
         Adapter->BackingPoolHeader.gpu_generation !=
             (uint16_t)Adapter->Identity.gpu_generation ||
         Adapter->BackingPoolHeader.gpu_variant !=
             (uint8_t)Adapter->Identity.gpu_variant)) {
        RtlZeroMemory(&Adapter->MeasuredParams,
                      sizeof(Adapter->MeasuredParams));
        return (int32_t)STATUS_DEVICE_CONFIGURATION_ERROR;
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
            if (adapter->Identity.chip_id != AGXW_T6000_CHIP_ID &&
                AgxwPmgrRegister(adapter, APPLE_PMGR_GPU_GPX) == NULL) mask |= 1u << 13;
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
        if (!adapter->Started && InterlockedCompareExchange(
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

_Use_decl_annotations_
BOOLEAN AgxwAscMailboxA2iEmpty(PAGXW_ADAPTER Adapter)
{
    if (Adapter == NULL || !Adapter->PowerDomainsAcquired ||
        !Adapter->GpuPower.active ||
        Adapter->AscTransport.hw != &ntasi_asc_hw_v4 ||
        !AgxwPmgrGfxIsClockedActive(Adapter)) {
        return TRUE;
    }
    return (AgxwAscMailboxControlReadRaw(
                Adapter, ntasi_asc_hw_v4.a2i_control) &
            NTASI_ASC_MBOX_CONTROL_EMPTY) != 0u;
}

static uint32_t AgxwPmgrReadForTrace(
    PAGXW_ADAPTER Adapter,
    enum apple_pmgr_gpu_domain Domain)
{
    volatile ULONG *reg = AgxwPmgrRegister(Adapter, Domain);

    return reg != NULL ? READ_REGISTER_ULONG(reg) : 0u;
}

_Use_decl_annotations_
BOOLEAN AgxwPmgrGfxIsClockedActive(PAGXW_ADAPTER Adapter)
{
    uint32_t reg = 0u;

    if (Adapter == NULL ||
        AgxwPmgrRead(Adapter, APPLE_PMGR_GPU_GFX, &reg) != 0)
        return FALSE;
    return agxw_pmgr_gfx_is_clocked_active(reg) != 0u;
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
    if (AgxwPmgrGfxIsClockedActive(Adapter)) {
        trace->cpu_control_terminal =
            AgxwAscCpuRead32(Adapter, NTASI_ASC_CPU_CONTROL);
        trace->cpu_status_terminal =
            AgxwAscCpuRead32(Adapter, NTASI_ASC_CPU_STATUS);
        trace->a2i_control_terminal = AgxwAscMailboxControlReadRaw(
            Adapter, ntasi_asc_hw_v4.a2i_control);
        trace->i2a_control_terminal = AgxwAscMailboxControlReadRaw(
            Adapter, ntasi_asc_hw_v4.i2a_control);
        trace->sgx_poke_terminal = READ_REGISTER_ULONG(sgx_poke);
    }
    trace->pmgr_gpx_terminal =
        AgxwPmgrReadForTrace(Adapter, APPLE_PMGR_GPU_GPX);
    trace->pmgr_afr_terminal =
        AgxwPmgrReadForTrace(Adapter, APPLE_PMGR_GPU_AFR);
    trace->pmgr_gfx_terminal =
        AgxwPmgrReadForTrace(Adapter, APPLE_PMGR_GPU_GFX);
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
        if (!adapter->PowerDomainsAcquired || !adapter->GpuPower.active ||
            adapter->GpuPower.recovery_required)
            return (int32_t)STATUS_DEVICE_HARDWARE_ERROR;
        if (AgxwPmgrGfxIsClockedActive(adapter)) {
            sgx_poke = AgxwSgxStartPoke(adapter);
            if (sgx_poke == NULL) {
                return (int32_t)STATUS_DEVICE_HARDWARE_ERROR;
            }
            WRITE_REGISTER_ULONG(sgx_poke, adapter->SgxPokeOriginal);
        }
        adapter->SgxPokeWritten = FALSE;
        RtlZeroMemory(&adapter->AscTransport,
                      sizeof(adapter->AscTransport));
        return 0;
    }

    if (AgxwPmgrGfxIsClockedActive(adapter)) {
        ntasi_asc_cpu_stop(&adapter->AscTransport);
        if (ntasi_asc_cpu_running(&adapter->AscTransport)) {
            return (int32_t)STATUS_DEVICE_HARDWARE_ERROR;
        }
        if (adapter->SgxPokeWritten) {
            sgx_poke = AgxwSgxStartPoke(adapter);
            if (sgx_poke == NULL) {
                return (int32_t)STATUS_DEVICE_HARDWARE_ERROR;
            }
            WRITE_REGISTER_ULONG(sgx_poke, adapter->SgxPokeOriginal);
        }
    }
    adapter->AscCpuStarted = FALSE;
    adapter->SgxPokeWritten = FALSE;
    RtlZeroMemory(&adapter->AscTransport, sizeof(adapter->AscTransport));
    return 0;
}

typedef struct {
    PAGXW_ADAPTER Adapter;
    volatile ULONG *A2i;
    volatile ULONG *I2a;
    ULONG A2iObserved;
    ULONG I2aObserved;
    BOOLEAN StartAttempted;
} AGXW_ASC_RESTART_SYNC;

static BOOLEAN AgxwQuiesceStoppedAscForPowerCycleSynchronized(PVOID Context)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)Context;
    struct ntasi_asc_message discarded;
    ULONG count;

    if (adapter == NULL || adapter->AscCpuStarted)
        return FALSE;
    /* Only touch ASC mailbox MMIO while GFX is clocked ACTIVE (PS_ACTUAL ==
     * ACTIVE, PWG_MODE == OFF, not CLKGATE/PWRGATE); otherwise PMGR auto-PM
     * causes an EL2 synchronous External Abort. */
    if (AgxwPmgrGfxIsClockedActive(adapter)) {
        for (count = 0u; count < 64u; count++) {
            if (!AgxwMailboxReceiveForSilence(adapter, &discarded))
                break;
        }
    }
    /* Hide the power-domain gate from the vector-0 ISR before PMGR gates GFX
     * so AgxwMailboxReceiveForSilence never reads unclocked ASC MMIO. */
    adapter->PowerDomainsAcquired = FALSE;
    adapter->Pmgr = NULL;
    KeMemoryBarrier();
    return TRUE;
}

/* Pulse PMGR DEV_DISABLE + RESET on GFX matching m1n1/aura pmgr_reset_device
 * and Linux apple-pmgr-pwrstate. Only run while PS_ACTUAL is ACTIVE: J316s
 * PMGR rules forbid asserting reset while clocks/power are gated. */
static VOID AgxwPulseGfxReset(PAGXW_ADAPTER Adapter)
{
    struct apple_pmgr_gpu_io io;
    uint32_t reg = 0u;
    uint32_t base = 0u;
    uint32_t cur = 0u;
    uint32_t observed = 0u;
    uint32_t poll;

    if (Adapter == NULL ||
        AgxwPmgrRead(Adapter, APPLE_PMGR_GPU_GFX, &reg) != 0 ||
        agxw_pmgr_gfx_is_clocked_active(reg) == 0u)
        return;
    base = reg & ~(APPLE_PMGR_WAS_CLKGATED | APPLE_PMGR_WAS_PWRGATED |
                   APPLE_PMGR_AUTO_ENABLE | APPLE_PMGR_DEV_DISABLE |
                   APPLE_PMGR_RESET | APPLE_PMGR_PS_RESET);
    if (AgxwPmgrWrite(Adapter, APPLE_PMGR_GPU_GFX,
                      base | APPLE_PMGR_DEV_DISABLE) != 0)
        return;
    for (poll = 0u; poll < 500u; poll++) {
        if (AgxwPmgrRead(Adapter, APPLE_PMGR_GPU_GFX, &cur) != 0)
            break;
        if ((cur & APPLE_PMGR_BUSY) == 0u)
            break;
        KeStallExecutionProcessor(1u);
    }
    (VOID)AgxwPmgrWrite(
        Adapter, APPLE_PMGR_GPU_GFX,
        base | APPLE_PMGR_DEV_DISABLE | APPLE_PMGR_RESET);
    KeStallExecutionProcessor(100u);
    (VOID)AgxwPmgrWrite(
        Adapter, APPLE_PMGR_GPU_GFX,
        base | APPLE_PMGR_DEV_DISABLE);
    KeStallExecutionProcessor(20u);
    (VOID)AgxwPmgrWrite(Adapter, APPLE_PMGR_GPU_GFX, base);
    KeStallExecutionProcessor(50u);
    AgxwPmgrInitializeIo(Adapter, &io);
    (VOID)apple_pmgr_gpu_drive_bounded(
        &io, APPLE_PMGR_GPU_GFX, APPLE_PMGR_PS_ACTIVE,
        AGXW_PMGR_ESCALATED_DRIVE_US, AGXW_PMGR_ESCALATED_INTERVAL_US,
        &observed);
    KeStallExecutionProcessor(100u);
}

/* Drain any unread I2A mailbox words while vector-0 ISR ownership is quiesced
 * (PowerDomainsAcquired == FALSE) and GFX is clocked ACTIVE. */
static VOID AgxwDrainI2aMailboxRaw(
    PAGXW_ADAPTER Adapter, volatile ULONG *I2aControl)
{
    volatile ULONG64 *receive0;
    volatile ULONG64 *receive1;
    ULONG count;

    if (Adapter == NULL || I2aControl == NULL)
        return;
    receive0 = (volatile ULONG64 *)AgxwAscMailboxAddress(
        Adapter, ntasi_asc_hw_v4.i2a_recv0, sizeof(*receive0));
    receive1 = (volatile ULONG64 *)AgxwAscMailboxAddress(
        Adapter, ntasi_asc_hw_v4.i2a_recv1, sizeof(*receive1));
    if (receive0 == NULL || receive1 == NULL)
        return;
    for (count = 0u; count < 64u; count++) {
        ULONG ctl = READ_REGISTER_ULONG(I2aControl);
        if (ctl == UINT32_MAX || (ctl & NTASI_ASC_MBOX_CONTROL_EMPTY) != 0u)
            break;
        (VOID)READ_REGISTER_ULONG64(receive0);
        (VOID)READ_REGISTER_ULONG64(receive1);
        KeMemoryBarrier();
    }
}

/* After stopping ASC, the short initial-boot timeout can roll GFX straight
 * back to PWRGATE, and GFX is a PMGR child of AFR. Activate AFR first, then
 * drive GFX to manual ACTIVE before invoking the boot power journal or SGX. */
static BOOLEAN AgxwHoldRestartGfx(
    struct apple_pmgr_gpu_io *Io, uint32_t *Observed)
{
    uint32_t afr_observed = 0u;
    uint32_t gfx_observed = 0u;

    if (Observed != NULL)
        *Observed = 0u;
    if (apple_pmgr_gpu_drive_bounded(
            Io, APPLE_PMGR_GPU_AFR, APPLE_PMGR_PS_ACTIVE,
            AGXW_PMGR_ESCALATED_DRIVE_US, AGXW_PMGR_ESCALATED_INTERVAL_US,
            &afr_observed) != APPLE_PMGR_TRANSITION_OK) {
        if (Observed != NULL)
            *Observed = afr_observed;
        return FALSE;
    }
    if (apple_pmgr_gpu_drive_bounded(
            Io, APPLE_PMGR_GPU_GFX, APPLE_PMGR_PS_ACTIVE,
            AGXW_PMGR_ESCALATED_DRIVE_US, AGXW_PMGR_ESCALATED_INTERVAL_US,
            &gfx_observed) != APPLE_PMGR_TRANSITION_OK) {
        if (Observed != NULL)
            *Observed = gfx_observed;
        return FALSE;
    }
    if (Observed != NULL)
        *Observed = gfx_observed;
    return agxw_pmgr_gfx_restart_ready(gfx_observed) != 0u;
}

static NTSTATUS AgxwSynchronizeRestart(
    PAGXW_ADAPTER Adapter, PKSYNCHRONIZE_ROUTINE Routine,
    PVOID Context, PBOOLEAN Result);

static BOOLEAN AgxwRestorePowerDomainsSynchronized(PVOID Context)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)Context;

    if (adapter == NULL || !AgxwPmgrGfxIsClockedActive(adapter))
        return FALSE;
    adapter->Pmgr = &adapter->GpuPower;
    adapter->PowerDomainsAcquired = TRUE;
    KeMemoryBarrier();
    return TRUE;
}

static NTSTATUS AgxwPowerCycleGpuDomainsForTdr(PAGXW_ADAPTER Adapter)
{
    struct apple_pmgr_gpu_io io;
    uint32_t observed = 0u;
    int down_rc;
    int result;

    /* GFX is about to cycle off. Never preserve a stale poke latch or call
     * apple_pmgr_gpu_power_down (whose 100 us rollback re-enables AUTO_ENABLE
     * and races with our reset). Drive PWRGATE directly with bounded 40 ms
     * polling. */
    Adapter->SgxPokeWritten = FALSE;
    RtlZeroMemory(&Adapter->GpuPower, sizeof(Adapter->GpuPower));
    RtlZeroMemory(&Adapter->GpuPowerTrace, sizeof(Adapter->GpuPowerTrace));
    AgxwPmgrInitializeIo(Adapter, &io);

    down_rc = apple_pmgr_gpu_drive_bounded(
        &io, APPLE_PMGR_GPU_GFX, APPLE_PMGR_PS_PWRGATE,
        AGXW_PMGR_ESCALATED_DRIVE_US, AGXW_PMGR_ESCALATED_INTERVAL_US,
        &observed);
    if (down_rc != APPLE_PMGR_TRANSITION_OK) {
        /* Only pulse DEV_DISABLE + RESET while GFX PS_ACTUAL is ACTIVE. */
        if (!AgxwPmgrGfxIsClockedActive(Adapter)) {
            (VOID)apple_pmgr_gpu_drive_bounded(
                &io, APPLE_PMGR_GPU_GFX, APPLE_PMGR_PS_ACTIVE,
                AGXW_PMGR_ESCALATED_DRIVE_US, AGXW_PMGR_ESCALATED_INTERVAL_US,
                &observed);
        }
        if (AgxwPmgrGfxIsClockedActive(Adapter))
            AgxwPulseGfxReset(Adapter);
        down_rc = apple_pmgr_gpu_drive_bounded(
            &io, APPLE_PMGR_GPU_GFX, APPLE_PMGR_PS_PWRGATE,
            AGXW_PMGR_ESCALATED_DRIVE_US, AGXW_PMGR_ESCALATED_INTERVAL_US,
            &observed);
        if (down_rc != APPLE_PMGR_TRANSITION_OK) {
            Adapter->GpuPower.recovery_required = true;
            Adapter->GpuPowerTrace.step = 0x2401u;
            Adapter->GpuPowerTrace.observed = observed;
            Adapter->GpuPowerTrace.rc = down_rc;
            DbgPrintEx(
                DPFLTR_IHVVIDEO_ID, DPFLTR_ERROR_LEVEL,
                "AppleAgxWddm: TDR PMGR GFX power-down failed "
                "down_rc=%d observed=%08lx\n",
                down_rc, (ULONG)observed);
            return STATUS_IO_TIMEOUT;
        }
    }
    if ((io.flags & APPLE_PMGR_GPU_IO_AFR_SHARED) == 0u) {
        down_rc = apple_pmgr_gpu_drive_bounded(
            &io, APPLE_PMGR_GPU_AFR, APPLE_PMGR_PS_PWRGATE,
            AGXW_PMGR_ESCALATED_DRIVE_US, AGXW_PMGR_ESCALATED_INTERVAL_US,
            &observed);
        if (down_rc != APPLE_PMGR_TRANSITION_OK) {
            Adapter->GpuPower.recovery_required = true;
            Adapter->GpuPowerTrace.step = 0x2402u;
            Adapter->GpuPowerTrace.observed = observed;
            Adapter->GpuPowerTrace.rc = down_rc;
            DbgPrintEx(
                DPFLTR_IHVVIDEO_ID, DPFLTR_ERROR_LEVEL,
                "AppleAgxWddm: TDR PMGR AFR power-down failed "
                "down_rc=%d observed=%08lx\n",
                down_rc, (ULONG)observed);
            return STATUS_IO_TIMEOUT;
        }
    }

    /* Hold GFX power-gated long enough for internal power rails, ASC wrap,
     * and both mailbox FIFO reset latches to discharge cleanly. */
    KeStallExecutionProcessor(2000u);

    if (!AgxwHoldRestartGfx(&io, &observed)) {
        if (AgxwPmgrGfxIsClockedActive(Adapter))
            AgxwPulseGfxReset(Adapter);
        if (apple_pmgr_gpu_drive_bounded(
                &io, APPLE_PMGR_GPU_GFX, APPLE_PMGR_PS_PWRGATE,
                AGXW_PMGR_ESCALATED_DRIVE_US, AGXW_PMGR_ESCALATED_INTERVAL_US,
                &observed) == APPLE_PMGR_TRANSITION_OK) {
            KeStallExecutionProcessor(2000u);
        }
        if (!AgxwHoldRestartGfx(&io, &observed)) {
            Adapter->GpuPower.recovery_required = true;
            Adapter->GpuPowerTrace.step = 0x2403u;
            Adapter->GpuPowerTrace.observed = observed;
            Adapter->GpuPowerTrace.rc = APPLE_PMGR_TRANSITION_TIMEOUT;
            DbgPrintEx(
                DPFLTR_IHVVIDEO_ID, DPFLTR_ERROR_LEVEL,
                "AppleAgxWddm: TDR PMGR restart hold failed "
                "observed=%08lx\n",
                (ULONG)observed);
            return STATUS_IO_TIMEOUT;
        }
    }

    result = apple_pmgr_gpu_power_up_traced(
        &io, &Adapter->GpuPower, &Adapter->GpuPowerTrace);
    if (result == APPLE_PMGR_TRANSITION_TIMEOUT ||
        result == APPLE_PMGR_TRANSITION_RECOVERY_REQUIRED) {
        int gfx_rc;

        RtlZeroMemory(&Adapter->GpuPower, sizeof(Adapter->GpuPower));
        if ((io.flags & APPLE_PMGR_GPU_IO_AFR_SHARED) == 0u) {
            (VOID)apple_pmgr_gpu_drive_bounded(
                &io, APPLE_PMGR_GPU_AFR, APPLE_PMGR_PS_ACTIVE,
                AGXW_PMGR_ESCALATED_DRIVE_US, AGXW_PMGR_ESCALATED_INTERVAL_US,
                &observed);
        }
        gfx_rc = apple_pmgr_gpu_drive_bounded(
            &io, APPLE_PMGR_GPU_GFX, APPLE_PMGR_PS_ACTIVE,
            AGXW_PMGR_ESCALATED_DRIVE_US, AGXW_PMGR_ESCALATED_INTERVAL_US,
            &observed);
        if (gfx_rc != APPLE_PMGR_TRANSITION_OK) {
            if (AgxwPmgrGfxIsClockedActive(Adapter))
                AgxwPulseGfxReset(Adapter);
            if (apple_pmgr_gpu_drive_bounded(
                    &io, APPLE_PMGR_GPU_GFX, APPLE_PMGR_PS_PWRGATE,
                    AGXW_PMGR_ESCALATED_DRIVE_US,
                    AGXW_PMGR_ESCALATED_INTERVAL_US,
                    &observed) == APPLE_PMGR_TRANSITION_OK) {
                KeStallExecutionProcessor(1000u);
                (VOID)apple_pmgr_gpu_drive_bounded(
                    &io, APPLE_PMGR_GPU_GFX, APPLE_PMGR_PS_ACTIVE,
                    AGXW_PMGR_ESCALATED_DRIVE_US,
                    AGXW_PMGR_ESCALATED_INTERVAL_US, &observed);
            }
        }
        result = apple_pmgr_gpu_power_up_traced(
            &io, &Adapter->GpuPower, &Adapter->GpuPowerTrace);
        if (result == APPLE_PMGR_TRANSITION_OK) {
            Adapter->GpuPower.active = true;
            Adapter->GpuPower.recovery_required = false;
        }
    }
    if (result != APPLE_PMGR_TRANSITION_OK ||
        !AgxwPmgrGfxIsClockedActive(Adapter)) {
        if (AgxwPmgrGfxIsClockedActive(Adapter) &&
            (Adapter->GpuPower.active || Adapter->GpuPower.recovery_required)) {
            BOOLEAN restored = FALSE;
            (VOID)AgxwSynchronizeRestart(
                Adapter, AgxwRestorePowerDomainsSynchronized, Adapter,
                &restored);
        } else {
            Adapter->Pmgr = NULL;
            Adapter->PowerDomainsAcquired = FALSE;
            Adapter->GpuPower.active = false;
            Adapter->GpuPower.recovery_required = true;
        }
        DbgPrintEx(
            DPFLTR_IHVVIDEO_ID, DPFLTR_ERROR_LEVEL,
            "AppleAgxWddm: TDR PMGR GFX power-up failed rc=%d step=%lu "
            "observed=%08lx\n",
            result, (ULONG)Adapter->GpuPowerTrace.step,
            (ULONG)Adapter->GpuPowerTrace.observed);
        return result != APPLE_PMGR_TRANSITION_OK ?
            AgxwPmgrStatus(result) : STATUS_DEVICE_HARDWARE_ERROR;
    }
    Adapter->GpuPower.active = true;
    Adapter->GpuPower.recovery_required = false;
    KeStallExecutionProcessor(100u);
    return STATUS_SUCCESS;
}

/* While vector zero is excluded, only the host can drain I2A.
 * A2I must empty as a result of reset. Never accept a dead aperture. */
static BOOLEAN AgxwRestartMailboxReady(
    PAGXW_ADAPTER Adapter, volatile ULONG *A2i, volatile ULONG *I2a)
{
    ULONG tx;
    ULONG rx;

    AgxwDrainI2aMailboxRaw(Adapter, I2a);
    tx = READ_REGISTER_ULONG(A2i);
    rx = READ_REGISTER_ULONG(I2a);
    return tx != UINT32_MAX && rx != UINT32_MAX &&
        (tx & rx & NTASI_ASC_MBOX_CONTROL_EMPTY) != 0u;
}

static BOOLEAN AgxwEnsureMailboxEmptyAfterPowerCycle(
    PAGXW_ADAPTER Adapter, volatile ULONG *A2iControl,
    volatile ULONG *I2aControl)
{
    struct apple_pmgr_gpu_io io;
    uint32_t observed = 0u;
    ULONG attempt;

    if (Adapter == NULL || A2iControl == NULL || I2aControl == NULL)
        return FALSE;
    AgxwPmgrInitializeIo(Adapter, &io);
    for (attempt = 0u; attempt < 3u; ++attempt) {
        if (attempt == 1u)
            AgxwPulseGfxReset(Adapter);
        if (attempt == 2u) {
            if (apple_pmgr_gpu_drive_bounded(
                    &io, APPLE_PMGR_GPU_GFX, APPLE_PMGR_PS_PWRGATE,
                    AGXW_PMGR_ESCALATED_DRIVE_US,
                    AGXW_PMGR_ESCALATED_INTERVAL_US,
                    &observed) != APPLE_PMGR_TRANSITION_OK)
                break;
            KeStallExecutionProcessor(2000u);
        }
        if (!AgxwHoldRestartGfx(&io, &observed))
            break;
        /* Mailbox reset can trail the PMGR ACTIVE indication. */
        for (ULONG poll = 0u; poll < 100u; ++poll) {
            KeStallExecutionProcessor(10u);
            if (!agxw_pmgr_gfx_restart_ready(
                    AgxwPmgrReadForTrace(Adapter, APPLE_PMGR_GPU_GFX)))
                break;
            if (AgxwRestartMailboxReady(Adapter, A2iControl, I2aControl))
                return TRUE;
        }
    }
    Adapter->GpuPower.active = false;
    Adapter->GpuPower.recovery_required = true;
    return FALSE;
}

/* Vector zero owns both RECV registers, including while ASC is stopped.
 * Re-publish PowerDomainsAcquired and receive ownership in the same interrupt
 * exclusion interval as START so the first HELLO cannot be lost. */
static BOOLEAN AgxwStartRetainedAscSynchronized(PVOID Context)
{
    AGXW_ASC_RESTART_SYNC *sync = (AGXW_ASC_RESTART_SYNC *)Context;
    PAGXW_ADAPTER adapter = sync->Adapter;
    struct ntasi_asc_message discarded;
    ULONG count;

    adapter->Pmgr = &adapter->GpuPower;
    adapter->PowerDomainsAcquired = TRUE;
    KeMemoryBarrier();
    for (count = 0u; count < 64u; count++) {
        if (!AgxwMailboxReceiveForSilence(adapter, &discarded))
            break;
    }
    sync->A2iObserved = READ_REGISTER_ULONG(sync->A2i);
    sync->I2aObserved = READ_REGISTER_ULONG(sync->I2a);
    if (adapter->AscCpuStarted ||
        !InterlockedCompareExchange(&adapter->MailboxQuiescing, 0, 0) ||
        sync->A2iObserved == UINT32_MAX || sync->I2aObserved == UINT32_MAX ||
        (sync->A2iObserved & NTASI_ASC_MBOX_CONTROL_EMPTY) == 0u ||
        (sync->I2aObserved & NTASI_ASC_MBOX_CONTROL_EMPTY) == 0u)
        return FALSE;
    sync->StartAttempted = TRUE;
    (VOID)InterlockedExchange(&adapter->TdrInPlaceRecoveryStage,
                              AGXW_TDR_RECOVERY_STAGE_ASC_START);
    ntasi_asc_cpu_start(&adapter->AscTransport);
    if (!ntasi_asc_cpu_running(&adapter->AscTransport)) {
        ntasi_asc_cpu_stop(&adapter->AscTransport);
        return FALSE;
    }
    adapter->AscCpuStarted = TRUE;
    (VOID)InterlockedExchange(&adapter->MailboxOverflow, 0);
    (VOID)InterlockedExchange(&adapter->MailboxPoisoned, 0);
    return TRUE;
}

/* A VSync producer can briefly own the try-only interrupt mutex. Bound
 * contention retries and never repeat a callback that touched hardware. */
typedef struct {
    PKSYNCHRONIZE_ROUTINE Routine;
    PVOID Context;
    BOOLEAN Ran;
} AGXW_RESTART_CALL;

static BOOLEAN AgxwRunRestartCall(PVOID Context)
{
    AGXW_RESTART_CALL *call = (AGXW_RESTART_CALL *)Context;

    call->Ran = TRUE;
    return call->Routine(call->Context);
}

static NTSTATUS AgxwSynchronizeRestart(
    PAGXW_ADAPTER Adapter, PKSYNCHRONIZE_ROUTINE Routine,
    PVOID Context, PBOOLEAN Result)
{
    AGXW_RESTART_CALL call = { Routine, Context, FALSE };
    ULONG attempt;
    NTSTATUS status;

    for (attempt = 0u; ; ++attempt) {
        status = AgxwSynchronizeDxgkInterrupt(
            Adapter, AgxwRunRestartCall, &call, 0u, Result);
        if (status != STATUS_DEVICE_BUSY || call.Ran ||
            Adapter->Stopping || attempt >= 15u)
            return status;
        KeStallExecutionProcessor(20u);
    }
}

_Use_decl_annotations_
NTSTATUS AgxwRestartAscCpuRetained(PAGXW_ADAPTER Adapter)
{
    AGXW_ASC_RESTART_SYNC sync;
    volatile ULONG *sgx_poke;
    BOOLEAN quiesced = FALSE;
    BOOLEAN started = FALSE;
    NTSTATUS status;

    if (Adapter == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL ||
        !Adapter->PowerDomainsAcquired || !Adapter->GpuPower.active ||
        Adapter->GpuPower.recovery_required ||
        !Adapter->RtkitInitialized || Adapter->FirmwareBooted ||
        Adapter->AscCpuStarted ||
        InterlockedCompareExchange(
            &Adapter->TdrDmaQuiesced, 0, 0) == 0 ||
        (sgx_poke = AgxwSgxStartPoke(Adapter)) == NULL)
        return STATUS_INVALID_DEVICE_STATE;

    /* Keep the initialized transport intact while the stopped-ASC ISR
     * still needs its MMIO accessors to deassert the mailbox line. Only touch
     * ASC registers while PMGR GFX is genuinely clocked active. */
    if (Adapter->AscTransport.hw != &ntasi_asc_hw_v4 ||
        (AgxwPmgrGfxIsClockedActive(Adapter) &&
         ntasi_asc_cpu_running(&Adapter->AscTransport)))
        return STATUS_INVALID_DEVICE_STATE;
    Adapter->MailboxReplayActive = FALSE;
    Adapter->MailboxReplayConsumed = FALSE;
    RtlZeroMemory(&Adapter->MailboxReplayMessage,
                  sizeof(Adapter->MailboxReplayMessage));
    (VOID)InterlockedExchange(&Adapter->MailboxRingHead, 0);
    (VOID)InterlockedExchange(&Adapter->MailboxRingTail, 0);
    (VOID)InterlockedExchange(&Adapter->ApplicationRingHead, 0);
    (VOID)InterlockedExchange(&Adapter->ApplicationRingTail, 0);
    RtlZeroMemory(&sync, sizeof(sync));
    sync.Adapter = Adapter;
    sync.A2i = (volatile ULONG *)AgxwAscMailboxAddress(
        Adapter, ntasi_asc_hw_v4.a2i_control, sizeof(ULONG));
    sync.I2a = (volatile ULONG *)AgxwAscMailboxAddress(
        Adapter, ntasi_asc_hw_v4.i2a_control, sizeof(ULONG));
    if (sync.A2i == NULL || sync.I2a == NULL)
        return STATUS_DEVICE_CONFIGURATION_ERROR;

    /* Record only always-on PMGR registers before power-cycling GFX.
     * APPLE_PMGR_AUTO_ENABLE may have clock/power-gated GFX before TDR runs, so
     * any SGX/ASC read prior to AgxwPowerCycleGpuDomainsForTdr risks an EL2
     * External Abort. */
    RtlZeroMemory(&Adapter->AscBootTrace, sizeof(Adapter->AscBootTrace));
    Adapter->AscBootTrace.magic = AGXW_ASC_BOOT_TRACE_MAGIC;
    Adapter->AscBootTrace.version = AGXW_ASC_BOOT_TRACE_VERSION;
    Adapter->AscBootTrace.struct_size =
        (uint32_t)sizeof(Adapter->AscBootTrace);
    Adapter->AscBootTrace.pmgr_gpx_before =
        AgxwPmgrReadForTrace(Adapter, APPLE_PMGR_GPU_GPX);
    Adapter->AscBootTrace.pmgr_afr_before =
        AgxwPmgrReadForTrace(Adapter, APPLE_PMGR_GPU_AFR);
    Adapter->AscBootTrace.pmgr_gfx_before =
        AgxwPmgrReadForTrace(Adapter, APPLE_PMGR_GPU_GFX);
    Adapter->AscBootTrace.sample_flags = AGXW_ASC_BOOT_TRACE_FLAG_PRE_RELEASE;
    KeMemoryBarrier();
    Adapter->AscBootTrace.valid = 1u;

    /* Clearing and re-setting CPU_CONTROL.START alone cannot drain an
     * unconsumed A2I doorbell left by a hung IOP or cold-boot AGX firmware
     * into a fresh UAT/RTKit epoch. Gate and re-activate PMGR GFX (the same
     * sequence proven on PnP restart) so ASC and both mailbox FIFOs reset. */
    status = AgxwSynchronizeRestart(
        Adapter, AgxwQuiesceStoppedAscForPowerCycleSynchronized, Adapter,
        &quiesced);
    if (!NT_SUCCESS(status))
        return status;
    if (!quiesced)
        return STATUS_INVALID_DEVICE_STATE;

    (VOID)InterlockedExchange(&Adapter->TdrInPlaceRecoveryStage,
                              AGXW_TDR_RECOVERY_STAGE_ASC_POWER_CYCLE);
    status = AgxwPowerCycleGpuDomainsForTdr(Adapter);
    if (!NT_SUCCESS(status)) {
        /* Never read SGX/ASC MMIO if GFX remained power-gated; PMGR is always
         * clocked so record the PMGR state and GpuPowerTrace safely. */
        if (AgxwPmgrGfxIsClockedActive(Adapter)) {
            AgxwAscBootTraceCapturePostRelease(Adapter, sgx_poke);
            AgxwAscBootTraceCaptureTerminal(Adapter);
        } else {
            Adapter->AscBootTrace.pmgr_afr_terminal =
                AgxwPmgrReadForTrace(Adapter, APPLE_PMGR_GPU_AFR);
            Adapter->AscBootTrace.pmgr_gfx_terminal =
                AgxwPmgrReadForTrace(Adapter, APPLE_PMGR_GPU_GFX);
            Adapter->AscBootTrace.cpu_status_terminal =
                Adapter->GpuPowerTrace.step;
            Adapter->AscBootTrace.reserved_tail =
                Adapter->GpuPowerTrace.observed;
            Adapter->AscBootTrace.sample_flags |=
                AGXW_ASC_BOOT_TRACE_FLAG_BOOT_TERMINAL;
            KeMemoryBarrier();
            Adapter->AscBootTrace.valid = 1u;
        }
        if (Adapter->PhysicalDeviceObject != NULL)
            AgxwWriteAscBootTrace(Adapter->PhysicalDeviceObject,
                                  &Adapter->AscBootTrace);
        return status;
    }

    (VOID)InterlockedExchange(&Adapter->TdrInPlaceRecoveryStage,
                              AGXW_TDR_RECOVERY_STAGE_ASC_MAILBOX_DRAIN);
    if (!AgxwEnsureMailboxEmptyAfterPowerCycle(Adapter, sync.A2i, sync.I2a)) {
        Adapter->AscBootTrace.pmgr_afr_terminal =
            AgxwPmgrReadForTrace(Adapter, APPLE_PMGR_GPU_AFR);
        Adapter->AscBootTrace.pmgr_gfx_terminal =
            AgxwPmgrReadForTrace(Adapter, APPLE_PMGR_GPU_GFX);
        if (AgxwPmgrGfxIsClockedActive(Adapter)) {
            Adapter->AscBootTrace.a2i_control_terminal =
                AgxwAscMailboxControlReadRaw(
                    Adapter, ntasi_asc_hw_v4.a2i_control);
            Adapter->AscBootTrace.i2a_control_terminal =
                AgxwAscMailboxControlReadRaw(
                    Adapter, ntasi_asc_hw_v4.i2a_control);
        }
        Adapter->AscBootTrace.sample_flags |=
            AGXW_ASC_BOOT_TRACE_FLAG_BOOT_TERMINAL;
        KeMemoryBarrier();
        Adapter->AscBootTrace.valid = 1u;
        if (Adapter->PhysicalDeviceObject != NULL)
            AgxwWriteAscBootTrace(Adapter->PhysicalDeviceObject,
                                  &Adapter->AscBootTrace);
        if (AgxwPmgrGfxIsClockedActive(Adapter)) {
            BOOLEAN restored = FALSE;
            (VOID)AgxwSynchronizeRestart(
                Adapter, AgxwRestorePowerDomainsSynchronized, Adapter,
                &restored);
            if (!restored) {
                Adapter->Pmgr = NULL;
                Adapter->PowerDomainsAcquired = FALSE;
                Adapter->GpuPower.active = false;
                Adapter->GpuPower.recovery_required = true;
            }
        } else {
            Adapter->Pmgr = NULL;
            Adapter->PowerDomainsAcquired = FALSE;
            Adapter->GpuPower.active = false;
            Adapter->GpuPower.recovery_required = true;
        }
        return STATUS_DEVICE_HARDWARE_ERROR;
    }
    if (!AgxwPmgrGfxIsClockedActive(Adapter)) {
        Adapter->Pmgr = NULL;
        Adapter->PowerDomainsAcquired = FALSE;
        Adapter->GpuPower.active = false;
        Adapter->GpuPower.recovery_required = true;
        return STATUS_DEVICE_HARDWARE_ERROR;
    }
    Adapter->AscBootTrace.cpu_control_before =
        AgxwAscCpuRead32(Adapter, NTASI_ASC_CPU_CONTROL);
    Adapter->AscBootTrace.cpu_status_before =
        AgxwAscCpuRead32(Adapter, NTASI_ASC_CPU_STATUS);
    Adapter->AscBootTrace.a2i_control_before = AgxwAscMailboxControlReadRaw(
        Adapter, ntasi_asc_hw_v4.a2i_control);
    Adapter->AscBootTrace.i2a_control_before = AgxwAscMailboxControlReadRaw(
        Adapter, ntasi_asc_hw_v4.i2a_control);
    Adapter->AscBootTrace.sgx_poke_before = READ_REGISTER_ULONG(sgx_poke);
    if (ntasi_asc_cpu_running(&Adapter->AscTransport))
        ntasi_asc_cpu_stop(&Adapter->AscTransport);

    WRITE_REGISTER_ULONG(sgx_poke, AGXW_SGX_START_POKE_VALUE);
    Adapter->SgxPokeWritten = TRUE;

    (VOID)InterlockedExchange(&Adapter->TdrInPlaceRecoveryStage,
                              AGXW_TDR_RECOVERY_STAGE_ASC_MAILBOX_PROOF);
    status = AgxwSynchronizeRestart(
        Adapter, AgxwStartRetainedAscSynchronized, &sync, &started);
    if (!NT_SUCCESS(status)) {
        if (AgxwPmgrGfxIsClockedActive(Adapter)) {
            BOOLEAN restored = FALSE;
            (VOID)AgxwSynchronizeRestart(
                Adapter, AgxwRestorePowerDomainsSynchronized, Adapter,
                &restored);
            if (!restored) {
                Adapter->Pmgr = NULL;
                Adapter->PowerDomainsAcquired = FALSE;
                Adapter->GpuPower.active = false;
                Adapter->GpuPower.recovery_required = true;
            } else {
                AgxwAscBootTraceCapturePostRelease(Adapter, sgx_poke);
                AgxwAscBootTraceCaptureTerminal(Adapter);
            }
        } else {
            Adapter->Pmgr = NULL;
            Adapter->PowerDomainsAcquired = FALSE;
            Adapter->GpuPower.active = false;
            Adapter->GpuPower.recovery_required = true;
        }
        if (Adapter->PhysicalDeviceObject != NULL)
            AgxwWriteAscBootTrace(Adapter->PhysicalDeviceObject,
                                  &Adapter->AscBootTrace);
        return status;
    }
    AgxwAscBootTraceCapturePostRelease(Adapter, sgx_poke);
    if (!started) {
        AgxwAscBootTraceCaptureTerminal(Adapter);
        if (Adapter->PhysicalDeviceObject != NULL)
            AgxwWriteAscBootTrace(Adapter->PhysicalDeviceObject,
                                  &Adapter->AscBootTrace);
        DbgPrintEx(
            DPFLTR_IHVVIDEO_ID, DPFLTR_ERROR_LEVEL,
            "AppleAgxWddm: TDR ASC restart refused a2i=%08lx i2a=%08lx "
            "start_attempted=%u\n",
            sync.A2iObserved, sync.I2aObserved,
            sync.StartAttempted ? 1u : 0u);
    }
    return started ? STATUS_SUCCESS : STATUS_DEVICE_HARDWARE_ERROR;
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
