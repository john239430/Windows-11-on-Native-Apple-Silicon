/* SPDX-License-Identifier: MIT */
#include "../AppleCentauriCommon/Centauri.h"
#include <bthxddi.h>
#include <bcrypt.h>
#include "CentauriBluetoothHci.h"
#include "CentauriBluetoothIoctl.h"

typedef struct _BT_RING {
    USHORT Id, Slots, Footer, Head, Post;
    ULONG Offset;
    BOOLEAN Receive;
} BT_RING;
typedef struct _BT_DEVICE {
    CEN_DEVICE Bus;
    WDFTIMER Timer;     /* 2 ms heartbeat, coalesced by the system clock */
    WDFTIMER FastTimer; /* 1 ms high-resolution poll while there is traffic */
    WDFWORKITEM ServiceWork;
    CEN_BT_DIAGNOSTIC Diagnostic;
    WDFQUEUE Reads[2];
    WDFQUEUE IoQueue;
    CEN_FIFO Rx[2], Tx[3];
    BT_RING Rings[15];
    CEN_PACKET Scratch;
    CEN_BT_HCI Hci;
    UCHAR Address[6];
    UCHAR ResetCompletion[6];
    BOOLEAN Ready, ChildAdded, Negotiated, Initialized, WarmSuspended;
    BOOLEAN Resetting; /* a later Reset: completions of earlier stack commands are stale */
    BOOLEAN RecoveryRequested;
    UINT64 LastActivity;
    volatile LONG Stopping;
    volatile LONG ReadService; /* callers wanting BthMini reads completed */
    volatile LONG DisplayOff;
    PVOID DisplayStateHandle;
} BT_DEVICE;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(BT_DEVICE, BtGet)
#define BT_ACTIVE_MS 100u /* fast polling continues this long after traffic */
#define BT_DISPLAY_OFF_POLL_MS 50u

DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD BtAdd;
EVT_WDF_DEVICE_PREPARE_HARDWARE BtPrepare;
EVT_WDF_DEVICE_RELEASE_HARDWARE BtRelease;
EVT_WDF_DEVICE_D0_ENTRY BtEnter;
EVT_WDF_DEVICE_D0_EXIT BtExit;
EVT_WDF_TIMER BtTimer;
EVT_WDF_TIMER BtFastTimer;
EVT_WDF_WORKITEM BtWorkItem;
EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL BtIoctl;
EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL BtDiagnosticIoctl;

static VOID BtPost(BT_DEVICE *B, BT_RING *R, USHORT Value) {
    CenPublish(&B->Bus, 3, R->Id, Value);
    CenDoorbell(&B->Bus, 0x1000 + R->Id * 4, Value);
}
static PUCHAR BtDescriptor(BT_DEVICE *B, BT_RING *R, USHORT Slot) {
    return B->Bus.Window.Va + R->Offset + Slot * (16u + R->Footer);
}
static VOID BtFill(BT_DEVICE *B, BT_RING *R, USHORT Slot) {
    UCHAR *d = BtDescriptor(B, R, Slot);
    RtlZeroMemory(d, 16u + R->Footer);
    CenPut32(d, 1u | ((ULONG)R->Footer << 8)); CenPut16(d + 12, (USHORT)(Slot + 1));
}
static NTSTATUS BtOpenRings(BT_DEVICE *B) {
    static const USHORT ids[] = {1, 2, 4, 7, 8, 10, 3, 5, 6, 9, 11, 12, 13, 14, 15};
    static const USHORT slots[] = {5, 9, 17, 17, 9, 17, 9, 9, 5, 9, 9, 128, 17, 9, 9};
    static const USHORT footers[] = {260, 2592, 256, 260, 2592, 256, 724, 260, 1024, 724, 268, 1024, 260, 1304, 1304};
    UCHAR config[] = {9, 0, 0xff, 0xff};
    ULONG offset = 0x20000, i;
    NTSTATUS status = CenMessage(&B->Bus, config, sizeof(config));
    if (!NT_SUCCESS(status)) return status;
    for (i = 0; i < RTL_NUMBER_OF(ids); ++i) {
        UCHAR message[0x34] = {0};
        ULONG words = footers[i] / 4, shift = 0;
        USHORT j;
        BT_RING *r = &B->Rings[i];
        r->Id = ids[i]; r->Slots = slots[i]; r->Footer = footers[i];
        r->Receive = (r->Id >= 7 && r->Id <= 13) || r->Id == 15; r->Offset = offset;
        offset = (offset + r->Slots * (16u + r->Footer) + 0xfff) & ~0xfffu;
        if (offset > B->Bus.Window.Length) return STATUS_INSUFFICIENT_RESOURCES;
        while (words > 255 && !(words & 1) && shift < 4) { words >>= 1; ++shift; }
        if (words > 255) return STATUS_INVALID_PARAMETER;
        message[0] = 1; message[2] = (UCHAR)words; message[3] = (UCHAR)(shift << 4);
        CenPut16(message + 4, r->Id);
        CenPut64(message + 8, B->Bus.Window.DeviceAddress + r->Offset);
        CenPut64(message + 0x10, MAXUINT64);
        CenPut16(message + 0x18, r->Slots); CenPut16(message + 0x1a, 0xffff);
        CenPut16(message + 0x1c, r->Id); CenPut16(message + 0x1e, 0x40);
        status = CenMessage(&B->Bus, message, sizeof(message));
        if (!NT_SUCCESS(status)) return status;
        if (r->Receive) {
            for (j = 0; j + 1 < r->Slots; ++j) BtFill(B, r, j);
            r->Post = (USHORT)(r->Slots - 1); BtPost(B, r, r->Post);
        }
    }
    return STATUS_SUCCESS;
}

