/* SPDX-License-Identifier: MIT */
/*
 * bcm4388bt.sys: Bluetooth for the M4 Macs (tested on the MacBook Air J715, module "kos"): the BCM4388 module's
 * Bluetooth function (PCIe function 1), as a Bluetooth Extensible Transport (BthX) for Windows' inbox stack. Its
 * firmware files have neutral names (bt-usi/bt-amkor .bin/.ptb); copy-firmware.sh copies the Mac's own module's.
 *
 * Device: ACPI\NTAS438B (Mu DSDT BTH0). Resources: aura's info page (where the function's BARs,
 * config space and DMA window are; the ADT's calibration blob and Bluetooth address), the DMA
 * window (the device sees it at the info page's dma_iova), and an edge interrupt (the function's
 * MSI). aura only powers the module, brings the link up and routes MSI and DMA (hv_wlan.c).
 *
 * This driver: boots the Bluetooth firmware over DMA, runs the RTI handshake, creates the
 * transfer/completion rings, sends the calibration, PTB and the Bluetooth address, then enumerates
 * one child with compatible ID MS_BTHX_BTHMINI so the inbox BthMini.sys binds to it and talks HCI
 * through IOCTL_BTHX_*.
 *
 * Protocol facts: Linux hci_bcm4377.c (GPL-2.0-only OR MIT, The Asahi Linux Contributors), MIT option.
 */
#include <ntddk.h>
#include <wdf.h>
#include <bthxddi.h>
#include <ntstrsafe.h>
#include "../common/hv_wlan_info.h"
#include "bcm4388bt.h"

#define TAG 'tB88'
/* Device-visible ordering: the rings live in Normal non-cacheable memory, the doorbells in Device
 * memory; a full DSB orders both (Linux uses dma_wmb()/writel()'s barrier for the same). */
#define DMA_BARRIER() __asm__ __volatile__("dsb sy" ::: "memory")
#define LOGSZ 4096

typedef struct _XRING {
    UCHAR Id, Doorbell, Comp;
    BOOLEAN Virtual, Sync, D2hBuffers;
    USHORT N;
    ULONG Payload, Mapped;
    UCHAR Gen;
    PUCHAR Ring;
    ULONG RingIova;
    PUCHAR Pl;
    ULONG PlIova;
    ULONG Busy[BT_MAX_RING_SIZE / 32];
    ULONG Next;
} XRING;

typedef struct _CRING {
    UCHAR Id;
    USHORT N, Delay;
    ULONG Payload;
    PUCHAR Ring;
    ULONG RingIova;
} CRING;

#define RXQ 64
typedef struct _RXPKT {
    UCHAR Type;
    USHORT Len;
    UCHAR Data[BT_MAX_ACL_PAYLOAD];
} RXPKT;

typedef struct _FDO_CONTEXT {
    WDFDEVICE Device;
    WDFDEVICE Child;
    WDFINTERRUPT Interrupt;
    WDFSPINLOCK TxLock;
    WDFSPINLOCK RxLock;
    WDFQUEUE ReadQueue[2];   /* on the child: [0] event reads, [1] ACL reads (READ_HCI's input names the type) */
    HV_WLAN_INFO *Info;
    PUCHAR InfoVa;
    SIZE_T InfoLen;
    PUCHAR Bar0, Bar2, Cfg;
    SIZE_T Bar0Len, Bar2Len;
    PUCHAR Dma;
    SIZE_T DmaLen;
    ULONG DmaIova;
    ULONG DmaNext;
    BT_CONTEXT *Ctx;
    ULONG CtxIova;
    volatile BT_RING_STATE *Rs;
    ULONG RsIova;
    ULONG PiIova;
    XRING X[XR_COUNT];
    CRING C[CR_COUNT];
    BOOLEAN Running;
    BOOLEAN RingsUp;
    CHAR Vendor[16], Stepping[16];
    RXPKT *Rx[2];            /* RXQ packets each: [0] events, [1] ACL data */
    ULONG RxHead[2], RxTail[2];
    LONG IoLogged;
    LONG RxDrops, TxBusy, Events, Acks;
    LONG Isrs, PollHits, HciOut;  /* interrupts taken; ring entries the fallback timer found; HCI writes */
    BOOLEAN InitDead;
    WDFTIMER Poll;                /* 10 ms fallback: does the DPC's work if MSIs do not arrive */
    WDFTIMER ChildTimer;          /* one-shot, PASSIVE: creates the child for Windows' Bluetooth stack */
    BOOLEAN ChildAdded;
    WDFSPINLOCK SvcLock;
    volatile LONG Delivering;     /* RxDeliver running (one CPU at a time) */
    volatile LONG DeliverAgain;   /* a packet or READ_HCI came in meanwhile: look again before stopping */
    LONG RingErrs;                /* completion ring indexes out of range (device wrote garbage) */
    KSPIN_LOCK LogLock;           /* BtLog runs on several CPUs at once (DPCs, PASSIVE) */
    CHAR Log[LOGSZ];
    ULONG LogLen;
} FDO_CONTEXT, *PFDO_CONTEXT;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(FDO_CONTEXT, FdoCtx)

typedef struct _PDO_CONTEXT {
    PFDO_CONTEXT Fdo;
} PDO_CONTEXT, *PPDO_CONTEXT;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(PDO_CONTEXT, PdoCtx)

DRIVER_INITIALIZE DriverEntry;
static EVT_WDF_DRIVER_DEVICE_ADD BtDeviceAdd;
static EVT_WDF_DEVICE_PREPARE_HARDWARE BtPrepareHardware;
static EVT_WDF_DEVICE_RELEASE_HARDWARE BtReleaseHardware;
static EVT_WDF_DEVICE_D0_ENTRY BtD0Entry;
static EVT_WDF_DEVICE_D0_EXIT BtD0Exit;
static EVT_WDF_INTERRUPT_ISR BtIsr;
static EVT_WDF_INTERRUPT_DPC BtDpc;
static EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL BtIoctl;
static EVT_WDF_IO_QUEUE_IO_INTERNAL_DEVICE_CONTROL BtInternalIoctl;

/* ---------------------------------------------------------------- logging */

static VOID BtLog(PFDO_CONTEXT f, PCSTR fmt, ...)
{
    va_list ap;
    CHAR line[256];
    va_start(ap, fmt);
    NTSTATUS st = RtlStringCbVPrintfA(line, sizeof(line), fmt, ap);
    va_end(ap);
    if (!NT_SUCCESS(st) && st != STATUS_BUFFER_OVERFLOW)
        return;
    DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL, "bcm4388bt: %s\n", line);
    size_t n = strlen(line);
    if (!f)
        return;
    KIRQL old;
    KeAcquireSpinLock(&f->LogLock, &old);
    if (f->LogLen + n + 3 < LOGSZ) {
        RtlCopyMemory(f->Log + f->LogLen, line, n);
        f->LogLen += (ULONG)n;
        f->Log[f->LogLen++] = '\r';
        f->Log[f->LogLen++] = '\n';
        f->Log[f->LogLen] = 0;
    }
    KeReleaseSpinLock(&f->LogLock, old);
}

/* The log as REG_SZ BtLog under the service key (PASSIVE_LEVEL): `reg query HKLM\SYSTEM\
 * CurrentControlSet\Services\bcm4388bt /v BtLog` reads it from an autorun. */
static VOID BtLogFlush(PFDO_CONTEXT f)
{
    if (KeGetCurrentIrql() != PASSIVE_LEVEL)
        return;
    WCHAR *w = ExAllocatePool2(POOL_FLAG_NON_PAGED, (LOGSZ + 1) * sizeof(WCHAR), TAG);
    if (!w)
        return;
    KIRQL old;
    KeAcquireSpinLock(&f->LogLock, &old);
    ULONG len = f->LogLen < LOGSZ ? f->LogLen : LOGSZ - 1;
    for (ULONG i = 0; i < len; i++)
        w[i] = (UCHAR)f->Log[i];
    KeReleaseSpinLock(&f->LogLock, old);
    w[len] = 0;
    RtlWriteRegistryValue(RTL_REGISTRY_SERVICES, L"bcm4388bt", L"BtLog", REG_SZ, w, (len + 1) * sizeof(WCHAR));
    ULONG stats[4] = {(ULONG)f->Events, (ULONG)f->Acks, (ULONG)f->RxDrops, (ULONG)f->TxBusy};
    RtlWriteRegistryValue(RTL_REGISTRY_SERVICES, L"bcm4388bt", L"BtStats", REG_BINARY, stats, sizeof(stats));
    ExFreePoolWithTag(w, TAG);
}

/* ---------------------------------------------------------------- MMIO helpers */

static __forceinline ULONG R0(PFDO_CONTEXT f, ULONG off) { return READ_REGISTER_ULONG((PULONG)(f->Bar0 + off)); }
static __forceinline VOID W0(PFDO_CONTEXT f, ULONG off, ULONG v) { WRITE_REGISTER_ULONG((PULONG)(f->Bar0 + off), v); }
static __forceinline ULONG R2(PFDO_CONTEXT f, ULONG off)
{
    return READ_REGISTER_ULONG((PULONG)(f->Bar2 + BT4388_BAR2_OFFSET + off));
}
static __forceinline VOID W2(PFDO_CONTEXT f, ULONG off, ULONG v)
{
    WRITE_REGISTER_ULONG((PULONG)(f->Bar2 + BT4388_BAR2_OFFSET + off), v);
}
static __forceinline ULONG CfgR(PFDO_CONTEXT f, ULONG off) { return READ_REGISTER_ULONG((PULONG)(f->Cfg + off)); }
static __forceinline VOID CfgW(PFDO_CONTEXT f, ULONG off, ULONG v) { WRITE_REGISTER_ULONG((PULONG)(f->Cfg + off), v); }

static VOID BtSleep(ULONG ms)
{
    LARGE_INTEGER t;
    t.QuadPart = -(LONGLONG)ms * 10000;
    KeDelayExecutionThread(KernelMode, FALSE, &t);
}

