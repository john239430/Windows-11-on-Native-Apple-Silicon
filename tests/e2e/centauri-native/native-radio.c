/* SPDX-License-Identifier: MIT */
/* Production CentauriWifiRadio.c, compiled unmodified by inclusion (as in
 * tests/e2e/centauri-scan/radio-runtime.c) so that system time can be
 * redirected. Around it: a scripted model of the N1 firmware as seen through
 * the 16 MiB DMA window and the ring index arrays. The model only reads what
 * the host wrote into the window (commands, descriptors, posted buffers) and
 * writes what firmware would write (control replies/events, RX completions,
 * TX completions, consumer indices). Ring geometry constants below are the
 * model's own copy, not the driver's. */
#define CEN_FILE_ID 2
#include "CentauriWifi.h"
#include "native.h"
static ULONGLONG Clock;
static VOID ReplaySystemTime(PLARGE_INTEGER Time) {
    Time->QuadPart = 130000000000000000ULL + Clock * 10000;
}
#undef KeQuerySystemTime
#define KeQuerySystemTime ReplaySystemTime
#include "CentauriWifiRadio.c"
#undef KeQuerySystemTime

#define FW_DEVICE_ADDRESS 0x10000000ULL
#define FW_TR_CONTROL(Ring) (0x400000u + ((ULONG)(Ring) - 1u) * 0x20000u)
static const ULONG FwControlBuffer[5] = {0, 0x600000, 0x640000, 0x6c0000, 0x700000};
static const USHORT FwControlSlots[5] = {0, 64, 192, 96, 192};
#define FW_CR_TX 0x200000u      /* CR192, 32-byte entries, 2048 slots */
#define FW_CR_RX 0x240000u      /* CR207, 32-byte entries, 512 slots */
#define FW_TR_RX 0x520000u      /* TR12 RX buffer posts, 16-byte descriptors */
#define FW_TR_EAPOL 0x500000u   /* TR24, 32-byte descriptors, 128 slots */
#define FW_TR_DATA 0x540000u    /* TR25, 32-byte descriptors, 256 slots */
#define FW_RX_SLOTS 512u
#define FW_TX_SLOTS 256u
#define FW_EAPOL_SLOTS 128u

static WIFI_DEVICE Device;
static __declspec(align(4096)) UCHAR Window[0x1000000];
static USHORT Indices[4][1024];
static FW_COMMAND Commands[192];
static ULONG CommandCount;
static USHORT CommandSeen;
static FW_TX TxLog[96];
static ULONG TxCount;
static FW_RING_OPEN RingOpens[64];
static ULONG RingOpenCount;
static ULONG Exec = 2;
static ULONG Recoveries, Quiesces, Frees, Releases, ModelErrors, RxNoBuffer, Doorbells, ControlDoorbells;
static BOOLEAN RecoveryCapture;
static USHORT Producer[5];
static FW_AP Aps[4];
static ULONG ApCount;
static FW_CONNECT_SCRIPT Scripts[6];
static ULONG ScriptCount, ScriptUsed;
static BOOLEAN ScriptDefault; /* Scripts[0] is still FwReset's default */
static LONG DisconnectReply;
static ULONG DisconnectEvent;
static struct { ULONG Command; LONG Status; } ReplyPolicy[16];
static ULONG ReplyPolicyCount;
/* Reply payloads (after the 24-byte header) for read-only query commands. */
static struct { ULONG Command, Size; UCHAR Bytes[512]; } ReplyPayload[4];
static ULONG ReplyPayloadCount;
static BOOLEAN TxHold[2], TxSilent[2];
static UCHAR TxStatus[2];
static BOOLEAN ScanActive;
static ULONG ScanStart;
VOID (*FwTickHook)(ULONGLONG Now);
static BOOLEAN InHook;

typedef struct _FW_ITEM {
    ULONGLONG Due;
    ULONG Order;
    UCHAR Kind;          /* 1 reply, 2 event, 3 beacon, 4 rx, 5 tx completion */
    USHORT Ring, Sequence, Status, Cookie;
    ULONG Id, Padding, Length;
    BOOLEAN Bit24, Bad; /* Bad: RX completion with a nonzero status word (+8) */
    UCHAR Bytes[2048];
} FW_ITEM;
static FW_ITEM Items[96];
static ULONG ItemCount, ItemOrder;

