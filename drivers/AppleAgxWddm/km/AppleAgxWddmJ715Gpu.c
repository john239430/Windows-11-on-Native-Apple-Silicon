/* SPDX-License-Identifier: MIT */
/*
 * J715 (MacBook Air 15" M4, T8132, G16G, firmware 25G83): the agx16 side of the
 * boot probe. The agx16 session (g16/) runs behind the agx3 boot API
 * (core/agxw_g16_boot.c) on these platform ops, which are the ones the
 * agx16test/agx16kmd drivers already run on this machine (windows-boot-air
 * windows-driver/agx16test, MIT): fixed J715 addresses measured from its
 * device tree, contiguous 16 KiB-aligned RAM, coherent caches.
 *
 * A separate translation unit from the WDDM side (AppleAgxWddmJ715.c) so the
 * agx16 headers never meet the display headers.
 */
#include <ntddk.h>

#include "agxw_agx3_boot.h"
#include "agxw_g15_boot.h"
#include "agxw_g16_boot.h"
#include "agxw_g16_job.h"
#include "agx16_session.h"
#include "AppleAgxWddmJ715.h"

#define J715_PAGE UINT64_C(0x4000)
#define J715_SGX UINT64_C(0x300000000)
#define J715_ASC UINT64_C(0x302600000)
#define J715_TVM_GATE UINT64_C(0x380760800)
#define J715_PMGR_GFX UINT64_C(0x380700250)
#define J715_HANDOFF UINT64_C(0x107fff70000)
#define J715_SHARED_L2 UINT64_C(0x107fff74000)
#define J715_TABLES UINT64_C(0x107fff78000)
#define J715_TTBAT UINT64_C(0x107fffb8000)
#define J715_DATA UINT64_C(0x10001e04000)
#define J715_DATA_SIZE UINT64_C(0x13c000)
#define J715_ID_VERSION 0x0a021100u
#define J715_ALLOC_TAG 'a16A'
#define J715_PAGES_TAG 'p16A'
#define J715_STATE_TAG 'j16A'

/* ---- physical mappings ------------------------------------------------------- */

typedef struct {
    ULONG64 pa;
    SIZE_T size;
    PUCHAR va;
} J715_MAP;

static J715_MAP g_j715_maps[96];
static ULONG g_j715_map_count;

static PUCHAR J715MapPhys(ULONG64 pa, SIZE_T size, BOOLEAN device)
{
    for (ULONG i = 0; i < g_j715_map_count; i++)
        if (g_j715_maps[i].pa <= pa && pa + size <= g_j715_maps[i].pa + g_j715_maps[i].size)
            return g_j715_maps[i].va + (pa - g_j715_maps[i].pa);
    if (g_j715_map_count == RTL_NUMBER_OF(g_j715_maps))
        return NULL;
    ULONG64 base = pa & ~(J715_PAGE - 1u);
    ULONG64 end = (pa + size + J715_PAGE - 1u) & ~(J715_PAGE - 1u);
    PHYSICAL_ADDRESS p;
    p.QuadPart = (LONGLONG)base;
    PVOID va = MmMapIoSpaceEx(p, (SIZE_T)(end - base),
                              device ? (PAGE_READWRITE | PAGE_NOCACHE) : PAGE_READWRITE);
    if (va == NULL)
        return NULL;
    g_j715_maps[g_j715_map_count].pa = base;
    g_j715_maps[g_j715_map_count].size = (SIZE_T)(end - base);
    g_j715_maps[g_j715_map_count].va = (PUCHAR)va;
    g_j715_map_count++;
    return (PUCHAR)va + (pa - base);
}