/* A deadline ms from now, in KeQueryInterruptTime units (100 ns). */
static ULONG64 Deadline(ULONG ms)
{
    return KeQueryInterruptTime() + (ULONG64)ms * 10000;
}

static BOOLEAN Expired(ULONG64 deadline)
{
    return KeQueryInterruptTime() >= deadline;
}

static VOID Doorbell(PFDO_CONTEXT f, UCHAR db, USHORT val)
{
    DMA_BARRIER();
    W0(f, BT_BAR0_DOORBELL, ((ULONG)val << 16) | ((ULONG)db << 8) | 0x20);
}

/* ---------------------------------------------------------------- DMA window */

static PUCHAR DmaAlloc(PFDO_CONTEXT f, ULONG size, ULONG align, ULONG *iova)
{
    ULONG off = (f->DmaNext + align - 1) & ~(align - 1);
    if ((SIZE_T)off + size > f->DmaLen)
        return NULL;
    f->DmaNext = off + size;
    *iova = f->DmaIova + off;
    return f->Dma + off;
}

#define FW_SLOT (1u << 20) /* the firmware image goes at the start of the window */

static NTSTATUS SetupMemory(PFDO_CONTEXT f)
{
    f->DmaNext = FW_SLOT;
    f->Ctx = (BT_CONTEXT *)DmaAlloc(f, sizeof(BT_CONTEXT), 0x100, &f->CtxIova);
    f->Rs = (volatile BT_RING_STATE *)DmaAlloc(f, sizeof(BT_RING_STATE), 0x100, &f->RsIova);
    PUCHAR pi = DmaAlloc(f, 0x20, 0x100, &f->PiIova);
    if (!f->Ctx || !f->Rs || !pi)
        return STATUS_INSUFFICIENT_RESOURCES;

    static const struct { UCHAR id, db, comp; BOOLEAN virt, sync, d2h; ULONG payload, mapped; } xs[XR_COUNT] = {
        {XR_CONTROL, DB_CONTROL, CR_CONTROL_ACK, FALSE, FALSE, FALSE, BT_CONTROL_MSG_SIZE, 0},
        {XR_HCI_H2D, DB_HCI_H2D, CR_HCI_ACL_ACK, FALSE, FALSE, FALSE, BT_MAX_EVENT_PAYLOAD, 0},
        {XR_HCI_D2H, DB_HCI_D2H, CR_HCI_ACL_EVENT, TRUE, FALSE, FALSE, 0, 0},
        {XR_SCO_H2D, DB_SCO, CR_SCO_ACK, FALSE, TRUE, FALSE, BT_MAX_SCO_PAYLOAD, 0},
        {XR_SCO_D2H, DB_SCO, CR_SCO_EVENT, TRUE, TRUE, FALSE, 0, 0},
        {XR_ACL_H2D, DB_ACL_H2D, CR_HCI_ACL_ACK, FALSE, FALSE, FALSE, 0, BT_MAX_ACL_PAYLOAD},
        {XR_ACL_D2H, DB_ACL_D2H, CR_HCI_ACL_EVENT, FALSE, FALSE, TRUE, 0, BT_MAX_ACL_PAYLOAD},
    };
    for (int i = 0; i < XR_COUNT; i++) {
        XRING *r = &f->X[i];
        RtlZeroMemory(r, sizeof(*r));
        r->Id = xs[i].id;
        r->Doorbell = xs[i].db;
        r->Comp = xs[i].comp;
        r->Virtual = xs[i].virt;
        r->Sync = xs[i].sync;
        r->D2hBuffers = xs[i].d2h;
        r->N = BT_RING_N_ENTRIES;
        r->Payload = (xs[i].payload + 3) & ~3u;
        r->Mapped = (xs[i].mapped + 3) & ~3u;
        if (!r->Virtual) {
            r->Ring = DmaAlloc(f, r->N * (16 + r->Payload), 0x100, &r->RingIova);
            if (!r->Ring)
                return STATUS_INSUFFICIENT_RESOURCES;
        }
        if (r->Mapped) {
            r->Pl = DmaAlloc(f, r->N * r->Mapped, 0x100, &r->PlIova);
            if (!r->Pl)
                return STATUS_INSUFFICIENT_RESOURCES;
        }
    }
    static const struct { UCHAR id; USHORT n, delay; ULONG payload; } cs[CR_COUNT] = {
        {CR_CONTROL_ACK, 32, 0, 0},
        {CR_HCI_ACL_ACK, 2 * BT_RING_N_ENTRIES, 1000, 0},
        {CR_HCI_ACL_EVENT, 2 * BT_RING_N_ENTRIES, 1000, BT_MAX_EVENT_PAYLOAD},
        {CR_SCO_ACK, BT_RING_N_ENTRIES, 0, 0},
        {CR_SCO_EVENT, BT_RING_N_ENTRIES, 0, BT_MAX_SCO_PAYLOAD},
    };
    for (int i = 0; i < CR_COUNT; i++) {
        CRING *c = &f->C[i];
        c->Id = cs[i].id;
        c->N = cs[i].n;
        c->Delay = cs[i].delay;
        c->Payload = (cs[i].payload + 3) & ~3u;
        c->Ring = DmaAlloc(f, c->N * (16 + c->Payload), 0x100, &c->RingIova);
        if (!c->Ring)
            return STATUS_INSUFFICIENT_RESOURCES;
    }
    BtLog(f, "DMA layout: context %#x, ring state %#x, used %u KiB of %u KiB", f->CtxIova, f->RsIova,
          f->DmaNext >> 10, (ULONG)(f->DmaLen >> 10));
    return STATUS_SUCCESS;
}

/* ---------------------------------------------------------------- firmware files */

static NTSTATUS BtReadFile(PFDO_CONTEXT f, PCWSTR name, PUCHAR *data, ULONG *len)
{
    UNICODE_STRING us;
    OBJECT_ATTRIBUTES oa;
    IO_STATUS_BLOCK iosb;
    HANDLE dir = NULL, h = NULL;
    NTSTATUS st;
    WCHAR path[260];

    *data = NULL;
    *len = 0;
    /* next to the driver image in the driver store, else System32\drivers\bcm4388 */
    st = IoGetDriverDirectory(WdfDriverWdmGetDriverObject(WdfGetDriver()), DriverDirectoryImage, 0, &dir);
    if (NT_SUCCESS(st)) {
        RtlInitUnicodeString(&us, name);
        InitializeObjectAttributes(&oa, &us, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, dir, NULL);
        st = ZwCreateFile(&h, GENERIC_READ | SYNCHRONIZE, &oa, &iosb, NULL, FILE_ATTRIBUTE_NORMAL, FILE_SHARE_READ,
                          FILE_OPEN, FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE, NULL, 0);
        ZwClose(dir);
    }
    if (!NT_SUCCESS(st)) {
        RtlStringCbPrintfW(path, sizeof(path), L"\\SystemRoot\\System32\\drivers\\bcm4388\\%ws", name);
        RtlInitUnicodeString(&us, path);
        InitializeObjectAttributes(&oa, &us, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, NULL, NULL);
        st = ZwCreateFile(&h, GENERIC_READ | SYNCHRONIZE, &oa, &iosb, NULL, FILE_ATTRIBUTE_NORMAL, FILE_SHARE_READ,
                          FILE_OPEN, FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE, NULL, 0);
    }
    if (!NT_SUCCESS(st)) {
        BtLog(f, "cannot open %ws: %#x", name, st);
        return st;
    }
    FILE_STANDARD_INFORMATION fsi;
    st = ZwQueryInformationFile(h, &iosb, &fsi, sizeof(fsi), FileStandardInformation);
    if (NT_SUCCESS(st) && (fsi.EndOfFile.QuadPart <= 0 || fsi.EndOfFile.QuadPart > (8 << 20)))
        st = STATUS_INVALID_IMAGE_FORMAT;
    if (NT_SUCCESS(st)) {
        *len = (ULONG)fsi.EndOfFile.QuadPart;
        *data = ExAllocatePool2(POOL_FLAG_PAGED, *len, TAG);
        st = *data ? ZwReadFile(h, NULL, NULL, NULL, &iosb, *data, *len, NULL, NULL) : STATUS_INSUFFICIENT_RESOURCES;
        if (NT_SUCCESS(st) && iosb.Information != *len)
            st = STATUS_END_OF_FILE;
    }
    ZwClose(h);
    if (!NT_SUCCESS(st)) {
        if (*data)
            ExFreePoolWithTag(*data, TAG);
        *data = NULL;
        BtLog(f, "cannot read %ws: %#x", name, st);
    }
    return st;
}

/* ---------------------------------------------------------------- OTP */

static VOID OtpParam(PCSTR s, ULONG n, CHAR tag, PCHAR out, ULONG outsz)
{
    /* "tag=value tag=value ..." */
    for (ULONG i = 0; i + 2 < n; i++) {
        if ((i == 0 || s[i - 1] == ' ') && s[i] == tag && s[i + 1] == '=') {
            ULONG j = 0;
            for (i += 2; i < n && s[i] && s[i] != ' ' && j + 1 < outsz; i++)
                out[j++] = (s[i] >= 'A' && s[i] <= 'Z') ? s[i] + 32 : s[i];
            out[j] = 0;
            return;
        }
    }
}

static NTSTATUS ParseOtp(PFDO_CONTEXT f)
{
    UCHAR otp[BT_OTP_SIZE];
    for (ULONG i = 0; i < BT_OTP_SIZE; i++)
        otp[i] = READ_REGISTER_UCHAR(f->Bar0 + BT4388_OTP_OFFSET + i);
    for (ULONG i = 0; i + 2 <= BT_OTP_SIZE;) {
        UCHAR type = otp[i], len = otp[i + 1];
        if (!type || i + 2 + len > BT_OTP_SIZE)
            break;
        if (type == BT_OTP_SYS_VENDOR && len >= 6 && *(ULONG UNALIGNED *)&otp[i + 2] == BT_OTP_VENDOR_HDR) {
            PCSTR chip = (PCSTR)&otp[i + 6];
            ULONG rest = len - 4, clen = 0;
            while (clen < rest && chip[clen])
                clen++;
            PCSTR board = chip + clen + 1;
            ULONG blen = clen + 1 < rest ? rest - clen - 1 : 0;
            OtpParam(chip, clen, 's', f->Stepping, sizeof(f->Stepping));
            OtpParam(board, blen, 'V', f->Vendor, sizeof(f->Vendor));
        }
        i += 2 + len;
    }
    BtLog(f, "OTP: stepping '%s' vendor '%s'", f->Stepping, f->Vendor);
    return f->Vendor[0] ? STATUS_SUCCESS : STATUS_DEVICE_CONFIGURATION_ERROR;
}

