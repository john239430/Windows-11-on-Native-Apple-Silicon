/* SPDX-License-Identifier: MIT */
#define CEN_FILE_ID 1
#include "Centauri.h"

/* Diagnostic value only: no MMIO sample was taken for this register. */
#define CEN_DIAGNOSTIC_UNAVAILABLE 0xBADC0DE2u

const GUID GUID_CENTAURI_PLATFORM_INTERFACE =
    {0xcf29579d, 0x3b50, 0x4662, {0xa4, 0xb1, 0xc2, 0x76, 0x0c, 0xe8, 0x22, 0x61}};
static const GUID CenBusInterfaceGuid =
    {0x496b8280, 0x6f25, 0x11d0, {0xbe, 0xaf, 0x08, 0x00, 0x2b, 0xe2, 0x09, 0x2f}};

USHORT CenGet16(const VOID *P) {
    const UCHAR *b = P; return (USHORT)(b[0] | ((USHORT)b[1] << 8));
}
ULONG CenGet32(const VOID *P) {
    const UCHAR *b = P;
    return b[0] | ((ULONG)b[1] << 8) | ((ULONG)b[2] << 16) | ((ULONG)b[3] << 24);
}
VOID CenPut16(VOID *P, USHORT V) {
    UCHAR *b = P; b[0] = (UCHAR)V; b[1] = (UCHAR)(V >> 8);
}
VOID CenPut32(VOID *P, ULONG V) {
    UCHAR *b = P; ULONG i; for (i = 0; i != 4; ++i) b[i] = (UCHAR)(V >> (i * 8));
}
VOID CenPut64(VOID *P, UINT64 V) {
    UCHAR *b = P; ULONG i; for (i = 0; i != 8; ++i) b[i] = (UCHAR)(V >> (i * 8));
}
VOID CenDelay(ULONG Ms) {
    LARGE_INTEGER interval; interval.QuadPart = -(LONGLONG)Ms * 10000;
    KeDelayExecutionThread(KernelMode, FALSE, &interval);
}
UINT64 CenNow(VOID) { return KeQueryInterruptTime() / 10000; }

