/* SPDX-License-Identifier: MIT */
#include "AppleAgxWddm.h"

/* No INF installs this value. It selects an inert diagnostic profile only;
 * trusted J813 resource/identity and firmware ownership are separate work. */
NTSTATUS AgxwSelectHardwareProfile(PAGXW_ADAPTER Adapter)
{
    HANDLE key = NULL;
    UNICODE_STRING name;
    NTSTATUS status;
    ULONG bytes = 0, id = AGXW_PROFILE_G14;
    UCHAR buffer[sizeof(KEY_VALUE_PARTIAL_INFORMATION) + sizeof(ULONG)];
    const struct agxw_hardware_profile *profile;
    if (Adapter == NULL || Adapter->PhysicalDeviceObject == NULL)
        return STATUS_INVALID_PARAMETER;

    status = IoOpenDeviceRegistryKey(Adapter->PhysicalDeviceObject,
                                     PLUGPLAY_REGKEY_DRIVER, KEY_READ, &key);
    if (!NT_SUCCESS(status))
        return status;
    RtlInitUnicodeString(&name, L"AgxwDiagnosticHardwareProfile");
    RtlZeroMemory(buffer, sizeof(buffer));
    status = ZwQueryValueKey(key, &name, KeyValuePartialInformation, buffer,
                             sizeof(buffer), &bytes);
    ZwClose(key);
    if (status == STATUS_OBJECT_NAME_NOT_FOUND)
    {
        id = AGXW_PROFILE_G14;
    }
    else if (!NT_SUCCESS(status))
    {
        return status;
    }
    else
    {
        const KEY_VALUE_PARTIAL_INFORMATION *value = (const void *)buffer;
        if (bytes < FIELD_OFFSET(KEY_VALUE_PARTIAL_INFORMATION, Data) + sizeof(id) ||
            bytes > sizeof(buffer) || value->Type != REG_DWORD ||
            value->DataLength != sizeof(id))
            return STATUS_INVALID_PARAMETER;
        RtlCopyMemory(&id, value->Data, sizeof(id));
    }
    profile = agxw_profile_lookup(id);
    if (profile == NULL)
        return STATUS_INVALID_PARAMETER;
    if (id == AGXW_PROFILE_J813 && Adapter->StartMode != AGXW_START_MODE_CAPS_PROBE &&
        Adapter->StartMode != AGXW_START_MODE_G17_BOOT_PROBE &&
        Adapter->StartMode != AGXW_START_MODE_G17_RENDER &&
        !(Adapter->StartMode == AGXW_START_MODE_FULL &&
          Adapter->J813UnifiedResourcesReady && !Adapter->IsJ516cUnified))
        return STATUS_NOT_SUPPORTED;
    if (id == AGXW_PROFILE_J516C &&
        !(Adapter->StartMode == AGXW_START_MODE_FULL &&
          Adapter->J813UnifiedResourcesReady && Adapter->IsJ516cUnified))
        return STATUS_NOT_SUPPORTED;
    /* J715 (M4): the boot probe (AppleAgxWddmJ715.c) and the render-only start
     * on the G16G job backend (core/agxw_g16_job.c). */
    if (id == AGXW_PROFILE_J715 && Adapter->StartMode != AGXW_START_MODE_CAPS_PROBE &&
        Adapter->StartMode != AGXW_START_MODE_G17_BOOT_PROBE &&
        Adapter->StartMode != AGXW_START_MODE_G17_RENDER)
        return STATUS_NOT_SUPPORTED;
    /* The G17 startup is meaningless on any other profile; unified PDOs must
     * match their exact hardware profile (AURA8171 -> J813, AURA6031 -> J516C). */
    if (id != AGXW_PROFILE_J813 && id != AGXW_PROFILE_J715 &&
        (Adapter->StartMode == AGXW_START_MODE_G17_BOOT_PROBE ||
                                    Adapter->StartMode == AGXW_START_MODE_G17_RENDER ||
                                    (Adapter->J813UnifiedResourcesReady && !Adapter->IsJ516cUnified)))
        return STATUS_NOT_SUPPORTED;
    if (id != AGXW_PROFILE_J516C &&
        Adapter->J813UnifiedResourcesReady && Adapter->IsJ516cUnified)
        return STATUS_NOT_SUPPORTED;
    if (Adapter->HardwareProfile != NULL && Adapter->HardwareProfile != profile)
        return STATUS_INVALID_DEVICE_STATE;
    /* Same-profile G14 PnP restart retains the existing lifecycle contract.
     * A live or retained adapter can never acquire a new profile. */
    if ((Adapter->Started || Adapter->FirmwareBooted || Adapter->HardwarePrepared ||
         Adapter->VmTable.live_count || Adapter->UserUat.live_count) &&
        Adapter->HardwareProfile != profile)
        return STATUS_INVALID_DEVICE_STATE;
    Adapter->HardwareProfile = profile;
    if (agxw_profile_is_42bit(profile))
    {
        /* The requested profile must not impersonate measured GET_PARAMS. */
        Adapter->Identity.chip_id = 0;
        Adapter->Identity.gpu_generation = 0;
        Adapter->Identity.gpu_variant = 0;
        Adapter->Identity.gpu_revision = 0;
        Adapter->Identity.features = 0;
    }
    return STATUS_SUCCESS;
}