static VOID ModelError(const char *Text) {
    ++ModelErrors;
    ReplayCheck("infra", FALSE, Text);
}
static ULONG RingIndex(USHORT Ring) { return Ring == 24 ? 0 : 1; }

/* ------------------------------------------------------- driver seams */
static VOID FwDeref(PVOID Context) { UNREFERENCED_PARAMETER(Context); }
static BOOLEAN FwQuiesce(PVOID Lease) { UNREFERENCED_PARAMETER(Lease); ++Quiesces; return TRUE; }
static VOID FwFree(PVOID Lease, CEN_DMA *Buffer) {
    UNREFERENCED_PARAMETER(Lease); UNREFERENCED_PARAMETER(Buffer); ++Frees;
}
static VOID FwRelease(PVOID Lease) { UNREFERENCED_PARAMETER(Lease); ++Releases; }
static VOID FwRecovery(PVOID Lease, ULONG Reason, BOOLEAN Capture) {
    UNREFERENCED_PARAMETER(Lease); UNREFERENCED_PARAMETER(Reason);
    ++Recoveries; RecoveryCapture = Capture;
}
ULONGLONG ReplayInterruptTime(void) { return Clock * 10000; }
ULONG ReplayRegisterRead(volatile ULONG *Register) {
    return (PUCHAR)Register == Device.Bus.Bar + Device.Bus.ExecRegister ? Exec : 2;
}
VOID ReplayUnmapIoSpace(PVOID Base, SIZE_T Length) {
    UNREFERENCED_PARAMETER(Base); UNREFERENCED_PARAMETER(Length);
}

USHORT CenGet16(const VOID *P) {
    const UCHAR *p = P;
    return (USHORT)(p[0] | (p[1] << 8));
}
ULONG CenGet32(const VOID *P) {
    const UCHAR *p = P;
    return CenGet16(p) | ((ULONG)CenGet16(p + 2) << 16);
}
static UINT64 FwGet64(const UCHAR *P) { return CenGet32(P) | ((UINT64)CenGet32(P + 4) << 32); }
VOID CenPut16(VOID *P, USHORT V) {
    UCHAR *p = P;
    p[0] = (UCHAR)V;
    p[1] = (UCHAR)(V >> 8);
}
VOID CenPut32(VOID *P, ULONG V) {
    CenPut16(P, (USHORT)V);
    CenPut16((UCHAR *)P + 2, (USHORT)(V >> 16));
}
VOID CenPut64(VOID *P, UINT64 V) {
    CenPut32(P, (ULONG)V);
    CenPut32((UCHAR *)P + 4, (ULONG)(V >> 32));
}
UINT64 CenNow(VOID) { return Clock; }
VOID CenDelay(ULONG Ms) {
    Clock += Ms;
    FwStep();
}
/* Same contract as the production CenHealthy for the Alpha function: exec
 * stage 2 is healthy; anything else records the first-fault registers and
 * faults the session through the production CenFaultAt. */
