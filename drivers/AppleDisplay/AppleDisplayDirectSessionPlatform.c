/* SPDX-License-Identifier: MIT */
#include "AppleDisplayDirectSessionPlatform.h"
#include "AppleDisplayDirectSessionCore.h"
#include "AppleDisplayDirectScanoutCore.h"
#include "AppleDisplayCursorCore.h"
#include "AppleDisplayModeCore.h"
#include "../AppleDart/AppleDartT8110HandoffMmioCore.h"
#include "AppleDisplayDirectPlatform.h"

/*
 * Numbers in comments ("item N") refer to tests/DIRECT-GATE-FAILURE-MODEL.md.
 */

#define J813S_TAG 'S31J'
#define J813S_PAGE 0x4000u
/* Spin pump: one stall per empty poll. 100000 polls of >= 10 us bound each
 * RTKit wait to about a second; dcpep waits also have wall-clock deadlines
 * (item 8). */
#define J813S_STALL_US 10u
#define J813S_POLL_LIMIT 100000u
#define J813S_UNIX_EPOCH_100NS 116444736000000000LL

typedef struct _DIRECT_SESSION_ALLOCATION {
    PVOID RawVa;
    SIZE_T PageCount;
    uint64_t PhysicalPages[ANYSIZE_ARRAY];
} J813S_ALLOCATION, *PDIRECT_SESSION_ALLOCATION;

typedef struct _DIRECT_SESSION_DART_WINDOW {
    PUCHAR Base;
    ULONG Length;
} J813S_DART_WINDOW, *PDIRECT_SESSION_DART_WINDOW;

typedef struct _DIRECT_SESSION_CONTEXT {
    const struct asi_dcp_board_config *Board;
    PUCHAR Asc;      /* read only (item 7) */
    PUCHAR Mailbox;
    SIZE_T MailboxLength;
    J813S_DART_WINDOW DcpDart;
    J813S_DART_WINDOW Disp0Dart;
    struct ntasi_dart_t8110_handoff_mmio_io DcpDartIo;
    struct ntasi_dart_t8110_handoff_mmio_io Disp0DartIo;
    PUCHAR Roots[ASI_DIRECT_STREAM_COUNT];
    /* S4 resume (F16): roots iBoot built this boot, kept mapped when a cold
     * restart failed after it may have adopted them. */
    PUCHAR ResumeRoots[ASI_DIRECT_STREAM_COUNT];
    PPHYSICAL_MEMORY_RANGE Ram;
    uint64_t HighestPhysical;
    struct asi_direct_gate *Gate;
    /* Staged message popped from the DIRQL SPSC ring for ntasi_asc_receive(). */
    BOOLEAN HasRxMsg;
    uint64_t RxLow;
    uint64_t RxHigh;
    uint64_t RxTimeUs;
    uint32_t PumpSpins;
    /* Multi-SoC DCP S2R power-off / warm-restart MMIO & state (DcpS2rEnable=1). */
    BOOLEAN S2rEnabled;
    LONG S2rSavedIrqArmed;
    const struct asi_dcp_s2r_layout *S2rLayout;
    PUCHAR S2rPs;        /* T8142: 0x380700000+0x14000; T6030: 0x350700000+0x14000; T6031: 0x292280000+0xc000 */
    SIZE_T S2rPsLen;
    PUCHAR S2rPwrgate;   /* T8142: 0x380724000+0x2000; T6030: 0x350724000+0x1000; T6031: 0x292290000+0x4000 */
    SIZE_T S2rPwrgateLen;
    PUCHAR S2rPsWrDis;   /* T8142 only: 0x380717000+0x1000 (+0xfdc bit 6) */
    uint32_t S2rCpuPsOff;
    uint32_t S2rCpuPsOn;
} J813S_CONTEXT, *PDIRECT_SESSION_CONTEXT;

/* ---- IRQ-driven DCP mailbox SPSC ring (AIC 779 -> GSIV 779) ---- */

#define J813S_IRQ_RING_SIZE 128u
#define J813S_IRQ_RING_MASK (J813S_IRQ_RING_SIZE - 1u)
#define J813S_IRQ_DRAIN_LIMIT 64u
#define J813S_IRQ_WATCHDOG_ACTIVE_US UINT64_C(50000)
#define J813S_IRQ_WATCHDOG_IDLE_US   UINT64_C(1000000)
#define J813S_RUNTIME_STATS_MAGIC    0x5233314au /* 'J13R' */
#define J813S_RUNTIME_STATS_VERSION  1u

typedef struct _DIRECT_SESSION_IRQ_ENTRY {
    uint64_t Low;
    uint64_t High;
    uint64_t RxTimeUs;
} J813S_IRQ_ENTRY;

typedef struct _DIRECT_SESSION_IRQ_STATE {
    PUCHAR Mailbox;
    SIZE_T MailboxLength;
    BOOLEAN PostOffice;
    volatile LONG Armed;         /* 0=off (2-IRQ poll), 1=active, 2=silence */
    volatile LONG InBoot;        /* 1 during StartDevice, 0 in runtime */
    volatile LONG Observed;      /* 1 once real DIRQL AIC 779 RX observed */
    volatile LONG ProducerBusy;  /* non-blocking DIRQL exclusion */
    volatile LONG Redrain;       /* re-drain signal for concurrent ISR */
    volatile LONG Head;
    volatile LONG Tail;
    J813S_IRQ_ENTRY Entries[J813S_IRQ_RING_SIZE];
    KDPC WakeDpc;
    BOOLEAN WakeDpcInitialized;
    APPLE_DISPLAY_DIRECT_SYNC_EXEC SyncExec;
    PVOID SyncContext;
    volatile LONG EntriesCount;
    volatile LONG MsgsCount;
    volatile LONG DropsCount;
    volatile LONG SilenceDiscards;
    volatile LONG DpcWakes;
    volatile LONG RpcWakes;
    volatile LONG MaxDepth;
    volatile LONG FallbackSyncDrains;
    volatile LONG64 LastRxTimeUs;
} J813S_IRQ_STATE;

static J813S_IRQ_STATE J813sIrq;

typedef struct _DIRECT_SESSION_RUNTIME_STATS_RECORD {
    uint32_t magic;
    uint32_t version;
    uint32_t size;
    uint32_t dcp_irq_armed;
    uint32_t dcp_irq_observed;
    uint32_t dcp_irq_entries;
    uint32_t dcp_irq_msgs;
    uint32_t dcp_irq_drops;
    uint32_t dcp_irq_silence_discards;
    uint32_t dcp_irq_dpc_wakes;
    uint32_t dcp_irq_rpc_wakes;
    uint32_t dcp_irq_max_depth;
    uint32_t dcp_irq_fallback_syncs;
    uint32_t d590_irq_count;
    uint32_t d590_poll_count;
    uint32_t d590_last_latency_us;
    uint32_t d590_max_latency_us;
    uint32_t service_wake_irq;
    uint32_t service_wake_timer;
    uint32_t service_wake_cursor;
    uint32_t cursor_ready;
    uint32_t cursor_slot;
    uint32_t cursor_visible;
    uint32_t cursor_shape_calls;
    uint32_t cursor_pos_calls;
    uint32_t cursor_piggyback_swaps;
    uint32_t cursor_standalone_swaps;
    uint32_t cursor_swap_errors;
    uint32_t cursor_last_submit_ret;
    int32_t  cursor_last_x;
    int32_t  cursor_last_y;
    uint32_t cursor_last_w;
    uint32_t cursor_last_h;
} J813S_RUNTIME_STATS_RECORD;

/* High-resolution monotonic microsecond clock legal at any IRQL (including
 * DIRQL in AppleDisplayDirectInterruptRoutine and J813sIrqSyncDrainOneDirql).
 * Shared by both the ISR and J813sServiceThread so RxTimeUs and service
 * timestamps use the exact same timebase without 0-15.625 ms coarse-clock
 * skew and without touching KiUpdateTime seqlocks at DIRQL. */
static uint64_t J813sNowUsAnyIrql(VOID)
{
#if defined(_M_ARM64)
    {
        uint64_t Ticks;
        uint64_t Freq;

        __isb(_ARM64_BARRIER_SY);
        Ticks = (uint64_t)_ReadStatusReg(ARM64_SYSREG(3, 3, 14, 0, 1));
        Freq = (uint64_t)_ReadStatusReg(ARM64_SYSREG(3, 3, 14, 0, 0));
        if (Freq != 0u) {
            return (Ticks / Freq) * UINT64_C(1000000) +
                   ((Ticks % Freq) * UINT64_C(1000000)) / Freq;
        }
    }
#endif
    {
        LARGE_INTEGER Freq;
        LARGE_INTEGER Ticks = KeQueryPerformanceCounter(&Freq);
        if (Freq.QuadPart > 0 && Ticks.QuadPart >= 0) {
            uint64_t t = (uint64_t)Ticks.QuadPart;
            uint64_t f = (uint64_t)Freq.QuadPart;
            return (t / f) * UINT64_C(1000000) +
                   ((t % f) * UINT64_C(1000000)) / f;
        }
        return (uint64_t)KeQueryInterruptTime() / 10u;
    }
}

static volatile LONG J813sProtoOverride = ASI_DCP_PROTO_OVERRIDE_NONE;

VOID AppleDisplayDirectSetFirmwareProtoOverride(_In_ uint32_t ProtoOverride)
{
    if (ProtoOverride <= ASI_DCP_PROTO_OVERRIDE_V27_3)
        (VOID)InterlockedExchange(&J813sProtoOverride, (LONG)ProtoOverride);
}

static ULONG J813sIrqRingDepth(VOID)
{
    ULONG head = (ULONG)InterlockedCompareExchange(&J813sIrq.Head, 0, 0);
    ULONG tail = (ULONG)InterlockedCompareExchange(&J813sIrq.Tail, 0, 0);
    return (tail - head) & J813S_IRQ_RING_MASK;
}

static BOOLEAN J813sIrqRingPop(uint64_t *Low, uint64_t *High, uint64_t *RxTimeUs)
{
    ULONG head = (ULONG)InterlockedCompareExchange(&J813sIrq.Head, 0, 0);
    ULONG tail = (ULONG)InterlockedCompareExchange(&J813sIrq.Tail, 0, 0);
    ULONG next;

    if (head == tail)
        return FALSE;
    KeMemoryBarrier();
    *Low = J813sIrq.Entries[head & J813S_IRQ_RING_MASK].Low;
    *High = J813sIrq.Entries[head & J813S_IRQ_RING_MASK].High;
    if (RxTimeUs != NULL)
        *RxTimeUs = J813sIrq.Entries[head & J813S_IRQ_RING_MASK].RxTimeUs;
    next = (head + 1u) & J813S_IRQ_RING_MASK;
    KeMemoryBarrier();
    (VOID)InterlockedExchange(&J813sIrq.Head, (LONG)next);
    return TRUE;
}

typedef struct _DIRECT_SESSION_SYNC_DRAIN_CTX {
    uint64_t Low;
    uint64_t High;
    uint64_t RxTimeUs;
} J813S_SYNC_DRAIN_CTX;

static VOID J813sRawMailboxReadPair(PUCHAR Base, uint32_t Offset,
                                    uint64_t *Lo, uint64_t *Hi)
{
    uint64_t lo = 0, hi = 0;
#if defined(_M_ARM64)
    __asm__ __volatile__("ldp %0, %1, [%2]"
                         : "=&r"(lo), "=&r"(hi)
                         : "r"(Base + Offset)
                         : "memory");
#else
    lo = READ_REGISTER_ULONG64((volatile ULONG64 *)(Base + Offset));
    hi = READ_REGISTER_ULONG64((volatile ULONG64 *)(Base + Offset + 8u));
#endif
    *Lo = lo;
    *Hi = hi;
}

static VOID J813sRawMailboxWritePair(PUCHAR Base, uint32_t Offset,
                                     uint64_t Lo, uint64_t Hi)
{
#if defined(_M_ARM64)
    __asm__ __volatile__("stp %0, %1, [%2]"
                         :
                         : "r"(Lo), "r"(Hi), "r"(Base + Offset)
                         : "memory");
#else
    WRITE_REGISTER_ULONG64((volatile ULONG64 *)(Base + Offset), Lo);
    WRITE_REGISTER_ULONG64((volatile ULONG64 *)(Base + Offset + 8u), Hi);
#endif
}

static BOOLEAN J813sIrqSyncDrainOneDirql(PVOID Context)
{
    J813S_SYNC_DRAIN_CTX *Ctx = (J813S_SYNC_DRAIN_CTX *)Context;
    PUCHAR Base;

    if (Ctx == NULL)
        return FALSE;
    if (J813sIrqRingPop(&Ctx->Low, &Ctx->High, &Ctx->RxTimeUs))
        return TRUE;
    if (InterlockedCompareExchange(&J813sIrq.Armed, 0, 0) != 1)
        return FALSE;
    Base = J813sIrq.Mailbox;
    if (Base == NULL)
        return FALSE;
    if (J813sIrq.PostOffice) {
        if ((READ_REGISTER_ULONG((volatile ULONG *)(Base + 0x20u)) & 0xfu) == 0u)
            return FALSE;
        J813sRawMailboxReadPair(Base, 0u, &Ctx->Low, &Ctx->High);
    } else {
        if ((READ_REGISTER_ULONG((volatile ULONG *)(Base + NTASI_ASC_MBOX_I2A_CONTROL)) &
             NTASI_ASC_MBOX_CONTROL_EMPTY) != 0u)
            return FALSE;
        Ctx->Low = READ_REGISTER_ULONG64((volatile ULONG64 *)(Base + NTASI_ASC_MBOX_I2A_RECV0));
        Ctx->High = READ_REGISTER_ULONG64((volatile ULONG64 *)(Base + NTASI_ASC_MBOX_I2A_RECV1));
    }
    Ctx->RxTimeUs = J813sNowUsAnyIrql();
    return TRUE;
}

static BOOLEAN J813sIrqTryBootOrFallbackDrain(PDIRECT_SESSION_CONTEXT C)
{
    J813S_SYNC_DRAIN_CTX SyncCtx;
    BOOLEAN Got = FALSE;
    BOOLEAN InBoot = InterlockedCompareExchange(&J813sIrq.InBoot, 0, 0) != 0;

    if (J813sIrq.SyncExec != NULL && KeGetCurrentIrql() == PASSIVE_LEVEL) {
        NTSTATUS Status;

        RtlZeroMemory(&SyncCtx, sizeof(SyncCtx));
        Status = J813sIrq.SyncExec(
            J813sIrq.SyncContext, J813sIrqSyncDrainOneDirql, &SyncCtx, &Got);
        if (NT_SUCCESS(Status)) {
            if (Got) {
                C->RxLow = SyncCtx.Low;
                C->RxHigh = SyncCtx.High;
                C->RxTimeUs = SyncCtx.RxTimeUs;
                C->HasRxMsg = TRUE;
                C->PumpSpins = 0u;
                (VOID)InterlockedIncrement(&J813sIrq.FallbackSyncDrains);
                return TRUE;
            }
            return FALSE;
        }
        if (Status == STATUS_DEVICE_BUSY)
            return FALSE;
    }
    /* During StartDevice only: if dxgkrnl has not connected interrupts yet,
     * SyncExec fails and a direct read is exclusive with no live ISR. */
    if (InBoot && C->Mailbox != NULL) {
        if (C->Board != NULL && C->Board->asc_v8_postoffice != 0u) {
            if ((READ_REGISTER_ULONG((volatile ULONG *)(C->Mailbox + 0x20u)) &
                 0xfu) != 0u) {
                J813sRawMailboxReadPair(C->Mailbox, 0u, &C->RxLow, &C->RxHigh);
                C->RxTimeUs = J813sNowUsAnyIrql();
                C->HasRxMsg = TRUE;
                C->PumpSpins = 0u;
                return TRUE;
            }
        } else if ((READ_REGISTER_ULONG((volatile ULONG *)(C->Mailbox + NTASI_ASC_MBOX_I2A_CONTROL)) &
                    NTASI_ASC_MBOX_CONTROL_EMPTY) == 0u) {
            C->RxLow = READ_REGISTER_ULONG64((volatile ULONG64 *)(C->Mailbox + NTASI_ASC_MBOX_I2A_RECV0));
            C->RxHigh = READ_REGISTER_ULONG64((volatile ULONG64 *)(C->Mailbox + NTASI_ASC_MBOX_I2A_RECV1));
            C->RxTimeUs = J813sNowUsAnyIrql();
            C->HasRxMsg = TRUE;
            C->PumpSpins = 0u;
            return TRUE;
        }
    }
    return FALSE;
}

static VOID J813sIrqWakeDpcRoutine(
    _In_ PKDPC Dpc, _In_opt_ PVOID DeferredContext,
    _In_opt_ PVOID SystemArgument1, _In_opt_ PVOID SystemArgument2);

static PUCHAR J813sMap(uint64_t Physical, SIZE_T Length, BOOLEAN Writable);

NTSTATUS AppleDisplayDirectIrqPrepareEx(
    _In_ const struct asi_dcp_board_config *Board,
    _In_opt_ APPLE_DISPLAY_DIRECT_SYNC_EXEC SyncExec,
    _In_opt_ PVOID SyncContext)
{
    uint64_t MailboxPhys;
    SIZE_T MailboxLen;

    if (KeGetCurrentIrql() != PASSIVE_LEVEL || Board == NULL)
        return STATUS_INVALID_DEVICE_STATE;
    if (Board->asc_v8_postoffice != 0u) {
        MailboxPhys = Board->postoffice_mbox_pa;
        MailboxLen = Board->postoffice_mbox_length != 0u
                         ? (SIZE_T)Board->postoffice_mbox_length
                         : 0x80u;
    } else {
        MailboxPhys = Board->windows[ASI_DIRECT_DISP_3].start + Board->mailbox_offset;
        MailboxLen = J813S_PAGE;
    }
    if (J813sIrq.Mailbox == NULL) {
        J813sIrq.Mailbox = J813sMap(MailboxPhys, MailboxLen, TRUE);
        if (J813sIrq.Mailbox == NULL)
            return STATUS_INSUFFICIENT_RESOURCES;
        J813sIrq.MailboxLength = MailboxLen;
    }
    J813sIrq.PostOffice = (Board->asc_v8_postoffice != 0u);
    if (!J813sIrq.WakeDpcInitialized) {
        KeInitializeDpc(&J813sIrq.WakeDpc, J813sIrqWakeDpcRoutine, NULL);
        KeSetImportanceDpc(&J813sIrq.WakeDpc, HighImportance);
        J813sIrq.WakeDpcInitialized = TRUE;
    }
    J813sIrq.SyncExec = SyncExec;
    J813sIrq.SyncContext = SyncContext;
    (VOID)InterlockedExchange(&J813sIrq.Head, 0);
    (VOID)InterlockedExchange(&J813sIrq.Tail, 0);
    (VOID)InterlockedExchange(&J813sIrq.ProducerBusy, 0);
    (VOID)InterlockedExchange(&J813sIrq.Redrain, 0);
    (VOID)InterlockedExchange(&J813sIrq.Observed, 0);
    (VOID)InterlockedExchange(&J813sIrq.InBoot, 1);
    KeMemoryBarrier();
    (VOID)InterlockedExchange(&J813sIrq.Armed, 1);
    KeMemoryBarrier();
    return STATUS_SUCCESS;
}

NTSTATUS AppleDisplayDirectIrqPrepare(
    _In_opt_ APPLE_DISPLAY_DIRECT_SYNC_EXEC SyncExec,
    _In_opt_ PVOID SyncContext)
{
    return AppleDisplayDirectIrqPrepareEx(&asi_dcp_board_j813, SyncExec, SyncContext);
}

VOID AppleDisplayDirectIrqSilence(VOID)
{
    (VOID)InterlockedCompareExchange(&J813sIrq.Armed, 2, 1);
    KeMemoryBarrier();
}

BOOLEAN AppleDisplayDirectIrqActive(VOID)
{
    return InterlockedCompareExchange(&J813sIrq.Armed, 0, 0) == 1 &&
           J813sIrq.Mailbox != NULL;
}

BOOLEAN AppleDisplayDirectInterruptRoutine(_Out_opt_ BOOLEAN *WakeDpc)
{
    LONG Armed;
    PUCHAR Base;
    ULONG Count = 0u;
    BOOLEAN Claimed = FALSE;
    uint64_t RxTimeUs = 0u;

    if (WakeDpc != NULL)
        *WakeDpc = FALSE;
    Armed = InterlockedCompareExchange(&J813sIrq.Armed, 0, 0);
    Base = J813sIrq.Mailbox;
    if (Armed == 0 || Base == NULL)
        return FALSE;
    /* Fast exit on GFX/GFX1 line interrupts without dirtying ProducerBusy. */
    if (J813sIrq.PostOffice) {
        if ((READ_REGISTER_ULONG((volatile ULONG *)(Base + 0x20u)) & 0xfu) == 0u)
            return FALSE;
    } else if ((READ_REGISTER_ULONG((volatile ULONG *)(Base + NTASI_ASC_MBOX_I2A_CONTROL)) &
                NTASI_ASC_MBOX_CONTROL_EMPTY) != 0u) {
        return FALSE;
    }
    if (InterlockedCompareExchange(&J813sIrq.ProducerBusy, 1, 0) != 0) {
        (VOID)InterlockedExchange(&J813sIrq.Redrain, 1);
        return FALSE;
    }
    RxTimeUs = J813sNowUsAnyIrql();
    for (;;) {
        while (Count < J813S_IRQ_DRAIN_LIMIT &&
               (J813sIrq.PostOffice
                    ? ((READ_REGISTER_ULONG((volatile ULONG *)(Base + 0x20u)) &
                        0xfu) != 0u)
                    : ((READ_REGISTER_ULONG((volatile ULONG *)(Base + NTASI_ASC_MBOX_I2A_CONTROL)) &
                        NTASI_ASC_MBOX_CONTROL_EMPTY) == 0u))) {
            uint64_t Low = 0;
            uint64_t High = 0;
            if (J813sIrq.PostOffice) {
                J813sRawMailboxReadPair(Base, 0u, &Low, &High);
            } else {
                Low = READ_REGISTER_ULONG64(
                    (volatile ULONG64 *)(Base + NTASI_ASC_MBOX_I2A_RECV0));
                High = READ_REGISTER_ULONG64(
                    (volatile ULONG64 *)(Base + NTASI_ASC_MBOX_I2A_RECV1));
            }
            Claimed = TRUE;
            Count++;
            if (Armed == 2) {
                (VOID)InterlockedIncrement(&J813sIrq.SilenceDiscards);
                continue;
            }
            {
                ULONG Tail = (ULONG)InterlockedCompareExchange(&J813sIrq.Tail, 0, 0);
                ULONG Head = (ULONG)InterlockedCompareExchange(&J813sIrq.Head, 0, 0);
                ULONG Next = (Tail + 1u) & J813S_IRQ_RING_MASK;
                if (Next == (Head & J813S_IRQ_RING_MASK)) {
                    /* Pop-first invariant: drop on ring overflow, never storm level-high line. */
                    (VOID)InterlockedIncrement(&J813sIrq.DropsCount);
                } else {
                    ULONG Depth;
                    J813sIrq.Entries[Tail & J813S_IRQ_RING_MASK].Low = Low;
                    J813sIrq.Entries[Tail & J813S_IRQ_RING_MASK].High = High;
                    J813sIrq.Entries[Tail & J813S_IRQ_RING_MASK].RxTimeUs = RxTimeUs;
                    KeMemoryBarrier();
                    (VOID)InterlockedExchange(&J813sIrq.Tail, (LONG)Next);
                    Depth = (Next - Head) & J813S_IRQ_RING_MASK;
                    if ((LONG)Depth > InterlockedCompareExchange(&J813sIrq.MaxDepth, 0, 0))
                        (VOID)InterlockedExchange(&J813sIrq.MaxDepth, (LONG)Depth);
                }
            }
        }
        (VOID)InterlockedExchange(&J813sIrq.ProducerBusy, 0);
        KeMemoryBarrier();
        if (Count >= J813S_IRQ_DRAIN_LIMIT ||
            InterlockedExchange(&J813sIrq.Redrain, 0) == 0)
            break;
        if (InterlockedCompareExchange(&J813sIrq.ProducerBusy, 1, 0) != 0)
            break;
    }
    if (Count != 0u) {
        (VOID)InterlockedIncrement(&J813sIrq.EntriesCount);
        (VOID)InterlockedExchangeAdd(&J813sIrq.MsgsCount, (LONG)Count);
        if (Armed == 1) {
            (VOID)InterlockedExchange(&J813sIrq.Observed, 1);
            (VOID)InterlockedExchange64(&J813sIrq.LastRxTimeUs, (LONGLONG)RxTimeUs);
            if (J813sIrq.WakeDpcInitialized)
                (VOID)KeInsertQueueDpc(&J813sIrq.WakeDpc, NULL, NULL);
            if (WakeDpc != NULL)
                *WakeDpc = TRUE;
        }
    }
    return Claimed;
}

/* ---- Registers ---- */

static uint32_t J813sCpuRead32(void *Opaque, uint32_t Offset)
{
    PDIRECT_SESSION_CONTEXT C = Opaque;

    if ((Offset & 3u) != 0 || Offset > J813S_PAGE - sizeof(ULONG))
        return 0;
    return READ_REGISTER_ULONG((volatile ULONG *)(C->Asc + Offset));
}

static uint32_t J813sMailboxRead32(void *Opaque, uint32_t Offset)
{
    PDIRECT_SESSION_CONTEXT C = Opaque;
    SIZE_T Limit = C->MailboxLength != 0u ? C->MailboxLength : J813S_PAGE;

    if ((Offset & 3u) != 0 || Offset + sizeof(ULONG) > Limit)
        return 0;
    if (C->Board != NULL && C->Board->asc_v8_postoffice != 0u &&
        Offset == 0x20u &&
        InterlockedCompareExchange(&J813sIrq.Armed, 0, 0) == 1) {
        uint32_t TxStatus =
            READ_REGISTER_ULONG((volatile ULONG *)(C->Mailbox + 0x20u)) & ~0xfu;
        if (C->HasRxMsg)
            return TxStatus | 1u;
        if (J813sIrqRingPop(&C->RxLow, &C->RxHigh, &C->RxTimeUs)) {
            C->HasRxMsg = TRUE;
            C->PumpSpins = 0u;
            return TxStatus | 1u;
        }
        if (InterlockedCompareExchange(&J813sIrq.InBoot, 0, 0) != 0 ||
            InterlockedCompareExchange(&J813sIrq.Observed, 0, 0) == 0) {
            if (J813sIrqTryBootOrFallbackDrain(C))
                return TxStatus | 1u;
        }
        return TxStatus;
    }
    if (Offset == NTASI_ASC_MBOX_I2A_CONTROL &&
        InterlockedCompareExchange(&J813sIrq.Armed, 0, 0) == 1) {
        if (C->HasRxMsg)
            return 0u;
        if (J813sIrqRingPop(&C->RxLow, &C->RxHigh, &C->RxTimeUs)) {
            C->HasRxMsg = TRUE;
            C->PumpSpins = 0u;
            return 0u;
        }
        if (InterlockedCompareExchange(&J813sIrq.InBoot, 0, 0) != 0 ||
            InterlockedCompareExchange(&J813sIrq.Observed, 0, 0) == 0) {
            if (J813sIrqTryBootOrFallbackDrain(C))
                return 0u;
        }
        return NTASI_ASC_MBOX_CONTROL_EMPTY;
    }
    return READ_REGISTER_ULONG((volatile ULONG *)(C->Mailbox + Offset));
}

static uint64_t J813sMailboxRead64(void *Opaque, uint32_t Offset)
{
    PDIRECT_SESSION_CONTEXT C = Opaque;
    SIZE_T Limit = C->MailboxLength != 0u ? C->MailboxLength : J813S_PAGE;

    if ((Offset & 7u) != 0 || Offset + sizeof(ULONG64) > Limit)
        return 0;
    if (InterlockedCompareExchange(&J813sIrq.Armed, 0, 0) == 1) {
        if (Offset == NTASI_ASC_MBOX_I2A_RECV0)
            return C->RxLow;
        if (Offset == NTASI_ASC_MBOX_I2A_RECV1) {
            C->HasRxMsg = FALSE;
            return C->RxHigh;
        }
    }
    return READ_REGISTER_ULONG64((volatile ULONG64 *)(C->Mailbox + Offset));
}

static void J813sMailboxWrite64(void *Opaque, uint32_t Offset, uint64_t Value)
{
    PDIRECT_SESSION_CONTEXT C = Opaque;
    SIZE_T Limit = C->MailboxLength != 0u ? C->MailboxLength : J813S_PAGE;

    if ((Offset & 7u) != 0 || Offset + sizeof(ULONG64) > Limit)
        return;
    WRITE_REGISTER_ULONG64((volatile ULONG64 *)(C->Mailbox + Offset), Value);
}

static void J813sMailboxReadPair(void *Opaque, uint32_t Offset, uint64_t *Lo,
                                 uint64_t *Hi)
{
    PDIRECT_SESSION_CONTEXT C = Opaque;
    SIZE_T Limit = C->MailboxLength != 0u ? C->MailboxLength : J813S_PAGE;

    if (Lo == NULL || Hi == NULL || (Offset & 0xfu) != 0 ||
        Offset + 16u > Limit) {
        if (Lo != NULL)
            *Lo = 0;
        if (Hi != NULL)
            *Hi = 0;
        return;
    }
    if (Offset == 0u &&
        InterlockedCompareExchange(&J813sIrq.Armed, 0, 0) == 1) {
        *Lo = C->RxLow;
        *Hi = C->RxHigh;
        C->HasRxMsg = FALSE;
        return;
    }
    J813sRawMailboxReadPair(C->Mailbox, Offset, Lo, Hi);
}

static void J813sMailboxWritePair(void *Opaque, uint32_t Offset, uint64_t Lo,
                                  uint64_t Hi)
{
    PDIRECT_SESSION_CONTEXT C = Opaque;
    SIZE_T Limit = C->MailboxLength != 0u ? C->MailboxLength : J813S_PAGE;

    if ((Offset & 0xfu) != 0 || Offset + 16u > Limit)
        return;
    J813sRawMailboxWritePair(C->Mailbox, Offset, Lo, Hi);
}

static void J813sBarrier(void *Opaque)
{
    UNREFERENCED_PARAMETER(Opaque);
#if defined(_M_ARM64)
    __dsb(_ARM64_BARRIER_SY);
#else
    KeMemoryBarrier();
#endif
}

static int J813sDartRead32(void *Context, uint32_t Offset, uint32_t *Value)
{
    PDIRECT_SESSION_DART_WINDOW W = Context;

    if (W == NULL || Value == NULL || (Offset & 3u) != 0 ||
        Offset > W->Length - sizeof(ULONG))
        return -1;
    *Value = READ_REGISTER_ULONG((volatile ULONG *)(W->Base + Offset));
    return 0;
}