static uint32_t J715Rd32(void *c, uint64_t pa)
{
    UNREFERENCED_PARAMETER(c);
    PUCHAR r = J715MapPhys(pa, 8, TRUE);
    return r ? READ_REGISTER_ULONG((PULONG)r) : 0xffffffffu;
}
static void J715Wr32(void *c, uint64_t pa, uint32_t v)
{
    UNREFERENCED_PARAMETER(c);
    PUCHAR r = J715MapPhys(pa, 8, TRUE);
    if (r)
        WRITE_REGISTER_ULONG((PULONG)r, v);
}
static uint64_t J715Rd64(void *c, uint64_t pa)
{
    UNREFERENCED_PARAMETER(c);
    PUCHAR r = J715MapPhys(pa, 8, TRUE);
    return r ? READ_REGISTER_ULONG64((PULONG64)r) : ~UINT64_C(0);
}
static void J715Wr64(void *c, uint64_t pa, uint64_t v)
{
    UNREFERENCED_PARAMETER(c);
    PUCHAR r = J715MapPhys(pa, 8, TRUE);
    if (r)
        WRITE_REGISTER_ULONG64((PULONG64)r, v);
}

/* ---- memory (never given back: the firmware may hold any of it) ---------------- */

static int J715Alloc(void *c, uint64_t bytes, uint64_t *pa, uint8_t **cpu)
{
    UNREFERENCED_PARAMETER(c);
    PHYSICAL_ADDRESS lo, hi, bound;
    lo.QuadPart = 0;
    hi.QuadPart = (LONGLONG)UINT64_C(0x3ffffffffff); /* the UAT names 42-bit physical addresses */
    bound.QuadPart = 0;
    /* 16 KiB alignment for UAT pages: over-allocate and step up to the next boundary. */
    SIZE_T size = (SIZE_T)(bytes + J715_PAGE);
    PUCHAR va = (PUCHAR)MmAllocateContiguousNodeMemory(size, lo, hi, bound, PAGE_READWRITE,
                                                        MM_ANY_NODE_OK);
    if (va == NULL)
        return -1;
    RtlZeroMemory(va, size);
    ULONG64 p = (ULONG64)MmGetPhysicalAddress(va).QuadPart;
    ULONG64 skip = ((p + J715_PAGE - 1u) & ~(J715_PAGE - 1u)) - p;
    *pa = p + skip;
    *cpu = va + skip;
    return 0;
}

/* Scattered RAM for buffer objects larger than contiguous RAM comes in: 16 KiB-
 * aligned, 16 KiB-contiguous chunks behind one MDL and one kernel view. */
typedef struct {
    PMDL mdl;
    PUCHAR kva;
    ULONG nchunks;
    struct {
        PUCHAR va;
        ULONG64 pa, bytes;
    } chunk[1];
} J715_PAGES;

#define J715_PAGES_MAX (UINT64_C(8) << 20)

static int J715AllocPages(void *c, uint64_t bytes, void **token, uint8_t **cpu)
{
    UNREFERENCED_PARAMETER(c);
    if (bytes == 0u || (bytes & (J715_PAGE - 1u)) != 0u || bytes > J715_PAGES_MAX)
        return -1;
    const ULONG maxchunks = (ULONG)(bytes / J715_PAGE);
    J715_PAGES *p = (J715_PAGES *)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, sizeof(J715_PAGES) + maxchunks * sizeof(p->chunk[0]), J715_PAGES_TAG);
    if (p == NULL)
        return -1;
    PHYSICAL_ADDRESS lo, hi;
    lo.QuadPart = 0;
    hi.QuadPart = (LONGLONG)UINT64_C(0x3ffffffffff);
    ULONG64 done = 0, size = UINT64_C(1) << 20;
    while (done < bytes) {
        while (size > bytes - done)
            size >>= 1;
        PHYSICAL_ADDRESS bound;
        bound.QuadPart = (LONGLONG)size; /* a run that crosses no multiple of its size starts at one */
        PUCHAR va = (PUCHAR)MmAllocateContiguousNodeMemory((SIZE_T)size, lo, hi, bound,
                                                            PAGE_READWRITE, MM_ANY_NODE_OK);
        const ULONG64 pa = va ? (ULONG64)MmGetPhysicalAddress(va).QuadPart : 0u;
        if (va != NULL && (pa & (size - 1u)) != 0u) {
            MmFreeContiguousMemory(va);
            va = NULL;
        }
        if (va == NULL) {
            if (size == J715_PAGE)
                return -1; /* what was allocated stays: never handed to the GPU, harmless */
            size >>= 1;
            continue;
        }
        RtlZeroMemory(va, (SIZE_T)size);
        p->chunk[p->nchunks].va = va;
        p->chunk[p->nchunks].pa = pa;
        p->chunk[p->nchunks].bytes = size;
        p->nchunks++;
        done += size;
    }
    p->mdl = IoAllocateMdl(NULL, (ULONG)bytes, FALSE, FALSE, NULL);
    if (p->mdl == NULL ||
        (ULONG64)(USHORT)p->mdl->Size < sizeof(MDL) + (bytes >> PAGE_SHIFT) * sizeof(PFN_NUMBER))
        return -1;
    PPFN_NUMBER pfn = MmGetMdlPfnArray(p->mdl);
    ULONG64 k = 0;
    for (ULONG i = 0; i < p->nchunks; i++)
        for (ULONG64 o = 0; o < p->chunk[i].bytes; o += PAGE_SIZE)
            pfn[k++] = (PFN_NUMBER)((p->chunk[i].pa + o) >> PAGE_SHIFT);
    p->mdl->MdlFlags |= MDL_PAGES_LOCKED; /* resident RAM, never paged */
    p->kva = (PUCHAR)MmMapLockedPagesSpecifyCache(p->mdl, KernelMode, MmCached, NULL, FALSE,
                                                  NormalPagePriority | MdlMappingNoExecute);
    if (p->kva == NULL)
        return -1;
    *token = p;
    *cpu = p->kva;
    return 0;
}

