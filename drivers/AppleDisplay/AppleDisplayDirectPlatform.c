/* SPDX-License-Identifier: MIT */
#include "AppleDisplayDirectPlatform.h"
#include "AppleDisplayDirectCore.h"
#include "../../common/adt/AppleAdtCore.h"
#if defined(_M_ARM64) || defined(__aarch64__)
#include <intrin.h>
#endif
#if APPLE_DISPLAY_DIRECT_SESSION
/* Only AppleDisplay.sys builds the session gates; AppleAgxWddm compiles this
 * file without them (tests/DIRECT-GATE-FAILURE-MODEL.md item 15). */
#include "AppleDisplayDirectSessionCore.h"
#include "AppleDisplayDirectSessionPlatform.h"
#endif

#define J813_POOL_TAG 'P31J'
#define J813_PAGE 0x4000u

typedef struct _DIRECT_PROBE_CONTEXT {
    const struct asi_dcp_board_config *Board;
    PUCHAR Asc;
    PUCHAR Mailbox;
    PUCHAR Disp0Dart;
    PUCHAR DcpDart;
    PPHYSICAL_MEMORY_RANGE Ram;
} J813_PROBE_CONTEXT, *PDIRECT_PROBE_CONTEXT;

static int J813Read32(void *Context, enum asi_direct_role Role, uint32_t Offset,
                      uint32_t *Value)
{
    PDIRECT_PROBE_CONTEXT Probe = Context;
    const struct asi_dcp_board_config *Board;
    PUCHAR Base = NULL;
    ULONG Relative = 0;
    ULONG Limit = 0;

    /* Second, independent guard: the core refuses the same offsets. */
    if (Probe == NULL || Probe->Board == NULL || Value == NULL ||
        (Offset & 3u) != 0 ||
        !asi_direct_probe_offset_allowed_ex(Probe->Board, Role, Offset)) {
        return -1;
    }
    Board = Probe->Board;
    switch (Role) {
    case ASI_DIRECT_DISP_3:
        if (Offset >= Board->mailbox_offset &&
            Offset < Board->mailbox_offset + J813_PAGE) {
            Base = Probe->Mailbox;
            Relative = Offset - Board->mailbox_offset;
        } else if (Offset >= Board->asc_offset &&
                   Offset < Board->asc_offset + J813_PAGE) {
            Base = Probe->Asc;
            Relative = Offset - Board->asc_offset;
        }
        Limit = J813_PAGE;
        break;
    case ASI_DIRECT_DISP0_DART:
        Base = Probe->Disp0Dart;
        Relative = Offset;
        Limit = (ULONG)Board->windows[ASI_DIRECT_DISP0_DART].length;
        break;
    case ASI_DIRECT_DCP_DART:
        Base = Probe->DcpDart;
        Relative = Offset;
        Limit = (ULONG)Board->windows[ASI_DIRECT_DCP_DART].length;
        break;
    default:
        break;
    }
    if (Base == NULL || Relative > Limit - sizeof(ULONG)) {
        return -1;
    }
    *Value = READ_REGISTER_ULONG((volatile ULONG *)(Base + Relative));
    return 0;
}

static int J813OsRamOverlaps(void *Context, uint64_t PhysicalAddress,
                             uint64_t Length)
{
    PDIRECT_PROBE_CONTEXT Probe = Context;
    PPHYSICAL_MEMORY_RANGE Range;

    if (Probe == NULL || Probe->Ram == NULL || Length == 0 ||
        PhysicalAddress > MAXULONGLONG - Length) {
        return -1;
    }
    for (Range = Probe->Ram;
         Range->BaseAddress.QuadPart != 0 || Range->NumberOfBytes.QuadPart != 0;
         Range++) {
        uint64_t Start = (uint64_t)Range->BaseAddress.QuadPart;
        uint64_t End = Start + (uint64_t)Range->NumberOfBytes.QuadPart;

        if (PhysicalAddress < End && PhysicalAddress + Length > Start) {
            return 1;
        }
    }
    return 0;
}