static BOOLEAN BtScanOpcode(USHORT Opcode) {
    return Opcode == 0x0401 || Opcode == 0x0402 || Opcode == 0x200b ||
        Opcode == 0x200c || Opcode == 0x2041 || Opcode == 0x2042;
}
static VOID BtNoteCommand(BT_DEVICE *B, USHORT Opcode) {
    B->Diagnostic.CommandsSent++;
    switch (Opcode) {
    case 0x0401: B->Diagnostic.InquiryCommands++; break;
    case 0x200b: B->Diagnostic.LeLegacyParamCommands++; break;
    case 0x200c: B->Diagnostic.LeLegacyEnableCommands++; break;
    case 0x2041: B->Diagnostic.LeExtParamCommands++; break;
    case 0x2042: B->Diagnostic.LeExtEnableCommands++; break;
    default: break;
    }
}
static NTSTATUS BtSend(BT_DEVICE *B, ULONG RingIndex, const UCHAR *Packet, ULONG Length) {
    BT_RING *r = &B->Rings[RingIndex];
    USHORT tail = CenIndex(&B->Bus, 1, r->Id);
    USHORT next = (USHORT)((r->Head + 1) % r->Slots);
    UCHAR *d;
    if (tail >= r->Slots) return CenFault(&B->Bus, STATUS_DEVICE_PROTOCOL_ERROR);
    if (next == tail) return STATUS_DEVICE_BUSY;
    if (!Length || Length > r->Footer) return STATUS_INVALID_BUFFER_SIZE;
    d = BtDescriptor(B, r, r->Head);
    RtlZeroMemory(d, 16u + r->Footer); RtlCopyMemory(d + 16, Packet, Length);
    if (RingIndex == 0) {
        /* The slot is not posted yet, so it can be rewritten in place. */
        Length = (ULONG)CenBtPrepareCommand(&B->Hci, d + 16, Length, r->Footer);
        if (!Length) return STATUS_DEVICE_BUSY;
        BtNoteCommand(B, CenGet16(Packet));
    }
    CenPut32(d, 1u | (Length << 8)); CenPut16(d + 12, (USHORT)(r->Head + 1));
    B->LastActivity = CenNow();
    r->Head = next; BtPost(B, r, next); return STATUS_SUCCESS;
}

/* One copy into an available host FIFO slot, then normalize before publication.
 * Never edit the device-visible RX descriptor in-place.
 * Bus.Lock serializes link/diagnostic state, Q.Lock publishes the FIFO entry. */
static BOOLEAN BtEnqueueEvent(BT_DEVICE *B, const UCHAR *Packet, ULONG Length) {
    CEN_FIFO *q = &B->Rx[0];
    KIRQL irql;
    ULONG next;
    CEN_PACKET *slot;
    CEN_BT_REPORT_COUNTS reports;
    USHORT opcode = 0;
    UCHAR completion = 0;
    if (!Length || Length > CEN_MAX_PACKET) return FALSE;
    KeAcquireSpinLock(&q->Lock, &irql);
    next = (q->Write + 1) % CEN_FIFO_COUNT;
    if (next == q->Read) {
        B->Diagnostic.FifoBackpressure++;
        KeReleaseSpinLock(&q->Lock, irql);
        return FALSE;
    }
    slot = &q->Packets[q->Write];
    slot->Length = Length;
    RtlCopyMemory(slot->Bytes, Packet, Length);
    CenBtNormalizeEvent(&B->Hci, slot->Bytes, Length);
    reports = CenBtNormalizeScanReports(slot->Bytes, Length);
    B->Diagnostic.ExtendedReports += reports.Reports;
    B->Diagnostic.PhyFixedReports += reports.PhyFixed;
    B->Diagnostic.ScanResponseFixedReports += reports.ScanResponseFixed;
    B->Diagnostic.TruncatedReportEvents += reports.Truncated;
    if (Length >= 6 && slot->Bytes[0] == 0x0e) {
        opcode = CenGet16(slot->Bytes + 3); completion = slot->Bytes[5];
    } else if (Length == 6 && slot->Bytes[0] == 0x0f) {
        opcode = CenGet16(slot->Bytes + 4); completion = slot->Bytes[2];
    }
    if (BtScanOpcode(opcode)) {
        B->Diagnostic.ScanReplies++; B->Diagnostic.LastScanOpcode = opcode;
        B->Diagnostic.LastScanStatus = completion;
    }
    B->Diagnostic.EventsQueued++;
    q->Write = next;
    KeReleaseSpinLock(&q->Lock, irql);
    return TRUE;
}
/* A malformed frame is dropped and its buffer posted again, as on Linux: it
 * must not take the radio down. Only a ring index out of range is fatal, since
 * nothing on that ring can be trusted afterwards. */
static NTSTATUS BtReceive(BT_DEVICE *B) {
    ULONG i;
    if (!CenHealthy(&B->Bus)) return B->Bus.LastError;
    for (i = 3; i < RTL_NUMBER_OF(B->Rings); ++i) {
        BT_RING *r = &B->Rings[i];
        USHORT tail = CenIndex(&B->Bus, 1, r->Id);
        ULONG budget = r->Slots - 1;
        if (!r->Receive) continue;
        if (tail >= r->Slots) return CenFault(&B->Bus, STATUS_DEVICE_PROTOCOL_ERROR);
        while (r->Head != tail && budget--) {
            UCHAR *d = BtDescriptor(B, r, r->Head), *packet = d + 16;
            ULONG wire = CenGet32(d) >> 8, length = 0;
            if (wire <= r->Footer) {
                if (i == 3) length = (ULONG)CenBtEventLength(packet, wire);
                else if (i == 4 || i == 5) length = (ULONG)CenBtAclLength(packet, wire);
                /* The isochronous ring prefixes a packet type. It can carry ACL
                 * data; BTHX has no isochronous or voice type to pass on. */
                else if (r->Id == 11 && wire > 1 && packet[0] == 2) {
                    ++packet; length = (ULONG)CenBtAclLength(packet, wire - 1);
                }
            }
            /* Never silently lose HCI credits/events on a full software FIFO. */
            if (length && i == 3 && !BtEnqueueEvent(B, packet, length)) break;
            if (length && i != 3 && !CenFifoPush(&B->Rx[1], packet, length)) break;
            if (!length) {
                if (i >= 3 && i <= 5) B->Diagnostic.MalformedFrames++;
                else B->Diagnostic.UnsupportedFrames++;
            }
            B->LastActivity = CenNow();
            r->Head = (USHORT)((r->Head + 1) % r->Slots);
            BtFill(B, r, r->Post); r->Post = (USHORT)((r->Post + 1) % r->Slots);
            BtPost(B, r, r->Post);
        }
    }
    return STATUS_SUCCESS;
}

