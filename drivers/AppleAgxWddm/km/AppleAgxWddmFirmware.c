/* SPDX-License-Identifier: MIT */
/*
 * Owned G14X/13.5 firmware handoff for AppleAgxWddm.
 *
 * This is a WDM/dxgkrnl platform binding over the same portable graph,
 * HwDataB iomap, heap, RTKit, command-message and PMGR cores used by the
 * proven AppleAgxGpu path.  No UAT mapping is released until RTKit has
 * acknowledged quiescence; a failed quiesce retains the complete graph.
 */

#include "AppleAgxWddm.h"

#define AGXW_FW_ALLOCATION_TAG 'AFWA'
#define AGXW_FW_IOMAP_TAG 'IFWA'
#define AGXW_FW_HEAP_TAG 'HFWA'

_Static_assert(sizeof(struct ntasi_agx_initdata_g13_v13_5_addresses) ==
                   sizeof(struct ntasi_agx_initdata_g14x_v13_5_addresses),
               "G13 and G14X initdata address records must stay layout-identical");

static BOOLEAN AgxwFirmwareIsG13(PAGXW_ADAPTER Adapter)
{
    return Adapter != NULL &&
           Adapter->Identity.gpu_generation == AGXW_T6000_GPU_GENERATION;
}

static size_t AgxwFirmwareHwDataASize(PAGXW_ADAPTER Adapter)
{
    return AgxwFirmwareIsG13(Adapter)
               ? NTASI_AGX_INITDATA_G13_V13_5_HWDATA_A_SIZE
               : NTASI_AGX_INITDATA_G14X_V13_5_HWDATA_A_SIZE;
}

static size_t AgxwFirmwareHwDataBSize(PAGXW_ADAPTER Adapter)
{
    return AgxwFirmwareIsG13(Adapter)
               ? NTASI_AGX_INITDATA_G13_V13_5_HWDATA_B_SIZE
               : NTASI_AGX_INITDATA_G14X_V13_5_HWDATA_B_SIZE;
}

static size_t AgxwFirmwareGlobalsSize(PAGXW_ADAPTER Adapter)
{
    return AgxwFirmwareIsG13(Adapter)
               ? NTASI_AGX_INITDATA_G13_V13_5_GLOBALS_SIZE
               : NTASI_AGX_INITDATA_G14X_V13_5_GLOBALS_SIZE;
}

static VOID AgxwFirmwarePagesRelease(
    PAGXW_ADAPTER Adapter, PAGXW_KERNEL_ALLOCATION Allocation)
{
    AgxwBackingPoolReleaseKernel(Adapter, Allocation);
}

static NTSTATUS AgxwFirmwarePagesAllocate(
    PAGXW_ADAPTER Adapter, SIZE_T Size, BOOLEAN Cached,
    PAGXW_KERNEL_ALLOCATION Allocation)
{
    return AgxwBackingPoolAllocateKernel(
        Adapter, Size, Cached ? MmCached : MmNonCached, Allocation);
}

static AGXW_KERNEL_PROTECTION AgxwInitdataProtection(
    enum ntasi_agx_initdata_allocation_access Access)
{
    switch (Access) {
    case NTASI_AGX_INITDATA_ACCESS_FW_PRIVATE_RW:
        return AgxwKernelFwPrivateRw;
    case NTASI_AGX_INITDATA_ACCESS_FW_SHARED_RW:
        return AgxwKernelFwSharedRw;
    case NTASI_AGX_INITDATA_ACCESS_FW_SHARED_RO:
        return AgxwKernelFwSharedRo;
    case NTASI_AGX_INITDATA_ACCESS_BUFFER_MGR_DUAL:
        return AgxwKernelGpuSharedRw;
    default:
        return AgxwKernelProtectionCount;
    }
}

static BOOLEAN AgxwInitdataRecordReady(
    const struct ntasi_agx_initdata_allocation *Planned,
    PAGXW_INITDATA_ALLOCATION Record)
{
    BOOLEAN dual;
    SIZE_T expected_pages;

    if (Planned == NULL || Record == NULL || Planned->map_size == 0u ||
        (Planned->map_size & (NTASI_AGX_UAT_PAGE_SIZE - 1u)) != 0u ||
        Planned->dva == 0u ||
        (uint64_t)Planned->map_size > UINT64_MAX - Planned->dva) {
        return FALSE;
    }
    dual = Planned->access == NTASI_AGX_INITDATA_ACCESS_BUFFER_MGR_DUAL;
    if (dual && (Planned->secondary_dva == 0u ||
                 (uint64_t)Planned->map_size >
                     UINT64_MAX - Planned->secondary_dva)) {
        return FALSE;
    }
    expected_pages = Planned->map_size / NTASI_AGX_UAT_PAGE_SIZE;
    return expected_pages != 0u && Record->Backing.Mdl != NULL &&
           Record->Backing.CpuAddress != NULL &&
           Record->Backing.PhysicalPages != NULL &&
           Record->Backing.Size == Planned->map_size &&
           Record->Backing.PageCount == expected_pages &&
           Record->PrimaryDva == Planned->dva &&
           Record->SecondaryDva == Planned->secondary_dva &&
           Record->PrimaryMapped && Record->SecondaryMapped == dual;
}

static NTSTATUS AgxwFirmwareMmioRelease(PAGXW_ADAPTER Adapter)
{
    NTSTATUS result = STATUS_SUCCESS;
    uint32_t live = 0;
    uint32_t index;

    for (index = RTL_NUMBER_OF(Adapter->MmioMappings); index > 0u;
         index--) {
        PAGXW_MMIO_MAPPING record = &Adapter->MmioMappings[index - 1u];
        NTSTATUS status;

        if (!record->InUse) {
            continue;
        }
        status = AgxwKernelUatUnmapPages(
            Adapter, record->Dva, record->PageCount);
        if (NT_SUCCESS(status)) {
            RtlZeroMemory(record, sizeof(*record));
        } else {
            live++;
            if (NT_SUCCESS(result)) {
                result = status;
            }
        }
    }
    Adapter->MmioMappingCount = live;
    return result;
}

static NTSTATUS AgxwFirmwareInitdataRelease(PAGXW_ADAPTER Adapter)
{
    NTSTATUS result = STATUS_SUCCESS;
    uint32_t retained = 0;
    uint32_t index;

    Adapter->InitdataGraphReady = FALSE;
    Adapter->InitdataPublished = FALSE;
    Adapter->DeviceControlChannelReady = FALSE;
    RtlZeroMemory(&Adapter->DeviceControlChannel,
                  sizeof(Adapter->DeviceControlChannel));
    Adapter->EventChannelReady = FALSE;
    RtlZeroMemory(&Adapter->EventChannel,
                  sizeof(Adapter->EventChannel));
    Adapter->AuxiliaryRxChannelsReady = FALSE;
    RtlZeroMemory(Adapter->AuxiliaryRxChannels,
                  sizeof(Adapter->AuxiliaryRxChannels));
    for (index = Adapter->InitdataAllocationCount; index > 0u; index--) {
        PAGXW_INITDATA_ALLOCATION record =
            &Adapter->InitdataAllocations[index - 1u];
        NTSTATUS status;

        if (record->SecondaryMapped) {
            status = AgxwKernelUatUnmapPages(
                Adapter, record->SecondaryDva, record->Backing.PageCount);
            if (NT_SUCCESS(status)) {
                record->SecondaryMapped = FALSE;
            } else if (NT_SUCCESS(result)) {
                result = status;
            }
        }
        if (record->PrimaryMapped) {
            status = AgxwKernelUatUnmapPages(
                Adapter, record->PrimaryDva, record->Backing.PageCount);
            if (NT_SUCCESS(status)) {
                record->PrimaryMapped = FALSE;
            } else if (NT_SUCCESS(result)) {
                result = status;
            }
        }
        if (!record->PrimaryMapped && !record->SecondaryMapped &&
            record->Backing.Mdl != NULL) {
            AgxwFirmwarePagesRelease(Adapter, &record->Backing);
            RtlZeroMemory(record, sizeof(*record));
        }
        if (record->Backing.Mdl != NULL && index > retained) {
            retained = index;
        }
    }
    Adapter->InitdataAllocationCount = retained;
    if (retained == 0u) {
        RtlZeroMemory(&Adapter->InitdataPlan,
                      sizeof(Adapter->InitdataPlan));
        RtlZeroMemory(&Adapter->InitdataAddresses,
                      sizeof(Adapter->InitdataAddresses));
    }
    if (!NT_SUCCESS(result)) {
        return result;
    }
    return AgxwFirmwareMmioRelease(Adapter);
}