const struct agxw_hardware_profile *AgxwHardwareProfile(PAGXW_ADAPTER Adapter)
{
    return Adapter && Adapter->HardwareProfile ? Adapter->HardwareProfile
                                               : agxw_profile_lookup(AGXW_PROFILE_G14);
}

VOID AgxwProfileMmuCaps(PAGXW_ADAPTER Adapter, DXGK_GPUMMUCAPS *Caps)
{
    const struct agxw_hardware_profile *profile = AgxwHardwareProfile(Adapter);
    Caps->VirtualAddressBitCount = profile->uat.l0_bit;
    Caps->PageTableLevelCount = 3;
    if (agxw_profile_is_42bit(profile))
    {
        Caps->NoExecuteMemorySupported = 0;
        Caps->CacheCoherentMemorySupported = 0;
        Caps->PageTableUpdateRequireAddressSpaceIdle = 0;
    }
}

NTSTATUS AgxwProfileLevelDesc(PAGXW_ADAPTER Adapter, UINT Level,
                              DXGK_PAGE_TABLE_LEVEL_DESC *Desc)
{
    const struct agxw_hardware_profile *profile = AgxwHardwareProfile(Adapter);
    if (Desc == NULL || Level >= 3)
        return STATUS_INVALID_PARAMETER;
    RtlZeroMemory(Desc, sizeof(*Desc));
    Desc->PageTableIndexBitCount = Level == 0   ? 13
                                   : Level == 1 ? 11
                                                : profile->uat.l0_bit - 36;
    Desc->PageTableSizeInBytes = 0x4000;
    Desc->PageTableAlignmentInBytes = 0x4000;
    Desc->PageTableSegmentId = AGXW_SEGMENT_APERTURE;
    Desc->PagingProcessPageTableSegmentId = AGXW_SEGMENT_APERTURE;
    return STATUS_SUCCESS;
}

#define AGXW_GPU_VERSION_NAME_LENGTH 32u
struct agxw_gpu_version_wire
{
    WCHAR BiosVersion[AGXW_GPU_VERSION_NAME_LENGTH];
    WCHAR GpuArchitecture[AGXW_GPU_VERSION_NAME_LENGTH];
};

_Static_assert(sizeof(struct agxw_gpu_version_wire) == 128u,
               "GPU version wire ABI drift");

NTSTATUS AgxwQueryGpuVersion(PAGXW_ADAPTER Adapter,
                             const DXGKARG_QUERYADAPTERINFO *Query)
{
    struct agxw_gpu_version_wire *version;
    static const WCHAR bios[] = L"m1n1/Mu";
    static const WCHAR architecture[] = L"Apple T6020 G14S";
    static const WCHAR unverified[] = L"Unverified";
    static const WCHAR requested[] = L"Requested J813 G17 (unverified)";
    static const WCHAR j516c_bios[] = L"Aura/Mu";
    static const WCHAR j516c_arch[] = L"Apple T6031 G15C";

    if (Query->OutputDataSize < sizeof(*version))
    {
        return STATUS_BUFFER_TOO_SMALL;
    }
    version = (struct agxw_gpu_version_wire *)Query->pOutputData;
    RtlZeroMemory(version, Query->OutputDataSize);
    if (AgxwHardwareProfile(Adapter)->id == AGXW_PROFILE_J516C)
    {
        RtlCopyMemory(version->BiosVersion, j516c_bios, sizeof(j516c_bios));
        RtlCopyMemory(version->GpuArchitecture, j516c_arch, sizeof(j516c_arch));
    }
    else if (AgxwHardwareProfile(Adapter)->id == AGXW_PROFILE_J813)
    {
        RtlCopyMemory(version->BiosVersion, unverified, sizeof(unverified));
        RtlCopyMemory(version->GpuArchitecture, requested, sizeof(requested));
    }
    else
    {
        RtlCopyMemory(version->BiosVersion, bios, sizeof(bios));
        RtlCopyMemory(version->GpuArchitecture, architecture, sizeof(architecture));
    }
    return STATUS_SUCCESS;
}