/* Native startup runs while servicing the stack's Reset. Internal completions
 * are consumed here; only the actual Reset completion is returned to BthMini. */
static NTSTATUS BtCommand(BT_DEVICE *B, USHORT Opcode, const UCHAR *Data,
                          UCHAR Length, UCHAR *Reply, ULONG *ReplyLength) {
    UCHAR command[258] = {0};
    UINT64 deadline = CenNow() + 2000;
    NTSTATUS status;
    CenPut16(command, Opcode); command[2] = Length;
    if (Length) RtlCopyMemory(command + 3, Data, Length);
    status = BtSend(B, 0, command, Length + 3u);
    RtlSecureZeroMemory(command, sizeof(command));
    if (!NT_SUCCESS(status)) return status;
    do {
        status = BtReceive(B); if (!NT_SUCCESS(status)) return status;
        while (CenFifoPeek(&B->Rx[0], &B->Scratch)) {
            UCHAR *p = B->Scratch.Bytes; ULONG size = B->Scratch.Length;
            if (size >= 6 && p[0] == 0x0e && CenGet16(p + 3) == Opcode) {
                status = p[5] ? STATUS_DEVICE_PROTOCOL_ERROR : STATUS_SUCCESS;
                if (Opcode == 0x0c03 && size != sizeof(B->ResetCompletion))
                    status = STATUS_DEVICE_PROTOCOL_ERROR;
                if (Opcode == 0x0c03 && size == sizeof(B->ResetCompletion))
                    RtlCopyMemory(B->ResetCompletion, p, sizeof(B->ResetCompletion));
                if (NT_SUCCESS(status) && ReplyLength) {
                    if (size - 6 > *ReplyLength) status = STATUS_BUFFER_TOO_SMALL;
                    else { if (Reply) RtlCopyMemory(Reply, p + 6, size - 6); *ReplyLength = size - 6; }
                }
                CenFifoPop(&B->Rx[0]); RtlSecureZeroMemory(&B->Scratch, sizeof(B->Scratch));
                return status;
            }
            /* At first startup no stack requests exist yet: unexpected command
             * responses fail it instead of being mistaken for success of our
             * command. A later Reset may still meet completions of commands
             * the stack sent before it; the stack no longer waits for those. */
            CenFifoPop(&B->Rx[0]);
            if (!B->Resetting && (p[0] == 0x0e || p[0] == 0x0f)) return STATUS_DEVICE_PROTOCOL_ERROR;
        }
        CenDelay(1);
    } while (CenNow() < deadline);
    return CenFault(&B->Bus, STATUS_IO_TIMEOUT);
}
/* The controller refuses to encrypt a Classic link with the older cipher, so a
 * link needs Secure Connections, which every Reset turns off. Windows does not
 * turn it on. Simple pairing comes first: the controller requires that order.
 * A refusal leaves Low Energy working, so only a transport failure is fatal. */
static NTSTATUS BtEnableSecureConnections(BT_DEVICE *B) {
    static const UCHAR enable[] = {1};
    NTSTATUS status = BtCommand(B, 0x0c56, enable, sizeof(enable), NULL, NULL);
    if (NT_SUCCESS(status)) status = BtCommand(B, 0x0c7a, enable, sizeof(enable), NULL, NULL);
    B->Diagnostic.SecureConnections = NT_SUCCESS(status) ? 1 : 0;
    return B->Bus.Faulted ? B->Bus.LastError : STATUS_SUCCESS;
}
static NTSTATUS BtInitializeController(BT_DEVICE *B) {
    static const UCHAR voice[] = {0x01, 0x00, 0xff, 0xff, 0xff, 0xff};
    UCHAR ff[16], seed[24], features[4], awake[2] = {0};
    ULONG length = sizeof(features);
    NTSTATUS status;
    RtlFillMemory(ff, sizeof(ff), 0xff);
    status = BCryptGenRandom(NULL, seed, sizeof(seed), BCRYPT_USE_SYSTEM_PREFERRED_RNG);
    if (!NT_SUCCESS(status)) return status;
    status = BtCommand(B, 0xfc06, B->Address, 6, NULL, NULL);
    if (NT_SUCCESS(status)) status = BtCommand(B, 0xff0b, ff, sizeof(ff), NULL, NULL);
    if (NT_SUCCESS(status)) status = BtCommand(B, 0xfe44, seed, sizeof(seed), NULL, NULL);
    RtlSecureZeroMemory(seed, sizeof(seed));
    if (NT_SUCCESS(status)) status = BtCommand(B, 0x0c03, NULL, 0, NULL, NULL);
    /* Route voice over the synchronous rings. Voice only: not fatal unless the
     * transport itself failed. */
    if (NT_SUCCESS(status) && !NT_SUCCESS(BtCommand(B, 0xfe10, voice, sizeof(voice), NULL, NULL))) {
        B->Diagnostic.VoiceRouteFailed = 1;
        if (B->Bus.Faulted) status = B->Bus.LastError;
    }
    if (NT_SUCCESS(status)) status = BtCommand(B, 0xffa3, NULL, 0, features, &length);
    if (!NT_SUCCESS(status)) return status;
    if (length != 4 || !(CenGet32(features) & (1u << 9))) return STATUS_NOT_SUPPORTED;
    B->Hci.Hrb = 1;
    status = BtCommand(B, 0xfda0, awake, sizeof(awake), NULL, NULL);
    return NT_SUCCESS(status) ? BtEnableSecureConnections(B) : status;
}
/* A later Reset: the stack turning the radio back on (airplane mode, Settings
 * toggle). As Linux hci_dev_open() after close: the transport rings stay up and
 * only HCI Reset goes to the controller; the native startup commands ran once.
 * Reset drops every connection, so forget link types, pending proprietary
 * connects and queued traffic for the old handles first. The stack discards
 * everything it has not seen before its Reset completes. */