BOOLEAN CenHealthy(CEN_DEVICE *C) {
    if (C->Faulted || !C->Lease) return FALSE;
    if (Exec != 2) {
        if (!C->FaultCount) {
            C->FaultExec = Exec; C->FaultIpc = 0xBADC0DE2u; C->FaultRegsValid = TRUE;
        }
        CenFaultAt(C, STATUS_DEVICE_HARDWARE_ERROR, 0xfe0001u);
        return FALSE;
    }
    return TRUE;
}
ULONG CenRaw(CEN_DEVICE *C, ULONG Offset) {
    if (C->Faulted) return 0xBADC0DE2u;
    return Offset == C->ExecRegister ? Exec : 2;
}
USHORT CenRawIndex(CEN_DEVICE *C, ULONG A, USHORT R) {
    UNREFERENCED_PARAMETER(C);
    return A < 4 && R < 1024 ? Indices[A][R] : MAXUSHORT;
}
USHORT CenIndex(CEN_DEVICE *C, ULONG A, USHORT R) {
    if (A > 3 || R >= 1024) return (USHORT)CenFaultAt(C, STATUS_INVALID_PARAMETER, 0xfe0002u);
    return Indices[A][R];
}
static VOID CaptureCommands(USHORT Head) {
    while (CommandSeen != Head) {
        USHORT slot = CommandSeen;
        const UCHAR *d = Window + FW_TR_CONTROL(1) + slot * 16;
        const UCHAR *p = Window + FwControlBuffer[1] + slot * 2048;
        ULONG size = CenGet32(d) >> 8;
        if ((CenGet32(d) & 0xff) != 1 || size < 24 || size > 2048 || CenGet16(p + 0x10) != size ||
            FwGet64(d + 4) != FW_DEVICE_ADDRESS + FwControlBuffer[1] + slot * 2048u) {
            ModelError("firmware model: malformed command descriptor");
            size = 24;
        }
        if (CommandCount < RTL_NUMBER_OF(Commands)) {
            FW_COMMAND *c = &Commands[CommandCount++];
            ULONG id = CenGet32(p + 0x14), i, at;
            LONG status = 0;
            RtlZeroMemory(c, sizeof(*c));
            c->Id = id; c->Sequence = CenGet16(p + 0x12); c->Size = (USHORT)size; c->Time = Clock;
            c->ScanActive = ScanActive;
            RtlCopyMemory(c->Bytes, p, size);
            if (id >= 131072 || (id != 0 && id != 1 && id != 2 && id != 6 && id != 7 && id != 9 &&
                                 id != 10 && id != 19 && id != 43 && id != 49 && id != 51 && id != 52 &&
                                 id != 65551 && id != 65537))
                ReplayHex("aci-command", p, size);
            if (id == 0x33) status = 0x187;
            for (i = 0; i < ReplyPolicyCount; ++i)
                if (ReplyPolicy[i].Command == id) status = ReplyPolicy[i].Status;
            if (id == 131072) {
                const FW_CONNECT_SCRIPT *s = &Scripts[ScriptUsed < ScriptCount ? ScriptUsed : ScriptCount - 1];
                ++ScriptUsed;
                status = s->Reply;
                if (status != FW_NONE) {
                    for (i = 0; i < s->EventCount; ++i) {
                        at = s->Events[i].AtMs;
                        FwQueueEvent(at, s->Events[i].Id, s->Events[i].Status);
                        if (s->Events[i].Rx)
                            FwQueueRx(at, s->Events[i].Rx, s->Events[i].RxLength, 0, FALSE);
                    }
                }
            } else if (id == 131073) {
                status = DisconnectReply;
                if (status == 0 && DisconnectEvent) FwQueueEvent(1, DisconnectEvent, 0);
            } else if (id == 65551) {
                ScanActive = TRUE; ScanStart = (ULONG)Clock;
            }
            if (status != FW_NONE && ItemCount < RTL_NUMBER_OF(Items)) {
                FW_ITEM *it = &Items[ItemCount++];
                RtlZeroMemory(it, FIELD_OFFSET(FW_ITEM, Bytes));
                it->Due = Clock; it->Order = ++ItemOrder; it->Kind = 1; it->Ring = 2;
                it->Id = id; it->Sequence = c->Sequence; it->Status = (USHORT)status;
                for (i = 0; i < ReplyPayloadCount; ++i)
                    if (ReplyPayload[i].Command == id) {
                        it->Length = ReplyPayload[i].Size;
                        RtlCopyMemory(it->Bytes, ReplyPayload[i].Bytes, it->Length);
                    }
            }
            if (status == 0 && id == 65551) {
                for (i = 0; i < ApCount; ++i) {
                    FW_ITEM *it = ItemCount < RTL_NUMBER_OF(Items) ? &Items[ItemCount++] : NULL;
                    if (!it) break;
                    RtlZeroMemory(it, FIELD_OFFSET(FW_ITEM, Bytes));
                    it->Due = Clock + 1; it->Order = ++ItemOrder; it->Kind = 3; it->Ring = 4; it->Id = i;
                }
                for (i = 0; i < 8; ++i) FwQueueEvent(2, 0x80000030, 0);
            } else if (status == 0 && id == 65537) {
                FwQueueEvent(1, 0x80000005, 0);
            }
        } else {
            ModelError("firmware model: command transcript bound");
        }
        CommandSeen = (USHORT)((slot + 1) % 64);
        Indices[1][1] = CommandSeen; /* firmware fetched the command */
    }
}
VOID CenPublish(CEN_DEVICE *C, ULONG A, USHORT R, USHORT V) {
    UNREFERENCED_PARAMETER(C);
    if (A > 3 || R >= 1024) { ModelError("firmware model: index publish out of range"); return; }
    Indices[A][R] = V;
    if (A == 3 && R == 1) CaptureCommands(V);
}
VOID CenDoorbell(CEN_DEVICE *C, ULONG R, ULONG V) {
    UNREFERENCED_PARAMETER(V);
    if (C->Faulted) { CenFaultAt(C, STATUS_DEVICE_CONFIGURATION_ERROR, 0xfe0003u); return; }
    ++Doorbells;
    if (R == 0x1004) ++ControlDoorbells;
}
NTSTATUS CenMessage(CEN_DEVICE *C, const VOID *M, USHORT L) {
    const UCHAR *m = M;
    if (!L || L > 512 || !m || !C->Running || !CenHealthy(C)) return STATUS_INVALID_DEVICE_STATE;
    if (RingOpenCount < RTL_NUMBER_OF(RingOpens)) {
        FW_RING_OPEN *o = &RingOpens[RingOpenCount++];
        o->Kind = m[0]; o->Id = CenGet16(m + 4); o->Length = L;
        o->Offset = (ULONG)(FwGet64(m + 8) - FW_DEVICE_ADDRESS);
    }
    if (m[0] == 1 && CenGet16(m + 4) >= 24) ReplayHex("ring-open", m, L);
    return STATUS_SUCCESS;
}