static NTSTATUS AgxwFirmwareQueueDeviceControl(PAGXW_ADAPTER Adapter)
{
    struct ntasi_agx_initdata_g14x_v13_5_channel_layout layout;
    PAGXW_INITDATA_ALLOCATION private_record;
    PAGXW_INITDATA_ALLOCATION shared_record;
    const struct ntasi_agx_initdata_channel_layout_entry *channel;
    const struct ntasi_agx_initdata_channel_layout_entry *event_channel;
    const struct ntasi_agx_initdata_channel_layout_entry *aux_channel;
    volatile LONG *read_pointer;
    volatile LONG *write_pointer;
    uint8_t *message;
    size_t message_length;
    uint32_t aux_index;
    uint32_t subchannel;
    int result;

    Adapter->DeviceControlChannelReady = FALSE;
    RtlZeroMemory(&Adapter->DeviceControlChannel,
                  sizeof(Adapter->DeviceControlChannel));
    Adapter->EventChannelReady = FALSE;
    RtlZeroMemory(&Adapter->EventChannel,
                  sizeof(Adapter->EventChannel));
    Adapter->AuxiliaryRxChannelsReady = FALSE;
    RtlZeroMemory(Adapter->AuxiliaryRxChannels,
                  sizeof(Adapter->AuxiliaryRxChannels));
    result = ntasi_agx_initdata_g14x_v13_5_channel_layout_make(&layout);
    if (result != NTASI_AGX_INITDATA_G14X_V13_5_OK) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    private_record = &Adapter->InitdataAllocations[
        NTASI_AGX_INITDATA_ALLOC_CHANNEL_PRIVATE];
    shared_record = &Adapter->InitdataAllocations[
        NTASI_AGX_INITDATA_ALLOC_CHANNEL_SHARED];
    channel = &layout.channels[NTASI_AGX_INITDATA_CHAN_DEVCTRL];
    event_channel = &layout.channels[NTASI_AGX_INITDATA_CHAN_EVENT];
    if (private_record->Backing.CpuAddress == NULL ||
        private_record->Backing.Mdl == NULL ||
        shared_record->Backing.CpuAddress == NULL ||
        shared_record->Backing.Mdl == NULL ||
        !shared_record->PrimaryMapped ||
        shared_record->Backing.CacheType != MmNonCached ||
        channel->ring_access != NTASI_AGX_INITDATA_CHANNEL_RING_PRIVATE ||
        channel->ring_offset > private_record->Backing.Size ||
        channel->ring_size >
            private_record->Backing.Size - channel->ring_offset ||
        channel->state_offset > shared_record->Backing.Size ||
        NTASI_AGX_CHANSTATE_WPTR + sizeof(*write_pointer) >
            shared_record->Backing.Size - channel->state_offset ||
        event_channel->ring_access !=
            NTASI_AGX_INITDATA_CHANNEL_RING_SHARED ||
        event_channel->ring_offset > shared_record->Backing.Size ||
        event_channel->ring_size >
            shared_record->Backing.Size - event_channel->ring_offset ||
        event_channel->state_offset > shared_record->Backing.Size ||
        event_channel->state_size >
            shared_record->Backing.Size - event_channel->state_offset ||
        event_channel->state_size <
            NTASI_AGX_CHANSTATE_WPTR + sizeof(*write_pointer)) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    for (aux_index = 0u; aux_index < 3u; aux_index++) {
        static const uint32_t channel_indices[3] = {
            NTASI_AGX_INITDATA_CHAN_FWLOG,
            NTASI_AGX_INITDATA_CHAN_KTRACE,
            NTASI_AGX_INITDATA_CHAN_STATS,
        };
        static const uint32_t expected_subchannels[3] = { 6u, 1u, 1u };
        static const uint32_t expected_message_counts[3] = {
            0x100u, 0x200u, 0x100u,
        };
        static const uint32_t expected_message_sizes[3] = {
            0x38u, 0x38u, 0x40u,
        };

        aux_channel = &layout.channels[channel_indices[aux_index]];
        if (aux_channel->ring_access !=
                NTASI_AGX_INITDATA_CHANNEL_RING_SHARED ||
            aux_channel->message_count !=
                expected_message_counts[aux_index] ||
            aux_channel->message_size !=
                expected_message_sizes[aux_index] ||
            aux_channel->subchannels != expected_subchannels[aux_index] ||
            aux_channel->state_size !=
                (size_t)aux_channel->subchannels *
                    NTASI_AGX_CHANSTATE_SIZE ||
            aux_channel->state_offset > shared_record->Backing.Size ||
            aux_channel->state_size >
                shared_record->Backing.Size - aux_channel->state_offset ||
            aux_channel->ring_offset > shared_record->Backing.Size ||
            aux_channel->ring_size >
                shared_record->Backing.Size - aux_channel->ring_offset) {
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        }
        for (subchannel = 0u;
             subchannel < aux_channel->subchannels; subchannel++) {
            const uint8_t *state =
                (const uint8_t *)shared_record->Backing.CpuAddress +
                aux_channel->state_offset +
                (size_t)subchannel * NTASI_AGX_CHANSTATE_SIZE;
            uint32_t rptr;
            uint32_t wptr;

            RtlCopyMemory(
                &rptr, state + NTASI_AGX_CHANSTATE_RPTR, sizeof(rptr));
            RtlCopyMemory(
                &wptr, state + NTASI_AGX_CHANSTATE_WPTR, sizeof(wptr));
            if (rptr != 0u || wptr != 0u)
                return STATUS_INVALID_DEVICE_STATE;
        }
        Adapter->AuxiliaryRxChannels[aux_index] = *aux_channel;
    }

    message = (uint8_t *)private_record->Backing.CpuAddress +
              channel->ring_offset;
    read_pointer = (volatile LONG *)((uint8_t *)
        shared_record->Backing.CpuAddress + channel->state_offset +
        NTASI_AGX_CHANSTATE_RPTR);
    write_pointer = (volatile LONG *)((uint8_t *)
        shared_record->Backing.CpuAddress + channel->state_offset +
        NTASI_AGX_CHANSTATE_WPTR);
    if (*read_pointer != 0 || *write_pointer != 0) {
        return STATUS_INVALID_DEVICE_STATE;
    }
    message_length = channel->message_size;
    result = ntasi_agx_pack_device_control_initialize(
        &ntasi_agx_ver_g14x, message, &message_length);
    if (result != NTASI_AGX_OK ||
        message_length != channel->message_size) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    KeFlushIoBuffers(private_record->Backing.Mdl, FALSE, TRUE);
    KeMemoryBarrier();
    *write_pointer = 1;
    KeMemoryBarrier();
    Adapter->DeviceControlChannel = *channel;
    Adapter->DeviceControlChannelReady = TRUE;
    Adapter->EventChannel = *event_channel;
    Adapter->EventChannelReady = TRUE;
    Adapter->AuxiliaryRxChannelsReady = TRUE;
    return STATUS_SUCCESS;
}