static int J813MapTable(void *Context, uint64_t PhysicalAddress,
                        const uint64_t **CpuAddress)
{
    PHYSICAL_ADDRESS Physical;
    PVOID Mapping;

    UNREFERENCED_PARAMETER(Context);
    if (CpuAddress == NULL || PhysicalAddress == 0 ||
        (PhysicalAddress & (J813_PAGE - 1u)) != 0 ||
        PhysicalAddress > (uint64_t)MAXLONGLONG) {
        return -1;
    }
    /* Never reached for OS RAM: the core asks J813OsRamOverlaps first. */
    Physical.QuadPart = (LONGLONG)PhysicalAddress;
    Mapping = MmMapIoSpaceEx(Physical, J813_PAGE,
                             PAGE_READONLY | PAGE_NOCACHE);
    if (Mapping == NULL) {
        return -1;
    }
    *CpuAddress = Mapping;
    return 0;
}

static void J813UnmapTable(void *Context, const uint64_t *CpuAddress,
                           uint64_t PhysicalAddress)
{
    UNREFERENCED_PARAMETER(Context);
    UNREFERENCED_PARAMETER(PhysicalAddress);
    if (CpuAddress != NULL) {
        MmUnmapIoSpace((PVOID)(ULONG_PTR)CpuAddress, J813_PAGE);
    }
}

static PUCHAR J813MapWindow(uint64_t PhysicalAddress, SIZE_T Length)
{
    PHYSICAL_ADDRESS Physical;

    Physical.QuadPart = (LONGLONG)PhysicalAddress;
    return MmMapIoSpaceEx(Physical, Length, PAGE_READONLY | PAGE_NOCACHE);
}

static VOID J813UnmapWindows(_Inout_ PDIRECT_PROBE_CONTEXT Probe)
{
    if (Probe->Asc != NULL)
        MmUnmapIoSpace(Probe->Asc, J813_PAGE);
    if (Probe->Mailbox != NULL)
        MmUnmapIoSpace(Probe->Mailbox, J813_PAGE);
    if (Probe->Disp0Dart != NULL)
        MmUnmapIoSpace(Probe->Disp0Dart,
                       (SIZE_T)Probe->Board->windows[ASI_DIRECT_DISP0_DART].length);
    if (Probe->DcpDart != NULL)
        MmUnmapIoSpace(Probe->DcpDart,
                       (SIZE_T)Probe->Board->windows[ASI_DIRECT_DCP_DART].length);
    Probe->Asc = Probe->Mailbox = Probe->Disp0Dart = Probe->DcpDart = NULL;
}

/* The arm value if it was present with one of the accepted magics AND
 * has been deleted (key flushed), so a reboot or PnP restart cannot repeat
 * the run; 0 otherwise. Any other value is left alone and never runs. */