NTSTATUS CenFaultAt(CEN_DEVICE *C, NTSTATUS Status, ULONG Site) {
    if (!C->FaultCount++) {
        C->FaultSite = Site; C->FaultStatus = Status; C->FaultTime = CenNow();
        /* An arbitrary failure may already have quiesced or lost the mapping.
         * Preserve CenHealthy's observations, but never probe MMIO to explain
         * a fault: that diagnostic read can replace the original failure. */
        if (!C->FaultRegsValid) {
            C->FaultExec = C->FaultIpc = CEN_DIAGNOSTIC_UNAVAILABLE;
        }
    }
    if (!C->Faulted) C->LastError = Status;
    C->Faulted = TRUE; C->Running = FALSE;
    return Status;
}
static ULONG CenRead(CEN_DEVICE *C, ULONG Offset) {
    if (!C->Bar || Offset > C->BarLength || C->BarLength - Offset < 4) {
        CenFault(C, STATUS_DEVICE_CONFIGURATION_ERROR); return MAXULONG;
    }
    return READ_REGISTER_ULONG((PULONG)(C->Bar + Offset));
}
ULONG CenRaw(CEN_DEVICE *C, ULONG Offset) {
    /* Fault telemetry must not retry an MMIO access after failure/quiescence. */
    if (C->Faulted) return CEN_DIAGNOSTIC_UNAVAILABLE;
    /* The first fault saw exec all-ones: the link is lost, issue no more MMIO. */
    if (C->FaultRegsValid && C->FaultExec == 0xFFFFFFFFu) return 0xBADC0DE1u;
    if (!C->Bar || Offset > C->BarLength || C->BarLength - Offset < 4) return 0xBADC0DE0u;
    return READ_REGISTER_ULONG((PULONG)(C->Bar + Offset));
}
USHORT CenRawIndex(CEN_DEVICE *C, ULONG Array, USHORT Ring) {
    USHORT count;
    if (!C->Context.Va || Array > 3) return MAXUSHORT;
    count = (Array == 0 || Array == 2) ? C->CrCount : C->TrCount;
    if (Ring >= count) return MAXUSHORT;
    return *(volatile USHORT *)(C->Context.Va + C->Index[Array] + Ring * 2);
}
VOID CenDoorbell(CEN_DEVICE *C, ULONG Offset, ULONG Value) {
    if (!C->Bar || C->Faulted || Offset > C->BarLength || C->BarLength - Offset < 4) {
        CenFault(C, STATUS_DEVICE_CONFIGURATION_ERROR); return;
    }
    KeMemoryBarrier();
    WRITE_REGISTER_ULONG((PULONG)(C->Bar + Offset), Value);
}
BOOLEAN CenHealthy(CEN_DEVICE *C) {
    ULONG exec, ipc = 2;
    BOOLEAN ipcSampled = FALSE;
    if (C->Faulted || !C->Lease) return FALSE;
    /* Linux reads Alpha ipc_status only during the handshake; afterwards
     * every Alpha path checks exec_stage alone (centauri_wifi.c). Keep the
     * values that failed: 3 is the firmware abort stage, all-ones is a lost
     * link/BAR, anything else a reset. */
    exec = CenRead(C, C->ExecRegister);
    if (exec == 2 && C->Running && C->Function != CEN_ALPHA) {
        ipc = CenRead(C, C->IpcRegister); ipcSampled = TRUE;
    }
    if (exec != 2 || ipc != 2) {
        if (!C->FaultCount) {
            /* Once exec is unhealthy, another register access is unsafe.
             * Keep only values the health check actually sampled. */
            C->FaultExec = exec; C->FaultIpc = ipcSampled ? ipc : CEN_DIAGNOSTIC_UNAVAILABLE;
            C->FaultRegsValid = TRUE;
        }
        CenFault(C, STATUS_DEVICE_HARDWARE_ERROR); return FALSE;
    }
    return TRUE;
}
static NTSTATUS CenWait(CEN_DEVICE *C, ULONG Offset, ULONG Expected) {
    UINT64 deadline = CenNow() + 2000;
    do {
        if (!CenHealthy(C)) return C->LastError;
        if (CenRead(C, Offset) == Expected) return STATUS_SUCCESS;
        CenDelay(1);
    } while (CenNow() < deadline);
    return CenFault(C, STATUS_IO_TIMEOUT);
}
USHORT CenIndex(CEN_DEVICE *C, ULONG Array, USHORT Ring) {
    USHORT count, value;
    if (!C->Context.Va || Array > 3) {
        CenFault(C, STATUS_INVALID_PARAMETER); return MAXUSHORT;
    }
    count = (Array == 0 || Array == 2) ? C->CrCount : C->TrCount;
    if (Ring >= count) {
        CenFault(C, STATUS_INVALID_PARAMETER); return MAXUSHORT;
    }
    value = *(volatile USHORT *)(C->Context.Va + C->Index[Array] + Ring * 2);
    KeMemoryBarrier(); return value;
}
VOID CenPublish(CEN_DEVICE *C, ULONG Array, USHORT Ring, USHORT Value) {
    USHORT count = (Array == 0 || Array == 2) ? C->CrCount : C->TrCount;
    if (!C->Context.Va || (Array != 2 && Array != 3) || Ring >= count) {
        CenFault(C, STATUS_INVALID_PARAMETER); return;
    }
    KeMemoryBarrier();
    *(volatile USHORT *)(C->Context.Va + C->Index[Array] + Ring * 2) = Value;
}