static NTSTATUS AgxwFirmwarePopulateIoMappings(PAGXW_ADAPTER Adapter)
{
    struct ntasi_agx_iomap_entry entries[NTASI_AGX_IOMAP_MAX_ENTRIES];
    uint64_t *pages = NULL;
    SIZE_T max_pages = 0;
    PVOID blob;
    uint64_t next_dva = NTASI_AGX_IOMAP_IOVA_MMIO_START;
    uint32_t count = 0;
    uint32_t record_index = 0;
    enum ntasi_agx_iomap_status core_status;
    NTSTATUS status = STATUS_SUCCESS;
    uint32_t index;
    BOOLEAN retained_mappings;
    uint32_t retained_mapping_count;

    retained_mappings = Adapter->MmioMappingCount != 0u;
    retained_mapping_count = Adapter->MmioMappingCount;
    if (retained_mapping_count > RTL_NUMBER_OF(Adapter->MmioMappings))
        return STATUS_INVALID_DEVICE_STATE;
    blob = Adapter->InitdataAllocations[
        NTASI_AGX_INITDATA_ALLOC_HWDATA_B].Backing.CpuAddress;
    if (blob == NULL) {
        return STATUS_INVALID_DEVICE_STATE;
    }
    {
        const uint32_t chip_id = AgxwFirmwareIsG13(Adapter)
                                     ? AGXW_T6000_CHIP_ID
                                     : AGXW_CHIP_ID_T6020;

        core_status = ntasi_agx_iomap_blob_precheck(
            blob, NTASI_AGX_INITDATA_G14X_V13_5_HWDATA_B_SIZE,
            chip_id, NULL, NULL);
    }
    if (core_status != NTASI_AGX_IOMAP_OK) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    core_status = ntasi_agx_iomap_build(
        AgxwFirmwareIsG13(Adapter) ? AGXW_T6000_CHIP_ID : AGXW_CHIP_ID_T6020,
        13u, 5u, entries, RTL_NUMBER_OF(entries), &count);
    if (core_status != NTASI_AGX_IOMAP_OK ||
        count != NTASI_AGX_IOMAP_MAX_ENTRIES) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    for (index = 0; index < count; index++) {
        uint64_t span = 0;

        if (!entries[index].present) {
            continue;
        }
        if (ntasi_agx_iomap_va_span(&entries[index], &span) !=
            NTASI_AGX_IOMAP_OK) {
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        }
        if (span / NTASI_AGX_UAT_PAGE_SIZE > max_pages) {
            max_pages = (SIZE_T)(span / NTASI_AGX_UAT_PAGE_SIZE);
        }
    }
    if (max_pages == 0u ||
        max_pages > MAXSIZE_T / sizeof(*pages)) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    pages = (uint64_t *)ExAllocatePool2(
        POOL_FLAG_PAGED, max_pages * sizeof(*pages), AGXW_FW_IOMAP_TAG);
    if (pages == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    for (index = 0; index < count; index++) {
        uint64_t span = 0;
        SIZE_T page_count = 0;
        uint64_t entry_offset = 0;
        uint32_t bank;

        if (!entries[index].present) {
            continue;
        }
        if (ntasi_agx_iomap_va_span(&entries[index], &span) !=
                NTASI_AGX_IOMAP_OK ||
            span == 0u || span > NTASI_AGX_IOMAP_IOVA_MMIO_END - next_dva) {
            status = STATUS_DEVICE_CONFIGURATION_ERROR;
            goto done;
        }
        for (bank = 0; bank < entries[index].bank_count; bank++) {
            uint64_t map_physical = 0;
            uint64_t map_size = 0;
            uint64_t va_offset = 0;
            uint64_t page;

            if (ntasi_agx_iomap_bank_request(
                    &entries[index], bank, &map_physical, &map_size,
                    &va_offset) != NTASI_AGX_IOMAP_OK) {
                status = STATUS_DEVICE_CONFIGURATION_ERROR;
                goto done;
            }
            if (bank == 0u) {
                entry_offset =
                    entries[index].bank_count == 1u ? va_offset : 0u;
            }
            for (page = 0; page < map_size / NTASI_AGX_UAT_PAGE_SIZE;
                 page++) {
                if (page_count >= max_pages) {
                    status = STATUS_DEVICE_CONFIGURATION_ERROR;
                    goto done;
                }
                pages[page_count++] = map_physical +
                    page * NTASI_AGX_UAT_PAGE_SIZE;
            }
        }
        if (retained_mappings) {
            const AGXW_MMIO_MAPPING *record;

            if (record_index >= retained_mapping_count) {
                status = STATUS_INVALID_DEVICE_STATE;
                goto done;
            }
            record = &Adapter->MmioMappings[record_index];
            if (!record->InUse || record->Dva != next_dva ||
                record->PageCount != page_count) {
                status = STATUS_INVALID_DEVICE_STATE;
                goto done;
            }
        } else {
            status = AgxwKernelUatMapPages(
                Adapter, next_dva, pages, page_count,
                entries[index].readwrite != 0u ? AgxwKernelFwMmioRw
                                                : AgxwKernelFwMmioRo);
            if (!NT_SUCCESS(status))
                goto done;
            Adapter->MmioMappings[record_index].InUse = TRUE;
            Adapter->MmioMappings[record_index].Dva = next_dva;
            Adapter->MmioMappings[record_index].PageCount = page_count;
        }
        record_index++;
        if (!retained_mappings)
            Adapter->MmioMappingCount = record_index;
        entries[index].virt_addr = next_dva + entry_offset;
        next_dva += span;
    }

    const size_t hwdata_b_size = AgxwFirmwareHwDataBSize(Adapter);

    core_status = ntasi_agx_iomap_blob_write(
        blob, hwdata_b_size, entries, count);
    if (core_status != NTASI_AGX_IOMAP_OK) {
        status = STATUS_DEVICE_CONFIGURATION_ERROR;
        goto done;
    }
    if (!AgxwFirmwareIsG13(Adapter)) {
        SIZE_T sram_pages = (SIZE_T)(
            NTASI_AGX_IOMAP_T602X_SRAM_SIZE /
            NTASI_AGX_UAT_PAGE_SIZE);
        SIZE_T page;

        if (sram_pages == 0u || sram_pages > max_pages ||
            NTASI_AGX_IOMAP_T602X_SRAM_SIZE >
                NTASI_AGX_IOMAP_IOVA_MMIO_END - next_dva) {
            status = STATUS_DEVICE_CONFIGURATION_ERROR;
            goto done;
        }
        for (page = 0; page < sram_pages; page++) {
            pages[page] = NTASI_AGX_IOMAP_T602X_SRAM_BASE +
                (uint64_t)page * NTASI_AGX_UAT_PAGE_SIZE;
        }
        if (retained_mappings) {
            const AGXW_MMIO_MAPPING *record;

            if (record_index >= retained_mapping_count) {
                status = STATUS_INVALID_DEVICE_STATE;
                goto done;
            }
            record = &Adapter->MmioMappings[record_index];
            if (!record->InUse || record->Dva != next_dva ||
                record->PageCount != sram_pages) {
                status = STATUS_INVALID_DEVICE_STATE;
                goto done;
            }
        } else {
            status = AgxwKernelUatMapPages(
                Adapter, next_dva, pages, sram_pages,
                AgxwKernelFwSharedRwMmioVa);
            if (!NT_SUCCESS(status))
                goto done;
            Adapter->MmioMappings[record_index].InUse = TRUE;
            Adapter->MmioMappings[record_index].Dva = next_dva;
            Adapter->MmioMappings[record_index].PageCount = sram_pages;
        }
        record_index++;
        if (!retained_mappings)
            Adapter->MmioMappingCount = record_index;
        if (ntasi_agx_iomap_blob_write_sram_ptr(
                blob, hwdata_b_size,
                next_dva) != NTASI_AGX_IOMAP_OK) {
            status = STATUS_DEVICE_CONFIGURATION_ERROR;
        }
    } else if (ntasi_agx_iomap_blob_write_sram_ptr(
                   blob, hwdata_b_size, 0u) != NTASI_AGX_IOMAP_OK) {
        status = STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    if (retained_mappings &&
        record_index != retained_mapping_count)
        status = STATUS_INVALID_DEVICE_STATE;

done:
    ExFreePoolWithTag(pages, AGXW_FW_IOMAP_TAG);
    return status;
}

_Use_decl_annotations_
NTSTATUS AgxwFirmwareRebuildRetainedGraph(PAGXW_ADAPTER Adapter)
{
    struct ntasi_agx_initdata_root_verstamped *root;
    struct ntasi_agx_initdata_region_b_g14x *runtime;
    struct ntasi_agx_initdata_fw_status *fw_status;
    struct ntasi_agx_initdata_g13_v13_5_addresses g13_addresses;
    BOOLEAN g13;
    size_t hwdata_a_size;
    size_t hwdata_b_size;
    size_t globals_size;
    NTSTATUS status;
    uint32_t index;
    int result;

    if (Adapter == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL ||
        !Adapter->RtkitInitialized || Adapter->AscCpuStarted ||
        !Adapter->HandoffValidated || !Adapter->InitdataGraphReady ||
        Adapter->InitdataPublished ||
        Adapter->InitdataAllocationCount != NTASI_AGX_INITDATA_ALLOC_COUNT ||
        Adapter->MmioMappingCount == 0u || Adapter->HeapSetState == NULL)
        return STATUS_INVALID_DEVICE_STATE;
    g13 = AgxwFirmwareIsG13(Adapter);
    hwdata_a_size = AgxwFirmwareHwDataASize(Adapter);
    hwdata_b_size = AgxwFirmwareHwDataBSize(Adapter);
    globals_size = AgxwFirmwareGlobalsSize(Adapter);
    RtlCopyMemory(&g13_addresses, &Adapter->InitdataAddresses,
                  sizeof(g13_addresses));
    if (Adapter->ApertureBases[NTASI_AGX_RESOURCE_HWDATA_A] == NULL ||
        Adapter->ApertureLengths[NTASI_AGX_RESOURCE_HWDATA_A] <
            hwdata_a_size ||
        Adapter->ApertureBases[NTASI_AGX_RESOURCE_HWDATA_B] == NULL ||
        Adapter->ApertureLengths[NTASI_AGX_RESOURCE_HWDATA_B] <
            hwdata_b_size ||
        Adapter->ApertureBases[NTASI_AGX_RESOURCE_GLOBALS] == NULL ||
        Adapter->ApertureLengths[NTASI_AGX_RESOURCE_GLOBALS] <
            globals_size)
        return STATUS_DEVICE_CONFIGURATION_ERROR;

    for (index = 0u; index < Adapter->InitdataAllocationCount; index++) {
        const struct ntasi_agx_initdata_allocation *planned =
            &Adapter->InitdataPlan.allocations[index];
        PAGXW_INITDATA_ALLOCATION record =
            &Adapter->InitdataAllocations[index];

        if (!AgxwInitdataRecordReady(planned, record) ||
            record->Backing.CpuAddress == NULL ||
            record->Backing.Size < planned->map_size)
            return STATUS_INVALID_DEVICE_STATE;
        RtlZeroMemory(record->Backing.CpuAddress, record->Backing.Size);
    }

    RtlCopyMemory(
        Adapter->InitdataAllocations[
            NTASI_AGX_INITDATA_ALLOC_HWDATA_A].Backing.CpuAddress,
        Adapter->ApertureBases[NTASI_AGX_RESOURCE_HWDATA_A],
        hwdata_a_size);
    RtlCopyMemory(
        Adapter->InitdataAllocations[
            NTASI_AGX_INITDATA_ALLOC_HWDATA_B].Backing.CpuAddress,
        Adapter->ApertureBases[NTASI_AGX_RESOURCE_HWDATA_B],
        hwdata_b_size);
    RtlCopyMemory(
        Adapter->InitdataAllocations[
            NTASI_AGX_INITDATA_ALLOC_GLOBALS].Backing.CpuAddress,
        Adapter->ApertureBases[NTASI_AGX_RESOURCE_GLOBALS],
        globals_size);

    status = AgxwFirmwarePopulateIoMappings(Adapter);
    if (!NT_SUCCESS(status))
        return status;
    root = (struct ntasi_agx_initdata_root_verstamped *)
        Adapter->InitdataAllocations[
            NTASI_AGX_INITDATA_ALLOC_ROOT].Backing.CpuAddress;
    runtime = (struct ntasi_agx_initdata_region_b_g14x *)
        Adapter->InitdataAllocations[
            NTASI_AGX_INITDATA_ALLOC_RUNTIME_POINTERS].Backing.CpuAddress;
    fw_status = (struct ntasi_agx_initdata_fw_status *)
        Adapter->InitdataAllocations[
            NTASI_AGX_INITDATA_ALLOC_FW_STATUS].Backing.CpuAddress;
    if (g13) {
        result = ntasi_agx_initdata_g13_v13_5_build(
            root, (struct ntasi_agx_initdata_region_b *)runtime,
            &g13_addresses);
        if (result == NTASI_AGX_INITDATA_G13_V13_5_OK) {
            result = ntasi_agx_initdata_g13_v13_5_channels_publish(
                (struct ntasi_agx_initdata_region_b *)runtime, fw_status,
                Adapter->InitdataPlan.allocations[
                    NTASI_AGX_INITDATA_ALLOC_CHANNEL_PRIVATE].dva,
                Adapter->InitdataPlan.allocations[
                    NTASI_AGX_INITDATA_ALLOC_CHANNEL_PRIVATE].data_size,
                Adapter->InitdataPlan.allocations[
                    NTASI_AGX_INITDATA_ALLOC_CHANNEL_SHARED].dva,
                Adapter->InitdataPlan.allocations[
                    NTASI_AGX_INITDATA_ALLOC_CHANNEL_SHARED].data_size);
        }
        if (result == NTASI_AGX_INITDATA_G13_V13_5_OK) {
            result = ntasi_agx_initdata_g13_v13_5_stats_frag_init(
                Adapter->InitdataAllocations[
                    NTASI_AGX_INITDATA_ALLOC_STATS_FRAG].Backing.CpuAddress,
                Adapter->InitdataAllocations[
                    NTASI_AGX_INITDATA_ALLOC_STATS_FRAG].Backing.Size);
        }
        if (result != NTASI_AGX_INITDATA_G13_V13_5_OK)
            return STATUS_DEVICE_CONFIGURATION_ERROR;
    } else {
        result = ntasi_agx_initdata_g14x_v13_5_build(
            root, runtime, &Adapter->InitdataAddresses);
        if (result == NTASI_AGX_INITDATA_G14X_V13_5_OK) {
            result = ntasi_agx_initdata_g14x_v13_5_channels_publish(
                runtime, fw_status,
                Adapter->InitdataPlan.allocations[
                    NTASI_AGX_INITDATA_ALLOC_CHANNEL_PRIVATE].dva,
                Adapter->InitdataPlan.allocations[
                    NTASI_AGX_INITDATA_ALLOC_CHANNEL_PRIVATE].data_size,
                Adapter->InitdataPlan.allocations[
                    NTASI_AGX_INITDATA_ALLOC_CHANNEL_SHARED].dva,
                Adapter->InitdataPlan.allocations[
                    NTASI_AGX_INITDATA_ALLOC_CHANNEL_SHARED].data_size);
        }
        if (result == NTASI_AGX_INITDATA_G14X_V13_5_OK) {
            result = ntasi_agx_initdata_g14x_v13_5_stats_frag_init(
                Adapter->InitdataAllocations[
                    NTASI_AGX_INITDATA_ALLOC_STATS_FRAG].Backing.CpuAddress,
                Adapter->InitdataAllocations[
                    NTASI_AGX_INITDATA_ALLOC_STATS_FRAG].Backing.Size);
        }
        if (result != NTASI_AGX_INITDATA_G14X_V13_5_OK)
            return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    Adapter->DeviceControlChannelReady = FALSE;
    RtlZeroMemory(&Adapter->DeviceControlChannel,
                  sizeof(Adapter->DeviceControlChannel));
    Adapter->EventChannelReady = FALSE;
    RtlZeroMemory(&Adapter->EventChannel,
                  sizeof(Adapter->EventChannel));
    status = AgxwFirmwareQueueDeviceControl(Adapter);
    if (!NT_SUCCESS(status))
        return status;
    for (index = 0u; index < Adapter->InitdataAllocationCount; index++) {
        PAGXW_KERNEL_ALLOCATION backing =
            &Adapter->InitdataAllocations[index].Backing;

        if (backing->CacheType == MmCached)
            KeFlushIoBuffers(backing->Mdl, FALSE, TRUE);
    }
    KeMemoryBarrier();
    Adapter->FirmwareState.root_device_address =
        Adapter->InitdataPlan.allocations[
            NTASI_AGX_INITDATA_ALLOC_ROOT].dva;
    Adapter->InitData = &Adapter->InitdataPlan;
    return STATUS_SUCCESS;
}

static int32_t AgxwFirmwareBuildInitdata(
    void *Context, uint64_t *RootDeviceAddress)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)Context;
    struct ntasi_agx_initdata_root_verstamped *root;
    struct ntasi_agx_initdata_region_b_g14x *runtime;
    struct ntasi_agx_initdata_fw_status *fw_status;
    struct ntasi_agx_initdata_g13_v13_5_addresses g13_addresses;
    BOOLEAN g13;
    size_t hwdata_a_size;
    size_t hwdata_b_size;
    size_t globals_size;
    NTSTATUS status = STATUS_SUCCESS;
    int result;
    uint32_t index;

    if (adapter == NULL || RootDeviceAddress == NULL ||
        !adapter->HandoffValidated || adapter->InitdataAllocationCount != 0u ||
        adapter->MmioMappingCount != 0u || adapter->InitdataGraphReady ||
        adapter->InitdataPublished) {
        return (int32_t)STATUS_INVALID_DEVICE_STATE;
    }
    *RootDeviceAddress = 0;
    g13 = AgxwFirmwareIsG13(adapter);
    hwdata_a_size = AgxwFirmwareHwDataASize(adapter);
    hwdata_b_size = AgxwFirmwareHwDataBSize(adapter);
    globals_size = AgxwFirmwareGlobalsSize(adapter);
    RtlZeroMemory(&g13_addresses, sizeof(g13_addresses));

    result = g13
        ? ntasi_agx_initdata_g13_v13_5_handoff_validate(
              adapter->ApertureBases[NTASI_AGX_RESOURCE_HWDATA_A],
              adapter->ApertureLengths[NTASI_AGX_RESOURCE_HWDATA_A],
              adapter->ApertureBases[NTASI_AGX_RESOURCE_HWDATA_B],
              adapter->ApertureLengths[NTASI_AGX_RESOURCE_HWDATA_B],
              adapter->ApertureBases[NTASI_AGX_RESOURCE_GLOBALS],
              adapter->ApertureLengths[NTASI_AGX_RESOURCE_GLOBALS], NULL)
        : ntasi_agx_initdata_g14x_v13_5_handoff_validate(
              adapter->ApertureBases[NTASI_AGX_RESOURCE_HWDATA_A],
              adapter->ApertureLengths[NTASI_AGX_RESOURCE_HWDATA_A],
              adapter->ApertureBases[NTASI_AGX_RESOURCE_HWDATA_B],
              adapter->ApertureLengths[NTASI_AGX_RESOURCE_HWDATA_B],
              adapter->ApertureBases[NTASI_AGX_RESOURCE_GLOBALS],
              adapter->ApertureLengths[NTASI_AGX_RESOURCE_GLOBALS], NULL);
    if (result != NTASI_AGX_INITDATA_HANDOFF_OK) {
        return (int32_t)STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    if (g13) {
        result = ntasi_agx_initdata_g13_v13_5_plan_make(
            &adapter->InitdataPlan);
        if (result == NTASI_AGX_INITDATA_G13_V13_5_OK) {
            result = ntasi_agx_initdata_g13_v13_5_plan_addresses(
                &adapter->InitdataPlan, &g13_addresses);
        }
        if (result == NTASI_AGX_INITDATA_G13_V13_5_OK) {
            RtlCopyMemory(&adapter->InitdataAddresses, &g13_addresses,
                          sizeof(g13_addresses));
        }
    } else {
        result = ntasi_agx_initdata_g14x_v13_5_plan_make(
            &adapter->InitdataPlan);
        if (result == NTASI_AGX_INITDATA_G14X_V13_5_OK) {
            result = ntasi_agx_initdata_g14x_v13_5_plan_addresses(
                &adapter->InitdataPlan, &adapter->InitdataAddresses);
        }
    }
    if (result != (g13 ? NTASI_AGX_INITDATA_G13_V13_5_OK
                       : NTASI_AGX_INITDATA_G14X_V13_5_OK)) {
        return (int32_t)STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    for (index = 0; index < NTASI_AGX_INITDATA_ALLOC_COUNT; index++) {
        const struct ntasi_agx_initdata_allocation *planned =
            &adapter->InitdataPlan.allocations[index];
        PAGXW_INITDATA_ALLOCATION record =
            &adapter->InitdataAllocations[index];
        AGXW_KERNEL_PROTECTION protection =
            AgxwInitdataProtection(planned->access);
        BOOLEAN cached =
            planned->access == NTASI_AGX_INITDATA_ACCESS_FW_PRIVATE_RW;

        if (protection == AgxwKernelProtectionCount) {
            status = STATUS_DEVICE_CONFIGURATION_ERROR;
            break;
        }
        status = AgxwFirmwarePagesAllocate(
            adapter, planned->map_size, cached, &record->Backing);
        if (!NT_SUCCESS(status)) {
            break;
        }
        record->PrimaryDva = planned->dva;
        record->SecondaryDva = planned->secondary_dva;
        adapter->InitdataAllocationCount = index + 1u;
        status = AgxwKernelUatMapPages(
            adapter, record->PrimaryDva, record->Backing.PhysicalPages,
            record->Backing.PageCount, protection);
        if (!NT_SUCCESS(status)) {
            break;
        }
        record->PrimaryMapped = TRUE;
        if (planned->access == NTASI_AGX_INITDATA_ACCESS_BUFFER_MGR_DUAL) {
            status = AgxwKernelUatMapPages(
                adapter, record->SecondaryDva,
                record->Backing.PhysicalPages, record->Backing.PageCount,
                AgxwKernelFwSharedRw);
            if (!NT_SUCCESS(status)) {
                break;
            }
            record->SecondaryMapped = TRUE;
        }
    }
    if (!NT_SUCCESS(status)) {
        return (int32_t)status;
    }

    for (index = 0; index < NTASI_AGX_INITDATA_ALLOC_COUNT; index++) {
        if (!AgxwInitdataRecordReady(
                &adapter->InitdataPlan.allocations[index],
                &adapter->InitdataAllocations[index])) {
            return (int32_t)STATUS_DEVICE_CONFIGURATION_ERROR;
        }
    }
    if (adapter->ApertureBases[NTASI_AGX_RESOURCE_HWDATA_A] == NULL ||
        adapter->ApertureLengths[NTASI_AGX_RESOURCE_HWDATA_A] <
            hwdata_a_size ||
        adapter->ApertureBases[NTASI_AGX_RESOURCE_HWDATA_B] == NULL ||
        adapter->ApertureLengths[NTASI_AGX_RESOURCE_HWDATA_B] <
            hwdata_b_size ||
        adapter->ApertureBases[NTASI_AGX_RESOURCE_GLOBALS] == NULL ||
        adapter->ApertureLengths[NTASI_AGX_RESOURCE_GLOBALS] <
            globals_size) {
        return (int32_t)STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    /* G13's two extra scratch blocks live in HwDataA's post-payload slack;
     * zero the whole mapping before publishing those pointers. */
    if (g13) {
        RtlZeroMemory(
            adapter->InitdataAllocations[
                NTASI_AGX_INITDATA_ALLOC_HWDATA_A].Backing.CpuAddress,
            adapter->InitdataAllocations[
                NTASI_AGX_INITDATA_ALLOC_HWDATA_A].Backing.Size);
    }
    RtlCopyMemory(
        adapter->InitdataAllocations[
            NTASI_AGX_INITDATA_ALLOC_HWDATA_A].Backing.CpuAddress,
        adapter->ApertureBases[NTASI_AGX_RESOURCE_HWDATA_A],
        hwdata_a_size);
    RtlCopyMemory(
        adapter->InitdataAllocations[
            NTASI_AGX_INITDATA_ALLOC_HWDATA_B].Backing.CpuAddress,
        adapter->ApertureBases[NTASI_AGX_RESOURCE_HWDATA_B],
        hwdata_b_size);
    RtlCopyMemory(
        adapter->InitdataAllocations[
            NTASI_AGX_INITDATA_ALLOC_GLOBALS].Backing.CpuAddress,
        adapter->ApertureBases[NTASI_AGX_RESOURCE_GLOBALS],
        globals_size);
    {
        uint32_t *pending_submissions = NULL;

        result = g13
            ? ntasi_agx_initdata_g13_v13_5_pending_submissions(
                  adapter->InitdataAllocations[
                      NTASI_AGX_INITDATA_ALLOC_GLOBALS].Backing.CpuAddress,
                  globals_size, &pending_submissions)
            : ntasi_agx_initdata_g14x_v13_5_pending_submissions(
                  adapter->InitdataAllocations[
                      NTASI_AGX_INITDATA_ALLOC_GLOBALS].Backing.CpuAddress,
                  globals_size, &pending_submissions);
        if (result != (g13 ? NTASI_AGX_INITDATA_G13_V13_5_OK
                           : NTASI_AGX_INITDATA_G14X_V13_5_OK) ||
            pending_submissions == NULL || *pending_submissions != 0u) {
            return (int32_t)STATUS_DEVICE_CONFIGURATION_ERROR;
        }
    }

    status = AgxwFirmwarePopulateIoMappings(adapter);
    if (!NT_SUCCESS(status)) {
        return (int32_t)status;
    }
    root = (struct ntasi_agx_initdata_root_verstamped *)
        adapter->InitdataAllocations[
            NTASI_AGX_INITDATA_ALLOC_ROOT].Backing.CpuAddress;
    runtime = (struct ntasi_agx_initdata_region_b_g14x *)
        adapter->InitdataAllocations[
            NTASI_AGX_INITDATA_ALLOC_RUNTIME_POINTERS].Backing.CpuAddress;
    fw_status = (struct ntasi_agx_initdata_fw_status *)
        adapter->InitdataAllocations[
            NTASI_AGX_INITDATA_ALLOC_FW_STATUS].Backing.CpuAddress;
    if (g13) {
        result = ntasi_agx_initdata_g13_v13_5_build(
            root, (struct ntasi_agx_initdata_region_b *)runtime,
            &g13_addresses);
        if (result == NTASI_AGX_INITDATA_G13_V13_5_OK) {
            result = ntasi_agx_initdata_g13_v13_5_channels_publish(
                (struct ntasi_agx_initdata_region_b *)runtime, fw_status,
                adapter->InitdataPlan.allocations[
                    NTASI_AGX_INITDATA_ALLOC_CHANNEL_PRIVATE].dva,
                adapter->InitdataPlan.allocations[
                    NTASI_AGX_INITDATA_ALLOC_CHANNEL_PRIVATE].data_size,
                adapter->InitdataPlan.allocations[
                    NTASI_AGX_INITDATA_ALLOC_CHANNEL_SHARED].dva,
                adapter->InitdataPlan.allocations[
                    NTASI_AGX_INITDATA_ALLOC_CHANNEL_SHARED].data_size);
        }
        if (result == NTASI_AGX_INITDATA_G13_V13_5_OK) {
            result = ntasi_agx_initdata_g13_v13_5_stats_frag_init(
                adapter->InitdataAllocations[
                    NTASI_AGX_INITDATA_ALLOC_STATS_FRAG].Backing.CpuAddress,
                adapter->InitdataAllocations[
                    NTASI_AGX_INITDATA_ALLOC_STATS_FRAG].Backing.Size);
        }
        if (result != NTASI_AGX_INITDATA_G13_V13_5_OK) {
            return (int32_t)STATUS_DEVICE_CONFIGURATION_ERROR;
        }
    } else {
        result = ntasi_agx_initdata_g14x_v13_5_build(
            root, runtime, &adapter->InitdataAddresses);
        if (result == NTASI_AGX_INITDATA_G14X_V13_5_OK) {
            result = ntasi_agx_initdata_g14x_v13_5_channels_publish(
                runtime, fw_status,
                adapter->InitdataPlan.allocations[
                    NTASI_AGX_INITDATA_ALLOC_CHANNEL_PRIVATE].dva,
                adapter->InitdataPlan.allocations[
                    NTASI_AGX_INITDATA_ALLOC_CHANNEL_PRIVATE].data_size,
                adapter->InitdataPlan.allocations[
                    NTASI_AGX_INITDATA_ALLOC_CHANNEL_SHARED].dva,
                adapter->InitdataPlan.allocations[
                    NTASI_AGX_INITDATA_ALLOC_CHANNEL_SHARED].data_size);
        }
        if (result == NTASI_AGX_INITDATA_G14X_V13_5_OK) {
            result = ntasi_agx_initdata_g14x_v13_5_stats_frag_init(
                adapter->InitdataAllocations[
                    NTASI_AGX_INITDATA_ALLOC_STATS_FRAG].Backing.CpuAddress,
                adapter->InitdataAllocations[
                    NTASI_AGX_INITDATA_ALLOC_STATS_FRAG].Backing.Size);
        }
        if (result != NTASI_AGX_INITDATA_G14X_V13_5_OK) {
            return (int32_t)STATUS_DEVICE_CONFIGURATION_ERROR;
        }
    }
    status = AgxwFirmwareQueueDeviceControl(adapter);
    if (!NT_SUCCESS(status)) {
        return (int32_t)status;
    }
    for (index = 0; index < adapter->InitdataAllocationCount; index++) {
        PAGXW_KERNEL_ALLOCATION backing =
            &adapter->InitdataAllocations[index].Backing;

        if (backing->CacheType == MmCached) {
            KeFlushIoBuffers(backing->Mdl, FALSE, TRUE);
        }
    }
    KeMemoryBarrier();
    adapter->InitdataGraphReady = TRUE;
    *RootDeviceAddress = adapter->InitdataPlan.allocations[
        NTASI_AGX_INITDATA_ALLOC_ROOT].dva;
    return 0;
}

static int32_t AgxwFirmwareReleaseInitdata(void *Context)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)Context;

    if (adapter == NULL) {
        return (int32_t)STATUS_INVALID_PARAMETER;
    }
    return (int32_t)AgxwFirmwareInitdataRelease(adapter);
}

static int32_t AgxwFirmwareInitializeHeaps(void *Context)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)Context;
    struct ntasi_agx_heap_runtime_starts starts;
    uint32_t index;
    int result;

    if (adapter == NULL || !adapter->InitdataGraphReady ||
        adapter->HeapSetState != NULL) {
        return (int32_t)STATUS_INVALID_DEVICE_STATE;
    }
    RtlZeroMemory(&starts, sizeof(starts));
    for (index = 0; index < adapter->InitdataAllocationCount; index++) {
        const struct ntasi_agx_initdata_allocation *allocation =
            &adapter->InitdataPlan.allocations[index];
        enum ntasi_agx_heap_class heap_class;
        uint64_t end;

        switch (allocation->access) {
        case NTASI_AGX_INITDATA_ACCESS_FW_PRIVATE_RW:
            heap_class = NTASI_AGX_HEAP_PRIVATE;
            break;
        case NTASI_AGX_INITDATA_ACCESS_FW_SHARED_RW:
            heap_class = NTASI_AGX_HEAP_SHARED;
            break;
        case NTASI_AGX_INITDATA_ACCESS_FW_SHARED_RO:
            heap_class = NTASI_AGX_HEAP_SHARED_RO;
            break;
        case NTASI_AGX_INITDATA_ACCESS_BUFFER_MGR_DUAL:
            continue;
        default:
            return (int32_t)STATUS_DEVICE_CONFIGURATION_ERROR;
        }
        if (allocation->map_size > UINT64_MAX - allocation->dva) {
            return (int32_t)STATUS_INTEGER_OVERFLOW;
        }
        end = allocation->dva + allocation->map_size;
        if (end > starts.dva[(uint32_t)heap_class]) {
            starts.dva[(uint32_t)heap_class] = end;
        }
    }
    adapter->HeapSetState = (struct ntasi_agx_heap_set *)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, sizeof(*adapter->HeapSetState),
        AGXW_FW_HEAP_TAG);
    if (adapter->HeapSetState == NULL) {
        return (int32_t)STATUS_INSUFFICIENT_RESOURCES;
    }
    result = ntasi_agx_heap_set_init(adapter->HeapSetState, &starts);
    if (result != NTASI_AGX_HEAP_SET_OK) {
        ExFreePoolWithTag(adapter->HeapSetState, AGXW_FW_HEAP_TAG);
        adapter->HeapSetState = NULL;
        return (int32_t)STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    if (AgxwDiagnosticsCountersEnabled(adapter)) {
        for (index = 0u; index < NTASI_AGX_HEAP_CLASS_COUNT; index++)
            adapter->HeapSetState->heaps[index].reserve_census = true;
    }
    adapter->HeapSet = adapter->HeapSetState;
    return 0;
}