static uint64_t J715PagePa(void *c, void *token, uint64_t offset)
{
    UNREFERENCED_PARAMETER(c);
    const J715_PAGES *p = (const J715_PAGES *)token;
    return (uint64_t)MmGetMdlPfnArray(p->mdl)[offset >> PAGE_SHIFT] << PAGE_SHIFT;
}

static uint8_t *J715Ram(void *c, uint64_t pa, uint64_t bytes)
{
    UNREFERENCED_PARAMETER(c);
    return J715MapPhys(pa, (SIZE_T)bytes, FALSE);
}

static void J715Order(void *c, void *p, uint64_t n)
{
    UNREFERENCED_PARAMETER(c);
    UNREFERENCED_PARAMETER(p);
    UNREFERENCED_PARAMETER(n);
    /* G16 firmware memory is coherent with the CPU caches: order the accesses only. */
    __builtin_arm_dsb(15);
}

static uint64_t J715CntVct(void)
{
    __builtin_arm_isb(15);
    return __builtin_arm_rsr64("cntvct_el0");
}
static uint64_t J715TicksPerUs(void)
{
    uint64_t f = __builtin_arm_rsr64("cntfrq_el0") / 1000000u;
    return f ? f : 24u;
}
static void J715Udelay(void *c, uint32_t us)
{
    UNREFERENCED_PARAMETER(c);
    uint64_t t0 = J715CntVct(), ticks = (uint64_t)us * J715TicksPerUs();
    while (J715CntVct() - t0 < ticks)
        __builtin_arm_yield();
}
static uint64_t J715NowUs(void *c)
{
    UNREFERENCED_PARAMETER(c);
    return J715CntVct() / J715TicksPerUs();
}
static void J715Log(void *c, const char *msg)
{
    UNREFERENCED_PARAMETER(c);
    DbgPrintEx(DPFLTR_IHVVIDEO_ID, DPFLTR_ERROR_LEVEL, "AppleAgxWddm J715: %s\n", msg);
}

static const struct agx16_platform_ops g_j715_ops = {
    .rd32 = J715Rd32, .wr32 = J715Wr32, .rd64 = J715Rd64, .wr64 = J715Wr64,
    .alloc = J715Alloc, .ram = J715Ram, .clean = J715Order, .invalidate = J715Order,
    .udelay = J715Udelay, .now_us = J715NowUs, .log = J715Log,
    /* fw_boot/send/recv NULL: agx16's own RTKit client; free NULL: kept until reboot */
    .alloc_pages = J715AllocPages, .page_pa = J715PagePa,
};

/* ---- the agx3 boot ops (windows 0 = SGX, 1 = gfx-asc) ------------------------- */

