/* SPDX-License-Identifier: MIT */

#include "AppleSmcGpioHw.h"

/* -- ASC transport MMIO ops ------------------------------------------------ */

static uint32_t
HwCpuRead32(void *Opaque, uint32_t Offset)
{
    PAPPLE_SMC_HW hw = Opaque;

    return READ_REGISTER_ULONG((volatile ULONG *)(hw->Asc.Base + Offset));
}

static void
HwCpuWrite32(void *Opaque, uint32_t Offset, uint32_t Value)
{
    PAPPLE_SMC_HW hw = Opaque;

    WRITE_REGISTER_ULONG((volatile ULONG *)(hw->Asc.Base + Offset), Value);
}

static uint32_t
HwMailboxRead32(void *Opaque, uint32_t Offset)
{
    PAPPLE_SMC_HW hw = Opaque;

    return READ_REGISTER_ULONG((volatile ULONG *)(hw->MailboxBase + Offset));
}

static uint64_t
HwMailboxRead64(void *Opaque, uint32_t Offset)
{
    PAPPLE_SMC_HW hw = Opaque;

    return READ_REGISTER_ULONG64(
        (volatile ULONG64 *)(hw->MailboxBase + Offset));
}

static void
HwMailboxWrite64(void *Opaque, uint32_t Offset, uint64_t Value)
{
    PAPPLE_SMC_HW hw = Opaque;

    WRITE_REGISTER_ULONG64((volatile ULONG64 *)(hw->MailboxBase + Offset),
                           Value);
}

static void
HwMailboxReadPair(void *Opaque, uint32_t Offset, uint64_t *Lo, uint64_t *Hi)
{
    PAPPLE_SMC_HW hw = Opaque;
    uint64_t lo;
    uint64_t hi;

    __asm__ volatile("ldp %0, %1, [%2]"
                     : "=&r"(lo), "=&r"(hi)
                     : "r"(hw->MailboxBase + Offset)
                     : "memory");
    *Lo = lo;
    *Hi = hi;
}

static void
HwMailboxWritePair(void *Opaque, uint32_t Offset, uint64_t Lo, uint64_t Hi)
{
    PAPPLE_SMC_HW hw = Opaque;

    __asm__ volatile("stp %0, %1, [%2]"
                     :
                     : "r"(Lo), "r"(Hi), "r"(hw->MailboxBase + Offset)
                     : "memory");
}

static void
HwBarrier(void *Opaque)
{
    UNREFERENCED_PARAMETER(Opaque);
    KeMemoryBarrier();
}

static void
HwPollPause(void *Opaque)
{
    UNREFERENCED_PARAMETER(Opaque);
    KeStallExecutionProcessor(1);
}

/* -- SRAM shared-memory ops ------------------------------------------------ */

static PUCHAR
HwShmemPointer(PAPPLE_SMC_HW Hw, uint64_t Address, uint32_t Offset,
               uint32_t Length)
{
    ULONGLONG start;
    ULONGLONG end;

    if (Hw->Sram.Base == NULL || Length == 0)
        return NULL;
    start = (ULONGLONG)Address + Offset;
    end = start + Length;
    if (end < start)
        return NULL;
    if (start < Hw->Sram.Physical ||
        end > Hw->Sram.Physical + Hw->Sram.Length)
        return NULL;
    return Hw->Sram.Base + (start - Hw->Sram.Physical);
}

static void
HwShmemWrite(void *Opaque, uint64_t Address, uint32_t Offset,
             const uint8_t *Data, uint32_t Length)
{
    PAPPLE_SMC_HW hw = Opaque;
    PUCHAR target = HwShmemPointer(hw, Address, Offset, Length);

    if (target == NULL)
        return;
    WRITE_REGISTER_BUFFER_UCHAR((volatile UCHAR *)target, (PUCHAR)Data,
                                Length);
}

static void
HwShmemRead(void *Opaque, uint64_t Address, uint32_t Offset, uint8_t *Out,
            uint32_t Length)
{
    PAPPLE_SMC_HW hw = Opaque;
    PUCHAR source = HwShmemPointer(hw, Address, Offset, Length);

    if (source == NULL) {
        RtlZeroMemory(Out, Length);
        return;
    }
    READ_REGISTER_BUFFER_UCHAR((volatile UCHAR *)source, Out, Length);
}

/* -- lifecycle ------------------------------------------------------------- */