static BOOLEAN CenDmaValid(CEN_DMA *B, SIZE_T Length) {
    /* The DART sees only DeviceAddress, which must be 16 KiB aligned. The CPU
     * view needs natural alignment: the bus maps contiguous memory with 4 KiB
     * pages at an unrelated VA (as validmem() in CentauriPlatformCore.c), so a
     * 16 KiB VA demand failed prepare with 0xC0000182 on N1-13. */
    return B->Va && B->Token && B->Length >= Length &&
        !((ULONG_PTR)B->Va & 7) && !(B->DeviceAddress & 0x3fff) &&
        B->DeviceAddress <= MAXUINT64 - B->Length;
}

NTSTATUS CenPrepare(CEN_DEVICE *C, WDFDEVICE Device, WDFCMRESLIST Resources, ULONG Function) {
    PCM_PARTIAL_RESOURCE_DESCRIPTOR memory = NULL;
    ULONG i;
    PAGED_CODE();
    /* Require an owned BAR0, not a hard-coded physical address or sibling BAR. */
    for (i = 0; i < WdfCmResourceListGetCount(Resources); ++i) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR r = WdfCmResourceListGetDescriptor(Resources, i);
        if (r->Type == CmResourceTypeMemory) { memory = r; break; }
    }
    if (!memory) {
        /* AppleCentauriBus radio PDOs report no PnP resources; the bus's
         * platform interface names the BAR it sub-allocated (Centauri.h). */
        CEN_PLATFORM_INTERFACE platform;
        PHYSICAL_ADDRESS start;
        ULONG length;
        NTSTATUS status;
        RtlZeroMemory(&platform, sizeof(platform));
        C->Step = 1;
        status = WdfFdoQueryForInterface(Device, &GUID_CENTAURI_PLATFORM_INTERFACE,
            (PINTERFACE)&platform, sizeof(platform), CEN_PLATFORM_VERSION, NULL);
        if (!NT_SUCCESS(status)) return status;
        C->Step = 15;
        start = platform.BarStart; length = platform.BarLength;
        if (platform.Header.InterfaceDereference) platform.Header.InterfaceDereference(platform.Header.Context);
        if (platform.Header.Size < RTL_SIZEOF_THROUGH_FIELD(CEN_PLATFORM_INTERFACE, BarLength) || !length) return STATUS_DEVICE_CONFIGURATION_ERROR;
        return CenPrepareWindow(C, Device, start, length, Function);
    }
    return CenPrepareWindow(C, Device, memory->u.Memory.Start, memory->u.Memory.Length, Function);
}
NTSTATUS CenPrepareWindow(CEN_DEVICE *C, WDFDEVICE Device, PHYSICAL_ADDRESS Start, SIZE_T Length, ULONG Function) {
    BUS_INTERFACE_STANDARD bus;
    PCI_COMMON_CONFIG pci;
    WDF_OBJECT_ATTRIBUTES attributes;
    ULONG count;
    NTSTATUS status;
    PAGED_CODE();
    if (Function != CEN_ALPHA && Function != CEN_BETA) return STATUS_INVALID_PARAMETER;
    if (C->Lease || C->Bar) return STATUS_DEVICE_BUSY;
    RtlZeroMemory(C, sizeof(*C)); C->Device = Device; C->Function = Function;
    RtlZeroMemory(&bus, sizeof(bus)); RtlZeroMemory(&pci, sizeof(pci));
    C->Step = 2;
    status = WdfFdoQueryForInterface(Device, &CenBusInterfaceGuid,
        (PINTERFACE)&bus, sizeof(bus), 1, NULL);
    if (!NT_SUCCESS(status)) return status;
    C->Step = 3;
    count = bus.GetBusData(bus.Context, PCI_WHICHSPACE_CONFIG, &pci, 0, PCI_COMMON_HDR_LENGTH);
    bus.InterfaceDereference(bus.Context);
    C->Identity = (ULONG)pci.VendorID | ((ULONG)pci.DeviceID << 16);
    if (count != PCI_COMMON_HDR_LENGTH || pci.VendorID != 0x106b ||
        pci.DeviceID != (Function == CEN_ALPHA ? 0x1902 : 0x1903))
        return STATUS_DEVICE_CONFIGURATION_ERROR;

    C->Step = 4;
    if (Length < 0x1080 || (Start.QuadPart & (PAGE_SIZE - 1))) return STATUS_DEVICE_CONFIGURATION_ERROR;
    C->BarLength = Length;
    C->Step = 5;
    C->Bar = MmMapIoSpaceEx(Start, C->BarLength, PAGE_READWRITE | PAGE_NOCACHE);
    if (!C->Bar) return STATUS_INSUFFICIENT_RESOURCES;

    C->Step = 6;
    status = WdfFdoQueryForInterface(Device, &GUID_CENTAURI_PLATFORM_INTERFACE,
        (PINTERFACE)&C->Platform, sizeof(C->Platform), CEN_PLATFORM_VERSION, NULL);
    if (!NT_SUCCESS(status)) goto fail;
    C->InterfaceHeld = TRUE;
    C->Step = 7;
    /* Owners predating RequestRecovery report a shorter interface. */
    if (C->Platform.Header.Size < RTL_SIZEOF_THROUGH_FIELD(CEN_PLATFORM_INTERFACE, BarLength) ||
        C->Platform.Header.Version != CEN_PLATFORM_VERSION ||
        !((C->Platform.ChipId == 0x8142 && (C->Platform.BoardId == 813 || C->Platform.BoardId == 815)) ||
          (C->Platform.ChipId == 0x8152 && C->Platform.BoardId == 804) ||
          (C->Platform.ChipId == 0x6050 && C->Platform.BoardId != 0)) ||
        C->Platform.FirmwareProfile != CEN_PROFILE_25G76 ||
        !C->Platform.Acquire || !C->Platform.Allocate || !C->Platform.Quiesce ||
        !C->Platform.Free || !C->Platform.Release || !C->Platform.Header.InterfaceDereference) {
        status = STATUS_REVISION_MISMATCH; goto fail;
    }
    C->Step = 8;
    status = C->Platform.Acquire(C->Platform.Header.Context, Device, Function, &C->Lease);
    if (!NT_SUCCESS(status)) goto fail;
    C->Step = 9;
    if (!C->Lease) { status = STATUS_DEVICE_CONFIGURATION_ERROR; goto fail; }
    C->ExecRegister = Function == CEN_ALPHA ? 8 : 0x18;
    C->IpcRegister = Function == CEN_ALPHA ? 0xc : 0;
    C->ContextRegister = Function == CEN_ALPHA ? 0x10 : 4;
    C->ControlRegister = Function == CEN_ALPHA ? 0x1028 : 0x107c;
    C->Doorbell = Function == CEN_ALPHA ? 0x1004 : 0x1000;
    C->Step = 10;
    if (!CenHealthy(C) || CenRead(C, C->IpcRegister) != 0) {
        status = STATUS_DEVICE_NOT_READY; goto fail;
    }
    C->Step = 11;
    status = C->Platform.Allocate(C->Lease,
        Function == CEN_BETA ? 0x100000 : 0x10000, 0x4000, &C->Context);
    if (!NT_SUCCESS(status)) goto fail;
    if (Function == CEN_BETA) C->Window = C->Context;
    else { C->Step = 12; status = C->Platform.Allocate(C->Lease, 0x1000000, 0x4000, &C->Window); }
    if (!NT_SUCCESS(status)) goto fail;
    C->Step = 13;
    if (!CenDmaValid(&C->Context, 0x10000) || !CenDmaValid(&C->Window,
        Function == CEN_ALPHA ? 0x1000000 : 0x100000)) {
        status = STATUS_DEVICE_CONFIGURATION_ERROR; goto fail;
    }
    C->Step = 14;
    WDF_OBJECT_ATTRIBUTES_INIT(&attributes); attributes.ParentObject = Device;
    status = WdfWaitLockCreate(&attributes, &C->Lock);
    if (!NT_SUCCESS(status)) goto fail;
    C->Step = 0;
    return STATUS_SUCCESS;
fail:
    {
        ULONG step = C->Step, identity = C->Identity;
        C->LastError = status; (VOID)CenRelease(C);
        C->Step = step; C->Identity = identity; return status;
    }
}

