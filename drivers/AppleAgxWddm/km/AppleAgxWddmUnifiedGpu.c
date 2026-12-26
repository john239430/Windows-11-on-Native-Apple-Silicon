/* SPDX-License-Identifier: MIT */
/*
 * J813 G17 boot probe: Windows platform for core/agxw_agx3_boot.c.
 *
 * Selected only by AgxwStartMode = 'G17B' with the J813 diagnostic profile.
 * Runs once per boot inside DxgkDdiStartDevice at PASSIVE_LEVEL:
 *
 *   1. admit exactly nine translated memory resources from the device's
 *      _CRS (three fixed register windows, six bootloader-reserved regions;
 *      no interrupt),
 *   2. map them (registers uncached, UAT control regions cacheable, the two
 *      firmware DATA regions never mapped),
 *   3. run the polled startup,
 *   4. persist the trace and the admitted resources to the driver key,
 *   5. fail the start on purpose. No adapter is published.
 *
 * Every allocation and mapping made here is deliberately leaked: after the
 * first CPU start the firmware may DMA into any of it, and a stop request is
 * not proof that it has stopped. Nothing registered here calls back into the
 * driver later (no ISR, DPC, timer or work item), so the image may unload.
 */
#include "AppleAgxWddm.h"
#include <ntstrsafe.h>
#include "agxw_agx3_boot.h"
#include "agxw_g15_boot.h"
#include "agxw_g14_v27_2_boot.h"
#include "agxw_g16x_boot.h"
#include "agxw_g18_boot.h"
#include "agxw_agx3_bundle.h"
#include "agxw_agx3_job.h"
#include "agxw_agx3_pmc.h"
#include "AppleAgxWddmJ715.h"
#if APPLE_DISPLAY_DIRECT_SESSION
#include "AppleDisplayDirectSessionPlatform.h"
#endif

#define AGXW_G17_TAG 'B71G'
#define AGXW_G17_RESOURCES 9u
#define AGXW_G17_ALIGN 0x4000u
/* Kernel mapper plus the job's user-VM mapper, both through the same ops. */
#define AGXW_G17_TABLES (2u * AGXW_KERNEL_UAT_MAX_TABLES + 16u)
#define AGXW_G17_BUNDLE_MAX (8u << 20)
#define AGXW_ARM64_TLBI_VMALLE1OS ARM64_SYSINSTR(1, 0, 8, 1, 0)
/* Boot 183 verified native OS-form ASID invalidation (Xt = (asid & 0xffff) << 48). */
#define AGXW_ARM64_TLBI_ASIDE1OS ARM64_SYSINSTR(1, 0, 8, 1, 2)
#define AGXW_ARM64_CNTVCT_EL0 ARM64_SYSREG(3, 3, 14, 0, 2)
/* Trapped by Aura on T8142 and answered with the live host counter: the
 * physical count native Linux reads as CNTVCT, without the guest's stolen
 * time (CNTVOFF_EL2). */
#define AGXW_ARM64_CNTPCT_EL0 ARM64_SYSREG(3, 3, 14, 0, 1)
/* Probe outcome as seen by PnP; the registry trace is the real evidence. */
#define AGXW_G17_STATUS_RUNNING STATUS_NOT_SUPPORTED
#define AGXW_G17_STATUS_FAILED STATUS_DEVICE_HARDWARE_ERROR

struct agxw_g17_table_ref
{
    uint64_t physical;
    PUCHAR cpu;
};

struct agxw_g17_resource_record
{
    uint32_t magic; /* 'G17R' */
    uint32_t count;
    int32_t admission_status;
    uint32_t reserved;
    uint64_t base[AGXW_G17_RESOURCES];
    uint64_t size[AGXW_G17_RESOURCES];
};

/* Job memory pool (FAILURE-MODEL.md A7): the prewarm work item fills it, job
 * allocations take from it. Nothing in it is ever freed. */
struct agxw_g17_prewarm
{
    KSPIN_LOCK lock;
    struct agxw_g17_job_pool pool; /* lock; pool.count is fixed once ready */
    PIO_WORKITEM work;
    PAGXW_ADAPTER adapter; /* journal only; RemoveDevice quiesces before freeing it */
    volatile LONG ready;   /* lock and pool initialized */
    volatile LONG busy;    /* the work item is queued or running */
    volatile LONG again;   /* another pass asked for */
    volatile LONG stop;    /* RemoveDevice: no new pass; the current one ends */
    volatile LONG status;  /* last finished pass; STATUS_PENDING before the first */
    volatile LONG passes;
    volatile LONG live;    /* job allocations made live */
    volatile LONG64 live_us;
};

/* Every block the firmware may hold, so that a start after a power loss, when
 * it holds none of them, uses them again instead of asking Windows for as much
 * contiguous memory once more. A block the table has no room for is only never
 * used again. */
#define AGXW_G17_HELD_BLOCKS 1024u
#define AGXW_G17_HELD_FREE 0u     /* from a session that lost its power */
#define AGXW_G17_HELD_FIRMWARE 1u /* this session's */
#define AGXW_G17_HELD_POOL 2u     /* prewarmed, not handed to a job yet */
struct agxw_g17_held_block
{
    PUCHAR cpu;
    uint64_t physical;
    SIZE_T bytes;
    uint8_t write_combined;
    uint8_t state;
};
struct agxw_g17_held
{
    KSPIN_LOCK lock; /* the prewarm allocates without DeviceLock */
    ULONG count;
    struct agxw_g17_held_block block[AGXW_G17_HELD_BLOCKS];
};

struct agxw_g17_platform
{
    PAGXW_ADAPTER adapter;
    PUCHAR windows[AGXW_G18_WINDOWS];
    SIZE_T window_lengths[AGXW_G18_WINDOWS];
    uint64_t g18_extra_base[5];
    uint64_t g18_extra_size[5];
    /* The GPU off confirmed (AgxwG17SessionGpuOffLocked): no register window
     * is touched again, whatever calls the accessors. */
    volatile LONG dead;
    struct agxw_g17_resource_record resources;
    struct agxw_g17_table_ref tables[AGXW_G17_TABLES];
    ULONG table_count;
    struct agxw_g17_held held;
    struct agxw_g17_boot_config config;
    /* First render job (optional, armed separately). */
    PUCHAR gfx_data_view;
    /* T8142 PMC voter interface (integration/agx-wddm-g17-pmc), job probe only. */
    PUCHAR pmc_windows[2];
    ULONG pmc_floor;    /* 0 capture only (default), 1 CLPC-style DCS/fabric floor for the jobs */
    ULONG trace_flags;  /* firmware trace classes for an armed job (default recovery 0x200) */
    struct agxw_g17_pmc pmc;
    uint8_t *bundle_data;
    SIZE_T bundle_size;
    struct agxw_g17_bundle bundle;
    struct agxw_g17_job_expect expect;
    BOOLEAN job_armed;
    ULONG job_clock;    /* 1 = physical counter for the boot timestamp (default) */
    ULONG job_delay_ms; /* serviced pause between RUNNING and the job (default 2000) */
    ULONG job_repeat;   /* extra generations after a completed first one (0..63) */
    ULONG job_gpc_perf; /* 1 = copy the sampled GPC perf-state bits at each draw (default) */
    ULONG perf_policy;  /* AGXW_G17_PERF_NATIVE (default) or AGXW_G17_PERF_NO_BOOST */
    ULONG job_repeat_delay_ms; /* serviced pause between generations (0..10000) */
    ULONG job_split_us; /* items 64-70: 0 = paired records (default), else split TA/fragment */
    WCHAR output_path[260];
    struct agxw_g17_job *job;
    struct agxw_g17_stopped_regs stopped;
    /* AGXW_START_MODE_G17_RENDER: the WDDM glue's state
     * (AppleAgxWddmUnifiedRender.c) and the job options it uses. */
    PVOID render;
    ULONG render_split_us;
    ULONG render_split_promote_us;
    ULONG render_gpc_perf;
    ULONG render_pb_blocks;
    ULONG render_pipeline_depth;
    ULONG render_doorbell_low;
    struct agxw_g17_prewarm prewarm;
    struct agxw_g17_boot boot;
};

/* Fixed register windows, in _CRS order (public t8142-j813-gpu.dtsi). */
static const uint64_t AgxwG17WindowBase[AGXW_G17_WINDOWS] = {
    AGXW_G17_SGX_BASE, AGXW_G17_GFX_WRAPPER_BASE, AGXW_G17_GFX1_WRAPPER_BASE};
static const uint64_t AgxwG17WindowSize[AGXW_G17_WINDOWS] = {
    AGXW_G17_SGX_SIZE, AGXW_G17_WRAPPER_SIZE, AGXW_G17_WRAPPER_SIZE};
static const uint64_t AgxwG15cWindowBase[2] = {
    AGXW_G15C_SGX_BASE, AGXW_G15C_ASC_BASE};
static const uint64_t AgxwG15cWindowSize[2] = {
    AGXW_G15C_SGX_SIZE, AGXW_G15C_ASC_SIZE};
static const uint64_t AgxwG15sWindowBase[2] = {
    AGXW_G15S_SGX_BASE, AGXW_G15S_ASC_BASE};
static const uint64_t AgxwG15sWindowSize[2] = {
    AGXW_G15S_SGX_SIZE, AGXW_G15S_ASC_SIZE};
static const uint64_t AgxwG14V27WindowBase[3] = {
    G14V27_SGX_BASE, G14V27_ASC_BASE, G14V27_PMGR_BASE};
static const uint64_t AgxwG14V27WindowSize[3] = {
    G14V27_SGX_SIZE, G14V27_ASC_SIZE, G14V27_PMGR_SIZE};
static const uint64_t AgxwG18WindowBase[AGXW_G18_WINDOWS] = {
    AGXW_G18_SGX_BASE,       AGXW_G18_GFX_WRAPPER_BASE, AGXW_G18_GFX1_WRAPPER_BASE,
    AGXW_G18_MBOX_GFX_BASE,  AGXW_G18_MBOX_GFX1_BASE,   AGXW_G18_PSD_SGX_BASE,
    AGXW_G18_PSD_GFX_BASE,   AGXW_G18_PSD_GFX1_BASE};
static const uint64_t AgxwG18WindowSize[AGXW_G18_WINDOWS] = {
    AGXW_G18_SGX_SIZE,     AGXW_G18_WRAPPER_SIZE, AGXW_G18_WRAPPER_SIZE,
    AGXW_G18_MBOX_SIZE,    AGXW_G18_MBOX_SIZE,    AGXW_G18_PSD_SIZE,
    AGXW_G18_PSD_SIZE,     AGXW_G18_PSD_SIZE};
static uint64_t g_AgxwG17PaLimit = (UINT64_C(1) << 42) - 1u;

/* ---- Memory ------------------------------------------------------------------ */

/* Physically contiguous, 16 KiB aligned, zeroed, never freed. */
static PUCHAR AgxwG17AllocateContiguous(SIZE_T Size, BOOLEAN WriteCombined,
                                        uint64_t *Physical)
{
    PHYSICAL_ADDRESS low, high, boundary;
    PUCHAR base;
    uint64_t pa, aligned;

    *Physical = 0;
    low.QuadPart = 0;
    high.QuadPart = (LONGLONG)g_AgxwG17PaLimit;
    boundary.QuadPart = 0;
    base = (PUCHAR)MmAllocateContiguousNodeMemory(
        Size + AGXW_G17_ALIGN, low, high, boundary,
        PAGE_READWRITE | (WriteCombined ? PAGE_WRITECOMBINE : 0u), MM_ANY_NODE_OK);
    if (base == NULL)
        return NULL;
    pa = (uint64_t)MmGetPhysicalAddress(base).QuadPart;
    aligned = (pa + AGXW_G17_ALIGN - 1u) & ~(uint64_t)(AGXW_G17_ALIGN - 1u);
    base += (SIZE_T)(aligned - pa);
    RtlZeroMemory(base, Size);
    if (!WriteCombined)
        AgxwCleanDcachePoc(base, Size);
    KeMemoryBarrier();
    *Physical = aligned;
    return base;
}

/* As above, and entered in the held blocks as `State`; a free block of the
 * same size and cache attribute first, zeroed like a new one. */
static PUCHAR AgxwG17AllocateHeld(struct agxw_g17_platform *P, SIZE_T Size,
                                  BOOLEAN WriteCombined, uint8_t State, uint64_t *Physical)
{
    struct agxw_g17_held *h = &P->held;
    PUCHAR cpu = NULL;
    KIRQL irql;

    KeAcquireSpinLock(&h->lock, &irql);
    for (ULONG i = 0; i < h->count; i++)
    {
        struct agxw_g17_held_block *b = &h->block[i];
        if (b->state != AGXW_G17_HELD_FREE || b->bytes != Size ||
            (b->write_combined != 0u) != (WriteCombined != FALSE))
            continue;
        b->state = State;
        cpu = b->cpu;
        *Physical = b->physical;
        break;
    }
    KeReleaseSpinLock(&h->lock, irql);
    if (cpu != NULL)
    {
        RtlZeroMemory(cpu, Size);
        if (!WriteCombined)
            AgxwCleanDcachePoc(cpu, Size);
        KeMemoryBarrier();
        return cpu;
    }
    cpu = AgxwG17AllocateContiguous(Size, WriteCombined, Physical);
    if (cpu == NULL)
        return NULL;
    KeAcquireSpinLock(&h->lock, &irql);
    if (h->count < AGXW_G17_HELD_BLOCKS)
    {
        struct agxw_g17_held_block *b = &h->block[h->count++];
        b->cpu = cpu;
        b->physical = *Physical;
        b->bytes = Size;
        b->write_combined = WriteCombined != FALSE;
        b->state = State;
    }
    KeReleaseSpinLock(&h->lock, irql);
    return cpu;
}

/* A pooled block a job took: the firmware's from now on. */
static VOID AgxwG17HeldTaken(struct agxw_g17_platform *P, uint64_t Physical)
{
    struct agxw_g17_held *h = &P->held;
    KIRQL irql;

    KeAcquireSpinLock(&h->lock, &irql);
    for (ULONG i = 0; i < h->count; i++)
        if (h->block[i].physical == Physical)
        {
            h->block[i].state = AGXW_G17_HELD_FIRMWARE;
            break;
        }
    KeReleaseSpinLock(&h->lock, irql);
}

/* Only once the firmware that held them has lost its power. */
static VOID AgxwG17HeldRelease(struct agxw_g17_platform *P)
{
    struct agxw_g17_held *h = &P->held;
    KIRQL irql;

    KeAcquireSpinLock(&h->lock, &irql);
    for (ULONG i = 0; i < h->count; i++)
        if (h->block[i].state == AGXW_G17_HELD_FIRMWARE)
            h->block[i].state = AGXW_G17_HELD_FREE;
    KeReleaseSpinLock(&h->lock, irql);
}

/* ---- Register windows ------------------------------------------------------------ */

static PUCHAR AgxwG17Reg(struct agxw_g17_platform *P, uint32_t Window, uint32_t Offset,
                         SIZE_T Width)
{
    if (InterlockedCompareExchange(&P->dead, 0, 0) != 0 ||
        Window >= AGXW_G18_WINDOWS || P->windows[Window] == NULL ||
        (SIZE_T)Offset > P->window_lengths[Window] ||
        Width > P->window_lengths[Window] - (SIZE_T)Offset)
        return NULL;
    return P->windows[Window] + Offset;
}

static uint32_t AgxwG17Read32(void *Context, uint32_t Window, uint32_t Offset)
{
    PUCHAR reg = AgxwG17Reg((struct agxw_g17_platform *)Context, Window, Offset, 4);
    return reg ? READ_REGISTER_ULONG((volatile ULONG *)reg) : 0xffffffffu;
}

static void AgxwG17Write32(void *Context, uint32_t Window, uint32_t Offset, uint32_t Value)
{
    PUCHAR reg = AgxwG17Reg((struct agxw_g17_platform *)Context, Window, Offset, 4);
    if (reg)
        WRITE_REGISTER_ULONG((volatile ULONG *)reg, Value);
}

static uint64_t AgxwG17Read64(void *Context, uint32_t Window, uint32_t Offset)
{
    PUCHAR reg = AgxwG17Reg((struct agxw_g17_platform *)Context, Window, Offset, 8);
    return reg ? READ_REGISTER_ULONG64((volatile ULONG64 *)reg) : UINT64_MAX;
}

static void AgxwG17Write64(void *Context, uint32_t Window, uint32_t Offset, uint64_t Value)
{
    PUCHAR reg = AgxwG17Reg((struct agxw_g17_platform *)Context, Window, Offset, 8);
    if (reg)
        WRITE_REGISTER_ULONG64((volatile ULONG64 *)reg, Value);
}

static VOID AgxwG17RawRead128(PUCHAR Reg, uint64_t *Lo, uint64_t *Hi)
{
    uint64_t lo = 0, hi = 0;
#if defined(_M_ARM64)
    __asm__ __volatile__("ldp %0, %1, [%2]"
                         : "=&r"(lo), "=&r"(hi)
                         : "r"(Reg)
                         : "memory");
#else
    lo = READ_REGISTER_ULONG64((volatile ULONG64 *)Reg);
    hi = READ_REGISTER_ULONG64((volatile ULONG64 *)(Reg + 8u));
#endif
    *Lo = lo;
    *Hi = hi;
}

static VOID AgxwG17RawWrite128(PUCHAR Reg, uint64_t Lo, uint64_t Hi)
{
#if defined(_M_ARM64)
    __asm__ __volatile__("stp %0, %1, [%2]"
                         :
                         : "r"(Lo), "r"(Hi), "r"(Reg)
                         : "memory");
#else
    WRITE_REGISTER_ULONG64((volatile ULONG64 *)Reg, Lo);
    WRITE_REGISTER_ULONG64((volatile ULONG64 *)(Reg + 8u), Hi);
#endif
}

static void AgxwG17Read128(void *Context, uint32_t Window, uint32_t Offset,
                           uint64_t *Lo, uint64_t *Hi)
{
    PUCHAR reg = AgxwG17Reg((struct agxw_g17_platform *)Context, Window, Offset, 16);
    if (reg != NULL && Lo != NULL && Hi != NULL) {
        AgxwG17RawRead128(reg, Lo, Hi);
    } else {
        if (Lo != NULL) *Lo = UINT64_MAX;
        if (Hi != NULL) *Hi = UINT64_MAX;
    }
}

static void AgxwG17Write128(void *Context, uint32_t Window, uint32_t Offset,
                            uint64_t Lo, uint64_t Hi)
{
    PUCHAR reg = AgxwG17Reg((struct agxw_g17_platform *)Context, Window, Offset, 16);
    if (reg != NULL)
        AgxwG17RawWrite128(reg, Lo, Hi);
}

static __forceinline BOOLEAN AgxwIsG18gAdapter(const AGXW_ADAPTER *Adapter)
{
    return Adapter != NULL && Adapter->HardwareProfile != NULL &&
           Adapter->HardwareProfile->id == AGXW_PROFILE_J804;
}

/* ---- 0.45.0.0 Pillar 1: G17 hardware GPU completion IRQ & SPSC rings -------------- */

#define AGXW_G17_IRQ_RING_SLOTS 256u
#define AGXW_G17_IRQ_RING_MASK (AGXW_G17_IRQ_RING_SLOTS - 1u)
#define AGXW_G17_IRQ_DRAIN_LIMIT 64u
/* Secondary GFX1 mailbox emits high-rate periodic perf/telemetry notifications
 * on app endpoints (>= 0x20) that never carry GPU completion stamps. Coalesce
 * GFX1-only DPC wakes until the ring reaches this depth (leaving 224 slots of
 * headroom) while always waking immediately for GFX (role 0) completions or
 * any RTKit system/crash endpoint (< 0x20). */
#define AGXW_G17_GFX1_WAKE_WATERMARK 32u
#define AGXW_G17_I2A_CONTROL 0x8114u
#define AGXW_G17_I2A_EMPTY (1u << 17)
#define AGXW_G17_I2A_RECV0 0x8830u
#define AGXW_G17_I2A_RECV1 0x8838u

typedef struct _AGXW_G17_IRQ_ENTRY
{
    uint64_t Low;
    uint64_t High;
} AGXW_G17_IRQ_ENTRY;

typedef struct _AGXW_G17_IRQ_RING
{
    volatile LONG Head;
    volatile LONG Tail;
    volatile LONG ProducerBusy;
    volatile LONG Redrain;
    AGXW_G17_IRQ_ENTRY Entries[AGXW_G17_IRQ_RING_SLOTS];
} AGXW_G17_IRQ_RING;

typedef struct _AGXW_G17_SYNC_RX_CTX
{
    PAGXW_ADAPTER Adapter;
    uint32_t Role;
    uint64_t Low;
    uint64_t High;
} AGXW_G17_SYNC_RX_CTX;

static BOOLEAN AgxwG17IrqRingPop(PAGXW_ADAPTER Adapter, uint32_t Role,
                                 uint64_t *Low, uint64_t *High)
{
    AGXW_G17_IRQ_RING *rings;
    AGXW_G17_IRQ_RING *ring;
    ULONG head, tail;

    if (Adapter == NULL || Role >= AGXW_G17_ROLES || Adapter->G17IrqRings == NULL)
        return FALSE;
    rings = (AGXW_G17_IRQ_RING *)Adapter->G17IrqRings;
    ring = &rings[Role];
    head = (ULONG)InterlockedCompareExchange(&ring->Head, 0, 0);
    tail = (ULONG)InterlockedCompareExchange(&ring->Tail, 0, 0);
    if (head == tail)
        return FALSE;
    __dsb(_ARM64_BARRIER_SY);
    *Low = ring->Entries[head & AGXW_G17_IRQ_RING_MASK].Low;
    *High = ring->Entries[head & AGXW_G17_IRQ_RING_MASK].High;
    __dsb(_ARM64_BARRIER_SY);
    (VOID)InterlockedExchange(&ring->Head, (LONG)((head + 1u) & AGXW_G17_IRQ_RING_MASK));
    return TRUE;
}