static int32_t AgxwFirmwareReleaseHeaps(void *Context)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)Context;
    uint32_t index;

    if (adapter == NULL) {
        return (int32_t)STATUS_INVALID_PARAMETER;
    }
    if (adapter->HeapSetState == NULL) {
        return 0;
    }
    /* RTKit has already quiesced at this stage. Retire the device-global
     * event arrays and unmap every reusable queue heap block before freeing
     * the portable allocator that describes them. */
    {
        NTSTATUS status = AgxwQueueBackendReleaseHeaps(adapter);

        if (!NT_SUCCESS(status)) {
            return (int32_t)status;
        }
    }
    for (index = 0; index < NTASI_AGX_HEAP_CLASS_COUNT; index++) {
        if (adapter->HeapSetState->heaps[index].active_count != 0u) {
            return (int32_t)STATUS_DEVICE_BUSY;
        }
    }
    ExFreePoolWithTag(adapter->HeapSetState, AGXW_FW_HEAP_TAG);
    adapter->HeapSetState = NULL;
    adapter->HeapSet = NULL;
    return 0;
}

static int32_t AgxwFirmwareRtkitStatus(int Result)
{
    switch (Result) {
    case NTASI_RTKIT_RUNTIME_OK:
        return 0;
    case NTASI_RTKIT_RUNTIME_ERR_TIMEOUT:
        return (int32_t)STATUS_IO_TIMEOUT;
    case NTASI_RTKIT_RUNTIME_ERR_VERSION:
        return (int32_t)STATUS_REVISION_MISMATCH;
    case NTASI_RTKIT_RUNTIME_ERR_BUFFER:
    case NTASI_AGX_RTKIT_TRANSPORT_ERR_ALLOCATE:
    case NTASI_AGX_RTKIT_TRANSPORT_ERR_NO_SPACE:
        return (int32_t)STATUS_INSUFFICIENT_RESOURCES;
    case NTASI_RTKIT_RUNTIME_ERR_PROTOCOL:
    case NTASI_RTKIT_RUNTIME_ERR_CRASHED:
        return (int32_t)STATUS_DEVICE_PROTOCOL_ERROR;
    default:
        return (int32_t)STATUS_UNSUCCESSFUL;
    }
}