static NTSTATUS BtResetController(BT_DEVICE *B) {
    UCHAR awake[2] = {0};
    ULONG i;
    NTSTATUS status;
    for (i = 0; i < 3; ++i) CenFifoClear(&B->Tx[i]);
    for (i = 0; i < 2; ++i) CenFifoClear(&B->Rx[i]);
    CenBtHciReset(&B->Hci);
    B->Resetting = TRUE;
    status = BtCommand(B, 0x0c03, NULL, 0, NULL, NULL);
    B->Resetting = FALSE;
    if (NT_SUCCESS(status) && B->Hci.Hrb) status = BtCommand(B, 0xfda0, awake, sizeof(awake), NULL, NULL);
    if (NT_SUCCESS(status)) status = BtEnableSecureConnections(B);
    if (NT_SUCCESS(status)) B->Diagnostic.Resets++;
    return status;
}

/* Complete BthMini reads after releasing Bus.Lock: completion can
 * synchronously reenter the upper Bluetooth stack and submit more requests. */
static VOID BtServiceReads(BT_DEVICE *B, ULONG Type) {
    for (;;) {
        WDFREQUEST request;
        PBTHX_HCI_READ_WRITE_CONTEXT out;
        SIZE_T capacity, required;
        NTSTATUS status;
        WdfWaitLockAcquire(B->Bus.Lock, NULL);
        if (InterlockedCompareExchange(&B->Stopping, 0, 0) || !B->Ready ||
            !CenFifoPeek(&B->Rx[Type], &B->Scratch) ||
            !NT_SUCCESS(WdfIoQueueRetrieveNextRequest(B->Reads[Type], &request))) {
            RtlSecureZeroMemory(&B->Scratch, sizeof(B->Scratch));
            WdfWaitLockRelease(B->Bus.Lock);
            return;
        }
        required = FIELD_OFFSET(BTHX_HCI_READ_WRITE_CONTEXT, Data) + B->Scratch.Length;
        status = WdfRequestRetrieveOutputBuffer(request, required, (PVOID *)&out, &capacity);
        if (NT_SUCCESS(status)) {
            RtlZeroMemory(out, required);
            out->Type = (UCHAR)(Type ? HciPacketAclData : HciPacketEvent);
            out->DataLen = B->Scratch.Length;
            RtlCopyMemory(out->Data, B->Scratch.Bytes, B->Scratch.Length);
            CenFifoPop(&B->Rx[Type]);
            if (!Type) B->Diagnostic.EventsDelivered++;
        }
        RtlSecureZeroMemory(&B->Scratch, sizeof(B->Scratch));
        WdfWaitLockRelease(B->Bus.Lock);
        WdfRequestCompleteWithInformation(request, status, required);
    }
}
/* Several threads pump. Only one completes reads at a time, or two packets
 * taken in order could complete in the opposite order; a caller that finds
 * the service busy leaves its work to the thread that owns it. */
static VOID BtServiceAllReads(BT_DEVICE *B) {
    LONG taken;
    if (InterlockedIncrement(&B->ReadService) != 1) return;
    do {
        taken = InterlockedCompareExchange(&B->ReadService, 0, 0);
        BtServiceReads(B, 0); BtServiceReads(B, 1);
    } while (InterlockedAdd(&B->ReadService, -taken) != 0);
}
static BOOLEAN BtPump(BT_DEVICE *b) {
    ULONG i;
    BOOLEAN ready, active, recover = FALSE;
    if (InterlockedCompareExchange(&b->Stopping, 0, 0)) return FALSE;
    WdfWaitLockAcquire(b->Bus.Lock, NULL);
    if (b->Ready && NT_SUCCESS(BtReceive(b))) {
        for (i = 0; i < 3; ++i) {
            while (CenFifoPeek(&b->Tx[i], &b->Scratch)) {
                NTSTATUS s = BtSend(b, i, b->Scratch.Bytes, b->Scratch.Length);
                if (s == STATUS_DEVICE_BUSY) break;
                if (!NT_SUCCESS(s)) { CenFault(&b->Bus, s); break; }
                CenFifoPop(&b->Tx[i]);
            }
        }
    }
    if (b->Bus.Faulted) {
        b->Ready = FALSE;
        /* The firmware takes one start per load, so only the bus can bring the
         * radio back, by reloading it; Wi-Fi drops for those seconds. Asked for
         * once, and only by a radio that had worked: one that cannot start
         * would take Wi-Fi down for nothing. */
        if (b->Initialized && !b->RecoveryRequested) recover = b->RecoveryRequested = TRUE;
    }
    ready = b->Ready;
    active = ready && CenNow() - b->LastActivity < BT_ACTIVE_MS;
    WdfWaitLockRelease(b->Bus.Lock);
    if (recover) CenRequestRecovery(&b->Bus, CEN_RECOVERY_FAULT, FALSE);
    if (!ready) {
        WdfIoQueuePurge(b->Reads[0], NULL, NULL); WdfIoQueuePurge(b->Reads[1], NULL, NULL);
        return FALSE;
    }
    BtServiceAllReads(b);
    if (active && !InterlockedCompareExchange(&b->Stopping, 0, 0) &&
        InterlockedCompareExchange(&b->DisplayOff, 0, 0) == 0)
        WdfTimerStart(b->FastTimer, WDF_REL_TIMEOUT_IN_MS(1));
    return TRUE;
}
VOID BtWorkItem(WDFWORKITEM WorkItem) {
    BT_DEVICE *b = BtGet(WdfWorkItemGetParentObject(WorkItem));
    (VOID)BtPump(b);
}
VOID BtFastTimer(WDFTIMER Timer) {
    (VOID)BtPump(BtGet(WdfTimerGetParentObject(Timer)));
}
VOID BtTimer(WDFTIMER Timer) {
    BT_DEVICE *b = BtGet(WdfTimerGetParentObject(Timer));
    if (BtPump(b) && !InterlockedCompareExchange(&b->Stopping, 0, 0)) {
        ULONG pollMs = (InterlockedCompareExchange(&b->DisplayOff, 0, 0) != 0)
                           ? BT_DISPLAY_OFF_POLL_MS
                           : 2u;
        WdfTimerStart(Timer, WDF_REL_TIMEOUT_IN_MS(pollMs));
    }
}