/* ------------------------------------------------------------- model */
static BOOLEAN WriteControl(USHORT Ring, ULONG Id, USHORT Sequence, USHORT Status,
                            const UCHAR *Payload, ULONG Size) {
    USHORT slot = Producer[Ring];
    UCHAR *d = Window + FW_TR_CONTROL(Ring) + slot * 16;
    UCHAR *p = Window + FwControlBuffer[Ring] + slot * 2048;
    if (CenGet32(d) != (1u | (2048u << 8)) || (d[15] & 4) ||
        FwGet64(d + 4) != FW_DEVICE_ADDRESS + FwControlBuffer[Ring] + slot * 2048u || Size + 24 > 2048) {
        return FALSE; /* host has not posted this slot yet */
    }
    RtlZeroMemory(p, 2048);
    CenPut16(p + 14, Status);
    CenPut16(p + 16, (USHORT)(Size + 24));
    CenPut16(p + 18, Sequence);
    CenPut32(p + 20, Id);
    if (Size) RtlCopyMemory(p + 24, Payload, Size);
    d[15] |= 4;
    Producer[Ring] = (USHORT)((slot + 1) % FwControlSlots[Ring]);
    if (Ring == 3) ReplayHex("aci-event", p, 24);
    return TRUE;
}
static ULONG BuildFrame(const FW_AP *Ap, UCHAR *F) {
    ULONG n = 0, i;
    static const UCHAR rates[] = {0x8c, 0x12, 0x98, 0x24, 0xb0, 0x48, 0x60, 0x6c};
    RtlZeroMemory(F, 256);
    F[0] = Ap->Probe ? 0x50 : 0x80;
    for (i = 0; i < 6; ++i) F[4 + i] = Ap->Probe ? Device.Address[i] : 0xff;
    RtlCopyMemory(F + 10, Ap->Bssid, 6); RtlCopyMemory(F + 16, Ap->Bssid, 6);
    n = 24;
    for (i = 0; i < 8; ++i) F[n + i] = (UCHAR)(0x10 + i); /* timestamp */
    n += 8; F[n++] = 100; F[n++] = 0; F[n++] = Ap->Rsn ? 0x11 : 0x01; F[n++] = 0;
    F[n++] = 0; F[n++] = Ap->SsidLength; RtlCopyMemory(F + n, Ap->Ssid, Ap->SsidLength); n += Ap->SsidLength;
    F[n++] = 1; F[n++] = sizeof(rates); RtlCopyMemory(F + n, rates, sizeof(rates)); n += sizeof(rates);
    F[n++] = 3; F[n++] = 1; F[n++] = Ap->Channel;
    if (Ap->Rsn) {
        static const UCHAR rsn[] = {1, 0, 0, 0x0f, 0xac, 4, 1, 0, 0, 0x0f, 0xac, 4, 1, 0, 0, 0x0f, 0xac, 2};
        F[n++] = 48; F[n++] = sizeof(rsn) + 2;
        RtlCopyMemory(F + n, rsn, sizeof(rsn)); n += sizeof(rsn);
        F[n++] = (UCHAR)Ap->RsnCapabilities; F[n++] = (UCHAR)(Ap->RsnCapabilities >> 8);
    }
    return n;
}
static BOOLEAN DeliverRx(const FW_ITEM *It) {
    USHORT slot = Indices[1][12], head = Indices[0][207];
    UCHAR *d = Window + FW_TR_RX + slot * 16, *c;
    ULONG offset, total = It->Padding + It->Length;
    USHORT cookie;
    if (slot >= FW_RX_SLOTS || head >= FW_RX_SLOTS) { ModelError("firmware model: RX indices out of range"); return TRUE; }
    if (slot == Indices[3][12]) { ++RxNoBuffer; return TRUE; } /* no posted buffer: firmware drops */
    cookie = CenGet16(d + 12);
    offset = (ULONG)(FwGet64(d + 4) - FW_DEVICE_ADDRESS);
    if ((CenGet32(d) & 0xff) != 1 || (CenGet32(d) >> 8) < total || !cookie ||
        offset > sizeof(Window) - 4096) {
        ModelError("firmware model: malformed RX buffer post");
        return TRUE;
    }
    RtlZeroMemory(Window + offset, total);
    RtlCopyMemory(Window + offset + It->Padding, It->Bytes, It->Length);
    /* Footer bit 24 with room for it: an extended prefix whose 16-bit value at
     * +2 is the frame offset (Linux data_rx_frame). Bit 24 with no padding
     * leaves the frame's own bytes there. */
    if (It->Bit24 && It->Padding >= 4) CenPut16(Window + offset + 2, (USHORT)It->Padding);
    c = Window + FW_CR_RX + head * 32;
    RtlZeroMemory(c, 32);
    CenPut32(c, 12u << 16);
    CenPut16(c + 4, cookie);
    CenPut16(c + 6, (USHORT)total);
    CenPut32(c + 12, (It->Padding << 12) | (It->Bit24 ? 1u << 24 : 0));
    if (It->Bad) CenPut32(c + 8, 1);
    Indices[1][12] = (USHORT)((slot + 1u) % FW_RX_SLOTS);
    Indices[0][207] = (USHORT)((head + 1u) % FW_RX_SLOTS);
    return TRUE;
}
static BOOLEAN DeliverTxCompletion(const FW_ITEM *It) {
    USHORT head = Indices[0][192];
    UCHAR *e;
    if (head >= 2048) { ModelError("firmware model: CR192 head out of range"); return TRUE; }
    e = Window + FW_CR_TX + head * 32;
    RtlZeroMemory(e, 32);
    CenPut32(e, ((ULONG)It->Ring << 16) | 0x100u);
    CenPut16(e + 4, It->Cookie);
    CenPut16(e + 9, 1);
    e[12] = (UCHAR)It->Status;
    Indices[0][192] = (USHORT)((head + 1) % 2048);
    ReplayHex("cr192-completion", e, 32);
    return TRUE;
}
static VOID ScanTx(USHORT Ring) {
    ULONG base = Ring == 24 ? FW_TR_EAPOL : FW_TR_DATA, r = RingIndex(Ring);
    ULONG slots = Ring == 24 ? FW_EAPOL_SLOTS : FW_TX_SLOTS;
    while (!TxHold[r] && Indices[1][Ring] != Indices[3][Ring]) {
        USHORT slot = Indices[1][Ring];
        const UCHAR *d = Window + base + slot * 32;
        FW_TX *t = TxCount < RTL_NUMBER_OF(TxLog) ? &TxLog[TxCount++] : NULL;
        ULONG length = CenGet32(d) >> 8;
        UINT64 offset = FwGet64(d + 4) - FW_DEVICE_ADDRESS;
        if (slot >= slots || Indices[3][Ring] >= slots) { ModelError("firmware model: TX indices out of range"); return; }
        if (!t) { ModelError("firmware model: TX transcript bound"); return; }
        RtlZeroMemory(t, sizeof(*t));
        t->Ring = Ring; t->Slot = slot; t->Cookie = CenGet16(d + 12); t->Length = length; t->Time = Clock;
        RtlCopyMemory(t->Descriptor, d, 32);
        t->Valid = length >= 14 && length <= 2048 && offset < sizeof(Window) && offset + length <= sizeof(Window);
        if (t->Valid) RtlCopyMemory(t->Bytes, Window + offset, length);
        ReplayHex(Ring == 24 ? "tr24-descriptor" : "tr25-descriptor", d, 32);
        if (t->Valid) ReplayHex(Ring == 24 ? "tr24-frame" : "tr25-frame", t->Bytes, length);
        Indices[1][Ring] = (USHORT)((slot + 1u) % slots);
        if (!TxSilent[r] && ItemCount < RTL_NUMBER_OF(Items)) {
            FW_ITEM *it = &Items[ItemCount++];
            RtlZeroMemory(it, FIELD_OFFSET(FW_ITEM, Bytes));
            it->Due = Clock + 1; it->Order = ++ItemOrder; it->Kind = 5; it->Ring = Ring;
            it->Cookie = t->Cookie; it->Status = TxStatus[r];
        }
    }
}
VOID FwStep(void) {
    for (;;) {
        ULONG i, best = MAXULONG;
        BOOLEAN done = TRUE;
        for (i = 0; i < ItemCount; ++i)
            if (Items[i].Due <= Clock && (best == MAXULONG || Items[i].Due < Items[best].Due ||
                                          (Items[i].Due == Items[best].Due && Items[i].Order < Items[best].Order)))
                best = i;
        if (best == MAXULONG) break;
        {
            FW_ITEM *it = &Items[best];
            switch (it->Kind) {
            case 1: done = WriteControl(2, it->Id, it->Sequence, it->Status, it->Length ? it->Bytes : NULL, it->Length); break;
            case 2:
                done = WriteControl(3, it->Id, 0, it->Status, NULL, 0);
                if (done && it->Id == 0x80000005) ScanActive = FALSE;
                break;
            case 3: {
                UCHAR frame[256], payload[96 + 256];
                ULONG n = BuildFrame(&Aps[it->Id], frame);
                RtlZeroMemory(payload, sizeof(payload));
                payload[0x16] = (UCHAR)-48; payload[0x17] = (UCHAR)-60;
                RtlCopyMemory(payload + 96, frame, n);
                done = WriteControl(4, 0, 0, 0, payload, 96 + n);
                break;
            }
            case 4: done = DeliverRx(it); break;
            case 5: done = DeliverTxCompletion(it); break;
            default: break;
            }
            if (!done) break; /* ring not posted yet: retry on a later step */
            Items[best] = Items[--ItemCount];
        }
    }
    ScanTx(24);
    ScanTx(25);
    if (FwTickHook && !InHook) {
        InHook = TRUE;
        FwTickHook(Clock);
        InHook = FALSE;
    }
}
VOID FwAdvance(ULONG Ms) {
    while (Ms--) { ++Clock; FwStep(); }
}
ULONGLONG FwNow(void) { return Clock; }
VOID FwQueueEvent(ULONG DelayMs, ULONG Id, USHORT Status) {
    FW_ITEM *it;
    if (ItemCount >= RTL_NUMBER_OF(Items)) { ModelError("firmware model: event queue bound"); return; }
    it = &Items[ItemCount++];
    RtlZeroMemory(it, FIELD_OFFSET(FW_ITEM, Bytes));
    it->Due = Clock + DelayMs; it->Order = ++ItemOrder; it->Kind = 2; it->Ring = 3;
    it->Id = Id; it->Status = Status;
}
VOID FwQueueRx(ULONG DelayMs, const UCHAR *Frame, ULONG Length, ULONG Padding, BOOLEAN Bit24) {
    FW_ITEM *it;
    if (ItemCount >= RTL_NUMBER_OF(Items) || Length > sizeof(it->Bytes) || Padding > 15) {
        ModelError("firmware model: RX queue bound");
        return;
    }
    it = &Items[ItemCount++];
    RtlZeroMemory(it, FIELD_OFFSET(FW_ITEM, Bytes));
    it->Due = Clock + DelayMs; it->Order = ++ItemOrder; it->Kind = 4;
    it->Padding = Padding; it->Bit24 = Bit24; it->Length = Length;
    RtlCopyMemory(it->Bytes, Frame, Length);
}
VOID FwReset(void) {
    RtlZeroMemory(&Device, sizeof(Device));
    RtlZeroMemory(Window, sizeof(Window));
    RtlZeroMemory(Indices, sizeof(Indices));
    RtlZeroMemory(Producer, sizeof(Producer));
    Clock = 100;
    CommandCount = CommandSeen = TxCount = RingOpenCount = ItemCount = ItemOrder = 0;
    Recoveries = Quiesces = Frees = Releases = ModelErrors = RxNoBuffer = Doorbells = ControlDoorbells = 0;
    RecoveryCapture = FALSE;
    Exec = 2;
    ScriptCount = 1; ScriptUsed = 0; ScriptDefault = TRUE;
    RtlZeroMemory(Scripts, sizeof(Scripts));
    Scripts[0].Reply = 0; Scripts[0].EventCount = 1;
    Scripts[0].Events[0].AtMs = 5; Scripts[0].Events[0].Id = 0x80000001;
    DisconnectReply = 0; DisconnectEvent = 0x80000003;
    ReplyPolicyCount = 0; ReplyPayloadCount = 0;
    TxHold[0] = TxHold[1] = TxSilent[0] = TxSilent[1] = FALSE;
    TxStatus[0] = TxStatus[1] = 0;
    ScanActive = FALSE; ScanStart = 0;
    FwTickHook = NULL;
}
static UCHAR ContextMemory[0x1000];
struct _WIFI_DEVICE *FwDevice(void) { return &Device; }
VOID FwBind(PVOID DeviceHandle, PVOID Lock, PVOID Timer) {
    static const UCHAR address[6] = {0x02, 0x11, 0x22, 0x33, 0x44, 0x55};
    Device.Bus.Device = (WDFDEVICE)DeviceHandle;
    Device.Bus.Lock = (WDFWAITLOCK)Lock;
    Device.Timer = (WDFTIMER)Timer;
    Device.Stopping = 1; /* WifiAddSteps: stopped until D0 entry */
    KeInitializeSpinLock(&Device.QueueLock);
    KeInitializeSpinLock(&Device.DataLock);
    CenFifoInitialize(&Device.Tx);
    CenFifoInitialize(&Device.Rx);
    RtlCopyMemory(Device.Address, address, 6);
    Device.Country[0] = 'U'; Device.Country[1] = 'S'; Device.Country[2] = 1;
    Device.CountryValid = TRUE; Device.CountryPinned = TRUE;
    Device.CountrySource = APPLE_WIFI_COUNTRY_SRC_REGISTRY;
    Device.Bus.Lease = &Device;
    Device.Bus.Function = CEN_ALPHA;
    Device.Bus.Bar = (PUCHAR)(ULONG_PTR)0xb80200000ULL;
    Device.Bus.BarLength = 0x4000;
    Device.Bus.ExecRegister = 8;
    Device.Bus.IpcRegister = 12;
    Device.Bus.Window.Va = Window;
    Device.Bus.Window.DeviceAddress = FW_DEVICE_ADDRESS;
    Device.Bus.Window.Length = sizeof(Window);
    Device.Bus.Window.Token = (PVOID)1;
    Device.Bus.Context.Token = (PVOID)2;
    /* Production checks Context.Va before taking the NetAdapterCx fast paths
     * (WifiAdvanceTx/Rx post and drain the data rings directly). The model
     * keeps the ring indices in Indices[] (CenIndex/CenRawIndex/CenPublish
     * above), so the context only has to exist for those paths to run as they
     * do on hardware. */
    Device.Bus.Context.Va = ContextMemory;
    Device.Bus.Context.Length = sizeof(ContextMemory);
    Device.Bus.Platform.Header.Size = sizeof(CEN_PLATFORM_INTERFACE);
    Device.Bus.Platform.Header.Version = CEN_PLATFORM_VERSION;
    Device.Bus.Platform.Header.InterfaceDereference = FwDeref;
    Device.Bus.Platform.Quiesce = FwQuiesce;
    Device.Bus.Platform.Free = FwFree;
    Device.Bus.Platform.Release = FwRelease;
    Device.Bus.Platform.RequestRecovery = FwRecovery;
    Device.Bus.Published = TRUE;
    Device.Bus.Running = TRUE; /* CenStart completed (not modelled) */
    /* WifiPrepare loads the registry tunables before the capabilities; the
     * fake registry has none, so this is the shipping defaults. */
    WifiTuneLoad(&Device);
}
/* Production radio start against the firmware model. WifiEnter itself is not
 * run: CenStart's register handshake is outside this model. */