NTSTATUS CenStart(CEN_DEVICE *C) {
    UCHAR *h = C->Context.Va;
    UINT64 dma = C->Context.DeviceAddress;
    ULONG i;
    NTSTATUS status;
    PAGED_CODE();
    if (!h || C->Published || !CenHealthy(C)) return STATUS_DEVICE_NOT_READY;
    RtlZeroMemory(h, C->Context.Length); RtlZeroMemory(C->Window.Va, C->Window.Length);
    C->TrCount = C->Function == CEN_ALPHA ? 192 : 22;
    C->CrCount = C->Function == CEN_ALPHA ? 234 : 1;
    C->Index[0] = 0x78;
    C->Index[1] = C->Index[0] + C->CrCount * 2;
    C->Index[2] = C->Index[1] + C->TrCount * 2;
    C->Index[3] = C->Index[2] + C->CrCount * 2;
    C->MainTr = 0x2000; C->MainCr = 0x2200; C->Messages = 0x4000;
    CenPut16(h, 0x300); CenPut16(h + 2, 0x68); CenPut64(h + 8, dma + 0x68);
    for (i = 0; i < 4; ++i) CenPut64(h + 0x10 + i * 8, dma + C->Index[i]);
    CenPut16(h + 0x30, C->CrCount); CenPut16(h + 0x32, C->TrCount);
    CenPut64(h + 0x34, dma + C->MainCr); CenPut64(h + 0x3c, dma + C->MainTr);
    CenPut16(h + 0x44, 16); CenPut16(h + 0x46, 16);
    if (C->Function == CEN_BETA) h[0x53] = 4;
    CenPut64(h + 0x58, C->Window.DeviceAddress + (C->Function == CEN_ALPHA ? 0x800000 : 0x10000));
    CenPut64(h + 0x60, C->Function == CEN_ALPHA ? 0x500000 : 0);
    i = C->Function == CEN_ALPHA ? 0x18 : 0xc;
    CenDoorbell(C, i, (ULONG)C->Window.DeviceAddress);
    CenDoorbell(C, i + 4, (ULONG)(C->Window.DeviceAddress >> 32));
    CenDoorbell(C, i + 8, (ULONG)C->Window.Length);
    C->Published = TRUE;
    CenDoorbell(C, C->ControlRegister, 1);
    status = CenWait(C, C->IpcRegister, 1); if (!NT_SUCCESS(status)) return status;
    CenDoorbell(C, C->ContextRegister, (ULONG)dma);
    CenDoorbell(C, C->ContextRegister + 4, (ULONG)(dma >> 32));
    CenDoorbell(C, C->ControlRegister, 2);
    status = CenWait(C, C->IpcRegister, 2);
    if (NT_SUCCESS(status)) C->Running = TRUE;
    return status;
}