NTSTATUS
AppleSmcHwStatusFromSession(
    _In_ int SessionResult
    )
{
    switch (SessionResult) {
    case NTASI_SMC_SESSION_OK:
    case NTASI_SMC_SESSION_NO_MESSAGE:
    case NTASI_SMC_SESSION_NOTIFICATION:
        return STATUS_SUCCESS;
    case NTASI_SMC_SESSION_ERR_ARGUMENT:
        return STATUS_INVALID_PARAMETER;
    case NTASI_SMC_SESSION_ERR_TRANSPORT:
        return STATUS_IO_DEVICE_ERROR;
    case NTASI_SMC_SESSION_ERR_TIMEOUT:
        return STATUS_IO_TIMEOUT;
    case NTASI_SMC_SESSION_ERR_VERSION:
        return STATUS_REVISION_MISMATCH;
    case NTASI_SMC_SESSION_ERR_BUFFER:
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    case NTASI_SMC_SESSION_ERR_CRASHED:
        return STATUS_DEVICE_HARDWARE_ERROR;
    case NTASI_SMC_SESSION_ERR_NOT_BOOTED:
        return STATUS_DEVICE_NOT_READY;
    case NTASI_SMC_SESSION_ERR_COMMAND:
        return STATUS_UNSUCCESSFUL;
    case NTASI_SMC_SESSION_ERR_PROTOCOL:
    default:
        return STATUS_DEVICE_PROTOCOL_ERROR;
    }
}

static VOID
HwUnmap(PAPPLE_SMC_HW_MMIO Target)
{
    if (Target->Base != NULL) {
        MmUnmapIoSpace(Target->Base, Target->Length);
        Target->Base = NULL;
        Target->Length = 0;
        Target->Physical = 0;
    }
}

static NTSTATUS
HwMap(PAPPLE_SMC_HW_MMIO Target, PCM_PARTIAL_RESOURCE_DESCRIPTOR Descriptor)
{
    if (Descriptor->u.Memory.Length == 0)
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    Target->Base = (PUCHAR)MmMapIoSpaceEx(Descriptor->u.Memory.Start,
                                          Descriptor->u.Memory.Length,
                                          PAGE_READWRITE | PAGE_NOCACHE);
    if (Target->Base == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;
    Target->Length = Descriptor->u.Memory.Length;
    Target->Physical = (ULONGLONG)Descriptor->u.Memory.Start.QuadPart;
    return STATUS_SUCCESS;
}

NTSTATUS
AppleSmcHwPrepare(
    _Inout_ PAPPLE_SMC_HW Hw,
    _In_ WDFCMRESLIST ResourcesTranslated
    )
{
    ULONG count = WdfCmResourceListGetCount(ResourcesTranslated);
    ULONG memoryIndex = 0;
    ULONG devicePrivateCount = 0;
    ULONG index;
    NTSTATUS status = STATUS_SUCCESS;

    RtlZeroMemory(Hw, sizeof(*Hw));

    for (index = 0; index < count; index++) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR descriptor =
            WdfCmResourceListGetDescriptor(ResourcesTranslated, index);

        if (descriptor == NULL)
            continue;
        switch (descriptor->Type) {
        case CmResourceTypeMemory:
            if (memoryIndex == 0)
                status = HwMap(&Hw->Asc, descriptor);
            else if (memoryIndex == 1)
                status = HwMap(&Hw->Sram, descriptor);
            else if (memoryIndex == 2)
                status = HwMap(&Hw->Mailbox, descriptor);
            else
                status = STATUS_DEVICE_CONFIGURATION_ERROR;
            if (!NT_SUCCESS(status))
                goto Fail;
            memoryIndex++;
            break;
        case CmResourceTypeInterrupt:
            /*
             * This transport is strictly polled and never connects an ISR;
             * tolerate at most one published line, refuse more.
             */
            Hw->InterruptResourceCount++;
            if (Hw->InterruptResourceCount > 1) {
                status = STATUS_DEVICE_CONFIGURATION_ERROR;
                goto Fail;
            }
            break;
        case CmResourceTypeDevicePrivate: {
            ULONGLONG expectedPhysical;

            if (devicePrivateCount >= memoryIndex) {
                status = STATUS_DEVICE_CONFIGURATION_ERROR;
                goto Fail;
            }
            expectedPhysical = devicePrivateCount == 0
                                   ? Hw->Asc.Physical
                                   : (devicePrivateCount == 1
                                          ? Hw->Sram.Physical
                                          : Hw->Mailbox.Physical);
            if (!ntasi_smc_resource_private_companion_matches(
                    descriptor->u.DevicePrivate.Data[0],
                    descriptor->u.DevicePrivate.Data[1],
                    descriptor->u.DevicePrivate.Data[2],
                    expectedPhysical)) {
                status = STATUS_DEVICE_CONFIGURATION_ERROR;
                goto Fail;
            }
            devicePrivateCount++;
            break;
        }
        default:
            status = STATUS_DEVICE_CONFIGURATION_ERROR;
            goto Fail;
        }
    }

    if ((memoryIndex != 2 && memoryIndex != 3) ||
        (devicePrivateCount != 0 && devicePrivateCount != memoryIndex) ||
        Hw->Asc.Length < APPLE_SMC_ASC_WINDOW_MIN ||
        Hw->Sram.Length < APPLE_SMC_SRAM_WINDOW_MIN ||
        Hw->Sram.Physical == 0) {
        status = STATUS_DEVICE_CONFIGURATION_ERROR;
        goto Fail;
    }

    if (memoryIndex == 3) {
        /* Exact T8152 (J804/J873) 3-window resource tuple selects ASCWrap-v8. */
        if (Hw->Asc.Physical != APPLE_SMC_T8152_ASC_BASE ||
            Hw->Asc.Length != APPLE_SMC_T8152_ASC_LENGTH ||
            Hw->Sram.Physical != APPLE_SMC_T8152_SRAM_BASE ||
            Hw->Sram.Length != APPLE_SMC_T8152_SRAM_LENGTH ||
            Hw->Mailbox.Physical != APPLE_SMC_T8152_MBOX_BASE ||
            Hw->Mailbox.Length != APPLE_SMC_T8152_MBOX_LENGTH) {
            status = STATUS_DEVICE_CONFIGURATION_ERROR;
            goto Fail;
        }
        Hw->Postoffice = TRUE;
        Hw->MailboxBase = Hw->Mailbox.Base + APPLE_SMC_POSTOFFICE_OFFSET;
    } else {
        /* A T8152 SMC without its separate mailbox must never use +0x8000. */
        if (Hw->Asc.Physical == APPLE_SMC_T8152_ASC_BASE &&
            Hw->Asc.Length == APPLE_SMC_T8152_ASC_LENGTH &&
            Hw->Sram.Physical == APPLE_SMC_T8152_SRAM_BASE &&
            Hw->Sram.Length == APPLE_SMC_T8152_SRAM_LENGTH) {
            status = STATUS_DEVICE_CONFIGURATION_ERROR;
            goto Fail;
        }
        Hw->Postoffice = FALSE;
        Hw->MailboxBase = Hw->Asc.Base + APPLE_SMC_MAILBOX_OFFSET;
    }

    Hw->Mapped = TRUE;
    return STATUS_SUCCESS;

Fail:
    HwUnmap(&Hw->Mailbox);
    HwUnmap(&Hw->Sram);
    HwUnmap(&Hw->Asc);
    RtlZeroMemory(Hw, sizeof(*Hw));
    return status;
}