/* ---------------------------------------------------------------- transfer rings */

static LONG MsgIdAlloc(XRING *r)
{
    for (ULONG k = 0; k < r->N; k++) {
        ULONG id = (r->Next + k) % r->N;
        if (!(r->Busy[id / 32] & (1u << (id % 32)))) {
            r->Busy[id / 32] |= 1u << (id % 32);
            r->Next = id + 1;
            return (LONG)id;
        }
    }
    return -1;
}

static VOID MsgIdFree(XRING *r, USHORT raw)
{
    UCHAR gen = raw >> 8;
    USHORT id = raw & 0xff;
    if (gen != r->Gen || id >= r->N)
        return;
    r->Busy[id / 32] &= ~(1u << (id % 32));
}

/* Caller holds TxLock (or runs before interrupts are on). */
static NTSTATUS Enqueue(PFDO_CONTEXT f, XRING *r, const VOID *data, ULONG len, USHORT *rawOut)
{
    if (r->Virtual || (len > r->Payload && len > r->Mapped))
        return STATUS_INVALID_PARAMETER;
    USHORT head = f->Rs->xfer_ring_head[r->Id], tail = f->Rs->xfer_ring_tail[r->Id];
    USHORT nh = (USHORT)((head + 1) % r->N);
    if (nh == tail)
        return STATUS_DEVICE_BUSY;
    LONG id = MsgIdAlloc(r);
    if (id < 0)
        return STATUS_DEVICE_BUSY;
    USHORT raw = (USHORT)(((ULONG)r->Gen << 8) | (ULONG)id);
    PUCHAR e = r->Ring + (ULONG)head * (16 + r->Payload);
    BT_XFER_ENTRY ent;
    RtlZeroMemory(&ent, sizeof(ent));
    ent.id = raw;
    ent.len = (USHORT)len;
    if (len <= r->Payload) {
        ent.flags = BT_XFER_FLAG_PAYLOAD_IN_FOOTER;
        RtlCopyMemory(e + 16, data, len);
    } else {
        ent.flags = BT_XFER_FLAG_PAYLOAD_MAPPED;
        ent.payload = r->PlIova + (ULONG)id * r->Mapped;
        RtlCopyMemory(r->Pl + (ULONG)id * r->Mapped, data, len);
    }
    RtlCopyMemory(e, &ent, sizeof(ent));
    W0(f, BT_BAR0_SLEEP_CONTROL, BT_SLEEP_AWAKE);
    DMA_BARRIER();
    f->Rs->xfer_ring_head[r->Id] = nh;
    if (!r->Sync)
        Doorbell(f, r->Doorbell, nh);
    if (rawOut)
        *rawOut = raw;
    return STATUS_SUCCESS;
}

/* ---------------------------------------------------------------- completion rings */

typedef VOID (*COMP_FN)(PFDO_CONTEXT f, CRING *c, BT_COMP_ENTRY *e, PUCHAR inplace, PVOID ctx);

/* Hand every new entry of ring c to fn; returns how many there were. */
static ULONG PollComp(PFDO_CONTEXT f, CRING *c, COMP_FN fn, PVOID ctx)
{
    ULONG n = 0;
    USHORT tail = f->Rs->completion_ring_tail[c->Id];
    while (n < c->N) { /* bounded: a device that keeps producing must not hold a DPC */
        USHORT head = f->Rs->completion_ring_head[c->Id];
        if (tail == head)
            break;
        if (head >= c->N || tail >= c->N) {
            /* garbage from the device (a reset under us): stop rather than spin on an index that never matches */
            if (InterlockedIncrement(&f->RingErrs) <= 4)
                BtLog(f, "completion ring %u: head %u tail %u out of range (%u entries); not serviced", c->Id, head,
                      tail, c->N);
            break;
        }
        DMA_BARRIER();
        PUCHAR p = c->Ring + (ULONG)tail * (16 + c->Payload);
        BT_COMP_ENTRY e;
        RtlCopyMemory(&e, p, sizeof(e));
        fn(f, c, &e, p + 16, ctx);
        tail = (USHORT)((tail + 1) % c->N);
        f->Rs->completion_ring_tail[c->Id] = tail;
        n++;
    }
    return n;
}

static VOID OnAck(PFDO_CONTEXT f, CRING *c, BT_COMP_ENTRY *e, PUCHAR inplace, PVOID ctx)
{
    UNREFERENCED_PARAMETER(c);
    UNREFERENCED_PARAMETER(inplace);
    if (e->ring_id < XR_COUNT)
        MsgIdFree(&f->X[e->ring_id], e->msg_id);
    if (ctx && *(USHORT *)ctx == e->msg_id)
        *(USHORT *)ctx = 0xffff; /* the awaited one */
    InterlockedIncrement(&f->Acks);
}

/* ---------------------------------------------------------------- RX delivery */

static __forceinline ULONG RxIdx(ULONG type)
{
    return type == HciPacketAclData ? 1 : 0;
}

/* Copy a kept packet into a READ_HCI request's output (BthMini's buffer: kernel memory, METHOD_NEITHER). */
static NTSTATUS FillRead(WDFREQUEST req, RXPKT *pk, ULONG_PTR *info)
{
    PIRP irp = WdfRequestWdmGetIrp(req);
    PIO_STACK_LOCATION sl = IoGetCurrentIrpStackLocation(irp);
    ULONG outLen = sl->Parameters.DeviceIoControl.OutputBufferLength;
    PBTHX_HCI_READ_WRITE_CONTEXT out = (PBTHX_HCI_READ_WRITE_CONTEXT)irp->UserBuffer;
    ULONG need = FIELD_OFFSET(BTHX_HCI_READ_WRITE_CONTEXT, Data) + pk->Len;
    if (!out || outLen < need)
        return STATUS_BUFFER_TOO_SMALL; /* the packet is lost with it, as a short buffer would lose it anyway */
    out->DataLen = pk->Len;
    out->Type = pk->Type;
    RtlCopyMemory(out->Data, pk->Data, pk->Len);
    *info = need;
    return STATUS_SUCCESS;
}

/* One kept packet of kind k to one waiting READ_HCI; the request is completed with NO lock held. */
static BOOLEAN RxDeliverOne(PFDO_CONTEXT f, ULONG k)
{
    WDFREQUEST req;
    ULONG_PTR info = 0;
    WdfSpinLockAcquire(f->RxLock);
    if (f->RxTail[k] == f->RxHead[k] || !f->ReadQueue[k] ||
        !NT_SUCCESS(WdfIoQueueRetrieveNextRequest(f->ReadQueue[k], &req))) {
        WdfSpinLockRelease(f->RxLock);
        return FALSE;
    }
    NTSTATUS st = FillRead(req, &f->Rx[k][f->RxTail[k]], &info);
    f->RxTail[k] = (f->RxTail[k] + 1) % RXQ;
    WdfSpinLockRelease(f->RxLock);
    WdfRequestCompleteWithInformation(req, st, info);
    return TRUE;
}

/*
 * Hand kept packets to waiting READ_HCI requests, oldest first. BthMini sends its next READ_HCI from the
 * completion, and that call comes straight back into BtIo on this CPU: completing under RxLock made it spin on
 * its own lock (session 106l, 2026-12-06: DPC_WATCHDOG_VIOLATION 0x133 ~20 s after BthMini started). One CPU
 * delivers at a time, so packets reach BthMini in order; a READ_HCI or packet that arrives meanwhile only sets
 * DeliverAgain, and the delivering loop takes it. Bounded per call: the 10 ms timer does the rest.
 */
static VOID RxDeliver(PFDO_CONTEXT f)
{
    if (InterlockedCompareExchange(&f->Delivering, 1, 0) != 0) {
        InterlockedExchange(&f->DeliverAgain, 1);
        return;
    }
    KIRQL irql;
    KeRaiseIrql(DISPATCH_LEVEL, &irql); /* the one deliverer must not be preempted while others only flag it */
    ULONG moved = 0;
    for (int round = 0; round < 8 && moved < 2 * RXQ; round++) {
        InterlockedExchange(&f->DeliverAgain, 0);
        ULONG before = moved;
        for (ULONG k = 0; k < 2; k++)
            while (moved < 2 * RXQ && RxDeliverOne(f, k))
                moved++;
        if (moved == before && !InterlockedCompareExchange(&f->DeliverAgain, 0, 0))
            break;
    }
    InterlockedExchange(&f->Delivering, 0);
    KeLowerIrql(irql);
}

/* DISPATCH_LEVEL (DPC): keep the packet; RxDeliver hands it to a READ_HCI once no lock is held. */
static VOID RxPacket(PFDO_CONTEXT f, UCHAR type, PUCHAR data, ULONG len)
{
    if (len > BT_MAX_ACL_PAYLOAD)
        return;
    ULONG k = RxIdx(type);
    WdfSpinLockAcquire(f->RxLock);
    ULONG nh = (f->RxHead[k] + 1) % RXQ;
    if (nh == f->RxTail[k]) {
        InterlockedIncrement(&f->RxDrops);
    } else {
        RXPKT *pk = &f->Rx[k][f->RxHead[k]];
        pk->Type = type;
        pk->Len = (USHORT)len;
        RtlCopyMemory(pk->Data, data, len);
        f->RxHead[k] = nh;
    }
    WdfSpinLockRelease(f->RxLock);
}

