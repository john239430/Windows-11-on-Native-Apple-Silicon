/* SPDX-License-Identifier: MIT */
#ifndef ASI_APPLE_DISPLAY_DCP_PLATFORM_H
#define ASI_APPLE_DISPLAY_DCP_PLATFORM_H

#include <ntddk.h>

#include "AppleDisplayDartPlatform.h"
#include "AppleDisplayDcpResourceCore.h"
#include "AppleDisplayRtkitPlatform.h"

typedef struct _APPLE_DISPLAY_DCP_MMIO {
    PUCHAR Base;
    PHYSICAL_ADDRESS PhysicalAddress;
    SIZE_T Length;
} APPLE_DISPLAY_DCP_MMIO, *PAPPLE_DISPLAY_DCP_MMIO;

typedef struct _APPLE_DISPLAY_DCP_PLATFORM {
    struct asi_disp_dcp_resource_inventory Inventory;
    APPLE_DISPLAY_DCP_MMIO Mmio[ASI_DISP_DCP_RESOURCE_COUNT];
    APPLE_DISPLAY_DART_PLATFORM DcpDart;
    APPLE_DISPLAY_DART_PLATFORM ScanoutDart;
    /* disp0_dart stream 4, the piodma subdevice.  OPTIONAL: adopted only if
     * iBoot left the stream enabled with a valid TTBR; when it did not, the
     * member stays unattached and D201 map_piodma keeps its safe reject
     * path.  Never required by the default IBOOT boot. */
    APPLE_DISPLAY_DART_PLATFORM PiodmaDart;
    APPLE_DISPLAY_RTKIT_PLATFORM Rtkit;
    uint64_t InheritedFramebufferDva;
    uint64_t InheritedFramebufferLength;
    BOOLEAN Present;
    BOOLEAN InheritedFramebufferReady;
    BOOLEAN PollingOnly;
    BOOLEAN InterruptsReady;
} APPLE_DISPLAY_DCP_PLATFORM, *PAPPLE_DISPLAY_DCP_PLATFORM;

/* STATUS_NOT_FOUND means the resourceless rung-(a) device, not an error. */
NTSTATUS AppleDisplayDcpPlatformPrepare(
    _In_opt_ PCM_RESOURCE_LIST TranslatedResources,
    _Out_ PAPPLE_DISPLAY_DCP_PLATFORM Platform);
NTSTATUS AppleDisplayDcpPlatformPrepareInventory(
    _In_ const struct asi_disp_dcp_resource_inventory *Inventory,
    _Out_ PAPPLE_DISPLAY_DCP_PLATFORM Platform);
NTSTATUS AppleDisplayDcpPlatformRelease(
    _Inout_ PAPPLE_DISPLAY_DCP_PLATFORM Platform);
NTSTATUS AppleDisplayDcpPlatformAdoptInheritedFramebuffer(
    _Inout_ PAPPLE_DISPLAY_DCP_PLATFORM Platform,
    _In_ PHYSICAL_ADDRESS PhysicalAddress, _In_ SIZE_T Length,
    _In_ uint32_t Stride, _In_ uint32_t Width, _In_ uint32_t Height,
    _Out_opt_ PHYSICAL_ADDRESS *OutResolvedPhysicalAddress);
NTSTATUS AppleDisplayDcpPlatformDiscoverInheritedFramebuffer(
    _In_ PAPPLE_DISPLAY_DCP_PLATFORM Platform, _In_ uint64_t MinimumLength,
    _Out_ PHYSICAL_ADDRESS *PhysicalAddress, _Out_ uint64_t *DeviceAddress,
    _Out_ uint64_t *MappedLength);

#endif