static int32_t AgxwFirmwareBootRtkit(void *Context)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)Context;
    const struct ntasi_rtkit_runtime *runtime;
    int result;

    if (adapter == NULL || !adapter->RtkitInitialized ||
        !adapter->InitdataGraphReady) {
        return (int32_t)STATUS_INVALID_DEVICE_STATE;
    }
    RtlZeroMemory(&adapter->FirmwareBootTrace,
                  sizeof(adapter->FirmwareBootTrace));
    adapter->FirmwareBootTrace.magic = AGXW_FIRMWARE_BOOT_TRACE_MAGIC;
    adapter->FirmwareBootTrace.version =
        AGXW_FIRMWARE_BOOT_TRACE_VERSION;
    adapter->FirmwareBootTrace.struct_size =
        (uint32_t)sizeof(adapter->FirmwareBootTrace);
    adapter->FirmwareBootTrace.last_sync_status = (int32_t)STATUS_PENDING;
    (VOID)InterlockedExchange(&adapter->MailboxBootPolling, 1);
    result = ntasi_agx_rtkit_transport_boot(
        &adapter->RtkitTransportState);
    (VOID)InterlockedExchange(&adapter->MailboxBootPolling, 0);
    /* Freeze CPU execution, both FIFO control words, PMGR and the SGX release
     * poke while every aperture is still mapped and before any failed boot
     * can enter the outer hardware rollback. This observation never changes
     * the boot result and reads no RECV register. */
    AgxwAscBootTraceCaptureTerminal(adapter);
    runtime = &adapter->RtkitTransportState.rtkit;
    adapter->FirmwareBootTrace.rtkit_result = result;
    adapter->FirmwareBootTrace.boot_step = runtime->boot_step;
    adapter->FirmwareBootTrace.poll_attempts = runtime->poll_attempts;
    adapter->FirmwareBootTrace.epmap_rounds = runtime->epmap_rounds;
    adapter->FirmwareBootTrace.messages_received =
        runtime->messages_received;
    adapter->FirmwareBootTrace.messages_sent = runtime->messages_sent;
    adapter->FirmwareBootTrace.hello_version = runtime->hello_version;
    adapter->FirmwareBootTrace.last_rx_endpoint =
        runtime->last_rx_endpoint;
    adapter->FirmwareBootTrace.last_tx_endpoint =
        runtime->last_tx_endpoint;
    adapter->FirmwareBootTrace.last_rx_payload = runtime->last_rx_payload;
    adapter->FirmwareBootTrace.last_tx_payload = runtime->last_tx_payload;
    adapter->FirmwareBootTrace.runtime_booted = runtime->booted ? 1u : 0u;
    adapter->FirmwareBootTrace.runtime_crashed = runtime->crashed ? 1u : 0u;
    KeMemoryBarrier();
    adapter->FirmwareBootTrace.valid = 1u;
    return AgxwFirmwareRtkitStatus(result);
}

