/* SPDX-License-Identifier: MIT */
#include "AppleDisplayDartPlatform.h"

static int AppleDisplayDartRead32(void *Context, uint32_t Offset,
                                  uint32_t *Value)
{
    PAPPLE_DISPLAY_DART_PLATFORM Platform = Context;

    if (Platform == NULL || Value == NULL ||
        Platform->RegisterLength < sizeof(ULONG) || (Offset & 3u) != 0 ||
        Offset > Platform->RegisterLength - sizeof(ULONG)) {
        return -1;
    }
    *Value = READ_REGISTER_ULONG(
        (volatile ULONG *)(Platform->Registers + Offset));
    return 0;
}

static int AppleDisplayDartWrite32(void *Context, uint32_t Offset,
                                   uint32_t Value)
{
    PAPPLE_DISPLAY_DART_PLATFORM Platform = Context;

    if (Platform == NULL || Platform->RegisterLength < sizeof(ULONG) ||
        (Offset & 3u) != 0 ||
        Offset > Platform->RegisterLength - sizeof(ULONG)) {
        return -1;
    }
    WRITE_REGISTER_ULONG((volatile ULONG *)(Platform->Registers + Offset),
                         Value);
    return 0;
}

static int AppleDisplayDartBarrier(void *Context)
{
    UNREFERENCED_PARAMETER(Context);
    KeMemoryBarrier();
    return 0;
}

static int AppleDisplayDartAllocateTable(void *Opaque, uint64_t **CpuAddress,
                                         uint64_t *PhysicalAddress)
{
    PAPPLE_DISPLAY_DART_PLATFORM Platform = Opaque;
    PHYSICAL_ADDRESS Lowest;
    PHYSICAL_ADDRESS Highest;
    PHYSICAL_ADDRESS Boundary;
    PHYSICAL_ADDRESS Physical;
    PVOID Buffer;

    if (Platform == NULL || CpuAddress == NULL || PhysicalAddress == NULL ||
        Platform->Snapshot.valid == 0) {
        return -1;
    }
    Lowest.QuadPart = 0;
    Highest.QuadPart = Platform->Snapshot.pa_width == 63u
                           ? (LONGLONG)(UINT64_MAX >> 1)
                           : (LONGLONG)((UINT64_C(1) <<
                                         Platform->Snapshot.pa_width) - 1u);
    Boundary.QuadPart = NTASI_DART_PAGE_SIZE;
    Buffer = MmAllocateContiguousMemorySpecifyCache(
        NTASI_DART_PAGE_SIZE, Lowest, Highest, Boundary, MmNonCached);
    if (Buffer == NULL) {
        return -1;
    }
    Physical = MmGetPhysicalAddress(Buffer);
    if (Physical.QuadPart <= 0 ||
        ((uint64_t)Physical.QuadPart & (NTASI_DART_PAGE_SIZE - 1u)) != 0 ||
        ((uint64_t)Physical.QuadPart >> Platform->Snapshot.pa_width) != 0) {
        MmFreeContiguousMemory(Buffer);
        return -1;
    }
    RtlZeroMemory(Buffer, NTASI_DART_PAGE_SIZE);
    *CpuAddress = Buffer;
    *PhysicalAddress = (uint64_t)Physical.QuadPart;
    return 0;
}

static VOID AppleDisplayDartReleaseTable(void *Opaque, uint64_t *CpuAddress,
                                         uint64_t PhysicalAddress)
{
    UNREFERENCED_PARAMETER(Opaque);
    UNREFERENCED_PARAMETER(PhysicalAddress);
    if (CpuAddress != NULL) {
        MmFreeContiguousMemory(CpuAddress);
    }
}

static VOID AppleDisplayDartPublishBarrier(void *Opaque)
{
    UNREFERENCED_PARAMETER(Opaque);
    KeMemoryBarrier();
}

int AppleDisplayDartPlatformInvalidate(
    _Inout_ PAPPLE_DISPLAY_DART_PLATFORM Platform)
{
    uint32_t PollReads;

    if (Platform == NULL)
        return -1;
    if (Platform->IsT6000) {
        uint32_t Command = 0;
        uint32_t Poll;

        if (Platform->Sid > 31u)
            return -1;
        KeMemoryBarrier();
        if (AppleDisplayDartWrite32(Platform, 0x0034u, 1u << Platform->Sid) != 0 ||
            AppleDisplayDartWrite32(Platform, 0x0020u, 0x00100000u) != 0)
            return -1;
        for (Poll = 0u; Poll < 4096u; Poll++) {
            if (AppleDisplayDartRead32(Platform, 0x0020u, &Command) != 0)
                return -1;
            if ((Command & 0x00000004u) == 0u)
                return 0;
        }
        return -1;
    }
    return ntasi_dart_t8110_handoff_invalidate(
        &Platform->Io, Platform->Sid,
        NTASI_DART_T8110_HANDOFF_MAX_POLLS, &PollReads);
}

