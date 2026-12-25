/* SPDX-License-Identifier: MIT */
#include "AppleAgxWddm.h"
#include "agxw_agx3_boot.h"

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
    BOOLEAN isJ715;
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
        /* A PnP restart keeps the profile the live identity selected. */
        if (Adapter->HardwareProfile != NULL)
            return STATUS_SUCCESS;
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
    /* Generic ACPI\AURAAGX0 installs AgxwDiagnosticHardwareProfile = 0xFFFFFFFF
     * to adopt the live-ADT unified profile already admitted by preflight. */
    if (id == 0xFFFFFFFFu)
    {
        if (!Adapter->J813UnifiedResourcesReady)
            return STATUS_NOT_SUPPORTED;
        id = AgxwUnifiedExpectedProfileId(Adapter);
    }
    profile = agxw_profile_lookup(id);
    if (profile == NULL)
        return STATUS_INVALID_PARAMETER;
    /* J715 (M4, T8132 G16G, firmware 25G83): the boot probe (AppleAgxWddmJ715.c)
     * and the render-only start on the G16G job backend (core/agxw_g16_job.c),
     * nothing else. Its firmware session is the agx16 one on fixed T8132
     * addresses, never a unified PDO's (upstream's ACPI\AURA8132 PDO installs
     * AGXW_PROFILE_T8132, their 26B123 G15 backend, not this profile). */
    isJ715 = id == AGXW_PROFILE_J715;
    if (isJ715 && Adapter->StartMode != AGXW_START_MODE_CAPS_PROBE &&
        Adapter->StartMode != AGXW_START_MODE_G17_BOOT_PROBE &&
        Adapter->StartMode != AGXW_START_MODE_G17_RENDER)
        return STATUS_NOT_SUPPORTED;
    if (agxw_profile_is_unified(profile))
    {
        BOOLEAN allowProbe =
            (agxw_profile_is_agx3_dual(profile) || agxw_profile_is_g18(profile) || isJ715) &&
            (Adapter->StartMode == AGXW_START_MODE_CAPS_PROBE ||
             Adapter->StartMode == AGXW_START_MODE_G17_BOOT_PROBE ||
             Adapter->StartMode == AGXW_START_MODE_G17_RENDER);
        BOOLEAN allowUnifiedFull =
            Adapter->StartMode == AGXW_START_MODE_FULL &&
            Adapter->J813UnifiedResourcesReady &&
            id == AgxwUnifiedExpectedProfileId(Adapter);
        if (!allowProbe && !allowUnifiedFull)
            return STATUS_NOT_SUPPORTED;
        if (allowUnifiedFull && id == AGXW_PROFILE_J516C &&
            Adapter->J813UnifiedResources.gpu[0].start != AGXW_G15C_SGX_BASE)
            return STATUS_NOT_SUPPORTED;
        if (allowUnifiedFull && id == AGXW_PROFILE_J514S &&
            Adapter->J813UnifiedResources.gpu[0].start != AGXW_G15S_SGX_BASE)
            return STATUS_NOT_SUPPORTED;
    }
    if (id == AGXW_PROFILE_T6000_G13 &&
        Adapter->StartMode != AGXW_START_MODE_FULL)
        return STATUS_NOT_SUPPORTED;
    /* The G17/G18 startup probe/render modes require a dual-ASC AGX3 or G18G
     * profile, or J715 (its own G16G session); unified PDOs must match their
     * exact ACPI HWID profile (so never J715). */
    if (!(agxw_profile_is_agx3_dual(profile) || agxw_profile_is_g18(profile) || isJ715) &&
        (Adapter->StartMode == AGXW_START_MODE_G17_BOOT_PROBE ||
         Adapter->StartMode == AGXW_START_MODE_G17_RENDER))
        return STATUS_NOT_SUPPORTED;
    if (Adapter->J813UnifiedResourcesReady &&
        id != AgxwUnifiedExpectedProfileId(Adapter))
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
    if (agxw_profile_is_unified(profile) || isJ715)
    {
        /* The requested profile must not impersonate measured GET_PARAMS
         * (J715: AgxwG17PublishParams fills them from the agx16 boot). */
        Adapter->Identity.chip_id = 0;
        Adapter->Identity.gpu_generation = 0;
        Adapter->Identity.gpu_variant = 0;
        Adapter->Identity.gpu_revision = 0;
        Adapter->Identity.features = 0;
    }
    return STATUS_SUCCESS;
}

NTSTATUS AgxwAdoptMeasuredGpuProfile(PAGXW_ADAPTER Adapter,
                                     uint32_t GpuGeneration)
{
    const struct agxw_hardware_profile *profile;

    if (Adapter == NULL)
        return STATUS_INVALID_PARAMETER;
    /* An explicit J813/J516C diagnostic profile is not overridden by the
     * fused identity; it exists to exercise those profiles on other parts. */
    if (Adapter->HardwareProfile != NULL &&
        Adapter->HardwareProfile->id != AGXW_PROFILE_G14)
        return STATUS_SUCCESS;
    if (GpuGeneration == 13u)
        profile = agxw_profile_lookup(AGXW_PROFILE_T6000_G13);
    else if (GpuGeneration == 14u)
        profile = agxw_profile_lookup(AGXW_PROFILE_G14);
    else
        return STATUS_NOT_SUPPORTED;
    if (profile == NULL)
        return STATUS_NOT_SUPPORTED;
    if ((Adapter->Started || Adapter->FirmwareBooted ||
         Adapter->HardwarePrepared || Adapter->VmTable.live_count ||
         Adapter->UserUat.live_count) &&
        Adapter->HardwareProfile != profile)
        return STATUS_INVALID_DEVICE_STATE;
    Adapter->HardwareProfile = profile;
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
    if (agxw_profile_is_unified(profile))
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
    static const WCHAR bios[] = L"Aura/Mu";
    const char *archName;
    ULONG i;

    if (Query->OutputDataSize < sizeof(*version))
    {
        return STATUS_BUFFER_TOO_SMALL;
    }
    version = (struct agxw_gpu_version_wire *)Query->pOutputData;
    RtlZeroMemory(version, Query->OutputDataSize);
    RtlCopyMemory(version->BiosVersion, bios, sizeof(bios));
    archName = agxw_profile_name(AgxwHardwareProfile(Adapter));
    for (i = 0u; i + 1u < AGXW_GPU_VERSION_NAME_LENGTH && archName[i] != '\0'; i++)
        version->GpuArchitecture[i] = (WCHAR)(unsigned char)archName[i];
    version->GpuArchitecture[i] = L'\0';
    return STATUS_SUCCESS;
}