/* Alpha follows Linux alpha_message() (centauri_wifi.c @ 78828af3): publish the
 * main TR head at index[3][0] and, after the first message, mirror it at
 * index[3][8] (MTR_VEC); complete when the TR tail index[1][0] reaches it
 * (2 s); then ack completion vector 0 by copying its head. Linux never reads
 * the main completion record or requires the CR head to match. */
NTSTATUS CenMessage(CEN_DEVICE *C, const VOID *Message, USHORT Length) {
    USHORT slot = C->MainHead, next = (USHORT)((slot + 1) % 16), tag;
    ULONG stride = C->Function == CEN_BETA ? 32 : 16;
    BOOLEAN alpha = C->Function == CEN_ALPHA;
    UCHAR *d, *r;
    UINT64 deadline;
    PAGED_CODE();
    if (!Length || Length > 512 || !Message || !C->Running || !CenHealthy(C))
        return STATUS_INVALID_DEVICE_STATE;
    if (CenIndex(C, 1, 0) != slot || (!alpha && CenIndex(C, 0, 0) != slot))
        return CenFault(C, STATUS_DEVICE_PROTOCOL_ERROR);
    tag = (USHORT)(C->MainTag + 1);
    d = C->Context.Va + C->MainTr + slot * 16;
    r = C->Context.Va + C->MainCr + slot * stride;
    RtlZeroMemory(d, 16); RtlZeroMemory(r, stride);
    RtlZeroMemory(C->Context.Va + C->Messages + slot * 512, 512);
    RtlCopyMemory(C->Context.Va + C->Messages + slot * 512, Message, Length);
    CenPut32(d, 1u | ((ULONG)Length << 8));
    CenPut64(d + 4, C->Context.DeviceAddress + C->Messages + slot * 512);
    CenPut16(d + 12, tag);
    CenPublish(C, 3, 0, next);
    if (alpha && slot) CenPublish(C, 3, 8, next);
    CenDoorbell(C, C->Doorbell, C->Function == CEN_BETA ? next : 1);
    deadline = CenNow() + (alpha ? 2000 : 1500);
    while (CenIndex(C, 1, 0) != next || (!alpha && CenIndex(C, 0, 0) != next)) {
        if (!CenHealthy(C)) return C->LastError;
        if (CenNow() >= deadline) return CenFault(C, STATUS_IO_TIMEOUT);
        CenDelay(1);
    }
    KeMemoryBarrier();
    if (!alpha && (CenGet16(r + 4) != tag || CenGet16(r + 6) != Length || CenGet32(r + 8)))
        return CenFault(C, STATUS_DEVICE_PROTOCOL_ERROR);
    C->MainHead = next; C->MainTag = tag;
    CenPublish(C, 2, 0, alpha ? CenIndex(C, 0, 0) : next);
    return STATUS_SUCCESS;
}