static uint64_t J715WindowBase(uint32_t window)
{
    return window == AGXW_G17_WINDOW_SGX ? J715_SGX : J715_ASC;
}
static uint32_t J715BootRead32(void *ctx, uint32_t window, uint32_t offset)
{
    return J715Rd32(ctx, J715WindowBase(window) + offset);
}
static void J715BootWrite32(void *ctx, uint32_t window, uint32_t offset, uint32_t value)
{
    J715Wr32(ctx, J715WindowBase(window) + offset, value);
}
static uint64_t J715BootRead64(void *ctx, uint32_t window, uint32_t offset)
{
    return J715Rd64(ctx, J715WindowBase(window) + offset);
}
static void J715BootWrite64(void *ctx, uint32_t window, uint32_t offset, uint64_t value)
{
    J715Wr64(ctx, J715WindowBase(window) + offset, value);
}
static uint64_t J715Counter(void *ctx)
{
    UNREFERENCED_PARAMETER(ctx);
    return J715CntVct();
}
static void J715Barrier(void *ctx)
{
    UNREFERENCED_PARAMETER(ctx);
    __builtin_arm_dsb(15);
}
static void J715TlbiAll(void *ctx)
{
    UNREFERENCED_PARAMETER(ctx);
    __builtin_arm_dsb(15);
    __asm__ volatile("sys #0, c8, c1, #0" ::: "memory"); /* TLBI VMALLE1OS */
    __builtin_arm_dsb(15);
    __builtin_arm_isb(15);
}
/* TLBI ASIDE1OS: the GPU's UAT takes part in DVM (proven from Windows on J715). */
static void J715TlbiAsid(void *ctx, uint32_t asid)
{
    UNREFERENCED_PARAMETER(ctx);
    const uint64_t arg = (uint64_t)asid << 48;
    __builtin_arm_dsb(15);
    __asm__ volatile("sys #0, c8, c1, #2, %0" : : "r"(arg) : "memory");
    __builtin_arm_dsb(15);
    __builtin_arm_isb(15);
}
static void J715CleanPoc(void *ctx, const void *ptr, size_t len)
{
    UNREFERENCED_PARAMETER(ctx);
    UNREFERENCED_PARAMETER(ptr);
    UNREFERENCED_PARAMETER(len);
    __builtin_arm_dsb(15); /* coherent: ordering only */
}

/* ---- the G16G backend -------------------------------------------------------- */

struct j715_state {
    struct agxw_g17_boot boot;
    struct agxw_g17_boot_config config;
    struct agx16_session session;
    struct agxw_j715_probe *probe;
    /* AgxwG15RecoverDiag for J715's same-boot recovery (G4), kept with the session */
    struct agxw_g15_recover_diag recover_diag;
};

static BOOLEAN J715Zero(ULONG64 pa, SIZE_T bytes)
{
    const ULONG64 *p = (const ULONG64 *)J715MapPhys(pa, bytes, FALSE);
    if (p == NULL)
        return FALSE;
    for (SIZE_T i = 0; i < bytes / 8u; i++)
        if (p[i] != 0u)
            return FALSE;
    return TRUE;
}

static void J715Why(struct agxw_j715_probe *pr, const struct agx16_session *s)
{
    size_t n = 0;
    while (n + 1u < sizeof(pr->why) && n < sizeof(s->why) && s->why[n] != '\0') {
        pr->why[n] = s->why[n];
        n++;
    }
    pr->why[n] = '\0';
}