static ULONG AgxwG17IrqRingDepth(const AGXW_G17_IRQ_RING *Ring)
{
    ULONG head = (ULONG)InterlockedCompareExchange((volatile LONG *)&Ring->Head, 0, 0);
    ULONG tail = (ULONG)InterlockedCompareExchange((volatile LONG *)&Ring->Tail, 0, 0);
    return (tail - head) & AGXW_G17_IRQ_RING_MASK;
}

static BOOLEAN AgxwG17IrqDrainRoleDirql(PAGXW_ADAPTER Adapter, uint32_t Role, LONG Armed,
                                       BOOLEAN *WakeDpcOut)
{
    AGXW_G17_IRQ_RING *rings;
    AGXW_G17_IRQ_RING *ring;
    PUCHAR base;
    ULONG count = 0u;
    BOOLEAN claimed = FALSE;
    BOOLEAN wake = FALSE;
    BOOLEAN in_boot;

    if (Adapter == NULL || Role >= AGXW_G17_ROLES)
        return FALSE;
    base = Adapter->G17IrqWindows[Role];
    rings = (AGXW_G17_IRQ_RING *)Adapter->G17IrqRings;
    if (base == NULL || rings == NULL)
        return FALSE;
    ring = &rings[Role];
    in_boot = InterlockedCompareExchange(&Adapter->G17IrqInBoot, 0, 0) != 0;
    /* Non-blocking per-role exclusion: never spin at DIRQL (deadlock-free
     * even if two line interrupts preempt each other on the same CPU). */
    if (InterlockedCompareExchange(&ring->ProducerBusy, 1, 0) != 0)
    {
        (VOID)InterlockedExchange(&ring->Redrain, 1);
        return FALSE;
    }
    for (;;)
    {
        BOOLEAN is_g18g = AgxwIsG18gAdapter(Adapter);
        while (count < AGXW_G17_IRQ_DRAIN_LIMIT &&
               (is_g18g
                    ? ((READ_REGISTER_ULONG((volatile ULONG *)(base + 0x20u)) & 0xfu) != 0u)
                    : ((READ_REGISTER_ULONG((volatile ULONG *)(base + AGXW_G17_I2A_CONTROL)) &
                        AGXW_G17_I2A_EMPTY) == 0u)))
        {
            uint64_t low = 0, high = 0;
            uint8_t ep;
            if (is_g18g) {
                AgxwG17RawRead128(base, &low, &high);
            } else {
                low = READ_REGISTER_ULONG64((volatile ULONG64 *)(base + AGXW_G17_I2A_RECV0));
                high = READ_REGISTER_ULONG64((volatile ULONG64 *)(base + AGXW_G17_I2A_RECV1));
            }
            ep = (uint8_t)(high & 0xffu);
            claimed = TRUE;
            count++;
            if (Armed == 2)
            {
                (VOID)InterlockedIncrement(&Adapter->G17IrqSilenceDiscards);
                continue;
            }
            /* Wave 3: runtime GFX1 app-endpoint (>= 0x20) ticks are periodic
             * notifications discarded by handle(); pop and count them at DIRQL
             * without pushing to G17IrqRings[1], issuing dsb sy, or triggering
             * watermark DPC wakes. On G18G, keep up to 32 buffered GFX1 reports
             * so stats-ring telemetry updates remain fresh without waking DPC. */
            if (!in_boot && Role == AGXW_G17_ROLE_GFX1 && ep >= 0x20u)
            {
                if (!is_g18g || AgxwG17IrqRingDepth(ring) >= 32u)
                    continue;
            }
            /* J516c (T6031 G15C single-ASC): runtime EP 0x20 ring-service wakes
             * (0x0042...) arrive on Role 0 for periodic statistics/log records as
             * well as completions. Always wake the completion DPC immediately,
             * and coalesce duplicate ring-service wakes once the ring already has
             * pending wakes so periodic statistics never overflow G17IrqRings[0]. */
            if (!in_boot && AgxwIsSingleAscUnifiedOwner(Adapter) &&
                Role == AGXW_G17_ROLE_GFX && ep == 0x20u &&
                low == UINT64_C(0x0042000000000000))
            {
                wake = TRUE;
                if (AgxwG17IrqRingDepth(ring) >= 16u)
                    continue;
            }
            if (Role == AGXW_G17_ROLE_GFX || ep < 0x20u)
                wake = TRUE;
            {
                ULONG tail = (ULONG)InterlockedCompareExchange(&ring->Tail, 0, 0);
                ULONG head = (ULONG)InterlockedCompareExchange(&ring->Head, 0, 0);
                ULONG next = (tail + 1u) & AGXW_G17_IRQ_RING_MASK;
                if (next == (head & AGXW_G17_IRQ_RING_MASK))
                {
                    /* Pop-and-discard on overflow: never leave level-high FIFO screaming. */
                    (VOID)InterlockedIncrement(&Adapter->G17IrqOverflow);
                    wake = TRUE;
                }
                else
                {
                    ring->Entries[tail & AGXW_G17_IRQ_RING_MASK].Low = low;
                    ring->Entries[tail & AGXW_G17_IRQ_RING_MASK].High = high;
                    /* Stamp G17LastIrqQpc BEFORE advancing ring->Tail so any
                     * consumer that pops this entry sees the stamp and clears
                     * it if drained within an already-running service pass. */
                    if (!in_boot && Role == AGXW_G17_ROLE_GFX)
                        (VOID)InterlockedCompareExchange64(
                            &Adapter->G17LastIrqQpc, AgxwQpcAnyIrql(), 0);
                    __dsb(_ARM64_BARRIER_SY);
                    (VOID)InterlockedExchange(&ring->Tail, (LONG)next);
                }
            }
        }
        (VOID)InterlockedExchange(&ring->ProducerBusy, 0);
        __dsb(_ARM64_BARRIER_SY);
        if (count >= AGXW_G17_IRQ_DRAIN_LIMIT ||
            InterlockedExchange(&ring->Redrain, 0) == 0)
            break;
        if (InterlockedCompareExchange(&ring->ProducerBusy, 1, 0) != 0)
            break;
    }
    if (count != 0u)
    {
        (VOID)InterlockedExchangeAdd(&Adapter->IsrMailboxMessages, (LONG)count);
        (VOID)InterlockedExchangeAdd(&Adapter->G17IrqMessages[Role], (LONG)count);
    }
    if (claimed && !wake && Role == AGXW_G17_ROLE_GFX1 &&
        AgxwG17IrqRingDepth(ring) >= AGXW_G17_GFX1_WAKE_WATERMARK)
    {
        wake = TRUE;
    }
    if (WakeDpcOut != NULL && wake)
        *WakeDpcOut = TRUE;
    return claimed;
}

static volatile LONG g_AgxwG17DiagIsrState = 0;
static volatile LONG g_AgxwG17DiagIsrDepth = 0;
static volatile LONG g_AgxwG17DiagIsrEnters = 0;
static volatile LONG g_AgxwG17DiagIsrExits = 0;
static volatile LONG g_AgxwG17DiagSyncState = 0;

_Use_decl_annotations_
VOID AgxwG17DiagGet(ULONG *IsrState, ULONG *IsrEnters, ULONG *IsrExits, ULONG *SyncState)
{
    if (IsrState != NULL)
        *IsrState = (ULONG)InterlockedCompareExchange(&g_AgxwG17DiagIsrState, 0, 0);
    if (IsrEnters != NULL)
        *IsrEnters = (ULONG)InterlockedCompareExchange(&g_AgxwG17DiagIsrEnters, 0, 0);
    if (IsrExits != NULL)
        *IsrExits = (ULONG)InterlockedCompareExchange(&g_AgxwG17DiagIsrExits, 0, 0);
    if (SyncState != NULL)
        *SyncState = (ULONG)InterlockedCompareExchange(&g_AgxwG17DiagSyncState, 0, 0);
}

_Use_decl_annotations_
VOID AgxwG17DiagNoteSync(ULONG Stage)
{
    ULONG cpu = KeGetCurrentProcessorNumberEx(NULL);
    LONG val = (Stage != 0u) ? (LONG)(((cpu + 1u) << 16) | ((Stage & 0xffu) << 8) | 1u) : 0;
    (VOID)InterlockedExchange(&g_AgxwG17DiagSyncState, val);
}

_Use_decl_annotations_
VOID AgxwG17DiagFlushToRegistry(PAGXW_ADAPTER Adapter)
{
    static const PCWSTR names[6] = {
        L"AgxwDiagIsrState",  L"AgxwDiagIsrEnters", L"AgxwDiagIsrExits",
        L"AgxwDiagSyncState", L"AgxwDiagGfxMsgs",   L"AgxwDiagGfx1Msgs"};
    ULONG values[6];
    HANDLE key = NULL;
    UNICODE_STRING name;
    ULONG i;

    if (Adapter == NULL || Adapter->PhysicalDeviceObject == NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL)
        return;
    AgxwG17DiagGet(&values[0], &values[1], &values[2], &values[3]);
    values[4] = (ULONG)InterlockedCompareExchange(&Adapter->G17IrqMessages[0], 0, 0);
    values[5] = (ULONG)InterlockedCompareExchange(&Adapter->G17IrqMessages[1], 0, 0);
    if (!NT_SUCCESS(IoOpenDeviceRegistryKey(
            Adapter->PhysicalDeviceObject, PLUGPLAY_REGKEY_DRIVER, KEY_SET_VALUE, &key)) ||
        key == NULL)
        return;
    for (i = 0; i < RTL_NUMBER_OF(values); i++)
    {
        RtlInitUnicodeString(&name, names[i]);
        (VOID)ZwSetValueKey(key, &name, 0, REG_DWORD, &values[i], (ULONG)sizeof(values[i]));
    }
    (VOID)ZwClose(key);
}

_Use_decl_annotations_
BOOLEAN AgxwG17InterruptRoutine(PAGXW_ADAPTER Adapter, ULONG MessageNumber)
{
    LONG armed;
    BOOLEAN claimed = FALSE;
    BOOLEAN gfx_claimed = FALSE;
    BOOLEAN wake_dpc = FALSE;
    BOOLEAN diag;
    ULONG cpu = 0u;
    LONG depth = 0;

    if (Adapter == NULL)
        return FALSE;
    diag = AgxwDiagnosticsCountersEnabled(Adapter);
    if (diag)
    {
        cpu = KeGetCurrentProcessorNumberEx(NULL);
        depth = InterlockedIncrement(&g_AgxwG17DiagIsrDepth);
        (VOID)InterlockedIncrement(&g_AgxwG17DiagIsrEnters);
        (VOID)InterlockedExchange(
            &g_AgxwG17DiagIsrState,
            (LONG)(((cpu + 1u) << 16) | (1u << 8) | ((ULONG)depth & 0xffu)));
    }
    {
        ULONG shift = (MessageNumber == 2u) ? 16u : ((MessageNumber == 1u) ? 8u : 0u);
        if ((((ULONG)Adapter->J813IsrIrqlMask) & (0xffu << shift)) == 0u)
        {
            ULONG irql = ((ULONG)KeGetCurrentIrql()) & 0xffu;
            if (irql != 0u)
                (VOID)InterlockedOr(&Adapter->J813IsrIrqlMask, (LONG)(irql << shift));
        }
    }
#if APPLE_DISPLAY_DIRECT_SESSION
    /* Always drain J813 DCP mailbox FIFO (AIC 779 -> GSIV 779) whenever its
     * DIRQL ring is armed, independent of PMGR_GFX power state (G17IrqArmed):
     * DCP is already live from iBoot and its level-high line must never storm. */
    {
        BOOLEAN dcp_wake = FALSE;
        if (AppleDisplayDirectInterruptRoutine(&dcp_wake))
        {
            claimed = TRUE;
            if (dcp_wake)
                (VOID)InterlockedIncrement(&Adapter->IsrDisplayClaims);
        }
    }
#endif
    armed = InterlockedCompareExchange(&Adapter->G17IrqArmed, 0, 0);
    if (armed == 0)
    {
        if (diag)
        {
            depth = InterlockedDecrement(&g_AgxwG17DiagIsrDepth);
            (VOID)InterlockedIncrement(&g_AgxwG17DiagIsrExits);
            (VOID)InterlockedExchange(
                &g_AgxwG17DiagIsrState,
                (LONG)(((cpu + 1u) << 16) | (8u << 8) | ((ULONG)depth & 0xffu)));
        }
        return claimed; /* PMGR_GFX off or windows unmapped: never touch GFX MMIO */
    }

    /* 0.47.13.0: GSIV 998 (GFX), GSIV 999 (GFX1), and GSIV 779 (DCP) are
     * line-based interrupts delivered with MessageNumber == 0. On J813 (dual
     * GPU ASC), drain both GPU roles when J813InterruptCount >= 2. On J516c
     * (single GPU ASC), MessageNumber 1 is DCP IRQ 993 (already drained above),
     * so never drain AGXW_G17_ROLE_GFX1. */
    if (!AgxwIsSingleAscUnifiedOwner(Adapter) && MessageNumber == 1u)
    {
        BOOLEAN c1, c0;
        if (diag)
            (VOID)InterlockedExchange(
                &g_AgxwG17DiagIsrState,
                (LONG)(((cpu + 1u) << 16) | (3u << 8) | ((ULONG)depth & 0xffu)));
        c1 = AgxwG17IrqDrainRoleDirql(Adapter, AGXW_G17_ROLE_GFX1, armed, &wake_dpc);
        if (diag)
            (VOID)InterlockedExchange(
                &g_AgxwG17DiagIsrState,
                (LONG)(((cpu + 1u) << 16) | (2u << 8) | ((ULONG)depth & 0xffu)));
        c0 = AgxwG17IrqDrainRoleDirql(Adapter, AGXW_G17_ROLE_GFX, armed, &wake_dpc);
        gfx_claimed = c0;
        claimed = claimed || c1 || c0;
    }
    else
    {
        BOOLEAN c0, c1 = FALSE;
        if (diag)
            (VOID)InterlockedExchange(
                &g_AgxwG17DiagIsrState,
                (LONG)(((cpu + 1u) << 16) | (2u << 8) | ((ULONG)depth & 0xffu)));
        c0 = AgxwG17IrqDrainRoleDirql(Adapter, AGXW_G17_ROLE_GFX, armed, &wake_dpc);
        if (!AgxwIsSingleAscUnifiedOwner(Adapter) && Adapter->J813InterruptCount >= 2u)
        {
            if (diag)
                (VOID)InterlockedExchange(
                    &g_AgxwG17DiagIsrState,
                    (LONG)(((cpu + 1u) << 16) | (3u << 8) | ((ULONG)depth & 0xffu)));
            c1 = AgxwG17IrqDrainRoleDirql(Adapter, AGXW_G17_ROLE_GFX1, armed, &wake_dpc);
        }
        gfx_claimed = c0;
        claimed = claimed || c0 || c1;
    }

    if (wake_dpc && armed == 1 &&
        InterlockedCompareExchange(&Adapter->G17IrqInBoot, 0, 0) == 0)
    {
        if (diag)
            (VOID)InterlockedExchange(
                &g_AgxwG17DiagIsrState,
                (LONG)(((cpu + 1u) << 16) | (4u << 8) | ((ULONG)depth & 0xffu)));
        AGXW_UNUSED(gfx_claimed);
        (VOID)InterlockedIncrement(&Adapter->G17IrqWakeDpc);
        if (diag)
            (VOID)InterlockedExchange(
                &g_AgxwG17DiagIsrState,
                (LONG)(((cpu + 1u) << 16) | (5u << 8) | ((ULONG)depth & 0xffu)));
        if (!AgxwCompletionQueueG17IrqDpc(Adapter))
        {
            if (diag)
                (VOID)InterlockedExchange(
                    &g_AgxwG17DiagIsrState,
                    (LONG)(((cpu + 1u) << 16) | (6u << 8) | ((ULONG)depth & 0xffu)));
            (VOID)AgxwCompletionQueueServiceDpc(Adapter);
        }
    }
    if (diag)
    {
        depth = InterlockedDecrement(&g_AgxwG17DiagIsrDepth);
        (VOID)InterlockedIncrement(&g_AgxwG17DiagIsrExits);
        (VOID)InterlockedExchange(
            &g_AgxwG17DiagIsrState,
            (LONG)(((cpu + 1u) << 16) | (7u << 8) | ((ULONG)depth & 0xffu)));
    }
    return claimed;
}

_Use_decl_annotations_
BOOLEAN AgxwG17IrqRingHasPending(PAGXW_ADAPTER Adapter)
{
    AGXW_G17_IRQ_RING *rings;

    if (Adapter == NULL || Adapter->G17IrqRings == NULL)
        return FALSE;
    rings = (AGXW_G17_IRQ_RING *)Adapter->G17IrqRings;
    return AgxwG17IrqRingDepth(&rings[AGXW_G17_ROLE_GFX]) != 0u ||
           AgxwG17IrqRingDepth(&rings[AGXW_G17_ROLE_GFX1]) >= AGXW_G17_GFX1_WAKE_WATERMARK;
}

_Use_decl_annotations_
BOOLEAN AgxwG17IrqActive(PAGXW_ADAPTER Adapter)
{
    return Adapter != NULL &&
           Adapter->J813InterruptCount != 0u &&
           Adapter->G17IrqRings != NULL &&
           InterlockedCompareExchange(&Adapter->G17IrqArmed, 0, 0) == 1;
}

static BOOLEAN AgxwG17SynchronizedDrainOne(PVOID Context)
{
    AGXW_G17_SYNC_RX_CTX *ctx = (AGXW_G17_SYNC_RX_CTX *)Context;
    PUCHAR base;

    if (ctx == NULL || ctx->Adapter == NULL || ctx->Role >= AGXW_G17_ROLES)
        return FALSE;
    if (AgxwG17IrqRingPop(ctx->Adapter, ctx->Role, &ctx->Low, &ctx->High))
        return TRUE;
    if (InterlockedCompareExchange(&ctx->Adapter->G17IrqArmed, 0, 0) == 0)
        return FALSE;
    base = ctx->Adapter->G17IrqWindows[ctx->Role];
    if (base == NULL)
        return FALSE;
    if (AgxwIsG18gAdapter(ctx->Adapter)) {
        if ((READ_REGISTER_ULONG((volatile ULONG *)(base + 0x20u)) & 0xfu) == 0u)
            return FALSE;
        AgxwG17RawRead128(base, &ctx->Low, &ctx->High);
        return TRUE;
    }
    if ((READ_REGISTER_ULONG((volatile ULONG *)(base + AGXW_G17_I2A_CONTROL)) &
         AGXW_G17_I2A_EMPTY) != 0u)
        return FALSE;
    ctx->Low = READ_REGISTER_ULONG64((volatile ULONG64 *)(base + AGXW_G17_I2A_RECV0));
    ctx->High = READ_REGISTER_ULONG64((volatile ULONG64 *)(base + AGXW_G17_I2A_RECV1));
    return TRUE;
}

static BOOLEAN AgxwG17SynchronizedFence(PVOID Context)
{
    AGXW_UNUSED(Context);
    return TRUE;
}

static VOID AgxwG17SyncAllMessages(PAGXW_ADAPTER Adapter)
{
    ULONG limit;
    ULONG msg;

    if (Adapter == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL ||
        Adapter->J813InterruptCount == 0u)
        return;
    limit = Adapter->J813InterruptCount > AGXW_UNIFIED_MAX_INTERRUPTS
                ? AGXW_UNIFIED_MAX_INTERRUPTS
                : Adapter->J813InterruptCount;
    for (msg = 0u; msg < limit; msg++)
    {
        ULONG attempt;
        for (attempt = 0u; attempt < 250u; attempt++)
        {
            BOOLEAN ok = FALSE;
            NTSTATUS status = AgxwSynchronizeDxgkInterrupt(
                Adapter, AgxwG17SynchronizedFence, Adapter, msg, &ok);
            if (status != STATUS_DEVICE_BUSY)
                break;
            {
                LARGE_INTEGER delay;
                delay.QuadPart = -10000ll; /* 1 ms */
                (VOID)KeDelayExecutionThread(KernelMode, FALSE, &delay);
            }
        }
    }
}

static BOOLEAN AgxwG17SyncProbeIrqlCallback(PVOID Context)
{
    ULONG *outIrql = (ULONG *)Context;
    if (outIrql != NULL)
        *outIrql = (ULONG)KeGetCurrentIrql();
    return TRUE;
}