typedef struct _EVWAIT {
    USHORT Opcode;     /* init: Command Complete/Status for this opcode ends the wait */
    BOOLEAN Done;
    UCHAR Status;
} EVWAIT;

static VOID OnEvent(PFDO_CONTEXT f, CRING *c, BT_COMP_ENTRY *e, PUCHAR inplace, PVOID ctx)
{
    UNREFERENCED_PARAMETER(c);
    EVWAIT *w = (EVWAIT *)ctx;
    USHORT rid = e->ring_id;
    XRING *r;
    PUCHAR data = inplace;
    ULONG len = e->len;
    UCHAR type;

    if (rid == XR_HCI_D2H) {
        r = &f->X[XR_HCI_D2H];
        type = HciPacketEvent;
        if (len > f->C[CR_HCI_ACL_EVENT].Payload)
            len = f->C[CR_HCI_ACL_EVENT].Payload;
    } else if (rid == XR_ACL_D2H) {
        r = &f->X[XR_ACL_D2H];
        type = HciPacketAclData;
        if (e->flags & BT_XFER_FLAG_PAYLOAD_MAPPED) {
            USHORT id = e->msg_id & 0xff;
            if ((e->msg_id >> 8) == r->Gen && id < r->N && len <= r->Mapped)
                data = r->Pl + (ULONG)id * r->Mapped;
            else
                len = 0;
        } else if (len > f->C[CR_HCI_ACL_EVENT].Payload) {
            len = 0;
        }
    } else {
        return;
    }
    InterlockedIncrement(&f->Events);
    if (len) {
        if (w) {
            /* init: vendor commands only; an event is Command Complete (0x0e) or Command Status (0x0f) */
            if (type == HciPacketEvent && len >= 6 && data[0] == 0x0e && (data[3] | (data[4] << 8)) == w->Opcode) {
                w->Done = TRUE;
                w->Status = data[5];
            } else if (type == HciPacketEvent && len >= 6 && data[0] == 0x0f &&
                       (data[4] | (data[5] << 8)) == w->Opcode) {
                w->Done = TRUE;
                w->Status = data[2];
            }
        } else {
            RxPacket(f, type, data, len);
        }
    }
    /* give the device its slot back */
    USHORT head = (USHORT)((f->Rs->xfer_ring_head[r->Id] + 1) % r->N);
    f->Rs->xfer_ring_head[r->Id] = head;
    Doorbell(f, r->Doorbell, head);
}

static VOID OnSco(PFDO_CONTEXT f, CRING *c, BT_COMP_ENTRY *e, PUCHAR inplace, PVOID ctx)
{
    UNREFERENCED_PARAMETER(c);
    UNREFERENCED_PARAMETER(inplace);
    UNREFERENCED_PARAMETER(ctx);
    if (e->ring_id == XR_SCO_D2H) {
        XRING *r = &f->X[XR_SCO_D2H];
        f->Rs->xfer_ring_head[r->Id] = (USHORT)((f->Rs->xfer_ring_head[r->Id] + 1) % r->N);
    } else if (e->ring_id == XR_SCO_H2D) {
        MsgIdFree(&f->X[XR_SCO_H2D], e->msg_id);
    }
}

/* ---------------------------------------------------------------- boot */

static ULONG FindCap(PFDO_CONTEXT f, UCHAR id)
{
    ULONG p = CfgR(f, 0x34) & 0xfc;
    for (int n = 0; p && n < 48; n++) {
        ULONG v = CfgR(f, p);
        if ((v & 0xff) == id)
            return p;
        p = (v >> 8) & 0xfc;
    }
    return 0;
}

/* Function-level reset with the config state aura set up (BARs, MSI, command) saved and restored,
 * as Linux's pci_reset_function_locked() does at every probe: the firmware then boots from scratch
 * whatever an earlier start of this driver left running. Returns FALSE when the function cannot. */
static BOOLEAN FunctionReset(PFDO_CONTEXT f)
{
    ULONG pcie = FindCap(f, 0x10), msi = FindCap(f, 0x05);
    if (!pcie || !msi || !(CfgR(f, pcie + 4) & (1u << 28))) {
        BtLog(f, "no function-level reset (PCIe cap %#x MSI cap %#x)", pcie, msi);
        return FALSE;
    }
    ULONG hdr[16], m[5];
    for (ULONG i = 0; i < 16; i++)
        hdr[i] = CfgR(f, 4 * i);
    for (ULONG i = 0; i < 5; i++)
        m[i] = CfgR(f, msi + 4 * i);
    ULONG devctl = CfgR(f, pcie + 8) & 0xffff, lnkctl = CfgR(f, pcie + 0x10) & 0xffff;
    ULONG devctl2 = CfgR(f, pcie + 0x28) & 0xffff;

    CfgW(f, 0x04, hdr[1] & 0xfffb & 0xffff); /* bus master off; status bits untouched */
    for (ULONG t = 0; t < 100 && (CfgR(f, pcie + 8) & (1u << 21)); t += 10) /* Transactions Pending */
        BtSleep(10);
    CfgW(f, pcie + 8, devctl | (1u << 15));  /* Initiate FLR */
    BtSleep(100);
    ULONG t = 0;
    while ((CfgR(f, 0) & 0xffff) == 0xffff && t < 1000) {
        BtSleep(10);
        t += 10;
    }
    CfgW(f, pcie + 8, devctl & ~(1u << 15));
    CfgW(f, pcie + 0x10, lnkctl);
    CfgW(f, pcie + 0x28, devctl2);
    CfgW(f, 0x0c, hdr[3]);
    for (ULONG i = 4; i <= 9; i++) /* BARs */
        CfgW(f, 4 * i, hdr[i]);
    CfgW(f, 0x3c, hdr[15]);
    /* MSI: address/data (and the mask, if per-vector masking) first, then the control word */
    ULONG ctl = m[0] >> 16, n = (ctl & (1u << 7)) ? 3 : 2;
    if (ctl & (1u << 8))
        n++;
    for (ULONG i = 1; i <= n; i++)
        CfgW(f, msi + 4 * i, m[i]);
    CfgW(f, msi, m[0]);
    CfgW(f, 0x04, hdr[1] & 0xffff);
    BtLog(f, "function-level reset done (%u ms for config space to answer)", 100 + t);
    BtSleep(100); /* Linux: ~50 ms is the minimum before touching a BAR, 100 to be safe */
    return TRUE;
}

static VOID InitCfg(PFDO_CONTEXT f)
{
    /* bcm4377_init_cfg, BCM4388 values */
    CfgW(f, BT_CFG_BAR0_WINDOW1, BT4388_BAR0_WINDOW1);
    CfgW(f, BT_CFG_BAR0_WINDOW2, BT4388_BAR0_WINDOW2);
    CfgW(f, BT_CFG_BAR0_CORE2_WINDOW1, BT_CORE2_WINDOW1_DEFAULT);
    CfgW(f, BT_CFG_BAR0_CORE2_WINDOW2, BT4388_CORE2_WINDOW2);
    CfgW(f, BT_CFG_BAR2_WINDOW, BT_BAR2_WINDOW_DEFAULT);
    CfgW(f, BT_CFG_SUBSYSTEM_CTRL, CfgR(f, BT_CFG_SUBSYSTEM_CTRL) | (1u << 16));
}

static NTSTATUS WaitReg2(PFDO_CONTEXT f, ULONG off, ULONG want, ULONG ms, PCSTR what)
{
    ULONG last = 0xffffffff;
    for (ULONG t = 0; t <= ms; t += 10) {
        ULONG v = R2(f, off);
        if (v != last) {
            BtLog(f, "%s: %#x after %u ms", what, v, t);
            last = v;
        }
        if (v == want)
            return STATUS_SUCCESS;
        BtSleep(10);
    }
    return STATUS_IO_TIMEOUT;
}

static NTSTATUS BootFirmware(PFDO_CONTEXT f)
{
    WCHAR name[64];
    PUCHAR fw;
    ULONG len;
    NTSTATUS st;

    /* Apple's two module vendors: OTP 'V' u = USI, a = AMKOR */
    RtlStringCbPrintfW(name, sizeof(name), L"bt-%ws.bin", f->Vendor[0] == 'a' ? L"amkor" : L"usi");
    st = BtReadFile(f, name, &fw, &len);
    if (!NT_SUCCESS(st))
        return st;
    if (len > FW_SLOT) {
        ExFreePoolWithTag(fw, TAG);
        return STATUS_INVALID_IMAGE_FORMAT;
    }
    RtlCopyMemory(f->Dma, fw, len);
    ExFreePoolWithTag(fw, TAG);
    DMA_BARRIER();
    BtLog(f, "firmware %ws: %u bytes at IOVA %#x", name, len, f->DmaIova);
    W0(f, BT_BAR0_HOST_WINDOW_LO, 0);
    W0(f, BT_BAR0_HOST_WINDOW_HI, 0);
    W0(f, BT_BAR0_HOST_WINDOW_SIZE, BT_DMA_MASK);
    W2(f, BT_BAR2_FW_LO, f->DmaIova);
    W2(f, BT_BAR2_FW_HI, 0);
    W2(f, BT_BAR2_FW_SIZE, len);
    W0(f, BT_BAR0_FW_DOORBELL, 0);
    st = WaitReg2(f, BT_BAR2_BOOTSTAGE, 2, 5000, "bootstage");
    if (!NT_SUCCESS(st))
        BtLog(f, "firmware did not reach bootstage 2");
    return st;
}