static int J715Run(struct agxw_g17_boot *b)
{
    /* J715 ADT /arm-io/sgx perf-states and perf-states-sram (2026-12-03). */
    static const uint32_t core_mhz[16] = {0, 338, 618, 796, 836, 928, 952, 1056,
                                          1053, 1170, 1152, 1278, 1204, 1338, 1326, 1470};
    static const uint32_t core_mv[16] = {125, 635, 645, 680, 725, 725, 785, 785,
                                         845, 845, 885, 885, 930, 930, 1005, 1005};
    static const uint32_t sram_mv[16] = {780, 780, 780, 780, 780, 780, 785, 785,
                                         845, 845, 885, 885, 930, 930, 1005, 1005};
    struct j715_state *st = (struct j715_state *)b->g16;
    struct agx16_session *s = &st->session;
    struct agxw_j715_probe *pr = st->probe;
    uint32_t ps, ctl, sts, id, word = 0;
    int rc;

    /* Power: the TVM gate, then PMGR GFX to ACTIVE (agx16test's sequence). */
    b->trace.stage = AGXW_G17_STAGE_POWER;
    ps = J715Rd32(NULL, J715_PMGR_GFX);
    pr->power_before = ps;
    b->trace.power_before[1] = ps;
    if (((ps >> 4) & 0xfu) != 0xfu) {
        J715Wr32(NULL, J715_TVM_GATE, J715Rd32(NULL, J715_TVM_GATE) | 1u);
        J715Wr32(NULL, J715_PMGR_GFX,
                 (ps & ~((1u << 10) | (1u << 12) | (1u << 28) | 0x300u | (1u << 11) | 0xfu)) | 0xfu);
        uint64_t t0 = J715NowUs(NULL);
        while (((J715Rd32(NULL, J715_PMGR_GFX) >> 4) & 0xfu) != 0xfu ||
               (J715Rd32(NULL, J715_PMGR_GFX) & (1u << 11)) != 0u)
            if (J715NowUs(NULL) - t0 > 500000u)
                return AGXW_G17_BOOT_ERR_POWER;
    }
    pr->power_after = J715Rd32(NULL, J715_PMGR_GFX);
    b->trace.power_after[1] = pr->power_after;

    /* Identity, and a firmware that nobody started yet in this boot. */
    b->trace.stage = AGXW_G17_STAGE_IDENTITY;
    ctl = J715Rd32(NULL, J715_ASC + 0x44u);
    sts = J715Rd32(NULL, J715_ASC + 0x48u);
    id = J715Rd32(NULL, J715_SGX + 0xd04000u);
    pr->asc_control = ctl;
    pr->asc_status = sts;
    pr->id_version = id;
    b->trace.id_version = id;
    b->trace.id_counts_1 = J715Rd32(NULL, J715_SGX + 0xd04010u);
    b->trace.core_masks[0] = J715Rd32(NULL, J715_SGX + 0xe01500u);
    if (id != J715_ID_VERSION)
        return AGXW_G17_BOOT_ERR_IDENTITY;
    if ((ctl & 0x10u) != 0u || (sts & 3u) != 2u ||
        !J715Zero(J715_HANDOFF, 0x4000) || !J715Zero(J715_TTBAT, 0x4000) ||
        !J715Zero(J715_TABLES, 0x40000) || !J715Zero(J715_SHARED_L2, 0x4000) ||
        !J715Zero(J715_DATA + AGX16_LOADER_TABLE_DATA_OFFSET,
                  AGX16_LOADER_RECORDS * AGX16_LOADER_STRIDE))
        return AGXW_G17_BOOT_ERR_STATE; /* another owner (agx16kmd) booted it: touch nothing */
    J715Wr32(NULL, J715_SGX + 0x1000104u, J715Rd32(NULL, J715_SGX + 0x1000104u) | 1u);
    J715Wr32(NULL, J715_SGX + 0x1000108u, J715Rd32(NULL, J715_SGX + 0x1000108u) | 1u);
    J715Wr32(NULL, J715_SGX + 0xd06030u, 6u);

    /* The agx16 session: host objects, the stopped-epoch publication, RTKit and
     * InitData to READY, the scheduling-context registration. */
    s->ops = &g_j715_ops;
    s->ctx = NULL;
    s->r.handoff = J715_HANDOFF;
    s->r.shared_l2 = J715_SHARED_L2;
    s->r.tables = J715_TABLES;
    s->r.ttbat = J715_TTBAT;
    s->r.data_pa = J715_DATA;
    s->r.data_size = J715_DATA_SIZE;
    s->r.sgx = J715_SGX;
    s->r.asc = J715_ASC;
    if (agx16_perf_from_states(core_mhz, core_mv, core_mhz, sram_mv, &s->perf) != 0)
        return AGXW_G17_BOOT_ERR_ARGUMENT;
    s->power_sample_clks = 200000;
    s->render = true;
    s->pb_heap_blocks = 64;
    /* G6: layered targets (cube maps, arrays) up to 2048 layers; pass slot 0's TPC, tilemap and PB
     * growing in 4 MiB chunks between jobs (agxw_g16_job_prepare_graphics), within agx16's caps; a
     * partial render's depth and stencil stored (G15C's rule). Untested on the Air (session 191). */
    s->room.max_layers = AGX16_MAX_LAYERS;
    s->room.grow[AGX16_SPAN_TPC] = AGX16_GROW_TPC_MAX;
    s->room.grow[AGX16_SPAN_TILEMAP] = AGX16_GROW_TILEMAP_MAX;
    s->room.grow[AGX16_SPAN_PB] = AGX16_GROW_PB_MAX;
    s->room.partial_zs_store = true;
    b->trace.stage = AGXW_G17_STAGE_UAT_PREPARE;
    rc = agx16_session_prepare(s, NULL);
    if (rc == -12 || rc == -10 || rc == -11) {
        s->render = false; /* no contiguous room for the render pools: compute only */
        rc = agx16_session_prepare(s, NULL);
    }
    pr->render = s->render ? 1u : 0u;
    if (rc == 0) {
        pr->stage = 1;
        rc = agx16_session_publish(s);
    }
    if (rc == 0) {
        pr->stage = 2;
        b->trace.stage = AGXW_G17_STAGE_RTKIT_GFX;
        /* the ASC starts here: from now on a failure or a loss stops it again */
        b->trace.cpu_started_mask = 1u;
        rc = agx16_session_ready(s);
    }
    if (rc == 0) {
        pr->stage = 3;
        b->trace.stage = AGXW_G17_STAGE_OPENINGS;
        rc = agx16_session_register(s, &word);
        pr->context_word = word;
    }
    if (rc != 0) {
        pr->agx16_rc = rc;
        J715Why(pr, s);
        b->trace.detail = (uint64_t)(int64_t)rc;
        return pr->stage < 2u ? AGXW_G17_BOOT_ERR_UAT : AGXW_G17_BOOT_ERR_PROTOCOL;
    }
    pr->stage = 4;
    return 0;
}