static int32_t AgxwFirmwareQuiesceRtkit(void *Context)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)Context;
    uint32_t attempt;
    int result;

    if (adapter == NULL || !adapter->RtkitInitialized) {
        return (int32_t)STATUS_INVALID_DEVICE_STATE;
    }
    AgxwMailboxClose(adapter);
    for (attempt = 0; attempt < 2000u; attempt++) {
        if ((InterlockedCompareExchange(
                 &adapter->MailboxWorkQueued, 0, 0) &
             AGXW_MAILBOX_WORK_ACTIVE) == 0) {
            break;
        }
        KeStallExecutionProcessor(50u);
    }
    if ((InterlockedCompareExchange(
             &adapter->MailboxWorkQueued, 0, 0) &
         AGXW_MAILBOX_WORK_ACTIVE) != 0) {
        return (int32_t)STATUS_IO_TIMEOUT;
    }
    if (!adapter->RtkitTransportState.rtkit.booted) {
        /* A partial boot cannot accept sleep/quiesce: the runtime rejects both
         * before sending anything. Use the proven AppleAgxGpu recovery edge
         * instead. Stop ASC, verify the independent CPU-status readback, then
         * and only then mark firmware DMA quiesced and release mappings. */
        if (adapter->AscCpuStarted) {
            ntasi_asc_cpu_stop(&adapter->AscTransport);
            if (ntasi_asc_cpu_running(&adapter->AscTransport)) {
                return (int32_t)STATUS_DEVICE_HARDWARE_ERROR;
            }
            adapter->AscCpuStarted = FALSE;
        } else if (ntasi_asc_cpu_running(&adapter->AscTransport)) {
            return (int32_t)STATUS_DEVICE_HARDWARE_ERROR;
        }
        (VOID)ntasi_agx_rtkit_transport_mark_firmware_quiesced(
            &adapter->RtkitTransportState);
        result = ntasi_agx_rtkit_transport_retry_release(
            &adapter->RtkitTransportState);
        if (result == NTASI_AGX_RTKIT_TRANSPORT_OK) {
            result = ntasi_agx_rtkit_transport_release(
                &adapter->RtkitTransportState);
        }
    } else {
        result = ntasi_agx_rtkit_transport_sleep(
            &adapter->RtkitTransportState);
        if (result != NTASI_AGX_RTKIT_TRANSPORT_OK) {
            result = ntasi_agx_rtkit_transport_quiesce(
                &adapter->RtkitTransportState);
        }
    }
    if (result == NTASI_AGX_RTKIT_TRANSPORT_OK) {
        adapter->InitdataPublished = FALSE;
        (VOID)InterlockedExchange(&adapter->MailboxRingHead, 0);
        (VOID)InterlockedExchange(&adapter->MailboxRingTail, 0);
        (VOID)InterlockedExchange(&adapter->ApplicationRingHead, 0);
        (VOID)InterlockedExchange(&adapter->ApplicationRingTail, 0);
    }
    return AgxwFirmwareRtkitStatus(result);
}