static ULONG J813ConsumeArm(_In_ PDEVICE_OBJECT PhysicalDeviceObject,
                            _In_ PCWSTR Name,
                            _In_reads_(AcceptCount) const ULONG *Accept,
                            _In_ ULONG AcceptCount)
{
    UCHAR Buffer[sizeof(KEY_VALUE_PARTIAL_INFORMATION) + sizeof(ULONG)];
    PKEY_VALUE_PARTIAL_INFORMATION Info =
        (PKEY_VALUE_PARTIAL_INFORMATION)Buffer;
    OBJECT_ATTRIBUTES Attributes;
    UNICODE_STRING SubKeyName;
    UNICODE_STRING ValueName;
    HANDLE Key = NULL;
    HANDLE Parameters = NULL;
    ULONG ResultLength = 0;
    ULONG Armed = 0;
    ULONG Value;
    NTSTATUS Status;

    Status = IoOpenDeviceRegistryKey(PhysicalDeviceObject,
                                     PLUGPLAY_REGKEY_DRIVER, KEY_READ, &Key);
    if (!NT_SUCCESS(Status)) {
        return 0;
    }
    RtlInitUnicodeString(&SubKeyName, L"Parameters");
    InitializeObjectAttributes(&Attributes, &SubKeyName,
                               OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, Key,
                               NULL);
    Status = ZwOpenKey(&Parameters, KEY_QUERY_VALUE | KEY_SET_VALUE,
                       &Attributes);
    ZwClose(Key);
    if (!NT_SUCCESS(Status)) {
        return 0;
    }
    RtlInitUnicodeString(&ValueName, Name);
    Status = ZwQueryValueKey(Parameters, &ValueName,
                             KeyValuePartialInformation, Info, sizeof(Buffer),
                             &ResultLength);
    if (NT_SUCCESS(Status) && Info->Type == REG_DWORD &&
        Info->DataLength == sizeof(ULONG)) {
        Value = *(UNALIGNED ULONG *)Info->Data;
        ULONG Index;
        BOOLEAN Accepted = FALSE;

        for (Index = 0; Index < AcceptCount; Index++)
            Accepted = Accepted || Value == Accept[Index];
        if (Accepted) {
            BOOLEAN Persist = FALSE;
            UNICODE_STRING SessionArmName;

            RtlInitUnicodeString(&SessionArmName, L"DcpSessionArm");
            if (RtlEqualUnicodeString(&ValueName, &SessionArmName, TRUE)) {
                UCHAR PBuffer[sizeof(KEY_VALUE_PARTIAL_INFORMATION) +
                              sizeof(ULONG)];
                PKEY_VALUE_PARTIAL_INFORMATION PInfo =
                    (PKEY_VALUE_PARTIAL_INFORMATION)PBuffer;
                UNICODE_STRING PersistName;
                ULONG PBytes = 0;

                RtlInitUnicodeString(&PersistName, L"DcpSessionPersist");
                if (NT_SUCCESS(ZwQueryValueKey(Parameters, &PersistName,
                                               KeyValuePartialInformation,
                                               PInfo, sizeof(PBuffer),
                                               &PBytes)) &&
                    PInfo->Type == REG_DWORD &&
                    PInfo->DataLength == sizeof(ULONG) &&
                    *(UNALIGNED ULONG *)PInfo->Data != 0) {
                    Persist = TRUE;
                }
            }
            if (Persist) {
                Armed = Value;
            } else {
                Status = ZwDeleteValueKey(Parameters, &ValueName);
                if (NT_SUCCESS(Status) && NT_SUCCESS(ZwFlushKey(Parameters))) {
                    Armed = Value;
                }
            }
        }
    }
    ZwClose(Parameters);
    return Armed;
}

static NTSTATUS J813WriteRecord(_In_ PDEVICE_OBJECT PhysicalDeviceObject,
                                _In_reads_bytes_(Size) const UCHAR *Record,
                                _In_ ULONG Size)
{
    UNICODE_STRING ValueName;
    HANDLE Key = NULL;
    NTSTATUS Status;

    Status = IoOpenDeviceRegistryKey(PhysicalDeviceObject,
                                     PLUGPLAY_REGKEY_DEVICE, KEY_SET_VALUE,
                                     &Key);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    RtlInitUnicodeString(&ValueName, L"AppleDisplayDirectProbeV1");
    Status = ZwSetValueKey(Key, &ValueName, 0, REG_BINARY, (PVOID)Record,
                           Size);
    if (NT_SUCCESS(Status)) {
        Status = ZwFlushKey(Key);
    }
    ZwClose(Key);
    return Status;
}