static NTSTATUS SetupRti(PFDO_CONTEXT f)
{
    BT_CONTEXT *c = f->Ctx;
    RtlZeroMemory(c, sizeof(*c));
    c->version = 1;
    c->size = sizeof(BT_CONTEXT);
    c->enabled_caps = 2;
    c->peripheral_info_addr = f->PiIova;
    c->completion_ring_heads_addr = f->RsIova + FIELD_OFFSET(BT_RING_STATE, completion_ring_head);
    c->xfer_ring_tails_addr = f->RsIova + FIELD_OFFSET(BT_RING_STATE, xfer_ring_tail);
    c->completion_ring_tails_addr = f->RsIova + FIELD_OFFSET(BT_RING_STATE, completion_ring_tail);
    c->xfer_ring_heads_addr = f->RsIova + FIELD_OFFSET(BT_RING_STATE, xfer_ring_head);
    c->n_completion_rings = BT_N_COMPLETION_RINGS;
    c->n_xfer_rings = BT_N_TRANSFER_RINGS;
    c->control_completion_ring_addr = f->C[CR_CONTROL_ACK].RingIova;
    c->control_xfer_ring_addr = f->X[XR_CONTROL].RingIova;
    c->control_xfer_ring_n_entries = f->X[XR_CONTROL].N;
    c->control_completion_ring_n_entries = f->C[CR_CONTROL_ACK].N;
    c->control_xfer_ring_doorbell = f->X[XR_CONTROL].Doorbell;
    c->control_completion_ring_doorbell = 0xffff;
    c->control_xfer_ring_footer_size = (UCHAR)(f->X[XR_CONTROL].Payload / 4);
    RtlZeroMemory((PVOID)f->Rs, sizeof(BT_RING_STATE));
    DMA_BARRIER();

    W0(f, BT_BAR0_RTI_CONTROL, 1);
    NTSTATUS st = WaitReg2(f, BT_BAR2_RTI_STATUS, 1, 1000, "RTI status");
    if (!NT_SUCCESS(st))
        return st;
    W2(f, BT_BAR2_RTI_WINDOW_LO, 0);
    W2(f, BT_BAR2_RTI_WINDOW_HI, 0);
    W2(f, BT_BAR2_RTI_WINDOW_SIZE, BT_DMA_MASK);
    W2(f, BT_BAR2_CONTEXT_ADDR_LO, f->CtxIova);
    W2(f, BT_BAR2_CONTEXT_ADDR_HI, 0);
    W0(f, BT_BAR0_RTI_CONTROL, 2);
    return WaitReg2(f, BT_BAR2_RTI_STATUS, 2, 1000, "RTI status");
}

/* A control message, acknowledged on completion ring 0 (polled: interrupts may not be on). */
static NTSTATUS Control(PFDO_CONTEXT f, const VOID *msg, PCSTR what)
{
    USHORT raw;
    NTSTATUS st = Enqueue(f, &f->X[XR_CONTROL], msg, BT_CONTROL_MSG_SIZE, &raw);
    if (!NT_SUCCESS(st)) {
        BtLog(f, "%s: enqueue %#x", what, st);
        return st;
    }
    USHORT wait = raw;
    for (ULONG64 end = Deadline(1000);;) {
        PollComp(f, &f->C[CR_CONTROL_ACK], OnAck, &wait);
        if (wait == 0xffff)
            return STATUS_SUCCESS;
        if (Expired(end))
            break;
        BtSleep(1);
    }
    BtLog(f, "%s: no acknowledgement in 1 s (ring state: control head %u tail %u, ack ring head %u tail %u)", what,
          f->Rs->xfer_ring_head[XR_CONTROL], f->Rs->xfer_ring_tail[XR_CONTROL],
          f->Rs->completion_ring_head[CR_CONTROL_ACK], f->Rs->completion_ring_tail[CR_CONTROL_ACK]);
    return STATUS_IO_TIMEOUT;
}

static NTSTATUS CreateComp(PFDO_CONTEXT f, CRING *c)
{
    BT_CREATE_COMP_MSG m;
    RtlZeroMemory(c->Ring, c->N * (16 + c->Payload));
    RtlZeroMemory(&m, sizeof(m));
    m.msg_type = BT_MSG_CREATE_COMPLETION_RING;
    m.footer_size = (UCHAR)(c->Payload / 4);
    m.id = m.id_again = c->Id;
    m.ring_iova = c->RingIova;
    m.n_elements = c->N;
    m.unk = 0xffffffff;
    m.intmod_delay = c->Delay;
    m.intmod_bytes = 0xffffffff;
    f->Rs->completion_ring_head[c->Id] = 0;
    f->Rs->completion_ring_tail[c->Id] = 0;
    return Control(f, &m, "create completion ring");
}

static NTSTATUS CreateXfer(PFDO_CONTEXT f, XRING *r)
{
    BT_CREATE_XFER_MSG m;
    RtlZeroMemory(&m, sizeof(m));
    m.msg_type = BT_MSG_CREATE_XFER_RING;
    m.footer_size = (UCHAR)(r->Payload / 4);
    m.ring_id = m.ring_id_again = r->Id;
    m.ring_iova = r->RingIova;
    m.n_elements = r->N;
    m.completion_ring_id = r->Comp;
    m.doorbell = r->Doorbell;
    m.flags = (r->Virtual ? BT_XFER_RING_FLAG_VIRTUAL : 0) | (r->Sync ? BT_XFER_RING_FLAG_SYNC : 0);
    f->Rs->xfer_ring_head[r->Id] = 0;
    f->Rs->xfer_ring_tail[r->Id] = 0;
    r->Gen++;
    RtlZeroMemory(r->Busy, sizeof(r->Busy));
    NTSTATUS st = Control(f, &m, "create transfer ring");
    if (!NT_SUCCESS(st))
        return st;
    if (r->D2hBuffers) {
        for (ULONG i = 0; i < r->N; i++) {
            BT_XFER_ENTRY e;
            RtlZeroMemory(&e, sizeof(e));
            e.id = (USHORT)(((ULONG)r->Gen << 8) | i);
            e.len = (USHORT)r->Mapped;
            e.flags = BT_XFER_FLAG_PAYLOAD_MAPPED;
            e.payload = r->PlIova + i * r->Mapped;
            RtlCopyMemory(r->Ring + i * sizeof(e), &e, sizeof(e));
        }
    }
    if (r->Virtual || r->D2hBuffers) {
        DMA_BARRIER();
        f->Rs->xfer_ring_head[r->Id] = 0xf;
        Doorbell(f, r->Doorbell, 0xf);
    }
    return STATUS_SUCCESS;
}

static VOID DestroyRings(PFDO_CONTEXT f)
{
    static const UCHAR xs[] = {XR_ACL_D2H, XR_ACL_H2D, XR_SCO_D2H, XR_SCO_H2D, XR_HCI_D2H, XR_HCI_H2D};
    static const UCHAR cs[] = {CR_SCO_EVENT, CR_SCO_ACK, CR_HCI_ACL_EVENT, CR_HCI_ACL_ACK};
    BT_DESTROY_MSG m;
    for (ULONG i = 0; i < ARRAYSIZE(xs); i++) {
        RtlZeroMemory(&m, sizeof(m));
        m.msg_type = BT_MSG_DESTROY_XFER_RING;
        m.ring_id = xs[i];
        Control(f, &m, "destroy transfer ring");
    }
    for (ULONG i = 0; i < ARRAYSIZE(cs); i++) {
        RtlZeroMemory(&m, sizeof(m));
        m.msg_type = BT_MSG_DESTROY_COMPLETION_RING;
        m.ring_id = cs[i];
        Control(f, &m, "destroy completion ring");
    }
    f->RingsUp = FALSE;
}


static NTSTATUS CreateRings(PFDO_CONTEXT f)
{
    static const UCHAR cs[] = {CR_HCI_ACL_ACK, CR_HCI_ACL_EVENT, CR_SCO_ACK, CR_SCO_EVENT};
    static const UCHAR xs[] = {XR_HCI_H2D, XR_HCI_D2H, XR_SCO_H2D, XR_SCO_D2H, XR_ACL_H2D, XR_ACL_D2H};
    NTSTATUS st;
    for (ULONG i = 0; i < ARRAYSIZE(cs); i++)
        if (!NT_SUCCESS(st = CreateComp(f, &f->C[cs[i]])))
            return st;
    for (ULONG i = 0; i < ARRAYSIZE(xs); i++)
        if (!NT_SUCCESS(st = CreateXfer(f, &f->X[xs[i]])))
            return st;
    f->RingsUp = TRUE;
    BtLog(f, "rings created");
    return STATUS_SUCCESS;
}

/* An HCI command during init, polled to its Command Complete/Status. */
static NTSTATUS InitCmd(PFDO_CONTEXT f, USHORT opcode, const VOID *params, UCHAR plen, UCHAR *status)
{
    UCHAR pkt[3 + 255];
    pkt[0] = (UCHAR)opcode;
    pkt[1] = (UCHAR)(opcode >> 8);
    pkt[2] = plen;
    if (plen)
        RtlCopyMemory(pkt + 3, params, plen);
    NTSTATUS st = Enqueue(f, &f->X[XR_HCI_H2D], pkt, 3u + plen, NULL);
    if (!NT_SUCCESS(st))
        return st;
    EVWAIT w = {opcode, FALSE, 0xff};
    for (ULONG64 end = Deadline(2000);;) {
        PollComp(f, &f->C[CR_HCI_ACL_EVENT], OnEvent, &w);
        PollComp(f, &f->C[CR_HCI_ACL_ACK], OnAck, NULL);
        if (w.Done) {
            if (status)
                *status = w.Status;
            return w.Status ? STATUS_UNSUCCESSFUL : STATUS_SUCCESS;
        }
        if (Expired(end))
            break;
        BtSleep(1);
    }
    BtLog(f, "HCI %#06x: no completion in 2 s (event ring head %u tail %u, acks %u, events %u)", opcode,
          f->Rs->completion_ring_head[CR_HCI_ACL_EVENT], f->Rs->completion_ring_tail[CR_HCI_ACL_EVENT],
          (ULONG)f->Acks, (ULONG)f->Events);
    f->InitDead = TRUE; /* the controller stopped answering: the rest of init is skipped */
    return STATUS_IO_TIMEOUT;
}

