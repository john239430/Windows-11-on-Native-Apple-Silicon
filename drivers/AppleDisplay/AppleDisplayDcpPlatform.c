/* SPDX-License-Identifier: MIT */
#include "AppleDisplayDcpPlatform.h"

static VOID AppleDisplayDcpUnmapAll(
    _Inout_ PAPPLE_DISPLAY_DCP_PLATFORM Platform)
{
    SIZE_T Role;

    for (Role = 0; Role < ASI_DISP_DCP_RESOURCE_COUNT; Role++) {
        if (Platform->Mmio[Role].Base != NULL) {
            MmUnmapIoSpace(Platform->Mmio[Role].Base,
                           Platform->Mmio[Role].Length);
            RtlZeroMemory(&Platform->Mmio[Role],
                          sizeof(Platform->Mmio[Role]));
        }
    }
}

NTSTATUS AppleDisplayDcpPlatformPrepare(
    _In_opt_ PCM_RESOURCE_LIST TranslatedResources,
    _Out_ PAPPLE_DISPLAY_DCP_PLATFORM Platform)
{
    struct asi_disp_dcp_memory_resource
        Memory[ASI_DISP_DCP_MEMORY_RESOURCE_COUNT];
    struct asi_disp_dcp_resource_inventory Inventory;
    uint32_t Interrupts[ASI_DISP_DCP_INTERRUPT_COUNT];
    SIZE_T MemoryCount = 0;
    SIZE_T InterruptCount = 0;
    ULONG FullIndex;
    int CoreStatus;

    if (Platform == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    RtlZeroMemory(Platform, sizeof(*Platform));
    if (TranslatedResources == NULL) {
        return STATUS_NOT_FOUND;
    }
    for (FullIndex = 0; FullIndex < TranslatedResources->Count;
         FullIndex++) {
        PCM_FULL_RESOURCE_DESCRIPTOR Full =
            &TranslatedResources->List[FullIndex];
        ULONG PartialIndex;

        for (PartialIndex = 0;
             PartialIndex < Full->PartialResourceList.Count;
             PartialIndex++) {
            PCM_PARTIAL_RESOURCE_DESCRIPTOR Descriptor =
                &Full->PartialResourceList.PartialDescriptors[PartialIndex];

            if (Descriptor->Type == CmResourceTypeMemory) {
                if (MemoryCount >= ASI_DISP_DCP_MEMORY_RESOURCE_COUNT ||
                    Descriptor->u.Memory.Start.QuadPart < 0) {
                    return STATUS_DEVICE_CONFIGURATION_ERROR;
                }
                Memory[MemoryCount].start =
                    (uint64_t)Descriptor->u.Memory.Start.QuadPart;
                Memory[MemoryCount].length = Descriptor->u.Memory.Length;
                MemoryCount++;
            } else if (Descriptor->Type == CmResourceTypeInterrupt) {
                if (InterruptCount >= ASI_DISP_DCP_INTERRUPT_COUNT ||
                    (Descriptor->Flags & CM_RESOURCE_INTERRUPT_MESSAGE) != 0 ||
                    (Descriptor->Flags & CM_RESOURCE_INTERRUPT_LATCHED) != 0 ||
                    Descriptor->ShareDisposition != CmResourceShareDeviceExclusive) {
                    return STATUS_DEVICE_CONFIGURATION_ERROR;
                }
                Interrupts[InterruptCount++] = Descriptor->u.Interrupt.Vector;
            }
        }
    }
    if (MemoryCount == 0 && InterruptCount == 0) {
        return STATUS_NOT_FOUND;
    }
    CoreStatus = asi_disp_dcp_resources_validate(
        Memory, MemoryCount, Interrupts, InterruptCount, &Inventory);
    if (CoreStatus != ASI_DISP_DCP_RESOURCE_OK) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    return AppleDisplayDcpPlatformPrepareInventory(&Inventory, Platform);
}

NTSTATUS AppleDisplayDcpPlatformPrepareInventory(
    _In_ const struct asi_disp_dcp_resource_inventory *Inventory,
    _Out_ PAPPLE_DISPLAY_DCP_PLATFORM Platform)
{
    struct asi_disp_dcp_memory_resource
        memory[ASI_DISP_DCP_MEMORY_RESOURCE_COUNT];
    struct asi_disp_dcp_resource_inventory validated;
    uint32_t interrupts[ASI_DISP_DCP_INTERRUPT_COUNT];
    SIZE_T memory_count;
    SIZE_T interrupt_count;
    SIZE_T Role;
    int CoreStatus;

    if (Inventory == NULL || Platform == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    memory_count = ASI_DISP_DCP_RESOURCE_COUNT;
    for (Role = 0; Role < ASI_DISP_DCP_RESOURCE_COUNT; Role++) {
        memory[Role] = Inventory->memory[Role];
    }
    if (Inventory->boot_framebuffer_present) {
        memory[memory_count++] = Inventory->boot_framebuffer;
    }
    /* Rebuild the granted vectors densely. Inventory->interrupts[] is indexed
     * by ROLE, so a 935-only grant leaves slots 0..3 zero; copying five slots
     * verbatim fed {0,0,0,0,935} back in and the by-value match rejected the
     * zeros. */
    interrupt_count = asi_disp_dcp_resources_granted_interrupts(
        Inventory, interrupts, ARRAYSIZE(interrupts));
    CoreStatus = asi_disp_dcp_resources_validate(
        memory, memory_count, interrupts, interrupt_count, &validated);
    if (CoreStatus != ASI_DISP_DCP_RESOURCE_OK) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    RtlZeroMemory(Platform, sizeof(*Platform));
    Platform->Inventory = validated;
    for (Role = 0; Role < ASI_DISP_DCP_RESOURCE_COUNT; Role++) {
        Platform->Mmio[Role].PhysicalAddress.QuadPart =
            (LONGLONG)Platform->Inventory.memory[Role].start;
        Platform->Mmio[Role].Length =
            (SIZE_T)Platform->Inventory.memory[Role].length;
        Platform->Mmio[Role].Base = MmMapIoSpaceEx(
            Platform->Mmio[Role].PhysicalAddress,
            Platform->Mmio[Role].Length, PAGE_READWRITE | PAGE_NOCACHE);
        if (Platform->Mmio[Role].Base == NULL) {
            AppleDisplayDcpUnmapAll(Platform);
            return STATUS_INSUFFICIENT_RESOURCES;
        }
    }
    {
        BOOLEAN IsT6000 =
            Platform->Inventory.memory[ASI_DISP_DCP_RESOURCE_REG0].start ==
            ASI_DISP_T6000_DCP_REG0_BASE;
        BOOLEAN PiodmaAttached = FALSE;

        if (IsT6000) {
            uint64_t ChosenIovaBase = 0;
            uint32_t Slot;
            const uint64_t *DcpRoot;
            const uint64_t *DispRoot;
            const uint64_t *PiodmaRoot = NULL;

            if (!NT_SUCCESS(AppleDisplayDartPlatformAttachT6000Mmio(
                    &Platform->DcpDart,
                    Platform->Mmio[ASI_DISP_DCP_RESOURCE_DCP_DART].Base,
                    Platform->Mmio[ASI_DISP_DCP_RESOURCE_DCP_DART].Length,
                    APPLE_DISPLAY_T6000_DCP_DART_SID)) ||
                !NT_SUCCESS(AppleDisplayDartPlatformAttachT6000Mmio(
                    &Platform->ScanoutDart,
                    Platform->Mmio[ASI_DISP_DCP_RESOURCE_DISP0_DART].Base,
                    Platform->Mmio[ASI_DISP_DCP_RESOURCE_DISP0_DART].Length,
                    APPLE_DISPLAY_SCANOUT_DART_SID))) {
                (void)AppleDisplayDartPlatformRelease(&Platform->ScanoutDart);
                (void)AppleDisplayDartPlatformRelease(&Platform->DcpDart);
                AppleDisplayDcpUnmapAll(Platform);
                return STATUS_DEVICE_CONFIGURATION_ERROR;
            }
            if (NT_SUCCESS(AppleDisplayDartPlatformAttachT6000Mmio(
                    &Platform->PiodmaDart,
                    Platform->Mmio[ASI_DISP_DCP_RESOURCE_DISP0_DART].Base,
                    Platform->Mmio[ASI_DISP_DCP_RESOURCE_DISP0_DART].Length,
                    APPLE_DISPLAY_PIODMA_DART_SID))) {
                PiodmaAttached = TRUE;
                if (Platform->PiodmaDart.Snapshot.root_physical !=
                    Platform->ScanoutDart.Snapshot.root_physical) {
                    PiodmaRoot = (const uint64_t *)Platform->PiodmaDart.RootVa;
                }
            }
            DcpRoot = (const uint64_t *)Platform->DcpDart.RootVa;
            DispRoot = (const uint64_t *)Platform->ScanoutDart.RootVa;
            for (Slot = 8u; Slot <= 118u; Slot++) {
                uint32_t Run;
                BOOLEAN FreeRun = TRUE;

                for (Run = 0u; Run < NTASI_DART_HANDOFF_MAX_WINDOWS; Run++) {
                    if (DcpRoot[Slot + Run] != 0u ||
                        DispRoot[Slot + Run] != 0u ||
                        (PiodmaRoot != NULL && PiodmaRoot[Slot + Run] != 0u)) {
                        FreeRun = FALSE;
                        break;
                    }
                }
                if (FreeRun) {
                    ChosenIovaBase =
                        (uint64_t)Slot * NTASI_DART_HANDOFF_WINDOW_SIZE;
                    break;
                }
            }
            if (ChosenIovaBase == 0u ||
                !NT_SUCCESS(AppleDisplayDartPlatformInitHandoff(
                    &Platform->DcpDart, ChosenIovaBase,
                    APPLE_DISPLAY_DART_IOVA_LENGTH)) ||
                !NT_SUCCESS(AppleDisplayDartPlatformInitHandoff(
                    &Platform->ScanoutDart, ChosenIovaBase,
                    APPLE_DISPLAY_DART_IOVA_LENGTH)) ||
                (PiodmaAttached && PiodmaRoot != NULL &&
                 !NT_SUCCESS(AppleDisplayDartPlatformInitHandoff(
                     &Platform->PiodmaDart, ChosenIovaBase,
                     APPLE_DISPLAY_DART_IOVA_LENGTH)))) {
                (void)AppleDisplayDartPlatformRelease(&Platform->PiodmaDart);
                (void)AppleDisplayDartPlatformRelease(&Platform->ScanoutDart);
                (void)AppleDisplayDartPlatformRelease(&Platform->DcpDart);
                AppleDisplayDcpUnmapAll(Platform);
                return STATUS_DEVICE_CONFIGURATION_ERROR;
            }
        } else {
            if (!NT_SUCCESS(AppleDisplayDartPlatformAttach(
                    &Platform->DcpDart,
                    Platform->Mmio[ASI_DISP_DCP_RESOURCE_DCP_DART].Base,
                    Platform->Mmio[ASI_DISP_DCP_RESOURCE_DCP_DART].Length,
                    APPLE_DISPLAY_DCP_DART_SID)) ||
                !NT_SUCCESS(AppleDisplayDartPlatformAttach(
                    &Platform->ScanoutDart,
                    Platform->Mmio[ASI_DISP_DCP_RESOURCE_DISP0_DART].Base,
                    Platform->Mmio[ASI_DISP_DCP_RESOURCE_DISP0_DART].Length,
                    APPLE_DISPLAY_SCANOUT_DART_SID))) {
                (void)AppleDisplayDartPlatformRelease(&Platform->ScanoutDart);
                (void)AppleDisplayDartPlatformRelease(&Platform->DcpDart);
                AppleDisplayDcpUnmapAll(Platform);
                return STATUS_DEVICE_CONFIGURATION_ERROR;
            }
            if (NT_SUCCESS(AppleDisplayDartPlatformAttach(
                    &Platform->PiodmaDart,
                    Platform->Mmio[ASI_DISP_DCP_RESOURCE_DISP0_DART].Base,
                    Platform->Mmio[ASI_DISP_DCP_RESOURCE_DISP0_DART].Length,
                    APPLE_DISPLAY_PIODMA_DART_SID))) {
                PiodmaAttached = TRUE;
            }
        }
        if (!NT_SUCCESS(AppleDisplayRtkitPlatformPrepare(
                &Platform->Rtkit,
                Platform->Mmio[ASI_DISP_DCP_RESOURCE_REG3].Base,
                Platform->Mmio[ASI_DISP_DCP_RESOURCE_REG3].Length,
                &Platform->DcpDart))) {
            (void)AppleDisplayDartPlatformRelease(&Platform->PiodmaDart);
            (void)AppleDisplayDartPlatformRelease(&Platform->ScanoutDart);
            (void)AppleDisplayDartPlatformRelease(&Platform->DcpDart);
            AppleDisplayDcpUnmapAll(Platform);
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        }
        if (PiodmaAttached) {
            Platform->Rtkit.PiodmaMapDart =
                Platform->PiodmaDart.Snapshot.root_physical ==
                        Platform->ScanoutDart.Snapshot.root_physical
                    ? &Platform->ScanoutDart
                    : &Platform->PiodmaDart;
            Platform->Rtkit.PiodmaSidDart = &Platform->PiodmaDart;
        }
    }
    Platform->PollingOnly = Platform->Inventory.polling_only ? TRUE : FALSE;
    Platform->InterruptsReady =
        Platform->Inventory.interrupts_ready ? TRUE : FALSE;
    Platform->Present = TRUE;
    return STATUS_SUCCESS;
}

NTSTATUS AppleDisplayDcpPlatformRelease(
    _Inout_ PAPPLE_DISPLAY_DCP_PLATFORM Platform)
{
    NTSTATUS Status;

    if (Platform == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    Status = AppleDisplayRtkitPlatformRelease(&Platform->Rtkit);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    /* Piodma mappings were unmapped by the Rtkit teardown above (client
     * reset walks unmap_piodma before release_mapping). */
    Status = AppleDisplayDartPlatformRelease(&Platform->PiodmaDart);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    Status = AppleDisplayDartPlatformRelease(&Platform->ScanoutDart);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    Status = AppleDisplayDartPlatformRelease(&Platform->DcpDart);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    AppleDisplayDcpUnmapAll(Platform);
    RtlZeroMemory(Platform, sizeof(*Platform));
    return STATUS_SUCCESS;
}

NTSTATUS AppleDisplayDcpPlatformAdoptInheritedFramebuffer(
    _Inout_ PAPPLE_DISPLAY_DCP_PLATFORM Platform,
    _In_ PHYSICAL_ADDRESS PhysicalAddress, _In_ SIZE_T Length,
    _In_ uint32_t Stride, _In_ uint32_t Width, _In_ uint32_t Height,
    _Out_opt_ PHYSICAL_ADDRESS *OutResolvedPhysicalAddress)
{
    uint64_t DcpDva;
    uint64_t ScanoutDva;
    PHYSICAL_ADDRESS ResolvedPhysical = PhysicalAddress;
    NTSTATUS Status;

    if (OutResolvedPhysicalAddress != NULL) {
        OutResolvedPhysicalAddress->QuadPart = 0;
    }
    if (Platform == NULL || !Platform->Present ||
        PhysicalAddress.QuadPart <= 0 || Length == 0) {
        return STATUS_INVALID_PARAMETER;
    }
    Platform->InheritedFramebufferReady = FALSE;
    Platform->InheritedFramebufferDva = 0;
    Platform->InheritedFramebufferLength = 0;
    Status = AppleDisplayDartPlatformFindInheritedMapping(
        &Platform->DcpDart, (uint64_t)PhysicalAddress.QuadPart,
        (uint64_t)Length, &DcpDva);
    if (NT_SUCCESS(Status)) {
        Status = AppleDisplayDartPlatformFindInheritedMapping(
            &Platform->ScanoutDart, (uint64_t)PhysicalAddress.QuadPart,
            (uint64_t)Length, &ScanoutDva);
        if (!NT_SUCCESS(Status)) {
            return Status;
        }
        if (DcpDva != ScanoutDva) {
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        }
    } else if (Status == STATUS_NOT_FOUND && Platform->DcpDart.IsT6000) {
        PHYSICAL_ADDRESS DiscoveredPa;
        uint64_t DiscoveredLength = 0;

        DiscoveredPa.QuadPart = 0;
        Status = AppleDisplayDcpPlatformDiscoverInheritedFramebuffer(
            Platform, (uint64_t)Length, &DiscoveredPa, &DcpDva,
            &DiscoveredLength);
        if (!NT_SUCCESS(Status)) {
            return Status;
        }
        ResolvedPhysical = DiscoveredPa;
    } else {
        return Status;
    }
    Platform->InheritedFramebufferDva = DcpDva;
    Platform->InheritedFramebufferLength = Length;
    Status = AppleDisplayRtkitPlatformConfigureSurface(
        &Platform->Rtkit, DcpDva, Stride, Width, Height);
    if (!NT_SUCCESS(Status)) {
        Platform->InheritedFramebufferDva = 0;
        Platform->InheritedFramebufferLength = 0;
        return Status;
    }
    Platform->InheritedFramebufferReady = TRUE;
    if (OutResolvedPhysicalAddress != NULL) {
        *OutResolvedPhysicalAddress = ResolvedPhysical;
    }
    return STATUS_SUCCESS;
}

NTSTATUS AppleDisplayDcpPlatformDiscoverInheritedFramebuffer(
    _In_ PAPPLE_DISPLAY_DCP_PLATFORM Platform, _In_ uint64_t MinimumLength,
    _Out_ PHYSICAL_ADDRESS *PhysicalAddress, _Out_ uint64_t *DeviceAddress,
    _Out_ uint64_t *MappedLength)
{
    if (Platform == NULL || PhysicalAddress == NULL || DeviceAddress == NULL ||
        MappedLength == NULL || !Platform->Present || MinimumLength == 0) {
        return STATUS_INVALID_PARAMETER;
    }
    return AppleDisplayDartPlatformFindUniqueCommonMapping(
        &Platform->DcpDart, &Platform->ScanoutDart, MinimumLength,
        PhysicalAddress, DeviceAddress, MappedLength);
}