static int J813sDartWrite32(void *Context, uint32_t Offset, uint32_t Value)
{
    PDIRECT_SESSION_DART_WINDOW W = Context;

    if (W == NULL || (Offset & 3u) != 0 || Offset > W->Length - sizeof(ULONG))
        return -1;
    WRITE_REGISTER_ULONG((volatile ULONG *)(W->Base + Offset), Value);
    return 0;
}

/* Range build, ruling 6: each TLB_CMD poll of the range form waits 1 us
 * first, so J813S_RANGE_POLLS bounds it by time as Linux does
 * (read_poll_timeout_atomic, 1 us steps, 2000 us). */
#define J813S_RANGE_POLLS 2000u
static int J813sDartReadStalled(void *Context, uint32_t Offset,
                                uint32_t *Value)
{
    KeStallExecutionProcessor(1);
    return J813sDartRead32(Context, Offset, Value);
}

static int J813sDartBarrier(void *Context)
{
    UNREFERENCED_PARAMETER(Context);
#if defined(_M_ARM64)
    __dsb(_ARM64_BARRIER_SY);
#else
    KeMemoryBarrier();
#endif
    return 0;
}

/* ---- Memory (item 5): contiguous, 16-KiB aligned, non-cached ---- */

static PVOID J813sContiguous(PDIRECT_SESSION_CONTEXT C, SIZE_T Size,
                             uint64_t *AlignedPhysical, SIZE_T *Offset)
{
    PHYSICAL_ADDRESS Lowest, Highest, Boundary, Physical;
    PVOID Raw;
    SIZE_T Skip;

    Lowest.QuadPart = 0;
    Highest.QuadPart = (LONGLONG)C->HighestPhysical;
    Boundary.QuadPart = 0;
    Raw = MmAllocateContiguousMemorySpecifyCache(Size + J813S_PAGE - 1u,
                                                 Lowest, Highest, Boundary,
                                                 MmNonCached);
    if (Raw == NULL)
        return NULL;
    Physical = MmGetPhysicalAddress(Raw);
    Skip = (SIZE_T)((J813S_PAGE - ((uint64_t)Physical.QuadPart &
                                   (J813S_PAGE - 1u))) &
                    (J813S_PAGE - 1u));
    if (Physical.QuadPart <= 0 ||
        (uint64_t)Physical.QuadPart + Skip + Size - 1u > C->HighestPhysical) {
        MmFreeContiguousMemory(Raw);
        return NULL;
    }
    *AlignedPhysical = (uint64_t)Physical.QuadPart + Skip;
    *Offset = Skip;
    return Raw;
}

static int J813sAllocatePages(void *Opaque, size_t Size,
                              struct asi_direct_pages *Pages)
{
    PDIRECT_SESSION_CONTEXT C = Opaque;
    PDIRECT_SESSION_ALLOCATION A;
    SIZE_T Count, CookieSize, Offset = 0, Index;
    uint64_t Physical = 0;
    PVOID Raw;

    if (Pages == NULL || Size == 0 || (Size & (J813S_PAGE - 1u)) != 0)
        return -1;
    Count = Size / J813S_PAGE;
    CookieSize = FIELD_OFFSET(J813S_ALLOCATION, PhysicalPages) +
                 Count * sizeof(uint64_t);
    A = ExAllocatePool2(POOL_FLAG_NON_PAGED, CookieSize, J813S_TAG);
    if (A == NULL)
        return -1;
    Raw = J813sContiguous(C, Size, &Physical, &Offset);
    if (Raw == NULL) {
        ExFreePoolWithTag(A, J813S_TAG);
        return -1;
    }
    A->RawVa = Raw;
    A->PageCount = Count;
    for (Index = 0; Index < Count; Index++)
        A->PhysicalPages[Index] = Physical + (uint64_t)Index * J813S_PAGE;
    Pages->cpu_address = (uint8_t *)Raw + Offset;
    Pages->size = Size;
    Pages->physical_pages = A->PhysicalPages;
    Pages->page_count = Count;
    Pages->cookie = A;
    RtlZeroMemory(Pages->cpu_address, Size);
    C->Gate->allocations++;
    C->Gate->allocated_bytes += Size;
    return 0;
}

/* The core calls this only for memory the DCP never saw or released. */
static void J813sReleasePages(void *Opaque, struct asi_direct_pages *Pages)
{
    PDIRECT_SESSION_CONTEXT C = Opaque;
    PDIRECT_SESSION_ALLOCATION A;

    if (Pages == NULL || Pages->cookie == NULL)
        return;
    A = Pages->cookie;
    MmFreeContiguousMemory(A->RawVa);
    ExFreePoolWithTag(A, J813S_TAG);
    C->Gate->allocations--;
    C->Gate->allocated_bytes -= Pages->size;
}

static int J813sAllocateTable(void *Opaque, uint64_t **CpuAddress,
                              uint64_t *PhysicalAddress)
{
    PDIRECT_SESSION_CONTEXT C = Opaque;
    SIZE_T Offset = 0;
    uint64_t Physical = 0;
    PVOID Raw;

    if (CpuAddress == NULL || PhysicalAddress == NULL)
        return -1;
    /* One 16-KiB-aligned page carved from a slightly larger allocation. */
    Raw = J813sContiguous(C, J813S_PAGE, &Physical, &Offset);
    if (Raw == NULL)
        return -1;
    RtlZeroMemory((PUCHAR)Raw + Offset, J813S_PAGE);
    *CpuAddress = (uint64_t *)((PUCHAR)Raw + Offset);
    *PhysicalAddress = Physical;
    C->Gate->tables++;
    return 0;
}

static void J813sReleaseTable(void *Opaque, uint64_t *CpuAddress,
                              uint64_t PhysicalAddress)
{
    UNREFERENCED_PARAMETER(Opaque);
    UNREFERENCED_PARAMETER(CpuAddress);
    UNREFERENCED_PARAMETER(PhysicalAddress);
    /* Called only for a table the DART never saw. It is kept anyway: the
     * aligned address does not give back the raw allocation, and leaking
     * one page in a one-shot gate is harmless. */
}

/* Item 6: DCP stream on the DCP DART, scanout and PIODMA streams on disp0's.
 * Dispatched by stream index (not SID alone) because J313 uses SID 0 on both
 * dart-dcp and dart-disp0. */
static int J813sInvalidateStream(void *Opaque, uint32_t Stream, uint32_t Sid)
{
    PDIRECT_SESSION_CONTEXT C = Opaque;
    const struct asi_dcp_board_config *Board =
        C->Board != NULL ? C->Board : &asi_dcp_board_j813;
    const struct ntasi_dart_t8110_handoff_mmio_io *Io;
    uint32_t Reads = 0;
    int Status;

    if (Board->dart_gen3 != 0u) {
        if (Stream >= ASI_DIRECT_STREAM_COUNT)
            return -1;
        C->Gate->streams[Stream].invalidations++;
#if defined(_M_ARM64)
        {
            register ULONGLONG x0 __asm__("x0") = ASI_J804_DISP_TLBI_HVC_CALL;
            register ULONGLONG x1 __asm__("x1") = (ULONGLONG)Stream;
            register ULONGLONG x2 __asm__("x2") = (ULONGLONG)Sid;

            __dsb(_ARM64_BARRIER_SY);
            __asm__ __volatile__("hvc #0"
                                 : "+r"(x0), "+r"(x1), "+r"(x2)
                                 :
                                 : "x3", "memory");
            if (x0 != ASI_J804_DISP_TLBI_HVC_ACK || x1 != 0ULL) {
                C->Gate->streams[Stream].invalidate_failures++;
                return -1;
            }
            return 0;
        }
#else
        C->Gate->streams[Stream].invalidate_failures++;
        return -1;
#endif
    }

    if (Stream == ASI_DIRECT_STREAM_DCP) {
        Io = &C->DcpDartIo;
    } else if (Stream == ASI_DIRECT_STREAM_PIODMA ||
               Stream == ASI_DIRECT_STREAM_SCANOUT) {
        Io = &C->Disp0DartIo;
    } else {
        return -1;
    }
    {
        /* Ruling E: every poll bounded by time, 1 us steps (Linux). */
        struct ntasi_dart_t8110_handoff_mmio_io Timed = *Io;

        Timed.read32 = J813sDartReadStalled;
        Status = Board->dart_t8020
                     ? ntasi_dart_t8020_handoff_invalidate(
                           &Timed, Sid, J813S_RANGE_POLLS, &Reads)
                     : ntasi_dart_t8110_handoff_invalidate(
                           &Timed, Sid, J813S_RANGE_POLLS, &Reads);
    }
    C->Gate->streams[Stream].invalidations++;
    if (Status != NTASI_DART_T8110_HANDOFF_MMIO_OK) {
        C->Gate->streams[Stream].invalidate_failures++;
        return Status == NTASI_DART_T8110_HANDOFF_MMIO_ERR_TIMEOUT
                   ? ASI_DIRECT_INVALIDATE_TIMEOUT
                   : -1;
    }
    return 0;
}

static int J813sInvalidate(void *Opaque, uint32_t Sid)
{
    PDIRECT_SESSION_CONTEXT C = Opaque;
    const struct asi_dcp_board_config *Board =
        C->Board != NULL ? C->Board : &asi_dcp_board_j813;

    if (Sid == Board->sid_dcp)
        return J813sInvalidateStream(Opaque, ASI_DIRECT_STREAM_DCP, Sid);
    if (Sid == Board->sid_piodma)
        return J813sInvalidateStream(Opaque, ASI_DIRECT_STREAM_PIODMA, Sid);
    if (Sid == Board->sid_scanout)
        return J813sInvalidateStream(Opaque, ASI_DIRECT_STREAM_SCANOUT, Sid);
    return -1;
}

/* Range build, R1/R5/R8: the scanout stream's range form on disp0's DART,
 * only on a v2.2+ DART (both J813 DARTs are v2.4); never a whole-stream
 * fallback. */
static int J813sInvalidateRange(void *Opaque, uint32_t Sid, uint64_t First,
                                uint64_t Last)
{
    PDIRECT_SESSION_CONTEXT C = Opaque;
    const struct asi_dcp_board_config *Board =
        C->Board != NULL ? C->Board : &asi_dcp_board_j813;
    struct asi_direct_gate_stream *G = &C->Gate->streams[ASI_DIRECT_STREAM_SCANOUT];
    uint32_t Params3 = 0, Reads = 0;
    int Status;

    if (Sid != Board->sid_scanout || !Board->require_range_inv ||
        J813sDartRead32(&C->Disp0Dart, ASI_DIRECT_DART_PARAMS3, &Params3) != 0 ||
        (Params3 & 0xffffu) < 0x0202u)
        return -1;
    {
        struct ntasi_dart_t8110_handoff_mmio_io Io = C->Disp0DartIo;

        Io.read32 = J813sDartReadStalled;
        Status = ntasi_dart_t8110_handoff_invalidate_range(
            &Io, Sid, First, Last, J813S_RANGE_POLLS, &Reads);
    }
    G->invalidations++;
    if (Status != NTASI_DART_T8110_HANDOFF_MMIO_OK) {
        G->invalidate_failures++;
        return Status == NTASI_DART_T8110_HANDOFF_MMIO_ERR_TIMEOUT
                   ? ASI_DIRECT_INVALIDATE_TIMEOUT
                   : -1;
    }
    return 0;
}

/* Range build, D1/D2: read-only fault state through the session's own
 * windows (nothing is written; the bitmap and BLOCK_ERROR clear on write).
 * On < v2.2 DARTs (e.g. T6031, 0x4000 MMIO window), reads legacy ERROR and
 * ERROR_ADDR_LO/HI within 0x4000 without touching +0x4000/+0x8000. */
static int J813sDartErrors(void *Opaque, struct asi_direct_dart_snapshot *Snap)
{
    PDIRECT_SESSION_CONTEXT C = Opaque;
    const struct asi_dcp_board_config *Board =
        C->Board != NULL ? C->Board : &asi_dcp_board_j813;
    uint32_t Disp0Params3 = 0, DcpParams3 = 0;

    if (Board->dart_t8020) {
        uint32_t Disp0Err = 0, DcpErr = 0;

        /* T8020 fault registers (+0x40/+0x50/+0x54/+0x60). Never read T8110's
         * +0x100 here: on T8020 that offset is TCR[0] (TRANSLATE_ENABLE). */
        if (J813sDartRead32(&C->Disp0Dart, NTASI_DART_T8020_HANDOFF_ERROR_OFFSET,
                            &Disp0Err) != 0 ||
            J813sDartRead32(&C->Disp0Dart,
                            NTASI_DART_T8020_HANDOFF_ERROR_ADDR_LO_OFFSET,
                            &Snap->sid0_lo) != 0 ||
            J813sDartRead32(&C->Disp0Dart,
                            NTASI_DART_T8020_HANDOFF_ERROR_ADDR_HI_OFFSET,
                            &Snap->sid0_hi) != 0 ||
            J813sDartRead32(&C->Disp0Dart, NTASI_DART_T8020_HANDOFF_CONFIG_OFFSET,
                            &Snap->disp0_diag) != 0 ||
            J813sDartRead32(&C->DcpDart, NTASI_DART_T8020_HANDOFF_ERROR_OFFSET,
                            &DcpErr) != 0 ||
            J813sDartRead32(&C->DcpDart,
                            NTASI_DART_T8020_HANDOFF_ERROR_ADDR_LO_OFFSET,
                            &Snap->sid23_lo) != 0 ||
            J813sDartRead32(&C->DcpDart,
                            NTASI_DART_T8020_HANDOFF_ERROR_ADDR_HI_OFFSET,
                            &Snap->sid23_hi) != 0 ||
            J813sDartRead32(&C->DcpDart, NTASI_DART_T8020_HANDOFF_CONFIG_OFFSET,
                            &Snap->dcp_diag) != 0)
            return ASI_DIRECT_ERR_MAP;
        Snap->disp0_block = Disp0Err;
        Snap->disp0_bitmap =
            (Disp0Err & NTASI_DART_T8020_HANDOFF_ERROR_FLAG) != 0u
                ? (UINT32_C(1) << ((Disp0Err &
                                    NTASI_DART_T8020_HANDOFF_ERROR_STREAM_MASK) >>
                                   NTASI_DART_T8020_HANDOFF_ERROR_STREAM_SHIFT))
                : 0u;
        Snap->dcp_block = DcpErr;
        Snap->dcp_bitmap =
            (DcpErr & NTASI_DART_T8020_HANDOFF_ERROR_FLAG) != 0u
                ? (UINT32_C(1) << ((DcpErr &
                                    NTASI_DART_T8020_HANDOFF_ERROR_STREAM_MASK) >>
                                   NTASI_DART_T8020_HANDOFF_ERROR_STREAM_SHIFT))
                : 0u;
        return 0;
    }

    if (J813sDartRead32(&C->Disp0Dart, ASI_DIRECT_DART_PARAMS3, &Disp0Params3) != 0 ||
        J813sDartRead32(&C->DcpDart, ASI_DIRECT_DART_PARAMS3, &DcpParams3) != 0)
        return ASI_DIRECT_ERR_MAP;

    if ((Disp0Params3 & 0xffffu) >= 0x0202u &&
        C->Disp0Dart.Length >= 0x9000u) {
        const uint32_t S0 = ASI_DIRECT_DART_ERR_SID(Board->sid_scanout);
        const uint32_t S16 = ASI_DIRECT_DART_ERR_SID(Board->sid_piodma);

        if (J813sDartRead32(&C->Disp0Dart, ASI_DIRECT_DART_EXCEPTION,
                            &Snap->disp0_bitmap) != 0 ||
            J813sDartRead32(&C->Disp0Dart, ASI_DIRECT_DART_BLOCK_ERROR,
                            &Snap->disp0_block) != 0 ||
            J813sDartRead32(&C->Disp0Dart, S0 + ASI_DIRECT_DART_ERR_SID_STATUS,
                            &Snap->sid0_status) != 0 ||
            J813sDartRead32(&C->Disp0Dart, S0 + ASI_DIRECT_DART_ERR_SID_ADDR_LO,
                            &Snap->sid0_lo) != 0 ||
            J813sDartRead32(&C->Disp0Dart, S0 + ASI_DIRECT_DART_ERR_SID_ADDR_HI,
                            &Snap->sid0_hi) != 0 ||
            J813sDartRead32(&C->Disp0Dart, S16 + ASI_DIRECT_DART_ERR_SID_STATUS,
                            &Snap->sid16_status) != 0 ||
            J813sDartRead32(&C->Disp0Dart, S16 + ASI_DIRECT_DART_ERR_SID_ADDR_LO,
                            &Snap->sid16_lo) != 0 ||
            J813sDartRead32(&C->Disp0Dart, S16 + ASI_DIRECT_DART_ERR_SID_ADDR_HI,
                            &Snap->sid16_hi) != 0 ||
            J813sDartRead32(&C->Disp0Dart, ASI_DIRECT_DART_DIAG_LOCK,
                            &Snap->disp0_diag) != 0)
            return ASI_DIRECT_ERR_MAP;
    } else {
        if (J813sDartRead32(&C->Disp0Dart, ASI_DIRECT_DART_ERROR,
                            &Snap->disp0_block) != 0 ||
            J813sDartRead32(&C->Disp0Dart, ASI_DIRECT_DART_ERROR_ADDR_LO,
                            &Snap->sid0_lo) != 0 ||
            J813sDartRead32(&C->Disp0Dart, ASI_DIRECT_DART_ERROR_ADDR_HI,
                            &Snap->sid0_hi) != 0)
            return ASI_DIRECT_ERR_MAP;
        Snap->disp0_bitmap =
            Snap->disp0_block != 0 ? (UINT32_C(1) << Board->sid_scanout) : 0u;
    }

    if ((DcpParams3 & 0xffffu) >= 0x0202u &&
        C->DcpDart.Length >= 0x9000u) {
        const uint32_t S23 = ASI_DIRECT_DART_ERR_SID(Board->sid_dcp);

        if (J813sDartRead32(&C->DcpDart, ASI_DIRECT_DART_EXCEPTION,
                            &Snap->dcp_bitmap) != 0 ||
            J813sDartRead32(&C->DcpDart, ASI_DIRECT_DART_BLOCK_ERROR,
                            &Snap->dcp_block) != 0 ||
            J813sDartRead32(&C->DcpDart, S23 + ASI_DIRECT_DART_ERR_SID_STATUS,
                            &Snap->sid23_status) != 0 ||
            J813sDartRead32(&C->DcpDart, S23 + ASI_DIRECT_DART_ERR_SID_ADDR_LO,
                            &Snap->sid23_lo) != 0 ||
            J813sDartRead32(&C->DcpDart, S23 + ASI_DIRECT_DART_ERR_SID_ADDR_HI,
                            &Snap->sid23_hi) != 0 ||
            J813sDartRead32(&C->DcpDart, ASI_DIRECT_DART_DIAG_LOCK,
                            &Snap->dcp_diag) != 0)
            return ASI_DIRECT_ERR_MAP;
    } else {
        if (J813sDartRead32(&C->DcpDart, ASI_DIRECT_DART_ERROR,
                            &Snap->dcp_block) != 0 ||
            J813sDartRead32(&C->DcpDart, ASI_DIRECT_DART_ERROR_ADDR_LO,
                            &Snap->sid23_lo) != 0 ||
            J813sDartRead32(&C->DcpDart, ASI_DIRECT_DART_ERROR_ADDR_HI,
                            &Snap->sid23_hi) != 0)
            return ASI_DIRECT_ERR_MAP;
        Snap->dcp_bitmap =
            Snap->dcp_block != 0 ? (UINT32_C(1) << Board->sid_dcp) : 0u;
    }
    return 0;
}

/* ---- Time, properties, crash ---- */

static VOID J813sPumpWaitIrq(PDIRECT_SESSION_CONTEXT C);

static int J813sPump(void *Opaque)
{
    PDIRECT_SESSION_CONTEXT C = Opaque;

    if (C != NULL &&
        InterlockedCompareExchange(&J813sIrq.Armed, 0, 0) == 1 &&
        InterlockedCompareExchange(&J813sIrq.Observed, 0, 0) != 0 &&
        KeGetCurrentIrql() <= APC_LEVEL) {
        if (J813sIrqRingDepth() != 0u)
            return 0;
        if (C->PumpSpins < 10u) {
            C->PumpSpins++;
            KeStallExecutionProcessor(J813S_STALL_US);
            return 0;
        }
        J813sPumpWaitIrq(C);
        return 0;
    }
    KeStallExecutionProcessor(J813S_STALL_US);
    return 0;
}

static uint64_t J813sNowUs(void *Opaque)
{
    UNREFERENCED_PARAMETER(Opaque);
    return J813sNowUsAnyIrql();
}

/* D209: Unix epoch milliseconds (item 14). */
static uint64_t J813sWallClockMs(void *Opaque)
{
    LARGE_INTEGER Now;

    UNREFERENCED_PARAMETER(Opaque);
    KeQuerySystemTime(&Now);
    if (Now.QuadPart < J813S_UNIX_EPOCH_100NS)
        return 0;
    return (uint64_t)(Now.QuadPart - J813S_UNIX_EPOCH_100NS) / 10000u;
}

static int J813sPropAlloc(void *Opaque, size_t Size, void **Buffer)
{
    UNREFERENCED_PARAMETER(Opaque);
    if (Buffer == NULL || Size == 0)
        return -1;
    *Buffer = ExAllocatePool2(POOL_FLAG_NON_PAGED, Size, J813S_TAG);
    return *Buffer != NULL ? 0 : -1;
}

static void J813sPropFree(void *Opaque, void *Buffer)
{
    UNREFERENCED_PARAMETER(Opaque);
    if (Buffer != NULL)
        ExFreePoolWithTag(Buffer, J813S_TAG);
}

static VOID J813sCrashPending(PDIRECT_SESSION_CONTEXT C);

static void J813sCrashed(void *Opaque,
                         const struct ntasi_rtkit_shared_buffer *Crashlog)
{
    /* Item 75: the owner's service thread copies the crashlog (PASSIVE,
     * outside the owner lock); this may run under that lock. */
    J813sCrashPending(Opaque);
    /* A firmware-placed crashlog has no CPU mapping (cpu_address NULL). */
    DbgPrintEx(DPFLTR_IHVVIDEO_ID, DPFLTR_ERROR_LEVEL,
               "AppleDisplay: J813 DCP crashed (crashlog iova %llx)\n",
               Crashlog != NULL ? (unsigned long long)Crashlog->device_address
                                : 0ull);
}

/* Unshifted hardware continuous counter scaled to DCP firmware 27.x's 24 MHz
 * timebase (Linux dcp_swap_time()). On T6031 (M3 Max) CNTFRQ_EL0 is 1 GHz and
 * CNTVCT_EL0 is shifted by stolen time, so read CNTPCT_EL0 and scale to 24 MHz
 * without 64-bit overflow. */
static uint64_t J813sNowTicks24Mhz(void *Opaque)
{
    UNREFERENCED_PARAMETER(Opaque);
#if defined(_M_ARM64)
    {
        uint64_t Ticks =
            (uint64_t)_ReadStatusReg(ARM64_SYSREG(3, 3, 14, 0, 1));
        uint64_t Freq =
            (uint64_t)_ReadStatusReg(ARM64_SYSREG(3, 3, 14, 0, 0));

        if (Freq != 0u && Freq != UINT64_C(24000000)) {
            return (Ticks / Freq) * UINT64_C(24000000) +
                   ((Ticks % Freq) * UINT64_C(24000000)) / Freq;
        }
        return Ticks;
    }
#else
    return 0u;
#endif
}

/* ---- T8142 (J813) DCP S2R hardware power-off / warm-restart ---- */

#define J813S_T8142_PMGR_PS_PA       UINT64_C(0x380700000)
#define J813S_T8142_PMGR_PS_LEN      0x14000u
#define J813S_T8142_PMGR_PWRGATE_PA  UINT64_C(0x380724000)
#define J813S_T8142_PMGR_PWRGATE_LEN 0x2000u
#define J813S_T8142_PSWRDIS_PAGE_PA  UINT64_C(0x380717000)
#define J813S_T8142_PSWRDIS_OFF      0xfdcu
#define J813S_T8142_PSWRDIS_BIT      (1u << 6)

#define J813S_T6030_PMGR_PS_PA       UINT64_C(0x350700000)
#define J813S_T6030_PMGR_PS_LEN      0x14000u
#define J813S_T6030_PMGR_PWRGATE_PA  UINT64_C(0x350724000)
#define J813S_T6030_PMGR_PWRGATE_LEN 0x1000u

#define J813S_T6031_PMGR_PS_PA       UINT64_C(0x292280000)
#define J813S_T6031_PMGR_PS_LEN      0xc000u
#define J813S_T6031_PMGR_PWRGATE_PA  UINT64_C(0x292290000)
#define J813S_T6031_PMGR_PWRGATE_LEN 0x4000u

#define J813S_T8132_PMGR_PS_PA       UINT64_C(0x380700000)
#define J813S_T8132_PMGR_PS_LEN      0x14000u
#define J813S_T8132_PMGR_PWRGATE_PA  UINT64_C(0x380724000)
#define J813S_T8132_PMGR_PWRGATE_LEN 0x2000u

#define J813S_T6040_PMGR_PS_PA       UINT64_C(0x502280000)
#define J813S_T6040_PMGR_PS_LEN      0x14000u
#define J813S_T6040_PMGR_PWRGATE_PA  UINT64_C(0x5022a0000)
#define J813S_T6040_PMGR_PWRGATE_LEN 0x4000u

#define J813S_ASC_CPU_CONTROL        0x44u
#define J813S_ASC_CPU_STATUS         0x48u
#define J813S_ASC_CPU_STATUS_IDLE    (1u << 0)
#define J813S_ASC_CPU_STATUS_STOPPED (1u << 4)

#define J813S_DART_TLB_CMD           0x80u
#define J813S_DART_TLB_CMD_BUSY      (1u << 31)
#define J813S_DART_TLB_CMD_PWRDOWN   0xa000u
#define J813S_DART_V1_ERROR          0x100u
#define J813S_DART_V1_ERROR_MASK     0x104u
#define J813S_DART_DIAG_LOCK         0x210u
#define J813S_DART_ERR_IRQ_STATUS    0x704u
#define J813S_DART_ENABLE_STREAMS    0xc00u
#define J813S_DART_DISABLE_STREAMS   0xc20u
#define J813S_DART_EXCEPTION0        0x4000u
#define J813S_DART_V2_ERROR_MASK     0x4060u

static NTSTATUS J813sOpenParamsKey(ACCESS_MASK Access, PHANDLE OutKey)
{
    static const PCWSTR kPaths[2] = {
        L"\\Registry\\Machine\\SYSTEM\\CurrentControlSet\\Services\\AppleAgxWddm\\Parameters",
        L"\\Registry\\Machine\\SYSTEM\\CurrentControlSet\\Services\\AppleDisplay\\Parameters",
    };
    for (ULONG i = 0; i < 2u; i++) {
        UNICODE_STRING Path;
        OBJECT_ATTRIBUTES Attr;
        NTSTATUS Status;

        RtlInitUnicodeString(&Path, kPaths[i]);
        InitializeObjectAttributes(&Attr, &Path,
                                   OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE,
                                   NULL, NULL);
        Status = ZwOpenKey(OutKey, Access, &Attr);
        if (NT_SUCCESS(Status))
            return Status;
    }
    return STATUS_OBJECT_NAME_NOT_FOUND;
}

static BOOLEAN J813sReadS2rEnableFlag(VOID)
{
    UNICODE_STRING Name;
    HANDLE Key = NULL;
    UCHAR Buf[sizeof(KEY_VALUE_PARTIAL_INFORMATION) + sizeof(ULONG)];
    PKEY_VALUE_PARTIAL_INFORMATION Info = (PKEY_VALUE_PARTIAL_INFORMATION)Buf;
    ULONG Bytes = 0;
    NTSTATUS Status;

    /* Default ON for supported boards with verified S2R layouts (T8142/T6030/T6031);
     * explicit DcpS2rEnable = 0 in Parameters acts as a kill-switch. */
    Status = J813sOpenParamsKey(KEY_QUERY_VALUE, &Key);
    if (!NT_SUCCESS(Status))
        return TRUE;
    RtlInitUnicodeString(&Name, L"DcpS2rEnable");
    Status = ZwQueryValueKey(Key, &Name, KeyValuePartialInformation, Buf,
                             sizeof(Buf), &Bytes);
    ZwClose(Key);
    if (NT_SUCCESS(Status) && Info->Type == REG_DWORD &&
        Info->DataLength == sizeof(ULONG)) {
        ULONG Val = 0;
        RtlCopyMemory(&Val, Info->Data, sizeof(ULONG));
        return Val != 0u;
    }
    return TRUE;
}