/* Collect a known board's DCP inventory; NULL if it is anything else. */
static const struct asi_dcp_board_config *J813MatchResources(
    _In_opt_ PCM_RESOURCE_LIST Translated)
{
    struct asi_direct_range Memory[ASI_DIRECT_RESOURCE_COUNT + 1];
    struct asi_direct_range Normalized[ASI_DIRECT_RESOURCE_COUNT];
    const struct asi_dcp_board_config *Board;
    SIZE_T MemoryCount = 0;
    SIZE_T InterruptCount = 0;
    ULONG FullIndex;

    if (Translated == NULL) {
        return NULL;
    }
    for (FullIndex = 0; FullIndex < Translated->Count; FullIndex++) {
        PCM_FULL_RESOURCE_DESCRIPTOR Full = &Translated->List[FullIndex];
        ULONG PartialIndex;

        for (PartialIndex = 0; PartialIndex < Full->PartialResourceList.Count;
             PartialIndex++) {
            PCM_PARTIAL_RESOURCE_DESCRIPTOR Descriptor =
                &Full->PartialResourceList.PartialDescriptors[PartialIndex];

            if (Descriptor->Type == CmResourceTypeMemory) {
                if (MemoryCount >= RTL_NUMBER_OF(Memory) ||
                    Descriptor->u.Memory.Start.QuadPart < 0) {
                    return NULL;
                }
                Memory[MemoryCount].start =
                    (uint64_t)Descriptor->u.Memory.Start.QuadPart;
                Memory[MemoryCount].length = Descriptor->u.Memory.Length;
                MemoryCount++;
            } else if (Descriptor->Type == CmResourceTypeInterrupt) {
                InterruptCount++;
            }
        }
    }
    Board = asi_dcp_board_detect_from_windows(Memory, MemoryCount);
    if (Board == NULL) {
        return NULL;
    }
    return asi_direct_resources_validate_ex(Board, Memory, MemoryCount,
                                          InterruptCount, Normalized) ==
                   ASI_DIRECT_OK
               ? Board
               : NULL;
}

/* Shared-window board families (T8142: J813/J815/J704; T6030: J514s/J516s;
 * T6031/T6034: J514c/J516c/J514m/J516m; T8132: J713/J715/J604;
 * T6040/T6041: J614s/J616s/J614c/J616c) have identical display MMIO windows.
 * Resolve from live Aura EL2 ADT target-type FIRST, then SMBIOS Type 2
 * BaseBoardProduct, before falling back to the framebuffer-length heuristic. */
typedef struct _DIRECT_ADT_TARGET_QUERY {
    char TargetType[32];
    BOOLEAN Found;
} DIRECT_ADT_TARGET_QUERY;

static int DirectAdtTargetCallback(
    const char *const *Path,
    const uint32_t *PathLen,
    uint32_t Depth,
    const char *PropName,
    const uint8_t *PropVal,
    uint32_t PropSize,
    uint32_t PropRawSize,
    void *UserCtx)
{
    DIRECT_ADT_TARGET_QUERY *Q = (DIRECT_ADT_TARGET_QUERY *)UserCtx;
    uint32_t i;
    uint32_t out = 0u;

    (void)Path;
    (void)PathLen;
    (void)PropRawSize;
    if (Depth == 0u && AppleAdtStrEq(PropName, 32u, "target-type") &&
        PropSize > 0u) {
        for (i = 0u; i < PropSize && out + 1u < sizeof(Q->TargetType); ++i) {
            uint8_t ch = PropVal[i];
            if (ch == 0u)
                break;
            Q->TargetType[out++] = (char)ch;
        }
        Q->TargetType[out] = '\0';
        Q->Found = (out > 0u) ? TRUE : FALSE;
        return 0;
    }
    return 1;
}