/* {6fe69556-704a-47a0-8f24-c28d936fda47} GUID_CONSOLE_DISPLAY_STATE */
static const GUID kBtGuidConsoleDisplayState = {
    0x6fe69556u, 0x704au, 0x47a0u,
    { 0x8fu, 0x24u, 0xc2u, 0x8du, 0x93u, 0x6fu, 0xdau, 0x47u }
};

static NTSTATUS BtDisplayStateCallback(
    _In_ LPCGUID SettingGuid,
    _In_reads_bytes_(ValueLength) PVOID Value,
    _In_ ULONG ValueLength,
    _Inout_opt_ PVOID Context)
{
    BT_DEVICE *b = (BT_DEVICE *)Context;
    LONG off, prev;
    if (b == NULL || SettingGuid == NULL || Value == NULL || ValueLength < sizeof(ULONG))
        return STATUS_SUCCESS;
    if (!RtlEqualMemory(SettingGuid, &kBtGuidConsoleDisplayState, sizeof(GUID)))
        return STATUS_SUCCESS;
    off = (*(const ULONG *)Value == 0u) ? 1 : 0;
    prev = InterlockedExchange(&b->DisplayOff, off);
    if (InterlockedCompareExchange(&b->Stopping, 0, 0) != 0)
        return STATUS_SUCCESS;
    if (off != 0) {
        WdfTimerStop(b->FastTimer, FALSE);
        if (b->Ready && !b->Bus.Faulted)
            WdfTimerStart(b->Timer, WDF_REL_TIMEOUT_IN_MS(BT_DISPLAY_OFF_POLL_MS));
    } else if (prev != 0 && b->Ready && !b->Bus.Faulted) {
        WdfTimerStart(b->Timer, WDF_REL_TIMEOUT_IN_MS(2));
    }
    return STATUS_SUCCESS;
}
/* Stopping is set first, so a callback still running restarts nothing once it
 * has seen it; the second pass catches one that had just passed the check. */
static VOID BtStopPumps(BT_DEVICE *B) {
    ULONG i;
    InterlockedExchange(&B->Stopping, 1);
    for (i = 0; i < 2; ++i) {
        WdfTimerStop(B->Timer, TRUE); WdfTimerStop(B->FastTimer, TRUE);
        if (B->ServiceWork) WdfWorkItemFlush(B->ServiceWork);
    }
}