static VOID J813sWriteS2rTelemetry(const struct asi_direct_session *Session,
                                   const J813S_CONTEXT *C)
{
    HANDLE Key = NULL;
    static const PCWSTR Names[] = {
        L"DcpS2rSuspends", L"DcpS2rResumes", L"DcpS2rLastStep",
        L"DcpS2rLastStatus", L"DcpS2rCpuPsOff", L"DcpS2rCpuPsOn",
        L"DcpS2rDiag1", L"DcpS2rDiag2", L"DcpS2rDiag3", L"DcpS2rDiag4",
        L"DcpDarkUnmaps", L"DcpDarkFlushes", L"DcpDarkSlots",
    };
    ULONG Vals[RTL_NUMBER_OF(Names)];
    ULONG LastCbTag = 0;
    ULONG LastDeclTag = 0;

    if (Session == NULL || C == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return;
    if (Session->dcpep.callbacks_seen > 0u) {
        const char *T = Session->dcpep.cb_tag_ring[
            (Session->dcpep.callbacks_seen - 1u) % ASI_DCP_DCPEP_CB_RING];
        LastCbTag = ((ULONG)(UCHAR)T[0] << 24) | ((ULONG)(UCHAR)T[1] << 16) |
                    ((ULONG)(UCHAR)T[2] << 8) | (ULONG)(UCHAR)T[3];
    }
    LastDeclTag = ((ULONG)(UCHAR)Session->dcpep.last_declined_tag[0] << 24) |
                  ((ULONG)(UCHAR)Session->dcpep.last_declined_tag[1] << 16) |
                  ((ULONG)(UCHAR)Session->dcpep.last_declined_tag[2] << 8) |
                  (ULONG)(UCHAR)Session->dcpep.last_declined_tag[3];
    Vals[0] = Session->s2r_suspends;
    Vals[1] = Session->s2r_resumes;
    Vals[2] = Session->s2r_last_step;
    Vals[3] = (ULONG)Session->s2r_last_status;
    Vals[4] = C->S2rCpuPsOff;
    Vals[5] = C->S2rCpuPsOn;
    Vals[6] = ((ULONG)(Session->s2r_d572_seen ? 1u : 0u) << 24) |
              ((ULONG)(Session->s2r_d572_on & 0xffu) << 16) |
              ((ULONG)(Session->dcpep.deadline_abandoned_calls & 0xffu) << 8) |
              (ULONG)(Session->dcpep.unrecognised_messages & 0xffu);
    Vals[7] = ((ULONG)(Session->dcpep.callbacks_seen & 0xffffu) << 16) |
              (ULONG)(Session->dcpep.callbacks_declined & 0xffffu);
    Vals[8] = LastCbTag;
    Vals[9] = LastDeclTag;
    Vals[10] = Session->dark_unmaps;
    Vals[11] = Session->dark_flushes;
    Vals[12] = Session->dark_slots;

    if (!NT_SUCCESS(J813sOpenParamsKey(KEY_SET_VALUE, &Key)))
        return;
    for (ULONG i = 0; i < RTL_NUMBER_OF(Names); i++) {
        UNICODE_STRING Name;
        RtlInitUnicodeString(&Name, Names[i]);
        (VOID)ZwSetValueKey(Key, &Name, 0, REG_DWORD, &Vals[i], sizeof(ULONG));
    }
    ZwClose(Key);
}

static void J813sCpuWrite32(void *Opaque, uint32_t Offset, uint32_t Value)
{
    PDIRECT_SESSION_CONTEXT C = Opaque;
    if (C->S2rEnabled && C->Asc != NULL)
        WRITE_REGISTER_ULONG((volatile ULONG *)(C->Asc + Offset), Value);
}

static int J813sDartStreamsControl(const J813S_DART_WINDOW *Dart,
                                   uint32_t Streams, BOOLEAN On,
                                   BOOLEAN Flush)
{
    PUCHAR Base;
    BOOLEAN HasV2;

    if (Dart == NULL || Dart->Base == NULL ||
        Dart->Length < (J813S_DART_DISABLE_STREAMS + sizeof(ULONG)))
        return -1;
    Base = Dart->Base;
    /* T8110 v2 DARTs (M4/M5, >=0x0202, 48-128 KiB maps) place the error mask
     * and exception bitmaps at +0x4060/+0x4000 and use TLB_CMD 0xa000.
     * T8110 v1 DARTs (M2/M3, e.g. T6031, 16 KiB = 0x4000 maps) have only
     * +0x100/+0x104 error registers and flush with 0x0; touching +0x4060
     * faults past the end of the 16 KiB MMIO mapping (BugCheck 0x50). */
    HasV2 = (Dart->Length >= (J813S_DART_V2_ERROR_MASK + sizeof(ULONG)));
    if (On) {
        if (HasV2) {
            WRITE_REGISTER_ULONG((volatile ULONG *)(Base + J813S_DART_DIAG_LOCK),
                                 0u);
            WRITE_REGISTER_ULONG(
                (volatile ULONG *)(Base + J813S_DART_V2_ERROR_MASK), 0u);
        } else {
            WRITE_REGISTER_ULONG(
                (volatile ULONG *)(Base + J813S_DART_V1_ERROR_MASK), 0u);
        }
        WRITE_REGISTER_ULONG(
            (volatile ULONG *)(Base + J813S_DART_ENABLE_STREAMS), Streams);
        KeMemoryBarrier();
        return 0;
    }
    if (HasV2) {
        WRITE_REGISTER_ULONG(
            (volatile ULONG *)(Base + J813S_DART_V2_ERROR_MASK), 0xffffffffu);
        WRITE_REGISTER_ULONG(
            (volatile ULONG *)(Base + J813S_DART_EXCEPTION0), 0u);
        WRITE_REGISTER_ULONG(
            (volatile ULONG *)(Base + J813S_DART_ERR_IRQ_STATUS), 0xffffffffu);
    } else {
        WRITE_REGISTER_ULONG(
            (volatile ULONG *)(Base + J813S_DART_V1_ERROR_MASK), 0xffffffffu);
        WRITE_REGISTER_ULONG(
            (volatile ULONG *)(Base + J813S_DART_V1_ERROR), 0xffffffffu);
    }
    for (uint32_t sid = 0; sid < 32u; sid++) {
        if ((Streams & (1u << sid)) != 0u)
            WRITE_REGISTER_ULONG(
                (volatile ULONG *)(Base + J813S_DART_DISABLE_STREAMS),
                (1u << sid));
    }
    KeMemoryBarrier();
    if (!Flush)
        return 0;

    WRITE_REGISTER_ULONG((volatile ULONG *)(Base + J813S_DART_TLB_CMD),
                         HasV2 ? J813S_DART_TLB_CMD_PWRDOWN : 0u);
    KeMemoryBarrier();
    for (ULONG i = 0; i < 5000u; i++) {
        if ((READ_REGISTER_ULONG(
                 (volatile ULONG *)(Base + J813S_DART_TLB_CMD)) &
             J813S_DART_TLB_CMD_BUSY) == 0u)
            return 0;
        KeStallExecutionProcessor(10u);
    }
    return -2;
}

static int J813sS2rDispDartStreams(void *Opaque, uint32_t On)
{
    PDIRECT_SESSION_CONTEXT C = Opaque;
    const struct asi_dcp_s2r_layout *L =
        C->S2rLayout != NULL ? C->S2rLayout : &asi_dcp_s2r_layout_t8142;
    if (!C->S2rEnabled || C->Disp0Dart.Base == NULL)
        return 0;
    return J813sDartStreamsControl(&C->Disp0Dart,
                                   L->disp_streams,
                                   On != 0u, FALSE);
}

static VOID J813sPsLower(PUCHAR PsBase, uint32_t Offset)
{
    volatile ULONG *Reg = (volatile ULONG *)(PsBase + Offset);
    ULONG Val = READ_REGISTER_ULONG(Reg);
    if ((Val & (1u << 28)) != 0u) {
        Val &= ~((1u << 28) | 0x300u);
        WRITE_REGISTER_ULONG(Reg, Val);
    }
    WRITE_REGISTER_ULONG(Reg, (Val & ~0xfu) | 0x300u);
    KeMemoryBarrier();
}

static int J813sS2rPowerDown(void *Opaque)
{
    PDIRECT_SESSION_CONTEXT C = Opaque;
    const struct asi_dcp_s2r_layout *L =
        C->S2rLayout != NULL ? C->S2rLayout : &asi_dcp_s2r_layout_t8142;
    volatile ULONG *PsWrDis;
    ULONG Val;
    int Ret;

    if (!C->S2rEnabled || C->Asc == NULL || C->S2rPs == NULL ||
        C->S2rPwrgate == NULL || (L->has_ps_wr_dis != 0u && C->S2rPsWrDis == NULL))
        return -1;

    /* Mute mailbox ISR before stopping CPU and cutting domain power.
     * Set Armed=0 first so ISR exits early, then poll ProducerBusy without
     * acquiring it (PASSIVE_LEVEL must never write ProducerBusy). */
    {
        LONG prev = InterlockedExchange(&J813sIrq.Armed, 0);
        if (prev)
            C->S2rSavedIrqArmed = prev;
    }
    KeMemoryBarrier();
    /* Poll for any in-flight ISR to finish (max 5ms) */
    for (ULONG i = 0; i < 1000u; i++) {
        if (InterlockedCompareExchange(&J813sIrq.ProducerBusy, 0, 0) == 0)
            break;
        KeStallExecutionProcessor(5u);
    }

    /* POWER-DOWN MUST BE SAFE ON ALREADY-POWERED-OFF DOMAINS.
     *
     * Recovery paths call this from ASI_DIRECT_S2R_FAULTED, and that state is
     * also entered when the domains never came back up (Step 11 cost us
     * -21) or when Step 5 lowered them and the rollback power-up failed.
     * Reaching the ASC page or the DART with DISP_CPU/DISP_SYS parked makes
     * the read/write a bus fault (SError) on Apple Silicon, so gate every
     * block on the live PMGR actual power state and fall straight through to
     * the (idempotent) domain-off sequence when the hardware is already off. */
    {
        ULONG CpuPs = READ_REGISTER_ULONG(
            (volatile ULONG *)(C->S2rPs + L->disp_cpu));
        ULONG FePs = READ_REGISTER_ULONG(
            (volatile ULONG *)(C->S2rPs + L->disp_fe));
        ULONG SysPs = READ_REGISTER_ULONG(
            (volatile ULONG *)(C->S2rPs + L->disp_sys));
        BOOLEAN CpuOn = (CpuPs & 0xf0u) != 0u;
        BOOLEAN FeOn = (FePs & 0xf0u) != 0u;
        BOOLEAN SysOn = (SysPs & 0xf0u) != 0u;
        BOOLEAN DartOn = (L->fe_first != 0u) ? (FeOn && SysOn) : SysOn;

        if (CpuOn) {
            /* Wait up to 5 ms for CPU_STATUS IDLE|STOPPED (macOS order). */
            for (ULONG i = 0; i < 50u; i++) {
                Val = READ_REGISTER_ULONG(
                    (volatile ULONG *)(C->Asc + J813S_ASC_CPU_STATUS));
                if ((Val & (J813S_ASC_CPU_STATUS_IDLE |
                            J813S_ASC_CPU_STATUS_STOPPED)) ==
                    (J813S_ASC_CPU_STATUS_IDLE |
                     J813S_ASC_CPU_STATUS_STOPPED))
                    break;
                KeStallExecutionProcessor(100u);
            }

            /* macOS writes CPU_CONTROL = 0 twice. */
            WRITE_REGISTER_ULONG(
                (volatile ULONG *)(C->Asc + J813S_ASC_CPU_CONTROL), 0u);
            WRITE_REGISTER_ULONG(
                (volatile ULONG *)(C->Asc + J813S_ASC_CPU_CONTROL), 0u);
            KeMemoryBarrier();
        }

        /* Disable + flush dart-dcp streams. The DART lives in DISP_SYS on
         * T8142 and DISP_FE on T6031; touching it while its domain is off is
         * a synchronous external abort (SError). */
        if (DartOn) {
            Ret = J813sDartStreamsControl(&C->DcpDart, L->dcp_streams,
                                          FALSE, TRUE);
            if (Ret != 0)
                return -10 + Ret;
        }
    }

    /* Clear shared ps-wr-dis bit 6 on T8142 (allows DISP_CPU PS writes). */
    if (L->has_ps_wr_dis != 0u) {
        PsWrDis = (volatile ULONG *)(C->S2rPsWrDis + J813S_T8142_PSWRDIS_OFF);
        Val = READ_REGISTER_ULONG(PsWrDis);
        WRITE_REGISTER_ULONG(PsWrDis, Val & ~J813S_T8142_PSWRDIS_BIT);
        KeMemoryBarrier();
        if ((READ_REGISTER_ULONG(PsWrDis) & J813S_T8142_PSWRDIS_BIT) != 0u)
            return -15;
    }

    /* PMGR domains off (T8142: CPU -> FE -> SYS; T6031 fe_first: FE -> CPU -> SYS). */
    if (L->fe_first != 0u)
        J813sPsLower(C->S2rPs, L->disp_fe);

    Val = READ_REGISTER_ULONG((volatile ULONG *)(C->S2rPs + L->disp_cpu));
    if ((Val & (1u << 28)) != 0u)
        WRITE_REGISTER_ULONG((volatile ULONG *)(C->S2rPs + L->disp_cpu),
                             Val & ~((1u << 28) | 0x300u));
    if (L->ret_ff != 0u)
        WRITE_REGISTER_ULONG((volatile ULONG *)(C->S2rPwrgate + L->ret_ff), 3u);
    if (L->ret_mem != 0u)
        WRITE_REGISTER_ULONG((volatile ULONG *)(C->S2rPwrgate + L->ret_mem), 0u);
    J813sPsLower(C->S2rPs, L->disp_cpu);
    if (L->fe_first == 0u)
        J813sPsLower(C->S2rPs, L->disp_fe);
    J813sPsLower(C->S2rPs, L->disp_sys);

    /* Poll DISP_CPU actual state [7:4] == 0 (up to 50 ms). */
    for (ULONG i = 0; i < 500u; i++) {
        Val = READ_REGISTER_ULONG((volatile ULONG *)(C->S2rPs + L->disp_cpu));
        if ((Val & 0xf0u) == 0u) {
            C->S2rCpuPsOff = Val;
            return 0;
        }
        KeStallExecutionProcessor(100u);
    }
    C->S2rCpuPsOff = READ_REGISTER_ULONG((volatile ULONG *)(C->S2rPs + L->disp_cpu));
    return -20;
}

static int J813sS2rPowerUp(void *Opaque)
{
    PDIRECT_SESSION_CONTEXT C = Opaque;
    const struct asi_dcp_s2r_layout *L =
        C->S2rLayout != NULL ? C->S2rLayout : &asi_dcp_s2r_layout_t8142;
    volatile ULONG *PsWrDis;
    ULONG Val;
    int Ret;

    if (!C->S2rEnabled || C->S2rPs == NULL || C->S2rPwrgate == NULL ||
        (L->has_ps_wr_dis != 0u && C->S2rPsWrDis == NULL))
        return -1;

    /* PMGR domains on:
     * T8142 (fe_first == 0): DISP_SYS -> DISP_FE -> DISP_CPU + ret ungating.
     * T6031 (fe_first == 1): DISP_SYS -> DISP_CPU + ret ungating -> DISP_FE. */
    Val = READ_REGISTER_ULONG((volatile ULONG *)(C->S2rPs + L->disp_sys)) &
          ~(0x30fu | (1u << 28));
    WRITE_REGISTER_ULONG((volatile ULONG *)(C->S2rPs + L->disp_sys), Val | 0xfu);
    WRITE_REGISTER_ULONG((volatile ULONG *)(C->S2rPs + L->disp_sys),
                         Val | 0xfu | (1u << 28));
    KeMemoryBarrier();

    if (L->fe_first == 0u) {
        Val = READ_REGISTER_ULONG((volatile ULONG *)(C->S2rPs + L->disp_fe)) & ~0x30fu;
        WRITE_REGISTER_ULONG((volatile ULONG *)(C->S2rPs + L->disp_fe), Val | 0xfu);
        KeMemoryBarrier();
    }

    Val = READ_REGISTER_ULONG((volatile ULONG *)(C->S2rPs + L->disp_cpu)) &
          ~(0x30fu | (1u << 28));
    WRITE_REGISTER_ULONG((volatile ULONG *)(C->S2rPs + L->disp_cpu), Val | 0xfu);
    if (L->ret_ff != 0u)
        WRITE_REGISTER_ULONG((volatile ULONG *)(C->S2rPwrgate + L->ret_ff), 0u);
    if (L->ret_mem != 0u)
        WRITE_REGISTER_ULONG((volatile ULONG *)(C->S2rPwrgate + L->ret_mem), 1u);
    WRITE_REGISTER_ULONG((volatile ULONG *)(C->S2rPs + L->disp_cpu),
                         Val | 0xfu | (1u << 28));
    KeMemoryBarrier();

    /* Poll DISP_CPU actual state [7:4] == 0xf (up to 50 ms). */
    Ret = -21;
    for (ULONG i = 0; i < 500u; i++) {
        Val = READ_REGISTER_ULONG((volatile ULONG *)(C->S2rPs + L->disp_cpu));
        if ((Val & 0xf0u) == 0xf0u) {
            C->S2rCpuPsOn = Val;
            Ret = 0;
            break;
        }
        KeStallExecutionProcessor(100u);
    }
    if (Ret != 0) {
        C->S2rCpuPsOn = READ_REGISTER_ULONG((volatile ULONG *)(C->S2rPs + L->disp_cpu));
        return Ret;
    }

    if (L->fe_first != 0u) {
        Val = READ_REGISTER_ULONG((volatile ULONG *)(C->S2rPs + L->disp_fe)) & ~0x30fu;
        WRITE_REGISTER_ULONG((volatile ULONG *)(C->S2rPs + L->disp_fe), Val | 0xfu);
        KeMemoryBarrier();
        Ret = -22;
        for (ULONG i = 0; i < 500u; i++) {
            Val = READ_REGISTER_ULONG((volatile ULONG *)(C->S2rPs + L->disp_fe));
            if ((Val & 0xf0u) == 0xf0u) {
                Ret = 0;
                break;
            }
            KeStallExecutionProcessor(100u);
        }
        if (Ret != 0)
            return Ret;
    }

    /* Restore shared ps-wr-dis bit 6 on T8142, then re-enable dart-dcp streams. */
    if (L->has_ps_wr_dis != 0u) {
        PsWrDis = (volatile ULONG *)(C->S2rPsWrDis + J813S_T8142_PSWRDIS_OFF);
        Val = READ_REGISTER_ULONG(PsWrDis);
        WRITE_REGISTER_ULONG(PsWrDis, Val | J813S_T8142_PSWRDIS_BIT);
        KeMemoryBarrier();
    }

    Ret = J813sDartStreamsControl(&C->DcpDart, L->dcp_streams, TRUE, FALSE);
    if (Ret != 0)
        return -30 + Ret;

    /* Reset SPSC ring indices while Armed == 0 so warm_restart polls cleanly. */
    J813sIrq.Head = 0u;
    J813sIrq.Tail = 0u;
    C->HasRxMsg = FALSE;
    
    /* Re-arm IRQ BEFORE warm_restart releases DCP CPU to prevent level-triggered
     * IRQ storm when DCP starts sending messages. Use memory barrier. */
    KeMemoryBarrier();
    if (C->S2rSavedIrqArmed) {
        (VOID)InterlockedExchange(&J813sIrq.Armed, 1);
        C->S2rSavedIrqArmed = 0;
    }
    KeMemoryBarrier();
    return 0;
}

static const struct asi_direct_session_ops J813sOps = {
    .cpu_read32 = J813sCpuRead32,
    .mailbox_read32 = J813sMailboxRead32,
    .mailbox_read64 = J813sMailboxRead64,
    .mailbox_write64 = J813sMailboxWrite64,
    .dma_read_barrier = J813sBarrier,
    .dma_write_barrier = J813sBarrier,
    .allocate_pages = J813sAllocatePages,
    .release_pages = J813sReleasePages,
    .allocate_table = J813sAllocateTable,
    .release_table = J813sReleaseTable,
    .publish_barrier = J813sBarrier,
    .invalidate = J813sInvalidate,
    .invalidate_range = J813sInvalidateRange,
    .dart_errors = J813sDartErrors,
    .pump = J813sPump,
    .now_us = J813sNowUs,
    .wall_clock_ms = J813sWallClockMs,
    .prop_alloc = J813sPropAlloc,
    .prop_free = J813sPropFree,
    .crashed = J813sCrashed,
    .now_ticks_24mhz = J813sNowTicks24Mhz,
    .invalidate_stream = J813sInvalidateStream,
    .mailbox_read_pair = J813sMailboxReadPair,
    .mailbox_write_pair = J813sMailboxWritePair,
};

/* ---- Mappings ---- */

/* Device memory, never executable: read-only for the ASC page (item 7),
 * read-write for the mailbox, both DARTs and the inherited roots. */
static PUCHAR J813sMap(uint64_t Physical, SIZE_T Length, BOOLEAN Writable)
{
    PHYSICAL_ADDRESS Pa;

    Pa.QuadPart = (LONGLONG)Physical;
    if (Writable)
        return MmMapIoSpaceEx(Pa, Length, PAGE_READWRITE | PAGE_NOCACHE);
    return MmMapIoSpaceEx(Pa, Length, PAGE_READONLY | PAGE_NOCACHE);
}

static BOOLEAN J813sInOsRam(PDIRECT_SESSION_CONTEXT C, uint64_t Physical,
                            uint64_t Length)
{
    PPHYSICAL_MEMORY_RANGE Range;

    if (C->Ram == NULL)
        return TRUE;
    for (Range = C->Ram;
         Range->BaseAddress.QuadPart != 0 || Range->NumberOfBytes.QuadPart != 0;
         Range++) {
        uint64_t Start = (uint64_t)Range->BaseAddress.QuadPart;
        uint64_t End = Start + (uint64_t)Range->NumberOfBytes.QuadPart;

        if (Physical < End && Physical + Length > Start)
            return TRUE;
    }
    return FALSE;
}

static VOID J813sUnmapAll(PDIRECT_SESSION_CONTEXT C)
{
    unsigned i;

    /* CPU mappings only; the hardware keeps using the physical tables. */
    for (i = 0; i < ASI_DIRECT_STREAM_COUNT; i++) {
        if (C->Roots[i] != NULL)
            MmUnmapIoSpace(C->Roots[i], J813S_PAGE);
        if (C->ResumeRoots[i] != NULL)
            MmUnmapIoSpace(C->ResumeRoots[i], J813S_PAGE);
    }
    if (C->Asc != NULL)
        MmUnmapIoSpace(C->Asc, J813S_PAGE);
    if (C->Mailbox != NULL)
        MmUnmapIoSpace(C->Mailbox,
                       C->MailboxLength != 0u ? C->MailboxLength : J813S_PAGE);
    if (C->DcpDart.Base != NULL)
        MmUnmapIoSpace(C->DcpDart.Base, C->DcpDart.Length);
    if (C->Disp0Dart.Base != NULL)
        MmUnmapIoSpace(C->Disp0Dart.Base, C->Disp0Dart.Length);
    if (C->S2rPs != NULL && C->S2rPsLen != 0u)
        MmUnmapIoSpace(C->S2rPs, C->S2rPsLen);
    if (C->S2rPwrgate != NULL && C->S2rPwrgateLen != 0u)
        MmUnmapIoSpace(C->S2rPwrgate, C->S2rPwrgateLen);
    if (C->S2rPsWrDis != NULL)
        MmUnmapIoSpace(C->S2rPsWrDis, 0x1000u);
    if (C->Ram != NULL)
        ExFreePool(C->Ram);
}

/* Items 3, 4: attach each stream again, compare with the probe, refuse a
 * root in OS RAM, then map the root read-write. */
static int J813sAttachStreams(PDIRECT_SESSION_CONTEXT C,
                              const uint64_t ProbeRoot[ASI_DIRECT_STREAM_COUNT])
{
    const struct asi_dcp_board_config *Board =
        C->Board != NULL ? C->Board : &asi_dcp_board_j813;
    const uint32_t Sid[ASI_DIRECT_STREAM_COUNT] = {
        Board->sid_dcp, Board->sid_piodma, Board->sid_scanout};
    unsigned i;

    C->HighestPhysical = UINT64_MAX >> 1;
    for (i = 0; i < ASI_DIRECT_STREAM_COUNT; i++) {
        struct asi_direct_gate_stream *G = &C->Gate->streams[i];
        struct ntasi_dart_t8110_handoff_snapshot Snap;
        const struct ntasi_dart_t8110_handoff_mmio_io *Io =
            i == ASI_DIRECT_STREAM_DCP ? &C->DcpDartIo : &C->Disp0DartIo;

        RtlZeroMemory(&Snap, sizeof(Snap));
        G->attach_status = Board->dart_t8020
                               ? ntasi_dart_t8020_handoff_attach(
                                     &Snap, Io, Sid[i])
                               : ntasi_dart_t8110_handoff_attach(
                                     &Snap, Io, Sid[i]);
        G->tcr = Snap.tcr;
        G->ttbr = Snap.ttbr;
        G->pa_width = Snap.pa_width;
        G->root_physical = Snap.root_physical;
        if (G->attach_status != NTASI_DART_T8110_HANDOFF_MMIO_OK ||
            Snap.valid == 0)
            return ASI_DIRECT_GATE_ERR_ATTACH;
        if (Snap.root_physical != ProbeRoot[i])
            return ASI_DIRECT_GATE_ERR_ROOT_MOVED;
        if (J813sInOsRam(C, Snap.root_physical, J813S_PAGE))
            return ASI_DIRECT_GATE_ERR_OS_RAM;
        /* Memory must be reachable through every stream it may enter. */
        if (Snap.pa_width < 63u &&
            (UINT64_C(1) << Snap.pa_width) - 1u < C->HighestPhysical)
            C->HighestPhysical = (UINT64_C(1) << Snap.pa_width) - 1u;
        C->Roots[i] = J813sMap(Snap.root_physical, J813S_PAGE, TRUE);
        if (C->Roots[i] == NULL)
            return ASI_DIRECT_GATE_ERR_MAP;
    }
    return ASI_DIRECT_GATE_OK;
}

/* Flush: every event write flushes the key; only the service thread's
 * period-only write does not (0.20.3.0 U3: ZwFlushKey flushes the whole hive,
 * and the D590 service thread waited on it every ten seconds). */
static NTSTATUS J813sWriteRecord(PDEVICE_OBJECT Pdo, PCWSTR ValueName,
                                 const UCHAR *Record, ULONG Size,
                                 BOOLEAN Flush)
{
    UNICODE_STRING Name;
    HANDLE Key = NULL;
    NTSTATUS Status;

    Status = IoOpenDeviceRegistryKey(Pdo, PLUGPLAY_REGKEY_DEVICE,
                                     KEY_SET_VALUE, &Key);
    if (!NT_SUCCESS(Status))
        return Status;
    RtlInitUnicodeString(&Name, ValueName);
    Status = ZwSetValueKey(Key, &Name, 0, REG_BINARY, (PVOID)Record, Size);
    if (NT_SUCCESS(Status) && Flush)
        Status = ZwFlushKey(Key);
    ZwClose(Key);
    return Status;
}

/* ---- Hardware cursor state (inside J813S_RUN) ---- */

#define J813S_CURSOR_BUFFERS  3u
#define J813S_CURSOR_SHADOWS  2u
#define J813S_CURSOR_NO_INDEX 0xffffffffu

typedef struct _DIRECT_SESSION_CURSOR_STATE {
    KSPIN_LOCK Lock;
    EX_PUSH_LOCK ShapeLock;
    BOOLEAN Ready;
    BOOLEAN AdmissionOpen;
    PVOID RawAlloc;
    PVOID ShadowAlloc;
    uint8_t *BufferCpu[J813S_CURSOR_BUFFERS];
    uint64_t BufferIova[J813S_CURSOR_BUFFERS];
    uint8_t *ShadowCpu[J813S_CURSOR_SHADOWS];
    struct asi_disp_cursor_shape ShadowShape[J813S_CURSOR_SHADOWS];
    /* Desired state (under Lock). */
    struct asi_disp_cursor_visibility Visibility;
    struct asi_disp_cursor_shape Shape;
    BOOLEAN ShapeValid;
    BOOLEAN SourceVisible;
    INT X;
    INT Y;
    ULONG DesiredShadow;
    ULONG WorkerShadow;
    uint64_t DesiredGen;
    uint64_t ShapeGen;
    /* Swap / hardware state (under Run->Lock). */
    uint64_t AppliedGen;
    uint64_t AppliedShapeGen;
    ULONG ActiveBuffer;
    ULONG PendingBuffer;
    ULONG PreviousBuffer;
    BOOLEAN PendingValid;
    BOOLEAN PendingVisible;
    BOOLEAN PendingNeedsSwap;
    uint64_t PendingGen;
    uint64_t PendingShapeGen;
    BOOLEAN HwVisible;
    uint32_t Slot;
    /* Telemetry. */
    volatile LONG ShapeCalls;
    volatile LONG PosCalls;
    volatile LONG PiggybackSwaps;
    volatile LONG StandaloneSwaps;
    volatile LONG SwapErrors;
    volatile LONG LastSubmitRet;
    volatile LONG LastX;
    volatile LONG LastY;
    volatile LONG LastW;
    volatile LONG LastH;
} J813S_CURSOR_STATE;

/* ---- One run: everything a gate or the owner holds ---- */

typedef struct _DIRECT_SESSION_RUN {
    J813S_CONTEXT C;            /* the session ops' opaque: must not move */
    struct asi_direct_gate *Gate;
    struct asi_direct_session *Session;
    UCHAR *Record;
    PDEVICE_OBJECT Pdo;
    ULONG Arm;
    int Platform;
    BOOLEAN SessionUsed;
    uint64_t StartUs;
    /* Gate 6 owner (items 26-36). */
    struct asi_direct_owner Owner;
    UCHAR OwnerRecord[ASI_DIRECT_OWNER_RECORD_SIZE];
    KMUTEX Lock;
    KMUTEX CallbackLock; /* never held by the session while waiting for DCP */
    struct asi_direct_external External;
    volatile LONG ExternalOwned;
    APPLE_DISPLAY_PRESENT_COMPLETION_CALLBACK ExternalCallback;
    PVOID ExternalCallbackContext;
    KEVENT StopEvent;
    KEVENT ServiceWakeEvent;
    KEVENT RpcWakeEvent;
    PEX_TIMER ServiceTimer;
    volatile LONG PendingSwap;
    volatile LONG TimerFired;
    uint64_t LastVBlankUs;
    volatile LONG64 LastPrimaryD590Us;
    volatile LONG CursorGraceArmed;
    volatile LONG InRpcWait;
    uint32_t ActiveSourceWidth;
    uint32_t ActiveSourceHeight;
    uint8_t ActiveScaling;
    J813S_CURSOR_STATE Cursor;
    /* Runtime IRQ & cursor telemetry (persisted to AppleDisplayDirectRuntimeStatsV1). */
    uint32_t D590IrqCount;
    uint32_t D590PollCount;
    uint32_t D590LastLatencyUs;
    uint32_t D590MaxLatencyUs;
    uint32_t ServiceWakeIrq;
    uint32_t ServiceWakeTimer;
    uint32_t ServiceWakeCursor;
    J813S_RUNTIME_STATS_RECORD RuntimeStats;
    J813S_RUNTIME_STATS_RECORD RuntimeStatsWriteBuf;
    WORK_QUEUE_ITEM RecordWorkItem;
    volatile LONG RecordWorkBusy;
    KEVENT RecordWorkDoneEvent;
    UCHAR *RecordWriteBuf;
    UCHAR OwnerWriteBuf[ASI_DIRECT_OWNER_RECORD_SIZE];
    SIZE_T RecordWriteSize;
    BOOLEAN RecordWriteFlush;
    PKTHREAD Thread;
    volatile LONG Dirty;
    uint64_t LastServiceUs;
    BOOLEAN Stopped;            /* under Lock: no more session calls */
    BOOLEAN Quiescing;          /* close mutation, retain service/Unmap */
    /* Adapter D3 until the D0 resume check: no session service (a cold
     * DCP after S4 must not see the old session's traffic). Under Lock. */
    BOOLEAN Suspended;
    BOOLEAN Disowned;           /* resume refused: the DCP is not ours, stop
                                   without a swap or a crashlog read */
    uint32_t Resumes;
    uint32_t ResumesCold;
    int32_t ResumeLastState;    /* J813S_RESUME_* */
    int32_t ResumeLastStatus;
    /* Power words the last D0 check read: disp_sys, disp_fe, disp_cpu. */
    uint32_t ResumePs[3];
    /* Item 75: this start's probe (the sid-23 runs), and the crash. */
    struct asi_direct_probe_result *Probe;
    volatile LONG CrashPending;
    BOOLEAN CrashlogWritten;
    /* Items 88-95: the last syslog lines and ep 0x20 records, built under
     * the lock at the crash (inside the run: no allocation then). */
    UCHAR CrashTail[ASI_DIRECT_CRASHLOG_TAIL_SIZE];
    UCHAR BurstRecord[ASI_DIRECT_OWNER_RECORD_SIZE]; /* item 6, B7 */
} J813S_RUN, *PDIRECT_SESSION_RUN;

static VOID J813sCrashPending(PDIRECT_SESSION_CONTEXT C)
{
    PDIRECT_SESSION_RUN Run = CONTAINING_RECORD(C, J813S_RUN, C);

    InterlockedExchange(&Run->CrashPending, 1);
    InterlockedExchange(&Run->Dirty, 1);
}

/* ---- Items 74, 75: the DCP crashlog, read-only ---- */

#define J813S_CRASHLOG_RECORD_MAX \
    (ASI_DIRECT_CRASHLOG_HEADER + ASI_DIRECT_CRASHLOG_MAX + \
     ASI_DIRECT_CRASHLOG_TAIL_SIZE)

static BOOLEAN J813sRamOverlaps(PPHYSICAL_MEMORY_RANGE Ram, uint64_t Physical,
                                uint64_t Length)
{
    PPHYSICAL_MEMORY_RANGE Range;

    for (Range = Ram;
         Range->BaseAddress.QuadPart != 0 || Range->NumberOfBytes.QuadPart != 0;
         Range++) {
        uint64_t Start = (uint64_t)Range->BaseAddress.QuadPart;
        uint64_t End = Start + (uint64_t)Range->NumberOfBytes.QuadPart;

        if (Physical < End && Physical + Length > Start)
            return TRUE;
    }
    return FALSE;
}

/* Item 86: the DART registers read below all lie under +0x9000 (the sid-23
 * record ends at +0x85d0); both windows are longer (0xc000, 0x20000). */
#define J813S_DART_ERROR_MAP 0x9000u

static ULONG J813sRead(PUCHAR Base, ULONG Offset)
{
    return READ_REGISTER_ULONG((volatile ULONG *)(Base + Offset));
}

/* Item 86, PASSIVE_LEVEL: the display DARTs' error state. Each DART's first
 * 0x9000 bytes are mapped read-only non-cached on their own (the probe's and
 * the session's views may be gone), read with aligned 32-bit loads, and
 * unmapped. PARAMS3 picks the layout: v2.2 and later latch faults in the
 * exception bitmap and per-sid records, older ones in ERROR/ERROR_ADDR.
 * Nothing is written: the bitmap, ERROR and BLOCK_ERROR are cleared by
 * writes. */
static VOID J813sReadDartErrors(
    const struct asi_dcp_board_config *Board,
    struct asi_direct_crashlog_dart Dart[ASI_DIRECT_CRASHLOG_DARTS])
{
    const uint64_t Base[ASI_DIRECT_CRASHLOG_DARTS] = {
        Board->windows[ASI_DIRECT_DISP0_DART].start,
        Board->windows[ASI_DIRECT_DCP_DART].start};
    const uint64_t Len[ASI_DIRECT_CRASHLOG_DARTS] = {
        Board->windows[ASI_DIRECT_DISP0_DART].length,
        Board->windows[ASI_DIRECT_DCP_DART].length};
    const uint32_t Sids[ASI_DIRECT_CRASHLOG_DARTS]
                       [ASI_DIRECT_CRASHLOG_DART_SIDS] = {
        {Board->sid_scanout, Board->sid_piodma},
        {Board->sid_dcp, ASI_DIRECT_DART_NO_SID}};
    unsigned i, j;

    for (i = 0; i < ASI_DIRECT_CRASHLOG_DARTS; i++) {
        PHYSICAL_ADDRESS Pa;
        PUCHAR Regs;
        SIZE_T MapLen;
        uint32_t Version;

        RtlZeroMemory(&Dart[i], sizeof(Dart[i]));
        for (j = 0; j < ASI_DIRECT_CRASHLOG_DART_SIDS; j++)
            Dart[i].sid[j].sid = ASI_DIRECT_DART_NO_SID;
        MapLen = Len[i] < J813S_DART_ERROR_MAP ? (SIZE_T)Len[i]
                                               : J813S_DART_ERROR_MAP;
        Pa.QuadPart = (LONGLONG)Base[i];
        Regs = MmMapIoSpaceEx(Pa, MapLen, PAGE_READONLY | PAGE_NOCACHE);
        if (Regs == NULL) {
            Dart[i].status = ASI_DIRECT_ERR_MAP;
            continue;
        }
        if (Board->dart_t8020) {
            Dart[i].error =
                J813sRead(Regs, NTASI_DART_T8020_HANDOFF_ERROR_OFFSET);
            Dart[i].streams =
                J813sRead(Regs, NTASI_DART_T8020_HANDOFF_STREAMS_ENABLE_OFFSET);
            Dart[i].addr_lo =
                J813sRead(Regs, NTASI_DART_T8020_HANDOFF_ERROR_ADDR_LO_OFFSET);
            Dart[i].addr_hi =
                J813sRead(Regs, NTASI_DART_T8020_HANDOFF_ERROR_ADDR_HI_OFFSET);
            MmUnmapIoSpace(Regs, MapLen);
            Dart[i].status = ASI_DIRECT_OK;
            continue;
        }
        Dart[i].params3 = J813sRead(Regs, ASI_DIRECT_DART_PARAMS3);
        Version = Dart[i].params3 & 0xffffu;
        Dart[i].error = J813sRead(Regs, ASI_DIRECT_DART_ERROR);
        Dart[i].error_mask = J813sRead(Regs, ASI_DIRECT_DART_ERROR_MASK);
        Dart[i].streams = J813sRead(Regs, ASI_DIRECT_DART_ERROR_STREAMS);
        if (Version >= 0x0202u && MapLen >= J813S_DART_ERROR_MAP) {
            Dart[i].exceptions = J813sRead(Regs, ASI_DIRECT_DART_EXCEPTION);
            if (Version >= 0x0203u)
                Dart[i].block_error =
                    J813sRead(Regs, ASI_DIRECT_DART_BLOCK_ERROR);
            for (j = 0; j < ASI_DIRECT_CRASHLOG_DART_SIDS; j++) {
                ULONG Record;

                if (Sids[i][j] == ASI_DIRECT_DART_NO_SID)
                    continue;
                Record = ASI_DIRECT_DART_ERR_SID(Sids[i][j]);
                Dart[i].sid[j].sid = Sids[i][j];
                Dart[i].sid[j].status =
                    J813sRead(Regs, Record + ASI_DIRECT_DART_ERR_SID_STATUS);
                Dart[i].sid[j].addr_lo =
                    J813sRead(Regs, Record + ASI_DIRECT_DART_ERR_SID_ADDR_LO);
                Dart[i].sid[j].addr_hi =
                    J813sRead(Regs, Record + ASI_DIRECT_DART_ERR_SID_ADDR_HI);
            }
        } else {
            Dart[i].addr_lo = J813sRead(Regs, ASI_DIRECT_DART_ERROR_ADDR_LO);
            Dart[i].addr_hi = J813sRead(Regs, ASI_DIRECT_DART_ERROR_ADDR_HI);
        }
        MmUnmapIoSpace(Regs, MapLen);
        Dart[i].status = ASI_DIRECT_OK;
    }
}

/* PASSIVE_LEVEL. Reads the display DARTs' error registers (item 86),
 * locates the range in Probe's DCP sid runs, re-checks it against OS RAM,
 * maps it read-only non-cached, copies it with aligned 32-bit loads (Device
 * memory), reads it a second time and counts the words that changed (item
 * 84), unmaps, and writes the record (also when nothing could be read: the
 * status says why). Tail: the owner's syslog/ring tail (items 88-95), or
 * NULL (a dump has no session). */
static NTSTATUS J813sCaptureCrashlog(PDEVICE_OBJECT Pdo,
                                     const struct asi_dcp_board_config *Board,
                                     const struct asi_direct_probe_result *Probe,
                                     uint64_t Iova, uint64_t Size,
                                     uint32_t Source, uint32_t CrashMs,
                                     const UCHAR *Tail)
{
    struct asi_direct_crashlog_where Where;
    struct asi_direct_crashlog_extra Extra;
    PPHYSICAL_MEMORY_RANGE Ram;
    PHYSICAL_ADDRESS Pa;
    PUCHAR Map = NULL;
    UCHAR *Data, *Record;
    uint32_t Read = 0;
    SIZE_T Bytes, RecordSize;
    NTSTATUS Status;
    int Located;

    if (Board == NULL)
        Board = &asi_dcp_board_j813;
    if (KeGetCurrentIrql() != PASSIVE_LEVEL || Pdo == NULL || Probe == NULL)
        return STATUS_INVALID_DEVICE_STATE;
    Data = ExAllocatePool2(POOL_FLAG_NON_PAGED, ASI_DIRECT_CRASHLOG_MAX,
                           J813S_TAG);
    Record = ExAllocatePool2(POOL_FLAG_NON_PAGED, J813S_CRASHLOG_RECORD_MAX,
                             J813S_TAG);
    if (Data == NULL || Record == NULL) {
        if (Data != NULL)
            ExFreePoolWithTag(Data, J813S_TAG);
        if (Record != NULL)
            ExFreePoolWithTag(Record, J813S_TAG);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    RtlZeroMemory(&Extra, sizeof(Extra));
    J813sReadDartErrors(Board, Extra.dart);
    Extra.tail = Tail;
    Extra.tail_size = Tail != NULL ? ASI_DIRECT_CRASHLOG_TAIL_SIZE : 0u;
    Located = asi_direct_crashlog_locate_ex(Board, Probe, Iova, Size, &Where);
    if (Located == ASI_DIRECT_OK) {
        Ram = MmGetPhysicalMemoryRanges();
        if (Ram == NULL) {
            Located = ASI_DIRECT_ERR_MEMORY;
        } else {
            if (J813sRamOverlaps(Ram, Where.physical, Where.size))
                Located = ASI_DIRECT_ERR_TABLE_IN_OS_RAM;
            ExFreePool(Ram);
        }
    }
    if (Located == ASI_DIRECT_OK) {
        if (Where.physical > (uint64_t)MAXLONGLONG) {
            Located = ASI_DIRECT_ERR_ARGUMENT;
        } else {
            SIZE_T MapBytes = (SIZE_T)Where.size;

            Pa.QuadPart = (LONGLONG)Where.physical;
            Map = MmMapIoSpaceEx(Pa, MapBytes, PAGE_READONLY | PAGE_NOCACHE);
            if (Map == NULL)
                Located = ASI_DIRECT_ERR_MAP;
        }
    }
    if (Map != NULL) {
        for (Bytes = 0; Bytes < (SIZE_T)Where.size; Bytes += sizeof(ULONG)) {
            ULONG Value = READ_REGISTER_ULONG((volatile ULONG *)(Map + Bytes));

            RtlCopyMemory(Data + Bytes, &Value, sizeof(Value));
        }
        /* Item 84: a second full pass; Data keeps the first. */
        for (Bytes = 0; Bytes < (SIZE_T)Where.size; Bytes += sizeof(ULONG)) {
            ULONG Value = READ_REGISTER_ULONG((volatile ULONG *)(Map + Bytes));
            ULONG First;

            RtlCopyMemory(&First, Data + Bytes, sizeof(First));
            if (Value != First) {
                if (Extra.mismatches == 0)
                    Extra.first_mismatch = (uint32_t)Bytes;
                Extra.mismatches++;
            }
        }
        Extra.compared = (uint32_t)Where.size;
        MmUnmapIoSpace(Map, (SIZE_T)Where.size);
        Read = (uint32_t)Where.size;
    }
    RecordSize = asi_direct_crashlog_record(Located, Source, &Where, CrashMs,
                                          Data, Read, &Extra, Record,
                                          J813S_CRASHLOG_RECORD_MAX);
    Status = RecordSize != 0
                 ? J813sWriteRecord(Pdo, L"AppleDisplayDirectCrashlogV1", Record,
                                    (ULONG)RecordSize, TRUE)
                 : STATUS_BUFFER_TOO_SMALL;
    DbgPrintEx(DPFLTR_IHVVIDEO_ID, DPFLTR_INFO_LEVEL,
               "AppleDisplay: J813 crashlog source=%u iova %llx locate=%d "
               "read=%u changed=%u layout=%u dart %d/%x %d/%x record=%x\n",
               Source, (unsigned long long)Iova, Located, Read,
               Extra.mismatches, RecordSize != 0 ? Record[0x70] : 0u,
               Extra.dart[0].status, Extra.dart[0].exceptions,
               Extra.dart[1].status, Extra.dart[1].exceptions, Status);
    ExFreePoolWithTag(Data, J813S_TAG);
    ExFreePoolWithTag(Record, J813S_TAG);
    return Status;
}

NTSTATUS AppleDisplayDirectCrashlogDumpEx(
    _In_ PDEVICE_OBJECT PhysicalDeviceObject,
    _In_ const struct asi_dcp_board_config *Board,
    _In_ const struct asi_direct_probe_result *Probe)
{
    if (Board == NULL)
        Board = &asi_dcp_board_j813;
    return J813sCaptureCrashlog(PhysicalDeviceObject, Board, Probe,
                                Board->crashlog_iova, Board->crashlog_size,
                                ASI_DIRECT_CRASHLOG_SOURCE_DUMP, 0, NULL);
}

NTSTATUS AppleDisplayDirectCrashlogDump(
    _In_ PDEVICE_OBJECT PhysicalDeviceObject,
    _In_ const struct asi_direct_probe_result *Probe)
{
    return AppleDisplayDirectCrashlogDumpEx(PhysicalDeviceObject,
                                          &asi_dcp_board_j813, Probe);
}

/* Item 75, owner only: once per run, after the crash notice. */
static VOID J813sCaptureAfterCrash(struct _DIRECT_SESSION_RUN *Run);

static PDIRECT_SESSION_RUN J813sOwner; /* the one AURA8180 owner of this boot */
#if APPLE_DISPLAY_DIRECT_BURST
static BOOLEAN J813sBurstArmed; /* DcpBurstEnable consumed at this start */
#endif

static VOID J813sIrqWakeDpcRoutine(
    _In_ PKDPC Dpc, _In_opt_ PVOID DeferredContext,
    _In_opt_ PVOID SystemArgument1, _In_opt_ PVOID SystemArgument2)
{
    PDIRECT_SESSION_RUN Run;

    UNREFERENCED_PARAMETER(Dpc);
    UNREFERENCED_PARAMETER(DeferredContext);
    UNREFERENCED_PARAMETER(SystemArgument1);
    UNREFERENCED_PARAMETER(SystemArgument2);
    Run = (PDIRECT_SESSION_RUN)InterlockedCompareExchangePointer(
        (PVOID volatile *)&J813sOwner, NULL, NULL);
    if (Run != NULL && !Run->Stopped) {
        (VOID)InterlockedIncrement(&J813sIrq.DpcWakes);
        if (InterlockedCompareExchange(&Run->InRpcWait, 0, 0) != 0) {
            (VOID)KeSetEvent(&Run->RpcWakeEvent, IO_NO_INCREMENT, FALSE);
        } else {
            (VOID)KeSetEvent(&Run->ServiceWakeEvent, IO_NO_INCREMENT, FALSE);
            (VOID)KeSetEvent(&Run->RpcWakeEvent, IO_NO_INCREMENT, FALSE);
        }
    }
}

VOID AppleDisplayDirectDpcRoutine(VOID)
{
    PDIRECT_SESSION_RUN Run;

    if (InterlockedCompareExchange(&J813sIrq.Armed, 0, 0) != 1 ||
        J813sIrqRingDepth() == 0u)
        return;
    Run = (PDIRECT_SESSION_RUN)InterlockedCompareExchangePointer(
        (PVOID volatile *)&J813sOwner, NULL, NULL);
    if (Run != NULL && !Run->Stopped) {
        if (InterlockedCompareExchange(&Run->InRpcWait, 0, 0) != 0) {
            (VOID)KeSetEvent(&Run->RpcWakeEvent, IO_NO_INCREMENT, FALSE);
        } else {
            (VOID)KeSetEvent(&Run->ServiceWakeEvent, IO_NO_INCREMENT, FALSE);
            (VOID)KeSetEvent(&Run->RpcWakeEvent, IO_NO_INCREMENT, FALSE);
        }
    }
}

VOID AppleDisplayDirectIrqEnterRuntime(VOID)
{
    PDIRECT_SESSION_RUN Run;

    (VOID)InterlockedExchange(&J813sIrq.InBoot, 0);
    KeMemoryBarrier();
    Run = (PDIRECT_SESSION_RUN)InterlockedCompareExchangePointer(
        (PVOID volatile *)&J813sOwner, NULL, NULL);
    if (Run != NULL && !Run->Stopped) {
        (VOID)KeSetEvent(&Run->ServiceWakeEvent, IO_NO_INCREMENT, FALSE);
        (VOID)KeSetEvent(&Run->RpcWakeEvent, IO_NO_INCREMENT, FALSE);
    }
}

static VOID J813sPumpWaitIrq(PDIRECT_SESSION_CONTEXT C)
{
    PDIRECT_SESSION_RUN Run = (PDIRECT_SESSION_RUN)InterlockedCompareExchangePointer(
        (PVOID volatile *)&J813sOwner, NULL, NULL);
    LARGE_INTEGER Timeout;
    NTSTATUS WaitStatus;

    if (Run == NULL || Run->Stopped || &Run->C != C) {
        KeStallExecutionProcessor(J813S_STALL_US);
        return;
    }
    if (J813sIrqRingDepth() != 0u)
        return;
    Timeout.QuadPart = -20000LL; /* 2 ms bounded wait; AIC 779 wakes immediately */
    WaitStatus = KeWaitForSingleObject(&Run->RpcWakeEvent, Executive, KernelMode,
                                       FALSE, &Timeout);
    (VOID)InterlockedIncrement(&J813sIrq.RpcWakes);
    if (WaitStatus == STATUS_TIMEOUT && J813sIrqRingDepth() == 0u && !C->HasRxMsg)
        (VOID)J813sIrqTryBootOrFallbackDrain(C);
}

static VOID J813sFillRuntimeStats(PDIRECT_SESSION_RUN Run)
{
    J813S_RUNTIME_STATS_RECORD *S = &Run->RuntimeStats;

    RtlZeroMemory(S, sizeof(*S));
    S->magic = J813S_RUNTIME_STATS_MAGIC;
    S->version = J813S_RUNTIME_STATS_VERSION;
    S->size = (uint32_t)sizeof(*S);
    S->dcp_irq_armed = (uint32_t)InterlockedCompareExchange(&J813sIrq.Armed, 0, 0);
    S->dcp_irq_observed = (uint32_t)InterlockedCompareExchange(&J813sIrq.Observed, 0, 0);
    S->dcp_irq_entries = (uint32_t)InterlockedCompareExchange(&J813sIrq.EntriesCount, 0, 0);
    S->dcp_irq_msgs = (uint32_t)InterlockedCompareExchange(&J813sIrq.MsgsCount, 0, 0);
    S->dcp_irq_drops = (uint32_t)InterlockedCompareExchange(&J813sIrq.DropsCount, 0, 0);
    S->dcp_irq_silence_discards =
        (uint32_t)InterlockedCompareExchange(&J813sIrq.SilenceDiscards, 0, 0);
    S->dcp_irq_dpc_wakes = (uint32_t)InterlockedCompareExchange(&J813sIrq.DpcWakes, 0, 0);
    S->dcp_irq_rpc_wakes = (uint32_t)InterlockedCompareExchange(&J813sIrq.RpcWakes, 0, 0);
    S->dcp_irq_max_depth = (uint32_t)InterlockedCompareExchange(&J813sIrq.MaxDepth, 0, 0);
    S->dcp_irq_fallback_syncs =
        (uint32_t)InterlockedCompareExchange(&J813sIrq.FallbackSyncDrains, 0, 0);
    S->d590_irq_count = Run->D590IrqCount;
    S->d590_poll_count = Run->D590PollCount;
    S->d590_last_latency_us = Run->D590LastLatencyUs;
    S->d590_max_latency_us = Run->D590MaxLatencyUs;
    S->service_wake_irq = Run->ServiceWakeIrq;
    S->service_wake_timer = Run->ServiceWakeTimer;
    S->service_wake_cursor = Run->ServiceWakeCursor;
    S->cursor_ready = Run->Cursor.Ready ? 1u : 0u;
    S->cursor_slot = Run->Cursor.Slot;
    S->cursor_visible = Run->Cursor.HwVisible ? 1u : 0u;
    S->cursor_shape_calls =
        (uint32_t)InterlockedCompareExchange(&Run->Cursor.ShapeCalls, 0, 0);
    S->cursor_pos_calls =
        (uint32_t)InterlockedCompareExchange(&Run->Cursor.PosCalls, 0, 0);
    S->cursor_piggyback_swaps =
        (uint32_t)InterlockedCompareExchange(&Run->Cursor.PiggybackSwaps, 0, 0);
    S->cursor_standalone_swaps =
        (uint32_t)InterlockedCompareExchange(&Run->Cursor.StandaloneSwaps, 0, 0);
    S->cursor_swap_errors =
        (uint32_t)InterlockedCompareExchange(&Run->Cursor.SwapErrors, 0, 0);
    S->cursor_last_submit_ret =
        (uint32_t)InterlockedCompareExchange(&Run->Cursor.LastSubmitRet, 0, 0);
    S->cursor_last_x =
        (int32_t)InterlockedCompareExchange(&Run->Cursor.LastX, 0, 0);
    S->cursor_last_y =
        (int32_t)InterlockedCompareExchange(&Run->Cursor.LastY, 0, 0);
    S->cursor_last_w =
        (uint32_t)InterlockedCompareExchange(&Run->Cursor.LastW, 0, 0);
    S->cursor_last_h =
        (uint32_t)InterlockedCompareExchange(&Run->Cursor.LastH, 0, 0);
}

/* ---- J813 H17G hardware cursor helpers ---- */

static VOID J813sCursorInit(PDIRECT_SESSION_RUN Run)
{
    J813S_CURSOR_STATE *Cur = &Run->Cursor;
    const SIZE_T TotalBytes =
        (SIZE_T)J813S_CURSOR_BUFFERS * ASI_DISP_CURSOR_BUFFER_SIZE;
    const SIZE_T ShadowBytes =
        (SIZE_T)J813S_CURSOR_SHADOWS * ASI_DISP_CURSOR_BUFFER_SIZE;
    uint64_t AlignedPhys = 0u, BaseIova = 0u;
    SIZE_T Offset = 0u;
    PVOID Raw, Shadow;
    ULONG i;

    KeInitializeSpinLock(&Cur->Lock);
    ExInitializePushLock(&Cur->ShapeLock);
    Cur->ActiveBuffer = J813S_CURSOR_NO_INDEX;
    Cur->PendingBuffer = J813S_CURSOR_NO_INDEX;
    Cur->PreviousBuffer = J813S_CURSOR_NO_INDEX;
    Cur->DesiredShadow = J813S_CURSOR_NO_INDEX;
    Cur->WorkerShadow = J813S_CURSOR_NO_INDEX;
    Cur->Slot = (Run->C.Board != NULL) ? Run->C.Board->cursor_slot
                                       : ASI_DIRECT_CURSOR_SLOT;
    if (Run->Session == NULL || !Run->Session->started)
        return;

    Raw = J813sContiguous(&Run->C, TotalBytes, &AlignedPhys, &Offset);
    if (Raw == NULL)
        return;
    Shadow = ExAllocatePool2(POOL_FLAG_NON_PAGED, ShadowBytes, J813S_TAG);
    if (Shadow == NULL) {
        MmFreeContiguousMemory(Raw);
        return;
    }
    RtlZeroMemory((uint8_t *)Raw + Offset, TotalBytes);
    RtlZeroMemory(Shadow, ShadowBytes);
    KeMemoryBarrier();

    if (asi_direct_session_map_cursor_pages(Run->Session, AlignedPhys,
                                          TotalBytes, &BaseIova) !=
        ASI_DIRECT_SESSION_OK) {
        ExFreePoolWithTag(Shadow, J813S_TAG);
        MmFreeContiguousMemory(Raw);
        return;
    }

    Cur->RawAlloc = Raw;
    Cur->ShadowAlloc = Shadow;
    for (i = 0; i < J813S_CURSOR_BUFFERS; i++) {
        Cur->BufferCpu[i] =
            (uint8_t *)Raw + Offset + (SIZE_T)i * ASI_DISP_CURSOR_BUFFER_SIZE;
        Cur->BufferIova[i] =
            BaseIova + (uint64_t)i * ASI_DISP_CURSOR_BUFFER_SIZE;
    }
    for (i = 0; i < J813S_CURSOR_SHADOWS; i++) {
        Cur->ShadowCpu[i] =
            (uint8_t *)Shadow + (SIZE_T)i * ASI_DISP_CURSOR_BUFFER_SIZE;
    }
    Cur->Ready = TRUE;
    Cur->AdmissionOpen = TRUE;
    DbgPrintEx(DPFLTR_IHVVIDEO_ID, DPFLTR_INFO_LEVEL,
               "AppleDisplay: J813 hardware cursor ready slot=%u iova=%llx\n",
               Cur->Slot, (unsigned long long)BaseIova);
}

static BOOLEAN J813sCursorHasPendingUpdate(PDIRECT_SESSION_RUN Run)
{
    J813S_CURSOR_STATE *Cur = &Run->Cursor;
    KIRQL OldIrql;
    uint64_t Desired;
    BOOLEAN Ready;

    if (!Cur->Ready)
        return FALSE;
    KeAcquireSpinLock(&Cur->Lock, &OldIrql);
    Ready = Cur->AdmissionOpen;
    Desired = Cur->DesiredGen;
    KeReleaseSpinLock(&Cur->Lock, OldIrql);
    return Ready && Desired != Cur->AppliedGen;
}

/* Under Run->Lock. Snapshots desired cursor state, copies a new shape into an
 * unclaimed DART buffer when needed, and updates session->cursor_plane. */
static VOID J813sCursorPrepareForSwapLocked(PDIRECT_SESSION_RUN Run, BOOLEAN IsPiggyback)
{
    J813S_CURSOR_STATE *Cur = &Run->Cursor;
    struct asi_disp_cursor_visibility Vis;
    struct asi_disp_cursor_shape Shape;
    struct asi_disp_cursor_rects Rects;
    struct asi_dcp_h17g_plane Plane;
    KIRQL OldIrql;
    uint64_t DesiredGen, ShapeGen;
    ULONG ShadowIndex, BufIndex;
    INT X, Y;
    BOOLEAN ShapeValid, SourceVisible, AdmissionOpen;
    BOOLEAN TargetVisible = FALSE, NeedCopy = FALSE;
    uint32_t PanelW, PanelH, SrcW, SrcH;
    struct asi_disp_rect PrimaryDst, CurInSrc, PanelCurDst;

    Cur->PendingNeedsSwap = FALSE;
    Cur->PendingValid = FALSE;
    if (!Cur->Ready || Run->Session == NULL)
        return;

    KeAcquireSpinLock(&Cur->Lock, &OldIrql);
    AdmissionOpen = Cur->AdmissionOpen;
    Vis = Cur->Visibility;
    Shape = Cur->Shape;
    ShapeValid = Cur->ShapeValid;
    SourceVisible = Cur->SourceVisible;
    X = Cur->X;
    Y = Cur->Y;
    DesiredGen = Cur->DesiredGen;
    ShapeGen = Cur->ShapeGen;
    ShadowIndex = Cur->DesiredShadow;
    NeedCopy = AdmissionOpen && ShapeValid &&
               (Cur->ActiveBuffer == J813S_CURSOR_NO_INDEX ||
                ShapeGen != Cur->AppliedShapeGen);
    Cur->WorkerShadow = NeedCopy ? ShadowIndex : J813S_CURSOR_NO_INDEX;
    KeReleaseSpinLock(&Cur->Lock, OldIrql);

    PanelW = Run->Session->client.dfb_width;
    PanelH = Run->Session->client.dfb_height;
    SrcW = (Run->ActiveSourceWidth != 0u) ? Run->ActiveSourceWidth : PanelW;
    SrcH = (Run->ActiveSourceHeight != 0u) ? Run->ActiveSourceHeight : PanelH;
    PrimaryDst.x = 0u;
    PrimaryDst.y = 0u;
    PrimaryDst.width = PanelW;
    PrimaryDst.height = PanelH;
    if (SrcW != PanelW || SrcH != PanelH) {
        if (asi_disp_compute_scaled_dst_rect(
                SrcW, SrcH, PanelW, PanelH,
                (enum asi_disp_scaling)Run->ActiveScaling,
                &PrimaryDst) != ASI_DISP_OK) {
            SrcW = PanelW;
            SrcH = PanelH;
            PrimaryDst.x = 0u;
            PrimaryDst.y = 0u;
            PrimaryDst.width = PanelW;
            PrimaryDst.height = PanelH;
        }
    }
    RtlZeroMemory(&Rects, sizeof(Rects));
    if (AdmissionOpen &&
        asi_disp_cursor_visibility_target(&Vis, ShapeValid, SourceVisible,
                                          Run->Owner.panel_on != 0) &&
        SrcW != 0u && SrcH != 0u) {
        if (asi_disp_cursor_clip(&Shape, X, Y, SrcW, SrcH, &Rects) ==
                ASI_DISP_CURSOR_OK &&
            Rects.visible) {
            TargetVisible = TRUE;
        }
    }

    if (!TargetVisible) {
        KeAcquireSpinLock(&Cur->Lock, &OldIrql);
        Cur->WorkerShadow = J813S_CURSOR_NO_INDEX;
        KeReleaseSpinLock(&Cur->Lock, OldIrql);

        asi_direct_session_set_cursor_plane(Run->Session, Cur->Slot, NULL);
        if (!Cur->HwVisible && !Run->Session->cursor_hw_visible) {
            /* Already hidden on DCP: nothing to submit on a standalone path. */
            Cur->AppliedGen = DesiredGen;
            return;
        }
        Cur->PendingValid = TRUE;
        Cur->PendingVisible = FALSE;
        Cur->PendingBuffer = J813S_CURSOR_NO_INDEX;
        Cur->PreviousBuffer = Cur->ActiveBuffer;
        Cur->PendingGen = DesiredGen;
        Cur->PendingShapeGen = Cur->AppliedShapeGen;
        Cur->PendingNeedsSwap = TRUE;
        if (IsPiggyback)
            (VOID)InterlockedIncrement(&Cur->PiggybackSwaps);
        return;
    }

    BufIndex = Cur->ActiveBuffer;
    if (NeedCopy) {
        uint64_t ClaimedMask = 0u;
        uint32_t Selected = 0u;

        if (Cur->ActiveBuffer < J813S_CURSOR_BUFFERS)
            ClaimedMask |= UINT64_C(1) << Cur->ActiveBuffer;
        if (Cur->PreviousBuffer < J813S_CURSOR_BUFFERS)
            ClaimedMask |= UINT64_C(1) << Cur->PreviousBuffer;
        if (ShadowIndex < J813S_CURSOR_SHADOWS &&
            asi_disp_cursor_select_buffer(
                J813S_CURSOR_BUFFERS,
                Cur->ActiveBuffer < J813S_CURSOR_BUFFERS
                    ? Cur->ActiveBuffer
                    : J813S_CURSOR_BUFFERS,
                ClaimedMask, &Selected) == ASI_DISP_CURSOR_OK) {
            BufIndex = Selected;
            RtlCopyMemory(Cur->BufferCpu[BufIndex],
                          Cur->ShadowCpu[ShadowIndex],
                          ASI_DISP_CURSOR_BUFFER_SIZE);
            KeMemoryBarrier();
        } else {
            BufIndex = J813S_CURSOR_NO_INDEX;
        }
    }

    KeAcquireSpinLock(&Cur->Lock, &OldIrql);
    Cur->WorkerShadow = J813S_CURSOR_NO_INDEX;
    KeReleaseSpinLock(&Cur->Lock, OldIrql);

    if (BufIndex >= J813S_CURSOR_BUFFERS)
        return;

    RtlZeroMemory(&Plane, sizeof(Plane));
    Plane.present = true;
    Plane.surface.width = Shape.surface_width;
    Plane.surface.height = Shape.surface_height;
    Plane.surface.stride = Shape.stride;
    Plane.surface.mapped_size = ASI_DISP_CURSOR_BUFFER_SIZE;
    Plane.surface.iova = Cur->BufferIova[BufIndex];
    Plane.surface.colorspace = ASI_DCP_H17G_COLORSPACE_P3_D65;
    Plane.surface.format = ASI_DCP_H17G_FORMAT_BGRA8;
    Plane.surface.straight_alpha = 1u;
    CurInSrc.x = Rects.dst_x;
    CurInSrc.y = Rects.dst_y;
    CurInSrc.width = Rects.width;
    CurInSrc.height = Rects.height;
    if (asi_disp_scale_cursor_rect(SrcW, SrcH, &PrimaryDst, &CurInSrc,
                                   &PanelCurDst) != ASI_DISP_OK) {
        PanelCurDst = CurInSrc;
    }
    Plane.src.x = Rects.src_x;
    Plane.src.y = Rects.src_y;
    Plane.src.width = Rects.width;
    Plane.src.height = Rects.height;
    Plane.dst.x = PanelCurDst.x;
    Plane.dst.y = PanelCurDst.y;
    Plane.dst.width = PanelCurDst.width;
    Plane.dst.height = PanelCurDst.height;
    asi_direct_session_set_cursor_plane(Run->Session, Cur->Slot, &Plane);

    Cur->PendingValid = TRUE;
    Cur->PendingVisible = TRUE;
    Cur->PendingBuffer = BufIndex;
    Cur->PreviousBuffer = Cur->ActiveBuffer;
    Cur->PendingGen = DesiredGen;
    Cur->PendingShapeGen = ShapeGen;
    Cur->PendingNeedsSwap = TRUE;
    (VOID)InterlockedExchange(&Cur->LastX, X);
    (VOID)InterlockedExchange(&Cur->LastY, Y);
    (VOID)InterlockedExchange(&Cur->LastW, (LONG)Rects.width);
    (VOID)InterlockedExchange(&Cur->LastH, (LONG)Rects.height);
    if (IsPiggyback)
        (VOID)InterlockedIncrement(&Cur->PiggybackSwaps);
}

/* Under Run->Lock: called when the swap carrying Pending cursor completes D590. */
static VOID J813sCursorOnSwapCompleteLocked(PDIRECT_SESSION_RUN Run)
{
    J813S_CURSOR_STATE *Cur = &Run->Cursor;
    KIRQL OldIrql;

    if (!Cur->PendingValid)
        return;
    Cur->AppliedGen = Cur->PendingGen;
    Cur->HwVisible = Cur->PendingVisible;
    if (Cur->PendingVisible) {
        Cur->ActiveBuffer = Cur->PendingBuffer;
        Cur->AppliedShapeGen = Cur->PendingShapeGen;
    } else {
        Cur->ActiveBuffer = J813S_CURSOR_NO_INDEX;
    }
    Cur->PendingValid = FALSE;
    Cur->PendingBuffer = J813S_CURSOR_NO_INDEX;
    Cur->PreviousBuffer = J813S_CURSOR_NO_INDEX;
    KeAcquireSpinLock(&Cur->Lock, &OldIrql);
    asi_disp_cursor_visibility_commit(&Cur->Visibility, Cur->HwVisible != FALSE);
    KeReleaseSpinLock(&Cur->Lock, OldIrql);
}

static VOID J813sCursorOnSwapFailedLocked(PDIRECT_SESSION_RUN Run, uint32_t SubmitRet)
{
    J813S_CURSOR_STATE *Cur = &Run->Cursor;

    if (!Cur->PendingValid)
        return;
    (VOID)InterlockedIncrement(&Cur->SwapErrors);
    if (SubmitRet != 0u)
        (VOID)InterlockedExchange(&Cur->LastSubmitRet, (LONG)SubmitRet);
    /* Advance AppliedGen on explicit rejection so the service thread does not
     * hot-loop on the same rejected state. */
    if (SubmitRet != 0u)
        Cur->AppliedGen = Cur->PendingGen;
    Cur->PendingValid = FALSE;
    Cur->PendingBuffer = J813S_CURSOR_NO_INDEX;
    Cur->PreviousBuffer = J813S_CURSOR_NO_INDEX;
}

static VOID J813sCursorOnPanelPowerLocked(PDIRECT_SESSION_RUN Run, BOOLEAN On)
{
    J813S_CURSOR_STATE *Cur = &Run->Cursor;
    KIRQL OldIrql;

    if (!Cur->Ready)
        return;
    if (!On) {
        Cur->HwVisible = FALSE;
        Cur->PendingValid = FALSE;
        Cur->PendingBuffer = J813S_CURSOR_NO_INDEX;
        Cur->PreviousBuffer = J813S_CURSOR_NO_INDEX;
        Cur->ActiveBuffer = J813S_CURSOR_NO_INDEX;
        KeAcquireSpinLock(&Cur->Lock, &OldIrql);
        asi_disp_cursor_visibility_lose_firmware_state(&Cur->Visibility);
        KeReleaseSpinLock(&Cur->Lock, OldIrql);
        if (Run->Session != NULL)
            asi_direct_session_set_cursor_plane(Run->Session, Cur->Slot, NULL);
    } else {
        KeAcquireSpinLock(&Cur->Lock, &OldIrql);
        if (Cur->ShapeValid)
            Cur->DesiredGen++;
        KeReleaseSpinLock(&Cur->Lock, OldIrql);
        J813sCursorPrepareForSwapLocked(Run, TRUE);
    }
}

BOOLEAN AppleDisplayDirectCursorReady(VOID)
{
    PDIRECT_SESSION_RUN Run = (PDIRECT_SESSION_RUN)InterlockedCompareExchangePointer(
        (PVOID volatile *)&J813sOwner, NULL, NULL);
    KIRQL OldIrql;
    BOOLEAN Ready;

    if (Run == NULL || Run->Stopped || !Run->Cursor.Ready ||
        KeGetCurrentIrql() > DISPATCH_LEVEL)
        return FALSE;
    KeAcquireSpinLock(&Run->Cursor.Lock, &OldIrql);
    Ready = Run->Cursor.Ready && Run->Cursor.AdmissionOpen;
    KeReleaseSpinLock(&Run->Cursor.Lock, OldIrql);
    return Ready;
}

static VOID J813sCursorWakeServiceIfNeeded(PDIRECT_SESSION_RUN Run)
{
    /* Skip redundant wakes while a DCP swap is in flight or the piggyback grace
     * timer is already armed; both paths check DesiredGen on completion/expiry
     * (full memory barrier ordering against PendingSwap / CursorGraceArmed). */
    if (InterlockedCompareExchange(&Run->PendingSwap, 0, 0) == 0 &&
        InterlockedCompareExchange(&Run->CursorGraceArmed, 0, 0) == 0) {
        (VOID)KeSetEvent(&Run->ServiceWakeEvent, IO_NO_INCREMENT, FALSE);
    }
}

NTSTATUS AppleDisplayDirectCursorSetPosition(
    _In_ INT X, _In_ INT Y, _In_ BOOLEAN Visible, _In_ BOOLEAN UpdatePosition)
{
    PDIRECT_SESSION_RUN Run = (PDIRECT_SESSION_RUN)InterlockedCompareExchangePointer(
        (PVOID volatile *)&J813sOwner, NULL, NULL);
    J813S_CURSOR_STATE *Cur;
    KIRQL OldIrql;
    BOOLEAN Changed = FALSE;

    if (Run == NULL || Run->Stopped || !Run->Cursor.Ready)
        return Visible ? STATUS_DEVICE_NOT_READY : STATUS_SUCCESS;
    Cur = &Run->Cursor;
    (VOID)InterlockedIncrement(&Cur->PosCalls);
    KeAcquireSpinLock(&Cur->Lock, &OldIrql);
    if (!Cur->AdmissionOpen) {
        KeReleaseSpinLock(&Cur->Lock, OldIrql);
        return Visible ? STATUS_DEVICE_NOT_READY : STATUS_SUCCESS;
    }
    if ((Cur->Visibility.requested_visible != 0u) != (Visible != FALSE)) {
        asi_disp_cursor_visibility_request(&Cur->Visibility, Visible != FALSE);
        Changed = TRUE;
    }
    if (UpdatePosition && (Cur->X != X || Cur->Y != Y)) {
        Cur->X = X;
        Cur->Y = Y;
        Changed = TRUE;
    }
    if (Changed)
        Cur->DesiredGen++;
    KeReleaseSpinLock(&Cur->Lock, OldIrql);
    if (Changed)
        J813sCursorWakeServiceIfNeeded(Run);
    return STATUS_SUCCESS;
}

NTSTATUS AppleDisplayDirectCursorSetShape(
    _In_ ULONG Flags,
    _In_ const VOID *Pixels,
    _In_ ULONG Width, _In_ ULONG Height, _In_ ULONG Pitch,
    _In_ ULONG XHot, _In_ ULONG YHot)
{
    PDIRECT_SESSION_RUN Run = (PDIRECT_SESSION_RUN)InterlockedCompareExchangePointer(
        (PVOID volatile *)&J813sOwner, NULL, NULL);
    J813S_CURSOR_STATE *Cur;
    struct asi_disp_cursor_shape NewShape;
    uint8_t *ShadowAddr;
    ULONG ShadowIndex;
    KIRQL OldIrql;
    NTSTATUS Status = STATUS_SUCCESS;
    int CoreStatus = ASI_DISP_CURSOR_OK;

    if (Flags != ASI_DISP_CURSOR_FLAG_MONOCHROME &&
        Flags != ASI_DISP_CURSOR_FLAG_COLOR &&
        Flags != ASI_DISP_CURSOR_FLAG_MASKED_COLOR)
        return STATUS_NOT_SUPPORTED;
    if (Run == NULL || Run->Stopped || !Run->Cursor.Ready)
        return STATUS_DEVICE_NOT_READY;
    Cur = &Run->Cursor;
    (VOID)InterlockedIncrement(&Cur->ShapeCalls);

    KeEnterCriticalRegion();
    ExAcquirePushLockExclusive(&Cur->ShapeLock);

    KeAcquireSpinLock(&Cur->Lock, &OldIrql);
    if (!Cur->AdmissionOpen) {
        KeReleaseSpinLock(&Cur->Lock, OldIrql);
        ExReleasePushLockExclusive(&Cur->ShapeLock);
        KeLeaveCriticalRegion();
        return STATUS_DEVICE_NOT_READY;
    }
    if (Cur->WorkerShadow < J813S_CURSOR_SHADOWS)
        ShadowIndex = Cur->WorkerShadow == 0u ? 1u : 0u;
    else
        ShadowIndex = Cur->DesiredShadow == 0u ? 1u : 0u;
    ShadowAddr = Cur->ShadowCpu[ShadowIndex];
    KeReleaseSpinLock(&Cur->Lock, OldIrql);

    __try {
        CoreStatus = asi_disp_cursor_copy_shape(
            Flags, Pixels, Width, Height, Pitch, XHot, YHot,
            ShadowAddr, ASI_DISP_CURSOR_BUFFER_SIZE, &NewShape);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        Status = GetExceptionCode();
        ExReleasePushLockExclusive(&Cur->ShapeLock);
        KeLeaveCriticalRegion();
        return Status;
    }
    if (CoreStatus != ASI_DISP_CURSOR_OK) {
        ExReleasePushLockExclusive(&Cur->ShapeLock);
        KeLeaveCriticalRegion();
        return CoreStatus == ASI_DISP_CURSOR_ERR_FORMAT
                   ? STATUS_NOT_SUPPORTED
                   : STATUS_INVALID_PARAMETER;
    }
    KeMemoryBarrier();

    KeAcquireSpinLock(&Cur->Lock, &OldIrql);
    if (!Cur->AdmissionOpen) {
        KeReleaseSpinLock(&Cur->Lock, OldIrql);
        ExReleasePushLockExclusive(&Cur->ShapeLock);
        KeLeaveCriticalRegion();
        return STATUS_DEVICE_NOT_READY;
    }
    Cur->ShadowShape[ShadowIndex] = NewShape;
    Cur->Shape = NewShape;
    Cur->DesiredShadow = ShadowIndex;
    Cur->ShapeValid = TRUE;
    Cur->ShapeGen++;
    if (Cur->ShapeGen == 0u)
        Cur->ShapeGen++;
    Cur->DesiredGen++;
    KeReleaseSpinLock(&Cur->Lock, OldIrql);

    ExReleasePushLockExclusive(&Cur->ShapeLock);
    KeLeaveCriticalRegion();
    J813sCursorWakeServiceIfNeeded(Run);
    return STATUS_SUCCESS;
}

VOID AppleDisplayDirectCursorSetSourceVisible(_In_ BOOLEAN Visible)
{
    PDIRECT_SESSION_RUN Run = (PDIRECT_SESSION_RUN)InterlockedCompareExchangePointer(
        (PVOID volatile *)&J813sOwner, NULL, NULL);
    KIRQL OldIrql;
    BOOLEAN Changed = FALSE;

    if (Run == NULL || Run->Stopped || !Run->Cursor.Ready)
        return;
    KeAcquireSpinLock(&Run->Cursor.Lock, &OldIrql);
    if (Run->Cursor.SourceVisible != (Visible != FALSE)) {
        Run->Cursor.SourceVisible = Visible != FALSE ? TRUE : FALSE;
        Run->Cursor.DesiredGen++;
        Changed = TRUE;
    }
    KeReleaseSpinLock(&Run->Cursor.Lock, OldIrql);
    if (Changed)
        J813sCursorWakeServiceIfNeeded(Run);
}

static VOID J813sClose(PDIRECT_SESSION_RUN Run)
{
    J813sUnmapAll(&Run->C);
    /* Item 9: page allocations and DART tables handed to the DCP stay
     * allocated for the boot. The session bookkeeping is not DMA memory. */
    if (Run->ServiceTimer != NULL) {
        (VOID)ExDeleteTimer(Run->ServiceTimer, TRUE, TRUE, NULL);
        Run->ServiceTimer = NULL;
    }
    if (Run->Session != NULL)
        ExFreePoolWithTag(Run->Session, J813S_TAG);
    if (Run->RecordWriteBuf != NULL)
        ExFreePoolWithTag(Run->RecordWriteBuf, J813S_TAG);
    if (Run->Record != NULL)
        ExFreePoolWithTag(Run->Record, J813S_TAG);
    if (Run->Gate != NULL)
        ExFreePoolWithTag(Run->Gate, J813S_TAG);
    if (Run->Probe != NULL)
        ExFreePoolWithTag(Run->Probe, J813S_TAG);
    ExFreePoolWithTag(Run, J813S_TAG);
}

/* Probe check, mappings, attach, session init and start. NULL only when
 * the run's own pool cannot be allocated; otherwise Run->Platform and
 * Gate->start_status say how far it got. */
static PDIRECT_SESSION_RUN J813sOpen(PDEVICE_OBJECT Pdo,
                            const struct asi_dcp_board_config *Board,
                            ULONG Arm,
                            const struct asi_direct_probe_result *Probe)
{
    struct asi_direct_session_config Config;
    uint64_t ProbeRoot[ASI_DIRECT_STREAM_COUNT] = {0};
    PDIRECT_SESSION_RUN Run;
    PDIRECT_SESSION_CONTEXT C;
    struct asi_direct_gate *Gate;
    int Platform;

    if (Board == NULL)
        Board = &asi_dcp_board_j813;
    Run = ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*Run), J813S_TAG);
    if (Run == NULL)
        return NULL;
    Run->Gate = ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*Run->Gate),
                                J813S_TAG);
    Run->Record = ExAllocatePool2(POOL_FLAG_NON_PAGED,
                                  ASI_DIRECT_GATE_RECORD_MAX, J813S_TAG);
    Run->RecordWriteBuf = ExAllocatePool2(POOL_FLAG_NON_PAGED,
                                          ASI_DIRECT_GATE_RECORD_MAX, J813S_TAG);
    if (Run->Gate == NULL || Run->Record == NULL) {
        J813sClose(Run);
        return NULL;
    }
    Run->Pdo = Pdo;
    Run->Arm = Arm;
    Run->StartUs = J813sNowUs(NULL);
    /* Item 75: kept for a crashlog capture later; none means no capture. */
    Run->Probe = ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*Run->Probe),
                                 J813S_TAG);
    if (Run->Probe != NULL)
        RtlCopyMemory(Run->Probe, Probe, sizeof(*Run->Probe));
    C = &Run->C;
    C->Board = Board;
    Gate = Run->Gate;
    C->Gate = Gate;
    Gate->arm = Arm;
    Gate->probe_status = Probe->status;
    Gate->probe_cpu_control = Probe->asc_cpu_control;
    Gate->probe_i2a_control = Probe->mbox_i2a_control;
    Gate->probe_a2i_control = Probe->mbox_a2i_control;

    /* Item 2: this boot's probe must be clean before any write. */
    Platform = asi_direct_gate_check_probe_ex(Board, Probe, ProbeRoot);
    if (Platform == ASI_DIRECT_GATE_OK) {
        C->Ram = MmGetPhysicalMemoryRanges();
        if (J813sReadS2rEnableFlag()) {
            switch (Board->board_id) {
            case ASI_DCP_BOARD_J813:
            case ASI_DCP_BOARD_J815:
            case ASI_DCP_BOARD_J704:
                C->S2rLayout = &asi_dcp_s2r_layout_t8142;
                C->S2rPsLen = J813S_T8142_PMGR_PS_LEN;
                C->S2rPwrgateLen = J813S_T8142_PMGR_PWRGATE_LEN;
                C->S2rPs = J813sMap(J813S_T8142_PMGR_PS_PA, C->S2rPsLen, TRUE);
                C->S2rPwrgate = J813sMap(J813S_T8142_PMGR_PWRGATE_PA,
                                         C->S2rPwrgateLen, TRUE);
                C->S2rPsWrDis = J813sMap(J813S_T8142_PSWRDIS_PAGE_PA,
                                         0x1000u, TRUE);
                if (C->S2rPs != NULL && C->S2rPwrgate != NULL &&
                    C->S2rPsWrDis != NULL)
                    C->S2rEnabled = TRUE;
                break;
            case ASI_DCP_BOARD_J514S:
            case ASI_DCP_BOARD_J516S:
                C->S2rLayout = &asi_dcp_s2r_layout_t6030;
                C->S2rPsLen = J813S_T6030_PMGR_PS_LEN;
                C->S2rPwrgateLen = J813S_T6030_PMGR_PWRGATE_LEN;
                C->S2rPs = J813sMap(J813S_T6030_PMGR_PS_PA, C->S2rPsLen, TRUE);
                C->S2rPwrgate = J813sMap(J813S_T6030_PMGR_PWRGATE_PA,
                                         C->S2rPwrgateLen, TRUE);
                C->S2rPsWrDis = NULL;
                if (C->S2rPs != NULL && C->S2rPwrgate != NULL)
                    C->S2rEnabled = TRUE;
                break;
            case ASI_DCP_BOARD_J516C:
            case ASI_DCP_BOARD_J514C:
            case ASI_DCP_BOARD_J514M:
            case ASI_DCP_BOARD_J516M:
                C->S2rLayout = &asi_dcp_s2r_layout_t6031;
                C->S2rPsLen = J813S_T6031_PMGR_PS_LEN;
                C->S2rPwrgateLen = J813S_T6031_PMGR_PWRGATE_LEN;
                C->S2rPs = J813sMap(J813S_T6031_PMGR_PS_PA, C->S2rPsLen, TRUE);
                C->S2rPwrgate = J813sMap(J813S_T6031_PMGR_PWRGATE_PA,
                                         C->S2rPwrgateLen, TRUE);
                C->S2rPsWrDis = NULL;
                if (C->S2rPs != NULL && C->S2rPwrgate != NULL)
                    C->S2rEnabled = TRUE;
                break;
            case ASI_DCP_BOARD_J713:
            case ASI_DCP_BOARD_J715:
            case ASI_DCP_BOARD_J604:
                C->S2rLayout = &asi_dcp_s2r_layout_t8132;
                C->S2rPsLen = J813S_T8132_PMGR_PS_LEN;
                C->S2rPwrgateLen = J813S_T8132_PMGR_PWRGATE_LEN;
                C->S2rPs = J813sMap(J813S_T8132_PMGR_PS_PA, C->S2rPsLen, TRUE);
                C->S2rPwrgate = J813sMap(J813S_T8132_PMGR_PWRGATE_PA,
                                         C->S2rPwrgateLen, TRUE);
                C->S2rPsWrDis = NULL;
                if (C->S2rPs != NULL && C->S2rPwrgate != NULL)
                    C->S2rEnabled = TRUE;
                break;
            case ASI_DCP_BOARD_J614S:
            case ASI_DCP_BOARD_J616S:
            case ASI_DCP_BOARD_J614C:
            case ASI_DCP_BOARD_J616C:
                C->S2rLayout = (Board->board_id == ASI_DCP_BOARD_J614C ||
                                Board->board_id == ASI_DCP_BOARD_J616C)
                                   ? &asi_dcp_s2r_layout_t6041
                                   : &asi_dcp_s2r_layout_t6040;
                C->S2rPsLen = J813S_T6040_PMGR_PS_LEN;
                C->S2rPwrgateLen = J813S_T6040_PMGR_PWRGATE_LEN;
                C->S2rPs = J813sMap(J813S_T6040_PMGR_PS_PA, C->S2rPsLen, TRUE);
                C->S2rPwrgate = J813sMap(J813S_T6040_PMGR_PWRGATE_PA,
                                         C->S2rPwrgateLen, TRUE);
                C->S2rPsWrDis = NULL;
                if (C->S2rPs != NULL && C->S2rPwrgate != NULL)
                    C->S2rEnabled = TRUE;
                break;
            default:
                break;
            }
        }
        C->Asc = J813sMap(
            Board->windows[ASI_DIRECT_DISP_3].start + Board->asc_offset,
            J813S_PAGE, C->S2rEnabled);
        if (Board->asc_v8_postoffice != 0u) {
            C->MailboxLength = Board->postoffice_mbox_length != 0u
                                   ? (SIZE_T)Board->postoffice_mbox_length
                                   : 0x80u;
            C->Mailbox = J813sMap(Board->postoffice_mbox_pa, C->MailboxLength,
                                  TRUE);
        } else {
            C->MailboxLength = J813S_PAGE;
            C->Mailbox = J813sMap(
                Board->windows[ASI_DIRECT_DISP_3].start + Board->mailbox_offset,
                J813S_PAGE, TRUE);
        }
        C->DcpDart.Length = (ULONG)Board->windows[ASI_DIRECT_DCP_DART].length;
        C->DcpDart.Base = J813sMap(Board->windows[ASI_DIRECT_DCP_DART].start,
                                   C->DcpDart.Length, TRUE);
        C->Disp0Dart.Length = (ULONG)Board->windows[ASI_DIRECT_DISP0_DART].length;
        C->Disp0Dart.Base = J813sMap(Board->windows[ASI_DIRECT_DISP0_DART].start,
                                     C->Disp0Dart.Length, TRUE);
        C->DcpDartIo.context = &C->DcpDart;
        C->DcpDartIo.read32 = J813sDartRead32;
        C->DcpDartIo.write32 = J813sDartWrite32;
        C->DcpDartIo.barrier = J813sDartBarrier;
        C->Disp0DartIo = C->DcpDartIo;
        C->Disp0DartIo.context = &C->Disp0Dart;
        if (C->Ram == NULL || C->Asc == NULL || C->Mailbox == NULL ||
            C->DcpDart.Base == NULL || C->Disp0Dart.Base == NULL)
            Platform = ASI_DIRECT_GATE_ERR_MAP;
    }
    if (Platform == ASI_DIRECT_GATE_OK)
        Platform = J813sAttachStreams(C, ProbeRoot);
    if (Platform == ASI_DIRECT_GATE_OK) {
        Run->Session = ExAllocatePool2(POOL_FLAG_NON_PAGED,
                                       sizeof(*Run->Session), J813S_TAG);
        if (Run->Session == NULL)
            Platform = ASI_DIRECT_GATE_ERR_MEMORY;
    }
    if (Platform == ASI_DIRECT_GATE_OK) {
        unsigned i;

        RtlZeroMemory(&Config, sizeof(Config));
        Config.board = Board;
        for (i = 0; i < ASI_DIRECT_STREAM_COUNT; i++)
            Config.roots[i] = (uint64_t *)C->Roots[i];
        RtlCopyMemory(Config.regs, asi_direct_dcp_registers,
                      sizeof(Config.regs));
        for (i = 0; i < Board->d411_reg_count &&
                    i < ASI_DCP_H17G_REGISTER_WINDOWS;
             i++) {
            Config.regs[i].base = Board->d411_regs[i].start;
            Config.regs[i].length = Board->d411_regs[i].length;
        }
        Config.clock_hz = (Board->clock_count > 0 && Board->clocks_hz[0] != 0)
                              ? Board->clocks_hz[0]
                              : 24000000u;
        Config.dfb_region_size =
            (Probe->fb_status == ASI_DIRECT_OK && Probe->fb_length != 0)
                ? Probe->fb_length
                : (uint64_t)Board->panel_stride * Board->panel_height;
        Config.proto_override =
            (uint32_t)InterlockedCompareExchange(&J813sProtoOverride, 0, 0);
        Config.poll_limit = J813S_POLL_LIMIT;
        Config.last_step = Arm == ASI_DIRECT_GATE_ARM_B ? ASI_DIRECT_STEP_POWER : 0;
        Config.s2r_panel_off_only =
            (C->S2rEnabled && C->S2rLayout != NULL &&
             C->S2rLayout->panel_off_only != 0u) ? 1u : 0u;
        struct asi_direct_session_ops SessionOps = J813sOps;
        if (C->S2rEnabled) {
            SessionOps.cpu_write32 = J813sCpuWrite32;
            SessionOps.s2r_disp_dart_streams = J813sS2rDispDartStreams;
            SessionOps.s2r_power_down = J813sS2rPowerDown;
            SessionOps.s2r_power_up = J813sS2rPowerUp;
        }
        if (asi_direct_session_init(Run->Session, &SessionOps, C, &Config) !=
            ASI_DIRECT_SESSION_OK)
            Platform = ASI_DIRECT_GATE_ERR_INIT;
    }
    Gate->platform_status = Platform;
    Run->Platform = Platform;
    if (Platform == ASI_DIRECT_GATE_OK) {
        Run->SessionUsed = TRUE;
        Gate->start_status = asi_direct_session_start(Run->Session);
        if (Run->Session->client.timings.modes_seen > 0u && Run->Pdo != NULL) {
            HANDLE RegKey = NULL;
            if (NT_SUCCESS(IoOpenDeviceRegistryKey(
                    Run->Pdo, PLUGPLAY_REGKEY_DRIVER, KEY_SET_VALUE,
                    &RegKey)) &&
                RegKey != NULL) {
                static const PCWSTR Names[7] = {
                    L"DcpTimingModesSeen",  L"DcpTimingComplete",
                    L"DcpActiveRefreshHz",  L"DcpModeSwitchStatus",
                    L"DcpModeSwitchRet",    L"DcpTimingModeId",
                    L"DcpColorModeId"
                };
                ULONG Vals[7] = {
                    Run->Session->client.timings.modes_seen,
                    Run->Session->client.timings.complete,
                    Run->Session->active_refresh_hz,
                    (ULONG)Run->Session->client.mode_switch_status,
                    Run->Session->client.mode_switch_ret,
                    Run->Session->client.active_timing_mode_id,
                    Run->Session->client.active_color_mode_id
                };
                for (ULONG vi = 0; vi < 7u; vi++) {
                    UNICODE_STRING VName;
                    RtlInitUnicodeString(&VName, Names[vi]);
                    (VOID)ZwSetValueKey(RegKey, &VName, 0, REG_DWORD,
                                        &Vals[vi], sizeof(Vals[vi]));
                }
                (VOID)ZwClose(RegKey);
            }
        }
    }
    return Run;
}