static int J715Poll(struct agxw_g17_boot *b)
{
    struct j715_state *st = (struct j715_state *)b->g16;
    return agx16_session_service(&st->session) < 0 ? AGXW_G17_BOOT_ERR_PROTOCOL : 0;
}

static void J715Stop(struct agxw_g17_boot *b)
{
    UNREFERENCED_PARAMETER(b);
    J715Wr32(NULL, J715_ASC + 0x44u, J715Rd32(NULL, J715_ASC + 0x44u) & ~0x10u);
}

static void J715ReadAsc(struct agxw_g17_boot *b, uint32_t *control, uint32_t *status,
                        uint32_t *power)
{
    UNREFERENCED_PARAMETER(b);
    *control = J715Rd32(NULL, J715_ASC + 0x44u);
    *status = J715Rd32(NULL, J715_ASC + 0x48u);
    *power = J715Rd32(NULL, J715_PMGR_GFX);
}

static struct agx16_session *J715Session(struct agxw_g17_boot *b)
{
    struct j715_state *st = b != NULL ? (struct j715_state *)b->g16 : NULL;
    return st != NULL ? &st->session : NULL;
}

/* The session ends without a clean stop (core/agxw_g16_boot.c calls this before every ASC
 * stop): no GPU register is read through it again, and S1 goes back into the GLOBALS
 * selectors, host memory only (agx16 refuses, writing nothing, before prepare). agx16 does the
 * same itself for the failures it finds. */
static void J715Lost(struct agxw_g17_boot *b)
{
    struct j715_state *st = b != NULL ? (struct j715_state *)b->g16 : NULL;
    if (st == NULL)
        return;
    st->session.ready = false;
    (void)agx16_session_set_pstate(&st->session, AGX16_PSTATE_BOOT);
}

static struct agxw_g15_recover_diag *J715RecoverDiag(struct agxw_g17_boot *b)
{
    struct j715_state *st = b != NULL ? (struct j715_state *)b->g16 : NULL;
    return st != NULL ? &st->recover_diag : NULL;
}

/* Same-boot recovery (G4): the handshake and phase hooks are the job backend's, on this session;
 * the session allows a recovery only on the G17R start (AgxwJ715BootRender sets it). */