static NTSTATUS VendorInit(PFDO_CONTEXT f)
{
    NTSTATUS st;
    UCHAR status = 0;
    HV_WLAN_INFO *in = f->Info;

    /* calibration (BCM4388 always sends the beamforming blob): 0xfd97, 0xe6-byte chunks */
    ULONG cal_off = in->blob_off[HV_WLAN_BLOB_BT_CAL_BF], cal_len = in->blob_len[HV_WLAN_BLOB_BT_CAL_BF];
    if (!cal_len || cal_off + cal_len > f->InfoLen) {
        BtLog(f, "no calibration blob in the info page");
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    ULONG blocks = (cal_len + BT_CALIBRATION_CHUNK - 1) / BT_CALIBRATION_CHUNK;
    for (ULONG i = 0; i < blocks; i++) {
        UCHAR cmd[3 + BT_CALIBRATION_CHUNK];
        ULONG n = min(BT_CALIBRATION_CHUNK, cal_len - i * BT_CALIBRATION_CHUNK);
        RtlZeroMemory(cmd, sizeof(cmd));
        cmd[0] = 0x03;
        cmd[1] = (UCHAR)(blocks - i - 1);
        cmd[2] = (UCHAR)((blocks - i - 1) >> 8);
        RtlCopyMemory(cmd + 3, f->InfoVa + cal_off + i * BT_CALIBRATION_CHUNK, n);
        st = InitCmd(f, 0xfd97, cmd, sizeof(cmd), &status);
        if (!NT_SUCCESS(st)) {
            BtLog(f, "calibration block %u/%u: %#x status %#x", i + 1, blocks, st, status);
            return st;
        }
    }
    BtLog(f, "calibration sent (%u bytes, %u blocks)", cal_len, blocks);

    /* PTB: 0xfe0d, 0xcf-byte chunks */
    WCHAR name[64];
    PUCHAR ptb;
    ULONG len;
    RtlStringCbPrintfW(name, sizeof(name), L"bt-%ws.ptb", f->Vendor[0] == 'a' ? L"amkor" : L"usi");
    st = BtReadFile(f, name, &ptb, &len);
    if (!NT_SUCCESS(st))
        return st;
    blocks = (len + BT_PTB_CHUNK - 1) / BT_PTB_CHUNK;
    for (ULONG i = 0; i < blocks && NT_SUCCESS(st); i++) {
        UCHAR cmd[2 + BT_PTB_CHUNK];
        ULONG n = min(BT_PTB_CHUNK, len - i * BT_PTB_CHUNK);
        RtlZeroMemory(cmd, sizeof(cmd));
        cmd[0] = (UCHAR)(blocks - i - 1);
        cmd[1] = (UCHAR)((blocks - i - 1) >> 8);
        RtlCopyMemory(cmd + 2, ptb + i * BT_PTB_CHUNK, n);
        st = InitCmd(f, 0xfe0d, cmd, sizeof(cmd), &status);
        if (!NT_SUCCESS(st))
            BtLog(f, "PTB block %u/%u: %#x status %#x", i + 1, blocks, st, status);
        if (f->InitDead)
            break;
    }
    ExFreePoolWithTag(ptb, TAG);
    /* Linux's setup ignores how the PTB went; so does this (it is logged) */
    BtLog(f, "PTB %s (%u bytes)", NT_SUCCESS(st) ? "sent" : "NOT fully accepted", len);

    /* the ADT's address (display order) as the controller's, LSB first: 0xfc01 */
    UCHAR bd[6], any = 0;
    for (int i = 0; i < 6; i++) {
        bd[i] = in->bt_addr[5 - i];
        any |= bd[i];
    }
    if (!any) {
        BtLog(f, "no BD_ADDR in the info page; the controller keeps its own");
        return STATUS_SUCCESS;
    }
    st = InitCmd(f, 0xfc01, bd, 6, &status);
    BtLog(f, "BD_ADDR %02x:%02x:%02x:%02x:%02x:%02x: %#x status %#x", in->bt_addr[0], in->bt_addr[1],
          in->bt_addr[2], in->bt_addr[3], in->bt_addr[4], in->bt_addr[5], st, status);
    return STATUS_SUCCESS; /* a controller keeping its own address still works */
}

/* ---------------------------------------------------------------- PnP / power */

static NTSTATUS BtPrepareHardware(WDFDEVICE dev, WDFCMRESLIST raw, WDFCMRESLIST xlat)
{
    PFDO_CONTEXT f = FdoCtx(dev);
    PHYSICAL_ADDRESS mem[2] = {0};
    SIZE_T memLen[2] = {0};
    ULONG nmem = 0;
    UNREFERENCED_PARAMETER(raw);

    for (ULONG i = 0; i < WdfCmResourceListGetCount(xlat); i++) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR d = WdfCmResourceListGetDescriptor(xlat, i);
        if (d && (d->Type == CmResourceTypeMemory || d->Type == CmResourceTypeMemoryLarge) && nmem < 2) {
            ULONGLONG start;
            memLen[nmem] = (SIZE_T)RtlCmDecodeMemIoResource(d, &start);
            mem[nmem].QuadPart = (LONGLONG)start;
            nmem++;
        }
    }
    if (nmem < 2) {
        BtLog(f, "expected two memory resources, got %u", nmem);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    if (memLen[0] < sizeof(HV_WLAN_INFO))
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    f->InfoLen = memLen[0];
    f->InfoVa = MmMapIoSpaceEx(mem[0], memLen[0], PAGE_READONLY | PAGE_WRITECOMBINE);
    if (!f->InfoVa)
        return STATUS_INSUFFICIENT_RESOURCES;
    f->Info = (HV_WLAN_INFO *)f->InfoVa;
    if (f->Info->magic != HV_WLAN_INFO_MAGIC || f->Info->version != HV_WLAN_INFO_VERSION ||
        !(f->Info->flags & HV_WLAN_BT_OK)) {
        BtLog(f, "info page: magic %#x version %u flags %#x", f->Info->magic, f->Info->version, f->Info->flags);
        return STATUS_DEVICE_NOT_READY;
    }
    HV_WLAN_FN *fn = &f->Info->fn[HV_WLAN_FN_BT];
    BtLog(f, "BT function %04x:%04x, BAR0 %#llx/%#llx BAR2 %#llx/%#llx, window IOVA %#llx (%llu KiB), GSIV %u",
          fn->id & 0xffff, fn->id >> 16, fn->bar[0], fn->bar_size[0], fn->bar[2], fn->bar_size[2], fn->dma_iova,
          fn->dma_size >> 10, fn->gsiv);
    if (!fn->bar[0] || !fn->bar[2] || fn->bar_size[2] < BT4388_BAR2_OFFSET + 0x200500 || !fn->cfg ||
        fn->dma_size != memLen[1] || fn->dma_ipa != (ULONG64)mem[1].QuadPart || fn->dma_iova >> 32) {
        BtLog(f, "info page and resources disagree");
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    PHYSICAL_ADDRESS pa;
    pa.QuadPart = (LONGLONG)fn->bar[0];
    f->Bar0Len = (SIZE_T)fn->bar_size[0];
    f->Bar0 = MmMapIoSpaceEx(pa, f->Bar0Len, PAGE_READWRITE | PAGE_NOCACHE);
    pa.QuadPart = (LONGLONG)fn->bar[2];
    f->Bar2Len = (SIZE_T)fn->bar_size[2];
    f->Bar2 = MmMapIoSpaceEx(pa, f->Bar2Len, PAGE_READWRITE | PAGE_NOCACHE);
    pa.QuadPart = (LONGLONG)fn->cfg;
    f->Cfg = MmMapIoSpaceEx(pa, PAGE_SIZE, PAGE_READWRITE | PAGE_NOCACHE);
    f->DmaLen = memLen[1];
    f->DmaIova = (ULONG)fn->dma_iova;
    f->Dma = MmMapIoSpaceEx(mem[1], memLen[1], PAGE_READWRITE | PAGE_WRITECOMBINE);
    f->Rx[0] = ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(RXPKT) * RXQ, TAG);
    f->Rx[1] = ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(RXPKT) * RXQ, TAG);
    if (!f->Bar0 || !f->Bar2 || !f->Cfg || !f->Dma || !f->Rx[0] || !f->Rx[1])
        return STATUS_INSUFFICIENT_RESOURCES;
    return SetupMemory(f);
}

static NTSTATUS BtReleaseHardware(WDFDEVICE dev, WDFCMRESLIST xlat)
{
    PFDO_CONTEXT f = FdoCtx(dev);
    UNREFERENCED_PARAMETER(xlat);
    BtLogFlush(f);
    if (f->Dma)
        MmUnmapIoSpace(f->Dma, f->DmaLen);
    if (f->Cfg)
        MmUnmapIoSpace(f->Cfg, PAGE_SIZE);
    if (f->Bar2)
        MmUnmapIoSpace(f->Bar2, f->Bar2Len);
    if (f->Bar0)
        MmUnmapIoSpace(f->Bar0, f->Bar0Len);
    if (f->InfoVa)
        MmUnmapIoSpace(f->InfoVa, f->InfoLen);
    for (int k = 0; k < 2; k++) {
        if (f->Rx[k])
            ExFreePoolWithTag(f->Rx[k], TAG);
        f->Rx[k] = NULL;
    }
    f->Dma = f->Cfg = f->Bar2 = f->Bar0 = f->InfoVa = NULL;
    f->Info = NULL;
    return STATUS_SUCCESS;
}