/* iBoot's scanout: this boot's probe gives the run shared by streams 0 and
 * 23, the DCP its size; the core refuses a surface that does not fit. */
static VOID J813sScanout(const struct asi_direct_probe_result *Probe,
                         const struct asi_direct_session *Session,
                         struct asi_direct_scanout *Scanout)
{
    RtlZeroMemory(Scanout, sizeof(*Scanout));
    if (Probe->fb_status != ASI_DIRECT_OK)
        return;
    Scanout->iova = Probe->fb_iova;
    Scanout->length = Probe->fb_length;
    Scanout->width = Session->client.dfb_width;
    Scanout->height = Session->client.dfb_height;
    Scanout->stride = (Scanout->width * 4u + 63u) & ~63u;
}

/* Gates 6-8 keep an owner; gates 7 and 8 attach Windows' framebuffer. */
#define J813S_OWNER_ARM(a) \
    ((a) == ASI_DIRECT_GATE_ARM_G || (a) == ASI_DIRECT_GATE_ARM_H || \
     (a) == ASI_DIRECT_GATE_ARM_I)
#define J813S_SURFACE_ARM(a) \
    ((a) == ASI_DIRECT_GATE_ARM_H || (a) == ASI_DIRECT_GATE_ARM_I)

/* Serialize the records into the run's buffers. Caller holds the lock if
 * the service thread runs. Returns the gate record size (0 = failed). */