NTSTATUS FwRadioStart(void) { return WifiRadioStart(&Device); }
VOID FwSetAps(const FW_AP *A, ULONG Count) {
    ApCount = Count > RTL_NUMBER_OF(Aps) ? RTL_NUMBER_OF(Aps) : Count;
    RtlCopyMemory(Aps, A, ApCount * sizeof(*A));
}
/* The first script a scenario sets replaces FwReset's default (status-0 reply
 * and association); it must not queue behind it, or the scenario's first
 * connect would run the default instead of the script under test. Later calls
 * queue, and once every queued script has been used the next call starts a
 * new queue. */
VOID FwSetConnectScript(const FW_CONNECT_SCRIPT *S) {
    if (ScriptDefault || ScriptUsed >= ScriptCount) { ScriptCount = 0; ScriptUsed = 0; ScriptDefault = FALSE; }
    if (ScriptCount < RTL_NUMBER_OF(Scripts)) Scripts[ScriptCount++] = *S;
}
VOID FwSetReply(ULONG Command, LONG Status) {
    ULONG i;
    for (i = 0; i < ReplyPolicyCount; ++i)
        if (ReplyPolicy[i].Command == Command) { ReplyPolicy[i].Status = Status; return; }
    if (ReplyPolicyCount < RTL_NUMBER_OF(ReplyPolicy)) {
        ReplyPolicy[ReplyPolicyCount].Command = Command;
        ReplyPolicy[ReplyPolicyCount++].Status = Status;
    }
}
VOID FwSetReplyPayload(ULONG Command, const UCHAR *Payload, ULONG Size) {
    if (ReplyPayloadCount < RTL_NUMBER_OF(ReplyPayload) && Size <= sizeof(ReplyPayload[0].Bytes)) {
        ReplyPayload[ReplyPayloadCount].Command = Command;
        ReplyPayload[ReplyPayloadCount].Size = Size;
        RtlCopyMemory(ReplyPayload[ReplyPayloadCount++].Bytes, Payload, Size);
    }
}
VOID FwQueueRxBad(ULONG DelayMs) {
    UCHAR frame[14] = {0};
    FwQueueRx(DelayMs, frame, sizeof(frame), 0, FALSE);
    if (ItemCount) Items[ItemCount - 1].Bad = TRUE;
}
VOID FwSetDisconnect(LONG ReplyStatus, ULONG EventId) { DisconnectReply = ReplyStatus; DisconnectEvent = EventId; }
VOID FwSetTxHold(USHORT Ring, BOOLEAN Hold) { TxHold[RingIndex(Ring)] = Hold; }
VOID FwSetTxStatus(USHORT Ring, UCHAR Status) { TxStatus[RingIndex(Ring)] = Status; }
VOID FwSetTxSilent(USHORT Ring, BOOLEAN Silent) { TxSilent[RingIndex(Ring)] = Silent; }
VOID FwSetExec(ULONG Value) { Exec = Value; }
ULONG FwCommandCount(void) { return CommandCount; }
const FW_COMMAND *FwCommand(ULONG I) { return I < CommandCount ? &Commands[I] : NULL; }
ULONG FwCountCommand(ULONG Id) {
    ULONG i, n = 0;
    for (i = 0; i < CommandCount; ++i) n += Commands[i].Id == Id;
    return n;
}
LONG FwFindCommand(ULONG Id, ULONG From) {
    ULONG i;
    for (i = From; i < CommandCount; ++i) if (Commands[i].Id == Id) return (LONG)i;
    return -1;
}
ULONG FwTxCount(void) { return TxCount; }
const FW_TX *FwTx(ULONG I) { return I < TxCount ? &TxLog[I] : NULL; }
ULONG FwRingOpenCount(void) { return RingOpenCount; }
const FW_RING_OPEN *FwRingOpen(ULONG I) { return I < RingOpenCount ? &RingOpens[I] : NULL; }
ULONG FwRecoveryRequests(void) { return Recoveries; }
BOOLEAN FwRecoveryCapture(void) { return RecoveryCapture; }
ULONG FwQuiesceCalls(void) { return Quiesces; }
ULONG FwModelErrors(void) { return ModelErrors; }
ULONG FwRxNoBuffer(void) { return RxNoBuffer; }
ULONG FwPendingItems(void) { return ItemCount; }
BOOLEAN FwScanActiveInFirmware(void) { return ScanActive; }
ULONG FwScanStartTime(void) { return ScanStart; }
const UCHAR *FwWindow(void) { return Window; }
SIZE_T FwWindowSize(void) { return sizeof(Window); }
const UCHAR *FwDeviceBytes(void) { return (const UCHAR *)&Device; }
SIZE_T FwDeviceSize(void) { return sizeof(Device); }
BOOLEAN FwFaulted(void) { return Device.Bus.Faulted; }
BOOLEAN FwReady(void) { return Device.Ready; }
VOID FwSetReady(BOOLEAN Ready) { Device.Ready = Ready; }
VOID FwSetStopping(LONG Stopping) { InterlockedExchange(&Device.Stopping, Stopping); }
ULONG FwControlDoorbells(void) { return ControlDoorbells; }