VOID BtIoctl(WDFQUEUE Queue, WDFREQUEST Request, size_t OutputLength,
             size_t InputLength, ULONG Code) {
    WDFDEVICE child = WdfIoQueueGetDevice(Queue);
    BT_DEVICE *b = BtGet(WdfPdoGetParent(child));
    PVOID input = NULL, output = NULL;
    SIZE_T inputSize = 0, outputSize = 0;
    NTSTATUS status = STATUS_INVALID_DEVICE_REQUEST;
    ULONG_PTR information = 0;
    UNREFERENCED_PARAMETER(OutputLength); UNREFERENCED_PARAMETER(InputLength);
    if (WdfRequestGetRequestorMode(Request) != KernelMode) { WdfRequestComplete(Request, STATUS_ACCESS_DENIED); return; }
    if (InputLength) {
        status = WdfRequestRetrieveInputBuffer(Request, 1, &input, &inputSize);
        if (!NT_SUCCESS(status)) goto complete;
    }
    if (OutputLength) {
        status = WdfRequestRetrieveOutputBuffer(Request, 1, &output, &outputSize);
        if (!NT_SUCCESS(status)) goto complete;
    }
    switch (Code) {
    case IOCTL_BTHX_GET_VERSION:
        if (outputSize < sizeof(BTHX_VERSION)) { status = STATUS_BUFFER_TOO_SMALL; break; }
        ((PBTHX_VERSION)output)->Version = BTHX_DDI_VERSION_1;
        information = sizeof(BTHX_VERSION); status = STATUS_SUCCESS; break;
    case IOCTL_BTHX_SET_VERSION:
        if (inputSize < sizeof(BTHX_VERSION)) { status = STATUS_BUFFER_TOO_SMALL; break; }
        b->Negotiated = ((PBTHX_VERSION)input)->Version == BTHX_DDI_VERSION_1;
        status = b->Negotiated ? STATUS_SUCCESS : STATUS_REVISION_MISMATCH; break;
    case IOCTL_BTHX_QUERY_CAPABILITIES: {
        PBTHX_CAPABILITIES caps = output;
        if (outputSize < sizeof(*caps)) { status = STATUS_BUFFER_TOO_SMALL; break; }
        RtlZeroMemory(caps, sizeof(*caps));
        /* BthMini contract: 4-byte ACL header + 1021 payload, and HCI bypass
         * with 1 SCO channel required by BthMini (otherwise 0xC0000182). */
        caps->MaxAclTransferInSize = 1025;
        caps->ScoSupport = ScoSupportHCIBypass;
        caps->MaxScoChannels = 1;
        information = sizeof(*caps); status = STATUS_SUCCESS; break;
    }
    case IOCTL_BTHX_WRITE_HCI: {
        PBTHX_HCI_READ_WRITE_CONTEXT hci = input;
        ULONG index = 0, length, header = FIELD_OFFSET(BTHX_HCI_READ_WRITE_CONTEXT, Data);
        if (inputSize < header || outputSize < sizeof(ULONG)) { status = STATUS_BUFFER_TOO_SMALL; break; }
        length = hci->DataLen;
        if (length > inputSize - header) { status = STATUS_INVALID_BUFFER_SIZE; break; }
        if (hci->Type == HciPacketCommand) {
            if (!CenBtCommandValid(hci->Data, length)) { status = STATUS_INVALID_PARAMETER; break; }
        } else if (hci->Type != HciPacketAclData || length < 4 ||
            length != 4u + CenGet16(hci->Data + 2) || length > CEN_BT_ACL_FOOTER) {
            status = STATUS_NOT_SUPPORTED; break;
        }
        WdfWaitLockAcquire(b->Bus.Lock, NULL);
        if (!b->Ready || !b->Negotiated || b->Stopping) status = STATUS_DEVICE_NOT_READY;
        else if (hci->Type == HciPacketCommand && CenGet16(hci->Data) == 0x0c03) {
            if (b->Initialized) {
                status = BtResetController(b);
                if (NT_SUCCESS(status)) {
                    if (!CenFifoPush(&b->Rx[0], b->ResetCompletion, sizeof(b->ResetCompletion)))
                        status = CenFault(&b->Bus, STATUS_BUFFER_OVERFLOW);
                } else CenFault(&b->Bus, status);
            } else {
                status = BtInitializeController(b);
                if (NT_SUCCESS(status)) {
                    b->Initialized = TRUE;
                    if (!CenFifoPush(&b->Rx[0], b->ResetCompletion, sizeof(b->ResetCompletion)))
                        status = CenFault(&b->Bus, STATUS_BUFFER_OVERFLOW);
                } else CenFault(&b->Bus, status);
            }
        }
        else if (!b->Initialized) status = STATUS_DEVICE_NOT_READY;
        else {
            status = STATUS_SUCCESS;
            if (hci->Type == HciPacketAclData) {
                UCHAR kind = b->Hci.LinkType[CenGet16(hci->Data) & 0xfff];
                index = kind == 2 ? 2 : 1;
                if (!kind || (kind == 2 && (length > CEN_BT_LE_FOOTER || (CenGet16(hci->Data) & 0x3000) == 0x3000)))
                    status = STATUS_NOT_SUPPORTED;
            }
            if (NT_SUCCESS(status) && !CenFifoPush(&b->Tx[index], hci->Data, length))
                status = STATUS_DEVICE_BUSY;
        }
        WdfWaitLockRelease(b->Bus.Lock);
        if (NT_SUCCESS(status)) {
            *(PULONG)output = length; information = sizeof(ULONG);
            if (b->ServiceWork) WdfWorkItemEnqueue(b->ServiceWork);
        }
        break;
    }
    case IOCTL_BTHX_READ_HCI: {
        ULONG type;
        if (inputSize < sizeof(UCHAR)) { status = STATUS_BUFFER_TOO_SMALL; break; }
        if (*(UCHAR *)input == HciPacketEvent) type = 0;
        else if (*(UCHAR *)input == HciPacketAclData) type = 1;
        else { status = STATUS_NOT_SUPPORTED; break; }
        WdfWaitLockAcquire(b->Bus.Lock, NULL);
        if (!b->Ready || !b->Negotiated || b->Stopping) status = STATUS_DEVICE_NOT_READY;
        else {
            status = WdfRequestForwardToIoQueue(Request, b->Reads[type]);
        }
        WdfWaitLockRelease(b->Bus.Lock);
        if (NT_SUCCESS(status)) {
            if (b->ServiceWork) WdfWorkItemEnqueue(b->ServiceWork);
            return; /* Queue now owns cancellation. */
        }
        break;
    }
    default: status = STATUS_INVALID_DEVICE_REQUEST; break;
    }
complete:
    WdfRequestCompleteWithInformation(Request, status, information);
}

static NTSTATUS BtCreateChild(BT_DEVICE *B) {
    DECLARE_CONST_UNICODE_STRING(id, L"AURORAN1\\HCI");
    DECLARE_CONST_UNICODE_STRING(compatible, L"MS_BTHX_BTHMINI");
    DECLARE_CONST_UNICODE_STRING(instance, L"0");
    PWDFDEVICE_INIT init = WdfPdoInitAllocate(B->Bus.Device);
    WDFDEVICE child = NULL;
    WDF_IO_QUEUE_CONFIG queue;
    WDF_OBJECT_ATTRIBUTES attributes;
    NTSTATUS status; ULONG i;
    if (!init) return STATUS_INSUFFICIENT_RESOURCES;
    WdfDeviceInitSetDeviceType(init, FILE_DEVICE_BUS_EXTENDER);
    status = WdfPdoInitAssignDeviceID(init, &id); if (!NT_SUCCESS(status)) goto fail;
    status = WdfPdoInitAddHardwareID(init, &id); if (!NT_SUCCESS(status)) goto fail;
    status = WdfPdoInitAddCompatibleID(init, &compatible); if (!NT_SUCCESS(status)) goto fail;
    status = WdfPdoInitAssignInstanceID(init, &instance); if (!NT_SUCCESS(status)) goto fail;
    WDF_OBJECT_ATTRIBUTES_INIT(&attributes); attributes.ExecutionLevel = WdfExecutionLevelPassive;
    status = WdfDeviceCreate(&init, &attributes, &child); if (!NT_SUCCESS(status)) goto fail;
    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&queue, WdfIoQueueDispatchSequential);
    queue.PowerManaged = WdfFalse; queue.EvtIoDeviceControl = BtIoctl;
    queue.EvtIoInternalDeviceControl = BtIoctl;
    status = WdfIoQueueCreate(child, &queue, WDF_NO_OBJECT_ATTRIBUTES, &B->IoQueue);
    if (!NT_SUCCESS(status)) goto fail;
    for (i = 0; i < 2; ++i) {
        WDF_IO_QUEUE_CONFIG_INIT(&queue, WdfIoQueueDispatchManual); queue.PowerManaged = WdfFalse;
        status = WdfIoQueueCreate(child, &queue, WDF_NO_OBJECT_ATTRIBUTES, &B->Reads[i]);
        if (!NT_SUCCESS(status)) goto fail;
    }
    status = WdfFdoAddStaticChild(B->Bus.Device, child); if (!NT_SUCCESS(status)) goto fail;
    B->ChildAdded = TRUE; return STATUS_SUCCESS;