static SIZE_T J813sSerialize(PDIRECT_SESSION_RUN Run)
{
    if (Run->SessionUsed)
        asi_direct_gate_snapshot_syslog(Run->Gate, Run->Session);
    Run->Gate->gate_us = J813sNowUs(NULL) - Run->StartUs;
    if (J813S_OWNER_ARM(Run->Arm)) {
        (VOID)asi_direct_owner_record(&Run->Owner, Run->Gate,
                                    Run->SessionUsed ? Run->Session : NULL,
                                    Run->OwnerRecord,
                                    sizeof(Run->OwnerRecord));
        J813sFillRuntimeStats(Run);
    }
    return asi_direct_gate_record(Run->Gate,
                                Run->SessionUsed ? Run->Session : NULL,
                                Run->Record, ASI_DIRECT_GATE_RECORD_MAX);
}

/* PASSIVE_LEVEL only (item 29). */
static NTSTATUS J813sWriteRecords(PDIRECT_SESSION_RUN Run, SIZE_T Size, BOOLEAN Flush)
{
    NTSTATUS Status;

    Status = Size != 0 ? J813sWriteRecord(Run->Pdo,
                                          L"AppleDisplayDirectSessionV1",
                                          Run->Record, (ULONG)Size, Flush)
                       : STATUS_BUFFER_TOO_SMALL;
    if (J813S_OWNER_ARM(Run->Arm)) {
        (VOID)J813sWriteRecord(Run->Pdo, L"AppleDisplayDirectOwnerV1",
                               Run->OwnerRecord, sizeof(Run->OwnerRecord),
                               Flush);
        (VOID)J813sWriteRecord(Run->Pdo, L"AppleDisplayDirectRuntimeStatsV1",
                               (const UCHAR *)&Run->RuntimeStats,
                               (ULONG)sizeof(Run->RuntimeStats), Flush);
    }
    return Status;
}