_Use_decl_annotations_
VOID AgxwG17ProbeSyncMessageLocked(PAGXW_ADAPTER Adapter)
{
    ULONG irql0 = 0u, irql1 = 0u, irql2 = 0u, irqlAll = 0u;
    BOOLEAN ok0 = FALSE, ok1 = FALSE, ok2 = FALSE, okAll = FALSE;
    ULONG mask = 0u;
    ULONG chosen = 0u;
    ULONG bestIrql = 0u;

    if (Adapter == NULL || Adapter->J813InterruptCount < 2u ||
        Adapter->DxgkInterface.DxgkCbSynchronizeExecution == NULL ||
        Adapter->DxgkInterface.DeviceHandle == NULL)
        return;

    /* Probe highest-coverage message selectors first: (ULONG)-1 (all messages),
     * then msg 2 (DCP / GSIV 779 when present), msg 1 (GFX1 / GSIV 999), msg 0
     * (GFX / GSIV 998). Record the observed DIRQL of each succeeding selector
     * and route runtime DxgkCbSynchronizeExecution calls to the highest-IRQL
     * selector so a higher line interrupt can never preempt a lower-IRQL
     * SynchronizeExecution on the same CPU and self-deadlock on dxgkrnl's
     * interrupt spinlock. */
    {
        BOOLEAN cbRet = FALSE;
        NTSTATUS st = Adapter->DxgkInterface.DxgkCbSynchronizeExecution(
            Adapter->DxgkInterface.DeviceHandle, AgxwG17SyncProbeIrqlCallback,
            &irqlAll, (ULONG)-1, &cbRet);
        if (NT_SUCCESS(st) && cbRet)
            okAll = TRUE;
    }
    if (Adapter->J813InterruptCount >= 3u)
    {
        BOOLEAN cbRet = FALSE;
        NTSTATUS st = Adapter->DxgkInterface.DxgkCbSynchronizeExecution(
            Adapter->DxgkInterface.DeviceHandle, AgxwG17SyncProbeIrqlCallback,
            &irql2, 2u, &cbRet);
        if (NT_SUCCESS(st) && cbRet)
            ok2 = TRUE;
    }
    {
        BOOLEAN cbRet = FALSE;
        NTSTATUS st = Adapter->DxgkInterface.DxgkCbSynchronizeExecution(
            Adapter->DxgkInterface.DeviceHandle, AgxwG17SyncProbeIrqlCallback,
            &irql1, 1u, &cbRet);
        if (NT_SUCCESS(st) && cbRet)
            ok1 = TRUE;
    }
    {
        BOOLEAN cbRet = FALSE;
        NTSTATUS st = Adapter->DxgkInterface.DxgkCbSynchronizeExecution(
            Adapter->DxgkInterface.DeviceHandle, AgxwG17SyncProbeIrqlCallback,
            &irql0, 0u, &cbRet);
        if (NT_SUCCESS(st) && cbRet)
            ok0 = TRUE;
    }

    if (ok0)
        mask |= (irql0 & 0xffu) | (1u << 24);
    if (ok1)
        mask |= ((irql1 & 0xffu) << 8) | (1u << 25);
    if (okAll)
        mask |= ((irqlAll & 0xffu) << 16) | (1u << 26);
    if (ok2)
        mask |= (1u << 27);
    Adapter->J813SyncProbeIrqlMask = mask;

    if (okAll && irqlAll >= irql0 && irqlAll >= irql1 && irqlAll >= irql2 && irqlAll > 0u)
    {
        chosen = (ULONG)-1;
    }
    else
    {
        if (ok0) { chosen = 0u; bestIrql = irql0; }
        if (ok1 && (!ok0 || irql1 > bestIrql)) { chosen = 1u; bestIrql = irql1; }
        if (ok2 && ((!ok0 && !ok1) || irql2 > bestIrql)) { chosen = 2u; bestIrql = irql2; }
    }

    Adapter->J813SyncMessageNumber = chosen;
    KeMemoryBarrier();
}

_Use_decl_annotations_
VOID AgxwG17IrqSilence(PAGXW_ADAPTER Adapter)
{
    BOOLEAN needSync = FALSE;

    if (Adapter == NULL || Adapter->J813InterruptCount == 0u)
        return;
    if (InterlockedCompareExchange(&Adapter->G17IrqArmed, 2, 1) == 1)
        needSync = TRUE;
#if APPLE_DISPLAY_DIRECT_SESSION
    if (AgxwIsSingleAscUnifiedOwner(Adapter) ? Adapter->J813InterruptCount >= 2u
                                             : Adapter->J813InterruptCount >= 3u)
    {
        AppleDisplayDirectIrqSilence();
        needSync = TRUE;
    }
#endif
    if (needSync)
    {
        __dsb(_ARM64_BARRIER_SY);
        AgxwG17SyncAllMessages(Adapter);
    }
}

static int AgxwG17RxPop(void *Context, uint32_t Role, uint64_t *Low, uint64_t *High)
{
    struct agxw_g17_platform *p = (struct agxw_g17_platform *)Context;
    PAGXW_ADAPTER adapter = p != NULL ? p->adapter : NULL;

    if (adapter == NULL || Role >= AGXW_G17_ROLES || Low == NULL || High == NULL)
        return 0;
    if (AgxwG17IrqRingPop(adapter, Role, Low, High))
        return 1;
    /* During DxgkDdiStartDevice boot only: dxgkrnl may not have connected the
     * interrupt yet, or may have already connected it. Try synchronized DIRQL
     * drain first; if dxgkrnl rejects sync before first start, fall back to a
     * direct read (no ISR can be live yet). Closed before StartDevice returns. */
    if (InterlockedCompareExchange(&adapter->G17IrqInBoot, 0, 0) != 0)
    {
        AGXW_G17_SYNC_RX_CTX syncCtx;
        BOOLEAN received = FALSE;
        NTSTATUS status;
        ULONG msg = Role < adapter->J813InterruptCount ? Role : 0u;

        RtlZeroMemory(&syncCtx, sizeof(syncCtx));
        syncCtx.Adapter = adapter;
        syncCtx.Role = Role;
        status = AgxwSynchronizeDxgkInterrupt(
            adapter, AgxwG17SynchronizedDrainOne, &syncCtx, msg, &received);
        if (NT_SUCCESS(status))
        {
            if (received)
            {
                *Low = syncCtx.Low;
                *High = syncCtx.High;
                return 1;
            }
            return 0;
        }
        if (status == STATUS_DEVICE_BUSY)
            return 0;
        {
            PUCHAR base = adapter->G17IrqWindows[Role];
            if (base != NULL &&
                InterlockedCompareExchange(&adapter->G17IrqArmed, 0, 0) != 0)
            {
                if (AgxwIsG18gAdapter(adapter))
                {
                    if ((READ_REGISTER_ULONG((volatile ULONG *)(base + 0x20u)) & 0xfu) != 0u)
                    {
                        AgxwG17RawRead128(base, Low, High);
                        return 1;
                    }
                }
                else if ((READ_REGISTER_ULONG((volatile ULONG *)(base + AGXW_G17_I2A_CONTROL)) &
                          AGXW_G17_I2A_EMPTY) == 0u)
                {
                    *Low = READ_REGISTER_ULONG64((volatile ULONG64 *)(base + AGXW_G17_I2A_RECV0));
                    *High = READ_REGISTER_ULONG64((volatile ULONG64 *)(base + AGXW_G17_I2A_RECV1));
                    return 1;
                }
            }
        }
    }
    return 0;
}

static BOOLEAN AgxwG17SynchronizedDrainHwOnly(PVOID Context)
{
    AGXW_G17_SYNC_RX_CTX *ctx = (AGXW_G17_SYNC_RX_CTX *)Context;
    PUCHAR base;
    BOOLEAN is_g18g;
    ULONG drained = 0u;

    if (ctx == NULL || ctx->Adapter == NULL || ctx->Role >= AGXW_G17_ROLES)
        return FALSE;
    if (InterlockedCompareExchange(&ctx->Adapter->G17IrqArmed, 0, 0) == 0)
        return FALSE;
    base = ctx->Adapter->G17IrqWindows[ctx->Role];
    if (base == NULL)
        return FALSE;
    is_g18g = AgxwIsG18gAdapter(ctx->Adapter);
    while (drained < 4096u)
    {
        if (is_g18g)
        {
            if ((READ_REGISTER_ULONG((volatile ULONG *)(base + 0x20u)) & 0xfu) == 0u)
                break;
            AgxwG17RawRead128(base, &ctx->Low, &ctx->High);
        }
        else
        {
            if ((READ_REGISTER_ULONG((volatile ULONG *)(base + AGXW_G17_I2A_CONTROL)) &
                 AGXW_G17_I2A_EMPTY) != 0u)
                break;
            ctx->Low = READ_REGISTER_ULONG64((volatile ULONG64 *)(base + AGXW_G17_I2A_RECV0));
            ctx->High = READ_REGISTER_ULONG64((volatile ULONG64 *)(base + AGXW_G17_I2A_RECV1));
        }
        drained++;
    }
    return drained != 0u;
}

static VOID AgxwG17DisarmIrqCold(PAGXW_ADAPTER Adapter)
{
    if (Adapter == NULL || Adapter->J813InterruptCount == 0u)
        return;
    (VOID)InterlockedExchange(&Adapter->G17IrqArmed, 0);
    __dsb(_ARM64_BARRIER_SY);
    AgxwG17SyncAllMessages(Adapter);
}

static void AgxwG17OnPowerState(void *Context, uint32_t PoweredOn)
{
    struct agxw_g17_platform *p = (struct agxw_g17_platform *)Context;
    PAGXW_ADAPTER adapter = p != NULL ? p->adapter : NULL;

    if (adapter == NULL || adapter->J813InterruptCount == 0u)
        return;
    if (PoweredOn != 0u)
    {
        __dsb(_ARM64_BARRIER_SY);
        (VOID)InterlockedExchange(&adapter->G17IrqArmed, 1);
    }
    else
    {
        /* If PMGR_GFX is already confirmed off (e.g. cold S4 resume), never
         * read hardware I2A mailbox MMIO; just disarm and fence DIRQL ISRs. */
        if (p->boot.powered_off != 0u || p->boot.suspended_off != 0u)
        {
            AgxwG17DisarmIrqCold(adapter);
            return;
        }
        /* Both ASC CPUs are already halted while PMGR_GFX is still powered.
         * Switch to silence-discard first (whether previously 1 or 2) and
         * drain the HARDWARE I2A mailbox FIFOs directly before disarming
         * (G17IrqArmed = 0): on SoCs where PMGR_GPX stays hardware-pinned ON
         * (T8142), unread hardware mailbox entries would otherwise keep
         * level-high GSIV 998/999 asserting unclaimed forever. */
        LONG prev = InterlockedExchange(&adapter->G17IrqArmed, 2);
        if (prev != 0)
        {
            ULONG role;
            ULONG roleCount = AgxwIsSingleAscUnifiedOwner(adapter) ? 1u : AGXW_G17_ROLES;
            ULONG syncMsg = adapter->J813SyncMessageNumber;

            __dsb(_ARM64_BARRIER_SY);
            AgxwG17SyncAllMessages(adapter);
            if (KeGetCurrentIrql() == PASSIVE_LEVEL)
            {
                for (role = 0u; role < roleCount; role++)
                {
                    AGXW_G17_SYNC_RX_CTX syncCtx;
                    BOOLEAN got = FALSE;

                    RtlZeroMemory(&syncCtx, sizeof(syncCtx));
                    syncCtx.Adapter = adapter;
                    syncCtx.Role = role;
                    (VOID)AgxwSynchronizeDxgkInterrupt(
                        adapter, AgxwG17SynchronizedDrainHwOnly, &syncCtx,
                        syncMsg, &got);
                }
            }
        }
        /* Disarm before PMGR_GFX power-off and fence all DIRQL ISRs so no
         * CPU can touch GFX/GFX1 MMIO while or after power is cut. */
        (VOID)InterlockedExchange(&adapter->G17IrqArmed, 0);
        __dsb(_ARM64_BARRIER_SY);
        AgxwG17SyncAllMessages(adapter);
    }
}

/* ---- Timing and barriers ------------------------------------------------------------ */

/* Armed probe only: the boot core's waits sleep here, so the trace so far is
 * written and flushed at most every AGXW_G17_LIVE_PERIOD of interrupt time. A
 * probe that resets the machine then still leaves its last trace behind. */
#define AGXW_G17_LIVE_PERIOD 1000000LL /* 100 ms in 100 ns units */
static struct agxw_g17_platform *volatile g_AgxwG17Live;
static LONGLONG g_AgxwG17LiveLast;
static VOID AgxwG17PersistLive(struct agxw_g17_platform *P, ULONG Step);

static void AgxwG17Sleep(void *Context, uint32_t Us)
{
    LARGE_INTEGER interval;
    struct agxw_g17_platform *p = (struct agxw_g17_platform *)Context;
    LONGLONG now;

    if (p != NULL && p == g_AgxwG17Live && KeGetCurrentIrql() == PASSIVE_LEVEL)
    {
        now = (LONGLONG)KeQueryInterruptTime();
        if (now - g_AgxwG17LiveLast >= AGXW_G17_LIVE_PERIOD)
        {
            g_AgxwG17LiveLast = now;
            AgxwG17PersistLive(p, 4u);
        }
    }
    interval.QuadPart = -(LONGLONG)Us * 10;
    (VOID)KeDelayExecutionThread(KernelMode, FALSE, &interval);
}

static void AgxwG17Stall(void *Context, uint32_t Us)
{
    AGXW_UNUSED(Context);
    KeStallExecutionProcessor(Us);
}

static uint64_t AgxwG17Counter(void *Context)
{
    AGXW_UNUSED(Context);
    return (uint64_t)_ReadStatusReg(AGXW_ARM64_CNTVCT_EL0);
}

static uint64_t AgxwG17CounterPhysical(void *Context)
{
    AGXW_UNUSED(Context);
    return (uint64_t)_ReadStatusReg(AGXW_ARM64_CNTPCT_EL0);
}

/* COUNTER-RATE-FAILURES.md (CR4): the self-check's raw figures, through the
 * counter callback the boot itself will use (the trapped CNTPCT read on the
 * unified path), against KeQueryPerformanceCounter: five 1 ms windows, deltas
 * only. The core judges them (best window, half to double); this only
 * samples. A window that cannot be read stays zero. PASSIVE, about 5 ms. */