NTSTATUS CenStop(CEN_DEVICE *C) {
    PAGED_CODE();
    C->Running = FALSE;
    /* IPC shutdown on Beta has aborted on Linux. Do not guess an IPC stop
     * command and then free memory. Only the platform owner can drain DMA. */
    /* An acquired lease also owns allocations before IPC publication. Failed
     * PrepareHardware must release them through the same quiescence gate. */
    if (C->Lease && !C->Platform.Quiesce(C->Lease))
        return CenFault(C, STATUS_DEVICE_HARDWARE_ERROR);
    C->Published = FALSE; return STATUS_SUCCESS;
}
VOID CenRequestRecovery(CEN_DEVICE *C, ULONG Reason, BOOLEAN CaptureCrash) {
    PAGED_CODE();
    if (C->Lease && CEN_PLATFORM_HAS_RECOVERY(&C->Platform))
        C->Platform.RequestRecovery(C->Lease, Reason, CaptureCrash);
}
NTSTATUS CenRelease(CEN_DEVICE *C) {
    NTSTATUS status = CenStop(C);
    if (!NT_SUCCESS(status)) {
        /* The provider owns these allocations independently of the WDF tree.
         * Quarantine is deliberate; the provider reclaims only after reset. */
        return status;
    }
    if (C->Lease) {
        if (C->Window.Token && C->Window.Token != C->Context.Token)
            C->Platform.Free(C->Lease, &C->Window);
        if (C->Context.Token) C->Platform.Free(C->Lease, &C->Context);
        C->Platform.Release(C->Lease); C->Lease = NULL;
    }
    if (C->InterfaceHeld) {
        if (C->Platform.Header.InterfaceDereference)
            C->Platform.Header.InterfaceDereference(C->Platform.Header.Context);
        C->InterfaceHeld = FALSE;
    }
    if (C->Bar) { MmUnmapIoSpace(C->Bar, C->BarLength); C->Bar = NULL; }
    if (C->Lock) { WdfObjectDelete(C->Lock); C->Lock = NULL; }
    return STATUS_SUCCESS;
}