static const struct asi_dcp_board_config *DirectAdtLookupBoard(
    _In_ const struct asi_dcp_board_config *Detected)
{
#if defined(_M_ARM64) || defined(__aarch64__)
    PHYSICAL_ADDRESS AdtPhys;
    uint64_t Mmfr0;
    uint64_t AdtPa;
    const uint8_t *Probe;
    DIRECT_ADT_TARGET_QUERY Query;

    if (Detected == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return NULL;

    Mmfr0 = (uint64_t)_ReadStatusReg(ARM64_SYSREG(3, 0, 0, 7, 0));
    AdtPa = AppleAdtAuraEl2PaFromMmfr0(Mmfr0);
    AdtPhys.QuadPart = (LONGLONG)AdtPa;
    Probe = (const uint8_t *)MmMapIoSpaceEx(AdtPhys, APPLE_ADT_PROBE_BYTES,
                                            PAGE_READONLY);
    if (Probe == NULL)
        return NULL;

    RtlZeroMemory(&Query, sizeof(Query));
    (VOID)AppleAdtWalkProps(Probe, APPLE_ADT_PROBE_BYTES,
                            DirectAdtTargetCallback, &Query);
    MmUnmapIoSpace((PVOID)Probe, APPLE_ADT_PROBE_BYTES);

    if (!Query.Found)
        return NULL;
    return asi_dcp_board_lookup_by_target_type(Query.TargetType, Detected);
#else
    UNREFERENCED_PARAMETER(Detected);
    return NULL;
#endif
}

static const struct asi_dcp_board_config *DirectFirmwareLookupBoard(
    _In_ const struct asi_dcp_board_config *Detected)
{
    static const struct {
        const WCHAR *Product;
        ULONG Bytes;
        const struct asi_dcp_board_config *Board;
    } kBoardMap[] = {
        { L"J813AP",  sizeof(L"J813AP"),  &asi_dcp_board_j813  },
        { L"J815AP",  sizeof(L"J815AP"),  &asi_dcp_board_j815  },
        { L"J704AP",  sizeof(L"J704AP"),  &asi_dcp_board_j704  },
        { L"J514sAP", sizeof(L"J514sAP"), &asi_dcp_board_j514s },
        { L"J516sAP", sizeof(L"J516sAP"), &asi_dcp_board_j516s },
        { L"J514cAP", sizeof(L"J514cAP"), &asi_dcp_board_j514c },
        { L"J516cAP", sizeof(L"J516cAP"), &asi_dcp_board_j516c },
        { L"J514mAP", sizeof(L"J514mAP"), &asi_dcp_board_j514m },
        { L"J516mAP", sizeof(L"J516mAP"), &asi_dcp_board_j516m },
        { L"J313AP",  sizeof(L"J313AP"),  &asi_dcp_board_j313  },
        { L"J804AP",  sizeof(L"J804AP"),  &asi_dcp_board_j804  },
        { L"J713AP",  sizeof(L"J713AP"),  &asi_dcp_board_j713  },
        { L"J715AP",  sizeof(L"J715AP"),  &asi_dcp_board_j715  },
        { L"J604AP",  sizeof(L"J604AP"),  &asi_dcp_board_j604  },
        { L"J614sAP", sizeof(L"J614sAP"), &asi_dcp_board_j614s },
        { L"J616sAP", sizeof(L"J616sAP"), &asi_dcp_board_j616s },
        { L"J614cAP", sizeof(L"J614cAP"), &asi_dcp_board_j614c },
        { L"J616cAP", sizeof(L"J616cAP"), &asi_dcp_board_j616c },
    };
    UNICODE_STRING Path;
    UNICODE_STRING Name;
    union {
        KEY_VALUE_PARTIAL_INFORMATION Info;
        UCHAR Buffer[sizeof(KEY_VALUE_PARTIAL_INFORMATION) + 64];
    } Value;
    OBJECT_ATTRIBUTES Attributes;
    HANDLE Key;
    ULONG Bytes;
    NTSTATUS Status;
    const struct asi_dcp_board_config *AdtExact;

    if (Detected == NULL)
        return NULL;

    AdtExact = DirectAdtLookupBoard(Detected);
    if (AdtExact != NULL)
        return AdtExact;

    RtlInitUnicodeString(&Path,
                         L"\\Registry\\Machine\\HARDWARE\\DESCRIPTION\\System\\BIOS");
    RtlInitUnicodeString(&Name, L"BaseBoardProduct");
    InitializeObjectAttributes(&Attributes, &Path,
                               OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE,
                               NULL, NULL);
    Status = ZwOpenKey(&Key, KEY_QUERY_VALUE, &Attributes);
    if (!NT_SUCCESS(Status))
        return NULL;

    Status = ZwQueryValueKey(Key, &Name, KeyValuePartialInformation,
                             &Value, sizeof(Value), &Bytes);
    ZwClose(Key);
    if (!NT_SUCCESS(Status) || Bytes > sizeof(Value) ||
        Value.Info.Type != REG_SZ)
        return NULL;

    for (ULONG i = 0; i < RTL_NUMBER_OF(kBoardMap); i++) {
        if (Value.Info.DataLength == kBoardMap[i].Bytes &&
            RtlCompareMemory(Value.Info.Data, kBoardMap[i].Product,
                             kBoardMap[i].Bytes) == kBoardMap[i].Bytes &&
            kBoardMap[i].Board->windows[ASI_DIRECT_DISP_0].start ==
                Detected->windows[ASI_DIRECT_DISP_0].start) {
            return kBoardMap[i].Board;
        }
    }
    return NULL;
}

/* Map the windows read-only, collect, unmap. *Board may be refined from
 * SMBIOS BaseBoardProduct or framebuffer length. */
static VOID J813ProbeCollect(_Inout_ const struct asi_dcp_board_config **BoardInOut,
                             _Inout_ struct asi_direct_probe_result *Result)
{
    const struct asi_dcp_board_config *Board = *BoardInOut;
    J813_PROBE_CONTEXT Probe;
    struct asi_direct_probe_io Io;

    RtlZeroMemory(&Probe, sizeof(Probe));
    Probe.Board = Board;
    Probe.Ram = MmGetPhysicalMemoryRanges();
    Probe.Asc = J813MapWindow(
        Board->windows[ASI_DIRECT_DISP_3].start + Board->asc_offset,
        J813_PAGE);
    Probe.Mailbox = J813MapWindow(
        Board->windows[ASI_DIRECT_DISP_3].start + Board->mailbox_offset,
        J813_PAGE);
    Probe.Disp0Dart = J813MapWindow(
        Board->windows[ASI_DIRECT_DISP0_DART].start,
        (SIZE_T)Board->windows[ASI_DIRECT_DISP0_DART].length);
    Probe.DcpDart = J813MapWindow(
        Board->windows[ASI_DIRECT_DCP_DART].start,
        (SIZE_T)Board->windows[ASI_DIRECT_DCP_DART].length);
    if (Probe.Ram == NULL || Probe.Asc == NULL ||
        Probe.Mailbox == NULL || Probe.Disp0Dart == NULL ||
        Probe.DcpDart == NULL) {
        Result->armed = true;
        Result->status = ASI_DIRECT_ERR_MAP;
    } else {
        Io.context = &Probe;
        Io.read32 = J813Read32;
        Io.map_table = J813MapTable;
        Io.unmap_table = J813UnmapTable;
        Io.os_ram_overlaps = J813OsRamOverlaps;
        (VOID)asi_direct_probe_collect_ex(Board, &Io, Result);
        {
            const struct asi_dcp_board_config *Exact =
                DirectFirmwareLookupBoard(Board);

            if (Exact != NULL) {
                Board = Exact;
            } else if (Result->fb_status == ASI_DIRECT_OK) {
                Board = asi_dcp_board_refine_from_fb_length(Board,
                                                            Result->fb_length);
            }
        }
    }
    J813UnmapWindows(&Probe);
    if (Probe.Ram != NULL) {
        ExFreePool(Probe.Ram);
    }
    *BoardInOut = Board;
}

/* F16: the probe again after a cold boot under a running owner, read-only
 * and without an arm. Only iBoot's scanout is used from it. */
NTSTATUS AppleDisplayDirectPlatformProbeCollect(
    _In_ const struct asi_dcp_board_config *Board,
    _Out_ struct asi_direct_probe_result *Result)
{
    if (Board == NULL || Result == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;
    asi_direct_probe_init_ex(Board, Result);
    J813ProbeCollect(&Board, Result);
    return Result->status == ASI_DIRECT_OK ? STATUS_SUCCESS
                                           : STATUS_DEVICE_CONFIGURATION_ERROR;
}

static NTSTATUS J813ProbeStartKnownInventory(
    _In_ PDEVICE_OBJECT PhysicalDeviceObject,
    _In_ const struct asi_dcp_board_config *Board, _Out_ PBOOLEAN Handled)
{
    struct asi_direct_probe_result *Result;
    UCHAR *Record;
    SIZE_T RecordSize;
    BOOLEAN Armed;
    ULONG SessionArm = 0;
    static const ULONG ProbeArm = ASI_DIRECT_PROBE_ARM;
#if APPLE_DISPLAY_DIRECT_SESSION
    static const ULONG SessionArms[] = {
        ASI_DIRECT_GATE_ARM_B, ASI_DIRECT_GATE_ARM_C, ASI_DIRECT_GATE_ARM_D,
        ASI_DIRECT_GATE_ARM_G, ASI_DIRECT_GATE_ARM_H, ASI_DIRECT_GATE_ARM_I,
        ASI_DIRECT_GATE_ARM_L};
#endif
    NTSTATUS Status;

    if (Handled == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    *Handled = FALSE;
    if (PhysicalDeviceObject == NULL || Board == NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_SUCCESS;
    }
    *Handled = TRUE;

    {
        const struct asi_dcp_board_config *Exact =
            DirectFirmwareLookupBoard(Board);
        if (Exact != NULL) {
            Board = Exact;
        }
    }

    Result = ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*Result),
                             J813_POOL_TAG);
    Record = ExAllocatePool2(POOL_FLAG_NON_PAGED, ASI_DIRECT_PROBE_RECORD_MAX,
                             J813_POOL_TAG);
    if (Result == NULL || Record == NULL) {
        if (Result != NULL)
            ExFreePoolWithTag(Result, J813_POOL_TAG);
        if (Record != NULL)
            ExFreePoolWithTag(Record, J813_POOL_TAG);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    asi_direct_probe_init_ex(Board, Result);

#if APPLE_DISPLAY_DIRECT_SESSION
    /* A session gate includes the probe: consume both arms, so only one run
     * happens (gate failure model item 1). */
    SessionArm = J813ConsumeArm(PhysicalDeviceObject, L"DcpSessionArm",
                                SessionArms, RTL_NUMBER_OF(SessionArms));
#endif
#if APPLE_DISPLAY_DIRECT_SESSION && APPLE_DISPLAY_DIRECT_BURST
    {
        /* Range build, item 6: the burst switch, consumed at the same
         * StartDevice as the gate arm (volatile like it, off by default). */
        static const ULONG BurstOn = 1;

        AppleDisplayDirectSetBurstArmed(
            J813ConsumeArm(PhysicalDeviceObject, L"DcpBurstEnable",
                           &BurstOn, 1) == BurstOn &&
            SessionArm != 0);
    }
#endif
    Armed = J813ConsumeArm(PhysicalDeviceObject, L"DcpProbeArm",
                           &ProbeArm, 1) != 0 ||
            SessionArm != 0;
    if (Armed) {
        J813ProbeCollect(&Board, Result);
    }

    RecordSize = asi_direct_probe_serialize(Result, Record,
                                          ASI_DIRECT_PROBE_RECORD_MAX);
    Status = RecordSize != 0
                 ? J813WriteRecord(PhysicalDeviceObject, Record,
                                   (ULONG)RecordSize)
                 : STATUS_BUFFER_TOO_SMALL;
    DbgPrintEx(DPFLTR_IHVVIDEO_ID, DPFLTR_INFO_LEVEL,
               "AppleDisplay: board=%u DCP probe armed=%u status=%d "
               "cpu_control=%08x record=%x\n",
               Board->board_id, Armed ? 1u : 0u, (int)Result->status,
               (ULONG)Result->asc_cpu_control, Status);
#if APPLE_DISPLAY_DIRECT_SESSION
    if (SessionArm == ASI_DIRECT_GATE_ARM_L) {
        /* Item 74: the crashlog, read-only; nothing is adopted. */
        (VOID)AppleDisplayDirectCrashlogDumpEx(PhysicalDeviceObject, Board,
                                             Result);
        SessionArm = 0;
    }
    if (SessionArm == ASI_DIRECT_GATE_ARM_G ||
        SessionArm == ASI_DIRECT_GATE_ARM_H ||
        SessionArm == ASI_DIRECT_GATE_ARM_I) {
        /* Gate 6: on a clean probe the DCP session stays up and AppleDisplay
         * continues StartDevice on its POST-only path, owning the panel
         * (DIRECT-GATE-FAILURE-MODEL.md items 26-36). */
        Status = AppleDisplayDirectOwnerStartEx(PhysicalDeviceObject, Board,
                                              SessionArm, Result);
        ExFreePoolWithTag(Record, J813_POOL_TAG);
        ExFreePoolWithTag(Result, J813_POOL_TAG);
        if (NT_SUCCESS(Status)) {
            *Handled = FALSE;
            return STATUS_SUCCESS;
        }
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    if (SessionArm != 0) {
        /* Runs only on a clean probe; writes AppleDisplayDirectSessionV1. */
        (VOID)AppleDisplayDirectSessionGateRunEx(PhysicalDeviceObject, Board,
                                               SessionArm, Result);
    }
#endif
    ExFreePoolWithTag(Record, J813_POOL_TAG);
    ExFreePoolWithTag(Result, J813_POOL_TAG);
    /* Always fail: this stage never takes the display from BasicDisplay. */
    return STATUS_DEVICE_CONFIGURATION_ERROR;
}

/* One normalized snapshot, supplied by the enclosing unified resource owner.
 * The same probe/arm/session implementation is used; no second DXGK query. */
NTSTATUS AppleDisplayDirectPlatformProbeInventoryStart(
    PDEVICE_OBJECT PhysicalDeviceObject, const struct asi_direct_range *Memory,
    SIZE_T Count, PBOOLEAN Handled)
{
    struct asi_direct_range Normalized[ASI_DIRECT_RESOURCE_COUNT];
    const struct asi_dcp_board_config *Board;
    if (Handled == NULL) return STATUS_INVALID_PARAMETER;
    *Handled = TRUE; /* malformed unified input must never fall through */
    Board = asi_dcp_board_detect_from_windows(Memory, Count);
    if (PhysicalDeviceObject == NULL || Board == NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL ||
        asi_direct_resources_validate_ex(Board, Memory, Count, 0, Normalized) !=
            ASI_DIRECT_OK)
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    return J813ProbeStartKnownInventory(PhysicalDeviceObject, Board, Handled);
}

NTSTATUS AppleDisplayDirectPlatformProbeStart(
    PDEVICE_OBJECT PhysicalDeviceObject, PCM_RESOURCE_LIST TranslatedResources,
    PBOOLEAN Handled)
{
    const struct asi_dcp_board_config *Board;
    if (Handled == NULL) return STATUS_INVALID_PARAMETER;
    *Handled = FALSE;
    Board = J813MatchResources(TranslatedResources);
    if (Board == NULL) return STATUS_SUCCESS;
    return J813ProbeStartKnownInventory(PhysicalDeviceObject, Board, Handled);
}