fail:
    if (init) WdfDeviceInitFree(init);
    if (child) WdfObjectDelete(child);
    B->IoQueue = NULL; B->Reads[0] = B->Reads[1] = NULL;
    return status;
}

NTSTATUS BtPrepare(WDFDEVICE Device, WDFCMRESLIST Raw, WDFCMRESLIST Translated) {
    DECLARE_CONST_UNICODE_STRING(addressName, L"BluetoothAddress");
    BT_DEVICE *b = BtGet(Device); NTSTATUS status;
    UNREFERENCED_PARAMETER(Raw);
    status = CenReadAddress(Device, &addressName, b->Address);
    if (!NT_SUCCESS(status)) return status; /* Stable identity required for bonds. */
    status = CenPrepare(&b->Bus, Device, Translated, CEN_BETA);
    if (NT_SUCCESS(status) && b->DisplayStateHandle == NULL) {
        if (!NT_SUCCESS(PoRegisterPowerSettingCallback(
                WdfDeviceWdmGetDeviceObject(Device),
                &kBtGuidConsoleDisplayState,
                BtDisplayStateCallback,
                b,
                &b->DisplayStateHandle))) {
            b->DisplayStateHandle = NULL;
        }
    }
    return status;
}
NTSTATUS BtEnter(WDFDEVICE Device, WDF_POWER_DEVICE_STATE Previous) {
    BT_DEVICE *b = BtGet(Device); NTSTATUS status;
    if (b->WarmSuspended && Previous == WdfPowerDeviceD3) {
        BOOLEAN alive;
        b->WarmSuspended = FALSE;
        WdfWaitLockAcquire(b->Bus.Lock, NULL);
        alive = b->Ready && !b->Bus.Faulted && CenHealthy(&b->Bus);
        WdfWaitLockRelease(b->Bus.Lock);
        if (alive) {
            if (b->IoQueue) WdfIoQueueStart(b->IoQueue);
            InterlockedExchange(&b->Stopping, 0);
            WdfTimerStart(b->Timer, WDF_REL_TIMEOUT_IN_MS(
                InterlockedCompareExchange(&b->DisplayOff, 0, 0) != 0 ? BT_DISPLAY_OFF_POLL_MS : 2u));
            return STATUS_SUCCESS;
        }
        CenRequestRecovery(&b->Bus, CEN_RECOVERY_RESUME, FALSE);
        return STATUS_DEVICE_NOT_READY;
    }
    if (b->ChildAdded) {
        /* D0 after D3 (sleep, hibernation): this firmware load cannot start
         * the function again and the bus has clamped the N1, so touch nothing
         * (AppleCentauriCommon/BUS.md S2, S3). The bus restart reloads the
         * firmware and enumerates this radio again; ask for it in case only
         * this radio was powered down (a no-op once the bus has queued it). */
        if (Previous == WdfPowerDeviceD3) CenRequestRecovery(&b->Bus, CEN_RECOVERY_RESUME, FALSE);
        return STATUS_DEVICE_NOT_READY;
    }
    WdfWaitLockAcquire(b->Bus.Lock, NULL);
    status = CenStart(&b->Bus);
    if (NT_SUCCESS(status)) status = BtOpenRings(b);
    b->Ready = NT_SUCCESS(status);
    WdfWaitLockRelease(b->Bus.Lock);
    if (!NT_SUCCESS(status)) return status;
    status = BtCreateChild(b); if (!NT_SUCCESS(status)) return status;
    InterlockedExchange(&b->Stopping, 0);
    WdfTimerStart(b->Timer, WDF_REL_TIMEOUT_IN_MS(
        InterlockedCompareExchange(&b->DisplayOff, 0, 0) != 0 ? BT_DISPLAY_OFF_POLL_MS : 2u));
    return STATUS_SUCCESS;
}
NTSTATUS BtExit(WDFDEVICE Device, WDF_POWER_DEVICE_STATE Target) {
    BT_DEVICE *b = BtGet(Device); ULONG i; NTSTATUS status;
    BtStopPumps(b);
    if (b->IoQueue) WdfIoQueueStopSynchronously(b->IoQueue);
    if (Target == WdfPowerDeviceD3 &&
        WdfDeviceGetSystemPowerAction(Device) != PowerActionHibernate &&
        WdfDeviceGetSystemPowerAction(Device) != PowerActionShutdownOff &&
        b->Ready && !b->Bus.Faulted) {
        /* Warm S0ix: timers/queue paused cleanly while N1 stays live. */
        b->WarmSuspended = TRUE;
        return STATUS_SUCCESS;
    }
    b->WarmSuspended = FALSE;
    WdfWaitLockAcquire(b->Bus.Lock, NULL); b->Ready = FALSE; b->Negotiated = FALSE;
    status = CenStop(&b->Bus); WdfWaitLockRelease(b->Bus.Lock);
    for (i = 0; i < 2; ++i) { if (b->Reads[i]) WdfIoQueuePurgeSynchronously(b->Reads[i]); CenFifoClear(&b->Rx[i]); }
    for (i = 0; i < 3; ++i) CenFifoClear(&b->Tx[i]);
    return status;
}
NTSTATUS BtRelease(WDFDEVICE Device, WDFCMRESLIST Resources) {
    BT_DEVICE *b = BtGet(Device);
    ULONG i;
    UNREFERENCED_PARAMETER(Resources);
    if (b->DisplayStateHandle != NULL) {
        PoUnregisterPowerSettingCallback(b->DisplayStateHandle);
        b->DisplayStateHandle = NULL;
    }
    BtStopPumps(b);
    if (b->IoQueue) WdfIoQueuePurgeSynchronously(b->IoQueue);
    for (i = 0; i < 2; ++i)
        if (b->Reads[i]) WdfIoQueuePurgeSynchronously(b->Reads[i]);
    return CenRelease(&b->Bus);
}
VOID BtDiagnosticIoctl(WDFQUEUE Queue, WDFREQUEST Request, size_t Out, size_t In, ULONG Code) {
    BT_DEVICE *b = BtGet(WdfIoQueueGetDevice(Queue));
    CEN_BT_DIAGNOSTIC *out;
    NTSTATUS status = STATUS_INVALID_DEVICE_REQUEST;
    UNREFERENCED_PARAMETER(Out); UNREFERENCED_PARAMETER(In);
    if (Code == IOCTL_CEN_BT_DIAGNOSTIC) {
        status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*out), (PVOID *)&out, NULL);
        if (NT_SUCCESS(status)) {
            if (!b->Bus.Lock) status = STATUS_DEVICE_NOT_READY;
            else {
                WdfWaitLockAcquire(b->Bus.Lock, NULL);
                *out = b->Diagnostic;
                out->Size = sizeof(*out); out->Version = 1; out->Ready = b->Ready;
                out->Faulted = b->Bus.Faulted; out->LastStatus = (ULONG)b->Bus.LastError;
                out->ExtendedLinks = b->Hci.ExtendedLinks; out->ExtendedSyncs = b->Hci.ExtendedSyncs;
                out->BufferClamps = b->Hci.BufferClamps;
                out->AcceptListScans = b->Hci.AcceptListScans;
                out->AcceptListConnects = b->Hci.AcceptListConnects;
                out->RecoveryRequested = b->RecoveryRequested;
                WdfWaitLockRelease(b->Bus.Lock);
            }
        }
    }
    WdfRequestCompleteWithInformation(Request, status, NT_SUCCESS(status) ? sizeof(*out) : 0);
}
NTSTATUS BtAdd(WDFDRIVER Driver, PWDFDEVICE_INIT Init) {
    WDFDEVICE device; WDF_OBJECT_ATTRIBUTES attributes;
    WDF_PNPPOWER_EVENT_CALLBACKS callbacks; WDF_TIMER_CONFIG timer;
    WDF_WORKITEM_CONFIG work; WDF_IO_QUEUE_CONFIG diagnosticQueue;
    BT_DEVICE *b; ULONG i; NTSTATUS status;
    DECLARE_CONST_UNICODE_STRING(name, L"\\Device\\AppleCentauriBluetooth");
    DECLARE_CONST_UNICODE_STRING(link, L"\\DosDevices\\AppleCentauriBluetooth");
    DECLARE_CONST_UNICODE_STRING(sddl, L"D:P(A;;GA;;;SY)(A;;GA;;;BA)");
    UNREFERENCED_PARAMETER(Driver);
    status = WdfDeviceInitAssignName(Init, &name); if (!NT_SUCCESS(status)) return status;
    status = WdfDeviceInitAssignSDDLString(Init, &sddl); if (!NT_SUCCESS(status)) return status;
    WdfDeviceInitSetCharacteristics(Init, FILE_DEVICE_SECURE_OPEN, TRUE);
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&callbacks);
    callbacks.EvtDevicePrepareHardware = BtPrepare; callbacks.EvtDeviceReleaseHardware = BtRelease;
    callbacks.EvtDeviceD0Entry = BtEnter; callbacks.EvtDeviceD0Exit = BtExit;
    WdfDeviceInitSetPnpPowerEventCallbacks(Init, &callbacks);
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes, BT_DEVICE);
    attributes.ExecutionLevel = WdfExecutionLevelPassive;
    status = WdfDeviceCreate(&Init, &attributes, &device); if (!NT_SUCCESS(status)) return status;
    b = BtGet(device); b->Stopping = 1;
    for (i = 0; i < 3; ++i) CenFifoInitialize(&b->Tx[i]);
    for (i = 0; i < 2; ++i) {
        CenFifoInitialize(&b->Rx[i]);
    }
    WDF_TIMER_CONFIG_INIT(&timer, BtTimer); timer.AutomaticSerialization = FALSE;
    WDF_OBJECT_ATTRIBUTES_INIT(&attributes); attributes.ParentObject = device;
    attributes.ExecutionLevel = WdfExecutionLevelPassive;
    status = WdfTimerCreate(&timer, &attributes, &b->Timer);
    if (!NT_SUCCESS(status)) return status;
    WDF_TIMER_CONFIG_INIT(&timer, BtFastTimer); timer.AutomaticSerialization = FALSE;
    timer.UseHighResolutionTimer = TRUE;
    status = WdfTimerCreate(&timer, &attributes, &b->FastTimer);
    if (!NT_SUCCESS(status)) return status;
    WDF_WORKITEM_CONFIG_INIT(&work, BtWorkItem); work.AutomaticSerialization = FALSE;
    WDF_OBJECT_ATTRIBUTES_INIT(&attributes); attributes.ParentObject = device;
    status = WdfWorkItemCreate(&work, &attributes, &b->ServiceWork);
    if (!NT_SUCCESS(status)) return status;
    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&diagnosticQueue, WdfIoQueueDispatchSequential);
    diagnosticQueue.PowerManaged = WdfTrue; diagnosticQueue.EvtIoDeviceControl = BtDiagnosticIoctl;
    status = WdfIoQueueCreate(device, &diagnosticQueue, WDF_NO_OBJECT_ATTRIBUTES, WDF_NO_HANDLE);
    if (!NT_SUCCESS(status)) return status;
    return WdfDeviceCreateSymbolicLink(device, &link);
}
NTSTATUS DriverEntry(PDRIVER_OBJECT Driver, PUNICODE_STRING Registry) {
    WDF_DRIVER_CONFIG config; WDF_DRIVER_CONFIG_INIT(&config, BtAdd);
    return WdfDriverCreate(Driver, Registry, WDF_NO_OBJECT_ATTRIBUTES, &config, WDF_NO_HANDLE);
}