static const struct agxw_g16_backend g_j715_backend = {
    J715Run, J715Poll, J715Stop, J715ReadAsc, J715Session, J715Lost,
    agxw_g16_job_backend_handshake, agxw_g16_job_backend_phase, J715RecoverDiag,
};

static const struct agxw_g17_boot_ops g_j715_boot_ops = {
    .context = NULL,
    .read32 = J715BootRead32,
    .write32 = J715BootWrite32,
    .read64 = J715BootRead64,
    .write64 = J715BootWrite64,
    .sleep_us = J715Udelay,
    .stall_us = J715Udelay,
    .counter = J715Counter,
    .barrier = J715Barrier,
    .tlbi_all = J715TlbiAll,
    .tlbi_asid = J715TlbiAsid,
    .clean_poc = J715CleanPoc,
};

static struct j715_state *g_j715; /* the one session: kept until reboot */

/* The agx3 boot config of the fixed J715 regions (the TTBAT and the handoff
 * CPU-mapped for the locked context writes) on the agx16 backend. */
static void J715FillConfig(struct agxw_g17_boot_config *c)
{
    c->regions[AGXW_G17_REGION_HANDOFF].physical = J715_HANDOFF;
    c->regions[AGXW_G17_REGION_HANDOFF].size = 0x4000u;
    c->regions[AGXW_G17_REGION_HANDOFF].cpu = J715MapPhys(J715_HANDOFF, 0x4000, FALSE);
    c->regions[AGXW_G17_REGION_TTBS].physical = J715_TTBAT;
    c->regions[AGXW_G17_REGION_TTBS].size = 0x4000u;
    c->regions[AGXW_G17_REGION_TTBS].cpu = J715MapPhys(J715_TTBAT, 0x4000, FALSE);
    c->regions[AGXW_G17_REGION_PAGETABLES].physical = J715_TABLES;
    c->regions[AGXW_G17_REGION_PAGETABLES].size = 0x40000u;
    c->regions[AGXW_G17_REGION_SHARED_L2].physical = J715_SHARED_L2;
    c->regions[AGXW_G17_REGION_SHARED_L2].size = 0x4000u;
    c->regions[AGXW_G17_REGION_DATA_GFX].physical = J715_DATA;
    c->regions[AGXW_G17_REGION_DATA_GFX].size = J715_DATA_SIZE;
    c->counter_hz = __builtin_arm_rsr64("cntfrq_el0");
    c->g16 = &g_j715_backend;
}

static void J715Report(struct agxw_j715_probe *out, struct j715_state *st, uint64_t t0)
{
    out->events = st->session.events;
    out->fwlog_lines = st->session.fwlog_lines;
    out->ring_service = st->session.ring_service;
    out->root_va = st->session.root_va;
    out->rtkit_version = st->session.rtkit.version;
    out->rtkit_endpoints[0] = st->session.rtkit.endpoints[0];
    out->rtkit_endpoints[1] = st->session.rtkit.endpoints[1];
    out->crash_buffer = st->session.rtkit.crash_buffer;
    /* GPU registers only with the GFX domain powered (an access otherwise faults the CPU) */
    if (((out->power_after >> 4) & 0xfu) == 0xfu) {
        out->gmmu_fault_info = J715Rd64(NULL, J715_SGX + 0xd8c0u);
        out->gmmu_fault_addr = J715Rd64(NULL, J715_SGX + 0xd8c8u) << 6;
    }
    out->elapsed_us = J715NowUs(NULL) - t0;
}

int AgxwJ715BootRender(struct agxw_g17_boot *boot, struct agxw_g17_boot_config *config,
                       struct agxw_j715_probe *out, const uint8_t **data_view)
{
    struct j715_state *st;
    uint64_t t0 = J715NowUs(NULL);
    uint32_t ticks = 0;
    int status;

