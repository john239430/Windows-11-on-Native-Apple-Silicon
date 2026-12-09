/* SPDX-License-Identifier: MIT */
/* The Windows side of the native-connect replay: KMDF, WiFiCx and
 * NetAdapterCx function tables, kernel imports, the bump pool, registry
 * capture, a fake WiFiCx command channel and NetAdapterCx packet rings. Every
 * table slot not implemented here is a generated trap (traps.S) that fails the
 * run with the table and index instead of jumping to NULL. Signatures are
 * checked against the WDK PFN typedefs at compile time. */
#include <ntddk.h>
#include <wdf.h>
#include <netadaptercx.h>
#include <wificx.h>
#include <net/virtualaddress.h>
#include "native.h"

template <class A, class B> struct Same { static const bool Value = false; };
template <class A> struct Same<A, A> { static const bool Value = true; };
#define INSTALL(Table, Index, Pfn, Function)                                              \
    do {                                                                                  \
        static_assert(Same<decltype(&Function), Pfn>::Value, #Function " signature");     \
        Table[Index] = (void (*)(void))(Function);                                        \
    } while (0)

extern "C" {
ULONGLONG ReplaySemihost(ULONGLONG, const void *);
extern const PVOID ReplayWdfTraps[];
extern const ULONG ReplayWdfTrapCount;
extern const PVOID ReplayWifiTraps[];
extern const ULONG ReplayWifiTrapCount;
extern const PVOID ReplayNetTraps[];
extern const ULONG ReplayNetTrapCount;

static WDFFUNC WdfTable[WdfFunctionTableNumEntries];
const WDFFUNC *WdfFunctions_01033 = WdfTable;
PWDF_DRIVER_GLOBALS WdfDriverGlobals;
BOOLEAN WdfClientVersionHigherThanFramework;
ULONG WdfStructureCount;
WDF_STRUCT_INFO WdfStructures;
ULONG WdfFunctionCount = WdfFunctionTableNumEntries;
WIFIFUNC WifiFunctions[WifiFunctionTableNumEntries];
PWIFI_DRIVER_GLOBALS WifiDriverGlobals;
NETFUNC NetFunctions[NetFunctionTableNumEntries];
PNET_DRIVER_GLOBALS NetDriverGlobals;
BOOLEAN NetClientVersionHigherThanFramework;
ULONG NetStructureCount;
ULONG NetFunctionCount = NetFunctionTableNumEntries;
ULONGLONG __security_cookie = 0xfeedface12345678ULL;

/* Production entry points that are not declared in a shared header. */
EVT_WDF_TIMER WifiTimer;
EVT_WDF_DEVICE_D0_EXIT WifiExit;
EVT_WDF_DEVICE_RELEASE_HARDWARE WifiRelease;
EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL WifiIoctl;
NTSTATUS WifiCxInitialize(struct _WIFI_DEVICE *W, WDFDEVICE Device);
NTSTATUS WifiCxSetCapabilities(struct _WIFI_DEVICE *W);
}

/* ------------------------------------------------------------ reporting */
static ULONG Failures, Checks;
static char Line[16384];
extern "C" VOID ReplayPrint(const char *Text) { ReplaySemihost(4, Text); }
extern "C" VOID ReplayPrintHex32(ULONG Value) {
    static const char digits[] = "0123456789abcdef";
    char s[11] = {'0', 'x'};
    for (int i = 0; i < 8; ++i) s[2 + i] = digits[(Value >> (28 - 4 * i)) & 15];
    s[10] = 0;
    ReplayPrint(s);
}
extern "C" VOID ReplayCheck(const char *Id, BOOLEAN Yes, const char *Name) {
    ++Checks;
    ReplayPrint(Yes ? "PASS " : "FAIL ");
    ReplayPrint(Id);
    ReplayPrint(" ");
    ReplayPrint(Name);
    ReplayPrint("\n");
    if (!Yes) ++Failures;
}
extern "C" VOID ReplayNote(const char *Text) {
    ReplayPrint("NOTE ");
    ReplayPrint(Text);
    ReplayPrint("\n");
}
extern "C" VOID ReplayHex(const char *Name, const UCHAR *Data, ULONG Size) {
    static const char digits[] = "0123456789abcdef";
    ULONG n = 0;
    ReplayPrint("WIRE ");
    ReplayPrint(Name);
    ReplayPrint(" ");
    for (ULONG i = 0; i < Size; ++i) {
        Line[n++] = digits[Data[i] >> 4];
        Line[n++] = digits[Data[i] & 15];
        if (n >= sizeof(Line) - 2) {
            Line[n] = 0;
            ReplayPrint(Line);
            n = 0;
        }
    }
    if (!Size) Line[n++] = '-';
    Line[n++] = '\n';
    Line[n] = 0;
    ReplayPrint(Line);
}
extern "C" VOID ReplayExit(void) {
    ULONGLONG value[2] = {0x20026, Failures ? 1ULL : 0ULL};
    ReplayPrint(Failures ? "RESULT FAIL\n" : "RESULT PASS\n");
    ReplaySemihost(0x20, value);
}
extern "C" VOID ReplayFatal(const char *Text) {
    ReplayCheck("infra", FALSE, Text);
    ReplayExit();
}
extern "C" void ReplayUnexpectedRuntime(void) { ReplayFatal("unexpected runtime exception or cookie failure"); }
extern "C" void ReplayException(ULONGLONG Vector, ULONGLONG Esr, ULONGLONG Elr, ULONGLONG Far, ULONGLONG Lr) {
    ReplayPrint("FAIL infra CPU exception vector ");
    ReplayPrintHex32((ULONG)Vector);
    ReplayPrint(" esr ");
    ReplayPrintHex32((ULONG)Esr);
    ReplayPrint(" elr ");
    ReplayPrintHex32((ULONG)(Elr >> 32));
    ReplayPrintHex32((ULONG)Elr);
    ReplayPrint(" far ");
    ReplayPrintHex32((ULONG)(Far >> 32));
    ReplayPrintHex32((ULONG)Far);
    ReplayPrint(" lr ");
    ReplayPrintHex32((ULONG)(Lr >> 32));
    ReplayPrintHex32((ULONG)Lr);
    ReplayPrint("\n");
    ++Failures;
    ReplayExit();
}
extern "C" void ReplayTrapTable(ULONG Table, ULONG Index) {
    static const char *names[] = {"WdfFunctions", "WifiFunctions", "NetFunctions"};
    ReplayPrint("FAIL infra unshimmed ");
    ReplayPrint(Table < 3 ? names[Table] : "?");
    ReplayPrint(" index ");
    ReplayPrintHex32(Index);
    ReplayPrint("\n");
    ++Failures;
    ReplayExit();
}
extern "C" void ReplayTrapSymbol(const char *Name) {
    ReplayPrint("FAIL infra unshimmed import called: ");
    ReplayPrint(Name);
    ReplayPrint("\n");
    ++Failures;
    ReplayExit();
}

/* ------------------------------------------------------------ C runtime */
extern "C" void *memset(void *P, int V, size_t N) {
    UCHAR *p = (UCHAR *)P;
    UCHAR b = (UCHAR)V;
    while (N && ((ULONG_PTR)p & 7)) { *p++ = b; --N; }
    ULONGLONG w = 0x0101010101010101ULL * b;
    while (N >= 8) { *(volatile ULONGLONG *)p = w; p += 8; N -= 8; }
    while (N--) *(volatile UCHAR *)p++ = b;
    return P;
}
extern "C" void *memcpy(void *D, const void *S, size_t N) {
    UCHAR *d = (UCHAR *)D;
    const UCHAR *s = (const UCHAR *)S;
    if (!(((ULONG_PTR)d | (ULONG_PTR)s) & 7))
        while (N >= 8) { *(ULONGLONG *)d = *(const ULONGLONG *)s; d += 8; s += 8; N -= 8; }
    while (N--) *d++ = *s++;
    return D;
}
extern "C" void *memmove(void *D, const void *S, size_t N) {
    UCHAR *d = (UCHAR *)D;
    const UCHAR *s = (const UCHAR *)S;
    if (d <= s || d >= s + N) return memcpy(D, S, N);
    while (N--) d[N] = s[N];
    return D;
}
extern "C" int memcmp(const void *A, const void *B, size_t N) {
    const UCHAR *a = (const UCHAR *)A, *b = (const UCHAR *)B;
    for (; N--; ++a, ++b)
        if (*a != *b) return *a - *b;
    return 0;
}

/* ------------------------------------------------------------ pool */
static __declspec(align(16)) UCHAR Pool[0x800000];
static SIZE_T PoolTop;
static PVOID Allocations[8192];
static ULONG AllocCount, LiveAlloc, BadFree;
static PVOID NTAPI Alloc(POOL_FLAGS F, SIZE_T N, ULONG T) {
    UNREFERENCED_PARAMETER(F);
    UNREFERENCED_PARAMETER(T);
    N = (N + 15) & ~(SIZE_T)15;
    if (N > sizeof(Pool) - PoolTop || AllocCount >= RTL_NUMBER_OF(Allocations)) {
        ReplayCheck("infra", FALSE, "bump pool exhausted");
        return NULL;
    }
    PVOID p = Pool + PoolTop;
    PoolTop += N;
    memset(p, 0, N);
    Allocations[AllocCount++] = p;
    ++LiveAlloc;
    return p;
}
static VOID NTAPI Free(PVOID P, ULONG T) {
    UNREFERENCED_PARAMETER(T);
    for (ULONG i = 0; i < AllocCount; ++i)
        if (Allocations[i] == P) {
            Allocations[i] = NULL;
            --LiveAlloc;
            return; /* bytes stay as the driver left them: residue scans see them */
        }
    ++BadFree;
}
extern "C" VOID PoolReset(void) {
    memset(Pool, 0, PoolTop);
    PoolTop = 0;
    AllocCount = LiveAlloc = 0;
}
extern "C" ULONG PoolLive(void) { return LiveAlloc; }
extern "C" ULONG PoolBadFrees(void) { return BadFree; }
extern "C" const UCHAR *PoolBase(void) { return Pool; }
extern "C" SIZE_T PoolUsed(void) { return PoolTop; }

/* ------------------------------------------------------------ kernel imports */
static KIRQL Irql = PASSIVE_LEVEL;
static ULONG ShimErrors, DeletedTouches, StoppedTouches, WaitLocksHeld, Thread;
static ULONG HeldBy[2];
static VOID ShimError(const char *Text) {
    ++ShimErrors;
    ReplayCheck("infra", FALSE, Text);
}
static KIRQL NTAPI KeRaise(PKSPIN_LOCK Lock) {
    if (*Lock) ShimError("spin lock acquired while held (deadlock)");
    *Lock = 1;
    KIRQL old = Irql;
    Irql = DISPATCH_LEVEL;
    return old;
}
static VOID NTAPI KeRelease(PKSPIN_LOCK Lock, KIRQL Old) {
    if (!*Lock) ShimError("spin lock released while not held");
    *Lock = 0;
    Irql = Old;
}
static KIRQL NTAPI KeIrql(VOID) { return Irql; }
static VOID NTAPI KeInitLock(PKSPIN_LOCK Lock) { *Lock = 0; }
static NTSTATUS NTAPI FlushKey(HANDLE Key);
static SIZE_T NTAPI Compare(const VOID *A, const VOID *B, SIZE_T N) {
    SIZE_T i;
    for (i = 0; i < N && ((const UCHAR *)A)[i] == ((const UCHAR *)B)[i]; ++i) {
    }
    return i;
}
extern "C" {
PVOID(NTAPI *__imp_ExAllocatePool2)(POOL_FLAGS, SIZE_T, ULONG) = Alloc;
VOID(NTAPI *__imp_ExFreePoolWithTag)(PVOID, ULONG) = Free;
KIRQL(NTAPI *__imp_KeAcquireSpinLockRaiseToDpc)(PKSPIN_LOCK) = KeRaise;
VOID(NTAPI *__imp_KeReleaseSpinLock)(PKSPIN_LOCK, KIRQL) = KeRelease;
KIRQL(NTAPI *__imp_KeGetCurrentIrql)(VOID) = KeIrql;
VOID(NTAPI *__imp_KeInitializeSpinLock)(PKSPIN_LOCK) = KeInitLock;
NTSTATUS(NTAPI *__imp_ZwFlushKey)(HANDLE) = FlushKey;
SIZE_T(NTAPI *__imp_RtlCompareMemory)(const VOID *, const VOID *, SIZE_T) = Compare;
}

/* ------------------------------------------------------------ objects */
enum : ULONG { OBJ_MAGIC = 0x314a424fu };
enum Kind : ULONG {
    KDevice = 1, KTimer, KWorkItem, KWaitLock, KMemory, KKey, KAdapter, KAdapterInit,
    KTxQueue, KRxQueue, KQueueInit, KIoQueue, KIoRequest
};
struct FakeObject {
    ULONG Magic, Kind;
    const char *TypeName;
    PVOID Context;
    FakeObject *Parent;
    BOOLEAN Deleted, Armed, Queued, Started, Stopped, Held, Receive;
    ULONG Owner;
    LONG Refs;
    PVOID Buffer;
    SIZE_T Length;
    PFN_WDF_WORKITEM WorkFunc;
    PFN_WDF_OBJECT_CONTEXT_CLEANUP Cleanup;
    NET_PACKET_QUEUE_CONFIG Queue;
};
static FakeObject Objects[4096];
static ULONG ObjectCount;
static __declspec(align(16)) UCHAR ContextArena[0x10000];
static SIZE_T ContextTop;
static FakeObject *Device, *BusLock, *Timer, *Worker, *Adapter, *TxQueue, *RxQueue, *IoQueue;
static PFN_WIFI_DEVICE_SEND_COMMAND SendCommand;
static PFN_WIFI_DEVICE_CREATE_ADAPTER CreateAdapter;
static NET_ADAPTER_DATAPATH_CALLBACKS Datapath;
static ULONG OpenKeys, WorkerRuns, LinkStates, LastLinkState;
static ULONG64 LastTxSpeed, LastRxSpeed;
static WIFI_STATION_CAPABILITIES StationCaps;
static WIFI_DEVICE_CAPABILITIES DeviceCaps;
static BOOLEAN StationCapsSet, DeviceCapsSet;
extern "C" VOID (*OsIndicationHook)(USHORT Id, const UCHAR *Message, ULONG Length) = NULL;

static FakeObject *NewObject(ULONG Kind, FakeObject *Parent) {
    if (ObjectCount >= RTL_NUMBER_OF(Objects)) {
        ReplayFatal("fake WDF object table exhausted");
        return NULL;
    }
    FakeObject *o = &Objects[ObjectCount++];
    memset(o, 0, sizeof(*o));
    o->Magic = OBJ_MAGIC;
    o->Kind = Kind;
    o->Parent = Parent;
    o->Refs = 1;
    return o;
}
static PVOID NewContext(const WDF_OBJECT_CONTEXT_TYPE_INFO *Type, const char **Name) {
    if (!Type) return NULL;
    SIZE_T n = (Type->ContextSize + 15) & ~(SIZE_T)15;
    if (n > sizeof(ContextArena) - ContextTop) {
        ReplayFatal("fake WDF context arena exhausted");
        return NULL;
    }
    PVOID p = ContextArena + ContextTop;
    ContextTop += n;
    memset(p, 0, n);
    *Name = Type->ContextName;
    return p;
}
static FakeObject *Obj(PVOID Handle, ULONG Kind, const char *What) {
    FakeObject *o = (FakeObject *)Handle;
    if (!o || o < Objects || o >= Objects + ObjectCount || o->Magic != OBJ_MAGIC ||
        (Kind && o->Kind != Kind)) {
        ShimError(What);
        return NULL;
    }
    if (o->Deleted) {
        ++DeletedTouches;
        ShimError("framework call on a deleted object (boot 44 class)");
    }
    return o;
}
static BOOLEAN Streq(const char *A, const char *B) {
    if (!A || !B) return FALSE;
    while (*A && *A == *B) { ++A; ++B; }
    return *A == *B;
}

/* ------------------------------------------------------------ WDF */
static PVOID GetContext(PWDF_DRIVER_GLOBALS, WDFOBJECT Handle, PCWDF_OBJECT_CONTEXT_TYPE_INFO Type) {
    FakeObject *o = Obj(Handle, 0, "context requested for an unknown handle");
    if (!o) return NULL;
    if (!Type || !Streq(o->TypeName, Type->ContextName)) {
        ShimError("context type mismatch");
        return NULL;
    }
    return o->Context;
}
static VOID ObjectReference(PWDF_DRIVER_GLOBALS, WDFOBJECT Handle, PVOID, LONG, const char *) {
    FakeObject *o = Obj(Handle, 0, "reference of an unknown handle");
    if (o) ++o->Refs;
}
static VOID ObjectDereference(PWDF_DRIVER_GLOBALS, WDFOBJECT Handle, PVOID, LONG, const char *) {
    FakeObject *o = Obj(Handle, 0, "dereference of an unknown handle");
    if (o && --o->Refs < 1) ShimError("object reference count underflow");
}
static VOID ObjectDelete(PWDF_DRIVER_GLOBALS, WDFOBJECT Handle) {
    FakeObject *o = Obj(Handle, 0, "delete of an unknown handle");
    if (!o || o->Deleted) return;
    if (o->Kind == KMemory && o->Buffer) Free(o->Buffer, 0);
    o->Deleted = TRUE;
}
static NTSTATUS WaitLockAcquire(PWDF_DRIVER_GLOBALS, WDFWAITLOCK Lock, PLONGLONG Timeout) {
    UNREFERENCED_PARAMETER(Timeout);
    FakeObject *o = Obj(Lock, KWaitLock, "wait lock handle");
    if (!o) return STATUS_INVALID_HANDLE;
    if (Irql != PASSIVE_LEVEL) ShimError("wait lock acquired above PASSIVE_LEVEL");
    if (o->Held && o->Owner == Thread) ShimError("wait lock acquired by its holder (deadlock)");
    else if (o->Held) ShimError("wait lock contended by a second thread (the rig cannot block)");
    o->Held = TRUE;
    o->Owner = Thread;
    ++WaitLocksHeld;
    ++HeldBy[Thread];
    return STATUS_SUCCESS;
}
static VOID WaitLockRelease(PWDF_DRIVER_GLOBALS, WDFWAITLOCK Lock) {
    FakeObject *o = Obj(Lock, KWaitLock, "wait lock handle");
    if (!o) return;
    if (!o->Held || o->Owner != Thread) ShimError("wait lock released while not held by this thread");
    o->Held = FALSE;
    --WaitLocksHeld;
    if (HeldBy[Thread]) --HeldBy[Thread];
}
static BOOLEAN TimerStart(PWDF_DRIVER_GLOBALS, WDFTIMER T, LONGLONG Due) {
    UNREFERENCED_PARAMETER(Due);
    FakeObject *o = Obj(T, KTimer, "timer handle");
    if (!o) return FALSE;
    BOOLEAN was = o->Armed;
    o->Armed = TRUE;
    return was;
}
static BOOLEAN TimerStop(PWDF_DRIVER_GLOBALS, WDFTIMER T, BOOLEAN Wait) {
    UNREFERENCED_PARAMETER(Wait);
    FakeObject *o = Obj(T, KTimer, "timer handle");
    if (!o) return FALSE;
    BOOLEAN was = o->Armed;
    o->Armed = FALSE;
    return was;
}
static WDFOBJECT TimerParent(PWDF_DRIVER_GLOBALS, WDFTIMER T) {
    FakeObject *o = Obj(T, KTimer, "timer handle");
    return o ? (WDFOBJECT)o->Parent : NULL;
}
static NTSTATUS WorkItemCreate(PWDF_DRIVER_GLOBALS, PWDF_WORKITEM_CONFIG Config, PWDF_OBJECT_ATTRIBUTES Attributes,
                               WDFWORKITEM *Item) {
    if (!Config || !Attributes || !Item || Attributes->ParentObject != (WDFOBJECT)Device) {
        ShimError("work item must be parented to the device");
        return STATUS_INVALID_PARAMETER;
    }
    FakeObject *o = NewObject(KWorkItem, Device);
    o->WorkFunc = Config->EvtWorkItemFunc;
    Worker = o;
    *Item = (WDFWORKITEM)o;
    return STATUS_SUCCESS;
}
static VOID WorkItemEnqueue(PWDF_DRIVER_GLOBALS, WDFWORKITEM Item) {
    FakeObject *o = Obj(Item, KWorkItem, "work item handle");
    if (o) o->Queued = TRUE;
}
static VOID WorkItemFlush(PWDF_DRIVER_GLOBALS, WDFWORKITEM Item) {
    FakeObject *o = Obj(Item, KWorkItem, "work item handle");
    for (ULONG n = 0; o && o->Queued && n < 64; ++n) {
        o->Queued = FALSE;
        ++WorkerRuns;
        o->WorkFunc((WDFWORKITEM)o);
    }
}
static WDFOBJECT WorkItemParent(PWDF_DRIVER_GLOBALS, WDFWORKITEM Item) {
    FakeObject *o = Obj(Item, KWorkItem, "work item handle");
    return o ? (WDFOBJECT)o->Parent : NULL;
}
static NTSTATUS MemoryCreate(PWDF_DRIVER_GLOBALS, PWDF_OBJECT_ATTRIBUTES Attributes, POOL_TYPE PoolType, ULONG Tag,
                             size_t Size, WDFMEMORY *Memory, PVOID *Buffer) {
    UNREFERENCED_PARAMETER(Attributes);
    UNREFERENCED_PARAMETER(PoolType);
    if (!Size || !Memory) return STATUS_INVALID_PARAMETER;
    PVOID p = Alloc(POOL_FLAG_NON_PAGED, Size, Tag);
    if (!p) return STATUS_INSUFFICIENT_RESOURCES;
    FakeObject *o = NewObject(KMemory, NULL);
    o->Buffer = p;
    o->Length = Size;
    *Memory = (WDFMEMORY)o;
    if (Buffer) *Buffer = p;
    return STATUS_SUCCESS;
}
static PVOID MemoryGetBuffer(PWDF_DRIVER_GLOBALS, WDFMEMORY Memory, size_t *Size) {
    FakeObject *o = Obj(Memory, KMemory, "memory handle");
    if (Size) *Size = o ? o->Length : 0;
    return o ? o->Buffer : NULL;
}

/* Registry: every value written is captured as a record. */
static OS_RECORD Records[768];
static ULONG RecordCount, RecordSeq, RecordViolations, RunViolations;
static char RunViolationName[64];
static struct { char Name[64]; ULONG Type, Length; } Shapes[64];
static ULONG ShapeCount;
static char ShapeBad[64];
static NTSTATUS OpenRegistryKey(PWDF_DRIVER_GLOBALS, WDFDEVICE Dev, ULONG KeyType, ACCESS_MASK Access,
                                PWDF_OBJECT_ATTRIBUTES Attributes, WDFKEY *Key) {
    UNREFERENCED_PARAMETER(KeyType);
    UNREFERENCED_PARAMETER(Access);
    UNREFERENCED_PARAMETER(Attributes);
    if (!Obj(Dev, KDevice, "registry key for a non-device handle")) return STATUS_INVALID_HANDLE;
    if (Irql != PASSIVE_LEVEL) ShimError("registry key opened above PASSIVE_LEVEL");
    FakeObject *o = NewObject(KKey, Device);
    ++OpenKeys;
    *Key = (WDFKEY)o;
    return STATUS_SUCCESS;
}
static NTSTATUS AssignValue(PWDF_DRIVER_GLOBALS, WDFKEY Key, PCUNICODE_STRING Name, ULONG Type, ULONG Length,
                            PVOID Value) {
    if (!Obj(Key, KKey, "registry write on a non-key handle")) return STATUS_INVALID_HANDLE;
    if (RecordCount >= RTL_NUMBER_OF(Records)) {
        ShimError("registry capture bound");
        return STATUS_SUCCESS;
    }
    OS_RECORD *r = &Records[RecordCount++];
    memset(r, 0, sizeof(*r));
    ULONG i, n = Name ? Name->Length / 2 : 0;
    for (i = 0; i < n && i < sizeof(r->Name) - 1; ++i) r->Name[i] = (char)Name->Buffer[i];
    r->Type = Type;
    r->Length = Length;
    r->Seq = ++RecordSeq;
    r->LockHeld = HeldBy[Thread] != 0;
    r->Raised = Irql != PASSIVE_LEVEL;
    if (r->LockHeld || r->Raised) {
        ++RecordViolations;
        if (!RunViolations++) memcpy(RunViolationName, r->Name, sizeof(RunViolationName));
    }
    if (Length > sizeof(r->Bytes)) ShimError("registry record larger than the capture slot");
    memcpy(r->Bytes, Value, Length < sizeof(r->Bytes) ? Length : sizeof(r->Bytes));
    char kind[80] = "registry-";
    for (i = 0; r->Name[i] && i < 64; ++i) kind[9 + i] = r->Name[i];
    kind[9 + i] = 0;
    ReplayHex(kind, r->Bytes, Length < sizeof(r->Bytes) ? Length : sizeof(r->Bytes));
    for (i = 0; i < ShapeCount; ++i)
        if (Streq(Shapes[i].Name, r->Name)) break;
    if (i == ShapeCount && ShapeCount < RTL_NUMBER_OF(Shapes)) {
        memcpy(Shapes[i].Name, r->Name, sizeof(r->Name));
        Shapes[i].Type = Type;
        Shapes[i].Length = Length;
        ++ShapeCount;
    } else if (i < ShapeCount && (Shapes[i].Type != Type || Shapes[i].Length != Length) && !ShapeBad[0]) {
        memcpy(ShapeBad, r->Name, sizeof(r->Name));
    }
    if ((Type != REG_BINARY || (Length & 3)) && !ShapeBad[0]) memcpy(ShapeBad, r->Name, sizeof(r->Name));
    return STATUS_SUCCESS;
}
static HANDLE RegistryHandle(PWDF_DRIVER_GLOBALS, WDFKEY Key) {
    return Obj(Key, KKey, "registry handle") ? (HANDLE)Key : NULL;
}
static NTSTATUS NTAPI FlushKey(HANDLE Key) {
    return Obj(Key, KKey, "ZwFlushKey on a non-key handle") ? STATUS_SUCCESS : STATUS_INVALID_HANDLE;
}
static VOID RegistryClose(PWDF_DRIVER_GLOBALS, WDFKEY Key) {
    FakeObject *o = Obj(Key, KKey, "registry close of a non-key handle");
    if (!o) return;
    o->Deleted = TRUE;
    --OpenKeys;
}
static NTSTATUS QueryULong(PWDF_DRIVER_GLOBALS, WDFKEY Key, PCUNICODE_STRING Name, PULONG Value) {
    UNREFERENCED_PARAMETER(Name);
    UNREFERENCED_PARAMETER(Value);
    Obj(Key, KKey, "registry query on a non-key handle");
    return STATUS_OBJECT_NAME_NOT_FOUND;
}
static NTSTATUS RemoveValue(PWDF_DRIVER_GLOBALS, WDFKEY Key, PCUNICODE_STRING Name) {
    UNREFERENCED_PARAMETER(Name);
    Obj(Key, KKey, "registry remove on a non-key handle");
    return STATUS_SUCCESS;
}

/* Legacy IOCTL queue (diagnostic controls). */
struct IoRequest {
    PVOID In, Out;
    size_t InLength, OutLength;
    BOOLEAN Completed;
    NTSTATUS Status;
    ULONG_PTR Information;
};
static IoRequest CurrentIo;
static WDFDEVICE QueueDevice(PWDF_DRIVER_GLOBALS, WDFQUEUE Queue) {
    FakeObject *o = Obj(Queue, KIoQueue, "I/O queue handle");
    return o ? (WDFDEVICE)o->Parent : NULL;
}
static NTSTATUS RetrieveInput(PWDF_DRIVER_GLOBALS, WDFREQUEST Request, size_t Minimum, PVOID *Buffer, size_t *Length) {
    if (!Obj(Request, KIoRequest, "request handle")) return STATUS_INVALID_HANDLE;
    if (!CurrentIo.In || CurrentIo.InLength < Minimum) return STATUS_BUFFER_TOO_SMALL;
    *Buffer = CurrentIo.In;
    if (Length) *Length = CurrentIo.InLength;
    return STATUS_SUCCESS;
}
static NTSTATUS RetrieveOutput(PWDF_DRIVER_GLOBALS, WDFREQUEST Request, size_t Minimum, PVOID *Buffer, size_t *Length) {
    if (!Obj(Request, KIoRequest, "request handle")) return STATUS_INVALID_HANDLE;
    if (!CurrentIo.Out || CurrentIo.OutLength < Minimum) return STATUS_BUFFER_TOO_SMALL;
    *Buffer = CurrentIo.Out;
    if (Length) *Length = CurrentIo.OutLength;
    return STATUS_SUCCESS;
}
static VOID CompleteWithInformation(PWDF_DRIVER_GLOBALS, WDFREQUEST Request, NTSTATUS Status, ULONG_PTR Information) {
    if (!Obj(Request, KIoRequest, "request handle")) return;
    if (CurrentIo.Completed) ShimError("I/O request completed twice");
    CurrentIo.Completed = TRUE;
    CurrentIo.Status = Status;
    CurrentIo.Information = Information;
}
static BOOLEAN IsCanceled(PWDF_DRIVER_GLOBALS, WDFREQUEST Request) {
    Obj(Request, KIoRequest, "request handle");
    return FALSE;
}

/* ------------------------------------------------------------ WiFiCx */
static OS_REQUEST Requests[48];
static UCHAR RequestBuffers[48][8192];
static ULONG RequestCount, CompleteSeq;
static OS_INDICATION Indications[160];
static ULONG IndicationCount;
static OS_REQUEST *Req(WIFIREQUEST R) {
    OS_REQUEST *r = (OS_REQUEST *)R;
    if (!r || r < Requests || r >= Requests + RequestCount || r->Magic != 0x31514552u) {
        ShimError("unknown WIFIREQUEST");
        return NULL;
    }
    if (r->Completed) ShimError("WIFIREQUEST used after completion");
    return r;
}
static NTSTATUS WifiInitConfigShim(PWIFI_DRIVER_GLOBALS, PWDFDEVICE_INIT) { return STATUS_SUCCESS; }
static NTSTATUS WifiInitializeShim(PWIFI_DRIVER_GLOBALS, WDFDEVICE Dev, WIFI_DEVICE_CONFIG *Config) {
    if (!Obj(Dev, KDevice, "WifiDeviceInitialize device") || !Config || Config->Size != sizeof(*Config) ||
        !Config->SendCommand || !Config->CreateAdapter) {
        ShimError("WifiDeviceInitialize configuration");
        return STATUS_INVALID_PARAMETER;
    }
    SendCommand = Config->SendCommand;
    CreateAdapter = Config->CreateAdapter;
    return STATUS_SUCCESS;
}
static ULONG WifiOsVersion(PWIFI_DRIVER_GLOBALS, WDFDEVICE) { return WDI_VERSION_LATEST; }
static NTSTATUS WifiDeviceCaps(PWIFI_DRIVER_GLOBALS, WDFDEVICE, const WIFI_DEVICE_CAPABILITIES *Caps) {
    memcpy(&DeviceCaps, Caps, sizeof(DeviceCaps));
    DeviceCapsSet = TRUE;
    return STATUS_SUCCESS;
}
static NTSTATUS WifiStationCaps(PWIFI_DRIVER_GLOBALS, WDFDEVICE, const WIFI_STATION_CAPABILITIES *Caps) {
    memcpy(&StationCaps, Caps, sizeof(StationCaps));
    StationCapsSet = TRUE;
    return STATUS_SUCCESS;
}
static NTSTATUS WifiBandCaps(PWIFI_DRIVER_GLOBALS, WDFDEVICE, const WIFI_BAND_CAPABILITIES *) { return STATUS_SUCCESS; }
static NTSTATUS WifiPhyCaps(PWIFI_DRIVER_GLOBALS, WDFDEVICE, const WIFI_PHY_CAPABILITIES *) { return STATUS_SUCCESS; }
static VOID WifiIndicate(PWIFI_DRIVER_GLOBALS, WDFDEVICE Dev, UINT16 Id, WDFMEMORY Data) {
    Obj(Dev, KDevice, "indication device");
    FakeObject *m = Obj(Data, KMemory, "indication memory");
    if (!m) return;
    if (OsIndicationHook) OsIndicationHook(Id, (const UCHAR *)m->Buffer, (ULONG)m->Length);
    if (IndicationCount >= RTL_NUMBER_OF(Indications)) {
        ShimError("indication capture bound");
        return;
    }
    OS_INDICATION *i = &Indications[IndicationCount];
    memset(i, 0, FIELD_OFFSET(OS_INDICATION, Bytes));
    i->Id = Id;
    i->Length = (ULONG)m->Length;
    i->Seq = ++IndicationCount;
    i->Time = FwNow();
    i->LockHeld = HeldBy[Thread] != 0;
    if (m->Length > sizeof(i->Bytes)) ShimError("indication larger than the capture slot");
    memcpy(i->Bytes, m->Buffer, m->Length < sizeof(i->Bytes) ? m->Length : sizeof(i->Bytes));
    static const char *names[] = {"indication"};
    char kind[32] = "indication-";
    ULONG n = 11;
    char digits[8];
    ULONG d = 0, v = Id;
    do { digits[d++] = (char)('0' + v % 10); v /= 10; } while (v && d < 7);
    while (d) kind[n++] = digits[--d];
    kind[n] = 0;
    UNREFERENCED_PARAMETER(names);
    ReplayHex(kind, i->Bytes, i->Length < sizeof(i->Bytes) ? i->Length : sizeof(i->Bytes));
}
static NTSTATUS WifiAdapterInit(PWIFI_DRIVER_GLOBALS, NETADAPTER A) {
    return Obj(A, KAdapter, "WifiAdapterInitialize adapter") ? STATUS_SUCCESS : STATUS_INVALID_HANDLE;
}
static ULONG WifiPortId(PWIFI_DRIVER_GLOBALS, NETADAPTER A) {
    Obj(A, KAdapter, "WifiAdapterGetPortId adapter");
    return 3;
}
static WIFI_ADAPTER_TYPE WifiInitType(PWIFI_DRIVER_GLOBALS, NETADAPTER_INIT *Init) {
    Obj(Init, KAdapterInit, "adapter init handle");
    return WIFI_ADAPTER_EXTENSIBLE_STATION;
}
static PVOID RequestBuffer(PWIFI_DRIVER_GLOBALS, WIFIREQUEST R, UINT *In, UINT *Out) {
    OS_REQUEST *r = Req(R);
    if (!r) return NULL;
    if (In) *In = r->In;
    if (Out) *Out = r->Out;
    return r->Buffer;
}
static UINT16 RequestId(PWIFI_DRIVER_GLOBALS, WIFIREQUEST R) {
    OS_REQUEST *r = Req(R);
    return r ? r->MessageId : 0;
}
static VOID RequestBytesNeeded(PWIFI_DRIVER_GLOBALS, WIFIREQUEST R, UINT Needed) {
    OS_REQUEST *r = Req(R);
    if (r) r->Needed = Needed;
}
static VOID RequestComplete(PWIFI_DRIVER_GLOBALS, WIFIREQUEST R, NTSTATUS Status, UINT Written) {
    OS_REQUEST *r = (OS_REQUEST *)R;
    if (!r || r < Requests || r >= Requests + RequestCount || r->Magic != 0x31514552u) {
        ShimError("unknown WIFIREQUEST completed");
        return;
    }
    if (++r->Completions > 1) ShimError("WIFIREQUEST completed twice");
    r->Completed = TRUE;
    r->Status = Status;
    r->Written = Written;
    r->CompleteSeq = ++CompleteSeq;
    memcpy(r->M3, r->Buffer, 16);
}

/* ------------------------------------------------------------ NetAdapterCx */
#define RING_N 16u
struct OsQueue {
    FakeObject *Object;
    BOOLEAN Receive;
    NET_RING_COLLECTION Collection;
    __declspec(align(128)) UCHAR PacketRing[256 + RING_N * sizeof(NET_PACKET)];
    __declspec(align(128)) UCHAR FragmentRing[256 + RING_N * sizeof(NET_FRAGMENT)];
    NET_FRAGMENT_VIRTUAL_ADDRESS Va[RING_N];
    UCHAR ExemptionAction[RING_N];
    __declspec(align(16)) UCHAR Buffers[RING_N][4096];
    ULONG Tokens[RING_N];
};
static OsQueue Queues[2];
static ULONG TxToken;
static OS_TX_RETURN TxReturns[128];
static ULONG TxReturnCount;
static OS_RX RxLog[96];
static ULONG RxCount;
static BOOLEAN RxPosting = TRUE;
static NET_RING *PacketRing(OsQueue *Q) { return (NET_RING *)Q->PacketRing; }
static NET_RING *FragmentRing(OsQueue *Q) { return (NET_RING *)Q->FragmentRing; }
static VOID InitRing(NET_RING *R, USHORT Stride) {
    memset(R, 0, FIELD_OFFSET(NET_RING, Buffer) + RING_N * Stride);
    R->ElementStride = Stride;
    R->NumberOfElements = RING_N;
    R->ElementIndexMask = RING_N - 1;
}
static OsQueue *QueueOf(NETPACKETQUEUE Q, const char *What) {
    FakeObject *o = Obj(Q, 0, What);
    if (!o || (o->Kind != KTxQueue && o->Kind != KRxQueue)) {
        ShimError(What);
        return NULL;
    }
    if (o->Stopped) {
        ++StoppedTouches;
        ShimError("packet queue used after EvtStop (D11)");
    }
    return &Queues[o->Kind == KRxQueue];
}
static VOID SetDatapath(PNET_DRIVER_GLOBALS, NETADAPTER_INIT *Init, NET_ADAPTER_DATAPATH_CALLBACKS *Callbacks) {
    Obj(Init, KAdapterInit, "adapter init handle");
    memcpy(&Datapath, Callbacks, sizeof(Datapath));
}
static NTSTATUS AdapterCreate(PNET_DRIVER_GLOBALS, NETADAPTER_INIT *Init, PWDF_OBJECT_ATTRIBUTES Attributes,
                              NETADAPTER *Out) {
    Obj(Init, KAdapterInit, "adapter init handle");
    FakeObject *o = NewObject(KAdapter, Device);
    o->Context = NewContext(Attributes ? Attributes->ContextTypeInfo : NULL, &o->TypeName);
    o->Cleanup = Attributes ? Attributes->EvtCleanupCallback : NULL;
    Adapter = o;
    *Out = (NETADAPTER)o;
    return STATUS_SUCCESS;
}
static NTSTATUS AdapterStart(PNET_DRIVER_GLOBALS, NETADAPTER A) {
    return Obj(A, KAdapter, "NetAdapterStart adapter") ? STATUS_SUCCESS : STATUS_INVALID_HANDLE;
}
static VOID LinkLayerCaps(PNET_DRIVER_GLOBALS, NETADAPTER A, NET_ADAPTER_LINK_LAYER_CAPABILITIES *) {
    Obj(A, KAdapter, "adapter handle");
}
static VOID LinkMtu(PNET_DRIVER_GLOBALS, NETADAPTER A, ULONG) { Obj(A, KAdapter, "adapter handle"); }
static VOID LinkAddress(PNET_DRIVER_GLOBALS, NETADAPTER A, NET_ADAPTER_LINK_LAYER_ADDRESS *) {
    Obj(A, KAdapter, "adapter handle");
}
static VOID DatapathCaps(PNET_DRIVER_GLOBALS, NETADAPTER A, NET_ADAPTER_TX_CAPABILITIES *,
                         NET_ADAPTER_RX_CAPABILITIES *) {
    Obj(A, KAdapter, "adapter handle");
}
static VOID FilterCaps(PNET_DRIVER_GLOBALS, NETADAPTER A, NET_ADAPTER_RECEIVE_FILTER_CAPABILITIES const *) {
    Obj(A, KAdapter, "adapter handle");
}
static VOID LinkState(PNET_DRIVER_GLOBALS, NETADAPTER A, NET_ADAPTER_LINK_STATE *State) {
    Obj(A, KAdapter, "NetAdapterSetLinkState adapter");
    ++LinkStates;
    LastLinkState = State ? (ULONG)State->MediaConnectState : 0;
    LastTxSpeed = State ? State->TxLinkSpeed : 0;
    LastRxSpeed = State ? State->RxLinkSpeed : 0;
}
static NTSTATUS QueueCreate(PNET_DRIVER_GLOBALS, PVOID Init, PWDF_OBJECT_ATTRIBUTES Attributes,
                            NET_PACKET_QUEUE_CONFIG *Config, NETPACKETQUEUE *Out, BOOLEAN Receive) {
    FakeObject *init = Obj(Init, KQueueInit, "queue init handle");
    if (!init || !Config || !Config->EvtAdvance || !Out) return STATUS_INVALID_PARAMETER;
    FakeObject *o = NewObject(Receive ? KRxQueue : KTxQueue, Adapter);
    o->Context = NewContext(Attributes ? Attributes->ContextTypeInfo : NULL, &o->TypeName);
    memcpy(&o->Queue, Config, sizeof(*Config));
    OsQueue *q = &Queues[Receive];
    memset(q, 0, sizeof(*q));
    q->Object = o;
    q->Receive = Receive;
    InitRing(PacketRing(q), sizeof(NET_PACKET));
    InitRing(FragmentRing(q), sizeof(NET_FRAGMENT));
    q->Collection.Rings[NetRingTypePacket] = PacketRing(q);
    q->Collection.Rings[NetRingTypeFragment] = FragmentRing(q);
    for (ULONG i = 0; i < RING_N; ++i) q->Va[i].VirtualAddress = q->Buffers[i];
    if (Receive) RxQueue = o;
    else TxQueue = o;
    *Out = (NETPACKETQUEUE)o;
    return STATUS_SUCCESS;
}
static NTSTATUS TxCreate(PNET_DRIVER_GLOBALS G, NETTXQUEUE_INIT *Init, PWDF_OBJECT_ATTRIBUTES A,
                         NET_PACKET_QUEUE_CONFIG *C, NETPACKETQUEUE *Q) {
    return QueueCreate(G, Init, A, C, Q, FALSE);
}
static NTSTATUS RxCreate(PNET_DRIVER_GLOBALS G, NETRXQUEUE_INIT *Init, PWDF_OBJECT_ATTRIBUTES A,
                         NET_PACKET_QUEUE_CONFIG *C, NETPACKETQUEUE *Q) {
    return QueueCreate(G, Init, A, C, Q, TRUE);
}
static NET_RING_COLLECTION const *Rings(PNET_DRIVER_GLOBALS, NETPACKETQUEUE Q) {
    OsQueue *q = QueueOf(Q, "ring collection of an unknown queue");
    return q ? &q->Collection : NULL;
}
static VOID Extension(PNET_DRIVER_GLOBALS, NETPACKETQUEUE Q, NET_EXTENSION_QUERY const *Query, NET_EXTENSION *Out) {
    OsQueue *q = QueueOf(Q, "extension of an unknown queue");
    static const WCHAR va[] = NET_FRAGMENT_EXTENSION_VIRTUAL_ADDRESS_NAME;
    static const WCHAR exempt[] = L"ms_packet_wifiexemptionaction";
    memset(Out, 0, sizeof(*Out));
    if (!q || !Query || !Query->Name) return;
    ULONG i;
    for (i = 0; va[i] && Query->Name[i] == va[i]; ++i) {
    }
    if (!va[i] && !Query->Name[i] && Query->Type == NetExtensionTypeFragment) {
        Out->Reserved[0] = q->Va;
        Out->Reserved[1] = (PVOID)(SIZE_T)sizeof(NET_FRAGMENT_VIRTUAL_ADDRESS);
        Out->Enabled = TRUE;
        return;
    }
    for (i = 0; exempt[i] && Query->Name[i] == exempt[i]; ++i) {
    }
    if (!exempt[i] && !Query->Name[i] && Query->Type == NetExtensionTypePacket) {
        Out->Reserved[0] = q->ExemptionAction;
        Out->Reserved[1] = (PVOID)(SIZE_T)1;
        Out->Enabled = TRUE;
        return;
    }
    ReplayNote("driver queried a packet extension the Windows model does not provide");
}
static ULONG TxNotifies, RxNotifies;
static VOID TxNotify(PNET_DRIVER_GLOBALS, NETPACKETQUEUE Q) {
    if (QueueOf(Q, "TX notify of an unknown queue")) ++TxNotifies;
}
static VOID RxNotify(PNET_DRIVER_GLOBALS, NETPACKETQUEUE Q) {
    if (QueueOf(Q, "RX notify of an unknown queue")) ++RxNotifies;
}

/* ------------------------------------------------------------ boot */
extern "C" VOID OsBoot(void) {
    if (WaitLocksHeld) ShimError("previous scenario left a wait lock held");
    for (ULONG i = 0; i < ReplayWdfTrapCount && i < RTL_NUMBER_OF(WdfTable); ++i) WdfTable[i] = (WDFFUNC)ReplayWdfTraps[i];
    for (ULONG i = 0; i < ReplayWifiTrapCount && i < RTL_NUMBER_OF(WifiFunctions); ++i)
        WifiFunctions[i] = (WIFIFUNC)ReplayWifiTraps[i];
    for (ULONG i = 0; i < ReplayNetTrapCount && i < RTL_NUMBER_OF(NetFunctions); ++i)
        NetFunctions[i] = (NETFUNC)ReplayNetTraps[i];
    INSTALL(WdfTable, WdfObjectGetTypedContextWorkerTableIndex, PFN_WDFOBJECTGETTYPEDCONTEXTWORKER, GetContext);
    INSTALL(WdfTable, WdfObjectReferenceActualTableIndex, PFN_WDFOBJECTREFERENCEACTUAL, ObjectReference);
    INSTALL(WdfTable, WdfObjectDereferenceActualTableIndex, PFN_WDFOBJECTDEREFERENCEACTUAL, ObjectDereference);
    INSTALL(WdfTable, WdfObjectDeleteTableIndex, PFN_WDFOBJECTDELETE, ObjectDelete);
    INSTALL(WdfTable, WdfWaitLockAcquireTableIndex, PFN_WDFWAITLOCKACQUIRE, WaitLockAcquire);
    INSTALL(WdfTable, WdfWaitLockReleaseTableIndex, PFN_WDFWAITLOCKRELEASE, WaitLockRelease);
    INSTALL(WdfTable, WdfTimerStartTableIndex, PFN_WDFTIMERSTART, TimerStart);
    INSTALL(WdfTable, WdfTimerStopTableIndex, PFN_WDFTIMERSTOP, TimerStop);
    INSTALL(WdfTable, WdfTimerGetParentObjectTableIndex, PFN_WDFTIMERGETPARENTOBJECT, TimerParent);
    INSTALL(WdfTable, WdfWorkItemCreateTableIndex, PFN_WDFWORKITEMCREATE, WorkItemCreate);
    INSTALL(WdfTable, WdfWorkItemEnqueueTableIndex, PFN_WDFWORKITEMENQUEUE, WorkItemEnqueue);
    INSTALL(WdfTable, WdfWorkItemFlushTableIndex, PFN_WDFWORKITEMFLUSH, WorkItemFlush);
    INSTALL(WdfTable, WdfWorkItemGetParentObjectTableIndex, PFN_WDFWORKITEMGETPARENTOBJECT, WorkItemParent);
    INSTALL(WdfTable, WdfMemoryCreateTableIndex, PFN_WDFMEMORYCREATE, MemoryCreate);
    INSTALL(WdfTable, WdfMemoryGetBufferTableIndex, PFN_WDFMEMORYGETBUFFER, MemoryGetBuffer);
    INSTALL(WdfTable, WdfDeviceOpenRegistryKeyTableIndex, PFN_WDFDEVICEOPENREGISTRYKEY, OpenRegistryKey);
    INSTALL(WdfTable, WdfRegistryAssignValueTableIndex, PFN_WDFREGISTRYASSIGNVALUE, AssignValue);
    INSTALL(WdfTable, WdfRegistryWdmGetHandleTableIndex, PFN_WDFREGISTRYWDMGETHANDLE, RegistryHandle);
    INSTALL(WdfTable, WdfRegistryCloseTableIndex, PFN_WDFREGISTRYCLOSE, RegistryClose);
    INSTALL(WdfTable, WdfRegistryQueryULongTableIndex, PFN_WDFREGISTRYQUERYULONG, QueryULong);
    INSTALL(WdfTable, WdfRegistryRemoveValueTableIndex, PFN_WDFREGISTRYREMOVEVALUE, RemoveValue);
    INSTALL(WdfTable, WdfIoQueueGetDeviceTableIndex, PFN_WDFIOQUEUEGETDEVICE, QueueDevice);
    INSTALL(WdfTable, WdfRequestRetrieveInputBufferTableIndex, PFN_WDFREQUESTRETRIEVEINPUTBUFFER, RetrieveInput);
    INSTALL(WdfTable, WdfRequestRetrieveOutputBufferTableIndex, PFN_WDFREQUESTRETRIEVEOUTPUTBUFFER, RetrieveOutput);
    INSTALL(WdfTable, WdfRequestCompleteWithInformationTableIndex, PFN_WDFREQUESTCOMPLETEWITHINFORMATION,
            CompleteWithInformation);
    INSTALL(WdfTable, WdfRequestIsCanceledTableIndex, PFN_WDFREQUESTISCANCELED, IsCanceled);
    INSTALL(WifiFunctions, WifiDeviceInitConfigTableIndex, PFN_WIFIDEVICEINITCONFIG, WifiInitConfigShim);
    INSTALL(WifiFunctions, WifiDeviceInitializeTableIndex, PFN_WIFIDEVICEINITIALIZE, WifiInitializeShim);
    INSTALL(WifiFunctions, WifiDeviceGetOsWdiVersionTableIndex, PFN_WIFIDEVICEGETOSWDIVERSION, WifiOsVersion);
    INSTALL(WifiFunctions, WifiDeviceSetDeviceCapabilitiesTableIndex, PFN_WIFIDEVICESETDEVICECAPABILITIES,
            WifiDeviceCaps);
    INSTALL(WifiFunctions, WifiDeviceSetStationCapabilitiesTableIndex, PFN_WIFIDEVICESETSTATIONCAPABILITIES,
            WifiStationCaps);
    INSTALL(WifiFunctions, WifiDeviceSetBandCapabilitiesTableIndex, PFN_WIFIDEVICESETBANDCAPABILITIES, WifiBandCaps);
    INSTALL(WifiFunctions, WifiDeviceSetPhyCapabilitiesTableIndex, PFN_WIFIDEVICESETPHYCAPABILITIES, WifiPhyCaps);
    INSTALL(WifiFunctions, WifiDeviceReceiveIndicationTableIndex, PFN_WIFIDEVICERECEIVEINDICATION, WifiIndicate);
    INSTALL(WifiFunctions, WifiAdapterInitializeTableIndex, PFN_WIFIADAPTERINITIALIZE, WifiAdapterInit);
    INSTALL(WifiFunctions, WifiAdapterGetPortIdTableIndex, PFN_WIFIADAPTERGETPORTID, WifiPortId);
    INSTALL(WifiFunctions, WifiAdapterInitGetTypeTableIndex, PFN_WIFIADAPTERINITGETTYPE, WifiInitType);
    INSTALL(WifiFunctions, WifiRequestGetInOutBufferTableIndex, PFN_WIFIREQUESTGETINOUTBUFFER, RequestBuffer);
    INSTALL(WifiFunctions, WifiRequestGetMessageIdTableIndex, PFN_WIFIREQUESTGETMESSAGEID, RequestId);
    INSTALL(WifiFunctions, WifiRequestSetBytesNeededTableIndex, PFN_WIFIREQUESTSETBYTESNEEDED, RequestBytesNeeded);
    INSTALL(WifiFunctions, WifiRequestCompleteTableIndex, PFN_WIFIREQUESTCOMPLETE, RequestComplete);
    INSTALL(NetFunctions, NetAdapterInitSetDatapathCallbacksTableIndex, PFN_NETADAPTERINITSETDATAPATHCALLBACKS,
            SetDatapath);
    INSTALL(NetFunctions, NetAdapterCreateTableIndex, PFN_NETADAPTERCREATE, AdapterCreate);
    INSTALL(NetFunctions, NetAdapterStartTableIndex, PFN_NETADAPTERSTART, AdapterStart);
    INSTALL(NetFunctions, NetAdapterSetLinkLayerCapabilitiesTableIndex, PFN_NETADAPTERSETLINKLAYERCAPABILITIES,
            LinkLayerCaps);
    INSTALL(NetFunctions, NetAdapterSetLinkLayerMtuSizeTableIndex, PFN_NETADAPTERSETLINKLAYERMTUSIZE, LinkMtu);
    INSTALL(NetFunctions, NetAdapterSetPermanentLinkLayerAddressTableIndex,
            PFN_NETADAPTERSETPERMANENTLINKLAYERADDRESS, LinkAddress);
    INSTALL(NetFunctions, NetAdapterSetCurrentLinkLayerAddressTableIndex, PFN_NETADAPTERSETCURRENTLINKLAYERADDRESS,
            LinkAddress);
    INSTALL(NetFunctions, NetAdapterSetDataPathCapabilitiesTableIndex, PFN_NETADAPTERSETDATAPATHCAPABILITIES,
            DatapathCaps);
    INSTALL(NetFunctions, NetAdapterSetReceiveFilterCapabilitiesTableIndex,
            PFN_NETADAPTERSETRECEIVEFILTERCAPABILITIES, FilterCaps);
    INSTALL(NetFunctions, NetAdapterSetLinkStateTableIndex, PFN_NETADAPTERSETLINKSTATE, LinkState);
    INSTALL(NetFunctions, NetTxQueueCreateTableIndex, PFN_NETTXQUEUECREATE, TxCreate);
    INSTALL(NetFunctions, NetRxQueueCreateTableIndex, PFN_NETRXQUEUECREATE, RxCreate);
    INSTALL(NetFunctions, NetTxQueueGetRingCollectionTableIndex, PFN_NETTXQUEUEGETRINGCOLLECTION, Rings);
    INSTALL(NetFunctions, NetRxQueueGetRingCollectionTableIndex, PFN_NETRXQUEUEGETRINGCOLLECTION, Rings);
    INSTALL(NetFunctions, NetTxQueueGetExtensionTableIndex, PFN_NETTXQUEUEGETEXTENSION, Extension);
    INSTALL(NetFunctions, NetRxQueueGetExtensionTableIndex, PFN_NETRXQUEUEGETEXTENSION, Extension);
    INSTALL(NetFunctions, NetTxQueueNotifyMoreCompletedPacketsAvailableTableIndex,
            PFN_NETTXQUEUENOTIFYMORECOMPLETEDPACKETSAVAILABLE, TxNotify);
    INSTALL(NetFunctions, NetRxQueueNotifyMoreReceivedPacketsAvailableTableIndex,
            PFN_NETRXQUEUENOTIFYMORERECEIVEDPACKETSAVAILABLE, RxNotify);

    PoolReset();
    ObjectCount = 0;
    memset(ContextArena, 0, ContextTop);
    ContextTop = 0;
    Irql = PASSIVE_LEVEL;
    WaitLocksHeld = 0;
    HeldBy[0] = HeldBy[1] = 0;
    Thread = 0;
    Device = BusLock = Timer = Worker = Adapter = TxQueue = RxQueue = IoQueue = NULL;
    SendCommand = NULL;
    CreateAdapter = NULL;
    memset(&Datapath, 0, sizeof(Datapath));
    OpenKeys = WorkerRuns = LinkStates = LastLinkState = 0;
    LastTxSpeed = LastRxSpeed = 0;
    RecordCount = RecordViolations = 0;
    RequestCount = CompleteSeq = IndicationCount = 0;
    TxToken = TxReturnCount = RxCount = 0;
    TxNotifies = RxNotifies = 0;
    RxPosting = TRUE;
    DeletedTouches = StoppedTouches = 0;
    StationCapsSet = DeviceCapsSet = FALSE;
    OsIndicationHook = NULL;
    memset(Queues, 0, sizeof(Queues));
    memset(&CurrentIo, 0, sizeof(CurrentIo));

    FwReset();
    Device = NewObject(KDevice, NULL);
    Device->Context = FwDevice();
    Device->TypeName = "WIFI_DEVICE";
    BusLock = NewObject(KWaitLock, Device);
    Timer = NewObject(KTimer, Device);
    IoQueue = NewObject(KIoQueue, Device);
    FwBind(Device, BusLock, Timer);
}
extern "C" PVOID OsDevice(void) { return Device; }
extern "C" const WIFI_STATION_CAPABILITIES *OsStationCaps(void) { return StationCapsSet ? &StationCaps : NULL; }
extern "C" const WIFI_DEVICE_CAPABILITIES *OsDeviceCaps(void) { return DeviceCapsSet ? &DeviceCaps : NULL; }
extern "C" NTSTATUS OsCreateAdapterAndQueues(void) {
    NTSTATUS status = WifiCxInitialize(FwDevice(), (WDFDEVICE)Device);
    if (!NT_SUCCESS(status)) return status;
    status = WifiCxSetCapabilities(FwDevice());
    if (!NT_SUCCESS(status)) return status;
    if (!CreateAdapter || !SendCommand) return STATUS_NOT_FOUND;
    FakeObject *init = NewObject(KAdapterInit, Device);
    status = CreateAdapter((WDFDEVICE)Device, (NETADAPTER_INIT *)init);
    if (!NT_SUCCESS(status)) return status;
    if (!Adapter || !Datapath.EvtAdapterCreateTxQueue || !Datapath.EvtAdapterCreateRxQueue) return STATUS_NOT_FOUND;
    FakeObject *txInit = NewObject(KQueueInit, Adapter);
    FakeObject *rxInit = NewObject(KQueueInit, Adapter);
    status = Datapath.EvtAdapterCreateTxQueue((NETADAPTER)Adapter, (NETTXQUEUE_INIT *)txInit);
    if (NT_SUCCESS(status)) status = Datapath.EvtAdapterCreateRxQueue((NETADAPTER)Adapter, (NETRXQUEUE_INIT *)rxInit);
    if (NT_SUCCESS(status) && (!TxQueue || !RxQueue)) status = STATUS_NOT_FOUND;
    return status;
}
static VOID PostRx(void) {
    OsQueue *q = &Queues[1];
    NET_RING *p = PacketRing(q), *f = FragmentRing(q);
    if (!RxPosting) return;
    ULONG target = (p->BeginIndex + RING_N - 1) & (RING_N - 1);
    while (p->EndIndex != target) {
        ULONG i = p->EndIndex;
        NET_PACKET *packet = NetRingGetPacketAtIndex(p, i);
        NET_FRAGMENT *fragment = NetRingGetFragmentAtIndex(f, i);
        memset(packet, 0, sizeof(*packet));
        memset(fragment, 0, sizeof(*fragment));
        fragment->Capacity = 4096;
        packet->FragmentIndex = i;
        packet->FragmentCount = 1;
        p->EndIndex = (i + 1) & (RING_N - 1);
        f->EndIndex = p->EndIndex;
    }
}
extern "C" VOID OsStartQueues(void) {
    for (ULONG i = 0; i < 2; ++i) {
        FakeObject *o = Queues[i].Object;
        if (!o || o->Started) continue;
        o->Started = TRUE;
        o->Stopped = FALSE;
        if (i == 1) PostRx();
        if (o->Queue.EvtStart) o->Queue.EvtStart((NETPACKETQUEUE)o);
    }
}
/* Off models "Windows has posted no receive buffers": besides posting no new
 * ones, the buffers posted earlier and not yet filled ([BeginIndex, EndIndex))
 * are taken back, so a received frame has nowhere to go and waits in the
 * driver's FIFO. The driver keeps no receive ring position of its own across
 * EvtAdvance (it starts from BeginIndex and stops at EndIndex every call), so
 * moving EndIndex back is invisible to it apart from the missing buffers.
 * Packets it already returned lie before BeginIndex and are still reclaimed by
 * OsAdvanceQueues; On posts again from BeginIndex. */
extern "C" VOID OsSetRxPosting(BOOLEAN Post) {
    RxPosting = Post;
    if (Post) {
        PostRx();
        return;
    }
    OsQueue *q = &Queues[1];
    if (!q->Object) return;
    NET_RING *p = PacketRing(q), *f = FragmentRing(q);
    p->EndIndex = p->BeginIndex;
    f->EndIndex = f->BeginIndex;
}
extern "C" VOID OsArmTimer(void) { Timer->Armed = TRUE; }
extern "C" BOOLEAN OsTimerArmed(void) { return Timer && Timer->Armed; }
extern "C" VOID OsRunWorker(void) {
    for (ULONG n = 0; Worker && Worker->Queued && n < 64; ++n) {
        Worker->Queued = FALSE;
        ++WorkerRuns;
        Worker->WorkFunc((WDFWORKITEM)Worker);
    }
}
extern "C" ULONG OsWorkerRuns(void) { return WorkerRuns; }
extern "C" VOID OsEnterThread(void) {
    if (Thread) ShimError("nested simulated thread");
    Thread = 1;
}
extern "C" VOID OsLeaveThread(void) {
    if (HeldBy[1]) ShimError("simulated thread returned holding a wait lock");
    Thread = 0;
}
extern "C" ULONG OsRunRecordViolations(char *Name, ULONG Size) {
    for (ULONG i = 0; i + 1 < Size && i < sizeof(RunViolationName); ++i) Name[i] = RunViolationName[i];
    if (Size) Name[Size - 1] = 0;
    return RunViolations;
}
extern "C" VOID OsCaps(OS_CAPS *C) {
    memset(C, 0, sizeof(*C));
    C->Station = StationCapsSet;
    C->Device = DeviceCapsSet;
    if (StationCapsSet) {
        C->MfpCapable = StationCaps.MFPCapable;
        C->HostFips = StationCaps.HostFIPSModeImplemented;
        C->MulticastMgmt = StationCaps.NumSupportedMulticastMgmtAlgorithms;
        C->Unicast = StationCaps.NumSupportedUnicastAlgorithms;
        C->Multicast = StationCaps.NumSupportedMulticastDataAlgorithms;
        C->ExemptionListSize = StationCaps.PrivacyExemptionListSize;
        C->KeyMappingTableSize = StationCaps.KeyMappingTableSize;
        C->DefaultKeyTableSize = StationCaps.DefaultKeyTableSize;
        ULONG n = 0;
        for (ULONG i = 0; i < C->Unicast && n < 16 && StationCaps.UnicastAlgorithmsList; ++i, ++n) {
            C->Pairs[n][0] = StationCaps.UnicastAlgorithmsList[i].AuthAlgoId;
            C->Pairs[n][1] = StationCaps.UnicastAlgorithmsList[i].CipherAlgoId;
        }
        for (ULONG i = 0; i < C->Multicast && n < 16 && StationCaps.MulticastDataAlgorithmsList; ++i, ++n) {
            C->Pairs[n][0] = StationCaps.MulticastDataAlgorithmsList[i].AuthAlgoId;
            C->Pairs[n][1] = StationCaps.MulticastDataAlgorithmsList[i].CipherAlgoId;
        }
    }
    if (DeviceCapsSet) {
        C->FastTransition = DeviceCaps.FastTransitionSupported;
        C->Sae = DeviceCaps.SAEAuthenticationSupported;
    }
}
extern "C" VOID OsAdvanceTx(void) {
    OsQueue *t = &Queues[0];
    if (t->Object && t->Object->Started && !t->Object->Stopped) {
        NET_RING *p = PacketRing(t);
        ULONG before = p->BeginIndex;
        if (before != p->EndIndex) {
            t->Object->Queue.EvtAdvance((NETPACKETQUEUE)t->Object);
            for (ULONG i = before; i != p->BeginIndex; i = (i + 1) & (RING_N - 1))
                if (TxReturnCount < RTL_NUMBER_OF(TxReturns)) {
                    TxReturns[TxReturnCount].Token = t->Tokens[i];
                    TxReturns[TxReturnCount++].Ignore = NetRingGetPacketAtIndex(p, i)->Ignore;
                }
        }
    }
}
extern "C" VOID OsAdvanceQueues(void) {
    OsQueue *t = &Queues[0], *r = &Queues[1];
    if (t->Object && t->Object->Started && !t->Object->Stopped) {
        NET_RING *p = PacketRing(t);
        ULONG before = p->BeginIndex;
        if (before != p->EndIndex) {
            t->Object->Queue.EvtAdvance((NETPACKETQUEUE)t->Object);
            for (ULONG i = before; i != p->BeginIndex; i = (i + 1) & (RING_N - 1))
                if (TxReturnCount < RTL_NUMBER_OF(TxReturns)) {
                    TxReturns[TxReturnCount].Token = t->Tokens[i];
                    TxReturns[TxReturnCount++].Ignore = NetRingGetPacketAtIndex(p, i)->Ignore;
                }
        }
    }
    if (r->Object && r->Object->Started && !r->Object->Stopped) {
        NET_RING *p = PacketRing(r), *f = FragmentRing(r);
        ULONG before = p->BeginIndex;
        r->Object->Queue.EvtAdvance((NETPACKETQUEUE)r->Object);
        for (ULONG i = before; i != p->BeginIndex; i = (i + 1) & (RING_N - 1)) {
            NET_PACKET *packet = NetRingGetPacketAtIndex(p, i);
            NET_FRAGMENT *fragment = NetRingGetFragmentAtIndex(f, packet->FragmentIndex & (RING_N - 1));
            if (RxCount >= RTL_NUMBER_OF(RxLog)) {
                ShimError("RX capture bound");
                break;
            }
            OS_RX *x = &RxLog[RxCount++];
            memset(x, 0, FIELD_OFFSET(OS_RX, Bytes));
            x->Ignore = packet->Ignore;
            x->IndicationsBefore = IndicationCount;
            ULONG rawLen = (ULONG)fragment->ValidLength;
            if (!x->Ignore && rawLen <= 4096 && fragment->Offset + rawLen <= 4096) {
                const UCHAR *raw = r->Buffers[packet->FragmentIndex & (RING_N - 1)] + fragment->Offset;
                /* Emulate nwifi.sys (ms_medium_converter_top): verify Native 802.11
                 * Data framing (FromDS=1, Protected=0) and unwrap LLC/SNAP -> 802.3. */
                if (packet->Layout.Layer2Type != NetPacketLayer2TypeIeee80211 ||
                    packet->Layout.Layer2HeaderLength < 24 || rawLen < 24 ||
                    (raw[0] & 0x0fu) != 0x08u || (raw[1] & 0x43u) != 0x02u) {
                    ShimError("RX packet is not valid Native 802.11 FromDS Data");
                } else {
                    ULONG hdrLen = 24u + ((raw[0] & 0x80u) ? 2u : 0u);
                    if (rawLen > hdrLen) {
                        const UCHAR *pay = raw + hdrLen;
                        ULONG payLen = rawLen - hdrLen;
                        if (payLen >= 8 && pay[0] == 0xAAu && pay[1] == 0xAAu && pay[2] == 0x03u &&
                            pay[3] == 0x00u && pay[4] == 0x00u && (pay[5] == 0x00u || pay[5] == 0xF8u)) {
                            ULONG ethLen = 14u + (payLen - 8u);
                            if (ethLen <= sizeof(x->Bytes)) {
                                memcpy(x->Bytes + 0, raw + 4, 6);
                                memcpy(x->Bytes + 6, raw + 16, 6);
                                x->Bytes[12] = pay[6]; x->Bytes[13] = pay[7];
                                memcpy(x->Bytes + 14, pay + 8, payLen - 8u);
                                x->Length = ethLen;
                            }
                        } else if (payLen <= 1500u && 14u + payLen <= sizeof(x->Bytes)) {
                            memcpy(x->Bytes + 0, raw + 4, 6);
                            memcpy(x->Bytes + 6, raw + 16, 6);
                            x->Bytes[12] = (UCHAR)(payLen >> 8);
                            x->Bytes[13] = (UCHAR)(payLen & 0xffu);
                            memcpy(x->Bytes + 14, pay, payLen);
                            x->Length = 14u + payLen;
                        }
                    }
                }
            }
            ReplayHex(x->Ignore ? "windows-rx-ignored" : "windows-rx", x->Bytes, x->Ignore ? 0 : x->Length);
        }
        PostRx();
    }
}
extern "C" ULONG OsTxSubmit(const UCHAR *Frame, ULONG Length) {
    OsQueue *q = &Queues[0];
    NET_RING *p = PacketRing(q), *f = FragmentRing(q);
    if (!q->Object || ((p->EndIndex + 1) & (RING_N - 1)) == p->BeginIndex || Length > 1900) {
        ShimError("Windows TX ring full or not created");
        return 0;
    }
    ULONG i = p->EndIndex;
    NET_PACKET *packet = NetRingGetPacketAtIndex(p, i);
    NET_FRAGMENT *fragment = NetRingGetFragmentAtIndex(f, i);
    memset(packet, 0, sizeof(*packet));
    memset(fragment, 0, sizeof(*fragment));
    UCHAR *dst = q->Buffers[i];
    ULONG outLen = Length;
    if (Length >= 14) {
        /* Emulate nwifi.sys (ms_medium_converter_top): wrap 802.3 Ethernet into
         * Native 802.11 QoS Data (ToDS=1, 26B hdr) + RFC 1042 SNAP (or raw LLC). */
        USHORT ethType = (USHORT)(((USHORT)Frame[12] << 8) | Frame[13]);
        BOOLEAN snap = ethType >= 0x0600u;
        ULONG hdrLen = snap ? 34u : 26u;
        ULONG payLen = Length - 14u;
        outLen = hdrLen + payLen;
        dst[0] = 0x88u; /* QoS Data (Type=2, Subtype=8) */
        dst[1] = 0x01u; /* ToDS=1, FromDS=0 */
        dst[2] = 0; dst[3] = 0;
        memcpy(dst + 4, Frame + 0, 6);   /* Addr1 = BSSID (DA in test frames) */
        memcpy(dst + 10, Frame + 6, 6);  /* Addr2 = SA */
        memcpy(dst + 16, Frame + 0, 6);  /* Addr3 = DA */
        dst[22] = 0; dst[23] = 0;        /* SeqCtrl */
        dst[24] = 0; dst[25] = 0;        /* QoS Control */
        if (snap) {
            dst[26] = 0xAAu; dst[27] = 0xAAu; dst[28] = 0x03u;
            dst[29] = 0x00u; dst[30] = 0x00u; dst[31] = 0x00u;
            dst[32] = Frame[12]; dst[33] = Frame[13];
        }
        if (payLen) memcpy(dst + hdrLen, Frame + 14, payLen);
        packet->Layout.Layer2Type = NetPacketLayer2TypeIeee80211;
        packet->Layout.Layer2HeaderLength = 26;
    } else {
        memcpy(dst, Frame, Length);
    }
    fragment->ValidLength = outLen;
    fragment->Capacity = 2048;
    packet->FragmentIndex = i;
    packet->FragmentCount = 1;
    q->Tokens[i] = ++TxToken;
    p->EndIndex = (i + 1) & (RING_N - 1);
    f->EndIndex = p->EndIndex;
    ReplayHex("windows-tx", Frame, Length);
    return TxToken;
}
extern "C" ULONG OsTxReturnCount(void) { return TxReturnCount; }
extern "C" const OS_TX_RETURN *OsTxReturn(ULONG I) { return I < TxReturnCount ? &TxReturns[I] : NULL; }
extern "C" ULONG OsRxCount(void) { return RxCount; }
extern "C" const OS_RX *OsRx(ULONG I) { return I < RxCount ? &RxLog[I] : NULL; }
extern "C" VOID OsPump(ULONG Ms) {
    while (Ms--) {
        FwAdvance(1);
        if (Timer->Armed) {
            Timer->Armed = FALSE;
            WifiTimer((WDFTIMER)Timer);
        }
        OsRunWorker();
        OsAdvanceQueues();
    }
}
extern "C" BOOLEAN OsPumpUntilIndication(USHORT Id, ULONG From, ULONG MaxMs) {
    for (ULONG ms = 0; ms < MaxMs; ++ms) {
        if (OsFindIndication(Id, From) >= 0) return TRUE;
        OsPump(1);
    }
    return OsFindIndication(Id, From) >= 0;
}
extern "C" OS_REQUEST *OsSend(USHORT Id, const UCHAR *Message, ULONG Length) {
    if (RequestCount >= RTL_NUMBER_OF(Requests) || Length > sizeof(RequestBuffers[0])) {
        ReplayFatal("WiFiCx request bound");
        return NULL;
    }
    OS_REQUEST *r = &Requests[RequestCount];
    memset(r, 0, sizeof(*r));
    r->Magic = 0x31514552u;
    r->MessageId = Id;
    r->Buffer = RequestBuffers[RequestCount];
    r->Capacity = sizeof(RequestBuffers[0]);
    memset(r->Buffer, 0, r->Capacity);
    memcpy(r->Buffer, Message, Length);
    r->In = Length;
    r->Out = r->Capacity;
    ++RequestCount;
    SendCommand((WDFDEVICE)Device, (WIFIREQUEST)r);
    return r;
}
extern "C" ULONG OsIndicationCount(void) { return IndicationCount; }
extern "C" const OS_INDICATION *OsIndication(ULONG I) { return I < IndicationCount ? &Indications[I] : NULL; }
extern "C" LONG OsFindIndication(USHORT Id, ULONG From) {
    for (ULONG i = From; i < IndicationCount; ++i)
        if (Indications[i].Id == Id) return (LONG)i;
    return -1;
}
extern "C" ULONG OsCountIndication(USHORT Id) {
    ULONG n = 0;
    for (ULONG i = 0; i < IndicationCount; ++i) n += Indications[i].Id == Id;
    return n;
}
extern "C" ULONG OsRecordCount(void) { return RecordCount; }
extern "C" const OS_RECORD *OsRecord(ULONG I) { return I < RecordCount ? &Records[I] : NULL; }
extern "C" const OS_RECORD *OsLastRecord(const char *Name) {
    for (ULONG i = RecordCount; i--;)
        if (Streq(Records[i].Name, Name)) return &Records[i];
    return NULL;
}
extern "C" ULONG OsCountRecord(const char *Name) {
    ULONG n = 0;
    for (ULONG i = 0; i < RecordCount; ++i) n += Streq(Records[i].Name, Name);
    return n;
}
extern "C" ULONG OsRecordViolations(void) { return RecordViolations; }
extern "C" BOOLEAN OsRecordShapesFixed(char *Bad, ULONG Size) {
    for (ULONG i = 0; i + 1 < Size && i < sizeof(ShapeBad); ++i) Bad[i] = ShapeBad[i];
    if (Size) Bad[Size - 1] = 0;
    return !ShapeBad[0];
}
extern "C" VOID OsStopQueues(void) {
    for (ULONG i = 0; i < 2; ++i) {
        FakeObject *o = Queues[i].Object;
        if (!o || !o->Started || o->Stopped) continue;
        if (o->Queue.EvtCancel) o->Queue.EvtCancel((NETPACKETQUEUE)o);
        OsQueue *q = &Queues[i];
        NET_RING *p = PacketRing(q);
        if (p->BeginIndex != p->EndIndex) ShimError("EvtCancel left packets owned by the driver");
        if (o->Queue.EvtStop) o->Queue.EvtStop((NETPACKETQUEUE)o);
        o->Stopped = TRUE;
        o->Started = FALSE;
    }
}
extern "C" VOID OsAdapterDeleted(void) {
    if (!Adapter || Adapter->Deleted) return;
    if (Adapter->Cleanup) Adapter->Cleanup((WDFOBJECT)Adapter);
    Adapter->Deleted = TRUE;
    if (TxQueue) TxQueue->Deleted = TRUE;
    if (RxQueue) RxQueue->Deleted = TRUE;
}
extern "C" VOID OsTeardown(void) {
    OsStopQueues();
    WifiExit((WDFDEVICE)Device, WdfPowerDeviceD3Final);
    OsAdapterDeleted();
    WifiRelease((WDFDEVICE)Device, NULL);
}
extern "C" VOID OsLinkSpeeds(ULONG64 *Tx, ULONG64 *Rx) { *Tx = LastTxSpeed; *Rx = LastRxSpeed; }
extern "C" ULONG OsLinkStates(ULONG *Last) {
    if (Last) *Last = LastLinkState;
    return LinkStates;
}
extern "C" ULONG OsStoppedQueueTouches(void) { return StoppedTouches; }
extern "C" ULONG OsDeletedObjectTouches(void) { return DeletedTouches; }
extern "C" ULONG OsShimErrors(void) { return ShimErrors; }
extern "C" ULONG OsLiveMemoryObjects(void) {
    ULONG n = 0;
    for (ULONG i = 0; i < ObjectCount; ++i) n += Objects[i].Kind == KMemory && !Objects[i].Deleted;
    return n;
}
extern "C" ULONG OsOpenKeys(void) { return OpenKeys; }
extern "C" NTSTATUS OsIoctl(ULONG Code, PVOID In, ULONG InLength, PVOID Out, ULONG OutLength, ULONG_PTR *Information) {
    memset(&CurrentIo, 0, sizeof(CurrentIo));
    CurrentIo.In = In;
    CurrentIo.InLength = InLength;
    CurrentIo.Out = Out;
    CurrentIo.OutLength = OutLength;
    FakeObject *request = NewObject(KIoRequest, IoQueue);
    WifiIoctl((WDFQUEUE)IoQueue, (WDFREQUEST)request, OutLength, InLength, Code);
    if (!CurrentIo.Completed) ShimError("IOCTL returned without completing its request");
    if (Information) *Information = CurrentIo.Information;
    return CurrentIo.Completed ? CurrentIo.Status : STATUS_PENDING;
}