VOID
AppleSmcHwRelease(
    _Inout_ PAPPLE_SMC_HW Hw
    )
{
    Hw->SessionUp = FALSE;
    Hw->Mapped = FALSE;
    HwUnmap(&Hw->Mailbox);
    HwUnmap(&Hw->Sram);
    HwUnmap(&Hw->Asc);
    RtlZeroMemory(Hw, sizeof(*Hw));
}

NTSTATUS
AppleSmcHwStart(
    _Inout_ PAPPLE_SMC_HW Hw
    )
{
    static const struct ntasi_asc_ops ascOps = {
        .cpu_read32 = HwCpuRead32,
        .cpu_write32 = HwCpuWrite32,
        .mailbox_read32 = HwMailboxRead32,
        .mailbox_read64 = HwMailboxRead64,
        .mailbox_write64 = HwMailboxWrite64,
        .dma_read_barrier = HwBarrier,
        .dma_write_barrier = HwBarrier,
        .service = HwPollPause,
        .mailbox_read_pair = HwMailboxReadPair,
        .mailbox_write_pair = HwMailboxWritePair,
    };
    static const struct ntasi_smc_shmem_ops shmemOps = {
        .write = HwShmemWrite,
        .read = HwShmemRead,
    };
    int result;

    if (!Hw->Mapped)
        return STATUS_DEVICE_NOT_READY;
    if (Hw->SessionUp)
        return STATUS_SUCCESS;

    result = ntasi_asc_init_variant(
        &Hw->Transport, &ascOps,
        Hw->Postoffice ? &ntasi_asc_hw_v8 : &ntasi_asc_hw_v4,
        Hw, APPLE_SMC_ASC_POLL_LIMIT);
    if (result != NTASI_ASC_OK)
        return STATUS_INVALID_PARAMETER;
    result = ntasi_smc_session_init(&Hw->Session, &Hw->Transport, &shmemOps,
                                    Hw, APPLE_SMC_SESSION_POLL_LIMIT,
                                    Hw->Sram.Physical, Hw->Sram.Length);
    if (result != NTASI_SMC_SESSION_OK)
        return AppleSmcHwStatusFromSession(result);

    result = ntasi_smc_session_boot(&Hw->Session);
    if (result != NTASI_SMC_SESSION_OK)
        return AppleSmcHwStatusFromSession(result);

    Hw->SessionUp = TRUE;
    return STATUS_SUCCESS;
}