    if (boot == NULL || config == NULL || out == NULL || data_view == NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL)
        return AGXW_G17_BOOT_ERR_ARGUMENT;
    *data_view = NULL;
    RtlZeroMemory(out, sizeof(*out));
    out->magic = AGXW_J715_PROBE_MAGIC;
    out->version = AGXW_J715_PROBE_VERSION;
    out->size = (uint32_t)sizeof(*out);
    if (g_j715 != NULL)
        return AGXW_G17_BOOT_ERR_STATE; /* one GPU session per boot */
    st = (struct j715_state *)ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*st), J715_STATE_TAG);
    if (st == NULL)
        return AGXW_G17_BOOT_ERR_ARGUMENT;
    g_j715 = st;
    st->probe = out;
    J715FillConfig(config);
    if (config->regions[AGXW_G17_REGION_HANDOFF].cpu == NULL ||
        config->regions[AGXW_G17_REGION_TTBS].cpu == NULL)
        return AGXW_G17_BOOT_ERR_UAT;
    boot->g16 = st;

    status = agxw_g17_boot_run(boot, &g_j715_boot_ops, config);
    if (status == 0) {
        /* The no-launch compute job (the timestamp carrier): the pipe proven end to
         * end before an adapter exists, and the first job's long settle taken. */
        int rc = agx16_session_compute(&st->session, AGX16_USC_WINDOW, &ticks);
        if (rc == 0) {
            out->stage = 5;
            out->compute_ticks = ticks;
        } else {
            out->agx16_rc = rc;
            J715Why(out, &st->session);
            status = AGXW_G17_BOOT_ERR_PROTOCOL;
            /* no adapter will exist: stop the firmware, keep its memory */
            agxw_g17_boot_fault(boot, status, (uint64_t)(uint32_t)rc);
        }
    }
    if (status == 0) {
        /* Later jobs: every completion sign must hold AGXW_G16_JOB_SETTLE_US (40 us), so
         * the KMD's needs_settle spin (25 polls 2 us apart) retires a finished job instead
         * of the next 250 us tick. agx16kmd keeps 100 us, its hardware value. agx16 keeps
         * its own client context 5, as under agx16kmd: AppleAgxWddm's shared context on
         * J715 is 6 (AgxwG17RenderInitialize). */
        st->session.settle_us = AGXW_G16_JOB_SETTLE_US;
        st->session.poll_us = 20;
        /* G4: a halt for recovery (FirmwareData phase 1) is answered in place from here on
         * (agxw_g16_job_recover), the snapshot recorded but not relied on (its layout is
         * unverified: recover_snapshot stays off). The carrier job above ran without it: a halt
         * there is still the boot's loss. Untested on the Air until session 189. */
        st->session.recover = true;
    }
    out->boot_status = status;
    J715Report(out, st, t0);
    if (status == 0)
        *data_view = J715MapPhys(J715_DATA, J715_DATA_SIZE, FALSE);
    return status;
}

int AgxwJ715Probe(struct agxw_j715_probe *out, struct agxw_g17_boot_trace *trace)
{
    struct j715_state *st;
    uint64_t t0 = J715NowUs(NULL);
    uint32_t ticks = 0;
    int status;

    if (out == NULL || trace == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return AGXW_G17_BOOT_ERR_ARGUMENT;
    RtlZeroMemory(out, sizeof(*out));
    out->magic = AGXW_J715_PROBE_MAGIC;
    out->version = AGXW_J715_PROBE_VERSION;
    out->size = (uint32_t)sizeof(*out);
    if (g_j715 != NULL)
        return AGXW_G17_BOOT_ERR_STATE; /* once per boot */
    st = (struct j715_state *)ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*st), J715_STATE_TAG);
    if (st == NULL)
        return AGXW_G17_BOOT_ERR_ARGUMENT;
    g_j715 = st;
    st->probe = out;

    J715FillConfig(&st->config);
    st->boot.g16 = st;

    status = agxw_g17_boot_run(&st->boot, &g_j715_boot_ops, &st->config);
    if (status == 0) {
        /* One no-launch compute job (the timestamp carrier): submission, the
         * firmware's completion stamps and retirement, end to end. */
        int rc = agx16_session_compute(&st->session, AGX16_USC_WINDOW, &ticks);
        if (rc == 0) {
            out->stage = 5;
            out->compute_ticks = ticks;
        } else {
            out->agx16_rc = rc;
            J715Why(out, &st->session);
        }
    }
    out->boot_status = status;
    J715Report(out, st, t0);
    RtlCopyMemory(trace, &st->boot.trace, sizeof(*trace));
    return status;
}