static int AppleDisplayDartInvalidate(void *Opaque)
{
    return AppleDisplayDartPlatformInvalidate(Opaque);
}

static const struct ntasi_dart_handoff_ops AppleDisplayDartOps = {
    AppleDisplayDartAllocateTable,
    AppleDisplayDartReleaseTable,
    AppleDisplayDartPublishBarrier,
    AppleDisplayDartInvalidate,
};

static int AppleDisplayDartMapInheritedTable(
    void *Opaque, uint64_t PhysicalAddress, const uint64_t **CpuAddress)
{
    PAPPLE_DISPLAY_DART_PLATFORM Platform = Opaque;
    PHYSICAL_ADDRESS Physical;
    PVOID Mapping;

    if (Platform == NULL || CpuAddress == NULL || PhysicalAddress == 0 ||
        (PhysicalAddress & (NTASI_DART_PAGE_SIZE - 1u)) != 0 ||
        (PhysicalAddress >> Platform->Snapshot.pa_width) != 0) {
        return -1;
    }
    Physical.QuadPart = (LONGLONG)PhysicalAddress;
    Mapping = MmMapIoSpaceEx(Physical, NTASI_DART_PAGE_SIZE,
                             PAGE_READONLY | PAGE_NOCACHE);
    if (Mapping == NULL) {
        return -1;
    }
    *CpuAddress = Mapping;
    return 0;
}

static void AppleDisplayDartUnmapInheritedTable(
    void *Opaque, const uint64_t *CpuAddress, uint64_t PhysicalAddress)
{
    UNREFERENCED_PARAMETER(Opaque);
    UNREFERENCED_PARAMETER(PhysicalAddress);
    MmUnmapIoSpace((PVOID)CpuAddress, NTASI_DART_PAGE_SIZE);
}

static const struct ntasi_dart_inherited_lookup_ops
    AppleDisplayDartLookupOps = {
        AppleDisplayDartMapInheritedTable,
        AppleDisplayDartUnmapInheritedTable,
    };

static BOOLEAN AppleDisplayDartOwnsTables(
    const APPLE_DISPLAY_DART_PLATFORM *Platform)
{
    SIZE_T Index;

    for (Index = 0; Index < Platform->Runtime.window_count; Index++) {
        if (Platform->Runtime.tables[Index].owned != 0) {
            return TRUE;
        }
    }
    return FALSE;
}