/* ---- The one-shot gates (5b, 5c, 5d) ---- */

NTSTATUS AppleDisplayDirectSessionGateRunEx(
    _In_ PDEVICE_OBJECT PhysicalDeviceObject,
    _In_ const struct asi_dcp_board_config *Board, _In_ ULONG Arm,
    _In_ const struct asi_direct_probe_result *Probe)
{
    PDIRECT_SESSION_RUN Run;
    NTSTATUS Status;

    if (KeGetCurrentIrql() != PASSIVE_LEVEL || Probe == NULL ||
        (Arm != ASI_DIRECT_GATE_ARM_B && Arm != ASI_DIRECT_GATE_ARM_C &&
         Arm != ASI_DIRECT_GATE_ARM_D))
        return STATUS_DEVICE_CONFIGURATION_ERROR; /* item 11 */
    Run = J813sOpen(PhysicalDeviceObject, Board, Arm, Probe);
    if (Run == NULL)
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    if (Run->SessionUsed) {
        if (Arm == ASI_DIRECT_GATE_ARM_D &&
            Run->Gate->start_status == ASI_DIRECT_SESSION_OK) {
            struct asi_direct_scanout Scanout;

            J813sScanout(Probe, Run->Session, &Scanout);
            (VOID)asi_direct_gate_screen_sleep(Run->Session, Run->Gate,
                                             &Scanout);
        } else if (Run->Session->serviceable) {
            /* Watch the mailbox for 2 s: echoes, callbacks, AFK reports. */
            (VOID)asi_direct_gate_observe(Run->Session, Run->Gate,
                                        ASI_DIRECT_GATE_WATCH_US);
        }
    }
    Status = J813sWriteRecords(Run, J813sSerialize(Run), TRUE);
    DbgPrintEx(DPFLTR_IHVVIDEO_ID, DPFLTR_INFO_LEVEL,
               "AppleDisplay: J813 DCP gate %08x platform=%d start=%d "
               "step=%u status=%d record=%x\n",
               Arm, Run->Platform, Run->Gate->start_status,
               Run->SessionUsed ? Run->Session->step : 0u,
               Run->SessionUsed ? Run->Session->status : 0, Status);
    J813sClose(Run);
    /* Item 13: always fail; BasicDisplay keeps the panel. */
    return STATUS_DEVICE_CONFIGURATION_ERROR;
}

NTSTATUS AppleDisplayDirectSessionGateRun(
    _In_ PDEVICE_OBJECT PhysicalDeviceObject, _In_ ULONG Arm,
    _In_ const struct asi_direct_probe_result *Probe)
{
    return AppleDisplayDirectSessionGateRunEx(PhysicalDeviceObject,
                                            &asi_dcp_board_j813, Arm, Probe);
}

/* ---- Gate 6: the panel owner ---- */

#define J813S_SERVICE_PERIOD_US UINT64_C(8000)  /* 8 ms idle (active swaps wake immediately via ServiceWakeEvent) */
#define J813S_SERVICE_ACTIVE_APPROACH_US UINT64_C(1000)
#define J813S_SERVICE_ACTIVE_WINDOW_US UINT64_C(250)
#define J813S_VBLANK_WINDOW_START_US UINT64_C(12500)
#define J813S_SERVICE_PERIOD_100NS (-80000LL)   /* 8 ms fallback */
#define J813S_RECORD_PERIOD_US UINT64_C(10000000)
/* Piggyback grace window after a primary D590 completes: while DWM is actively
 * flipping (e.g. window drag), defer standalone cursor swaps so they never
 * steal DCP's single outstanding swap slot (max_outstanding_presents == 1) and
 * force the next primary PresentScanout into settle_cursor. Primary presents
 * arriving inside this window piggyback the latest cursor state atomically;
 * once DWM stops flipping, standalone 120 Hz cursor swaps resume cleanly. */
#define J813S_CURSOR_PIGGYBACK_GRACE_120HZ_US UINT64_C(22000)
#define J813S_CURSOR_PIGGYBACK_GRACE_60HZ_US  UINT64_C(19000)