static int32_t AgxwFirmwareStartEndpoint(void *Context, uint8_t Endpoint)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)Context;

    if (adapter == NULL) {
        return (int32_t)STATUS_INVALID_PARAMETER;
    }
    return AgxwFirmwareRtkitStatus(
        ntasi_agx_rtkit_transport_start_endpoint(
            &adapter->RtkitTransportState, Endpoint));
}

static int32_t AgxwFirmwareStartFirmwareEndpoint(void *Context)
{
    return AgxwFirmwareStartEndpoint(Context, NTASI_AGX_EP_FIRMWARE);
}

static int32_t AgxwFirmwareStartDoorbellEndpoint(void *Context)
{
    return AgxwFirmwareStartEndpoint(Context, NTASI_AGX_EP_DOORBELL);
}

static int32_t AgxwFirmwareSend(void *Context, uint8_t Endpoint,
                                uint64_t Payload)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)Context;

    if (adapter == NULL) {
        return (int32_t)STATUS_INVALID_PARAMETER;
    }
    return AgxwFirmwareRtkitStatus(
        ntasi_agx_rtkit_transport_send(
            &adapter->RtkitTransportState, Endpoint, Payload));
}

static int32_t AgxwFirmwareSendInit(void *Context, uint64_t RootDeviceAddress)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)Context;
    int32_t status = AgxwFirmwareSend(
        Context, NTASI_AGX_EP_FIRMWARE,
        ntasi_agx_msg_init(RootDeviceAddress));

    if (status == 0 && adapter != NULL) {
        adapter->InitdataPublished = TRUE;

        /* Latch where fw_status physically lives while the graph is still
         * published. Recovery tears the graph down before diagnostics are
         * persisted, so this is the only point at which the address can be
         * captured for later hypervisor-side reads. */
        adapter->FirmwareStatusPhysicalLatched = 0ull;
        if (adapter->InitdataAllocationCount >
            NTASI_AGX_INITDATA_ALLOC_FW_STATUS) {
            const PAGXW_INITDATA_ALLOCATION fwStatusRecord =
                &adapter->InitdataAllocations[
                    NTASI_AGX_INITDATA_ALLOC_FW_STATUS];

            if (fwStatusRecord->Backing.Mdl != NULL &&
                fwStatusRecord->Backing.CpuAddress != NULL &&
                fwStatusRecord->Backing.Size >=
                    sizeof(struct ntasi_agx_initdata_fw_status)) {
                const PPFN_NUMBER pfns =
                    MmGetMdlPfnArray(fwStatusRecord->Backing.Mdl);

                if (pfns != NULL) {
                    adapter->FirmwareStatusPhysicalLatched =
                        ((uint64_t)pfns[0] << PAGE_SHIFT) +
                        (uint64_t)MmGetMdlByteOffset(
                            fwStatusRecord->Backing.Mdl);
                }
            }
        }
    }
    return status;
}

static int32_t AgxwFirmwareSendDeviceControl(void *Context)
{
    return AgxwFirmwareSend(
        Context, NTASI_AGX_EP_DOORBELL,
        ntasi_agx_msg_doorbell(NTASI_AGX_DOORBELL_DEVCTRL));
}

static int32_t AgxwFirmwareSendKick(void *Context)
{
    return AgxwFirmwareSend(
        Context, NTASI_AGX_EP_DOORBELL,
        ntasi_agx_msg_doorbell(NTASI_AGX_DOORBELL_KICKFW));
}