NTSTATUS AppleDisplayDartPlatformAttach(
    _Out_ PAPPLE_DISPLAY_DART_PLATFORM Platform,
    _In_reads_bytes_(RegisterLength) PUCHAR Registers,
    _In_ SIZE_T RegisterLength, _In_ ULONG Sid)
{
    uint64_t *Roots[NTASI_DART_HANDOFF_ROOT_COUNT];
    int CoreStatus;

    if (Platform == NULL || Registers == NULL ||
        Sid > NTASI_DART_T8110_HANDOFF_MAX_SID ||
        RegisterLength < NTASI_DART_T8110_HANDOFF_TTBR_BASE_OFFSET +
                             (SIZE_T)(Sid + 1u) *
                                 NTASI_DART_T8110_HANDOFF_REGISTER_STRIDE) {
        return STATUS_INVALID_PARAMETER;
    }
    RtlZeroMemory(Platform, sizeof(*Platform));
    Platform->Registers = Registers;
    Platform->RegisterLength = RegisterLength;
    Platform->Sid = Sid;
    Platform->Io.context = Platform;
    Platform->Io.read32 = AppleDisplayDartRead32;
    Platform->Io.write32 = AppleDisplayDartWrite32;
    Platform->Io.barrier = AppleDisplayDartBarrier;
    CoreStatus = ntasi_dart_t8110_handoff_attach(
        &Platform->Snapshot, &Platform->Io, Sid);
    if (CoreStatus != NTASI_DART_T8110_HANDOFF_MMIO_OK) {
        RtlZeroMemory(Platform, sizeof(*Platform));
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    Platform->RootPhysical.QuadPart =
        (LONGLONG)Platform->Snapshot.root_physical;
    Platform->RootVa = MmMapIoSpaceEx(
        Platform->RootPhysical, NTASI_DART_PAGE_SIZE,
        PAGE_READWRITE | PAGE_NOCACHE);
    if (Platform->RootVa == NULL) {
        RtlZeroMemory(Platform, sizeof(*Platform));
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    Roots[0] = Platform->RootVa;
    CoreStatus = ntasi_dart_handoff_init(
        &Platform->Runtime, Roots, APPLE_DISPLAY_DART_IOVA_BASE,
        APPLE_DISPLAY_DART_IOVA_LENGTH, &AppleDisplayDartOps, Platform);
    if (CoreStatus != NTASI_DART_HANDOFF_OK) {
        MmUnmapIoSpace(Platform->RootVa, NTASI_DART_PAGE_SIZE);
        RtlZeroMemory(Platform, sizeof(*Platform));
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    Platform->Attached = TRUE;
    return STATUS_SUCCESS;
}

NTSTATUS AppleDisplayDartPlatformAttachT6000Mmio(
    _Out_ PAPPLE_DISPLAY_DART_PLATFORM Platform,
    _In_reads_bytes_(RegisterLength) PUCHAR Registers,
    _In_ SIZE_T RegisterLength, _In_ ULONG Sid)
{
    uint32_t Config = 0;
    uint32_t Enabled = 0;
    uint32_t Tcr = 0;
    uint32_t Ttbr0 = 0;
    uint64_t RootPhysical;

    if (Platform == NULL || Registers == NULL || Sid > 31u ||
        RegisterLength < 0x0200u + (SIZE_T)(Sid + 1u) * 0x10u) {
        return STATUS_INVALID_PARAMETER;
    }
    RtlZeroMemory(Platform, sizeof(*Platform));
    Platform->Registers = Registers;
    Platform->RegisterLength = RegisterLength;
    Platform->Sid = Sid;
    Platform->IsT6000 = TRUE;
    Platform->Io.context = Platform;
    Platform->Io.read32 = AppleDisplayDartRead32;
    Platform->Io.write32 = AppleDisplayDartWrite32;
    Platform->Io.barrier = AppleDisplayDartBarrier;

    if (AppleDisplayDartRead32(Platform, 0x0060u, &Config) != 0 ||
        AppleDisplayDartRead32(Platform, 0x00fcu, &Enabled) != 0 ||
        AppleDisplayDartRead32(Platform, 0x0100u + 4u * Sid, &Tcr) != 0 ||
        AppleDisplayDartRead32(Platform, 0x0200u + 0x10u * Sid, &Ttbr0) != 0) {
        RtlZeroMemory(Platform, sizeof(*Platform));
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    if ((Tcr & 0x00000080u) == 0u || (Tcr & 0x00000100u) != 0u ||
        (Ttbr0 & 0x80000000u) == 0u) {
        RtlZeroMemory(Platform, sizeof(*Platform));
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    RootPhysical = (uint64_t)(Ttbr0 & 0x7fffffffu) << 12u;
    if (RootPhysical == 0u ||
        (RootPhysical & (NTASI_DART_PAGE_SIZE - 1u)) != 0u ||
        (RootPhysical >> 42u) != 0u) {
        RtlZeroMemory(Platform, sizeof(*Platform));
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    Platform->Snapshot.protect = Config;
    Platform->Snapshot.tcr = Tcr;
    Platform->Snapshot.ttbr = Ttbr0;
    Platform->Snapshot.root_physical = RootPhysical;
    Platform->Snapshot.sid_count = 32u;
    Platform->Snapshot.sid = (uint8_t)Sid;
    Platform->Snapshot.pa_width = 42u;
    Platform->Snapshot.valid = 1u;
    Platform->RootPhysical.QuadPart = (LONGLONG)RootPhysical;
    Platform->RootVa = MmMapIoSpaceEx(
        Platform->RootPhysical, NTASI_DART_PAGE_SIZE,
        PAGE_READWRITE | PAGE_NOCACHE);
    if (Platform->RootVa == NULL) {
        RtlZeroMemory(Platform, sizeof(*Platform));
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    Platform->Attached = TRUE;
    return STATUS_SUCCESS;
}

NTSTATUS AppleDisplayDartPlatformInitHandoff(
    _Inout_ PAPPLE_DISPLAY_DART_PLATFORM Platform,
    _In_ uint64_t IovaBase, _In_ uint64_t IovaLength)
{
    uint64_t *Roots[NTASI_DART_HANDOFF_ROOT_COUNT];
    int CoreStatus;

    if (Platform == NULL || !Platform->Attached || Platform->RootVa == NULL)
        return STATUS_INVALID_PARAMETER;
    Roots[0] = Platform->RootVa;
    CoreStatus = ntasi_dart_handoff_init(
        &Platform->Runtime, Roots, IovaBase, IovaLength,
        &AppleDisplayDartOps, Platform);
    if (CoreStatus != NTASI_DART_HANDOFF_OK)
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    return STATUS_SUCCESS;
}

NTSTATUS AppleDisplayDartPlatformRelease(
    _Inout_ PAPPLE_DISPLAY_DART_PLATFORM Platform)
{
    int CoreStatus;

    if (Platform == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    if (!Platform->Attached) {
        RtlZeroMemory(Platform, sizeof(*Platform));
        return STATUS_SUCCESS;
    }
    if (AppleDisplayDartOwnsTables(Platform)) {
        CoreStatus = ntasi_dart_handoff_detach(&Platform->Runtime);
        if (CoreStatus != NTASI_DART_HANDOFF_OK) {
            return STATUS_DEVICE_BUSY;
        }
    } else {
        RtlZeroMemory(&Platform->Runtime, sizeof(Platform->Runtime));
    }
    MmUnmapIoSpace(Platform->RootVa, NTASI_DART_PAGE_SIZE);
    RtlZeroMemory(Platform, sizeof(*Platform));
    return STATUS_SUCCESS;
}

NTSTATUS AppleDisplayDartPlatformFindInheritedMapping(
    _In_ PAPPLE_DISPLAY_DART_PLATFORM Platform,
    _In_ uint64_t PhysicalAddress, _In_ uint64_t Length,
    _Out_ uint64_t *DeviceAddress)
{
    int CoreStatus;

    if (Platform == NULL || DeviceAddress == NULL ||
        !Platform->Attached) {
        return STATUS_INVALID_PARAMETER;
    }
    CoreStatus = ntasi_dart_inherited_find_mapping(
        Platform->RootVa, APPLE_DISPLAY_DART_TRANSLATION_BASE,
        PhysicalAddress, Length, &AppleDisplayDartLookupOps, Platform,
        DeviceAddress);
    if (CoreStatus == NTASI_DART_INHERITED_LOOKUP_OK) {
        return STATUS_SUCCESS;
    }
    if (CoreStatus == NTASI_DART_INHERITED_LOOKUP_ERR_NOT_FOUND) {
        return STATUS_NOT_FOUND;
    }
    if (CoreStatus == NTASI_DART_INHERITED_LOOKUP_ERR_ARGUMENT ||
        CoreStatus == NTASI_DART_INHERITED_LOOKUP_ERR_ALIGN ||
        CoreStatus == NTASI_DART_INHERITED_LOOKUP_ERR_RANGE) {
        return STATUS_INVALID_PARAMETER;
    }
    return STATUS_DEVICE_CONFIGURATION_ERROR;
}

NTSTATUS AppleDisplayDartPlatformFindUniqueCommonMapping(
    _In_ PAPPLE_DISPLAY_DART_PLATFORM First,
    _In_ PAPPLE_DISPLAY_DART_PLATFORM Second, _In_ uint64_t MinimumLength,
    _Out_ PHYSICAL_ADDRESS *PhysicalAddress, _Out_ uint64_t *DeviceAddress,
    _Out_ uint64_t *MappedLength)
{
    uint64_t Physical;
    int CoreStatus;

    if (First == NULL || Second == NULL || PhysicalAddress == NULL ||
        DeviceAddress == NULL || MappedLength == NULL || MinimumLength == 0 ||
        !First->Attached || !Second->Attached) {
        return STATUS_INVALID_PARAMETER;
    }
    CoreStatus = ntasi_dart_inherited_find_unique_common_run(
        First->RootVa, &AppleDisplayDartLookupOps, First,
        Second->RootVa, &AppleDisplayDartLookupOps, Second,
        APPLE_DISPLAY_DART_TRANSLATION_BASE, MinimumLength, DeviceAddress,
        &Physical, MappedLength);
    if (CoreStatus == NTASI_DART_INHERITED_LOOKUP_OK) {
        if (Physical > (uint64_t)MAXLONGLONG) {
            return STATUS_INTEGER_OVERFLOW;
        }
        PhysicalAddress->QuadPart = (LONGLONG)Physical;
        return STATUS_SUCCESS;
    }
    if (CoreStatus == NTASI_DART_INHERITED_LOOKUP_ERR_NOT_FOUND) {
        return STATUS_NOT_FOUND;
    }
    if (CoreStatus == NTASI_DART_INHERITED_LOOKUP_ERR_AMBIGUOUS) {
        return STATUS_OBJECT_NAME_COLLISION;
    }
    if (CoreStatus == NTASI_DART_INHERITED_LOOKUP_ERR_ARGUMENT ||
        CoreStatus == NTASI_DART_INHERITED_LOOKUP_ERR_ALIGN ||
        CoreStatus == NTASI_DART_INHERITED_LOOKUP_ERR_RANGE) {
        return STATUS_INVALID_PARAMETER;
    }
    return STATUS_DEVICE_CONFIGURATION_ERROR;
}