VOID
AppleSmcHwStop(
    _Inout_ PAPPLE_SMC_HW Hw
    )
{
    /* Never sleep or stop the SMC: it is the system PMU. Detach only. */
    Hw->SessionUp = FALSE;
}

BOOLEAN
AppleSmcHwIsUp(
    _In_ PAPPLE_SMC_HW Hw
    )
{
    return Hw->SessionUp && Hw->Session.booted && !Hw->Session.crashed;
}

static NTSTATUS
HwRequireUp(PAPPLE_SMC_HW Hw)
{
    if (!Hw->Mapped || !Hw->SessionUp)
        return STATUS_DEVICE_NOT_READY;
    if (Hw->Session.crashed)
        return STATUS_DEVICE_HARDWARE_ERROR;
    return STATUS_SUCCESS;
}

NTSTATUS
AppleSmcHwWriteU32(
    _Inout_ PAPPLE_SMC_HW Hw,
    _In_ uint32_t Key,
    _In_ uint32_t Value
    )
{
    NTSTATUS status = HwRequireUp(Hw);

    if (!NT_SUCCESS(status))
        return status;
    return AppleSmcHwStatusFromSession(
        ntasi_smc_session_write_u32(&Hw->Session, Key, Value));
}

NTSTATUS
AppleSmcHwWriteU64(
    _Inout_ PAPPLE_SMC_HW Hw,
    _In_ uint32_t Key,
    _In_ uint64_t Value
    )
{
    NTSTATUS status = HwRequireUp(Hw);

    if (!NT_SUCCESS(status))
        return status;
    return AppleSmcHwStatusFromSession(
        ntasi_smc_session_write_u64(&Hw->Session, Key, Value));
}

NTSTATUS
AppleSmcHwRwU32(
    _Inout_ PAPPLE_SMC_HW Hw,
    _In_ uint32_t Key,
    _In_ uint32_t WriteValue,
    _Out_ uint32_t *ReadValue
    )
{
    NTSTATUS status = HwRequireUp(Hw);

    if (!NT_SUCCESS(status))
        return status;
    return AppleSmcHwStatusFromSession(
        ntasi_smc_session_rw_u32(&Hw->Session, Key, WriteValue, ReadValue));
}

NTSTATUS
AppleSmcHwWriteSmall(
    _Inout_ PAPPLE_SMC_HW Hw,
    _In_ uint32_t Key,
    _In_reads_bytes_(Size) const UCHAR *Data,
    _In_ UCHAR Size
    )
{
    NTSTATUS status = HwRequireUp(Hw);

    if (!NT_SUCCESS(status))
        return status;
    return AppleSmcHwStatusFromSession(
        ntasi_smc_session_write_small(&Hw->Session, Key, Data, Size));
}

NTSTATUS
AppleSmcHwRead(
    _Inout_ PAPPLE_SMC_HW Hw,
    _In_ uint32_t Key,
    _In_ UCHAR Size,
    _Out_writes_bytes_(Size) PUCHAR Out
    )
{
    NTSTATUS status = HwRequireUp(Hw);

    if (!NT_SUCCESS(status))
        return status;
    return AppleSmcHwStatusFromSession(
        ntasi_smc_session_read(&Hw->Session, Key, Size, Out));
}

NTSTATUS
AppleSmcHwGetKeyByIndex(
    _Inout_ PAPPLE_SMC_HW Hw,
    _In_ uint32_t Index,
    _Out_ uint32_t *KeyOut
    )
{
    NTSTATUS status = HwRequireUp(Hw);

    if (!NT_SUCCESS(status))
        return status;
    return AppleSmcHwStatusFromSession(
        ntasi_smc_session_get_key_by_index(&Hw->Session, Index, KeyOut));
}

NTSTATUS
AppleSmcHwGetKeyInfo(
    _Inout_ PAPPLE_SMC_HW Hw,
    _In_ uint32_t Key,
    _Out_ struct ntasi_smc_key_info *Info
    )
{
    NTSTATUS status = HwRequireUp(Hw);

    if (!NT_SUCCESS(status))
        return status;
    return AppleSmcHwStatusFromSession(
        ntasi_smc_session_get_key_info(&Hw->Session, Key, Info));
}