static int32_t AgxwFirmwareCommitPower(void *Context)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)Context;
    struct ntasi_agx_initdata_g14x_v13_5_channel_layout layout;
    const struct ntasi_agx_initdata_channel_layout_entry *channel;
    PAGXW_INITDATA_ALLOCATION shared_record;
    volatile LONG *read_pointer;
    volatile LONG *write_pointer;
    LONG observed;
    LONG published;

    if (adapter == NULL || !adapter->InitdataPublished ||
        ntasi_agx_initdata_g14x_v13_5_channel_layout_make(&layout) !=
            NTASI_AGX_INITDATA_G14X_V13_5_OK) {
        return (int32_t)STATUS_INVALID_DEVICE_STATE;
    }
    channel = &layout.channels[NTASI_AGX_INITDATA_CHAN_DEVCTRL];
    shared_record = &adapter->InitdataAllocations[
        NTASI_AGX_INITDATA_ALLOC_CHANNEL_SHARED];
    if (shared_record->Backing.CpuAddress == NULL ||
        channel->state_offset > shared_record->Backing.Size ||
        NTASI_AGX_CHANSTATE_WPTR + sizeof(*write_pointer) >
            shared_record->Backing.Size - channel->state_offset) {
        return (int32_t)STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    read_pointer = (volatile LONG *)((uint8_t *)
        shared_record->Backing.CpuAddress + channel->state_offset +
        NTASI_AGX_CHANSTATE_RPTR);
    write_pointer = (volatile LONG *)((uint8_t *)
        shared_record->Backing.CpuAddress + channel->state_offset +
        NTASI_AGX_CHANSTATE_WPTR);
    KeMemoryBarrier();
    observed = *read_pointer;
    published = *write_pointer;
    if (published != 1 || (observed != 0 && observed != 1)) {
        return (int32_t)STATUS_DEVICE_PROTOCOL_ERROR;
    }
    /* rptr=0 is the source-verified asynchronous outcome immediately after
     * KickFW. It is acceptable only because dxgkrnl has a real ISR/DPC and
     * this adapter owns a preallocated PASSIVE replay worker. */
    if (observed == 0 &&
        (adapter->MailboxRing == NULL || adapter->ApplicationRing == NULL ||
         adapter->DxgkInterfaceSize < RTL_SIZEOF_THROUGH_FIELD(
             DXGKRNL_INTERFACE, DxgkCbNotifyDpc) ||
         adapter->DxgkInterface.DxgkCbQueueDpc == NULL ||
         adapter->DxgkInterface.DxgkCbNotifyDpc == NULL)) {
        return (int32_t)STATUS_DEVICE_NOT_READY;
    }
    return AgxwCommitPower(Context);
}

static int32_t AgxwFirmwareResultStatus(PAGXW_ADAPTER Adapter, int Result)
{
    if (Result == AGXW_FIRMWARE_OK) {
        return 0;
    }
    if (Adapter != NULL) {
        if (Result == AGXW_FIRMWARE_ERR_RECOVERY_REQUIRED ||
            Adapter->FirmwareState.recovery_required != 0u) {
            return AGXW_HW_BACKEND_ACQUIRE_RETAINED;
        }
        if (!NT_SUCCESS((NTSTATUS)Adapter->FirmwareState.platform_status)) {
            return Adapter->FirmwareState.platform_status;
        }
        if (!NT_SUCCESS((NTSTATUS)Adapter->FirmwareState.release_status)) {
            return Adapter->FirmwareState.release_status;
        }
    }
    switch (Result) {
    case AGXW_FIRMWARE_ERR_BACKEND_UNAVAILABLE:
        return (int32_t)STATUS_NOT_SUPPORTED;
    case AGXW_FIRMWARE_ERR_STATE:
        return (int32_t)STATUS_INVALID_DEVICE_STATE;
    default:
        return (int32_t)STATUS_UNSUCCESSFUL;
    }
}

_Use_decl_annotations_
int32_t AgxwAcquireFirmwareHandoff(void *Context)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)Context;
    int result;

    if (adapter == NULL || !adapter->RtkitInitialized ||
        !adapter->HandoffValidated || adapter->FirmwareBooted) {
        return (int32_t)STATUS_INVALID_DEVICE_STATE;
    }
    (VOID)InterlockedExchange(&adapter->MailboxPoisoned, 0);
    (VOID)InterlockedExchange(&adapter->MailboxOverflow, 0);
    result = agxw_firmware_start(
        &adapter->FirmwareState, &adapter->FirmwareOps);
    if (result == AGXW_FIRMWARE_OK) {
        adapter->InitData = &adapter->InitdataPlan;
        adapter->FirmwareBooted = TRUE;
        return 0;
    }
    AgxwMailboxQueueWorker(adapter);
    return AgxwFirmwareResultStatus(adapter, result);
}

_Use_decl_annotations_
int32_t AgxwReleaseFirmwareHandoff(void *Context)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)Context;
    int result;

    if (adapter == NULL) {
        return (int32_t)STATUS_INVALID_PARAMETER;
    }
    AgxwNoteFirmwareDown(adapter);
    result = agxw_firmware_stop(
        &adapter->FirmwareState, &adapter->FirmwareOps);
    if (result == AGXW_FIRMWARE_OK) {
        adapter->InitData = NULL;
        return 0;
    }
    /* Which sub-step of the handoff completed before it failed.  On a restart
     * this is the difference between "the firmware never booted" and "it
     * booted but refused our initdata". */
    {
        const struct agxw_firmware_state *fw = &adapter->FirmwareState;
        LONG flags = 0;

        if (fw->initdata_ready)            flags |= 1L << 0;
        if (fw->heaps_ready)               flags |= 1L << 1;
        if (fw->rtkit_booted)              flags |= 1L << 2;
        if (fw->power_auto_enabled)        flags |= 1L << 3;
        if (fw->firmware_endpoint_started) flags |= 1L << 4;
        if (fw->doorbell_endpoint_started) flags |= 1L << 5;
        if (fw->init_published)            flags |= 1L << 6;
        if (fw->device_control_sent)       flags |= 1L << 7;
        if (fw->kick_firmware_sent)        flags |= 1L << 8;
        if (fw->power_committed)           flags |= 1L << 9;
        if (fw->started)                   flags |= 1L << 10;
        if (fw->transition_active)         flags |= 1L << 11;
        if (fw->recovery_required)         flags |= 1L << 12;
        (VOID)InterlockedExchange(&AgxwFirmwareStartFlags, flags);
        (VOID)InterlockedExchange(&AgxwFirmwareStartResult, (LONG)result);
        (VOID)InterlockedExchange(&AgxwFirmwarePlatformStatus,
                                  (LONG)fw->platform_status);
    }
    return AgxwFirmwareResultStatus(adapter, result);
}

_Use_decl_annotations_
NTSTATUS AgxwRestartFirmwareRetained(PAGXW_ADAPTER Adapter)
{
    NTSTATUS status;
    int result;

    if (Adapter == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL ||
        !Adapter->AscCpuStarted || !Adapter->RtkitInitialized ||
        !Adapter->InitdataGraphReady || Adapter->InitdataPublished ||
        Adapter->FirmwareBooted || Adapter->HeapSetState == NULL)
        return STATUS_INVALID_DEVICE_STATE;
    result = agxw_firmware_restart_retained(
        &Adapter->FirmwareState, &Adapter->FirmwareOps);
    if (result == AGXW_FIRMWARE_OK) {
        Adapter->InitData = &Adapter->InitdataPlan;
        Adapter->FirmwareBooted = TRUE;
        return STATUS_SUCCESS;
    }
    AgxwNoteFirmwareDown(Adapter);
    status = !NT_SUCCESS((NTSTATUS)Adapter->FirmwareState.platform_status)
                 ? (NTSTATUS)Adapter->FirmwareState.platform_status
                 : !NT_SUCCESS(
                       (NTSTATUS)Adapter->FirmwareState.release_status)
                       ? (NTSTATUS)Adapter->FirmwareState.release_status
                       : STATUS_DEVICE_HARDWARE_ERROR;
    /* The portable failure transaction asks the RTKit platform to quiesce.
     * Verify that its strongest postcondition (ASC STOP) is real before the
     * DDI reports the exact primary error. */
    if (!NT_SUCCESS(AgxwStopRestartedAscCpu(Adapter)))
        return STATUS_DEVICE_HARDWARE_ERROR;
    return status;
}

VOID AgxwInitializeFirmwareHandoff(PAGXW_ADAPTER Adapter)
{
    RtlZeroMemory(&Adapter->FirmwareOps, sizeof(Adapter->FirmwareOps));
    Adapter->FirmwareOps.context = Adapter;
    Adapter->FirmwareOps.build_initdata = AgxwFirmwareBuildInitdata;
    Adapter->FirmwareOps.release_initdata = AgxwFirmwareReleaseInitdata;
    Adapter->FirmwareOps.initialize_heaps = AgxwFirmwareInitializeHeaps;
    Adapter->FirmwareOps.release_heaps = AgxwFirmwareReleaseHeaps;
    Adapter->FirmwareOps.boot_rtkit = AgxwFirmwareBootRtkit;
    Adapter->FirmwareOps.quiesce_rtkit = AgxwFirmwareQuiesceRtkit;
    Adapter->FirmwareOps.enable_power_auto = AgxwEnablePowerAuto;
    Adapter->FirmwareOps.start_firmware_endpoint =
        AgxwFirmwareStartFirmwareEndpoint;
    Adapter->FirmwareOps.start_doorbell_endpoint =
        AgxwFirmwareStartDoorbellEndpoint;
    Adapter->FirmwareOps.send_init = AgxwFirmwareSendInit;
    Adapter->FirmwareOps.send_device_control_doorbell =
        AgxwFirmwareSendDeviceControl;
    Adapter->FirmwareOps.send_kick_firmware_doorbell = AgxwFirmwareSendKick;
    Adapter->FirmwareOps.commit_power = AgxwFirmwareCommitPower;
    agxw_firmware_state_init(&Adapter->FirmwareState);
}