static BOOLEAN J813sPinCurrentThreadToPerfCores(
    _Out_ PGROUP_AFFINITY PreviousAffinity)
{
    KAFFINITY PerfMask = 0u;
    ULONG Length = 0u;
    NTSTATUS Status;

    if (PreviousAffinity == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return FALSE;
    RtlZeroMemory(PreviousAffinity, sizeof(*PreviousAffinity));

    Status = KeQueryLogicalProcessorRelationship(
        NULL, RelationProcessorCore, NULL, &Length);
    if (Status == STATUS_INFO_LENGTH_MISMATCH &&
        Length > 0u && Length <= 65536u) {
        PUCHAR Buffer = (PUCHAR)ExAllocatePool2(
            POOL_FLAG_NON_PAGED, Length, J813S_TAG);
        if (Buffer != NULL) {
            Status = KeQueryLogicalProcessorRelationship(
                NULL, RelationProcessorCore,
                (PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX)Buffer, &Length);
            if (NT_SUCCESS(Status)) {
                UCHAR MinEff = 0xffu;
                UCHAR MaxEff = 0u;
                BOOLEAN Seen = FALSE;
                ULONG Offset = 0u;

                while (Offset + RTL_SIZEOF_THROUGH_FIELD(
                                    SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX,
                                    Size) <= Length) {
                    PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX Entry =
                        (PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX)(Buffer + Offset);
                    if (Entry->Size == 0u || Entry->Size > Length - Offset)
                        break;
                    if (Entry->Relationship == RelationProcessorCore &&
                        Entry->Processor.GroupCount > 0u) {
                        KAFFINITY CoreMask = 0u;
                        USHORT G;

                        for (G = 0u; G < Entry->Processor.GroupCount; G++) {
                            if (Entry->Processor.GroupMask[G].Group == 0u)
                                CoreMask |= Entry->Processor.GroupMask[G].Mask;
                        }
                        if (CoreMask != 0u) {
                            UCHAR Eff = Entry->Processor.EfficiencyClass;
                            if (!Seen) {
                                MinEff = Eff;
                                MaxEff = Eff;
                                PerfMask = CoreMask;
                                Seen = TRUE;
                            } else {
                                if (Eff < MinEff)
                                    MinEff = Eff;
                                if (Eff > MaxEff) {
                                    MaxEff = Eff;
                                    PerfMask = CoreMask;
                                } else if (Eff == MaxEff) {
                                    PerfMask |= CoreMask;
                                }
                            }
                        }
                    }
                    Offset += Entry->Size;
                }
                if (!Seen || MaxEff <= MinEff)
                    PerfMask = 0u;
            }
            ExFreePoolWithTag(Buffer, J813S_TAG);
        }
    }

#if defined(_M_ARM64)
    if (PerfMask == 0u) {
        ULONG Count = KeQueryActiveProcessorCountEx(0u);
        if (Count > 1u && Count <= 64u) {
            ULONG MinPart = 0xffffffffu;
            ULONG MaxPart = 0u;
            BOOLEAN AllApple = TRUE;
            BOOLEAN Seen = FALSE;
            KAFFINITY PartMask = 0u;
            ULONG I;

            for (I = 0u; I < Count; I++) {
                GROUP_AFFINITY ProbeAff;
                GROUP_AFFINITY StepPrev;
                UINT64 Midr;
                ULONG Impl;
                ULONG Part;

                RtlZeroMemory(&ProbeAff, sizeof(ProbeAff));
                RtlZeroMemory(&StepPrev, sizeof(StepPrev));
                ProbeAff.Group = 0u;
                ProbeAff.Mask = (KAFFINITY)1ULL << I;
                KeSetSystemGroupAffinityThread(&ProbeAff, &StepPrev);
                Midr = (UINT64)_ReadStatusReg(ARM64_SYSREG(3, 0, 0, 0, 0));
                KeRevertToUserGroupAffinityThread(&StepPrev);

                Impl = (ULONG)((Midr >> 24) & 0xffu);
                Part = (ULONG)((Midr >> 4) & 0xfffu);
                if (Impl != 0x61u) {
                    AllApple = FALSE;
                    break;
                }
                if (!Seen) {
                    MinPart = Part;
                    MaxPart = Part;
                    PartMask = (KAFFINITY)1ULL << I;
                    Seen = TRUE;
                } else {
                    if (Part < MinPart)
                        MinPart = Part;
                    if (Part > MaxPart) {
                        MaxPart = Part;
                        PartMask = (KAFFINITY)1ULL << I;
                    } else if (Part == MaxPart) {
                        PartMask |= (KAFFINITY)1ULL << I;
                    }
                }
            }
            if (AllApple && Seen && MaxPart > MinPart)
                PerfMask = PartMask;
        }
    }
#endif

    if (PerfMask != 0u) {
        GROUP_AFFINITY Aff;

        RtlZeroMemory(&Aff, sizeof(Aff));
        Aff.Group = 0u;
        Aff.Mask = PerfMask;
        KeSetSystemGroupAffinityThread(&Aff, PreviousAffinity);
        return TRUE;
    }
    return FALSE;
}

static VOID J813sServiceTimerCallback(PEX_TIMER Timer, PVOID Context)
{
    PDIRECT_SESSION_RUN Run = Context;

    UNREFERENCED_PARAMETER(Timer);
    if (Run != NULL) {
        (VOID)InterlockedExchange(&Run->TimerFired, 1);
        (VOID)KeSetEvent(&Run->ServiceWakeEvent, IO_NO_INCREMENT, FALSE);
    }
}

static VOID J813sLock(PDIRECT_SESSION_RUN Run)
{
    (VOID)KeWaitForSingleObject(&Run->Lock, Executive, KernelMode, FALSE,
                                NULL);
}

static VOID J813sUnlock(PDIRECT_SESSION_RUN Run)
{
    (VOID)KeReleaseMutex(&Run->Lock, FALSE);
}

static VOID J813sDeliver(PDIRECT_SESSION_RUN Run)
{
    struct apple_display_present_completion Event;
    APPLE_DISPLAY_PRESENT_COMPLETION_CALLBACK Callback = NULL;
    PVOID Context = NULL;
    /* This mutex serializes delivery and synchronous unregister. The
     * interface forbids callback reentry, so it is never held by an RPC. */
    (VOID)KeWaitForSingleObject(&Run->CallbackLock, Executive, KernelMode,
                                FALSE, NULL);
    J813sLock(Run);
    if (asi_direct_external_event(&Run->External, &Event) && !Run->Stopped) {
        Callback = Run->ExternalCallback;
        Context = Run->ExternalCallbackContext;
    }
    InterlockedExchange(&Run->ExternalOwned, Run->External.active ? 1 : 0);
    J813sUnlock(Run);
    if (Callback != NULL) Callback(Context, &Event);
    (VOID)KeReleaseMutex(&Run->CallbackLock, FALSE);
}

static uint32_t J813sClampUs(uint64_t Us)
{
    return Us > MAXULONG ? MAXULONG : (uint32_t)Us;
}

static VOID J813sRecordWriteWorker(PVOID Context)
{
    PDIRECT_SESSION_RUN Run = Context;
    uint64_t Wrote = J813sNowUs(NULL);
    SIZE_T Size = Run->RecordWriteSize;
    BOOLEAN Flush = Run->RecordWriteFlush;

    if (Size != 0 && Run->RecordWriteBuf != NULL)
        (VOID)J813sWriteRecord(Run->Pdo, L"AppleDisplayDirectSessionV1",
                               Run->RecordWriteBuf, (ULONG)Size, Flush);
    if (J813S_OWNER_ARM(Run->Arm)) {
        (VOID)J813sWriteRecord(Run->Pdo, L"AppleDisplayDirectOwnerV1",
                               Run->OwnerWriteBuf,
                               sizeof(Run->OwnerWriteBuf), Flush);
        (VOID)J813sWriteRecord(Run->Pdo, L"AppleDisplayDirectRuntimeStatsV1",
                               (const UCHAR *)&Run->RuntimeStatsWriteBuf,
                               (ULONG)sizeof(Run->RuntimeStatsWriteBuf), Flush);
    }
    if (Run->C.S2rEnabled)
        J813sWriteS2rTelemetry(Run->Session, &Run->C);
    Wrote = J813sNowUs(NULL) - Wrote;
    J813sLock(Run);
    Run->Owner.record_writes++;
    Run->Owner.record_write_total_us += Wrote;
    if (Wrote > Run->Owner.max_record_write_us)
        Run->Owner.max_record_write_us = J813sClampUs(Wrote);
    J813sUnlock(Run);
    (VOID)InterlockedExchange(&Run->RecordWorkBusy, 0);
    (VOID)KeSetEvent(&Run->RecordWorkDoneEvent, IO_NO_INCREMENT, FALSE);
}

static VOID J813sServiceThread(PVOID Context)
{
    PDIRECT_SESSION_RUN Run = Context;
    LARGE_INTEGER Period;
    PVOID WaitObjects[2];
    uint64_t LastRecord = J813sNowUs(NULL);
    uint32_t PriorServiceUs = 0, PriorRecordUs = 0;
    GROUP_AFFINITY PrevAffinity;
    BOOLEAN PinnedPerf;

    /* Pin onto performance cores (avoiding E-core wake latency) and elevate
     * above DWM/MMCSS threads (priority 24) so D590 swap completions reach
     * AppleAgxWddm and DWM immediately after DCP's mailbox IRQ. */
    PinnedPerf = J813sPinCurrentThreadToPerfCores(&PrevAffinity);
    (VOID)KeSetPriorityThread(KeGetCurrentThread(), LOW_REALTIME_PRIORITY + 8);

    WaitObjects[0] = &Run->StopEvent;
    WaitObjects[1] = &Run->ServiceWakeEvent;
    Period.QuadPart = J813S_SERVICE_PERIOD_100NS;
    for (;;) {
        uint64_t Slept = J813sNowUs(NULL), Woke, Wrote;
        uint64_t TargetUs = J813S_SERVICE_PERIOD_US;
        NTSTATUS Wait;
        uint32_t Handled = 0;
        uint32_t FrameDoneBefore;
        uint64_t Now;
        SIZE_T Size = 0;
        BOOLEAN Write, Dirty, QueuedAsync = FALSE;
        BOOLEAN HaveEvent = FALSE;
        BOOLEAN IrqDriven =
            AppleDisplayDirectIrqActive() &&
            InterlockedCompareExchange(&J813sIrq.Observed, 0, 0) != 0;
        BOOLEAN Pending =
            InterlockedCompareExchange(&Run->PendingSwap, 0, 0) != 0;
        BOOLEAN PanelOff =
            (Run->Owner.panel_on == 0 || Run->Suspended) ? TRUE : FALSE;
        BOOLEAN CursorDirty =
            !PanelOff && !Pending && J813sCursorHasPendingUpdate(Run);
        BOOLEAN CursorDeferred = FALSE;
        BOOLEAN SkipSleep = FALSE;
        BOOLEAN WaitIndefinite = FALSE;
        uint32_t ActiveHz =
            (Run->Session != NULL && Run->Session->active_refresh_hz == 120u)
                ? 120u
                : 60u;
        uint64_t CursorGraceUs = (ActiveHz == 120u)
                                     ? J813S_CURSOR_PIGGYBACK_GRACE_120HZ_US
                                     : J813S_CURSOR_PIGGYBACK_GRACE_60HZ_US;
        uint64_t LastPrimUs =
            (uint64_t)InterlockedCompareExchange64(&Run->LastPrimaryD590Us, 0, 0);

        if (CursorDirty) {
            if (InterlockedCompareExchange(&Run->ExternalOwned, 0, 0) != 0 &&
                LastPrimUs != 0u && Slept >= LastPrimUs &&
                (Slept - LastPrimUs) < CursorGraceUs) {
                uint64_t RemainUs =
                    (CursorGraceUs - (Slept - LastPrimUs)) + UINT64_C(100);
                CursorDeferred = TRUE;
                if (IrqDriven) {
                    TargetUs = RemainUs;
                    if (J813sIrqRingDepth() != 0u)
                        SkipSleep = TRUE;
                } else if (RemainUs < TargetUs) {
                    TargetUs = RemainUs;
                }
            } else {
                SkipSleep = TRUE;
            }
        } else if (Run->Suspended ||
                   (PanelOff && !Pending &&
                    (J813sIrqRingDepth() == 0u ||
                     (Run->Session != NULL &&
                      Run->Session->s2r_state != ASI_DIRECT_S2R_RUNNING &&
                      Run->Session->s2r_state != ASI_DIRECT_S2R_REFUSED_OFF)))) {
            WaitIndefinite = TRUE;
        } else if (IrqDriven) {
            TargetUs = Pending ? J813S_IRQ_WATCHDOG_ACTIVE_US
                               : J813S_IRQ_WATCHDOG_IDLE_US;
            if (J813sIrqRingDepth() != 0u)
                SkipSleep = TRUE;
        } else if (Pending) {
            uint64_t LastVb = Run->LastVBlankUs;
            uint64_t VBlankWindowStartUs =
                (ActiveHz == 120u) ? UINT64_C(6250) : J813S_VBLANK_WINDOW_START_US;
            if (LastVb != 0 && Slept >= LastVb &&
                Slept - LastVb < VBlankWindowStartUs) {
                uint64_t UntilWindow =
                    VBlankWindowStartUs - (Slept - LastVb);
                TargetUs = UntilWindow > J813S_SERVICE_ACTIVE_APPROACH_US
                               ? J813S_SERVICE_ACTIVE_APPROACH_US
                               : (UntilWindow > J813S_SERVICE_ACTIVE_WINDOW_US
                                      ? UntilWindow
                                      : J813S_SERVICE_ACTIVE_WINDOW_US);
            } else {
                TargetUs = J813S_SERVICE_ACTIVE_WINDOW_US;
            }
        }

        (VOID)InterlockedExchange(&Run->TimerFired, 0);
        if (SkipSleep) {
            (VOID)InterlockedExchange(&Run->CursorGraceArmed, 0);
            if (KeReadStateEvent(&Run->StopEvent) != 0)
                break;
        } else if (WaitIndefinite) {
            /* Panel is blanked (Modern Standby / monitor off): sleep with zero
             * timer wakeups until StopEvent or ServiceWakeEvent (panel on). */
            Wait = KeWaitForMultipleObjects(2, WaitObjects, WaitAny,
                                            Executive, KernelMode, FALSE,
                                            NULL, NULL);
            if (Wait == STATUS_WAIT_0)
                break;
        } else if (Run->ServiceTimer != NULL) {
            EXT_SET_PARAMETERS SetParams;
            PEXT_SET_PARAMETERS ParamsPtr = NULL;

            if (!IrqDriven || CursorDeferred) {
                ExInitializeSetTimerParameters(&SetParams);
                SetParams.NoWakeTolerance = 0;
                ParamsPtr = &SetParams;
            }
            (VOID)InterlockedExchange(&Run->CursorGraceArmed,
                                      CursorDeferred ? 1 : 0);
            /* EX_TIMER_HIGH_RESOLUTION with zero wake tolerance when polled
             * or deferring cursor grace honours sub-ms intervals without
             * coalescing or 15.6 ms quantization. */
            (VOID)ExSetTimer(Run->ServiceTimer,
                             -(LONGLONG)TargetUs * 10LL, 0, ParamsPtr);
            Wait = KeWaitForMultipleObjects(2, WaitObjects, WaitAny,
                                            Executive, KernelMode, FALSE,
                                            NULL, NULL);
            (VOID)ExCancelTimer(Run->ServiceTimer, NULL);
            (VOID)InterlockedExchange(&Run->CursorGraceArmed, 0);
            if (Wait == STATUS_WAIT_0)
                break;
        } else {
            (VOID)InterlockedExchange(&Run->CursorGraceArmed, 0);
            Wait = KeWaitForSingleObject(&Run->StopEvent, Executive,
                                         KernelMode, FALSE, &Period);
            if (Wait == STATUS_SUCCESS)
                break;
        }
        Woke = J813sNowUs(NULL);
        J813sLock(Run);
        if (Run->Stopped) {
            J813sUnlock(Run);
            break;
        }
        if (InterlockedExchange(&Run->TimerFired, 0) != 0)
            Run->ServiceWakeTimer++;
        else if (CursorDirty && !CursorDeferred)
            Run->ServiceWakeCursor++;
        else if (IrqDriven || J813sIrqRingDepth() != 0u)
            Run->ServiceWakeIrq++;
        Now = J813sNowUs(NULL);
        /* Item 79: the gap is scheduling lateness (woke after the target
         * period) plus waiting for the owner lock (a swap holding it). */
        if (Woke - Slept > TargetUs &&
            Woke - Slept - TargetUs > Run->Owner.max_sched_late_us)
            Run->Owner.max_sched_late_us =
                J813sClampUs(Woke - Slept - TargetUs);
        if (Now - Woke > Run->Owner.max_lock_wait_us)
            Run->Owner.max_lock_wait_us =
                J813sClampUs(Now - Woke);
        if (Run->LastServiceUs != 0 &&
            Now - Run->LastServiceUs > Run->Owner.max_service_gap_us) {
            Run->Owner.max_service_gap_us = Now - Run->LastServiceUs;
            Run->Owner.gap_at_us = Now - Run->Session->start_us;
            Run->Owner.gap_prior_service_us = PriorServiceUs;
            Run->Owner.gap_prior_record_us = PriorRecordUs;
            Run->Owner.gap_sched_late_us = J813sClampUs(
                Woke - Slept > TargetUs ? Woke - Slept - TargetUs : 0u);
            Run->Owner.gap_lock_wait_us = J813sClampUs(Now - Woke);
        }
        Run->LastServiceUs = Now;
        FrameDoneBefore = Run->Session->frame_done_count;
        if ((Run->Session->s2r_state != ASI_DIRECT_S2R_RUNNING &&
             Run->Session->s2r_state != ASI_DIRECT_S2R_REFUSED_OFF) ||
            Run->Suspended) {
            Handled = 0;
            Run->Gate->service_status = ASI_DIRECT_SESSION_OK;
        } else {
            Run->Gate->service_status =
                asi_direct_session_service(Run->Session, 64, &Handled);
        }
        Run->Gate->service_rounds++;
        Run->Gate->service_messages += Handled;
        /* Track real hardware D590 VBlank phase only; D300 nits reports arrive
         * ~3 ms after D590 and would shift the tight VBlank approach window
         * past the next D590 deadline. */
        if (Run->Session->frame_done_count != FrameDoneBefore) {
            uint64_t DoneNow = J813sNowUs(NULL);
            Run->LastVBlankUs = Now;
            if (Run->External.event_ready)
                (VOID)InterlockedExchange64(&Run->LastPrimaryD590Us,
                                            (LONGLONG)DoneNow);
            if (IrqDriven) {
                Run->D590IrqCount++;
                if (Run->C.RxTimeUs != 0u && DoneNow >= Run->C.RxTimeUs) {
                    uint32_t LatUs = J813sClampUs(DoneNow - Run->C.RxTimeUs);
                    Run->D590LastLatencyUs = LatUs;
                    if (LatUs > Run->D590MaxLatencyUs)
                        Run->D590MaxLatencyUs = LatUs;
                }
            } else {
                Run->D590PollCount++;
            }
        }
        if (!Run->External.pending && !Run->External.cursor_pending &&
            Run->Cursor.PendingValid) {
            J813sCursorOnSwapCompleteLocked(Run);
        }
        /* Coalesced standalone hardware cursor swap when no primary flip is
         * in flight AND the primary piggyback grace window has elapsed.
         * While DWM is actively flipping (window drag/animation), primary
         * presents piggyback the latest cursor state with zero extra DCP
         * RPCs and zero VBlank stealing. */
        {
            uint64_t CursorCheckNow = J813sNowUs(NULL);
            uint64_t LastPrimNow = (uint64_t)InterlockedCompareExchange64(
                &Run->LastPrimaryD590Us, 0, 0);
            uint32_t CurActiveHz =
                (Run->Session != NULL && Run->Session->active_refresh_hz == 120u)
                    ? 120u
                    : 60u;
            uint64_t CurGraceUs = (CurActiveHz == 120u)
                                      ? J813S_CURSOR_PIGGYBACK_GRACE_120HZ_US
                                      : J813S_CURSOR_PIGGYBACK_GRACE_60HZ_US;
            BOOLEAN InPiggybackGrace =
                LastPrimNow != 0u && CursorCheckNow >= LastPrimNow &&
                (CursorCheckNow - LastPrimNow) < CurGraceUs;

            if (Run->Cursor.Ready && Run->Owner.panel_on && !Run->Suspended &&
                Run->External.active &&
                !Run->External.pending && !Run->External.cursor_pending &&
                !Run->External.event_ready && !Run->External.closed &&
                !Run->External.closing && !InPiggybackGrace &&
                J813sCursorHasPendingUpdate(Run)) {
                J813sCursorPrepareForSwapLocked(Run, FALSE);
                if (Run->Cursor.PendingNeedsSwap) {
                    uint32_t SubmitRet = 0u;
                    int CStatus = asi_direct_external_cursor_present(
                        &Run->External, &Run->Owner, &SubmitRet);
                    if (CStatus == ASI_DIRECT_SESSION_OK) {
                        (VOID)InterlockedIncrement(&Run->Cursor.StandaloneSwaps);
                        if (!Run->External.cursor_pending)
                            J813sCursorOnSwapCompleteLocked(Run);
                    } else {
                        J813sCursorOnSwapFailedLocked(Run, SubmitRet);
                    }
                }
            }
        }
        (VOID)InterlockedExchange(
            &Run->PendingSwap,
            (Run->External.pending || Run->External.cursor_pending ||
             Run->Owner.flip.in_flight) ? 1 : 0);
        Dirty = InterlockedExchange(&Run->Dirty, 0) != 0;
        Write = Dirty || Now - LastRecord >= J813S_RECORD_PERIOD_US;
        if (Write) {
            Size = J813sSerialize(Run);
            if (!Dirty && Run->RecordWriteBuf != NULL &&
                InterlockedCompareExchange(&Run->RecordWorkBusy, 1, 0) == 0) {
                if (Size != 0)
                    RtlCopyMemory(Run->RecordWriteBuf, Run->Record, Size);
                RtlCopyMemory(Run->OwnerWriteBuf, Run->OwnerRecord,
                              sizeof(Run->OwnerWriteBuf));
                Run->RuntimeStatsWriteBuf = Run->RuntimeStats;
                Run->RecordWriteSize = Size;
                Run->RecordWriteFlush = FALSE;
                (VOID)KeClearEvent(&Run->RecordWorkDoneEvent);
                QueuedAsync = TRUE;
                LastRecord = Now;
            }
        }
        HaveEvent = Run->External.event_ready != 0;
        (VOID)InterlockedExchange(&Run->ExternalOwned,
                                  Run->External.active ? 1 : 0);
        PriorServiceUs = J813sClampUs(J813sNowUs(NULL) - Now);
        J813sUnlock(Run);
        if (HaveEvent)
            J813sDeliver(Run);
        PriorRecordUs = 0;
        if (QueuedAsync) {
            /* Offload periodic registry persistence to DelayedWorkQueue so
             * the realtime D590 service thread never stalls ~20 ms on disk. */
            ExQueueWorkItem(&Run->RecordWorkItem, DelayedWorkQueue);
        } else if (Write && Dirty) {
            /* Rare dirty event (power/brightness/error): flush now. */
            Wrote = J813sNowUs(NULL);
            (VOID)J813sWriteRecords(Run, Size, TRUE);
            LastRecord = Now;
            Wrote = J813sNowUs(NULL) - Wrote;
            PriorRecordUs = J813sClampUs(Wrote);
            J813sLock(Run);
            Run->Owner.record_writes++;
            Run->Owner.record_write_total_us += Wrote;
            if (Wrote > Run->Owner.max_record_write_us)
                Run->Owner.max_record_write_us =
                    J813sClampUs(Wrote);
            J813sUnlock(Run);
        }
        J813sCaptureAfterCrash(Run);
    }
    if (PinnedPerf)
        KeRevertToUserGroupAffinityThread(&PrevAffinity);
    PsTerminateSystemThread(STATUS_SUCCESS);
}

static VOID J813sCaptureAfterCrash(PDIRECT_SESSION_RUN Run)
{
    uint64_t Iova, Size, CrashUs;
    SIZE_T TailSize;

    if (Run->CrashlogWritten || Run->Probe == NULL ||
        InterlockedCompareExchange(&Run->CrashPending, 0, 0) == 0 ||
        KeGetCurrentIrql() != PASSIVE_LEVEL)
        return;
    Run->CrashlogWritten = TRUE;
    J813sLock(Run);
    Iova = Run->Session->rtkit.rtkit.crashlog.device_address;
    Size = Run->Session->rtkit.rtkit.crashlog.size;
    CrashUs = Run->Session->crash_us;
    /* Items 88-95: our own buffers, copied while nothing else uses the
     * session. */
    TailSize = asi_direct_crashlog_tail(Run->Session, Run->CrashTail,
                                      sizeof(Run->CrashTail));
    J813sUnlock(Run);
    /* Not under the owner lock: mapping and the registry take time. */
    (VOID)J813sCaptureCrashlog(Run->Pdo, Run->C.Board, Run->Probe, Iova, Size,
                               ASI_DIRECT_CRASHLOG_SOURCE_CRASH,
                               (uint32_t)(CrashUs / 1000u),
                               TailSize != 0 ? Run->CrashTail : NULL);
}

NTSTATUS AppleDisplayDirectOwnerStartEx(
    _In_ PDEVICE_OBJECT PhysicalDeviceObject,
    _In_ const struct asi_dcp_board_config *Board, _In_ ULONG Arm,
    _In_ const struct asi_direct_probe_result *Probe)
{
    struct asi_direct_scanout Scanout;
    OBJECT_ATTRIBUTES Attributes;
    HANDLE Thread = NULL;
    PDIRECT_SESSION_RUN Run;
    NTSTATUS Status;

    if (KeGetCurrentIrql() != PASSIVE_LEVEL || Probe == NULL ||
        J813sOwner != NULL ||
        !J813S_OWNER_ARM(Arm))
        return STATUS_DEVICE_CONFIGURATION_ERROR; /* items 11, 36 */
    Run = J813sOpen(PhysicalDeviceObject, Board, Arm, Probe);
    if (Run == NULL)
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    Status = STATUS_DEVICE_CONFIGURATION_ERROR;
    if (Run->SessionUsed && Run->Gate->start_status == ASI_DIRECT_SESSION_OK) {
        J813sScanout(Probe, Run->Session, &Scanout);
        if (asi_direct_owner_init(&Run->Owner, Run->Session, Run->Gate,
                                &Scanout) == ASI_DIRECT_SESSION_OK)
            Status = STATUS_SUCCESS;
    }
    if (NT_SUCCESS(Status)) {
        J813sCursorInit(Run);
        KeInitializeMutex(&Run->Lock, 0);
        KeInitializeMutex(&Run->CallbackLock, 0);
        asi_direct_external_init(&Run->External);
        KeInitializeEvent(&Run->StopEvent, NotificationEvent, FALSE);
        KeInitializeEvent(&Run->ServiceWakeEvent, SynchronizationEvent, FALSE);
        KeInitializeEvent(&Run->RpcWakeEvent, SynchronizationEvent, FALSE);
        KeInitializeEvent(&Run->RecordWorkDoneEvent, NotificationEvent, TRUE);
        ExInitializeWorkItem(&Run->RecordWorkItem, J813sRecordWriteWorker, Run);
        Run->ServiceTimer = ExAllocateTimer(J813sServiceTimerCallback, Run,
                                            EX_TIMER_HIGH_RESOLUTION);
        InitializeObjectAttributes(&Attributes, NULL, OBJ_KERNEL_HANDLE, NULL,
                                   NULL);
        Status = PsCreateSystemThread(&Thread, THREAD_ALL_ACCESS, &Attributes,
                                      NULL, NULL, J813sServiceThread, Run);
        if (NT_SUCCESS(Status)) {
            Status = ObReferenceObjectByHandle(Thread, THREAD_ALL_ACCESS, NULL,
                                               KernelMode,
                                               (PVOID *)&Run->Thread, NULL);
            ZwClose(Thread);
            if (!NT_SUCCESS(Status)) {
                /* Without a reference the thread cannot be waited for: tell
                 * it to stop and leave the run allocated, never freed under
                 * a thread that may still read it. */
                KeSetEvent(&Run->StopEvent, IO_NO_INCREMENT, FALSE);
                return STATUS_DEVICE_CONFIGURATION_ERROR;
            }
        }
    }
    (VOID)J813sWriteRecords(Run, J813sSerialize(Run), TRUE);
    DbgPrintEx(DPFLTR_IHVVIDEO_ID, DPFLTR_INFO_LEVEL,
               "AppleDisplay: J813 panel owner platform=%d start=%d "
               "step=%u status=%x\n",
               Run->Platform, Run->Gate->start_status,
               Run->SessionUsed ? Run->Session->step : 0u, Status);
    if (!NT_SUCCESS(Status)) {
        J813sClose(Run);
        return STATUS_DEVICE_CONFIGURATION_ERROR; /* item 26 */
    }
#if APPLE_DISPLAY_DIRECT_BURST
    Run->Owner.burst_enabled = J813sBurstArmed ? 1u : 0u;
    J813sBurstArmed = FALSE;
#endif
    KeMemoryBarrier();
    (VOID)InterlockedExchangePointer((PVOID volatile *)&J813sOwner, Run);
    if (Run->C.S2rEnabled)
        J813sWriteS2rTelemetry(Run->Session, &Run->C);
    if (J813sIrqRingDepth() != 0u)
        (VOID)KeSetEvent(&Run->ServiceWakeEvent, IO_NO_INCREMENT, FALSE);
    return STATUS_SUCCESS;
}

NTSTATUS AppleDisplayDirectOwnerStart(
    _In_ PDEVICE_OBJECT PhysicalDeviceObject, _In_ ULONG Arm,
    _In_ const struct asi_direct_probe_result *Probe)
{
    return AppleDisplayDirectOwnerStartEx(PhysicalDeviceObject,
                                        &asi_dcp_board_j813, Arm, Probe);
}

/* ntifs.h only; exported by ntoskrnl. */
NTKERNELAPI BOOLEAN SeTokenIsAdmin(_In_ PACCESS_TOKEN Token);

#if APPLE_DISPLAY_DIRECT_BURST
VOID AppleDisplayDirectSetBurstArmed(_In_ BOOLEAN Armed)
{
    J813sBurstArmed = Armed;
}
#endif

/* B2: the standard kernel check on the caller's own token, as a value the
 * core judges (fail closed). Nothing else about tokens. */
static uint32_t J813sCallerCheck(VOID)
{
    SECURITY_SUBJECT_CONTEXT Subject;
    PACCESS_TOKEN Token;
    uint32_t Caller;

    if (KeGetCurrentIrql() != PASSIVE_LEVEL)
        return ASI_DIRECT_CALLER_ERROR;
    SeCaptureSubjectContext(&Subject);
    SeLockSubjectContext(&Subject);
    Token = Subject.ClientToken != NULL ? Subject.ClientToken
                                        : Subject.PrimaryToken;
    /* An impersonation token below SecurityImpersonation (identification,
     * anonymous) is refused, as the kernel's own access check does. */
    if (Token == NULL)
        Caller = ASI_DIRECT_CALLER_NO_TOKEN;
    else if (Subject.ClientToken != NULL &&
             Subject.ImpersonationLevel < SecurityImpersonation)
        Caller = ASI_DIRECT_CALLER_LOW_LEVEL;
    else
        Caller = SeTokenIsAdmin(Token) ? ASI_DIRECT_CALLER_ADMIN
                                       : ASI_DIRECT_CALLER_NOT_ADMIN;
    SeUnlockSubjectContext(&Subject);
    SeReleaseSubjectContext(&Subject);
    return Caller;
}

/* Read-only collection survives the retirement of the burst experiment.
 * The old fixed request format is accepted only for COLLECT; no arm,
 * mailbox service, swap, unmap, or invalidate is reachable here. */
VOID AppleDisplayDirectOwnerCollect(_Inout_updates_bytes_(Size) PUCHAR Io,
                                  _In_ ULONG Size)
{
    PDIRECT_SESSION_RUN Run = J813sOwner;
    LONG Result = ASI_DIRECT_BURST_ERR_INPUT;
    ULONG Sequence = 0;

    if (Io == NULL || Size != ASI_DIRECT_BURST_IO_SIZE)
        return;
    if (*(UNALIGNED ULONG *)(Io + 0) != ASI_DIRECT_BURST_MAGIC ||
        *(UNALIGNED ULONG *)(Io + 4) != ASI_DIRECT_BURST_VERSION ||
        *(UNALIGNED ULONG *)(Io + 8) != 0u ||
        *(UNALIGNED ULONG *)(Io + 12) != ASI_DIRECT_BURST_MODE_COLLECT)
        goto out;
    if (J813sCallerCheck() != ASI_DIRECT_CALLER_ADMIN) {
        Result = ASI_DIRECT_BURST_ERR_ADMIN;
        goto out;
    }
    Result = ASI_DIRECT_BURST_ERR_OFF;
    if (Run == NULL)
        goto out;
    J813sLock(Run);
    if (!Run->Stopped && Run->SessionUsed &&
        Run->Session->s2r_state != ASI_DIRECT_S2R_DOMAINS_OFF &&
        Run->Session->s2r_state != ASI_DIRECT_S2R_FAULTED) {
        asi_direct_session_dart_snapshot(Run->Session,
            &Run->Session->dart_collect, 5u, 0u);
        Sequence = ++Run->Owner.collect_sequence;
        if (Run->Session->dart_collect.status == 0 &&
            asi_direct_owner_record(&Run->Owner, Run->Gate, Run->Session,
                Run->BurstRecord, sizeof(Run->BurstRecord)) != 0 &&
            NT_SUCCESS(J813sWriteRecord(Run->Pdo, L"AppleDisplayDirectOwnerV1",
                Run->BurstRecord, sizeof(Run->BurstRecord), TRUE)))
            Result = 0;
        else
            Result = ASI_DIRECT_BURST_ERR_INPUT;
    }
    J813sUnlock(Run);
out:
    RtlZeroMemory(Io + 0x10, ASI_DIRECT_BURST_IO_SIZE - 0x10);
    *(UNALIGNED LONG *)(Io + 0x10) = Result;
    *(UNALIGNED ULONG *)(Io + 0x20) = Sequence;
}

#if APPLE_DISPLAY_DIRECT_BURST
VOID AppleDisplayDirectOwnerBurst(_Inout_updates_bytes_(Size) PUCHAR Io,
                                _In_ ULONG Size)
{
    PDIRECT_SESSION_RUN Run = J813sOwner;
    uint32_t Caller;

    if (Io == NULL || Size != ASI_DIRECT_BURST_IO_SIZE)
        return;
    Caller = J813sCallerCheck(); /* judged and counted by the core */
    if (Run == NULL) {
        RtlZeroMemory(Io + 0x10, ASI_DIRECT_BURST_IO_SIZE - 0x10);
        *(UNALIGNED LONG *)(Io + 0x10) = ASI_DIRECT_BURST_ERR_OFF;
        return;
    }
    J813sLock(Run);
    if (Run->Stopped || Run->Quiescing || !Run->SessionUsed) {
        J813sUnlock(Run);
        RtlZeroMemory(Io + 0x10, ASI_DIRECT_BURST_IO_SIZE - 0x10);
        *(UNALIGNED LONG *)(Io + 0x10) = ASI_DIRECT_BURST_ERR_OFF;
        return;
    }
    (VOID)asi_direct_owner_burst(&Run->Owner, Run->Session, Caller, Io, Size);
    /* B7: the step is in the flushed owner record before the caller sees
     * its result. A private copy: the service thread's buffer may be in a
     * registry write outside the lock. */
    if (asi_direct_owner_record(&Run->Owner, Run->Gate, Run->Session,
                              Run->BurstRecord, sizeof(Run->BurstRecord)) != 0)
        (VOID)J813sWriteRecord(Run->Pdo, L"AppleDisplayDirectOwnerV1",
                               Run->BurstRecord, sizeof(Run->BurstRecord),
                               TRUE);
    J813sUnlock(Run);
}
#endif

BOOLEAN AppleDisplayDirectOwnerActive(VOID)
{
    PDIRECT_SESSION_RUN Run = J813sOwner;

    return Run != NULL && !Run->Stopped;
}

const struct asi_dcp_board_config *AppleDisplayDirectOwnerBoard(VOID)
{
    PDIRECT_SESSION_RUN Run = J813sOwner;

    return (Run != NULL && !Run->Stopped) ? Run->C.Board : NULL;
}

/* IRQL <= APC_LEVEL: AppleDisplay calls this under its fast mutex. */
NTSTATUS AppleDisplayDirectOwnerSetPanelPower(_In_ BOOLEAN On)
{
    PDIRECT_SESSION_RUN Run = J813sOwner;
    int Status;

    if (Run == NULL)
        return STATUS_SUCCESS;
    J813sLock(Run);
    if (Run->Quiescing) {
        J813sUnlock(Run);
        return STATUS_DEVICE_BUSY;
    }
    if (Run->Stopped) {
        J813sUnlock(Run);
        return STATUS_SUCCESS;
    }
    if (Run->External.active) {
        if (Run->External.cursor_pending) {
            (VOID)asi_direct_external_settle_cursor(&Run->External);
            if (!Run->External.cursor_pending)
                J813sCursorOnSwapCompleteLocked(Run);
        }
        J813sCursorOnPanelPowerLocked(Run, On);
        Status = asi_direct_external_panel_power(&Run->External, &Run->Owner,
                                               Run->Gate, On ? 1 : 0);
        if (On && Status == ASI_DIRECT_SESSION_OK && Run->C.S2rEnabled &&
            !(Run->Session->s2r_state == ASI_DIRECT_S2R_DOMAINS_OFF) && Run->C.S2rSavedIrqArmed) {
            (VOID)InterlockedExchange(&J813sIrq.Armed, 1);
            Run->C.S2rSavedIrqArmed = 0;
        }
        if (On && Status == ASI_DIRECT_SESSION_OK && Run->Cursor.PendingValid)
            J813sCursorOnSwapCompleteLocked(Run);
        if (!Run->External.pending && !Run->External.cursor_pending)
            (VOID)InterlockedExchange(&Run->PendingSwap, 0);
    } else {
        J813sCursorOnPanelPowerLocked(Run, On);
        Status = asi_direct_owner_panel_power(&Run->Owner, Run->Session,
                                            Run->Gate, On ? 1 : 0);
        if (On && Status == ASI_DIRECT_SESSION_OK && Run->C.S2rEnabled &&
            !(Run->Session->s2r_state == ASI_DIRECT_S2R_DOMAINS_OFF) && Run->C.S2rSavedIrqArmed) {
            (VOID)InterlockedExchange(&J813sIrq.Armed, 1);
            Run->C.S2rSavedIrqArmed = 0;
        }
        if (On && Status == ASI_DIRECT_SESSION_OK && Run->Cursor.PendingValid)
            J813sCursorOnSwapCompleteLocked(Run);
    }
    InterlockedExchange(&Run->Dirty, 1);
    J813sUnlock(Run);
    if (Run->C.S2rEnabled && KeGetCurrentIrql() == PASSIVE_LEVEL)
        J813sWriteS2rTelemetry(Run->Session, &Run->C);
    (VOID)KeSetEvent(&Run->ServiceWakeEvent, IO_NO_INCREMENT, FALSE);
    DbgPrintEx(DPFLTR_IHVVIDEO_ID, DPFLTR_INFO_LEVEL,
               "AppleDisplay: J813 panel %s status=%d (ext=%u)\n",
               On ? "on" : "off", Status, Run->External.active ? 1u : 0u);
    /* A failed swap leaves the panel as it was (item 32); dxgkrnl gets
     * success either way, the record has the failure. */
    return STATUS_SUCCESS;
}

BOOLEAN AppleDisplayDirectOwnerPanelOn(VOID)
{
    PDIRECT_SESSION_RUN Run = J813sOwner;
    BOOLEAN On;

    if (Run == NULL || Run->Stopped)
        return FALSE;
    J813sLock(Run);
    On = (!Run->Stopped && Run->Owner.panel_on != 0) ? TRUE : FALSE;
    J813sUnlock(Run);
    return On;
}

VOID AppleDisplayDirectOwnerDeliverPending(VOID)
{
    PDIRECT_SESSION_RUN Run = J813sOwner;

    if (Run == NULL || Run->Stopped || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return;
    J813sDeliver(Run);
}

BOOLEAN AppleDisplayDirectOwnerBrightnessEnabled(VOID)
{
    PDIRECT_SESSION_RUN Run = J813sOwner;

    return Run != NULL && !Run->Stopped && !Run->Quiescing &&
           J813S_SURFACE_ARM(Run->Arm);
}

ULONG AppleDisplayDirectOwnerGetBrightness(VOID)
{
    PDIRECT_SESSION_RUN Run = J813sOwner;

    if (Run == NULL || Run->Stopped)
        return 0;
    return (ULONG)InterlockedCompareExchange(
        (volatile LONG *)&Run->Owner.saved_nits, 0, 0);
}

/* PASSIVE_LEVEL, no AppleDisplay lock held (gate 7 item 37). */
NTSTATUS AppleDisplayDirectOwnerAttachSurface(_In_ PHYSICAL_ADDRESS Physical,
                                            _In_ ULONG Width,
                                            _In_ ULONG Height,
                                            _In_ ULONG Pitch)
{
    PDIRECT_SESSION_RUN Run = J813sOwner;
    int Status;

    if (Run == NULL || !J813S_SURFACE_ARM(Run->Arm) ||
        Physical.QuadPart <= 0 || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_SUCCESS;
    J813sLock(Run);
    if (Run->Quiescing) {
        J813sUnlock(Run);
        return STATUS_DEVICE_BUSY;
    }
    if (Run->Stopped) {
        J813sUnlock(Run);
        return STATUS_SUCCESS;
    }
    if (Run->Session != NULL &&
        (Run->Session->s2r_state == ASI_DIRECT_S2R_DOMAINS_OFF ||
         Run->Session->s2r_state == ASI_DIRECT_S2R_FAULTED)) {
        J813sUnlock(Run);
        return STATUS_DEVICE_NOT_READY;
    }
    Status = asi_direct_owner_attach_surface(&Run->Owner, Run->Session,
                                           Run->Gate,
                                           (uint64_t)Physical.QuadPart, Width,
                                           Height, Pitch);
    InterlockedExchange(&Run->Dirty, 1);
    J813sUnlock(Run);
    (VOID)KeSetEvent(&Run->ServiceWakeEvent, IO_NO_INCREMENT, FALSE);
    DbgPrintEx(DPFLTR_IHVVIDEO_ID, DPFLTR_INFO_LEVEL,
               "AppleDisplay: J813 surface %llx %lux%lu/%lu attach=%d\n",
               (unsigned long long)Physical.QuadPart, Width, Height, Pitch,
               Status);
    return Status == ASI_DIRECT_SESSION_OK ? STATUS_SUCCESS
                                         : STATUS_DEVICE_HARDWARE_ERROR;
}

/* PASSIVE_LEVEL, no AppleDisplay lock held (items 61, 69, 70). */
NTSTATUS AppleDisplayDirectOwnerAttachSurfaces(_In_ PHYSICAL_ADDRESS Physical,
                                             _In_ PHYSICAL_ADDRESS BackPhysical,
                                             _In_ ULONG64 BackLength,
                                             _In_ ULONG Width, _In_ ULONG Height,
                                             _In_ ULONG Pitch,
                                             _Out_ BOOLEAN *FlipsEnabled,
                                             _Out_ BOOLEAN *BackMapped)
{
    PDIRECT_SESSION_RUN Run = J813sOwner;
    int Status;

    if (FlipsEnabled == NULL || BackMapped == NULL)
        return STATUS_INVALID_PARAMETER;
    *FlipsEnabled = FALSE;
    *BackMapped = FALSE;
    if (Run == NULL || Run->Arm != ASI_DIRECT_GATE_ARM_I ||
        Physical.QuadPart <= 0 || BackPhysical.QuadPart <= 0 ||
        KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_DEVICE_NOT_READY;
    J813sLock(Run);
    if (Run->Stopped || Run->Quiescing ||
        (Run->Session != NULL &&
         (Run->Session->s2r_state == ASI_DIRECT_S2R_DOMAINS_OFF ||
          Run->Session->s2r_state == ASI_DIRECT_S2R_FAULTED))) {
        J813sUnlock(Run);
        return STATUS_DEVICE_NOT_READY;
    }
    Status = asi_direct_owner_attach_surfaces(
        &Run->Owner, Run->Session, Run->Gate, (uint64_t)Physical.QuadPart,
        (uint64_t)BackPhysical.QuadPart, (uint64_t)BackLength, Width, Height,
        Pitch);
    *FlipsEnabled = Run->Owner.flip.enabled ? TRUE : FALSE;
    *BackMapped = Run->Owner.flip.physical[1] != 0 ? TRUE : FALSE;
    InterlockedExchange(&Run->Dirty, 1);
    J813sUnlock(Run);
    (VOID)KeSetEvent(&Run->ServiceWakeEvent, IO_NO_INCREMENT, FALSE);
    DbgPrintEx(DPFLTR_IHVVIDEO_ID, DPFLTR_INFO_LEVEL,
               "AppleDisplay: J813 attach %llx back %llx attach=%d flips=%u "
               "enable=%d\n",
               (unsigned long long)Physical.QuadPart,
               (unsigned long long)BackPhysical.QuadPart, Status,
               (unsigned)*FlipsEnabled, (int)Run->Owner.flip.enable_status);
    return Status == ASI_DIRECT_SESSION_OK ? STATUS_SUCCESS
                                         : STATUS_DEVICE_HARDWARE_ERROR;
}

/* IRQL <= APC_LEVEL: AppleDisplay calls this under its fast mutex. */
NTSTATUS AppleDisplayDirectOwnerSetBrightness(_In_ ULONG Nits)
{
    PDIRECT_SESSION_RUN Run = J813sOwner;
    int Status;

    if (Run == NULL || !J813S_SURFACE_ARM(Run->Arm))
        return STATUS_DEVICE_NOT_READY;
    J813sLock(Run);
    if (Run->Stopped || Run->Quiescing) {
        J813sUnlock(Run);
        return STATUS_DEVICE_NOT_READY;
    }
    if (Run->External.active) {
        Status = asi_direct_external_set_brightness(&Run->External, &Run->Owner,
                                                  Nits);
        if (!Run->External.pending)
            (VOID)InterlockedExchange(&Run->PendingSwap, 0);
    } else {
        Status = asi_direct_owner_set_brightness(&Run->Owner, Run->Session,
                                               Run->Gate, Nits);
    }
    InterlockedExchange(&Run->Dirty, 1);
    J813sUnlock(Run);
    (VOID)KeSetEvent(&Run->ServiceWakeEvent, IO_NO_INCREMENT, FALSE);
    return Status == ASI_DIRECT_SESSION_OK ? STATUS_SUCCESS
                                         : STATUS_DEVICE_HARDWARE_ERROR;
}

/* ---- Gate 8: flips ---- */

BOOLEAN AppleDisplayDirectOwnerFlipArmed(VOID)
{
    PDIRECT_SESSION_RUN Run = J813sOwner;

    return Run != NULL && !Run->Stopped && !Run->Quiescing &&
           Run->Arm == ASI_DIRECT_GATE_ARM_I;
}

/* PASSIVE_LEVEL, no AppleDisplay lock held. Returns with the owner lock
 * held on success (items 59, 60: no swap can come between the draw and its
 * flip). */
NTSTATUS AppleDisplayDirectOwnerFlipBegin(_In_opt_ const LONG *Damage,
                                        _Out_ ULONG *Index, _Out_ LONG *Copy,
                                        _Out_ BOOLEAN *CopyValid)
{
    PDIRECT_SESSION_RUN Run = J813sOwner;
    struct asi_direct_rect D, C;
    uint32_t I = 0;
    int Valid = 0;
    int Status;

    if (Index == NULL || Copy == NULL || CopyValid == NULL)
        return STATUS_INVALID_PARAMETER;
    *Index = 0;
    *CopyValid = FALSE;
    if (Run == NULL || Run->Arm != ASI_DIRECT_GATE_ARM_I ||
        KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_DEVICE_NOT_READY;
    J813sLock(Run);
    if (Run->Stopped || Run->Quiescing || !Run->Owner.flip.enabled) {
        J813sUnlock(Run);
        return STATUS_DEVICE_NOT_READY;
    }
    if (Damage != NULL) {
        D.left = Damage[0];
        D.top = Damage[1];
        D.right = Damage[2];
        D.bottom = Damage[3];
    }
    Status = asi_direct_owner_flip_begin(&Run->Owner, Run->Session,
                                       Damage != NULL ? &D : NULL, &I, &C,
                                       &Valid);
    if (Status != ASI_DIRECT_SESSION_OK) {
        InterlockedExchange(&Run->Dirty, 1);
        J813sUnlock(Run);
        return Status == ASI_DIRECT_SESSION_ERR_BUSY ? STATUS_DEVICE_BUSY
                                                    : STATUS_DEVICE_HARDWARE_ERROR;
    }
    *Index = I;
    Copy[0] = C.left;
    Copy[1] = C.top;
    Copy[2] = C.right;
    Copy[3] = C.bottom;
    *CopyValid = Valid ? TRUE : FALSE;
    return STATUS_SUCCESS; /* owner lock held until FlipCommit */
}

/* Only after a successful FlipBegin, on the same thread. */
VOID AppleDisplayDirectOwnerFlipCommit(_In_ BOOLEAN Drawn)
{
    PDIRECT_SESSION_RUN Run = J813sOwner;
    int Status;

    Status = asi_direct_owner_flip_commit(&Run->Owner, Run->Session,
                                        Drawn ? 1 : 0);
    /* A normal frame must not make the mailbox service thread flush the
     * registry at frame rate. Periodic persistence and explicit COLLECT
     * retain counters; exceptional/fallback paths still request a write.
     * A copy failure returns OK from the core, hence the separate Drawn. */
    if (Status != ASI_DIRECT_SESSION_OK || !Drawn ||
        Run->Owner.flip.draw_front || Run->Owner.flip.degraded)
        InterlockedExchange(&Run->Dirty, 1);
    J813sUnlock(Run);
}

/* PASSIVE_LEVEL, no display lock held. Existing holders cannot create new
 * work after Quiescing; service, callbacks, Retired and Unmap remain alive.
 * A retry is a poll of one retained restore transaction, not a new present. */
NTSTATUS AppleDisplayDirectOwnerQuiesce(VOID)
{
    PDIRECT_SESSION_RUN Run = J813sOwner;
    int Core;
    ULONG Attempt;
    int Status;
    
    if (KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_DEVICE_STATE;
    if (Run == NULL) return STATUS_SUCCESS;
    
    J813sLock(Run);
    /* If S2R is suspended, resume DCP before quiesce to ensure mailbox works */
    if (Run->Session != NULL &&
        Run->Session->s2r_state != ASI_DIRECT_S2R_RUNNING) {
        Status = asi_direct_session_s2r_resume(Run->Session);
        if (Status != ASI_DIRECT_SESSION_OK) {
            /* Cannot resume - return busy, do not wedge */
            J813sUnlock(Run);
            return STATUS_DEVICE_BUSY;
        }
        /* Ensure IRQ is armed after resume */
        if (Run->C.S2rEnabled && Run->C.S2rSavedIrqArmed) {
            (VOID)InterlockedExchange(&J813sIrq.Armed, 1);
            Run->C.S2rSavedIrqArmed = 0;
        }
    }
    J813sUnlock(Run);
    
    for (Attempt = 0; Attempt < 2; Attempt++) {
        J813sLock(Run);
        Run->Quiescing = TRUE;
        if (Run->Cursor.Ready) {
            KIRQL OldIrql;
            KeAcquireSpinLock(&Run->Cursor.Lock, &OldIrql);
            Run->Cursor.AdmissionOpen = FALSE;
            KeReleaseSpinLock(&Run->Cursor.Lock, OldIrql);
            if (Run->Session != NULL)
                asi_direct_session_set_cursor_plane(Run->Session, Run->Cursor.Slot,
                                                  NULL);
        }
        Core = Run->Stopped
            ? (Run->External.restore_complete ? 0 : ASI_DIRECT_SESSION_ERR_BUSY)
            : asi_direct_external_quiesce(&Run->External, Run->Session,
                                       &Run->Owner);
        InterlockedExchange(&Run->Dirty, 1);
        J813sUnlock(Run);
        /* Callback delivery is outside the owner mutex. Its consumption can
         * release an otherwise empty external lease; check once afterward. */
        J813sDeliver(Run);
        if (Core == 0) return STATUS_SUCCESS;
    }
    return STATUS_DEVICE_BUSY;
}

NTSTATUS AppleDisplayDirectOwnerTryStop(VOID)
{
    PDIRECT_SESSION_RUN Run = J813sOwner;
    int Core;
    NTSTATUS Status = AppleDisplayDirectOwnerQuiesce();
    if (!NT_SUCCESS(Status)) return Status;
    if (Run != NULL) {
        J813sLock(Run);
        Core = asi_direct_external_stop_ready(&Run->External, &Run->Owner);
        J813sUnlock(Run);
        if (Core != 0) return STATUS_DEVICE_BUSY;
    }
    AppleDisplayDirectOwnerStop();
    return STATUS_SUCCESS;
}

/* PASSIVE_LEVEL: forced final shutdown/unload, or successful TryStop.
 * RemoveDevice, Unload (item 27). The DCP stays adopted until reboot, and
 * so does the run: it is marked stopped under the lock and never freed or
 * unmapped, so a power call that raced the stop finds it intact and does
 * nothing. One owner per boot (item 36). */
static volatile LONG J813sHvFbPaused;

static VOID J813sHvFbShadowCtl(ULONG64 Action)
{
#if defined(_M_ARM64) && defined(__clang__)
    register ULONG64 x0 __asm__("x0") = 0x4155524146424354ULL; /* HV_FB_SHADOW_CTL_MAGIC */
    register ULONG64 x1 __asm__("x1") = Action;
    __asm__ __volatile__("hvc #0" : "+r"(x0) : "r"(x1) : "memory");
    (VOID)x0;
#else
    UNREFERENCED_PARAMETER(Action);
#endif
}

static VOID J813sStopLocked(PDIRECT_SESSION_RUN Run);
static VOID J813sStopTail(PDIRECT_SESSION_RUN Run);

VOID AppleDisplayDirectOwnerStop(VOID)
{
    PDIRECT_SESSION_RUN Run = J813sOwner;

    if (Run == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return;
    J813sLock(Run);
    if (Run->Stopped) {
        J813sUnlock(Run);
        return;
    }
    J813sStopLocked(Run);
    J813sUnlock(Run);
    J813sStopTail(Run);
}

/* Under Lock: no session call after this one. */
static VOID J813sStopLocked(PDIRECT_SESSION_RUN Run)
{
    Run->Stopped = TRUE;
    if (Run->Cursor.Ready) {
        KIRQL OldIrql;
        KeAcquireSpinLock(&Run->Cursor.Lock, &OldIrql);
        Run->Cursor.AdmissionOpen = FALSE;
        KeReleaseSpinLock(&Run->Cursor.Lock, OldIrql);
    }
}

/* Unlocked, once, after J813sStopLocked. */
static VOID J813sStopTail(PDIRECT_SESSION_RUN Run)
{
    SIZE_T Size;

    if (Run->Thread != NULL) {
        KeSetEvent(&Run->StopEvent, IO_NO_INCREMENT, FALSE);
        (VOID)KeWaitForSingleObject(Run->Thread, Executive, KernelMode, FALSE,
                                    NULL);
        ObDereferenceObject(Run->Thread);
        Run->Thread = NULL;
    }
    AppleDisplayDirectIrqSilence();
    (VOID)KeWaitForSingleObject(&Run->RecordWorkDoneEvent, Executive,
                                KernelMode, FALSE, NULL);
    if (Run->ServiceTimer != NULL) {
        (VOID)ExDeleteTimer(Run->ServiceTimer, TRUE, TRUE, NULL);
        Run->ServiceTimer = NULL;
    }
    J813sLock(Run);
    /* Item 66: the POST framebuffer back on the panel before BasicDisplay
     * draws into it again. */
    if (!Run->External.active && !Run->Disowned &&
        (Run->Session == NULL ||
         (Run->Session->s2r_state != ASI_DIRECT_S2R_DOMAINS_OFF &&
          Run->Session->s2r_state != ASI_DIRECT_S2R_FAULTED)))
        (VOID)asi_direct_owner_flip_disable(&Run->Owner, Run->Session);
    if (InterlockedExchange(&J813sHvFbPaused, 0) != 0)
        J813sHvFbShadowCtl(0ULL);
    /* External pages remain retained: Stop is not a scanout barrier. */
    Size = J813sSerialize(Run);
    J813sUnlock(Run);
    (VOID)J813sWriteRecords(Run, Size, TRUE);
    (VOID)AppleDisplayDirectScanoutRegister(NULL, NULL);
    if (!Run->Disowned)
        J813sCaptureAfterCrash(Run);
}

/* ---- Adapter power: S4 cold restart (F16, failure model C1-C21) ---- */

/* ResumeLastState: what the D0 check found. */
#define J813S_RESUME_LIVE          0  /* warm: roots and slots as we left them */
#define J813S_RESUME_COLD          1  /* iBoot cold-booted DCP: restarted */
#define J813S_RESUME_MIXED         2  /* not ours to decide: stopped */
#define J813S_RESUME_S2R_WARM      3  /* S2R domains still off: left to s2r_resume */
#define J813S_RESUME_DOMAINS_OFF   4  /* domains neither on nor lowered by us:
                                         stopped */
#define J813S_RESUME_ATTACH        5  /* a stream did not attach: stopped */
#define J813S_RESUME_ROOT_REFUSED  6  /* new root in OS RAM / unmappable / moved
                                         under live slots: stopped */

static VOID J813sWriteResumeTelemetry(const J813S_RUN *Run)
{
    HANDLE Key = NULL;
    static const PCWSTR Names[] = {
        L"DcpResumes", L"DcpResumesCold", L"DcpResumeLastState",
        L"DcpResumeLastStatus", L"DcpResumeLastStep",
        L"DcpResumePsSys", L"DcpResumePsFe", L"DcpResumePsCpu",
    };
    ULONG Vals[RTL_NUMBER_OF(Names)];

    if (KeGetCurrentIrql() != PASSIVE_LEVEL)
        return;
    Vals[0] = Run->Resumes;
    Vals[1] = Run->ResumesCold;
    Vals[2] = (ULONG)Run->ResumeLastState;
    Vals[3] = (ULONG)Run->ResumeLastStatus;
    Vals[4] = Run->Session != NULL ? (ULONG)Run->Session->step : 0u;
    Vals[5] = Run->ResumePs[0];
    Vals[6] = Run->ResumePs[1];
    Vals[7] = Run->ResumePs[2];
    if (!NT_SUCCESS(J813sOpenParamsKey(KEY_SET_VALUE, &Key)))
        return;
    for (ULONG i = 0; i < RTL_NUMBER_OF(Names); i++) {
        UNICODE_STRING Name;
        RtlInitUnicodeString(&Name, Names[i]);
        (VOID)ZwSetValueKey(Key, &Name, 0, REG_DWORD, &Vals[i], sizeof(ULONG));
    }
    ZwClose(Key);
}

VOID AppleDisplayDirectOwnerSuspend(VOID)
{
    PDIRECT_SESSION_RUN Run = J813sOwner;

    if (Run == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return;
    J813sLock(Run);
    if (!Run->Stopped)
        Run->Suspended = TRUE;
    J813sUnlock(Run);
}

/* Whether the DART and ASC pages may be read (an SError with the domains
 * off): ASI_DIRECT_RESUME_POWER_*. Keeps the words for the telemetry. */
static int J813sResumePower(J813S_RUN *Run)
{
    PDIRECT_SESSION_CONTEXT C = &Run->C;
    const struct asi_dcp_s2r_layout *L =
        C->S2rLayout != NULL ? C->S2rLayout : &asi_dcp_s2r_layout_t8142;

    Run->ResumePs[0] =
        READ_REGISTER_ULONG((volatile ULONG *)(C->S2rPs + L->disp_sys));
    Run->ResumePs[1] =
        READ_REGISTER_ULONG((volatile ULONG *)(C->S2rPs + L->disp_fe));
    Run->ResumePs[2] =
        READ_REGISTER_ULONG((volatile ULONG *)(C->S2rPs + L->disp_cpu));
    return asi_direct_session_resume_power(Run->Session, Run->ResumePs[0],
                                           Run->ResumePs[1], Run->ResumePs[2]);
}

/* Mailbox ISR off, ring empty, staged message dropped: nothing the old
 * firmware sent may reach the restarted session. Returns what Armed was. */
static LONG J813sIrqMuteForRestart(PDIRECT_SESSION_CONTEXT C)
{
    LONG Prev = InterlockedExchange(&J813sIrq.Armed, 0);

    KeMemoryBarrier();
    for (ULONG i = 0; i < 1000u; i++) {
        if (InterlockedCompareExchange(&J813sIrq.ProducerBusy, 0, 0) == 0)
            break;
        KeStallExecutionProcessor(5u);
    }
    (VOID)InterlockedExchange(&J813sIrq.Head, 0);
    (VOID)InterlockedExchange(&J813sIrq.Tail, 0);
    (VOID)InterlockedExchange(&J813sIrq.Redrain, 0);
    C->HasRxMsg = FALSE;
    KeMemoryBarrier();
    if (Prev == 0 && C->S2rSavedIrqArmed != 0)
        Prev = C->S2rSavedIrqArmed;
    return Prev;
}

/* Adapter D0 after D3. Warm (S0ix, S3 with the DCP kept): only lets the
 * service thread run again. Cold (S4: iBoot booted DCP again and built new
 * DART roots in its carveout): restart the session on the new roots, then
 * give the owner or the external path the panel back. Anything else stops
 * the run without touching the hardware. PASSIVE, no AppleDisplay locks
 * that the service thread takes. */
NTSTATUS AppleDisplayDirectOwnerResume(VOID)
{
    PDIRECT_SESSION_RUN Run = J813sOwner;
    PDIRECT_SESSION_CONTEXT C;
    const struct asi_dcp_board_config *Board;
    struct asi_direct_probe_result *Probe = NULL;
    struct ntasi_dart_t8110_handoff_snapshot Snap[ASI_DIRECT_STREAM_COUNT];
    PUCHAR NewMap[ASI_DIRECT_STREAM_COUNT] = {NULL, NULL, NULL};
    uint64_t *Roots[ASI_DIRECT_STREAM_COUNT];
    uint32_t Sid[ASI_DIRECT_STREAM_COUNT];
    BOOLEAN Moved = FALSE;
    BOOLEAN PanelOn = FALSE;
    BOOLEAN Deliver = FALSE;
    int State = J813S_RESUME_LIVE;
    int Status = ASI_DIRECT_SESSION_OK;
    SIZE_T Size = 0;
    unsigned i;

    if (Run == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_SUCCESS;
    C = &Run->C;
    Board = C->Board != NULL ? C->Board : &asi_dcp_board_j813;
    Sid[ASI_DIRECT_STREAM_DCP] = Board->sid_dcp;
    Sid[ASI_DIRECT_STREAM_PIODMA] = Board->sid_piodma;
    Sid[ASI_DIRECT_STREAM_SCANOUT] = Board->sid_scanout;
    /* Before the lock: the cold path needs it, and it must not fail there. */
    Probe = ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*Probe), J813S_TAG);

    J813sLock(Run);
    if (Run->Stopped || Run->Quiescing || !Run->Suspended ||
        Run->Session == NULL) {
        Run->Suspended = FALSE;
        J813sUnlock(Run);
        if (Probe != NULL)
            ExFreePoolWithTag(Probe, J813S_TAG);
        return STATUS_SUCCESS;
    }
    Run->Resumes++;

    /* 1. Power: the DART and the ASC are only readable with the domains on. */
    if (C->S2rEnabled && C->S2rPs != NULL) {
        int Power = J813sResumePower(Run);

        if (Power == ASI_DIRECT_RESUME_POWER_S2R) {
            State = J813S_RESUME_S2R_WARM;   /* we turned them off: still ours */
            goto Done;
        }
        if (Power != ASI_DIRECT_RESUME_POWER_ON) {
            State = J813S_RESUME_DOMAINS_OFF;
            goto Refuse;
        }
    }

    /* 2. The roots the DARTs use now. Read only; refused as at the start. */
    for (i = 0; i < ASI_DIRECT_STREAM_COUNT; i++) {
        const struct ntasi_dart_t8110_handoff_mmio_io *Io =
            i == ASI_DIRECT_STREAM_DCP ? &C->DcpDartIo : &C->Disp0DartIo;
        int Attach;

        RtlZeroMemory(&Snap[i], sizeof(Snap[i]));
        Attach = Board->dart_t8020
                     ? ntasi_dart_t8020_handoff_attach(&Snap[i], Io, Sid[i])
                     : ntasi_dart_t8110_handoff_attach(&Snap[i], Io, Sid[i]);
        if (Attach != NTASI_DART_T8110_HANDOFF_MMIO_OK || Snap[i].valid == 0) {
            Status = Attach;
            State = J813S_RESUME_ATTACH;
            goto Refuse;
        }
        Roots[i] = (uint64_t *)C->Roots[i];
        if (Snap[i].root_physical == Run->Gate->streams[i].root_physical)
            continue;
        Moved = TRUE;
        if (J813sInOsRam(C, Snap[i].root_physical, J813S_PAGE)) {
            State = J813S_RESUME_ROOT_REFUSED;
            goto Refuse;
        }
        NewMap[i] = J813sMap(Snap[i].root_physical, J813S_PAGE, TRUE);
        if (NewMap[i] == NULL) {
            State = J813S_RESUME_ROOT_REFUSED;
            goto Refuse;
        }
        Roots[i] = (uint64_t *)NewMap[i];
    }

    /* 3. Whose slots are they. */
    State = asi_direct_session_dart_resume_state(Run->Session, Roots);
    if (State == ASI_DIRECT_DART_RESUME_LIVE) {
        if (Moved) {
            /* Our tables under a root we never wrote: not a state we know. */
            State = J813S_RESUME_ROOT_REFUSED;
            goto Refuse;
        }
        State = J813S_RESUME_LIVE;
        goto Done;
    }
    if (State != ASI_DIRECT_DART_RESUME_COLD) {
        State = J813S_RESUME_MIXED;
        goto Refuse;
    }

    /* 4. Cold. iBoot's scanout this boot, for the owner's view (C18). */
    State = J813S_RESUME_COLD;
    Run->ResumesCold++;
    if (Probe != NULL &&
        !NT_SUCCESS(AppleDisplayDirectPlatformProbeCollect(Board, Probe)) &&
        Probe->fb_status != ASI_DIRECT_OK) {
        ExFreePoolWithTag(Probe, J813S_TAG);
        Probe = NULL;
    }
    {
        LONG Armed = J813sIrqMuteForRestart(C);

        /* The session boots with the ISR feeding the ring, as at start. */
        if (Armed != 0)
            (VOID)InterlockedExchange(&J813sIrq.Armed, Armed);
        C->S2rSavedIrqArmed = 0;
        KeMemoryBarrier();
    }
    Status = asi_direct_session_restart_cold(Run->Session, Roots);
    if (Status != ASI_DIRECT_SESSION_OK) {
        /* The session may have adopted the new roots before it failed:
         * keep every mapping, stop. */
        for (i = 0; i < ASI_DIRECT_STREAM_COUNT; i++) {
            C->ResumeRoots[i] = NewMap[i];
            NewMap[i] = NULL;
        }
        goto Refuse;
    }
    for (i = 0; i < ASI_DIRECT_STREAM_COUNT; i++) {
        struct asi_direct_gate_stream *G = &Run->Gate->streams[i];

        if (NewMap[i] != NULL) {
            MmUnmapIoSpace(C->Roots[i], J813S_PAGE);
            C->Roots[i] = NewMap[i];
            NewMap[i] = NULL;
        }
        G->tcr = Snap[i].tcr;
        G->ttbr = Snap[i].ttbr;
        G->root_physical = Snap[i].root_physical;
    }
    J813sCursorOnPanelPowerLocked(Run, FALSE);
    {
        struct asi_direct_scanout Boot;
        BOOLEAN HaveBoot = FALSE;
        int WasOn;

        if (Probe != NULL && Probe->fb_status == ASI_DIRECT_OK) {
            J813sScanout(Probe, Run->Session, &Boot);
            HaveBoot = Boot.length != 0u;
        }
        WasOn = asi_direct_owner_cold_restarted(&Run->Owner, Run->Session,
                                                HaveBoot ? &Boot : NULL);
        if (WasOn < 0)
            Status = WasOn;
        PanelOn = WasOn == 1;
    }
    if (Run->External.active) {
        int Ext = asi_direct_external_cold_restarted(&Run->External);

        if (Ext != ASI_DIRECT_SESSION_OK && Status == ASI_DIRECT_SESSION_OK)
            Status = Ext;
        Deliver = TRUE;
    }
    if (!Run->External.pending && !Run->External.cursor_pending)
        (VOID)InterlockedExchange(&Run->PendingSwap, 0);
    /* The hypervisor came back fresh: its fb shadow writes again. */
    if (InterlockedCompareExchange(&J813sHvFbPaused, 0, 0) != 0)
        J813sHvFbShadowCtl(1ULL);
    goto Done;

Refuse:
    /* MIXED, or a root we may not use: the old firmware's state is not
     * ours any more and the new one is not ours yet. No more session calls,
     * no swap on the way out. */
    Run->Disowned = TRUE;
    J813sStopLocked(Run);

Done:
    for (i = 0; i < ASI_DIRECT_STREAM_COUNT; i++) {
        if (NewMap[i] != NULL)
            MmUnmapIoSpace(NewMap[i], J813S_PAGE);
    }
    Run->ResumeLastState = State;
    Run->ResumeLastStatus = Status;
    Run->Suspended = FALSE;
    InterlockedExchange(&Run->Dirty, 1);
    Size = J813sSerialize(Run);
    J813sUnlock(Run);
    if (Probe != NULL)
        ExFreePoolWithTag(Probe, J813S_TAG);
    (VOID)J813sWriteRecords(Run, Size, TRUE);
    J813sWriteResumeTelemetry(Run);
    if (C->S2rEnabled)
        J813sWriteS2rTelemetry(Run->Session, C);
    DbgPrintEx(DPFLTR_IHVVIDEO_ID, DPFLTR_INFO_LEVEL,
               "AppleDisplay: J813 resume state=%d status=%d stopped=%u\n",
               State, Status, Run->Stopped ? 1u : 0u);
    if (Run->Disowned) {
        J813sStopTail(Run);
        return STATUS_SUCCESS;
    }
    if (Deliver)
        J813sDeliver(Run);
    if (PanelOn)
        (VOID)AppleDisplayDirectOwnerSetPanelPower(TRUE);
    (VOID)KeSetEvent(&Run->ServiceWakeEvent, IO_NO_INCREMENT, FALSE);
    return STATUS_SUCCESS;
}

/* J813 v3 backend. The retained Run is the sole mailbox/DART owner. */
BOOLEAN AppleDisplayDirectScanoutSelected(VOID)
{
    return J813sOwner != NULL;
}
BOOLEAN AppleDisplayDirectScanoutExclusive(VOID)
{
    PDIRECT_SESSION_RUN Run = J813sOwner;
    return Run != NULL && InterlockedCompareExchange(&Run->ExternalOwned, 0, 0);
}
static NTSTATUS J813sExternalStatus(int Status)
{
    if (Status == 0) return STATUS_SUCCESS;
    if (Status == ASI_DIRECT_SESSION_ERR_ARGUMENT) return STATUS_INVALID_PARAMETER;
    if (Status == ASI_DIRECT_SESSION_ERR_BUSY) return STATUS_DEVICE_BUSY;
    if (Status == ASI_DIRECT_SESSION_ERR_OCCLUDED) return STATUS_GRAPHICS_PRESENT_OCCLUDED;
    return STATUS_DEVICE_NOT_READY;
}
NTSTATUS AppleDisplayDirectScanoutCaps(struct apple_display_scanout_caps_v3 *Caps)
{
    PDIRECT_SESSION_RUN Run = J813sOwner;
    if (Run == NULL || Caps == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;
    RtlZeroMemory(Caps, sizeof(*Caps));
    J813sLock(Run);
    if (Run->Stopped || !Run->Owner.panel_on ||
        !Run->Owner.surface_attached || !Run->Owner.attach.completed ||
        Run->Owner.first_failure_kind != 0 || Run->External.closed ||
        Run->Session->crashed || Run->Session->dart_stopped) {
        J813sUnlock(Run);
        return STATUS_DEVICE_NOT_READY;
    }
    Caps->version = 3;
    Caps->width = Run->Owner.surface.width;
    Caps->height = Run->Owner.surface.height;
    Caps->stride = Run->Owner.surface.stride;
    Caps->format = APPLE_DISPLAY_FMT_BGRA8888;
    Caps->dart_page_size = J813S_PAGE;
    Caps->supports_surface_switch = 1;
    if (Run->Session != NULL &&
        (Run->Session->proto == ASI_DCP_PROTO_V27_2 ||
         Run->Session->proto == ASI_DCP_PROTO_V27_3)) {
        Caps->completion_source = AppleDisplayDirectIrqActive()
                                      ? APPLE_DISPLAY_COMPLETION_V27_D594_IRQ
                                      : APPLE_DISPLAY_COMPLETION_V27_D594_POLLED;
    } else {
        Caps->completion_source = AppleDisplayDirectIrqActive()
                                      ? APPLE_DISPLAY_COMPLETION_H17G_D590_IRQ
                                      : APPLE_DISPLAY_COMPLETION_H17G_D590_POLLED;
    }
    Caps->retirement_model = APPLE_DISPLAY_RETIREMENT_EXACT_SWAP;
    Caps->completion_max_irql = PASSIVE_LEVEL;
    Caps->max_outstanding_presents = 1;
    /* No periodic or timestamp/refresh claim from D590/D594. */
    Caps->dva_window_base =
        Run->C.Board != NULL ? Run->C.Board->arena_base : ASI_J813_ARENA_BASE;
    Caps->dva_window_size = Run->C.Board != NULL ? Run->C.Board->arena_length
                                                 : ASI_J813_ARENA_LENGTH;
    J813sUnlock(Run);
    return STATUS_SUCCESS;
}
NTSTATUS AppleDisplayDirectScanoutRegister(
    APPLE_DISPLAY_PRESENT_COMPLETION_CALLBACK Callback, PVOID Context)
{
    PDIRECT_SESSION_RUN Run = J813sOwner;
    NTSTATUS Status = STATUS_SUCCESS;
    if (Run == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;
    (VOID)KeWaitForSingleObject(&Run->CallbackLock, Executive, KernelMode,
                                FALSE, NULL);
    J813sLock(Run);
    if (Callback != NULL && (Run->Stopped || Run->Quiescing ||
        (Run->ExternalCallback != NULL &&
         (Callback != Run->ExternalCallback ||
          Context != Run->ExternalCallbackContext)))) {
        Status = STATUS_DEVICE_BUSY;
    } else {
        Run->ExternalCallback = Callback;
        Run->ExternalCallbackContext = Callback != NULL ? Context : NULL;
    }
    J813sUnlock(Run);
    (VOID)KeReleaseMutex(&Run->CallbackLock, FALSE);
    return Status;
}
/* Full containment in OS RAM, not merely an overlapping physical range. */
static BOOLEAN J813sExternalRam(PDIRECT_SESSION_CONTEXT C, uint64_t Pa)
{
    PPHYSICAL_MEMORY_RANGE R;
    if (C->Ram == NULL || Pa == 0 || (Pa & (J813S_PAGE - 1u)) != 0 ||
        Pa > MAXULONGLONG - J813S_PAGE ||
        (C->HighestPhysical != 0 && Pa + J813S_PAGE - 1u > C->HighestPhysical))
        return FALSE;
    for (R = C->Ram; R->BaseAddress.QuadPart || R->NumberOfBytes.QuadPart; R++) {
        uint64_t Base = (uint64_t)R->BaseAddress.QuadPart;
        uint64_t Size = (uint64_t)R->NumberOfBytes.QuadPart;
        if (Pa >= Base && Size >= J813S_PAGE && Pa - Base <= Size - J813S_PAGE)
            return TRUE;
    }
    return FALSE;
}
NTSTATUS AppleDisplayDirectScanoutMap(const uint64_t *Pages, uint32_t Count,
    uint32_t Width, uint32_t Height, uint32_t Stride, uint32_t Format,
    APPLE_DISPLAY_SCANOUT_HANDLE *Handle, uint64_t *Dva)
{
    PDIRECT_SESSION_RUN Run = J813sOwner;
    uint64_t *Copy, Token = 0;
    uint32_t I;
    int Core;
    NTSTATUS Status = STATUS_INVALID_PARAMETER;
    if (Run == NULL || Handle == NULL || Dva == NULL || Pages == NULL ||
        Count == 0 || Count > NTASI_DART_HANDOFF_TABLE_ENTRIES ||
        KeGetCurrentIrql() != PASSIVE_LEVEL)
        return Status;
    *Handle = NULL; *Dva = 0;
    Copy = ExAllocatePool2(POOL_FLAG_NON_PAGED, Count * sizeof(*Copy), J813S_TAG);
    if (Copy == NULL) return STATUS_INSUFFICIENT_RESOURCES;
    __try { RtlCopyMemory(Copy, Pages, Count * sizeof(*Copy)); }
    __except (EXCEPTION_EXECUTE_HANDLER) {
        ExFreePoolWithTag(Copy, J813S_TAG);
        return GetExceptionCode();
    }
    for (I = 0; I < Count; I++)
        if (!J813sExternalRam(&Run->C, Copy[I])) goto Done;
    J813sLock(Run);
    if (Run->Stopped || Run->Quiescing ||
        Run->Session->s2r_state == ASI_DIRECT_S2R_DOMAINS_OFF ||
        Run->Session->s2r_state == ASI_DIRECT_S2R_FAULTED) {
        Status = STATUS_DEVICE_NOT_READY;
    } else {
        Core = asi_direct_external_acquire(&Run->External, Run->Session,
                                         &Run->Owner);
        if (Core == 0)
            Core = asi_direct_external_map(&Run->External, Copy, Count, Width,
                Height, Stride, Format, &Token, Dva);
        InterlockedExchange(&Run->ExternalOwned, Run->External.active ? 1 : 0);
        *Handle = (APPLE_DISPLAY_SCANOUT_HANDLE)(ULONG_PTR)Token;
        Status = J813sExternalStatus(Core);
    }
    J813sUnlock(Run);
Done:
    ExFreePoolWithTag(Copy, J813S_TAG);
    return Status;
}
NTSTATUS AppleDisplayDirectScanoutPresent(APPLE_DISPLAY_SCANOUT_HANDLE Handle,
    uint32_t *SwapId)
{
    PDIRECT_SESSION_RUN Run = J813sOwner;
    NTSTATUS Status;
    BOOLEAN WakeService = FALSE;
    BOOLEAN HaveEvent = FALSE;
    if (Run == NULL || SwapId == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;
    *SwapId = 0;
    J813sLock(Run);
    if (Run->Stopped || Run->Quiescing) {
        Status = STATUS_DEVICE_NOT_READY;
    } else if (!Run->Owner.panel_on) {
        /* Child D3 deliberately keeps external mappings intact; return
         * OCCLUDED so the GPU flip worker retires cleanly without waking the
         * panel against Windows' display power policy.
         *
         * No surface at all means the caller wants the current one released.
         * The panel shows nothing, so no swap is needed once the pipe is done
         * with it, as after a cold restart: QuerySurfaceRetired then says so.
         * In every other case the surface stays current, as before. */
        if (Handle == NULL)
            (VOID)asi_direct_external_release_dark(&Run->External,
                                                 &Run->Owner);
        Status = STATUS_GRAPHICS_PRESENT_OCCLUDED;
    } else {
        uint32_t FrameDoneBefore =
            Run->Session != NULL ? Run->Session->frame_done_count : 0u;
        (VOID)InterlockedExchange(&Run->InRpcWait, 1);
        if (Run->External.cursor_pending) {
            (VOID)asi_direct_external_settle_cursor(&Run->External);
            if (!Run->External.cursor_pending && Run->Cursor.PendingValid)
                J813sCursorOnSwapCompleteLocked(Run);
        }
        /* Piggyback latest hardware cursor state onto this primary flip
         * (zero extra DCP RPCs when DWM is actively flipping). */
        if (!Run->External.pending && !Run->External.cursor_pending)
            J813sCursorPrepareForSwapLocked(Run, TRUE);
        Status = J813sExternalStatus(asi_direct_external_present(&Run->External,
            (uint64_t)(ULONG_PTR)Handle, Run->Owner.saved_nits, SwapId));
        (VOID)InterlockedExchange(&Run->InRpcWait, 0);
        if (Run->Session != NULL &&
            Run->Session->frame_done_count != FrameDoneBefore) {
            uint64_t DoneNow = J813sNowUs(NULL);
            Run->LastVBlankUs = DoneNow;
            if (NT_SUCCESS(Status) && !Run->External.pending &&
                Run->External.event_ready)
                (VOID)InterlockedExchange64(&Run->LastPrimaryD590Us,
                                            (LONGLONG)DoneNow);
        }
        if (!Run->External.pending && Run->Cursor.PendingValid) {
            if (NT_SUCCESS(Status))
                J813sCursorOnSwapCompleteLocked(Run);
            else
                J813sCursorOnSwapFailedLocked(Run, 0u);
        }
        if (NT_SUCCESS(Status) && InterlockedCompareExchange(&J813sHvFbPaused, 1, 0) == 0)
            J813sHvFbShadowCtl(1ULL);
    }
    if (Run->External.pending || Run->External.cursor_pending) {
        (VOID)InterlockedExchange(&Run->PendingSwap, 1);
        WakeService = TRUE;
    } else if (J813sIrqRingDepth() != 0u) {
        WakeService = TRUE;
    }
    HaveEvent = Run->External.event_ready != 0;
    (VOID)InterlockedExchange(&Run->ExternalOwned, Run->External.active ? 1 : 0);
    J813sUnlock(Run);
    if (WakeService)
        (VOID)KeSetEvent(&Run->ServiceWakeEvent, IO_NO_INCREMENT, FALSE);
    if (HaveEvent)
        J813sDeliver(Run);
    return Status;
}
NTSTATUS AppleDisplayDirectScanoutRetired(APPLE_DISPLAY_SCANOUT_HANDLE Handle,
    uint32_t *Retired)
{
    PDIRECT_SESSION_RUN Run = J813sOwner;
    NTSTATUS Status;
    if (Run == NULL || Retired == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;
    *Retired = 0;
    J813sLock(Run);
    Status = Run->Stopped ? STATUS_DEVICE_NOT_READY :
        J813sExternalStatus(asi_direct_external_retired(&Run->External,
            (uint64_t)(ULONG_PTR)Handle, Retired));
    J813sUnlock(Run);
    return Status;
}
NTSTATUS AppleDisplayDirectScanoutUnmap(APPLE_DISPLAY_SCANOUT_HANDLE Handle)
{
    PDIRECT_SESSION_RUN Run = J813sOwner;
    NTSTATUS Status;
    if (Run == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;
    J813sLock(Run);
    Status = (Run->Stopped ||
              Run->Session->s2r_state == ASI_DIRECT_S2R_FAULTED) ?
             STATUS_DEVICE_NOT_READY :
        J813sExternalStatus(asi_direct_external_unmap(&Run->External,
            (uint64_t)(ULONG_PTR)Handle));
    InterlockedExchange(&Run->ExternalOwned, Run->External.active ? 1 : 0);
    J813sUnlock(Run);
    return Status;
}

uint32_t AppleDisplayDirectOwnerRefreshHz(VOID)
{
    PDIRECT_SESSION_RUN Run = J813sOwner;
    if (Run == NULL || Run->Stopped || Run->Session == NULL)
        return 60u;
    return Run->Session->active_refresh_hz == 120u ? 120u : 60u;
}

uint32_t AppleDisplayDirectOwnerTimingFps16_16(VOID)
{
    PDIRECT_SESSION_RUN Run = J813sOwner;
    if (Run == NULL || Run->Stopped || Run->Session == NULL)
        return 0u;
    return Run->Session->client.active_timing_fps_16_16;
}

BOOLEAN AppleDisplayDirectOwnerHdrCapable(VOID)
{
    PDIRECT_SESSION_RUN Run = J813sOwner;
    return Run != NULL && !Run->Stopped && Run->C.Board != NULL &&
           Run->C.Board->panel_peak_nits > Run->C.Board->panel_max_nits;
}

NTSTATUS AppleDisplayDirectScanoutSetColor(APPLE_DISPLAY_SCANOUT_HANDLE Handle,
    uint8_t Colorspace, uint8_t XferFunc, uint32_t EdrHeadroomX1000)
{
    PDIRECT_SESSION_RUN Run = J813sOwner;
    NTSTATUS Status;
    if (Run == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;
    J813sLock(Run);
    Status = Run->Stopped ? STATUS_DEVICE_NOT_READY :
        J813sExternalStatus(asi_direct_external_set_surface_color(
            &Run->External, (uint64_t)(ULONG_PTR)Handle,
            Colorspace, XferFunc, EdrHeadroomX1000));
    J813sUnlock(Run);
    return Status;
}

VOID AppleDisplayDirectOwnerSetActiveSourceMode(
    uint32_t Width, uint32_t Height, uint8_t ScalingMode)
{
    PDIRECT_SESSION_RUN Run = J813sOwner;
    KIRQL OldIrql;
    BOOLEAN Wake = FALSE;

    if (Run == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return;
    J813sLock(Run);
    if (!Run->Stopped) {
        Run->ActiveSourceWidth = Width;
        Run->ActiveSourceHeight = Height;
        Run->ActiveScaling = ScalingMode;
        if (Run->Session != NULL)
            asi_direct_session_set_scaling(Run->Session, ScalingMode);
        if (Run->Cursor.Ready && Run->Cursor.HwVisible) {
            KeAcquireSpinLock(&Run->Cursor.Lock, &OldIrql);
            Run->Cursor.DesiredGen++;
            KeReleaseSpinLock(&Run->Cursor.Lock, OldIrql);
            Wake = TRUE;
        }
    }
    J813sUnlock(Run);
    if (Wake)
        (VOID)KeSetEvent(&Run->ServiceWakeEvent, IO_NO_INCREMENT, FALSE);
}

NTSTATUS AppleDisplayDirectScanoutReconfigure(APPLE_DISPLAY_SCANOUT_HANDLE Handle,
    uint32_t Width, uint32_t Height, uint32_t Stride)
{
    PDIRECT_SESSION_RUN Run = J813sOwner;
    NTSTATUS Status;
    if (Run == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;
    J813sLock(Run);
    Status = Run->Stopped ? STATUS_DEVICE_NOT_READY :
        J813sExternalStatus(asi_direct_external_reconfigure(
            &Run->External, (uint64_t)(ULONG_PTR)Handle,
            Width, Height, Stride));
    J813sUnlock(Run);
    return Status;
}