static VOID AgxwG17SampleCounter(struct agxw_g17_boot_config *Config,
                                 uint64_t (*Counter)(void *), void *Context)
{
    LARGE_INTEGER frequency;

    RtlZeroMemory(Config->counter_windows, sizeof(Config->counter_windows));
    Config->qpc_hz = 0;
    if (Counter == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return;
    (VOID)KeQueryPerformanceCounter(&frequency);
    if (frequency.QuadPart <= 0)
        return;
    Config->qpc_hz = (uint64_t)frequency.QuadPart;
    for (ULONG w = 0; w < RTL_NUMBER_OF(Config->counter_windows); w++)
    {
        LARGE_INTEGER q0, q1;
        uint64_t c0, c1;

        q0 = KeQueryPerformanceCounter(NULL);
        c0 = Counter(Context);
        KeStallExecutionProcessor(1000u);
        c1 = Counter(Context);
        q1 = KeQueryPerformanceCounter(NULL);
        if (q1.QuadPart <= q0.QuadPart || c1 <= c0)
            continue;
        Config->counter_windows[w].counter_ticks = c1 - c0;
        Config->counter_windows[w].qpc_ticks = (uint64_t)(q1.QuadPart - q0.QuadPart);
    }
}

static void AgxwG17Barrier(void *Context)
{
    AGXW_UNUSED(Context);
    __dsb(_ARM64_BARRIER_SY);
}

/* Linux mem::sync(); mem::tlbi_all(); mem::sync(). The AGX UAT is invalidated
 * by the CPU's outer-shareable broadcast. Whether it honours a guest VMID is
 * a hardware question this probe exists to answer. */
static void AgxwG17TlbiAll(void *Context)
{
    AGXW_UNUSED(Context);
    __dsb(_ARM64_BARRIER_SY);
    __sys(AGXW_ARM64_TLBI_VMALLE1OS, 0);
    __dsb(_ARM64_BARRIER_SY);
    __isb(_ARM64_BARRIER_SY);
}

static void AgxwG17TlbiAsid(void *Context, uint32_t Asid)
{
    AGXW_UNUSED(Context);
    __dsb(_ARM64_BARRIER_SY);
    __sys(AGXW_ARM64_TLBI_ASIDE1OS, (__int64)(((uint64_t)(Asid & 0xffffu)) << 48));
    __dsb(_ARM64_BARRIER_SY);
    __isb(_ARM64_BARRIER_SY);
}

static void AgxwG17CleanPoc(void *Context, const void *Ptr, size_t Len)
{
    AGXW_UNUSED(Context);
    AgxwCleanDcachePoc(Ptr, (SIZE_T)Len);
}

static int AgxwG17AllocDma(void *Context, uint32_t Role, uint8_t Endpoint, uint64_t Size,
                           uint64_t *Physical)
{
    AGXW_UNUSED(Role);
    AGXW_UNUSED(Endpoint);
    if (Size == 0u || Size > (64u << 20))
        return -1;
    return AgxwG17AllocateHeld((struct agxw_g17_platform *)Context, (SIZE_T)Size, FALSE,
                               AGXW_G17_HELD_FIRMWARE, Physical)
               ? 0
               : -1;
}

/* ---- Kernel UAT callbacks ----------------------------------------------------------- */

static int32_t AgxwG17UatAllocate(void *Context, uint32_t Level,
                                  struct agxw_kernel_uat_page *Out)
{
    struct agxw_g17_platform *p = (struct agxw_g17_platform *)Context;
    uint64_t pa;
    PUCHAR cpu;
    AGXW_UNUSED(Level);
    if (p->table_count >= AGXW_G17_TABLES)
        return -1;
    cpu = AgxwG17AllocateHeld(p, AGXW_G17_ALIGN, FALSE, AGXW_G17_HELD_FIRMWARE, &pa);
    if (cpu == NULL)
        return -1;
    p->tables[p->table_count].physical = pa;
    p->tables[p->table_count].cpu = cpu;
    p->table_count++;
    Out->physical_address = pa;
    Out->cpu_cookie = (uint64_t)(ULONG_PTR)cpu;
    Out->platform_cookie = pa;
    return 0;
}

/* Never free a table: the firmware may have walked it. */
static void AgxwG17UatFree(void *Context, const struct agxw_kernel_uat_page *Page)
{
    AGXW_UNUSED(Context);
    AGXW_UNUSED(Page);
}

static int32_t AgxwG17UatRead(void *Context, const struct agxw_kernel_uat_page *Page,
                              uint32_t Offset, uint64_t *Value)
{
    AGXW_UNUSED(Context);
    if (Page == NULL || Page->cpu_cookie == 0u || Offset > AGXW_G17_ALIGN - 8u)
        return -1;
    *Value = *(volatile uint64_t *)((PUCHAR)(ULONG_PTR)Page->cpu_cookie + Offset);
    return 0;
}

static int32_t AgxwG17UatWrite(void *Context, const struct agxw_kernel_uat_page *Page,
                               uint32_t Offset, uint64_t Value)
{
    struct agxw_g17_platform *p = (struct agxw_g17_platform *)Context;
    volatile uint64_t *dst;
    if (Page == NULL || Page->cpu_cookie == 0u || Offset > AGXW_G17_ALIGN - 8u)
        return -1;
    dst = (volatile uint64_t *)((PUCHAR)(ULONG_PTR)Page->cpu_cookie + Offset);
    *dst = Value;
    if (p != NULL &&
        (p->config.is_g15c != 0u || p->config.is_g14_v27_2 != 0u ||
         p->config.is_g16x != 0u || p->config.m5_graph != 0u))
        AgxwCleanDcachePoc((const VOID *)dst, sizeof(uint64_t));
    return 0;
}

static int32_t AgxwG17UatResolve(void *Context, uint64_t Physical,
                                 struct agxw_kernel_uat_page *Out)
{
    struct agxw_g17_platform *p = (struct agxw_g17_platform *)Context;
    static const uint32_t borrowed[] = {AGXW_G17_REGION_PAGETABLES, AGXW_G17_REGION_SHARED_L2};

    for (ULONG i = 0; i < RTL_NUMBER_OF(borrowed); i++)
    {
        const struct agxw_g17_memory_region *r = &p->config.regions[borrowed[i]];
        if (r->cpu != NULL && Physical >= r->physical &&
            Physical - r->physical <= r->size - AGXW_G17_ALIGN)
        {
            Out->physical_address = Physical;
            Out->cpu_cookie = (uint64_t)(ULONG_PTR)(r->cpu + (Physical - r->physical));
            Out->platform_cookie = Physical;
            return 0;
        }
    }
    for (ULONG i = 0; i < p->table_count; i++)
    {
        if (p->tables[i].physical == Physical)
        {
            Out->physical_address = Physical;
            Out->cpu_cookie = (uint64_t)(ULONG_PTR)p->tables[i].cpu;
            Out->platform_cookie = Physical;
            return 0;
        }
    }
    return -1;
}

/* ---- Graph callbacks --------------------------------------------------------------- */

static int AgxwG17GraphAllocate(void *Context, uint32_t Object, uint32_t Pages,
                                struct agxw_g17_buffer *Buffer)
{
    uint64_t pa;
    PUCHAR cpu;
    uint64_t *pages;
    AGXW_UNUSED(Object);
    if (Pages == 0u || Pages > AGXW_G17_MAX_OBJECT_PAGES)
        return -1;
    pages = (uint64_t *)ExAllocatePool2(POOL_FLAG_NON_PAGED, Pages * sizeof(uint64_t),
                                        AGXW_G17_TAG);
    if (pages == NULL)
        return -1;
    /* Linux maps these as write-combined GEM objects on the CPU side. */
    cpu = AgxwG17AllocateHeld((struct agxw_g17_platform *)Context,
                              (SIZE_T)Pages * AGXW_G17_ALIGN, TRUE, AGXW_G17_HELD_FIRMWARE,
                              &pa);
    if (cpu == NULL)
        return -1; /* `pages` is leaked with the rest of the attempt */
    for (uint32_t i = 0; i < Pages; i++)
        pages[i] = pa + (uint64_t)i * AGXW_G17_ALIGN;
    Buffer->cpu = cpu;
    Buffer->pages = pages;
    Buffer->cookie = pa;
    Buffer->page_count = Pages;
    return 0;
}

static int AgxwG17GraphRelease(void *Context, struct agxw_g17_buffer *Buffer)
{
    AGXW_UNUSED(Context);
    AGXW_UNUSED(Buffer);
    return -1; /* refuse: retained until reboot */
}

static int AgxwG17GraphSync(void *Context, const struct agxw_g17_buffer *Buffer)
{
    AGXW_UNUSED(Context);
    AGXW_UNUSED(Buffer);
    __dsb(_ARM64_BARRIER_SY);
    return 0;
}

/* ---- Admission ------------------------------------------------------------------- */

static VOID AgxwG17PopulateBackendConfig(const struct agxw_hardware_profile *Profile,
                                         struct agxw_g17_boot_config *Config)
{
    if (Profile == NULL || Config == NULL)
        return;
    Config->is_g15c = (Profile->id == AGXW_PROFILE_J514S)
                          ? 2u
                          : (agxw_profile_is_g15(Profile) ? 1u : 0u);
    Config->is_g14_v27_2 = agxw_profile_is_g14_v27_2(Profile) ? 1u : 0u;
    Config->is_g16x = agxw_profile_is_g16x(Profile) ? 1u : 0u;
    Config->is_g18g = agxw_profile_is_g18(Profile) ? 1u : 0u;
    Config->chip_id = agxw_profile_chip_id(Profile);
    Config->chip_variant = agxw_profile_chip_variant(Profile);
    Config->g17p_regs = Profile->id == AGXW_PROFILE_T8140 ? 1u : 0u;
    Config->board_j704 = Profile->id == AGXW_PROFILE_J704 ? 1u : 0u;
    Config->m5_graph = (Profile->id == AGXW_PROFILE_T6050_S ||
                        Profile->id == AGXW_PROFILE_T6050_C ||
                        Profile->id == AGXW_PROFILE_T6050_D)
                           ? 1u
                           : 0u;
}

static NTSTATUS AgxwG17FinalizeResources(struct agxw_g17_platform *P)
{
    if (P->resources.count != AGXW_G17_RESOURCES)
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    if (P->config.is_g15c != 0u || P->config.is_g14_v27_2 != 0u ||
        P->config.is_g16x != 0u)
    {
        BOOLEAN is_g15s_pinned =
            (P->config.is_g15c == 2u ||
             (P->config.is_g15c != 0u && P->config.chip_id == 0x6030u));
        BOOLEAN pinned = (P->config.chip_id == 0u || P->config.chip_id == 0x8103u ||
                          P->config.chip_id == 0x6031u || P->config.chip_id == 0x6034u ||
                          is_g15s_pinned);
        if (pinned)
        {
            const uint64_t *wb = P->config.is_g14_v27_2 != 0u
                                     ? AgxwG14V27WindowBase
                                     : (is_g15s_pinned ? AgxwG15sWindowBase
                                                       : AgxwG15cWindowBase);
            const uint64_t *ws = P->config.is_g14_v27_2 != 0u
                                     ? AgxwG14V27WindowSize
                                     : (is_g15s_pinned ? AgxwG15sWindowSize
                                                       : AgxwG15cWindowSize);
            for (uint32_t w = 0; w < 2u; w++)
                if (P->resources.base[w] != wb[w] || P->resources.size[w] != ws[w])
                    return STATUS_DEVICE_CONFIGURATION_ERROR;
        }
        else
        {
            for (uint32_t w = 0; w < 2u; w++)
                if (P->resources.base[w] == 0u || P->resources.size[w] == 0u ||
                    P->resources.size[w] > (64u << 20) ||
                    ((P->resources.base[w] | P->resources.size[w]) & 0x3fffu) != 0u)
                    return STATUS_DEVICE_CONFIGURATION_ERROR;
        }
        /* Single-ASC unified _CRS indices 2..8: handoff, ttbs, pagetables,
         * shared_l2, text, data, shared_ro (positional parity across G13/G14/G15/G16). */
        P->config.regions[AGXW_G17_REGION_HANDOFF].physical = P->resources.base[2];
        P->config.regions[AGXW_G17_REGION_HANDOFF].size = P->resources.size[2];
        P->config.regions[AGXW_G17_REGION_TTBS].physical = P->resources.base[3];
        P->config.regions[AGXW_G17_REGION_TTBS].size = P->resources.size[3];
        P->config.regions[AGXW_G17_REGION_PAGETABLES].physical = P->resources.base[4];
        P->config.regions[AGXW_G17_REGION_PAGETABLES].size = P->resources.size[4];
        P->config.regions[AGXW_G17_REGION_SHARED_L2].physical = P->resources.base[5];
        P->config.regions[AGXW_G17_REGION_SHARED_L2].size = P->resources.size[5];
        P->config.g15c_text.physical = P->resources.base[6];
        P->config.g15c_text.size = P->resources.size[6];
        P->config.regions[AGXW_G17_REGION_DATA_GFX].physical = P->resources.base[7];
        P->config.regions[AGXW_G17_REGION_DATA_GFX].size = P->resources.size[7];
        P->config.g15c_shared_ro.physical = P->resources.base[8];
        P->config.g15c_shared_ro.size = P->resources.size[8];
        P->config.regions[AGXW_G17_REGION_DATA_GFX1].physical = 0u;
        P->config.regions[AGXW_G17_REGION_DATA_GFX1].size = 0u;
        return STATUS_SUCCESS;
    }
    if (P->config.is_g18g != 0u)
    {
        for (uint32_t w = 0; w < 3u; w++)
            if (P->resources.base[w] != AgxwG18WindowBase[w] ||
                P->resources.size[w] != AgxwG18WindowSize[w])
                return STATUS_DEVICE_CONFIGURATION_ERROR;
        for (uint32_t e = 0; e < 5u; e++)
            if (P->g18_extra_base[e] != AgxwG18WindowBase[3u + e] ||
                P->g18_extra_size[e] != AgxwG18WindowSize[3u + e])
                return STATUS_DEVICE_CONFIGURATION_ERROR;
        for (uint32_t r = 0; r < AGXW_G17_REGIONS; r++)
        {
            P->config.regions[r].physical = P->resources.base[3u + r];
            P->config.regions[r].size = P->resources.size[3u + r];
        }
        return STATUS_SUCCESS;
    }
    if (P->config.chip_id == 0u || P->config.chip_id == 0x8142u)
    {
        for (uint32_t w = 0; w < AGXW_G17_WINDOWS; w++)
            if (P->resources.base[w] != AgxwG17WindowBase[w] ||
                P->resources.size[w] != AgxwG17WindowSize[w])
                return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    else
    {
        for (uint32_t w = 0; w < AGXW_G17_WINDOWS; w++)
            if (P->resources.base[w] == 0u || P->resources.size[w] == 0u ||
                P->resources.size[w] > (64u << 20) ||
                ((P->resources.base[w] | P->resources.size[w]) & 0x3fffu) != 0u)
                return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    /* _CRS order after the windows: handoff, ttbs, pagetables, shared L2,
     * GFX DATA, GFX1 DATA (core validates sizes, alignment and overlap). */
    for (uint32_t r = 0; r < AGXW_G17_REGIONS; r++)
    {
        P->config.regions[r].physical = P->resources.base[AGXW_G17_WINDOWS + r];
        P->config.regions[r].size = P->resources.size[AGXW_G17_WINDOWS + r];
    }
    return STATUS_SUCCESS;
}

/* The sole unified PDO already granted the complete GPU+DCP snapshot. No
 * callback re-query or legacy _CRS fallback may replace that ownership. */
static NTSTATUS AgxwG17AdmitUnifiedResources(struct agxw_g17_platform *P,
                                           PAGXW_ADAPTER Adapter)
{
    if (P == NULL || !AgxwIsUnifiedOwner(Adapter) || Adapter->Started ||
        Adapter->G17Session != NULL || !Adapter->Display.EmbeddedResourceInventoryReady)
        return STATUS_INVALID_DEVICE_STATE;
    for (ULONG i = 0; i < AGXW_UNIFIED_GPU_RESOURCES; i++) {
        P->resources.base[i] = Adapter->J813UnifiedResources.gpu[i].start;
        P->resources.size[i] = Adapter->J813UnifiedResources.gpu[i].length;
    }
    if (Adapter->IsJ804Unified) {
        for (ULONG e = 0; e < 5u; e++) {
            P->g18_extra_base[e] = Adapter->J804ExtraResources.windows[e].start;
            P->g18_extra_size[e] = Adapter->J804ExtraResources.windows[e].length;
        }
    }
    P->resources.count = AGXW_UNIFIED_GPU_RESOURCES;
    return AgxwG17FinalizeResources(P);
}

static NTSTATUS AgxwG17AdmitResources(struct agxw_g17_platform *P,
                                      const DXGKRNL_INTERFACE *Dxgk, ULONG DxgkSize)
{
    DXGK_DEVICE_INFO info;
    PCM_RESOURCE_LIST list;
    uint32_t count = 0;
    uint32_t extra = 0;
    NTSTATUS status;

    if (DxgkSize < RTL_SIZEOF_THROUGH_FIELD(DXGKRNL_INTERFACE, DxgkCbGetDeviceInformation) ||
        Dxgk->DxgkCbGetDeviceInformation == NULL)
        return STATUS_INVALID_DEVICE_STATE;
    RtlZeroMemory(&info, sizeof(info));
    status = Dxgk->DxgkCbGetDeviceInformation(Dxgk->DeviceHandle, &info);
    if (!NT_SUCCESS(status))
        return status;
    list = info.TranslatedResourceList;
    if (list == NULL)
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    for (ULONG f = 0; f < list->Count; f++)
    {
        PCM_PARTIAL_RESOURCE_LIST partial = &list->List[f].PartialResourceList;
        for (ULONG i = 0; i < partial->Count; i++)
        {
            PCM_PARTIAL_RESOURCE_DESCRIPTOR d = &partial->PartialDescriptors[i];
            if (d->Type == CmResourceTypeDevicePrivate)
                continue;
            if (P->config.is_g18g != 0u && d->Type == CmResourceTypeInterrupt)
                continue;
            if (d->Type != CmResourceTypeMemory ||
                d->u.Memory.Start.QuadPart <= 0 || d->u.Memory.Length == 0u)
                return STATUS_DEVICE_CONFIGURATION_ERROR;
            if (count < AGXW_G17_RESOURCES)
            {
                P->resources.base[count] = (uint64_t)d->u.Memory.Start.QuadPart;
                P->resources.size[count] = d->u.Memory.Length;
                count++;
            }
            else if (P->config.is_g18g != 0u && extra < 5u)
            {
                P->g18_extra_base[extra] = (uint64_t)d->u.Memory.Start.QuadPart;
                P->g18_extra_size[extra] = d->u.Memory.Length;
                extra++;
            }
            else
            {
                return STATUS_DEVICE_CONFIGURATION_ERROR;
            }
        }
    }
    if (P->config.is_g18g != 0u && extra != 5u)
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    P->resources.count = count;
    return AgxwG17FinalizeResources(P);
}

static NTSTATUS AgxwG17Map(struct agxw_g17_platform *P)
{
    PHYSICAL_ADDRESS pa;
    BOOLEAN is_j313_pinned = (P->config.is_g14_v27_2 != 0u &&
                              (P->config.chip_id == 0u || P->config.chip_id == 0x8103u));
    BOOLEAN is_single_asc =
        (P->config.is_g15c != 0u || P->config.is_g14_v27_2 != 0u || P->config.is_g16x != 0u);
    uint32_t win_count = P->config.is_g18g != 0u
                             ? AGXW_G18_WINDOWS
                             : (is_j313_pinned
                                    ? AGXW_G17_WINDOWS
                                    : (is_single_asc ? 2u : AGXW_G17_WINDOWS));

    for (uint32_t w = 0; w < win_count; w++)
    {
        uint64_t base;
        uint64_t size;
        if (P->config.is_g18g != 0u)
        {
            base = AgxwG18WindowBase[w];
            size = AgxwG18WindowSize[w];
        }
        else if (is_j313_pinned)
        {
            base = AgxwG14V27WindowBase[w];
            size = AgxwG14V27WindowSize[w];
        }
        else if (P->config.is_g15c == 2u ||
                 (P->config.is_g15c != 0u && P->config.chip_id == 0x6030u))
        {
            base = AgxwG15sWindowBase[w];
            size = AgxwG15sWindowSize[w];
        }
        else if (P->config.is_g15c != 0u &&
                 (P->config.chip_id == 0u || P->config.chip_id == 0x6031u ||
                  P->config.chip_id == 0x6034u))
        {
            base = AgxwG15cWindowBase[w];
            size = AgxwG15cWindowSize[w];
        }
        else if (!is_single_asc &&
                 (P->config.chip_id == 0u || P->config.chip_id == 0x8142u))
        {
            base = AgxwG17WindowBase[w];
            size = AgxwG17WindowSize[w];
        }
        else
        {
            base = P->resources.base[w];
            size = P->resources.size[w];
        }
        pa.QuadPart = (LONGLONG)base;
        P->windows[w] = (PUCHAR)MmMapIoSpaceEx(pa, (SIZE_T)size,
                                               PAGE_READWRITE | PAGE_NOCACHE);
        if (P->windows[w] == NULL)
            return STATUS_INSUFFICIENT_RESOURCES;
        P->window_lengths[w] = (SIZE_T)size;
    }
    /* Map handoff/ttbs/pagetables/shared_l2: WB cacheable on coherent G17/G15C,
     * Write-Combine on non-coherent J313 (T8103) so CPU reads of firmware-written
     * HANDOFF_MAGIC_FW and PAGETABLES L1[2] never hit stale cache lines. */
    for (uint32_t r = AGXW_G17_REGION_HANDOFF; r <= AGXW_G17_REGION_SHARED_L2; r++)
    {
        struct agxw_g17_memory_region *g = &P->config.regions[r];
        if (g->size == 0u || g->size > (16u << 20))
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        pa.QuadPart = (LONGLONG)g->physical;
        g->cpu = (P->config.is_g14_v27_2 != 0u)
                     ? (uint8_t *)MmMapIoSpaceEx(pa, (SIZE_T)g->size,
                                                 PAGE_READWRITE | PAGE_WRITECOMBINE)
                     : (uint8_t *)MmMapIoSpaceEx(pa, (SIZE_T)g->size, PAGE_READWRITE);
        if (g->cpu == NULL)
            return STATUS_INSUFFICIENT_RESOURCES;
    }
    /* The job checks queue registration in the GFX DATA segment: read only and
     * uncached, so no stale line can hide a firmware update (spec 2.6). The
     * startup core itself never dereferences DATA. */
    pa.QuadPart = (LONGLONG)P->config.regions[AGXW_G17_REGION_DATA_GFX].physical;
    P->gfx_data_view = (PUCHAR)MmMapIoSpaceEx(
        pa, (SIZE_T)P->config.regions[AGXW_G17_REGION_DATA_GFX].size,
        PAGE_READONLY | PAGE_NOCACHE);
    if (P->gfx_data_view == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;
    if ((P->config.is_g15c != 0u || P->config.is_g14_v27_2 != 0u ||
         P->config.is_g16x != 0u) &&
        P->config.g15c_shared_ro.physical != 0u &&
        P->config.g15c_shared_ro.size != 0u && P->config.g15c_shared_ro.size <= (16u << 20))
    {
        pa.QuadPart = (LONGLONG)P->config.g15c_shared_ro.physical;
        P->config.g15c_shared_ro.cpu = (uint8_t *)MmMapIoSpaceEx(
            pa, (SIZE_T)P->config.g15c_shared_ro.size, PAGE_READONLY | PAGE_NOCACHE);
    }
    /* macOS 27.2 vs 27.3 detection: briefly map gfx-text read-only whenever
     * supplied to inspect the +0x200 image-info header RTKit version
     * (3514.41 vs 3514.60+). */
    if (P->config.g15c_text.physical != 0u &&
        P->config.g15c_text.size >= 0x210u && P->config.g15c_text.size <= (16u << 20))
    {
        uint8_t *text_view;
        pa.QuadPart = (LONGLONG)P->config.g15c_text.physical;
        text_view = (uint8_t *)MmMapIoSpaceEx(
            pa, (SIZE_T)P->config.g15c_text.size, PAGE_READONLY | PAGE_NOCACHE);
        if (text_view != NULL)
        {
            P->config.fw_v27_3 =
                agxw_g17_fw_text_is_v27_3(text_view, P->config.g15c_text.size);
            MmUnmapIoSpace(text_view, (SIZE_T)P->config.g15c_text.size);
        }
    }
    if (P->config.is_g15c == 0u && P->config.is_g14_v27_2 == 0u &&
        P->config.is_g16x == 0u && P->config.is_g18g == 0u &&
        (P->config.chip_id == 0u || P->config.chip_id == 0x8142u) &&
        (P->job_armed || P->pmc_floor != 0u))
    {
        /* Inside Aura's /arm-io passthrough (0x210000000..0x600000000). */
        pa.QuadPart = (LONGLONG)AGXW_G17_PMC_VOTERS_PA;
        P->pmc_windows[AGXW_G17_PMC_REGION_VOTERS] = (PUCHAR)MmMapIoSpaceEx(
            pa, AGXW_G17_PMC_VOTERS_SIZE, PAGE_READWRITE | PAGE_NOCACHE);
        pa.QuadPart = (LONGLONG)AGXW_G17_PMC_RAILS_PA;
        P->pmc_windows[AGXW_G17_PMC_REGION_RAILS] = (PUCHAR)MmMapIoSpaceEx(
            pa, AGXW_G17_PMC_RAILS_SIZE, PAGE_READWRITE | PAGE_NOCACHE);
    }
    return STATUS_SUCCESS;
}

/* ---- PMC voter interface --------------------------------------------------------------- */

static uint32_t AgxwG17PmcRead32(void *Context, uint32_t Region, uint32_t Offset)
{
    struct agxw_g17_platform *p = (struct agxw_g17_platform *)Context;
    ULONG size = Region == AGXW_G17_PMC_REGION_VOTERS ? AGXW_G17_PMC_VOTERS_SIZE
                                                       : AGXW_G17_PMC_RAILS_SIZE;
    if (Region > AGXW_G17_PMC_REGION_RAILS || p->pmc_windows[Region] == NULL || Offset > size - 4u ||
        (Offset & 3u))
        return 0;
    return READ_REGISTER_ULONG((volatile ULONG *)(p->pmc_windows[Region] + Offset));
}

static void AgxwG17PmcWrite32(void *Context, uint32_t Region, uint32_t Offset, uint32_t Value)
{
    struct agxw_g17_platform *p = (struct agxw_g17_platform *)Context;
    ULONG size = Region == AGXW_G17_PMC_REGION_VOTERS ? AGXW_G17_PMC_VOTERS_SIZE
                                                       : AGXW_G17_PMC_RAILS_SIZE;
    if (Region > AGXW_G17_PMC_REGION_RAILS || p->pmc_windows[Region] == NULL || Offset > size - 4u ||
        (Offset & 3u))
        return;
    WRITE_REGISTER_ULONG((volatile ULONG *)(p->pmc_windows[Region] + Offset), Value);
}

/* ---- Job memory ------------------------------------------------------------------- */

/* An exact (purpose, bytes) block the prewarm made, or FALSE (a miss).
 * Never waits for the prewarm: a block still being made is not ready. */
static BOOLEAN AgxwG17PoolTake(struct agxw_g17_platform *P, uint32_t Purpose, uint64_t Bytes,
                               struct agxw_g17_job_memory *Out)
{
    KIRQL irql;
    int result;

    if (InterlockedCompareExchange(&P->prewarm.ready, 0, 0) == 0)
        return FALSE;
    KeAcquireSpinLock(&P->prewarm.lock, &irql);
    result = agxw_g17_job_pool_take(&P->prewarm.pool, Purpose, Bytes, Out);
    KeReleaseSpinLock(&P->prewarm.lock, irql);
    if (result == 0)
        AgxwG17HeldTaken(P, Out->physical);
    return result == 0;
}

/* Zeroed, physically contiguous, write-combined, never freed (agxw_agx3_job.h):
 * a prewarmed block when one matches exactly, else allocated here and now.
 * Both are zeroed by AgxwG17AllocateHeld and written by nobody until
 * the job has them (AGXW_G17_JOB_ZEROED, item 87). */
static int AgxwG17JobAllocate(void *Context, uint32_t Purpose, uint64_t Bytes,
                              struct agxw_g17_job_memory *Out)
{
    struct agxw_g17_platform *p = (struct agxw_g17_platform *)Context;
    struct agxw_g17_job_memory pooled;
    uint64_t pa;
    PUCHAR cpu;

    if (Out == NULL || Bytes == 0u || (Bytes & (AGXW_G17_ALIGN - 1u)) != 0u ||
        Bytes > (64u << 20))
        return -1;
    /* Roots and CPU-only host state are never pooled: always live, with
     * AGXW_G17_JOB_MEM_HOST allocated cached (MmCached) so hot job bookkeeping
     * and command-encode scratch buffers never pay uncached WC reads. */
    if (Purpose != AGXW_G17_JOB_MEM_ROOT && Purpose != AGXW_G17_JOB_MEM_HOST &&
        AgxwG17PoolTake(p, Purpose, Bytes, &pooled) &&
        pooled.cpu != NULL && pooled.bytes == Bytes)
    {
        cpu = pooled.cpu;
        pa = pooled.physical;
    }
    else
    {
        ULONGLONG start = KeQueryInterruptTime();

        cpu = AgxwG17AllocateHeld(p, (SIZE_T)Bytes, Purpose != AGXW_G17_JOB_MEM_HOST,
                                  AGXW_G17_HELD_FIRMWARE, &pa);
        (VOID)InterlockedIncrement(&p->prewarm.live);
        (VOID)InterlockedExchangeAdd64(&p->prewarm.live_us,
                                       (LONG64)((KeQueryInterruptTime() - start) / 10u));
        if (cpu == NULL)
            return -1;
    }
    /* Roots must be resolvable like every other page-table page. */
    if (Purpose == AGXW_G17_JOB_MEM_ROOT)
    {
        if (p->table_count >= AGXW_G17_TABLES || Bytes != AGXW_G17_ALIGN)
            return -1;
        p->tables[p->table_count].physical = pa;
        p->tables[p->table_count].cpu = cpu;
        p->table_count++;
    }
    Out->cpu = cpu;
    Out->physical = pa;
    Out->bytes = Bytes;
    return 0;
}

/* ---- Job memory prewarm (FAILURE-MODEL.md A7) ---------------------------------------- */

/* RemoveDevice waits for a pass to notice `stop` (one block): stage B 3c,
 * AGXW_KMD_PREWARM_QUIESCE_MS (120 s) on the interrupt clock, 1 ms steps. */

/* One pass over the plan, PASSIVE, no driver lock: back every slot that is
 * empty or was taken. The allocation runs outside the spin lock. */
static VOID AgxwG17PrewarmPass(struct agxw_g17_platform *P)
{
    struct agxw_g17_prewarm *w = &P->prewarm;
    ULONGLONG start = KeQueryInterruptTime();
    NTSTATUS status = STATUS_SUCCESS;
    uint64_t bytes = 0;
    ULONG blocks = 0;
    ULONG pass;

    for (uint32_t i = 0; i < w->pool.count; i++)
    {
        struct agxw_g17_job_request request;
        struct agxw_g17_job_memory memory;
        KIRQL irql;
        int claimed;

        if (InterlockedCompareExchange(&w->stop, 0, 0) != 0)
        {
            status = STATUS_CANCELLED;
            break;
        }
        KeAcquireSpinLock(&w->lock, &irql);
        claimed = agxw_g17_job_pool_claim(&w->pool, i, &request);
        KeReleaseSpinLock(&w->lock, irql);
        if (!claimed)
            continue;
        RtlZeroMemory(&memory, sizeof(memory));
        memory.cpu = AgxwG17AllocateHeld(P, (SIZE_T)request.bytes, TRUE, AGXW_G17_HELD_POOL,
                                         &memory.physical);
        memory.bytes = request.bytes;
        KeAcquireSpinLock(&w->lock, &irql);
        agxw_g17_job_pool_publish(&w->pool, i, memory.cpu != NULL ? &memory : NULL);
        KeReleaseSpinLock(&w->lock, irql);
        if (memory.cpu == NULL)
        {
            status = STATUS_INSUFFICIENT_RESOURCES; /* that slot stays empty; go on */
            continue;
        }
        blocks++;
        bytes += request.bytes;
    }
    pass = (ULONG)InterlockedIncrement(&w->passes);
    (VOID)InterlockedExchange(&w->status, (LONG)status);
    AgxwG17RenderJournal(w->adapter, AGXW_G17_DDI_START, AGXW_G17_REASON_JOB_POOL, status, 0,
                         agxw_g17_ddi_prewarm_detail(pass, blocks, bytes,
                                                     (KeQueryInterruptTime() - start) / 10u));
}

/* IO_WORKITEM on the driver object: the image stays loaded until this
 * returns. The adapter is touched only before `busy` drops (the journal). */
static VOID AgxwG17PrewarmWorker(PDEVICE_OBJECT IoObject, PVOID Context)
{
    struct agxw_g17_platform *p = (struct agxw_g17_platform *)Context;
    struct agxw_g17_prewarm *w;

    UNREFERENCED_PARAMETER(IoObject);
    if (p == NULL)
        return;
    w = &p->prewarm;
    for (;;)
    {
        (VOID)InterlockedExchange(&w->again, 0);
        AgxwG17PrewarmPass(p);
        if (InterlockedCompareExchange(&w->stop, 0, 0) == 0 &&
            InterlockedCompareExchange(&w->again, 0, 0) != 0)
            continue;
        (VOID)InterlockedExchange(&w->busy, 0);
        /* A refill asked for after the check above found `busy` still set and
         * queued nothing: take it back and run it here. */
        if (InterlockedCompareExchange(&w->again, 0, 0) == 0 ||
            InterlockedCompareExchange(&w->stop, 0, 0) != 0 ||
            InterlockedCompareExchange(&w->busy, 1, 0) != 0)
            return;
    }
}

/* Any IRQL <= DISPATCH. At most one pass runs at a time. */
static VOID AgxwG17PrewarmQueue(struct agxw_g17_platform *P)
{
    struct agxw_g17_prewarm *w = &P->prewarm;

    if (InterlockedCompareExchange(&w->ready, 0, 0) == 0 || w->work == NULL)
        return;
    (VOID)InterlockedExchange(&w->again, 1);
    if (InterlockedCompareExchange(&w->stop, 0, 0) != 0 ||
        InterlockedCompareExchange(&w->busy, 1, 0) != 0)
        return; /* a running pass sees `again` */
    if (InterlockedCompareExchange(&w->stop, 0, 0) != 0)
    {
        (VOID)InterlockedExchange(&w->busy, 0);
        return;
    }
    IoQueueWorkItem(w->work, AgxwG17PrewarmWorker, DelayedWorkQueue, P);
}

/* ---- Evidence --------------------------------------------------------------------- */

/* AGXW_G17_STATUS_NOT_ARMED (below): the unarmed probe outcome. */
#define AGXW_G17_STATUS_NOT_ARMED_VALUE STATUS_DEVICE_NOT_READY

static VOID AgxwG17Persist(PAGXW_ADAPTER Adapter, const struct agxw_g17_platform *P,
                           NTSTATUS Outcome)
{
    HANDLE key = NULL;
    UNICODE_STRING name;
    ULONG outcome = (ULONG)Outcome;

    if (!NT_SUCCESS(IoOpenDeviceRegistryKey(Adapter->PhysicalDeviceObject,
                                            PLUGPLAY_REGKEY_DRIVER, KEY_WRITE, &key)))
        return;
    /* An unarmed start (every boot) records only its own outcome and the resources, so the
     * last armed run's trace, outcome, clock check and waits survive the next boots. */
    if (Outcome == AGXW_G17_STATUS_NOT_ARMED_VALUE)
    {
        RtlInitUnicodeString(&name, L"AgxwBootResources");
        (VOID)ZwSetValueKey(key, &name, 0, REG_BINARY, (PVOID)&P->resources,
                            sizeof(P->resources));
        RtlInitUnicodeString(&name, L"AgxwUnarmedOutcome");
        (VOID)ZwSetValueKey(key, &name, 0, REG_DWORD, &outcome, sizeof(outcome));
        (VOID)ZwFlushKey(key);
        ZwClose(key);
        return;
    }
    RtlInitUnicodeString(&name, L"AgxwBootTrace");
    (VOID)ZwSetValueKey(key, &name, 0, REG_BINARY, (PVOID)&P->boot.trace,
                        sizeof(P->boot.trace));
    RtlInitUnicodeString(&name, L"AgxwBootResources");
    (VOID)ZwSetValueKey(key, &name, 0, REG_BINARY, (PVOID)&P->resources,
                        sizeof(P->resources));
    RtlInitUnicodeString(&name, L"AgxwBootOutcome");
    (VOID)ZwSetValueKey(key, &name, 0, REG_DWORD, &outcome, sizeof(outcome));
    /* COUNTER-RATE-FAILURES.md (CR5): the admit's clock decision, every run. */
    RtlInitUnicodeString(&name, L"AgxwCounterCheck");
    (VOID)ZwSetValueKey(key, &name, 0, REG_BINARY, (PVOID)&P->boot.clock, sizeof(P->boot.clock));
    /* Every wait's figures on success as well as on expiry. */
    RtlInitUnicodeString(&name, L"AgxwWaits");
    (VOID)ZwSetValueKey(key, &name, 0, REG_BINARY, (PVOID)&P->boot.waits, sizeof(P->boot.waits));
    if (P->boot.roles[0].crashed != 0u)
    {
        RtlInitUnicodeString(&name, L"AgxwReportLog");
        (VOID)ZwSetValueKey(key, &name, 0, REG_BINARY, (PVOID)&P->boot.report_log,
                            sizeof(P->boot.report_log));
    }
    (VOID)ZwFlushKey(key);
    ZwClose(key);
}

/* Armed checkpoints: AgxwBootStep (1 admitted, 2 mapped, 3 core entered, 4 inside a
 * core wait) and the trace so far, flushed. Persist overwrites the trace at the end. */
static VOID AgxwG17PersistLive(struct agxw_g17_platform *P, ULONG Step)
{
    HANDLE key = NULL;
    UNICODE_STRING name;

    if (!NT_SUCCESS(IoOpenDeviceRegistryKey(P->adapter->PhysicalDeviceObject,
                                            PLUGPLAY_REGKEY_DRIVER, KEY_WRITE, &key)))
        return;
    RtlInitUnicodeString(&name, L"AgxwBootStep");
    (VOID)ZwSetValueKey(key, &name, 0, REG_DWORD, &Step, sizeof(Step));
    RtlInitUnicodeString(&name, L"AgxwBootTrace");
    (VOID)ZwSetValueKey(key, &name, 0, REG_BINARY, (PVOID)&P->boot.trace,
                        sizeof(P->boot.trace));
    RtlInitUnicodeString(&name, L"AgxwWaits");
    (VOID)ZwSetValueKey(key, &name, 0, REG_BINARY, (PVOID)&P->boot.waits, sizeof(P->boot.waits));
    if (Step == 3u)
    {
        /* Reset prior-boot fault scalars when a clean GPU boot begins so stale
         * faults from earlier boots never masquerade as current-boot faults. */
        static const PCWSTR kClearFaultScalars[] = {
            L"AgxwFaultInfoLo", L"AgxwFaultInfoHi",
            L"AgxwFaultAddrLo", L"AgxwFaultAddrHi",
            L"AgxwFaultGen",    L"AgxwFaultGeom",
            L"AgxwFaultSlotMeta",
            L"AgxwJobResult",
        };
        ULONG zero = 0u;
        for (ULONG ci = 0u; ci < RTL_NUMBER_OF(kClearFaultScalars); ci++)
        {
            RtlInitUnicodeString(&name, kClearFaultScalars[ci]);
            (VOID)ZwSetValueKey(key, &name, 0, REG_DWORD, &zero, sizeof(zero));
        }
    }
    (VOID)ZwFlushKey(key);
    ZwClose(key);
}

/* ---- Arm --------------------------------------------------------------------------- */

#define AGXW_G17_ARM_VALUE_NAME L"AgxwBootArm"
#define AGXW_G17_MARKER \
    L"\\Registry\\Machine\\SYSTEM\\CurrentControlSet\\Control\\AppleAgxWddmG17Probe"
/* Probe outcomes that never touched hardware. */
#define AGXW_G17_STATUS_NOT_ARMED STATUS_DEVICE_NOT_READY
#define AGXW_G17_STATUS_ARM_STUCK STATUS_ACCESS_DENIED

/* One-shot: the arm must be gone (and flushed) before any register access,
 * so a probe that takes the machine down can never repeat on the next boot. */
static NTSTATUS AgxwG17ConsumeArm(PAGXW_ADAPTER Adapter)
{
    HANDLE key = NULL;
    UNICODE_STRING name;
    ULONG value = 0, bytes = 0;
    UCHAR buffer[sizeof(KEY_VALUE_PARTIAL_INFORMATION) + sizeof(ULONG)];
    NTSTATUS status;

    if (!AgxwReadDriverKeyDword(Adapter->PhysicalDeviceObject, AGXW_G17_ARM_VALUE_NAME, &value) ||
        value != AGXW_START_MODE_G17_BOOT_PROBE_REGISTRY)
        return AGXW_G17_STATUS_NOT_ARMED;
    status = IoOpenDeviceRegistryKey(Adapter->PhysicalDeviceObject, PLUGPLAY_REGKEY_DRIVER,
                                     KEY_ALL_ACCESS, &key);
    if (!NT_SUCCESS(status))
        return AGXW_G17_STATUS_ARM_STUCK;
    RtlInitUnicodeString(&name, AGXW_G17_ARM_VALUE_NAME);
    status = ZwDeleteValueKey(key, &name);
    if (NT_SUCCESS(status))
        status = ZwFlushKey(key);
    if (NT_SUCCESS(status) &&
        ZwQueryValueKey(key, &name, KeyValuePartialInformation, buffer, sizeof(buffer),
                        &bytes) != STATUS_OBJECT_NAME_NOT_FOUND)
        status = AGXW_G17_STATUS_ARM_STUCK;
    ZwClose(key);
    return NT_SUCCESS(status) ? STATUS_SUCCESS : AGXW_G17_STATUS_ARM_STUCK;
}

/* AGXW_START_MODE_G17_RENDER is one-shot per arm: the start consumes
 * AgxwRenderArm ('G17R') before touching hardware, so a boot-time start
 * without it fails closed and Basic Display keeps the screen. */
#define AGXW_G17_RENDER_ARM_VALUE_NAME L"AgxwRenderArm"
static NTSTATUS AgxwG17ConsumeStartArm(PAGXW_ADAPTER Adapter, PCWSTR Name, ULONG Expected)
{
    HANDLE key = NULL;
    UNICODE_STRING name;
    ULONG value = 0, bytes = 0;
    UCHAR buffer[sizeof(KEY_VALUE_PARTIAL_INFORMATION) + sizeof(ULONG)];
    NTSTATUS status;

    if (Adapter == NULL)
        return STATUS_INVALID_PARAMETER;
    if (!AgxwReadDriverKeyDword(Adapter->PhysicalDeviceObject, Name,
                                &value) ||
        value != Expected)
        return AGXW_G17_STATUS_NOT_ARMED;
    status = IoOpenDeviceRegistryKey(Adapter->PhysicalDeviceObject, PLUGPLAY_REGKEY_DRIVER,
                                     KEY_ALL_ACCESS, &key);
    if (!NT_SUCCESS(status))
        return AGXW_G17_STATUS_ARM_STUCK;
    RtlInitUnicodeString(&name, Name);
    status = ZwDeleteValueKey(key, &name);
    if (NT_SUCCESS(status))
        status = ZwFlushKey(key);
    if (NT_SUCCESS(status) &&
        ZwQueryValueKey(key, &name, KeyValuePartialInformation, buffer, sizeof(buffer),
                        &bytes) != STATUS_OBJECT_NAME_NOT_FOUND)
        status = AGXW_G17_STATUS_ARM_STUCK;
    ZwClose(key);
    return NT_SUCCESS(status) ? STATUS_SUCCESS : AGXW_G17_STATUS_ARM_STUCK;
}

NTSTATUS AgxwG17ConsumeRenderArm(PAGXW_ADAPTER Adapter)
{
    return AgxwG17ConsumeStartArm(Adapter, AGXW_G17_RENDER_ARM_VALUE_NAME,
                                   AGXW_START_MODE_G17_RENDER_REGISTRY);
}

/* M1 (ruling 6): from the unified arm's consumption on, the DCP owner and its
 * service thread may live until reboot ("the DCP stays adopted until reboot")
 * whatever Stop or Remove do: the thread is driver code and opens its registry
 * key through the PDO every 10 s (Run->Pdo, unreferenced by the session
 * platform). One reference on the driver object keeps the image mapped, one
 * on the PDO keeps the device object. Once per boot, never released. */
static volatile LONG AgxwUnifiedImagePinned;
static VOID AgxwUnifiedPinImageUntilReboot(PAGXW_ADAPTER Adapter)
{
    if (InterlockedCompareExchange(&AgxwUnifiedImagePinned, 1, 0) != 0)
        return;
    if (AgxwDriverObject != NULL)
        ObReferenceObject(AgxwDriverObject);
    if (Adapter->PhysicalDeviceObject != NULL)
        ObReferenceObject(Adapter->PhysicalDeviceObject);
}

NTSTATUS AgxwG17ConsumeUnifiedArm(PAGXW_ADAPTER Adapter)
{
    if (!AgxwIsUnifiedOwner(Adapter))
        return STATUS_INVALID_DEVICE_STATE;
    {
        ULONG persist = 0, value = 0;
        NTSTATUS status;

        if (AgxwReadDriverKeyDword(Adapter->PhysicalDeviceObject,
                                   L"AgxwUnifiedPersist", &persist) &&
            persist != 0u) {
            status = (AgxwReadDriverKeyDword(Adapter->PhysicalDeviceObject,
                                             L"AgxwUnifiedArm", &value) &&
                      value == 0x4a313355u)
                         ? STATUS_SUCCESS
                         : AGXW_G17_STATUS_NOT_ARMED;
        } else {
            status = AgxwG17ConsumeStartArm(Adapter, L"AgxwUnifiedArm", 0x4a313355u); /* J13U */
        }
        /* M1 (FP27): consumed, or attempted and not proven: from here a
         * failed start keeps every owner until reboot (AgxwRemoveDevice), and
         * the image and the PDO are pinned (ruling 6). NOT_ARMED leaves the
         * flag clear and pins nothing. */
        if (NT_SUCCESS(status) || status == AGXW_G17_STATUS_ARM_STUCK) {
            Adapter->J813UnifiedArmConsumed = TRUE;
            AgxwUnifiedPinImageUntilReboot(Adapter);
        }
        /* Stage E (FP23): a consumption that was attempted but not proven
         * (ARM_STUCK) counts as consumed: the DCP arms go too. */
        if (status == AGXW_G17_STATUS_ARM_STUCK)
            AgxwUnifiedDeleteDcpArms(Adapter);
        return status;
    }
}

/* ---- First render job: arming and input -------------------------------------------- */

#define AGXW_G17_JOB_ARM_VALUE_NAME L"AgxwJobArm"
#define AGXW_G17_STATUS_BOOT_FAILED (-1000)
#define AGXW_G17_STATUS_PAUSE_FAILED (-1001)

static NTSTATUS AgxwG17ReadValue(PAGXW_ADAPTER Adapter, PCWSTR Name, ULONG Type, PVOID Out,
                                 ULONG OutSize, ULONG *Length)
{
    HANDLE key = NULL;
    UNICODE_STRING name;
    ULONG bytes = 0, size = FIELD_OFFSET(KEY_VALUE_PARTIAL_INFORMATION, Data) + OutSize;
    PKEY_VALUE_PARTIAL_INFORMATION info;
    NTSTATUS status;

    *Length = 0;
    info = (PKEY_VALUE_PARTIAL_INFORMATION)ExAllocatePool2(POOL_FLAG_PAGED, size, AGXW_G17_TAG);
    if (info == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;
    status = IoOpenDeviceRegistryKey(Adapter->PhysicalDeviceObject, PLUGPLAY_REGKEY_DRIVER,
                                     KEY_READ, &key);
    if (NT_SUCCESS(status))
    {
        RtlInitUnicodeString(&name, Name);
        status = ZwQueryValueKey(key, &name, KeyValuePartialInformation, info, size, &bytes);
        ZwClose(key);
    }
    if (NT_SUCCESS(status) && (info->Type != Type || info->DataLength > OutSize))
        status = STATUS_OBJECT_TYPE_MISMATCH;
    if (NT_SUCCESS(status))
    {
        RtlCopyMemory(Out, info->Data, info->DataLength);
        *Length = info->DataLength;
    }
    ExFreePoolWithTag(info, AGXW_G17_TAG);
    return status;
}

static NTSTATUS AgxwG17ReadFile(PCWSTR Path, uint8_t **Data, SIZE_T *Size)
{
    UNICODE_STRING name;
    OBJECT_ATTRIBUTES attributes;
    IO_STATUS_BLOCK io;
    FILE_STANDARD_INFORMATION standard;
    HANDLE file = NULL;
    NTSTATUS status;
    uint8_t *buffer;

    *Data = NULL;
    *Size = 0;
    RtlInitUnicodeString(&name, Path);
    InitializeObjectAttributes(&attributes, &name, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, NULL,
                               NULL);
    status = ZwCreateFile(&file, GENERIC_READ | SYNCHRONIZE, &attributes, &io, NULL,
                          FILE_ATTRIBUTE_NORMAL, FILE_SHARE_READ, FILE_OPEN,
                          FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE, NULL, 0);
    if (!NT_SUCCESS(status))
        return status;
    status = ZwQueryInformationFile(file, &io, &standard, sizeof(standard),
                                    FileStandardInformation);
    if (NT_SUCCESS(status) && (standard.EndOfFile.QuadPart <= 0 ||
                               standard.EndOfFile.QuadPart > AGXW_G17_BUNDLE_MAX))
        status = STATUS_FILE_TOO_LARGE;
    if (!NT_SUCCESS(status))
    {
        ZwClose(file);
        return status;
    }
    buffer = (uint8_t *)ExAllocatePool2(POOL_FLAG_NON_PAGED,
                                        (SIZE_T)standard.EndOfFile.QuadPart, AGXW_G17_TAG);
    if (buffer == NULL)
    {
        ZwClose(file);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    status = ZwReadFile(file, NULL, NULL, NULL, &io, buffer,
                        (ULONG)standard.EndOfFile.QuadPart, NULL, NULL);
    ZwClose(file);
    if (NT_SUCCESS(status) && io.Information != (ULONG_PTR)standard.EndOfFile.QuadPart)
        status = STATUS_END_OF_FILE;
    if (!NT_SUCCESS(status))
    {
        ExFreePoolWithTag(buffer, AGXW_G17_TAG);
        return status;
    }
    *Data = buffer;
    *Size = (SIZE_T)standard.EndOfFile.QuadPart;
    return STATUS_SUCCESS;
}

static VOID AgxwG17WriteFile(PCWSTR Path, const uint8_t *Data, ULONG Size)
{
    UNICODE_STRING name;
    OBJECT_ATTRIBUTES attributes;
    IO_STATUS_BLOCK io;
    HANDLE file = NULL;

    RtlInitUnicodeString(&name, Path);
    InitializeObjectAttributes(&attributes, &name, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, NULL,
                               NULL);
    if (!NT_SUCCESS(ZwCreateFile(&file, GENERIC_WRITE | SYNCHRONIZE, &attributes, &io, NULL,
                                 FILE_ATTRIBUTE_NORMAL, 0, FILE_OVERWRITE_IF,
                                 FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE, NULL,
                                 0)))
        return;
    (VOID)ZwWriteFile(file, NULL, NULL, NULL, &io, (PVOID)Data, Size, NULL, NULL);
    ZwClose(file);
}

/* An armed job needs its bundle loaded and parsed BEFORE any arm is consumed or
 * any register touched, so a bad input never costs the one-shot startup. */
static NTSTATUS AgxwG17PrepareJob(PAGXW_ADAPTER Adapter, struct agxw_g17_platform *P)
{
    WCHAR path[260];
    ULONG value = 0, length = 0;
    NTSTATUS status;

    if (!AgxwReadDriverKeyDword(Adapter->PhysicalDeviceObject, AGXW_G17_JOB_ARM_VALUE_NAME,
                                &value) ||
        value != AGXW_START_MODE_G17_BOOT_PROBE_REGISTRY)
        return STATUS_SUCCESS; /* no job: the probe runs the startup only */
    RtlZeroMemory(path, sizeof(path));
    status = AgxwG17ReadValue(Adapter, L"AgxwJobBundlePath", REG_SZ, path,
                              sizeof(path) - sizeof(WCHAR), &length);
    if (NT_SUCCESS(status))
        status = AgxwG17ReadValue(Adapter, L"AgxwJobBundleSha256", REG_BINARY,
                                  P->expect.bundle_sha256, sizeof(P->expect.bundle_sha256),
                                  &length);
    if (NT_SUCCESS(status) && length != sizeof(P->expect.bundle_sha256))
        status = STATUS_INVALID_PARAMETER;
    if (NT_SUCCESS(status))
        (VOID)AgxwG17ReadValue(Adapter, L"AgxwJobOutputPath", REG_SZ, P->output_path,
                               sizeof(P->output_path) - sizeof(WCHAR), &length);
    if (NT_SUCCESS(status))
        status = AgxwG17ReadFile(path, &P->bundle_data, &P->bundle_size);
    if (NT_SUCCESS(status) &&
        agxw_g17_bundle_parse(P->bundle_data, P->bundle_size, &P->bundle) != AGXW_G17_BUNDLE_OK)
        status = STATUS_INVALID_IMAGE_FORMAT;
    if (!NT_SUCCESS(status))
        return status;
    RtlCopyMemory(P->expect.output_sha256, agxw_g17_triangle_rgba_sha256,
                  sizeof(P->expect.output_sha256));
    /* Items 44-45, both overridable for bisection without a rebuild. */
    P->job_clock = 1u;
    P->job_delay_ms = 2000u;
    if (AgxwReadDriverKeyDword(Adapter->PhysicalDeviceObject, L"AgxwJobClock", &value))
        P->job_clock = value != 0u ? 1u : 0u;
    if (AgxwReadDriverKeyDword(Adapter->PhysicalDeviceObject, L"AgxwJobDelayMs", &value))
        P->job_delay_ms = value > 30000u ? 30000u : value;
    P->job_repeat = 0u;
    P->job_repeat_delay_ms = 0u;
    P->job_gpc_perf = 1u;
    P->job_split_us = 0u;
    P->pmc_floor = 0u;
    P->trace_flags = AGXW_G17_TRACE_RECOVERY;
    if (AgxwReadDriverKeyDword(Adapter->PhysicalDeviceObject, L"AgxwTraceFlags", &value))
        P->trace_flags = value; /* the boot core refuses bits outside 0x203 (T1) */
    if (AgxwReadDriverKeyDword(Adapter->PhysicalDeviceObject, L"AgxwPmcFloor", &value))
        P->pmc_floor = value != 0u;
    P->perf_policy = AGXW_G17_PERF_NATIVE;
    if (AgxwReadDriverKeyDword(Adapter->PhysicalDeviceObject, L"AgxwPerfPolicy", &value))
        P->perf_policy = value; /* the boot core refuses anything but 0 or 1 (P3) */
    if (AgxwReadDriverKeyDword(Adapter->PhysicalDeviceObject, L"AgxwJobGpcPerf", &value))
        P->job_gpc_perf = value != 0u;
    if (AgxwReadDriverKeyDword(Adapter->PhysicalDeviceObject, L"AgxwJobRepeat", &value))
        P->job_repeat = value > AGXW_G17_JOB_GENERATIONS - 1u ? AGXW_G17_JOB_GENERATIONS - 1u : value;
    if (AgxwReadDriverKeyDword(Adapter->PhysicalDeviceObject, L"AgxwJobRepeatDelayMs", &value))
        P->job_repeat_delay_ms = value > 10000u ? 10000u : value;
    if (AgxwReadDriverKeyDword(Adapter->PhysicalDeviceObject, L"AgxwJobSplitUs", &value))
        P->job_split_us = value; /* the job core raises it to 1 ms and caps it (item 69) */
    P->job_armed = TRUE;
    return STATUS_SUCCESS;
}

static NTSTATUS AgxwG17ConsumeJobArm(PAGXW_ADAPTER Adapter)
{
    HANDLE key = NULL;
    UNICODE_STRING name;
    ULONG bytes = 0;
    UCHAR buffer[sizeof(KEY_VALUE_PARTIAL_INFORMATION) + sizeof(ULONG)];
    NTSTATUS status = IoOpenDeviceRegistryKey(Adapter->PhysicalDeviceObject,
                                              PLUGPLAY_REGKEY_DRIVER, KEY_ALL_ACCESS, &key);
    if (!NT_SUCCESS(status))
        return AGXW_G17_STATUS_ARM_STUCK;
    RtlInitUnicodeString(&name, AGXW_G17_JOB_ARM_VALUE_NAME);
    status = ZwDeleteValueKey(key, &name);
    if (NT_SUCCESS(status))
        status = ZwFlushKey(key);
    if (NT_SUCCESS(status) &&
        ZwQueryValueKey(key, &name, KeyValuePartialInformation, buffer, sizeof(buffer),
                        &bytes) != STATUS_OBJECT_NAME_NOT_FOUND)
        status = AGXW_G17_STATUS_ARM_STUCK;
    ZwClose(key);
    return NT_SUCCESS(status) ? STATUS_SUCCESS : AGXW_G17_STATUS_ARM_STUCK;
}

static VOID AgxwG17PersistJob(PAGXW_ADAPTER Adapter, const struct agxw_g17_platform *P,
                              LONG Result)
{
    HANDLE key = NULL;
    UNICODE_STRING name;

    if (!NT_SUCCESS(IoOpenDeviceRegistryKey(Adapter->PhysicalDeviceObject,
                                            PLUGPLAY_REGKEY_DRIVER, KEY_WRITE, &key)))
        return;
    if (P->job != NULL)
    {
        RtlInitUnicodeString(&name, L"AgxwJobTrace");
        (VOID)ZwSetValueKey(key, &name, 0, REG_BINARY, (PVOID)&P->job->trace,
                            sizeof(P->job->trace));
    }
    RtlInitUnicodeString(&name, L"AgxwJobResult");
    (VOID)ZwSetValueKey(key, &name, 0, REG_DWORD, &Result, sizeof(Result));
    {
        uint64_t clocks[2];
        clocks[0] = AgxwG17Counter(NULL);
        clocks[1] = AgxwG17CounterPhysical(NULL);
        RtlInitUnicodeString(&name, L"AgxwClocks");
        (VOID)ZwSetValueKey(key, &name, 0, REG_BINARY, clocks, sizeof(clocks));
    }
    {
        ULONG applied = P->boot.perf_policy_applied;
        RtlInitUnicodeString(&name, L"AgxwPerfPolicyApplied");
        (VOID)ZwSetValueKey(key, &name, 0, REG_DWORD, &applied, sizeof(applied));
    }
    if (P->job != NULL && P->job->c26.magic == AGXW_G17_JOB_C26_MAGIC)
    {
        RtlInitUnicodeString(&name, L"AgxwC26Locator");
        (VOID)ZwSetValueKey(key, &name, 0, REG_BINARY, (PVOID)&P->job->c26,
                            sizeof(P->job->c26));
    }
    if (P->stopped.magic == AGXW_G17_STOPPED_MAGIC)
    {
        ULONG fInfoLo = (ULONG)(P->stopped.gmmu_fault_info & 0xffffffffu);
        ULONG fInfoHi = (ULONG)(P->stopped.gmmu_fault_info >> 32);
        ULONG fAddrLo = (ULONG)(P->stopped.gmmu_fault_addr & 0xffffffffu);
        ULONG fAddrHi = (ULONG)(P->stopped.gmmu_fault_addr >> 32);
        RtlInitUnicodeString(&name, L"AgxwStoppedRegs");
        (VOID)ZwSetValueKey(key, &name, 0, REG_BINARY, (PVOID)&P->stopped, sizeof(P->stopped));
        RtlInitUnicodeString(&name, L"AgxwFaultInfoLo");
        (VOID)ZwSetValueKey(key, &name, 0, REG_DWORD, &fInfoLo, sizeof(fInfoLo));
        RtlInitUnicodeString(&name, L"AgxwFaultInfoHi");
        (VOID)ZwSetValueKey(key, &name, 0, REG_DWORD, &fInfoHi, sizeof(fInfoHi));
        RtlInitUnicodeString(&name, L"AgxwFaultAddrLo");
        (VOID)ZwSetValueKey(key, &name, 0, REG_DWORD, &fAddrLo, sizeof(fAddrLo));
        RtlInitUnicodeString(&name, L"AgxwFaultAddrHi");
        (VOID)ZwSetValueKey(key, &name, 0, REG_DWORD, &fAddrHi, sizeof(fAddrHi));
    }
    if (P->job != NULL &&
        (P->job->faulted || *(const uint32_t *)P->job->word_scan_buf == 0x4644564du))
    {
        ULONG fGen = P->job->submitted_generation != 0u ? P->job->submitted_generation
                                                        : P->job->generation;
        ULONG fGeom = ((P->job->parameters.width & 0xffffu) << 16) |
                      (P->job->parameters.height & 0xffffu);
        ULONG fSlot = ((P->job->active_target_slot & 0xffffu) << 16) |
                      (P->job->target_cache_count & 0xffffu);
        RtlInitUnicodeString(&name, L"AgxwFaultGen");
        (VOID)ZwSetValueKey(key, &name, 0, REG_DWORD, &fGen, sizeof(fGen));
        RtlInitUnicodeString(&name, L"AgxwFaultGeom");
        (VOID)ZwSetValueKey(key, &name, 0, REG_DWORD, &fGeom, sizeof(fGeom));
        RtlInitUnicodeString(&name, L"AgxwFaultSlotMeta");
        (VOID)ZwSetValueKey(key, &name, 0, REG_DWORD, &fSlot, sizeof(fSlot));
        if (*(const uint32_t *)P->job->word_scan_buf == 0x4644564du)
        {
            RtlInitUnicodeString(&name, L"AgxwFaultVdm");
            (VOID)ZwSetValueKey(key, &name, 0, REG_BINARY, (PVOID)P->job->word_scan_buf, 4096u);
        }
    }
    if (P->job != NULL && P->job->generation_count != 0u)
    {
        RtlInitUnicodeString(&name, L"AgxwJobGenerations");
        (VOID)ZwSetValueKey(key, &name, 0, REG_BINARY, (PVOID)P->job->generations,
                            P->job->generation_count * (ULONG)sizeof(P->job->generations[0]));
    }
    if (P->pmc.magic == AGXW_G17_PMC_BLOB_MAGIC)
    {
        /* Persist the data only: the ops' context and callbacks are kernel
         * addresses and must not reach the registry. */
        struct agxw_g17_pmc copy = P->pmc;
        RtlZeroMemory(&copy.ops, sizeof(copy.ops));
        RtlInitUnicodeString(&name, L"AgxwPmc");
        (VOID)ZwSetValueKey(key, &name, 0, REG_BINARY, &copy, sizeof(copy));
    }
    RtlInitUnicodeString(&name, L"AgxwReportLog");
    (VOID)ZwSetValueKey(key, &name, 0, REG_BINARY, (PVOID)&P->boot.report_log,
                        sizeof(P->boot.report_log));
    (VOID)ZwFlushKey(key);
    ZwClose(key);
}

/* Item 45: a pause that keeps servicing both mailboxes and report rings.
 * Returns 0, or the poll status that ended it (the caller faults). */
static int AgxwG17ServicedPause(struct agxw_g17_platform *P, ULONG Ms)
{
    ULONGLONG start = KeQueryInterruptTime();
    int status = 0;
    while (KeQueryInterruptTime() - start < (ULONGLONG)Ms * 10000u)
    {
        status = agxw_g17_boot_poll(&P->boot);
        if (status != 0)
            break;
        agxw_g17_boot_sleep(&P->boot, 1000u);
    }
    return status;
}

/* ---- Entry ------------------------------------------------------------------------- */

/* AGXW_START_MODE_G17_RENDER (checkpoint 2): the probe's admission, mapping
 * and startup, but the session is kept on the adapter for the WDDM paths.
 * Nothing is freed after the first firmware-visible allocation. */
#if APPLE_DISPLAY_DIRECT_SESSION
uint32_t AgxwG17GetDetectedDcpProtoOverride(PAGXW_ADAPTER Adapter)
{
    struct agxw_g17_platform *p;

    if (Adapter == NULL || Adapter->G17Session == NULL)
        return ASI_DCP_PROTO_OVERRIDE_NONE;
    p = Adapter->G17Session;
    if (p->config.fw_v27_3 != 0u)
        return ASI_DCP_PROTO_OVERRIDE_V27_3;
    if (p->config.is_g18g != 0u)
    {
        if (p->config.regions[AGXW_G17_REGION_DATA_GFX].size ==
            AGXW_G18_DATA_SIZE_GFX_26C62)
            return ASI_DCP_PROTO_OVERRIDE_V27_3;
        return ASI_DCP_PROTO_OVERRIDE_NONE;
    }
    if (p->config.is_g15c == 0u && p->config.is_g14_v27_2 == 0u &&
        p->config.is_g16x == 0u)
    {
        if (agxw_g17_profile_is_26c62(p->boot.profile))
            return ASI_DCP_PROTO_OVERRIDE_V27_3;
        if (p->boot.profile == AGXW_G17_PROFILE_26B123 ||
            p->boot.profile == AGXW_G17_PROFILE_J704_26B123)
            return ASI_DCP_PROTO_OVERRIDE_V27_2;
    }
    return ASI_DCP_PROTO_OVERRIDE_NONE;
}
#endif

static VOID AgxwG17SessionOps(struct agxw_g17_platform *P, struct agxw_g17_boot_ops *Bound)
{
    static const struct agxw_g17_boot_ops ops = {
        NULL,           AgxwG17Read32, AgxwG17Write32, AgxwG17Read64,
        AgxwG17Write64, AgxwG17Sleep,  AgxwG17Stall,   AgxwG17Counter,
        AgxwG17Barrier, AgxwG17TlbiAll, AgxwG17AllocDma, AgxwG17TlbiAsid,
        NULL,           NULL,          AgxwG17CleanPoc, AgxwG17Read128,
        AgxwG17Write128};

    *Bound = ops;
    Bound->context = P;
    Bound->counter = AgxwG17CounterPhysical;
    if (P->adapter->J813InterruptCount != 0u && P->adapter->G17IrqRings != NULL)
    {
        Bound->rx_pop = AgxwG17RxPop;
        Bound->on_power_state = AgxwG17OnPowerState;
    }
}

static BOOLEAN AgxwG17SessionLowerRoot(struct agxw_g17_platform *P)
{
    P->config.lower_root.cpu_cookie = (uint64_t)(ULONG_PTR)AgxwG17AllocateHeld(
        P, AGXW_G17_ALIGN, FALSE, AGXW_G17_HELD_FIRMWARE,
        &P->config.lower_root.physical_address);
    P->config.lower_root.platform_cookie = P->config.lower_root.physical_address;
    return P->config.lower_root.cpu_cookie != 0u;
}

static VOID AgxwG17SessionRaiseFloor(struct agxw_g17_platform *P)
{
    if (P->pmc_floor != 0u && P->pmc_windows[0] != NULL && P->pmc_windows[1] != NULL)
    {
        struct agxw_g17_pmc_ops pmcOps = {P, AgxwG17PmcRead32, AgxwG17PmcWrite32};
        agxw_g17_pmc_init(&P->pmc, &pmcOps);
        (VOID)agxw_g17_pmc_raise(&P->pmc);
    }
}

NTSTATUS AgxwG17BootSession(PAGXW_ADAPTER Adapter, const DXGKRNL_INTERFACE *DxgkInterface)
{
    struct agxw_g17_platform *p;
    struct agxw_g17_boot_ops bound;
    NTSTATUS status;
    ULONG value = 0;
    int result;

    if (Adapter == NULL || DxgkInterface == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;
    if (Adapter->G17Session != NULL)
        return STATUS_INVALID_DEVICE_STATE;
    if (!agxw_profile_is_unified(AgxwHardwareProfile(Adapter)))
        return STATUS_NOT_SUPPORTED;
    g_AgxwG17PaLimit = (AgxwHardwareProfile(Adapter)->uat.oas != 0u)
                           ? ((UINT64_C(1) << AgxwHardwareProfile(Adapter)->uat.oas) - 1u)
                           : ((UINT64_C(1) << 42) - 1u);
    p = (struct agxw_g17_platform *)ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*p),
                                                    AGXW_G17_TAG);
    if (p == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;
    p->adapter = Adapter;
    AgxwG17PopulateBackendConfig(AgxwHardwareProfile(Adapter), &p->config);
    p->resources.magic = 0x52373147u; /* 'G17R' */
    p->boot.trace.magic = AGXW_G17_TRACE_MAGIC;
    p->boot.trace.version = AGXW_G17_TRACE_VERSION;
    p->boot.trace.size = (uint32_t)sizeof(p->boot.trace);
    status = Adapter->J813UnifiedResourcesReady
        ? AgxwG17AdmitUnifiedResources(p, Adapter)
        : AgxwG17AdmitResources(p, DxgkInterface, DxgkInterface->Size);
    p->resources.admission_status = (int32_t)status;
    if (!NT_SUCCESS(status))
    {
        AgxwG17Persist(Adapter, p, status);
        ExFreePoolWithTag(p, AGXW_G17_TAG); /* nothing firmware-visible yet */
        return status;
    }
    /* 0.47.4.0: raise CLPC DCS/SOC fabric floor by default in live WDDM so M5
     * GPU firmware & memory fabric run at full speed instead of idle floor.
     * Overridable via driver-key DWORD AgxwPmcFloor (0 = off, 1 = on).
     * T6031 (J516c) has no T8142 PMC voter window; keep pmc_floor = 0. */
    AgxwG17PersistLive(p, 1u);
    p->pmc_floor = (p->config.is_g15c != 0u || p->config.is_g14_v27_2 != 0u ||
                    p->config.is_g16x != 0u || p->config.is_g18g != 0u ||
                    (p->config.chip_id != 0u && p->config.chip_id != 0x8142u))
                       ? 0u
                       : 1u;
    if (p->config.is_g15c == 0u && p->config.is_g14_v27_2 == 0u &&
        p->config.is_g16x == 0u && p->config.is_g18g == 0u &&
        (p->config.chip_id == 0u || p->config.chip_id == 0x8142u) &&
        AgxwReadDriverKeyDword(Adapter->PhysicalDeviceObject, L"AgxwPmcFloor", &value))
        p->pmc_floor = value != 0u;
    status = AgxwG17Map(p);
    if (!NT_SUCCESS(status))
    {
        AgxwG17Persist(Adapter, p, status);
        return status;
    }
    AgxwG17PersistLive(p, 2u);
    if (Adapter->J813InterruptCount != 0u)
    {
        AGXW_G17_IRQ_RING *rings = (AGXW_G17_IRQ_RING *)ExAllocatePool2(
            POOL_FLAG_NON_PAGED, sizeof(AGXW_G17_IRQ_RING) * AGXW_G17_ROLES, AGXW_G17_TAG);
        if (rings == NULL)
        {
            AgxwG17Persist(Adapter, p, STATUS_INSUFFICIENT_RESOURCES);
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        Adapter->G17IrqRings = rings;
        Adapter->G17IrqWindows[AGXW_G17_ROLE_GFX] =
            p->config.is_g18g != 0u ? p->windows[AGXW_G18_WINDOW_MBOX_GFX]
                                    : p->windows[AGXW_G17_WINDOW_GFX];
        Adapter->G17IrqWindows[AGXW_G17_ROLE_GFX1] =
            AgxwIsSingleAscUnifiedOwner(Adapter)
                ? NULL
                : (p->config.is_g18g != 0u ? p->windows[AGXW_G18_WINDOW_MBOX_GFX1]
                                           : p->windows[AGXW_G17_WINDOW_GFX1]);
        (VOID)InterlockedExchange(&Adapter->G17IrqInBoot, 1);
        __dsb(_ARM64_BARRIER_SY);
    }
    if (!AgxwG17SessionLowerRoot(p))
    {
        AgxwG17Persist(Adapter, p, STATUS_INSUFFICIENT_RESOURCES);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    p->config.uat_ops = (struct agxw_kernel_uat_ops){
        p, AgxwG17UatAllocate, AgxwG17UatFree, AgxwG17UatRead,
        AgxwG17UatWrite, AgxwG17TlbiAll, AgxwG17UatResolve};
    p->config.graph_ops = (struct agxw_g17_ops){p, AgxwG17GraphAllocate, AgxwG17GraphRelease,
                                                AgxwG17GraphSync};
    /* Recovery class by default (Linux m5_fw_trace=512); the boot core
     * refuses anything outside 0x203. Native utilization policy. */
    p->config.trace_flags = AGXW_G17_TRACE_RECOVERY;
    if (AgxwReadDriverKeyDword(Adapter->PhysicalDeviceObject, L"AgxwTraceFlags", &value))
        p->config.trace_flags = value;
    p->config.perf_policy = AGXW_G17_PERF_NATIVE;
    if (AgxwReadDriverKeyDword(Adapter->PhysicalDeviceObject, L"AgxwPerfPolicy", &value))
        p->config.perf_policy = value;
    /* 0.51.0.0: extend GPU idle-off standby timer to 100 ms so 60 Hz DWM
     * animations and interactive bursts do not cold-wake from power-off at
     * 338 MHz between frames. Set AgxwIdleOffUs=0 for 1250 us. */
    p->config.idle_off_us = 100000u;
    if (AgxwReadDriverKeyDword(Adapter->PhysicalDeviceObject, L"AgxwIdleOffUs", &value))
        p->config.idle_off_us = value;
    /* Every boot wait is measured on the counter at the rate CNTFRQ_EL0
     * reports (1 GHz on the J813 guest, 24 MHz on earlier Apple silicon),
     * which the admit checks against the measured rate below. */
    p->config.counter_hz = (uint64_t)_ReadStatusReg(ARM64_CNTFRQ_EL0);
    /* Job options for the WDDM submit path: paired TA+fragment publication on
     * by default (render_split_us = 0) now that 0.51.5.0 fixed SLC coherency
     * on JOB_HIGH/QUEUE_HIGH/ENTRY_HIGH (prot_fw_shared_rw). Paired mode
     * eliminates the ~895 us host TA->fragment round-trip (2.3x-2.7x D3D11
     * speedup, +26% Vulkan, zero >18 ms DWM frames) and publishes Queue 11
     * immediately for TVB-OOM partial renders. Split publication remains
     * available via AgxwJobSplitUs with 0.5 ms adaptive promotion. */
    p->render_split_us = 0u;
    p->render_split_promote_us = 500u;
    p->render_gpc_perf = 1u;
    p->render_pb_blocks = AGXW_G17_JOB_PB_BLOCKS_MAX;
    p->render_pipeline_depth = AGXW_G17_JOB_MAX_INFLIGHT;
    if (AgxwReadDriverKeyDword(Adapter->PhysicalDeviceObject, L"AgxwJobSplitUs", &value))
        p->render_split_us = value;
    if (AgxwReadDriverKeyDword(Adapter->PhysicalDeviceObject, L"AgxwJobSplitPromoteUs", &value))
        p->render_split_promote_us = value;
    if (AgxwReadDriverKeyDword(Adapter->PhysicalDeviceObject, L"AgxwJobGpcPerf", &value))
        p->render_gpc_perf = value != 0u;
    if (AgxwReadDriverKeyDword(Adapter->PhysicalDeviceObject, L"AgxwJobPbBlocks", &value))
    {
        if (value < AGXW_G17_JOB_PB_BLOCKS_DEFAULT)
            value = AGXW_G17_JOB_PB_BLOCKS_DEFAULT;
        if (value > AGXW_G17_JOB_PB_BLOCKS_MAX)
            value = AGXW_G17_JOB_PB_BLOCKS_MAX;
        p->render_pb_blocks = value;
    }
    if (AgxwReadDriverKeyDword(Adapter->PhysicalDeviceObject, L"AgxwPipelineDepth", &value))
    {
        if (value < 1u)
            value = 1u;
        if (value > AGXW_G17_JOB_MAX_INFLIGHT)
            value = AGXW_G17_JOB_MAX_INFLIGHT;
        p->render_pipeline_depth = value;
    }
    /* Work doorbell low byte (priority << 2 | pipe); the job core keeps the
     * M5 form 0xa unless this names another pipe of priority 2 (0x8..0xb). */
    p->render_doorbell_low = 0u;
    if (AgxwReadDriverKeyDword(Adapter->PhysicalDeviceObject, L"AgxwJobDoorbellLow", &value))
        p->render_doorbell_low = value;
    AgxwG17SessionOps(p, &bound);
    AgxwG17SampleCounter(&p->config, bound.counter, bound.context);
    /* Request 0.5 ms timer resolution only across firmware boot waits; runtime
     * completion uses hardware IRQs (AIC 1126/1130) and EX_TIMER_HIGH_RESOLUTION,
     * so releasing the global override avoids pinning Windows to 2000 Hz ticks. */
    (VOID)ExSetTimerResolution(5000u, TRUE);
    AgxwG17PersistLive(p, 3u);
    g_AgxwG17LiveLast = (LONGLONG)KeQueryInterruptTime();
    g_AgxwG17Live = p;
    result = agxw_g17_boot_run(&p->boot, &bound, &p->config);
    g_AgxwG17Live = NULL;
    (VOID)ExSetTimerResolution(0u, FALSE);
    status = result == AGXW_G17_BOOT_OK ? AGXW_G17_STATUS_RUNNING : AGXW_G17_STATUS_FAILED;
    AgxwG17Persist(Adapter, p, status);
    if (result != AGXW_G17_BOOT_OK)
    {
        /* Boot failed after PMGR_GFX power-on: silence any late mailbox IRQs. */
        AgxwG17IrqSilence(Adapter);
        return STATUS_DEVICE_HARDWARE_ERROR; /* `p` retained: firmware-visible */
    }
    AgxwG17SessionRaiseFloor(p);
    Adapter->G17Session = p;
    return STATUS_SUCCESS;
}

/* J715 (M4, G16G): the render start's firmware session. The agx16 session
 * runs on fixed T8132 addresses (AppleAgxWddmJ715Gpu.c), so there is no _CRS
 * admission, no register window, no PMC floor and no interrupt: completion is
 * the poll timer's, and the platform carries only the boot, its config and the
 * firmware DATA view. Kept until reboot whatever happens. PASSIVE_LEVEL. */
NTSTATUS AgxwJ715BootSession(PAGXW_ADAPTER Adapter)
{
    struct agxw_g17_platform *p;
    struct agxw_j715_probe *probe;
    const uint8_t *data = NULL;
    NTSTATUS status;
    int result;

    if (Adapter == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;
    if (Adapter->G17Session != NULL)
        return STATUS_INVALID_DEVICE_STATE;
    if (AgxwHardwareProfile(Adapter)->id != AGXW_PROFILE_J715)
        return STATUS_NOT_SUPPORTED;
    p = (struct agxw_g17_platform *)ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*p),
                                                    AGXW_G17_TAG);
    probe = (struct agxw_j715_probe *)ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*probe),
                                                      AGXW_G17_TAG);
    if (p == NULL || probe == NULL)
    {
        if (p != NULL)
            ExFreePoolWithTag(p, AGXW_G17_TAG);
        if (probe != NULL)
            ExFreePoolWithTag(probe, AGXW_G17_TAG);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    p->adapter = Adapter;
    p->resources.magic = 0x52373147u; /* 'G17R' */
    p->boot.trace.magic = AGXW_G17_TRACE_MAGIC;
    p->boot.trace.version = AGXW_G17_TRACE_VERSION;
    p->boot.trace.size = (uint32_t)sizeof(p->boot.trace);
    /* The G17 job knobs mean nothing to the G16 backend: one job at a time. */
    p->render_pb_blocks = AGXW_G17_JOB_PB_BLOCKS_DEFAULT;
    p->render_pipeline_depth = 1u;
    result = AgxwJ715BootRender(&p->boot, &p->config, probe, &data);
    p->gfx_data_view = (PUCHAR)data;
    status = (result == 0 && data != NULL) ? AGXW_G17_STATUS_RUNNING : AGXW_G17_STATUS_FAILED;
    AgxwJ715PersistRecord(Adapter, probe, &p->boot.trace, status);
    if (status != AGXW_G17_STATUS_RUNNING)
        return STATUS_DEVICE_HARDWARE_ERROR; /* `p` and `probe` retained: firmware-visible */
    Adapter->G17Session = p;
    return STATUS_SUCCESS;
}

NTSTATUS AgxwG17StartDevice(PAGXW_ADAPTER Adapter, const DXGKRNL_INTERFACE *DxgkInterface)
{
    static const struct agxw_g17_boot_ops ops = {
        NULL,           AgxwG17Read32, AgxwG17Write32, AgxwG17Read64,
        AgxwG17Write64, AgxwG17Sleep,  AgxwG17Stall,   AgxwG17Counter,
        AgxwG17Barrier, AgxwG17TlbiAll, AgxwG17AllocDma, AgxwG17TlbiAsid,
        NULL,           NULL,          AgxwG17CleanPoc, AgxwG17Read128,
        AgxwG17Write128};
    struct agxw_g17_platform *p;
    struct agxw_g17_boot_ops bound;
    NTSTATUS status;
    ULONG interfaceSize;
    int result;

    if (Adapter == NULL || DxgkInterface == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;
    interfaceSize = DxgkInterface->Size;
    Adapter->StartMode = AGXW_START_MODE_G17_BOOT_PROBE;
    if (agxw_start_policy_for_mode(Adapter->StartMode, &Adapter->StartPolicy) != 0)
        return STATUS_INVALID_DEVICE_STATE;
    status = AgxwSelectHardwareProfile(Adapter);
    if (!NT_SUCCESS(status))
        return status;
    if (AgxwHardwareProfile(Adapter)->id == AGXW_PROFILE_J715)
        return AgxwJ715StartDevice(Adapter); /* the M4 boot probe (AppleAgxWddmJ715.c) */
    if (!agxw_profile_is_agx3_dual(AgxwHardwareProfile(Adapter)) &&
        !agxw_profile_is_g18(AgxwHardwareProfile(Adapter)))
        return STATUS_NOT_SUPPORTED;

    p = (struct agxw_g17_platform *)ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*p),
                                                    AGXW_G17_TAG);
    if (p == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;
    p->adapter = Adapter;
    AgxwG17PopulateBackendConfig(AgxwHardwareProfile(Adapter), &p->config);
    p->resources.magic = 0x52373147u; /* 'G17R' */
    p->boot.trace.magic = AGXW_G17_TRACE_MAGIC;
    p->boot.trace.version = AGXW_G17_TRACE_VERSION;
    p->boot.trace.size = (uint32_t)sizeof(p->boot.trace);

    /* Admission reads only dxgkrnl's translated resources: always safe, and it
     * records what the firmware published even when the probe is not armed. */
    status = AgxwG17AdmitResources(p, DxgkInterface, interfaceSize);
    p->resources.admission_status = (int32_t)status;
    /* Only an armed probe may read the job input: an unarmed start stays
     * registry-only. A bad job input stops here with both arms intact. */
    if (NT_SUCCESS(status))
    {
        ULONG armed = 0;
        if (AgxwReadDriverKeyDword(Adapter->PhysicalDeviceObject, AGXW_G17_ARM_VALUE_NAME,
                                   &armed) &&
            armed == AGXW_START_MODE_G17_BOOT_PROBE_REGISTRY)
            status = AgxwG17PrepareJob(Adapter, p);
    }
    if (NT_SUCCESS(status))
        status = AgxwG17ConsumeArm(Adapter);
    if (NT_SUCCESS(status) && p->job_armed)
        status = AgxwG17ConsumeJobArm(Adapter);
    if (NT_SUCCESS(status) && AgxwClaimUptimeMarkerNamed(AGXW_G17_MARKER))
        status = STATUS_PNP_REBOOT_REQUIRED; /* already probed in this boot */
    if (!NT_SUCCESS(status))
    {
        /* Nothing firmware-visible exists: nothing to retain. */
        AgxwG17Persist(Adapter, p, status);
        if (p->bundle_data != NULL)
            ExFreePoolWithTag(p->bundle_data, AGXW_G17_TAG);
        ExFreePoolWithTag(p, AGXW_G17_TAG);
        return status;
    }

    status = AgxwG17Map(p);
    if (!NT_SUCCESS(status))
    {
        AgxwG17Persist(Adapter, p, status);
        return status; /* mappings are leaked with `p`: harmless */
    }
    p->config.lower_root.cpu_cookie = (uint64_t)(ULONG_PTR)AgxwG17AllocateContiguous(
        AGXW_G17_ALIGN, FALSE, &p->config.lower_root.physical_address);
    p->config.lower_root.platform_cookie = p->config.lower_root.physical_address;
    if (p->config.lower_root.cpu_cookie == 0u)
    {
        AgxwG17Persist(Adapter, p, STATUS_INSUFFICIENT_RESOURCES);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    p->config.uat_ops = (struct agxw_kernel_uat_ops){
        p, AgxwG17UatAllocate, AgxwG17UatFree, AgxwG17UatRead,
        AgxwG17UatWrite, AgxwG17TlbiAll, AgxwG17UatResolve};
    p->config.graph_ops = (struct agxw_g17_ops){p, AgxwG17GraphAllocate, AgxwG17GraphRelease,
                                                AgxwG17GraphSync};
    /* Recovery classifier only (Linux m5_fw_trace=512): emitted on a fault,
     * so it needs no idle drainer. */
    p->config.trace_flags = p->job_armed ? p->trace_flags : 0u;
    p->config.perf_policy = p->job_armed ? p->perf_policy : AGXW_G17_PERF_NATIVE;
    p->config.counter_hz = (uint64_t)_ReadStatusReg(ARM64_CNTFRQ_EL0);
    bound = ops;
    bound.context = p;
    if (p->job_armed && p->job_clock)
        bound.counter = AgxwG17CounterPhysical;
    AgxwG17SampleCounter(&p->config, bound.counter, bound.context);

    /* 1 ms waits must mean 1 ms: the default 15.6 ms tick would stretch every
     * bounded wait sixteen-fold. Restored before returning. */
    (VOID)ExSetTimerResolution(10000u, TRUE);
    result = agxw_g17_boot_run(&p->boot, &bound, &p->config);
    status = result == AGXW_G17_BOOT_OK ? AGXW_G17_STATUS_RUNNING : AGXW_G17_STATUS_FAILED;
    AgxwG17Persist(Adapter, p, status);

    if (p->job_armed)
    {
        LONG jobResult = AGXW_G17_STATUS_BOOT_FAILED;
        LONG pauseStatus = 0;
        if (result == AGXW_G17_BOOT_OK && p->job_delay_ms != 0u)
        {
            /* Item 45: Linux's first job always came seconds after startup. */
            pauseStatus = AgxwG17ServicedPause(p, p->job_delay_ms);
            if (pauseStatus != 0)
            {
                /* A recovery or crash before the job: stop both CPUs, retain all. */
                agxw_g17_boot_fault(&p->boot, pauseStatus, 0x5041u /* 'PA' */);
                result = pauseStatus;
                jobResult = AGXW_G17_STATUS_PAUSE_FAILED;
                AgxwG17Persist(Adapter, p, AGXW_G17_STATUS_FAILED);
            }
        }
        if (result == AGXW_G17_BOOT_OK)
        {
            struct agxw_g17_job_ops jobOps = {p, AgxwG17JobAllocate,
                                              p->job_gpc_perf ? AGXW_G17_JOB_GPC_PERF : 0u,
                                              p->job_split_us,
                                              NULL /* the boot's triangle runs no compute */,
                                              0u,
                                              0u,
                                              1u,
                                              p->render_doorbell_low};
            struct agxw_g17_pmc_ops pmcOps = {p, AgxwG17PmcRead32, AgxwG17PmcWrite32};
            /* PMC items 1-7: capture always; raise only when asked, for the jobs. */
            agxw_g17_pmc_init(&p->pmc, (p->pmc_windows[0] && p->pmc_windows[1]) ? &pmcOps : NULL);
            if (p->pmc_windows[0] && p->pmc_windows[1])
            {
                if (p->pmc_floor)
                    (VOID)agxw_g17_pmc_raise(&p->pmc);
                else
                    agxw_g17_pmc_capture(&p->pmc, &p->pmc.before);
            }
            p->job = (struct agxw_g17_job *)ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*p->job),
                                                            AGXW_G17_TAG);
            jobResult = p->job == NULL
                            ? (LONG)STATUS_INSUFFICIENT_RESOURCES
                            : (LONG)agxw_g17_job_run_triangle(p->job, &p->boot, &p->bundle,
                                                              &jobOps, p->gfx_data_view,
                                                              &p->expect);
            /* Items 51-58: repeat on the installed queues until the first failure. */
            for (ULONG n = 0; jobResult == 0 && n < p->job_repeat; n++)
            {
                if (p->job_repeat_delay_ms != 0u)
                {
                    int paused = AgxwG17ServicedPause(p, p->job_repeat_delay_ms);
                    if (paused != 0)
                    {
                        agxw_g17_boot_fault(&p->boot, paused, 0x5047u /* 'PG' */);
                        jobResult = AGXW_G17_STATUS_PAUSE_FAILED;
                        break;
                    }
                }
                jobResult = (LONG)agxw_g17_job_run_next(p->job, &p->expect);
            }
            if (p->pmc.raised)
                (VOID)agxw_g17_pmc_restore(&p->pmc);
            else if (p->pmc_windows[0] && p->pmc_windows[1])
                agxw_g17_pmc_capture(&p->pmc, &p->pmc.after);
            /* The boot trace may have gained a fault from the job. */
            AgxwG17Persist(Adapter, p, status);
            if (p->job != NULL)
            {
                /* Item 47: one adjacent pair measures the guest's CNTVOFF. */
                p->job->postmortem.clock_virtual = AgxwG17Counter(NULL);
                p->job->postmortem.clock_physical = AgxwG17CounterPhysical(NULL);
            }
        }
        /* Items 48-50: after any stop, the read-only register snapshot (G15C only;
         * G17+ GFX1 idle power-gating can clock-gate SGX +0x21168 and SError). */
        if (p->boot.faulted &&
            (p->boot.config.is_g15c != 0u || p->boot.config.is_g14_v27_2 != 0u))
            agxw_g17_boot_read_stopped(&p->boot, &p->stopped);
        AgxwG17PersistJob(Adapter, p, jobResult);
        /* The image is evidence either way: on a failure past publication it is
         * the post-mortem copy of the retained output pages. */
        if (p->job != NULL && p->output_path[0] != 0)
        {
            WCHAR postmortem[sizeof(p->output_path) / sizeof(WCHAR) + 16];
            AgxwG17WriteFile(p->output_path, p->job->rgba, (ULONG)sizeof(p->job->rgba));
            if (p->job->postmortem.taken &&
                NT_SUCCESS(RtlStringCchPrintfW(postmortem, RTL_NUMBER_OF(postmortem),
                                               L"%ws.postmortem", p->output_path)))
                AgxwG17WriteFile(postmortem, (const uint8_t *)&p->job->postmortem,
                                 (ULONG)sizeof(p->job->postmortem));
        }
        /* The bundle source is CPU-only: the job copied it into retained pages. */
        ExFreePoolWithTag(p->bundle_data, AGXW_G17_TAG);
        p->bundle_data = NULL;
    }
    (VOID)ExSetTimerResolution(0, FALSE);
    /* `p` and everything the firmware can reach are retained until reboot. */
    return status;
}

/* ---- Session accessors for the WDDM render glue (AppleAgxWddmUnifiedRender.c) ---------- */

static struct agxw_g17_platform *AgxwG17SessionPlatform(PAGXW_ADAPTER Adapter)
{
    if (!AgxwUsesAgx3Backend(Adapter))
        return NULL;
    return (struct agxw_g17_platform *)Adapter->G17Session;
}

VOID AgxwG17PublishParams(PAGXW_ADAPTER Adapter)
{
    struct agxw_g17_platform *p = AgxwG17SessionPlatform(Adapter);
    struct agxw_g17_params_identity id;
    int result;

    if (Adapter == NULL)
        return;
    Adapter->G17ParamsValid = FALSE;
    if (p == NULL)
    {
        Adapter->G17ParamsStatus = (LONG)STATUS_INVALID_DEVICE_STATE;
        return;
    }
    /* The words the boot read before core power gating (identity()); the
     * registers are never re-read, as on Linux (regs.rs get_g17_id). */
    id.id_version = p->boot.trace.id_version;
    id.id_counts_1 = p->boot.trace.id_counts_1;
    id.core_masks[0] = p->boot.trace.core_masks[0];
    id.core_masks[1] = p->boot.trace.core_masks[1];
    id.core_masks[2] = p->boot.trace.core_masks[2];
    result = agxw_g17_params_build(&id, AgxwHardwareProfile(Adapter), &Adapter->G17Params);
    Adapter->G17ParamsStatus = result;
    if (result != AGXW_G17_PARAMS_OK)
        return;
    /* G6 (J715): what its experiment gates turn on, before the identity takes the features; 0 by default. */
    if (AgxwHardwareProfile(Adapter) != NULL && AgxwHardwareProfile(Adapter)->id == AGXW_PROFILE_J715)
        Adapter->G17Params.features |= AgxwJ715ApplyGates(Adapter, &p->boot);
    agxw_g17_params_identity_fill(&Adapter->G17Params, &Adapter->Identity);
    /* Advertise EL1 DC CVAC cleaning of direct-mapped MmCached pages declared
     * in v6 submit read_ranges so UMD/Mesa only enables direct-WB command and
     * upload pools (and skips D3DKMTInvalidateCache) on supporting KMDs. */
    if (AgxwHardwareProfile(Adapter) == NULL ||
        AgxwHardwareProfile(Adapter)->id != AGXW_PROFILE_J715)
        Adapter->Identity.features |= AGXW_IDENTITY_FEAT_DIRECT_WB_CLEAN;
    /* J715: features stay as agxw_agx3_params.c sets them. Its G17R start has
     * no v6 read-range cleaning (no primary-write contract), so a UMD must
     * not turn on direct-WB pools on the M4's GPU. */
    /* Mirror UMD admission switches into Identity.features so sandboxed
     * AppContainer/UWP/WinUI3 processes (which get ERROR_ACCESS_DENIED on
     * HKLM service/class keys) obtain the exact KMD-owned policy over
     * QueryAdapterInfo instead of falling back to CPU software WARP. */
    if (Adapter->PhysicalDeviceObject != NULL && KeGetCurrentIrql() == PASSIVE_LEVEL)
    {
        ULONG sw = 0u;
        uint64_t policy = AGXW_IDENTITY_FEAT_GATE_POLICY;
        if (AgxwReadDriverKeyDword(Adapter->PhysicalDeviceObject, L"AgxwFirstDrawUmd", &sw) &&
            sw == AGXW_UNIFIED_FIRST_DRAW_LIFT)
            policy |= AGXW_IDENTITY_FEAT_D3D11_UMD;
        sw = 0u;
        if (AgxwReadDriverKeyDword(Adapter->PhysicalDeviceObject, L"AgxwFirstDrawAll", &sw) &&
            sw == AGXW_UNIFIED_FIRST_DRAW_LIFT)
            policy |= AGXW_IDENTITY_FEAT_D3D11_ALL;
        sw = 0u;
        if (AgxwReadDriverKeyDword(Adapter->PhysicalDeviceObject, L"AgxwFirstDrawPresent", &sw) &&
            sw == AGXW_UNIFIED_FIRST_DRAW_LIFT)
            policy |= AGXW_IDENTITY_FEAT_D3D11_PRESENT;
        sw = 0u;
        if (AgxwReadDriverKeyDword(Adapter->PhysicalDeviceObject, L"AgxwFirstDrawTest", &sw) &&
            sw == AGXW_UNIFIED_FIRST_DRAW_LIFT)
            policy |= AGXW_IDENTITY_FEAT_D3D11_TEST;
        Adapter->Identity.features |= policy;
    }
    KeMemoryBarrier();
    Adapter->G17ParamsValid = TRUE;
}

struct agxw_g17_boot *AgxwG17SessionBoot(PAGXW_ADAPTER Adapter)
{
    struct agxw_g17_platform *p = AgxwG17SessionPlatform(Adapter);
    return p != NULL ? &p->boot : NULL;
}

NTSTATUS AgxwG17SessionStopRetained(PAGXW_ADAPTER Adapter)
{
    struct agxw_g17_platform *p = AgxwG17SessionPlatform(Adapter);
    int r;
    if (!AgxwIsUnifiedOwner(Adapter) || !Adapter->Stopping ||
        Adapter->J813UnifiedStopStage != 3u || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_DEVICE_STATE;
    AgxwG17RenderStopThermal(Adapter);
    r = agxw_g17_boot_stop_retained(AgxwG17SessionBoot(Adapter));
    if (r == 0)
    {
        if (p != NULL && p->pmc.raised)
            (VOID)agxw_g17_pmc_restore(&p->pmc);
        AgxwG17IrqSilence(Adapter);
    }
    return r == 0 ? STATUS_SUCCESS : STATUS_DEVICE_BUSY;
}

/* DeviceLock held, PASSIVE: steps 2-4 of the GPU off (the coordinator's
 * forced path for a class A user past its bound; the caller, Paging.c, did
 * step 1 and holds every runtime user of the session out with DeviceLock).
 * 2. The firmware stopped on both roles, confirmed by the retained stop's
 * readback; 3. GFX then GPX OFF, each confirmed by PS_ACTUAL, bounded
 * (agxw_g17_boot_gpu_off); 4. the adapter dead until reboot: the register
 * windows closed here and Adapter->G17GpuOff set. Not confirmed: the step and
 * the last values read (step 2: role 0's CPU_CONTROL and CPU_STATUS in the
 * high half, role 1's in the low, 16 bits each; step 3: the PS register's
 * offset in the high half, its last word in the low), and nothing after that
 * step was touched. */
NTSTATUS AgxwG17SessionGpuOffLocked(PAGXW_ADAPTER Adapter, ULONG *Step, ULONG64 *Last)
{
    struct agxw_g17_platform *p = AgxwG17SessionPlatform(Adapter);
    struct agxw_g17_gpu_off_result r;

    *Step = 0u;
    *Last = 0u;
    if (InterlockedCompareExchange(&Adapter->G17GpuOff, 0, 0) != 0)
        return STATUS_SUCCESS;
    if (p == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL) {
        *Step = AGXW_G17_GPU_OFF_STEP_FW_STOP;
        return STATUS_INVALID_DEVICE_STATE;
    }
    /* Capture faulted stopped-register state (including GMMU FAULT_INFO at
     * SGX+0xd8c0) after ASC halt and before PMGR_GFX power-gating clears it.
     * Skip on G17+ where GFX1 idle power-gating can clock-gate SGX +0x21168. */
    if ((p->boot.config.is_g15c != 0u &&
         (p->boot.faulted || agxw_g15_boot_has_fault_snapshot(&p->boot))) ||
        (p->boot.config.is_g14_v27_2 != 0u &&
         (p->boot.faulted || agxw_g14_v27_2_boot_has_fault_snapshot(&p->boot))))
        agxw_g17_boot_read_stopped(&p->boot, &p->stopped);
    if (agxw_g17_boot_gpu_off(&p->boot, &r) != 0) {
        *Step = r.step != 0u ? r.step : AGXW_G17_GPU_OFF_STEP_FW_STOP;
        if (*Step == AGXW_G17_GPU_OFF_STEP_POWER)
            *Last = ((ULONG64)r.domain << 32) |
                    ((r.domain == 0xe80000u || r.domain == 0xe80100u)
                         ? r.power_gpx
                         : r.power_gfx);
        else
            *Last = ((ULONG64)(r.control[0] & 0xffffu) << 48) | ((ULONG64)(r.status[0] & 0xffffu) << 32) |
                    ((ULONG64)(r.control[1] & 0xffffu) << 16) | (ULONG64)(r.status[1] & 0xffffu);
        return STATUS_INVALID_DEVICE_STATE;
    }
    if (p->pmc.raised)
        (VOID)agxw_g17_pmc_restore(&p->pmc);
    (VOID)InterlockedExchange(&p->dead, 1);
    KeMemoryBarrier();
    (VOID)InterlockedExchange(&Adapter->G17GpuOff, 1);
    return STATUS_SUCCESS;
}

/* DeviceLock held, PASSIVE: cleanly halt GPU ASC, drain hardware I2A FIFO and
 * disarm G17IrqArmed while PMGR_GFX is still powered, then power off GFX/AFR/GPX
 * for S4/Fast Startup suspend. Unlike AgxwG17SessionGpuOffLocked, leaves p->dead
 * and Adapter->G17GpuOff clear and marks p->boot.suspended_off = 1 so D0 resume
 * runs AgxwG17SessionColdRestartLocked cleanly. */
NTSTATUS AgxwG17SessionSuspendGpuOffLocked(PAGXW_ADAPTER Adapter)
{
    struct agxw_g17_platform *p = AgxwG17SessionPlatform(Adapter);
    struct agxw_g17_gpu_off_result r;

    if (InterlockedCompareExchange(&Adapter->G17GpuOff, 0, 0) != 0)
        return STATUS_SUCCESS;
    if (p == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_DEVICE_STATE;
    if (p->boot.powered_off != 0u)
    {
        if (!p->boot.faulted)
            p->boot.suspended_off = 1u;
        return STATUS_SUCCESS;
    }
    if (agxw_g17_boot_gpu_off(&p->boot, &r) != 0)
        return STATUS_DEVICE_HARDWARE_ERROR;
    if (p->pmc.raised)
        (VOID)agxw_g17_pmc_restore(&p->pmc);
    p->boot.suspended_off = 1u;
    return STATUS_SUCCESS;
}

/* DeviceLock held, PASSIVE. Reads only (agxw_g17_boot_power_lost). */
ULONG AgxwG17SessionPowerLostLocked(PAGXW_ADAPTER Adapter)
{
    struct agxw_g17_platform *p = AgxwG17SessionPlatform(Adapter);

    if (p == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL ||
        InterlockedCompareExchange(&Adapter->G17GpuOff, 0, 0) != 0)
        return AGXW_G17_POWER_KEPT;
    /* J715 (G16G): agxw_g17_boot_power_lost answers KEPT first, before any
     * J813 handoff/TTBAT word or register is read (no cold restart exists for
     * the agx16 session; see AgxwG17SessionColdRestartLocked). */
    return agxw_g17_boot_power_lost(&p->boot);
}

/* DeviceLock held, PASSIVE: the firmware started again after its power was
 * cut. The caller has dropped everything that pointed into the old session
 * (its job, its mappings in the clients' tables), because the memory of it is
 * used again here. Nothing in this path waits for the disk: the wake that
 * calls it may be the one the disk's own power-up follows. On failure the GPU
 * is off for good, as after AgxwG17SessionGpuOffLocked. */
NTSTATUS AgxwG17SessionColdRestartLocked(PAGXW_ADAPTER Adapter)
{
    struct agxw_g17_platform *p = AgxwG17SessionPlatform(Adapter);
    struct agxw_g17_boot_ops bound;
    ULONG step;
    ULONG64 last;
    int result = AGXW_G17_BOOT_ERR_STATE;
    BOOLEAN ran = FALSE; /* until then the boot trace is the old session's */

    if (AgxwG17SessionPowerLostLocked(Adapter) == AGXW_G17_POWER_KEPT)
        return STATUS_INVALID_DEVICE_STATE;
    /* J715 (G16G): the agx16 session has no cold start yet (AgxwJ715BootRender
     * runs once per boot, and J715Run refuses a handoff or TTBAT already
     * written), and the G17 platform ops below have no J715 window. The boot
     * core answers KEPT for it, so this is only the guard: nothing is touched,
     * and the GPU stays off until reboot, as after a failed restart. */
    if (p->boot.config.g16 != NULL)
    {
        (VOID)InterlockedExchange(&p->dead, 1);
        KeMemoryBarrier();
        (VOID)InterlockedExchange(&Adapter->G17GpuOff, 1);
        return STATUS_DEVICE_HARDWARE_ERROR;
    }
    /* No interrupt routine in the mailbox windows, and no word of the old
     * session left in the rings, until the boot core powers GFX and arms.
     * PMGR_GFX is already off after S4 power loss, so never touch hardware
     * I2A mailbox MMIO here. */
    AgxwG17DisarmIrqCold(Adapter);
    if (Adapter->G17IrqRings != NULL)
        RtlZeroMemory(Adapter->G17IrqRings, sizeof(AGXW_G17_IRQ_RING) * AGXW_G17_ROLES);
    if (Adapter->J813InterruptCount != 0u)
        (VOID)InterlockedExchange(&Adapter->G17IrqInBoot, 1);
    __dsb(_ARM64_BARRIER_SY);
    /* The floor votes went with the power: forget them, do not restore them. */
    agxw_g17_pmc_init(&p->pmc, NULL);
    p->job = NULL;
    p->table_count = 0;
    AgxwG17HeldRelease(p);
    p->boot.g15 = NULL;
    if (AgxwG17SessionLowerRoot(p))
    {
        AgxwG17SessionOps(p, &bound);
        AgxwG17SampleCounter(&p->config, bound.counter, bound.context);
        (VOID)ExSetTimerResolution(5000u, TRUE);
        ran = TRUE;
        result = agxw_g17_boot_run_cold(&p->boot, &bound, &p->config);
        (VOID)ExSetTimerResolution(0u, FALSE);
    }
    if (result == AGXW_G17_BOOT_OK)
    {
        AgxwG17SessionRaiseFloor(p);
        (VOID)InterlockedExchange(&Adapter->G17IrqInBoot, 0);
        return STATUS_SUCCESS;
    }
    if (ran && p->boot.trace.cpu_started_mask != 0u)
    {
        agxw_g17_boot_fault(&p->boot, result, 0u);
        (VOID)AgxwG17SessionGpuOffLocked(Adapter, &step, &last);
    }
    /* Off even when the power is not confirmed off: this session never had a
     * client's pages in its tables, and its own memory stays its own. */
    AgxwG17OnPowerState(p, 0u);
    (VOID)InterlockedExchange(&Adapter->G17IrqInBoot, 0);
    (VOID)InterlockedExchange(&p->dead, 1);
    KeMemoryBarrier();
    (VOID)InterlockedExchange(&Adapter->G17GpuOff, 1);
    return STATUS_DEVICE_HARDWARE_ERROR;
}

VOID AgxwG17SessionPmcCounters(PAGXW_ADAPTER Adapter, ULONG *Raised, LONG *Status)
{
    struct agxw_g17_platform *p = AgxwG17SessionPlatform(Adapter);

    if (Raised != NULL)
        *Raised = p != NULL ? p->pmc.raised : 0u;
    if (Status != NULL)
        *Status = p != NULL ? p->pmc.status : 0;
}

const uint8_t *AgxwG17SessionGfxData(PAGXW_ADAPTER Adapter)
{
    struct agxw_g17_platform *p = AgxwG17SessionPlatform(Adapter);
    return p != NULL ? p->gfx_data_view : NULL;
}

PVOID *AgxwG17SessionRenderSlot(PAGXW_ADAPTER Adapter)
{
    struct agxw_g17_platform *p = AgxwG17SessionPlatform(Adapter);
    return p != NULL ? &p->render : NULL;
}

PAGXW_ADAPTER AgxwG17SessionPlatformAdapter(void *PlatformContext)
{
    struct agxw_g17_platform *p = (struct agxw_g17_platform *)PlatformContext;
    return p != NULL ? p->adapter : NULL;
}

BOOLEAN AgxwG17SessionJobOps(PAGXW_ADAPTER Adapter, struct agxw_g17_job_ops *Ops)
{
    struct agxw_g17_platform *p = AgxwG17SessionPlatform(Adapter);
    if (p == NULL || Ops == NULL)
        return FALSE;
    RtlZeroMemory(Ops, sizeof(*Ops));
    Ops->context = p;
    Ops->allocate = AgxwG17JobAllocate;
    /* Item 87: AgxwG17JobAllocate returns only memory zeroed by
     * AgxwG17AllocateHeld and unwritten since, so the open does not
     * zero ~46 MiB of write-combined memory a second time inside the DDI. */
    Ops->flags = (p->render_gpc_perf ? AGXW_G17_JOB_GPC_PERF : 0u) | AGXW_G17_JOB_ZEROED |
                 AGXW_G17_JOB_NO_LIVE_SGX_READ;
    Ops->split_delay_us = p->render_split_us;
    Ops->pb_block_count = p->render_pb_blocks;
    Ops->split_promote_us = p->render_split_promote_us;
    Ops->max_inflight = p->render_pipeline_depth != 0u ? p->render_pipeline_depth : 1u;
    Ops->doorbell_low = p->render_doorbell_low;
    return TRUE;
}

VOID AgxwG17SessionStartPrewarm(PAGXW_ADAPTER Adapter)
{
    struct agxw_g17_platform *p = AgxwG17SessionPlatform(Adapter);
    struct agxw_g17_prewarm *w;
    NTSTATUS status = STATUS_SUCCESS;

    if (p == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return;
    w = &p->prewarm;
    if (InterlockedCompareExchange(&w->ready, 0, 0) != 0)
        return;
    KeInitializeSpinLock(&w->lock);
    w->adapter = Adapter;
    /* J715 (G16G), G15C, G14 v27.2, G16X and G18G: no job pool; every job
     * allocation is live. */
    if (p->config.g16 != NULL || p->config.is_g15c != 0u || p->config.is_g14_v27_2 != 0u ||
        p->config.is_g16x != 0u || p->config.is_g18g != 0u)
    {
        w->status = STATUS_SUCCESS;
        KeMemoryBarrier();
        (VOID)InterlockedExchange(&w->ready, 1);
        return;
    }
    w->status = STATUS_PENDING;
    if (agxw_g17_job_pool_init_ex(&w->pool, AGXW_G17_JOB_PREWARM_WIDTH, AGXW_G17_JOB_PREWARM_HEIGHT,
                                  AGXW_G17_JOB_PREWARM_LAYERS, AGXW_G17_JOB_PREWARM_UTILE,
                                  AGXW_G17_JOB_PREWARM_UTILE, p->render_pb_blocks) == 0u)
        status = STATUS_INVALID_PARAMETER;
    else if (AgxwDriverObject == NULL ||
             (w->work = IoAllocateWorkItem((PDEVICE_OBJECT)AgxwDriverObject)) == NULL)
        status = STATUS_INSUFFICIENT_RESOURCES;
    KeMemoryBarrier();
    (VOID)InterlockedExchange(&w->ready, 1); /* an empty pool: every take misses */
    if (!NT_SUCCESS(status))
    {
        (VOID)InterlockedExchange(&w->status, (LONG)status);
        AgxwG17RenderJournal(Adapter, AGXW_G17_DDI_START, AGXW_G17_REASON_JOB_POOL, status, 0,
                             agxw_g17_ddi_prewarm_detail(0, 0, 0, 0));
        return;
    }
    AgxwG17PrewarmQueue(p);
}

VOID AgxwG17SessionPoolRefill(PAGXW_ADAPTER Adapter)
{
    struct agxw_g17_platform *p = AgxwG17SessionPlatform(Adapter);

    if (p != NULL)
        AgxwG17PrewarmQueue(p);
}

VOID AgxwG17SessionPoolCounters(PAGXW_ADAPTER Adapter, AGXW_G17_POOL_COUNTERS *Counters)
{
    struct agxw_g17_platform *p = AgxwG17SessionPlatform(Adapter);
    KIRQL irql;

    if (Counters == NULL)
        return;
    RtlZeroMemory(Counters, sizeof(*Counters));
    Counters->PrewarmStatus = STATUS_DEVICE_NOT_READY;
    if (p == NULL)
        return;
    Counters->Live = (ULONG)InterlockedCompareExchange(&p->prewarm.live, 0, 0);
    Counters->LiveUs = (ULONG64)InterlockedCompareExchange64(&p->prewarm.live_us, 0, 0);
    if (InterlockedCompareExchange(&p->prewarm.ready, 0, 0) == 0)
        return;
    Counters->PrewarmStatus = InterlockedCompareExchange(&p->prewarm.status, 0, 0);
    KeAcquireSpinLock(&p->prewarm.lock, &irql);
    Counters->Hits = p->prewarm.pool.hits;
    KeReleaseSpinLock(&p->prewarm.lock, irql);
}

BOOLEAN AgxwG17SessionPrewarmQuiesce(PAGXW_ADAPTER Adapter)
{
    struct agxw_g17_platform *p = AgxwG17SessionPlatform(Adapter);
    struct agxw_g17_prewarm *w;
    struct agxw_kmd_wait wait;

    if (p == NULL)
        return TRUE;
    w = &p->prewarm;
    (VOID)InterlockedExchange(&w->stop, 1);
    AgxwKmdWaitBegin(&wait, AGXW_KMD_WAIT_PREWARM, AGXW_KMD_PREWARM_QUIESCE_MS, 1u);
    for (;;)
    {
        if (InterlockedCompareExchange(&w->busy, 0, 0) == 0)
        {
            AgxwKmdWaitDone(Adapter, &wait);
            return TRUE;
        }
        if (KeGetCurrentIrql() != PASSIVE_LEVEL)
            break;
        if (!AgxwKmdWaitStep(Adapter, &wait, -10000ll /* 1 ms */))
            break;
    }
    return InterlockedCompareExchange(&w->busy, 0, 0) == 0;
}

/* Stage B: the KMD drains record into the session's boot trace (version 3
 * kmd_waits); no G17 session, no record. */
struct agxw_kmd_wait_record *AgxwKmdWaitRecord(PAGXW_ADAPTER Adapter)
{
    struct agxw_g17_platform *p = Adapter != NULL ? AgxwG17SessionPlatform(Adapter) : NULL;
    return p != NULL ? &p->boot.trace.kmd_waits : NULL;
}

/* Stage B: the measured drains of this stop attempt are written with the
 * boot trace again; no G17 session, nothing. */
VOID AgxwG17PersistKmdWaits(PAGXW_ADAPTER Adapter)
{
    struct agxw_g17_platform *p = AgxwG17SessionPlatform(Adapter);
    HANDLE key = NULL;
    UNICODE_STRING name;

    if (p == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return;
    if (!NT_SUCCESS(IoOpenDeviceRegistryKey(Adapter->PhysicalDeviceObject,
                                            PLUGPLAY_REGKEY_DRIVER, KEY_WRITE, &key)))
        return;
    RtlInitUnicodeString(&name, L"AgxwBootTrace");
    (VOID)ZwSetValueKey(key, &name, 0, REG_BINARY, (PVOID)&p->boot.trace, sizeof(p->boot.trace));
    (VOID)ZwFlushKey(key);
    ZwClose(key);
}

/* Physically contiguous, 16 KiB aligned, zeroed, never freed. */
PUCHAR AgxwG17SessionAllocate(SIZE_T Size, BOOLEAN WriteCombined, uint64_t *Physical)
{
    if (Physical == NULL || Size == 0u || (Size & (AGXW_G17_ALIGN - 1u)) != 0u)
        return NULL;
    return AgxwG17AllocateContiguous(Size, WriteCombined, Physical);
}

VOID AgxwG17SessionTlbiAll(VOID)
{
    AgxwG17TlbiAll(NULL);
}

VOID AgxwG17SessionTlbiAsid(uint32_t Asid)
{
    AgxwG17TlbiAsid(NULL, Asid);
}

/* PASSIVE_LEVEL, no lock held. The same values the probe writes
 * (AgxwBootTrace, AgxwJobTrace, AgxwStoppedRegs, ...) for `Job`. */
VOID AgxwG17SessionPersistJob(PAGXW_ADAPTER Adapter, struct agxw_g17_job *Job, LONG Result)
{
    struct agxw_g17_platform *p = AgxwG17SessionPlatform(Adapter);
    if (p == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return;
    if (Job != NULL)
        p->job = Job;
    if ((p->boot.config.is_g15c != 0u &&
         (p->boot.faulted || agxw_g15_boot_has_fault_snapshot(&p->boot))) ||
        (p->boot.config.is_g14_v27_2 != 0u &&
         (p->boot.faulted || agxw_g14_v27_2_boot_has_fault_snapshot(&p->boot))))
        agxw_g17_boot_read_stopped(&p->boot, &p->stopped);
    AgxwG17Persist(Adapter, p, p->boot.running && !p->boot.faulted ? AGXW_G17_STATUS_RUNNING
                                                                    : AGXW_G17_STATUS_FAILED);
    AgxwG17PersistJob(Adapter, p, Result);
}

BOOLEAN AgxwG17SessionReadPerf(PAGXW_ADAPTER Adapter, struct agxw_g17_perf_snapshot *Out)
{
    struct agxw_g17_platform *p = AgxwG17SessionPlatform(Adapter);

    if (p == NULL || Out == NULL)
        return FALSE;
    return agxw_g17_boot_read_perf(&p->boot, Out) == AGXW_G17_BOOT_OK ? TRUE : FALSE;
}