static NTSTATUS BtD0Entry(WDFDEVICE dev, WDF_POWER_DEVICE_STATE prev)
{
    PFDO_CONTEXT f = FdoCtx(dev);
    NTSTATUS st;
    UNREFERENCED_PARAMETER(prev);

    /* hci_bcm4377's probe order: function-level reset + 100 ms first, always, then the config windows */
    FunctionReset(f);
    InitCfg(f);
    st = ParseOtp(f);
    if (!NT_SUCCESS(st))
        goto out;
    ULONG bs = R2(f, BT_BAR2_BOOTSTAGE), rti = R2(f, BT_BAR2_RTI_STATUS);
    BtLog(f, "before boot: bootstage %#x RTI %#x", bs, rti);
    if (bs == 0 && rti == 0) {
        st = BootFirmware(f);
        if (NT_SUCCESS(st))
            st = SetupRti(f);
        if (!NT_SUCCESS(st))
            goto out;
    } else if (bs == 2 && rti == 2) {
        /* firmware still running from an earlier start of this driver: same window, same context */
        BtLog(f, "firmware already running: re-creating the rings");
        DestroyRings(f);
    } else {
        BtLog(f, "unexpected boot state; the module needs a power cycle");
        st = STATUS_DEVICE_NOT_READY;
        goto out;
    }
    st = CreateRings(f);
    if (NT_SUCCESS(st))
        st = VendorInit(f);
    if (NT_SUCCESS(st)) {
        f->Running = TRUE;
        WdfTimerStart(f->Poll, WDF_REL_TIMEOUT_IN_MS(10));
        BtLog(f, "Bluetooth controller ready (10 ms polling fallback on; MSIs counted)");
        if (!f->ChildAdded) {
            ULONG64 up = KeQueryInterruptTime() / 10000; /* ms since Windows started */
            ULONG delay = up < 150000 ? (ULONG)(150000 - up) : 1000;
            BtLog(f, "Windows' Bluetooth stack starts in %u s", delay / 1000);
            WdfTimerStart(f->ChildTimer, WDF_REL_TIMEOUT_IN_MS(delay));
        }
    }
out:
    BtLogFlush(f);
    return st;
}

static NTSTATUS BtD0Exit(WDFDEVICE dev, WDF_POWER_DEVICE_STATE target)
{
    PFDO_CONTEXT f = FdoCtx(dev);
    UNREFERENCED_PARAMETER(target);
    f->Running = FALSE; /* the framework has disabled the interrupt and flushed its DPC by now */
    WdfTimerStop(f->Poll, TRUE);
    WdfTimerStop(f->ChildTimer, TRUE);
    BtLog(f, "D0 exit: %ld MSIs, %ld entries found by polling, %ld HCI writes", f->Isrs, f->PollHits, f->HciOut);
    if (f->RingsUp)
        DestroyRings(f);
    BtLog(f, "D0 exit: events %d acks %d rx drops %d", f->Events, f->Acks, f->RxDrops);
    BtLogFlush(f);
    return STATUS_SUCCESS;
}

/* ---------------------------------------------------------------- interrupt */

static BOOLEAN BtIsr(WDFINTERRUPT irq, ULONG msg)
{
    UNREFERENCED_PARAMETER(msg);
    InterlockedIncrement(&FdoCtx(WdfInterruptGetDevice(irq))->Isrs);
    WdfInterruptQueueDpcForIsr(irq);
    return TRUE;
}

/* DISPATCH_LEVEL: hand every new completion to its owner (from the DPC, or the fallback timer). */
static ULONG BtService(PFDO_CONTEXT f)
{
    ULONG total = 0;
    if (!f->Running)
        return 0;
    WdfSpinLockAcquire(f->SvcLock);
    for (int pass = 0; pass < 8; pass++) {
        ULONG n = 0;
        WdfSpinLockAcquire(f->TxLock);
        n += PollComp(f, &f->C[CR_HCI_ACL_ACK], OnAck, NULL);
        n += PollComp(f, &f->C[CR_SCO_ACK], OnSco, NULL);
        WdfSpinLockRelease(f->TxLock);
        n += PollComp(f, &f->C[CR_HCI_ACL_EVENT], OnEvent, NULL);
        n += PollComp(f, &f->C[CR_SCO_EVENT], OnSco, NULL);
        PollComp(f, &f->C[CR_CONTROL_ACK], OnAck, NULL);
        total += n;
        if (!n)
            break;
    }
    WdfSpinLockRelease(f->SvcLock);
    RxDeliver(f); /* no lock held: completing a read sends BthMini's next one straight back into BtIo */
    return total;
}

static VOID BtDpc(WDFINTERRUPT irq, WDFOBJECT obj)
{
    UNREFERENCED_PARAMETER(obj);
    BtService(FdoCtx(WdfInterruptGetDevice(irq)));
}

static NTSTATUS CreateChild(PFDO_CONTEXT f);

/*
 * Windows' Bluetooth stack (BthMini on the child) starts only after the boot: with it on the boot path, the
 * machine sat at the Windows logo while the stack waited on the radio (sessions 106b/106e, 2026-12-06). The child
 * is created 150 s after Windows started, or at once when that time has passed.
 */
static VOID BtChildTimer(WDFTIMER t)
{
    PFDO_CONTEXT f = FdoCtx(WdfTimerGetParentObject(t));
    if (f->ChildAdded || !f->Running)
        return;
    WdfSpinLockAcquire(f->RxLock); /* nothing from before BthMini (init leftovers) reaches it */
    f->RxHead[0] = f->RxTail[0] = f->RxHead[1] = f->RxTail[1] = 0;
    WdfSpinLockRelease(f->RxLock);
    WdfFdoLockStaticChildListForIteration(f->Device);
    NTSTATUS st = CreateChild(f);
    WdfFdoUnlockStaticChildListFromIteration(f->Device);
    f->ChildAdded = NT_SUCCESS(st);
    BtLog(f, "child for Windows' Bluetooth stack: %#x (%ld MSIs, %ld polled so far)", st, f->Isrs, f->PollHits);
    BtLogFlush(f);
}

static VOID BtPollTimer(WDFTIMER t)
{
    PFDO_CONTEXT f = FdoCtx(WdfTimerGetParentObject(t));
    ULONG n = BtService(f);
    if (n)
        InterlockedAdd(&f->PollHits, (LONG)n);
}

/* ---------------------------------------------------------------- BthX IOCTLs (on the child) */