VOID CenFifoInitialize(CEN_FIFO *Q) { RtlZeroMemory(Q, sizeof(*Q)); KeInitializeSpinLock(&Q->Lock); }
BOOLEAN CenFifoPush(CEN_FIFO *Q, const VOID *P, ULONG Length) {
    KIRQL irql; ULONG next; BOOLEAN ok = FALSE;
    if (!Length || Length > CEN_MAX_PACKET) return FALSE;
    KeAcquireSpinLock(&Q->Lock, &irql); next = (Q->Write + 1) % CEN_FIFO_COUNT;
    if (next != Q->Read) {
        Q->Packets[Q->Write].Length = Length;
        RtlCopyMemory(Q->Packets[Q->Write].Bytes, P, Length); Q->Write = next; ok = TRUE;
    }
    KeReleaseSpinLock(&Q->Lock, irql); return ok;
}
/* Each FIFO has exactly one consumer. Peek+Pop is one consumer transaction. */
BOOLEAN CenFifoPeek(CEN_FIFO *Q, CEN_PACKET *P) {
    KIRQL irql; BOOLEAN ok;
    KeAcquireSpinLock(&Q->Lock, &irql); ok = Q->Read != Q->Write;
    if (ok) {
        ULONG length = Q->Packets[Q->Read].Length;
        if (length > CEN_MAX_PACKET) length = CEN_MAX_PACKET;
        P->Length = length;
        if (length) RtlCopyMemory(P->Bytes, Q->Packets[Q->Read].Bytes, length);
    }
    KeReleaseSpinLock(&Q->Lock, irql); return ok;
}
VOID CenFifoPop(CEN_FIFO *Q) {
    KIRQL irql; KeAcquireSpinLock(&Q->Lock, &irql);
    if (Q->Read != Q->Write) {
        CEN_PACKET *slot = &Q->Packets[Q->Read];
        if (slot->Length >= 14 && slot->Length <= CEN_MAX_PACKET &&
            slot->Bytes[12] == 0x88 && slot->Bytes[13] == 0x8e)
            RtlSecureZeroMemory(slot->Bytes, slot->Length);
        slot->Length = 0;
        Q->Read = (Q->Read + 1) % CEN_FIFO_COUNT;
    }
    KeReleaseSpinLock(&Q->Lock, irql);
}
VOID CenFifoClear(CEN_FIFO *Q) {
    KIRQL irql; KeAcquireSpinLock(&Q->Lock, &irql);
    RtlSecureZeroMemory(Q->Packets, sizeof(Q->Packets)); Q->Read = Q->Write = 0;
    KeReleaseSpinLock(&Q->Lock, irql);
}
NTSTATUS CenReadBinary(WDFDEVICE Device, PCUNICODE_STRING Name, PVOID Value, ULONG Length) {
    WDFKEY key; ULONG length, type; NTSTATUS status;
    status = WdfDeviceOpenRegistryKey(Device, PLUGPLAY_REGKEY_DEVICE,
        KEY_READ, WDF_NO_OBJECT_ATTRIBUTES, &key);
    if (!NT_SUCCESS(status)) return status;
    status = WdfRegistryQueryValue(key, Name, Length, Value, &length, &type);
    WdfRegistryClose(key);
    if (!NT_SUCCESS(status)) return status;
    return type == REG_BINARY && length == Length ? STATUS_SUCCESS : STATUS_INVALID_PARAMETER;
}
NTSTATUS CenReadAddress(WDFDEVICE Device, PCUNICODE_STRING Name, UCHAR Address[6]) {
    NTSTATUS status = CenReadBinary(Device, Name, Address, 6);
    if (!NT_SUCCESS(status)) return status;
    if (
        !(Address[0] | Address[1] | Address[2] | Address[3] | Address[4] | Address[5]) ||
        (Address[0] & Address[1] & Address[2] & Address[3] & Address[4] & Address[5]) == 0xff)
        return STATUS_INVALID_PARAMETER;
    return STATUS_SUCCESS;
}