static VOID BtIo(WDFQUEUE q, WDFREQUEST req, ULONG code)
{
    PFDO_CONTEXT f = PdoCtx(WdfIoQueueGetDevice(q))->Fdo;
    PIRP irp = WdfRequestWdmGetIrp(req);
    PIO_STACK_LOCATION sl = IoGetCurrentIrpStackLocation(irp);
    PVOID in = sl->Parameters.DeviceIoControl.Type3InputBuffer;
    ULONG inLen = sl->Parameters.DeviceIoControl.InputBufferLength;
    PVOID out = irp->UserBuffer;
    ULONG outLen = sl->Parameters.DeviceIoControl.OutputBufferLength;
    NTSTATUS st = STATUS_INVALID_DEVICE_REQUEST;
    ULONG_PTR info = 0;

    if (WdfRequestGetRequestorMode(req) != KernelMode) {
        WdfRequestComplete(req, STATUS_ACCESS_DENIED);
        return;
    }
    switch (code) {
    case IOCTL_BTHX_GET_VERSION:
        if (out && outLen >= sizeof(BTHX_VERSION)) {
            ((PBTHX_VERSION)out)->Version = BTHX_DDI_VERSION_1;
            st = STATUS_SUCCESS;
            info = sizeof(BTHX_VERSION);
        } else {
            st = STATUS_BUFFER_TOO_SMALL;
        }
        break;
    case IOCTL_BTHX_SET_VERSION:
        /* any version, as Microsoft's serialhcibus sample does */
        st = (in && inLen >= sizeof(BTHX_VERSION)) ? STATUS_SUCCESS : STATUS_INVALID_PARAMETER;
        if (in && inLen >= sizeof(BTHX_VERSION))
            BtLog(f, "BthMini asks for DDI version %lu", ((PBTHX_VERSION)in)->Version);
        break;
    case IOCTL_BTHX_QUERY_CAPABILITIES:
        if (out && outLen >= sizeof(BTHX_CAPABILITIES)) {
            PBTHX_CAPABILITIES caps = (PBTHX_CAPABILITIES)out;
            RtlZeroMemory(caps, sizeof(*caps));
            caps->MaxAclTransferInSize = 4 + 1021; /* HCI ACL header + max payload (serialhcibus) */
            /* exactly Microsoft's serialhcibus sample: with SCO none / 0 channels / not idle-capable, BthMini
             * stopped right after this query with STATUS_DEVICE_CONFIGURATION_ERROR (session 106j) */
            caps->ScoSupport = ScoSupportHCIBypass;
            caps->MaxScoChannels = 1;
            caps->IsDeviceIdleCapable = TRUE;
            caps->IsDeviceWakeCapable = FALSE;
            st = STATUS_SUCCESS;
            info = sizeof(BTHX_CAPABILITIES);
        } else {
            st = STATUS_BUFFER_TOO_SMALL;
        }
        break;
    case IOCTL_BTHX_WRITE_HCI: {
        PBTHX_HCI_READ_WRITE_CONTEXT c = (PBTHX_HCI_READ_WRITE_CONTEXT)in;
        if (!c || inLen < FIELD_OFFSET(BTHX_HCI_READ_WRITE_CONTEXT, Data) ||
            c->DataLen > inLen - FIELD_OFFSET(BTHX_HCI_READ_WRITE_CONTEXT, Data)) {
            st = STATUS_INVALID_PARAMETER;
            break;
        }
        if (!f->Running) {
            st = STATUS_DEVICE_NOT_READY;
            break;
        }
        XRING *r = c->Type == HciPacketCommand ? &f->X[XR_HCI_H2D]
                   : c->Type == HciPacketAclData ? &f->X[XR_ACL_H2D] : NULL;
        if (!r) {
            st = STATUS_NOT_SUPPORTED;
            break;
        }
        LONG nout = InterlockedIncrement(&f->HciOut);
        if (nout <= 24 && KeGetCurrentIrql() == PASSIVE_LEVEL) {
            /* the first commands from Windows' stack, with what came back so far (MSI vs polling) */
            BtLog(f, "HCI out #%ld: type %u, %lu bytes, opcode %#06x; so far %ld MSIs, %ld events, %ld polled",
                  nout, c->Type, c->DataLen, c->DataLen >= 2 ? (c->Data[0] | (c->Data[1] << 8)) : 0, f->Isrs,
                  f->Events, f->PollHits);
            BtLogFlush(f);
        }
        for (int tries = 0; tries < 200; tries++) {
            WdfSpinLockAcquire(f->TxLock);
            st = Enqueue(f, r, c->Data, c->DataLen, NULL);
            if (st == STATUS_DEVICE_BUSY)
                PollComp(f, &f->C[CR_HCI_ACL_ACK], OnAck, NULL); /* free slots the device already took */
            WdfSpinLockRelease(f->TxLock);
            if (st != STATUS_DEVICE_BUSY || KeGetCurrentIrql() > PASSIVE_LEVEL)
                break;
            InterlockedIncrement(&f->TxBusy);
            BtSleep(1);
        }
        if (NT_SUCCESS(st) && out && outLen >= sizeof(ULONG)) {
            *(ULONG UNALIGNED *)out = c->DataLen; /* bytes written, as serialhcibus completes it */
            info = sizeof(ULONG);
        }
        break;
    }
    case IOCTL_BTHX_READ_HCI:
        if (!out || outLen < FIELD_OFFSET(BTHX_HCI_READ_WRITE_CONTEXT, Data)) {
            st = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        ULONG want = (in && inLen >= sizeof(ULONG)) ? *(ULONG UNALIGNED *)in : HciPacketEvent;
        if (want != HciPacketEvent && want != HciPacketAclData) {
            st = STATUS_INVALID_PARAMETER;
            break;
        }
        ULONG k = RxIdx(want);
        /* always through the manual queue: RxDeliver completes it with no lock held (inside a delivery on this
         * CPU it only flags DeliverAgain, so a read sent from BthMini's completion never nests) */
        st = WdfRequestForwardToIoQueue(req, f->ReadQueue[k]);
        if (InterlockedIncrement(&f->IoLogged) <= 40)
            BtLog(f, "BthX READ_HCI for type %lu queued: %#lx", want, st);
        if (NT_SUCCESS(st)) {
            RxDeliver(f);
            return; /* completed when a packet arrives */
        }
        break;
    default:
        break;
    }
    if (InterlockedIncrement(&f->IoLogged) <= 40) {
        /* what Windows' stack asks and what it gets (BthX: 0x41_0400 GET_VERSION .. 0x41_0410 READ_HCI) */
        BtLog(f, "BthX %#lx in %lu out %lu -> %#lx info %lu", code, inLen, outLen, st, (ULONG)info);
        if (KeGetCurrentIrql() == PASSIVE_LEVEL)
            BtLogFlush(f);
    }
    WdfRequestCompleteWithInformation(req, st, info);
}

static VOID BtIoctl(WDFQUEUE q, WDFREQUEST req, size_t outLen, size_t inLen, ULONG code)
{
    UNREFERENCED_PARAMETER(outLen);
    UNREFERENCED_PARAMETER(inLen);
    BtIo(q, req, code);
}

static VOID BtInternalIoctl(WDFQUEUE q, WDFREQUEST req, size_t outLen, size_t inLen, ULONG code)
{
    UNREFERENCED_PARAMETER(outLen);
    UNREFERENCED_PARAMETER(inLen);
    BtIo(q, req, code);
}

/* ---------------------------------------------------------------- device add */

static NTSTATUS CreateChild(PFDO_CONTEXT f)
{
    DECLARE_CONST_UNICODE_STRING(devId, L"BCM4388\\BTHCI");
    DECLARE_CONST_UNICODE_STRING(compat, L"MS_BTHX_BTHMINI");
    DECLARE_CONST_UNICODE_STRING(inst, L"0");
    DECLARE_CONST_UNICODE_STRING(desc, L"Apple M4 Bluetooth (Broadcom BCM4388)");
    DECLARE_CONST_UNICODE_STRING(loc, L"Internal PCIe Bluetooth");
    NTSTATUS st;
    PWDFDEVICE_INIT init = WdfPdoInitAllocate(f->Device);
    if (!init)
        return STATUS_INSUFFICIENT_RESOURCES;
    if (!NT_SUCCESS(st = WdfPdoInitAssignDeviceID(init, &devId)) ||
        !NT_SUCCESS(st = WdfPdoInitAddHardwareID(init, &devId)) ||
        !NT_SUCCESS(st = WdfPdoInitAddCompatibleID(init, &compat)) ||
        !NT_SUCCESS(st = WdfPdoInitAssignInstanceID(init, &inst)) ||
        !NT_SUCCESS(st = WdfPdoInitAddDeviceText(init, &desc, &loc, 0x409))) {
        WdfDeviceInitFree(init);
        return st;
    }
    WdfPdoInitSetDefaultLocale(init, 0x409);
    DECLARE_CONST_UNICODE_STRING(container, L"{00000000-0000-0000-ffff-ffffffffffff}"); /* internally connected */
    WdfPdoInitAssignContainerID(init, &container);
    WdfDeviceInitSetDeviceType(init, FILE_DEVICE_BLUETOOTH);

    WDF_OBJECT_ATTRIBUTES attr;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, PDO_CONTEXT);
    WDFDEVICE child;
    st = WdfDeviceCreate(&init, &attr, &child);
    if (!NT_SUCCESS(st)) {
        WdfDeviceInitFree(init);
        return st;
    }
    PdoCtx(child)->Fdo = f;

    WDF_IO_QUEUE_CONFIG qc;
    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&qc, WdfIoQueueDispatchParallel);
    qc.EvtIoDeviceControl = BtIoctl;
    qc.EvtIoInternalDeviceControl = BtInternalIoctl;
    qc.PowerManaged = WdfFalse; /* the radio's state is the FDO's; never hold the stack's requests */
    WDFQUEUE q;
    if (!NT_SUCCESS(st = WdfIoQueueCreate(child, &qc, WDF_NO_OBJECT_ATTRIBUTES, &q)))
        return st;
    for (int k = 0; k < 2; k++) {
        WDF_IO_QUEUE_CONFIG_INIT(&qc, WdfIoQueueDispatchManual);
        qc.PowerManaged = WdfFalse;
        if (!NT_SUCCESS(st = WdfIoQueueCreate(child, &qc, WDF_NO_OBJECT_ATTRIBUTES, &f->ReadQueue[k])))
            return st;
    }

    WDF_DEVICE_PNP_CAPABILITIES pnp;
    WDF_DEVICE_PNP_CAPABILITIES_INIT(&pnp);
    pnp.Removable = WdfFalse;
    pnp.SurpriseRemovalOK = WdfFalse;
    pnp.UniqueID = WdfTrue;
    WdfDeviceSetPnpCapabilities(child, &pnp);

    st = WdfFdoAddStaticChild(f->Device, child);
    if (NT_SUCCESS(st))
        f->Child = child;
    return st;
}

static NTSTATUS BtDeviceAdd(WDFDRIVER drv, PWDFDEVICE_INIT init)
{
    UNREFERENCED_PARAMETER(drv);
    WDF_PNPPOWER_EVENT_CALLBACKS pnp;
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDevicePrepareHardware = BtPrepareHardware;
    pnp.EvtDeviceReleaseHardware = BtReleaseHardware;
    pnp.EvtDeviceD0Entry = BtD0Entry;
    pnp.EvtDeviceD0Exit = BtD0Exit;
    WdfDeviceInitSetPnpPowerEventCallbacks(init, &pnp);

    WDF_OBJECT_ATTRIBUTES attr;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, FDO_CONTEXT);
    WDFDEVICE dev;
    NTSTATUS st = WdfDeviceCreate(&init, &attr, &dev);
    if (!NT_SUCCESS(st))
        return st;
    PFDO_CONTEXT f = FdoCtx(dev);
    f->Device = dev;
    KeInitializeSpinLock(&f->LogLock);

    WDF_INTERRUPT_CONFIG ic;
    WDF_INTERRUPT_CONFIG_INIT(&ic, BtIsr, BtDpc);
    if (!NT_SUCCESS(st = WdfInterruptCreate(dev, &ic, WDF_NO_OBJECT_ATTRIBUTES, &f->Interrupt)))
        return st;
    if (!NT_SUCCESS(st = WdfSpinLockCreate(WDF_NO_OBJECT_ATTRIBUTES, &f->TxLock)) ||
        !NT_SUCCESS(st = WdfSpinLockCreate(WDF_NO_OBJECT_ATTRIBUTES, &f->RxLock)) ||
        !NT_SUCCESS(st = WdfSpinLockCreate(WDF_NO_OBJECT_ATTRIBUTES, &f->SvcLock)))
        return st;
    WDF_TIMER_CONFIG tc;
    WDF_TIMER_CONFIG_INIT_PERIODIC(&tc, BtPollTimer, 10);
    WDF_OBJECT_ATTRIBUTES ta;
    WDF_OBJECT_ATTRIBUTES_INIT(&ta);
    ta.ParentObject = dev;
    if (!NT_SUCCESS(st = WdfTimerCreate(&tc, &ta, &f->Poll)))
        return st;
    WDF_TIMER_CONFIG_INIT(&tc, BtChildTimer);
    tc.AutomaticSerialization = FALSE;
    WDF_OBJECT_ATTRIBUTES_INIT(&ta);
    ta.ParentObject = dev;
    ta.ExecutionLevel = WdfExecutionLevelPassive;
    if (!NT_SUCCESS(st = WdfTimerCreate(&tc, &ta, &f->ChildTimer)))
        return st;

    /* the controller never sleeps on its own here: keep the device in D0 while the system is */
    WDF_DEVICE_POWER_POLICY_IDLE_SETTINGS idle;
    WDF_DEVICE_POWER_POLICY_IDLE_SETTINGS_INIT(&idle, IdleCannotWakeFromS0);
    idle.Enabled = WdfFalse;
    WdfDeviceAssignS0IdleSettings(dev, &idle);

    return STATUS_SUCCESS; /* the child comes later (BtChildTimer) */
}

NTSTATUS DriverEntry(PDRIVER_OBJECT drv, PUNICODE_STRING reg)
{
    WDF_DRIVER_CONFIG cfg;
    WDF_DRIVER_CONFIG_INIT(&cfg, BtDeviceAdd);
    cfg.DriverPoolTag = TAG;
    return WdfDriverCreate(drv, reg, WDF_NO_OBJECT_ATTRIBUTES, &cfg, WDF_NO_HANDLE);
}
