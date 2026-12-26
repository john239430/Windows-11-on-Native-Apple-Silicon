/* SPDX-License-Identifier: MIT */
/*
 * g16cc: G16G (Apple M4, J715) compute jobs through the real WDDM 2 path of
 * AppleAgxWddm -- D3DKMT adapter, device, paging queue, GPU-VA reservations,
 * allocations mapped at fixed VAs, one virtual-addressing context, an ADM1 DMA
 * buffer holding one drm_asahi CMD_COMPUTE, a monitored fence -- then the
 * output read back and checked.
 *
 * The job comes from a .job file (windows-boot-air tools/agx16_make_job.py: the
 * USC base page, the Ioto program, the code container and the CDM stream, made
 * for a USC window at 2^40 with the program at +0x20000 and the container at
 * +0x40000). The default job, tid3p7u.job, writes 3 * tid + 7 for 64 threads at
 * the GPU VA 0x41_0000_0000, which this program maps as its output.
 *
 * Tiers, each stopping the run at its first failure:
 *   1. the carrier: agx16's no-launch stream (a CDM barrier, then terminate), the
 *      whole path with no GPU write to client memory: 10 single submits, then 8
 *      queued behind each other (the KMD's FIFO);
 *   2. the shader job: 10 single generations, each result checked, then 8 queued;
 *   3. 30 s idle (the driver's 16 ms poll services the firmware), then 5 more.
 * Every step is one line on stdout and in g16cc.log next to the program.
 * CRT-free: kernel32 only; gdi32's D3DKMT thunks are loaded at run time.
 *
 *   g16cc.exe [job-file]     exit 0 = every generation exact
 *
 * Same-boot recovery (session 189; the driver answers the firmware's halt in place and reports a
 * context fault, so only the faulting process loses its device). Each mode logs to its own file:
 *   g16cc.exe --quick [job]          tiers 1 and 2 only (the job after a trigger)     g16cc-quick.log
 *   g16cc.exe --fault-usc [job]      one carrier, then the shader job with its USC window mapped at
 *                                    0x42_0000_0000 (no bit 40) and nothing at 2^40, the 2026-12-03
 *                                    GMMU fault (the GPU reads the unmapped window)  g16cc-fault.log
 *   g16cc.exe --spin spin.job        one carrier, then a kernel that never ends (the firmware kills
 *                                    a pass that makes no progress, about 3 s)       g16cc-spin.log
 *   g16cc.exe --keepalive SECONDS [job]  shader jobs one after another for SECONDS, each checked: the
 *                                    second process that must keep running           g16cc-keepalive.log
 * A trigger's exit 0 means its device was lost, as it should be (the fence read all ones, or the
 * device refuses further work); its log gives the milliseconds from the submit to that.
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <string.h>

#include "g17tc_kmt.h"
#include "agxw_contract.h"
#include "kmd_uapi.h"

#define USC_VA UINT64_C(0x10000000000)
#define USC_BYTES UINT64_C(0x80000)
#define OUT_VA UINT64_C(0x4100000000)
#define CDM_VA UINT64_C(0x4100010000)
#define DATA_RES_BYTES UINT64_C(0x20000) /* OUT + CDM, one reservation */
#define DMA_VA UINT64_C(0x4000000000)
#define GRANULE UINT64_C(0x10000)
#define WDDM_4K UINT64_C(0x1000)
#define THREADS 64u
#define CARRIER_OFF 0x1000u /* the carrier's stream (CDM) and command (DMA) */
#define IDLE_MS 30000u
#define AFTER_IDLE 5u
#define SINGLES 10u
#define BURST 8u
#define WAIT_MS 10000u
#define USC_FAULT_VA UINT64_C(0x4200000000) /* the trigger's USC window: no bit 40 */
#define FAULT_WAIT_MS 30000u                /* past any TDR (TdrDelay 2 s + TdrDdiDelay 5 s) */
#define JOB_MAGIC 0x3631584Au
#define JOB_VERSION 1u
#define BLOB_MAX 0x4000u
#define JOB_MAX (24u + 4u * BLOB_MAX)

#define KMT_FN(name, arg) typedef kmt_status(WINAPI *pfn_##name)(arg);
KMT_FN(EnumAdapters2, struct kmt_enumadapters2 *)
KMT_FN(OpenAdapterFromLuid, struct kmt_openadapterfromluid *)
KMT_FN(CloseAdapter, const struct kmt_closeadapter *)
KMT_FN(QueryAdapterInfo, struct kmt_queryadapterinfo *)
KMT_FN(CreateDevice, struct kmt_createdevice *)
KMT_FN(DestroyDevice, const struct kmt_destroydevice *)
KMT_FN(CreatePagingQueue, struct kmt_createpagingqueue *)
KMT_FN(DestroyPagingQueue, struct kmt_destroypagingqueue *)
KMT_FN(CreateAllocation2, struct kmt_createallocation *)
KMT_FN(DestroyAllocation2, const struct kmt_destroyallocation2 *)
KMT_FN(Lock2, struct kmt_lock2 *)
KMT_FN(Unlock2, const struct kmt_unlock2 *)
KMT_FN(MakeResident, struct kmt_makeresident *)
KMT_FN(ReserveGpuVirtualAddress, struct kmt_reservegpuva *)
KMT_FN(MapGpuVirtualAddress, struct kmt_mapgpuva *)
KMT_FN(FreeGpuVirtualAddress, const struct kmt_freegpuva *)
KMT_FN(CreateContextVirtual, struct kmt_createcontextvirtual *)
KMT_FN(DestroyContext, const struct kmt_destroycontext *)
KMT_FN(SubmitCommand, const struct kmt_submitcommand *)
KMT_FN(CreateSynchronizationObject2, struct kmt_createsyncobj2 *)
KMT_FN(DestroySynchronizationObject, const struct kmt_destroysyncobj *)
KMT_FN(SignalSynchronizationObjectFromGpu, const struct kmt_signalsyncfromgpu *)
KMT_FN(WaitForSynchronizationObjectFromCpu, const struct kmt_waitsyncfromcpu *)

static struct {
    pfn_EnumAdapters2 EnumAdapters2;
    pfn_OpenAdapterFromLuid OpenAdapterFromLuid;
    pfn_CloseAdapter CloseAdapter;
    pfn_QueryAdapterInfo QueryAdapterInfo;
    pfn_CreateDevice CreateDevice;
    pfn_DestroyDevice DestroyDevice;
    pfn_CreatePagingQueue CreatePagingQueue;
    pfn_DestroyPagingQueue DestroyPagingQueue;
    pfn_CreateAllocation2 CreateAllocation2;
    pfn_DestroyAllocation2 DestroyAllocation2;
    pfn_Lock2 Lock2;
    pfn_Unlock2 Unlock2;
    pfn_MakeResident MakeResident;
    pfn_ReserveGpuVirtualAddress ReserveGpuVirtualAddress;
    pfn_MapGpuVirtualAddress MapGpuVirtualAddress;
    pfn_FreeGpuVirtualAddress FreeGpuVirtualAddress;
    pfn_CreateContextVirtual CreateContextVirtual;
    pfn_DestroyContext DestroyContext;
    pfn_SubmitCommand SubmitCommand;
    pfn_CreateSynchronizationObject2 CreateSynchronizationObject2;
    pfn_DestroySynchronizationObject DestroySynchronizationObject;
    pfn_SignalSynchronizationObjectFromGpu SignalSynchronizationObjectFromGpu;
    pfn_WaitForSynchronizationObjectFromCpu WaitForSynchronizationObjectFromCpu;
} K;

struct mem {
    const char *name;
    uint64_t va, bytes, protection, driver_protection;
    kmt_handle handle;
    uint8_t *cpu;
};

enum { M_USC, M_OUT, M_CDM, M_DMA, M_COUNT };

/* The USC window and the CDM stream are mapped read-write: the leaf agx16 proved
 * on the M4 (G16G has not run Asahi's read-only user leaf yet). The DMA buffer is
 * read only by the KMD, through the page tables. */
static struct mem g_mem[M_COUNT] = {
    {"usc", USC_VA, USC_BYTES, KMT_GPUVA_PROT_WRITE | KMT_GPUVA_PROT_EXECUTE, AGXW_VAPROT_USC, 0, 0},
    {"out", OUT_VA, GRANULE, KMT_GPUVA_PROT_WRITE, 0, 0, 0},
    {"cdm", CDM_VA, GRANULE, KMT_GPUVA_PROT_WRITE, 0, 0, 0},
    {"dma", DMA_VA, GRANULE, 0, 0, 0, 0},
};

static struct {
    HANDLE out, log;
    LARGE_INTEGER freq, start;
    kmt_handle adapter, device, queue, queue_fence, context, fence;
    const volatile uint64_t *queue_fence_cpu, *fence_cpu;
    HANDLE event;
    struct kmt_luid luid;
    int timed_out;
    uint32_t reservations; /* made in setup(), freed by teardown() */
    uint32_t dma_bytes, cdm_bytes;
} G;

static uint8_t g_job[JOB_MAX];
static int g_quiet; /* keepalive: no line per good generation */
/* room for the render mode's ranges: up to 65 read and 65 clean */
static uint64_t g_private[(sizeof(struct agxw_submit_private_v5) + 2u * 80u * sizeof(struct agxw_submit_read_range)) / 8u + 1u];
static uint32_t g_private_bytes;
static char g_line[512];
static WCHAR g_dir[512], g_path[600];

/* ---- output -------------------------------------------------------------- */

static uint64_t ms(void)
{
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    return (uint64_t)(now.QuadPart - G.start.QuadPart) * 1000u / (uint64_t)G.freq.QuadPart;
}

static void put(const char *s)
{
    DWORD n = 0, w;
    while (s[n])
        n++;
    if (G.out != INVALID_HANDLE_VALUE && G.out != NULL)
        WriteFile(G.out, s, n, &w, NULL);
    if (G.log != INVALID_HANDLE_VALUE)
        WriteFile(G.log, s, n, &w, NULL);
}

/* "%s" text, "%u" decimal, "%x" hex (u64), nothing else; args are u64 */
static void say(const char *fmt, uint64_t a, uint64_t b, uint64_t c, uint64_t d, const char *s)
{
    uint64_t args[4] = {a, b, c, d};
    unsigned k = 0, o = 0;
    char t[24];
    uint64_t m = ms();
    int tn = 0;
    /* timestamp */
    do {
        t[tn++] = (char)('0' + m % 10u);
        m /= 10u;
    } while (m && tn < 20);
    g_line[o++] = '[';
    while (tn && o < sizeof(g_line) - 4)
        g_line[o++] = t[--tn];
    g_line[o++] = ' ';
    g_line[o++] = 'm';
    g_line[o++] = 's';
    g_line[o++] = ']';
    g_line[o++] = ' ';
    for (const char *f = fmt; *f && o < sizeof(g_line) - 26; f++) {
        if (*f != '%' || !f[1]) {
            g_line[o++] = *f;
            continue;
        }
        f++;
        if (*f == 's') {
            for (const char *p = s ? s : "(null)"; *p && o < sizeof(g_line) - 26; p++)
                g_line[o++] = *p;
        } else if (*f == 'u' || *f == 'x') {
            uint64_t v = k < 4 ? args[k++] : 0;
            unsigned base = *f == 'u' ? 10u : 16u;
            tn = 0;
            do {
                unsigned dgt = (unsigned)(v % base);
                t[tn++] = (char)(dgt < 10 ? '0' + dgt : 'a' + dgt - 10);
                v /= base;
            } while (v && tn < 20);
            if (base == 16u) {
                g_line[o++] = '0';
                g_line[o++] = 'x';
            }
            while (tn)
                g_line[o++] = t[--tn];
        } else {
            g_line[o++] = *f;
        }
    }
    g_line[o++] = '\r';
    g_line[o++] = '\n';
    g_line[o] = 0;
    put(g_line);
}

#define SAY0(f) say(f, 0, 0, 0, 0, NULL)
#define SAY1(f, a) say(f, (uint64_t)(a), 0, 0, 0, NULL)
#define SAY2(f, a, b) say(f, (uint64_t)(a), (uint64_t)(b), 0, 0, NULL)
#define SAY3(f, a, b, c) say(f, (uint64_t)(a), (uint64_t)(b), (uint64_t)(c), 0, NULL)
#define SAYS(f, a, s) say(f, (uint64_t)(a), 0, 0, 0, s)

static void wcopy(WCHAR *d, const WCHAR *s, size_t cap)
{
    size_t i = 0;
    for (; s[i] && i + 1 < cap; i++)
        d[i] = s[i];
    d[i] = 0;
}

static void wcat(WCHAR *d, const WCHAR *s, size_t cap)
{
    size_t i = 0, j = 0;
    while (d[i])
        i++;
    for (; s[j] && i + 1 < cap; j++)
        d[i++] = s[j];
    d[i] = 0;
}

/* ---- D3DKMT ---------------------------------------------------------------- */

static int load_d3dkmt(void)
{
    static const char *const names[] = {
        "D3DKMTEnumAdapters2", "D3DKMTOpenAdapterFromLuid", "D3DKMTCloseAdapter",
        "D3DKMTQueryAdapterInfo", "D3DKMTCreateDevice", "D3DKMTDestroyDevice",
        "D3DKMTCreatePagingQueue", "D3DKMTDestroyPagingQueue", "D3DKMTCreateAllocation2",
        "D3DKMTDestroyAllocation2", "D3DKMTLock2", "D3DKMTUnlock2", "D3DKMTMakeResident",
        "D3DKMTReserveGpuVirtualAddress", "D3DKMTMapGpuVirtualAddress",
        "D3DKMTFreeGpuVirtualAddress", "D3DKMTCreateContextVirtual", "D3DKMTDestroyContext",
        "D3DKMTSubmitCommand", "D3DKMTCreateSynchronizationObject2",
        "D3DKMTDestroySynchronizationObject", "D3DKMTSignalSynchronizationObjectFromGpu",
        "D3DKMTWaitForSynchronizationObjectFromCpu"};
    void **slot = (void **)(void *)&K;
    HMODULE gdi = LoadLibraryW(L"gdi32.dll");
    _Static_assert(sizeof(K) == sizeof(names) / sizeof(names[0]) * sizeof(void *), "D3DKMT table");
    if (gdi == NULL) {
        SAY0("FAIL gdi32.dll did not load");
        return -1;
    }
    for (unsigned i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        slot[i] = (void *)GetProcAddress(gdi, names[i]);
        if (slot[i] == NULL) {
            SAYS("FAIL %s missing", 0, names[i]);
            return -1;
        }
    }
    return 0;
}

/* The AppleAgxWddm adapter whose identity names the T8132 (chip 0x8132, G16). */
static int find_adapter(void)
{
    static struct kmt_adapterinfo list[16];
    struct kmt_enumadapters2 e;
    uint32_t found = 0;
    memset(&e, 0, sizeof(e));
    e.NumAdapters = 16;
    e.pAdapters = list;
    kmt_status st = K.EnumAdapters2(&e);
    SAY2("EnumAdapters2 %x: %u adapters", (uint32_t)st, e.NumAdapters);
    if (!KMT_SUCCESS(st))
        return -1;
    for (uint32_t i = 0; i < e.NumAdapters && i < 16; i++) {
        struct agxw_adapter_identity id;
        struct kmt_queryadapterinfo q;
        memset(&id, 0, sizeof(id));
        memset(&q, 0, sizeof(q));
        q.hAdapter = list[i].hAdapter;
        q.Type = KMT_QAITYPE_UMDRIVERPRIVATE;
        q.pPrivateDriverData = &id;
        q.PrivateDriverDataSize = sizeof(id);
        st = K.QueryAdapterInfo(&q);
        const int agxw = KMT_SUCCESS(st) && id.magic == AGXW_ADAPTER_IDENTITY_MAGIC &&
                         id.version == AGXW_ADAPTER_IDENTITY_VERSION && id.struct_size == sizeof(id);
        say("adapter %u: luid %x, identity status %x, AGXW %u", i,
            ((uint64_t)(uint32_t)list[i].AdapterLuid.HighPart << 32) | list[i].AdapterLuid.LowPart,
            (uint32_t)st, (uint64_t)agxw, NULL);
        if (agxw) {
            say("  chip %x gen %u variant %x revision %x", id.chip_id, id.gpu_generation,
                id.gpu_variant, id.gpu_revision, NULL);
            say("  contract %u, params %u bytes, submit private <= v%u, features %x",
                id.contract_version, id.params_blob_size, id.submit_private_max_version,
                id.features, NULL);
            if (id.chip_id == 0x8132u && id.gpu_generation == 16u) {
                G.luid = list[i].AdapterLuid;
                found++;
            }
        }
        struct kmt_closeadapter ca = {list[i].hAdapter};
        K.CloseAdapter(&ca);
    }
    if (found != 1) {
        SAY1("FAIL %u AppleAgxWddm T8132 adapters (need exactly one)", found);
        return -1;
    }
    struct kmt_openadapterfromluid o;
    memset(&o, 0, sizeof(o));
    o.AdapterLuid = G.luid;
    st = K.OpenAdapterFromLuid(&o);
    SAY2("OpenAdapterFromLuid %x: adapter %x", (uint32_t)st, o.hAdapter);
    if (!KMT_SUCCESS(st))
        return -1;
    G.adapter = o.hAdapter;
    return 0;
}

static int wait_paging(uint64_t value, const char *what)
{
    struct kmt_waitsyncfromcpu w;
    if (value == 0 || (G.queue_fence_cpu != NULL && *G.queue_fence_cpu >= value))
        return 0;
    memset(&w, 0, sizeof(w));
    w.hDevice = G.device;
    w.ObjectCount = 1;
    w.ObjectHandleArray = &G.queue_fence;
    w.FenceValueArray = &value;
    w.hAsyncEvent = G.event;
    ResetEvent(G.event);
    kmt_status st = K.WaitForSynchronizationObjectFromCpu(&w);
    DWORD r = KMT_SUCCESS(st) ? WaitForSingleObject(G.event, WAIT_MS) : WAIT_FAILED;
    say("paging fence %u: wait %x, %s", value, (uint32_t)st, 0, 0,
        r == WAIT_OBJECT_0 ? "signalled" : r == WAIT_TIMEOUT ? "TIMEOUT" : "error");
    if (r != WAIT_OBJECT_0)
        SAYS("FAIL the paging fence after %s", 0, what);
    return r == WAIT_OBJECT_0 ? 0 : -1;
}

static int setup_device(void)
{
    kmt_status st;
    struct kmt_createdevice cd;
    memset(&cd, 0, sizeof(cd));
    cd.u.hAdapter = G.adapter;
    st = K.CreateDevice(&cd);
    SAY2("CreateDevice %x: device %x", (uint32_t)st, cd.hDevice);
    if (!KMT_SUCCESS(st))
        return -1;
    G.device = cd.hDevice;
    struct kmt_createpagingqueue pq;
    memset(&pq, 0, sizeof(pq));
    pq.hDevice = G.device;
    st = K.CreatePagingQueue(&pq);
    SAY2("CreatePagingQueue %x: queue %x", (uint32_t)st, pq.hPagingQueue);
    if (!KMT_SUCCESS(st))
        return -1;
    G.queue = pq.hPagingQueue;
    G.queue_fence = pq.hSyncObject;
    G.queue_fence_cpu = (const volatile uint64_t *)pq.FenceValueCPUVirtualAddress;
    G.event = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (G.event == NULL)
        return -1;
    return 0;
}

static int setup(void)
{
    kmt_status st;
    uint64_t fence = 0;
    if (setup_device())
        return -1;

    /* reservations at exact bases: the USC window, OUT+CDM, the DMA buffer */
    const uint64_t res[3][2] = {{g_mem[M_USC].va, USC_BYTES}, {OUT_VA, DATA_RES_BYTES}, {DMA_VA, GRANULE}};
    for (int i = 0; i < 3; i++) {
        struct kmt_reservegpuva r;
        memset(&r, 0, sizeof(r));
        r.u0.hPagingQueue = G.queue;
        r.BaseAddress = res[i][0];
        r.MinimumAddress = res[i][0];
        r.MaximumAddress = res[i][0] + res[i][1];
        r.Size = res[i][1];
        r.u1.ReservationType = KMT_GPUVA_RESERVE_NO_ACCESS;
        st = K.ReserveGpuVirtualAddress(&r);
        say("ReserveGpuVirtualAddress %x..+%x: %x, at %x", res[i][0], res[i][1], (uint32_t)st,
            r.VirtualAddress, NULL);
        if (KMT_SUCCESS(st))
            G.reservations = (uint32_t)i + 1u;
        if (!KMT_SUCCESS(st) || r.VirtualAddress != res[i][0])
            return -1;
        if (r.u3.PagingFenceValue > fence)
            fence = r.u3.PagingFenceValue;
    }
    if (wait_paging(fence, "reservations"))
        return -1;

    kmt_handle handles[M_COUNT];
    for (int i = 0; i < M_COUNT; i++) {
        struct mem *m = &g_mem[i];
        struct agxw_alloc_private priv;
        struct kmt_allocationinfo2 info;
        struct kmt_createallocation c;
        memset(&priv, 0, sizeof(priv));
        priv.version = AGXW_ALLOC_PRIVATE_VERSION;
        priv.struct_size = (uint32_t)sizeof(priv);
        priv.size = m->bytes;
        priv.flags = 0; /* write-combined, CPU-visible, not shareable */
        priv.align_log2 = 16;
        memset(&info, 0, sizeof(info));
        info.pPrivateDriverData = &priv;
        info.PrivateDriverDataSize = sizeof(priv);
        memset(&c, 0, sizeof(c));
        c.hDevice = G.device;
        c.NumAllocations = 1;
        c.u1.pAllocationInfo2 = &info;
        st = K.CreateAllocation2(&c);
        say("CreateAllocation2 %s %x bytes: %x, allocation %x", m->bytes, (uint32_t)st,
            info.hAllocation, 0, m->name);
        if (!KMT_SUCCESS(st))
            return -1;
        m->handle = info.hAllocation;
        handles[i] = m->handle;
    }
    struct kmt_makeresident mr;
    memset(&mr, 0, sizeof(mr));
    mr.hPagingQueue = G.queue;
    mr.NumAllocations = M_COUNT;
    mr.AllocationList = handles;
    st = K.MakeResident(&mr);
    SAY2("MakeResident %x: paging fence %u", (uint32_t)st, mr.PagingFenceValue);
    if (!KMT_SUCCESS(st) || wait_paging(mr.PagingFenceValue, "residency"))
        return -1;
    for (int i = 0; i < M_COUNT; i++) {
        struct kmt_lock2 l;
        memset(&l, 0, sizeof(l));
        l.hDevice = G.device;
        l.hAllocation = g_mem[i].handle;
        st = K.Lock2(&l);
        if (!KMT_SUCCESS(st) || l.pData == NULL) {
            SAYS("FAIL Lock2 %s: %x", (uint32_t)st, g_mem[i].name);
            return -1;
        }
        g_mem[i].cpu = (uint8_t *)l.pData;
        memset(g_mem[i].cpu, i == M_OUT ? 0xa5 : 0, (size_t)g_mem[i].bytes);
    }
    return 0;
}

/* The job's four blobs into the USC window and the CDM allocation, and the ADM1
 * buffer: header, then one CMD_COMPUTE (the 128-byte drm_asahi form). */
static int load_job(const WCHAR *path)
{
    HANDLE f = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    DWORD got = 0;
    if (f == INVALID_HANDLE_VALUE) {
        SAY1("FAIL the job file did not open (%u)", GetLastError());
        return -1;
    }
    BOOL ok = ReadFile(f, g_job, sizeof(g_job), &got, NULL);
    CloseHandle(f);
    const uint32_t *h = (const uint32_t *)g_job;
    if (!ok || got < 24u || h[0] != JOB_MAGIC || h[1] != JOB_VERSION) {
        SAY1("FAIL not an agx16 job file (%u bytes)", got);
        return -1;
    }
    uint32_t len[4], off = 24u;
    for (int i = 0; i < 4; i++) {
        len[i] = h[2 + i];
        if (len[i] == 0 || len[i] > BLOB_MAX || off + len[i] > got) {
            SAY2("FAIL blob %u of %u bytes does not fit", i, len[i]);
            return -1;
        }
        off += len[i];
    }
    const uint8_t *b = g_job + 24u;
    memcpy(g_mem[M_USC].cpu + 0x00000, b, len[0]);  /* USC base page at the window */
    b += len[0];
    memcpy(g_mem[M_USC].cpu + 0x20000, b, len[1]);  /* Ioto program */
    b += len[1];
    memcpy(g_mem[M_USC].cpu + 0x40000, b, len[2]);  /* code container */
    b += len[2];
    memcpy(g_mem[M_CDM].cpu, b, len[3]);            /* CDM stream */
    G.cdm_bytes = len[3];
    say("job: usc base page %u, ioto %u, container %u, cdm stream %u bytes", len[0], len[1],
        len[2], len[3], NULL);

    struct agxw_dma_header dh;
    struct ntasi_kmd_uapi_cmd_header ch;
    /* drm_asahi_cmd_compute as Mesa sends it: 128 bytes, the control stream's
     * base at +8 and end at +16, everything else 0 (no samplers, helper or
     * timestamps); the KMD zero-extends it */
    uint8_t cc[128];
    const uint32_t payload = (uint32_t)sizeof(cc);
    const uint64_t base = CDM_VA, end = CDM_VA + len[3];
    memset(cc, 0, sizeof(cc));
    memcpy(cc + 8, &base, 8);
    memcpy(cc + 16, &end, 8);
    ch.cmd_type = NTASI_KMD_UAPI_CMD_COMPUTE;
    ch.size = (uint16_t)payload;
    ch.vdm_barrier = NTASI_KMD_UAPI_BARRIER_NONE;
    ch.cdm_barrier = NTASI_KMD_UAPI_BARRIER_NONE;
    dh.magic = AGXW_DMA_MAGIC;
    dh.header_size = (uint32_t)sizeof(dh);
    dh.cmdbuf_size = (uint32_t)sizeof(ch) + payload;
    dh.reserved = 0;
    memcpy(g_mem[M_DMA].cpu, &dh, sizeof(dh));
    memcpy(g_mem[M_DMA].cpu + sizeof(dh), &ch, sizeof(ch));
    memcpy(g_mem[M_DMA].cpu + sizeof(dh) + sizeof(ch), cc, payload);
    G.dma_bytes = (uint32_t)sizeof(dh) + dh.cmdbuf_size;

    /* the carrier: agx16_cdm_barrier(5) = 0x60001560, then AGX16_CDM_TERMINATE */
    const uint32_t carrier[2] = {0x60001560u, 0x40000000u};
    const uint64_t cbase = CDM_VA + CARRIER_OFF, cend = cbase + sizeof(carrier);
    memcpy(g_mem[M_CDM].cpu + CARRIER_OFF, carrier, sizeof(carrier));
    memset(cc, 0, sizeof(cc));
    memcpy(cc + 8, &cbase, 8);
    memcpy(cc + 16, &cend, 8);
    memcpy(g_mem[M_DMA].cpu + CARRIER_OFF, &dh, sizeof(dh));
    memcpy(g_mem[M_DMA].cpu + CARRIER_OFF + sizeof(dh), &ch, sizeof(ch));
    memcpy(g_mem[M_DMA].cpu + CARRIER_OFF + sizeof(dh) + sizeof(ch), cc, payload);
    FlushProcessWriteBuffers();
    return 0;
}

static int map_all(void)
{
    uint64_t fence = 0;
    for (int i = 0; i < M_COUNT; i++) {
        struct mem *m = &g_mem[i];
        struct kmt_mapgpuva mp;
        memset(&mp, 0, sizeof(mp));
        mp.hPagingQueue = G.queue;
        mp.BaseAddress = m->va;
        mp.MinimumAddress = m->va;
        mp.MaximumAddress = m->va + m->bytes;
        mp.hAllocation = m->handle;
        mp.SizeInPages = m->bytes / WDDM_4K;
        mp.Protection = m->protection;
        mp.DriverProtection = m->driver_protection;
        kmt_status st = K.MapGpuVirtualAddress(&mp);
        say("MapGpuVirtualAddress %s at %x: %x, at %x", m->va, (uint32_t)st, mp.VirtualAddress, 0,
            m->name);
        if (!KMT_SUCCESS(st) || mp.VirtualAddress != m->va)
            return -1;
        if (mp.PagingFenceValue > fence)
            fence = mp.PagingFenceValue;
    }
    return wait_paging(fence, "mappings");
}

static int make_context(void)
{
    struct agxw_context_private cp;
    struct kmt_createcontextvirtual cc;
    memset(&cp, 0, sizeof(cp));
    cp.version = AGXW_CONTEXT_PRIVATE_VERSION;
    cp.struct_size = (uint32_t)sizeof(cp);
    cp.priority = AGXW_PRIORITY_MEDIUM;
    cp.usc_exec_base = USC_VA;
    memset(&cc, 0, sizeof(cc));
    cc.hDevice = G.device;
    cc.NodeOrdinal = AGXW_NODE_3D;
    cc.EngineAffinity = 1;
    cc.pPrivateDriverData = &cp;
    cc.PrivateDriverDataSize = sizeof(cp);
    kmt_status st = K.CreateContextVirtual(&cc);
    SAY2("CreateContextVirtual %x: context %x", (uint32_t)st, cc.hContext);
    if (!KMT_SUCCESS(st))
        return -1;
    G.context = cc.hContext;
    struct kmt_createsyncobj2 so;
    memset(&so, 0, sizeof(so));
    so.hDevice = G.device;
    so.Info.Type = KMT_SYNC_MONITORED_FENCE;
    st = K.CreateSynchronizationObject2(&so);
    SAY2("CreateSynchronizationObject2 %x: fence %x", (uint32_t)st, so.hSyncObject);
    if (!KMT_SUCCESS(st))
        return -1;
    G.fence = so.hSyncObject;
    G.fence_cpu = (const volatile uint64_t *)so.Info.u.MonitoredFence.FenceValueCPUVirtualAddress;

    /* v5: every mapping is read (and cleaned) whole; nothing else */
    struct agxw_submit_private_v5 v5;
    struct agxw_submit_read_range r[3] = {
        {DMA_VA, GRANULE}, {OUT_VA, DATA_RES_BYTES}, {g_mem[M_USC].va, USC_BYTES}};
    memset(&v5, 0, sizeof(v5));
    v5.base.version = AGXW_SUBMIT_PRIVATE_VERSION_V5;
    v5.base.struct_size = (uint32_t)sizeof(v5);
    v5.base.flags = AGXW_SUBMIT_READ_SET_COMPLETE | AGXW_SUBMIT_CLEAN_SET_COMPLETE |
                    AGXW_SUBMIT_HOST_WRITES_RELEASED;
    v5.read_range_count = 3;
    v5.clean_range_count = 3;
    uint8_t *p = (uint8_t *)g_private;
    memcpy(p, &v5, sizeof(v5));
    memcpy(p + sizeof(v5), r, sizeof(r));
    memcpy(p + sizeof(v5) + sizeof(r), r, sizeof(r));
    g_private_bytes = (uint32_t)(sizeof(v5) + 2u * sizeof(r));
    return 0;
}

static int submit(uint64_t value, int carrier)
{
    struct kmt_submitcommand sc;
    struct kmt_signalsyncfromgpu sg;
    FlushProcessWriteBuffers();
    memset(&sc, 0, sizeof(sc));
    sc.Commands = DMA_VA + (carrier ? CARRIER_OFF : 0u);
    sc.CommandLength = G.dma_bytes;
    sc.BroadcastContextCount = 1;
    sc.BroadcastContext[0] = G.context;
    sc.pPrivateDriverData = g_private;
    sc.PrivateDriverDataSize = g_private_bytes;
    kmt_status st = K.SubmitCommand(&sc);
    if (!KMT_SUCCESS(st)) {
        SAY2("FAIL SubmitCommand %x (generation %u)", (uint32_t)st, value);
        return -1;
    }
    memset(&sg, 0, sizeof(sg));
    sg.hContext = G.context;
    sg.ObjectCount = 1;
    sg.ObjectHandleArray = &G.fence;
    sg.u.MonitoredFenceValueArray = &value;
    st = K.SignalSynchronizationObjectFromGpu(&sg);
    if (!KMT_SUCCESS(st)) {
        SAY2("FAIL SignalSynchronizationObjectFromGpu %x (generation %u)", (uint32_t)st, value);
        return -1;
    }
    return 0;
}

static int wait_fence(uint64_t value, uint64_t *took)
{
    struct kmt_waitsyncfromcpu w;
    uint64_t t0 = ms();
    memset(&w, 0, sizeof(w));
    w.hDevice = G.device;
    w.ObjectCount = 1;
    w.ObjectHandleArray = &G.fence;
    w.FenceValueArray = &value;
    w.hAsyncEvent = G.event;
    ResetEvent(G.event);
    kmt_status st = K.WaitForSynchronizationObjectFromCpu(&w);
    DWORD r = KMT_SUCCESS(st) ? WaitForSingleObject(G.event, WAIT_MS) : WAIT_FAILED;
    *took = ms() - t0;
    const uint64_t now = G.fence_cpu != NULL ? *G.fence_cpu : value;
    if (r == WAIT_OBJECT_0 && now == value)
        return 0;
    G.timed_out = r == WAIT_TIMEOUT;
    /* all ones: the device was removed or reset (a TDR signals every fence to the maximum) */
    say("FAIL fence %u: wait %x, %s, fence reads %x", value, (uint32_t)st, now, 0,
        now == UINT64_MAX ? "DEVICE REMOVED/RESET (fence all ones)"
        : r == WAIT_TIMEOUT ? "TIMEOUT"
        : r == WAIT_OBJECT_0 ? "fence not the value signalled" : "error");
    return -1;
}

/* 3 * tid + 7 for the 64 threads, 0xa5 after them */
static uint32_t check(uint32_t *first_bad)
{
    const volatile uint32_t *o = (const volatile uint32_t *)g_mem[M_OUT].cpu;
    uint32_t good = 0;
    *first_bad = 0xffffffffu;
    for (uint32_t t = 0; t < THREADS; t++) {
        if (o[t] == 3u * t + 7u)
            good++;
        else if (*first_bad == 0xffffffffu)
            *first_bad = t;
    }
    for (uint32_t t = THREADS; t < THREADS + 64u; t++)
        if (o[t] != 0xa5a5a5a5u && *first_bad == 0xffffffffu)
            *first_bad = t;
    return good;
}

static void refill(void)
{
    memset(g_mem[M_OUT].cpu, 0xa5, (size_t)GRANULE);
    FlushProcessWriteBuffers();
}

static void teardown(void)
{
    if (G.timed_out) {
        SAY0("teardown skipped: a fence timed out, the GPU may still use the memory");
        return;
    }
    if (G.context) {
        struct kmt_destroycontext d = {G.context};
        SAY1("DestroyContext %x", (uint32_t)K.DestroyContext(&d));
    }
    if (G.fence) {
        struct kmt_destroysyncobj d = {G.fence};
        K.DestroySynchronizationObject(&d);
    }
    for (int i = 0; i < M_COUNT; i++) {
        if (g_mem[i].cpu) {
            struct kmt_unlock2 u = {G.device, g_mem[i].handle};
            K.Unlock2(&u);
        }
    }
    const uint64_t res[3][2] = {{g_mem[M_USC].va, USC_BYTES}, {OUT_VA, DATA_RES_BYTES}, {DMA_VA, GRANULE}};
    for (uint32_t i = 0; i < G.reservations && K.FreeGpuVirtualAddress != NULL; i++) {
        struct kmt_freegpuva f = {G.adapter, res[i][0], res[i][1]};
        K.FreeGpuVirtualAddress(&f);
    }
    kmt_handle handles[M_COUNT];
    uint32_t n = 0;
    for (int i = 0; i < M_COUNT; i++)
        if (g_mem[i].handle)
            handles[n++] = g_mem[i].handle;
    if (n) {
        struct kmt_destroyallocation2 d;
        memset(&d, 0, sizeof(d));
        d.hDevice = G.device;
        d.phAllocationList = handles;
        d.AllocationCount = n;
        SAY1("DestroyAllocation2 %x", (uint32_t)K.DestroyAllocation2(&d));
    }
    if (G.queue) {
        struct kmt_destroypagingqueue d = {G.queue};
        K.DestroyPagingQueue(&d);
    }
    if (G.device) {
        struct kmt_destroydevice d = {G.device};
        SAY1("DestroyDevice %x", (uint32_t)K.DestroyDevice(&d));
    }
    if (G.adapter) {
        struct kmt_closeadapter c = {G.adapter};
        K.CloseAdapter(&c);
    }
}

static int shader_gen(uint64_t g, uint64_t *total)
{
    uint64_t took;
    uint32_t bad, good;
    refill();
    if (submit(g, 0) || wait_fence(g, &took))
        return 3;
    good = check(&bad);
    *total += took;
    if (!g_quiet || good != THREADS || bad != 0xffffffffu)
        say("shader generation %u: %u/64 exact, first bad %x, %u ms", g, good, bad, took, NULL);
    if (good != THREADS || bad != 0xffffffffu) {
        const volatile uint32_t *o = (const volatile uint32_t *)g_mem[M_OUT].cpu;
        say("  out[0..3] = %x %x %x %x", o[0], o[1], o[2], o[3], NULL);
        return 4;
    }
    return 0;
}

/* ---- render mode (--render PACKAGE) ------------------------------------------------- */

#define RPKG_MAGIC UINT64_C(0x31524E4452584741) /* "AGXRNDR1" */
#define R_MAX 64u
#define R_RENDERS 10u
#define R_W 32u
#define R_H 32u

static struct {
    uint8_t *pkg;
    uint64_t len;
    uint32_t n_maps, n_back, n_vatt, n_fatt;
    uint64_t usc;
    const uint8_t *cmd, *att;
    struct { uint64_t va, size, back, off; } map[R_MAX];
    struct { uint64_t size, data, alloc; kmt_handle h; uint8_t *cpu; } back[R_MAX];
    struct { uint64_t base, size; } res[R_MAX + 1];
    uint32_t n_res;
    kmt_handle dma;
    uint8_t *dma_cpu;
    uint32_t dma_bytes;
    uint8_t *target;
} R;

static uint64_t rd64(const uint8_t *b)
{
    uint64_t v;
    memcpy(&v, b, 8);
    return v;
}

static int load_package(const WCHAR *path)
{
    HANDLE f = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    LARGE_INTEGER size;
    if (f == INVALID_HANDLE_VALUE || !GetFileSizeEx(f, &size) || size.QuadPart < 368 ||
        size.QuadPart > (64ll << 20)) {
        SAY1("FAIL the render package did not open (%u)", GetLastError());
        if (f != INVALID_HANDLE_VALUE)
            CloseHandle(f);
        return -1;
    }
    R.len = (uint64_t)size.QuadPart;
    R.pkg = (uint8_t *)HeapAlloc(GetProcessHeap(), 0, (SIZE_T)R.len);
    uint64_t got = 0;
    while (R.pkg != NULL && got < R.len) {
        DWORD n = 0, want = (DWORD)(R.len - got > 0x100000u ? 0x100000u : R.len - got);
        if (!ReadFile(f, R.pkg + got, want, &n, NULL) || n == 0)
            break;
        got += n;
    }
    CloseHandle(f);
    if (R.pkg == NULL || got != R.len || rd64(R.pkg) != RPKG_MAGIC) {
        SAY1("FAIL not a render package (%u bytes read)", got);
        return -1;
    }
    const uint64_t nm = rd64(R.pkg + 8), nb = rd64(R.pkg + 16), nv = rd64(R.pkg + 24), nf = rd64(R.pkg + 32);
    R.usc = rd64(R.pkg + 40);
    if (nm == 0 || nm > R_MAX || nb == 0 || nb > R_MAX || nv > 16 || nf == 0 || nf > 16) {
        SAY2("FAIL render package counts: %u maps, %u backings", nm, nb);
        return -1;
    }
    R.n_maps = (uint32_t)nm, R.n_back = (uint32_t)nb, R.n_vatt = (uint32_t)nv, R.n_fatt = (uint32_t)nf;
    R.cmd = R.pkg + 48;
    R.att = R.cmd + 320;
    const uint8_t *m = R.att + (nv + nf) * 24u, *b = m + nm * 32u;
    if ((uint64_t)(b + nb * 16u - R.pkg) > R.len)
        return -1;
    for (uint32_t i = 0; i < R.n_maps; i++) {
        R.map[i].va = rd64(m + 32u * i), R.map[i].size = rd64(m + 32u * i + 8);
        R.map[i].back = rd64(m + 32u * i + 16), R.map[i].off = rd64(m + 32u * i + 24);
        if (R.map[i].back >= nb || (R.map[i].va | R.map[i].size | R.map[i].off) & 0xfffu)
            return -1;
    }
    for (uint32_t i = 0; i < R.n_back; i++) {
        R.back[i].size = rd64(b + 16u * i), R.back[i].data = rd64(b + 16u * i + 8);
        if (R.back[i].size == 0 || R.back[i].data + R.back[i].size > R.len)
            return -1;
        R.back[i].alloc = (R.back[i].size + GRANULE - 1u) & ~(GRANULE - 1u);
    }
    for (uint32_t i = 0; i < R.n_maps; i++)
        if (R.map[i].off + R.map[i].size > R.back[R.map[i].back].alloc)
            return -1;
    say("render package: %u maps, %u backings, %u vertex + %u fragment attachments", nm, nb, nv, nf, NULL);
    return 0;
}

/* 64 KiB envelopes over every map (merged), and the DMA buffer's own */
static int render_reserve(void)
{
    uint64_t base[R_MAX], end[R_MAX];
    uint32_t n = 0;
    for (uint32_t i = 0; i < R.n_maps; i++) {
        uint64_t b0 = R.map[i].va & ~(GRANULE - 1u), e0 = (R.map[i].va + R.map[i].size + GRANULE - 1u) & ~(GRANULE - 1u);
        uint32_t k = n++;
        while (k > 0 && base[k - 1] > b0) {
            base[k] = base[k - 1], end[k] = end[k - 1];
            k--;
        }
        base[k] = b0, end[k] = e0;
    }
    R.n_res = 0;
    for (uint32_t i = 0; i < n; i++) {
        if (R.n_res > 0 && base[i] <= R.res[R.n_res - 1].base + R.res[R.n_res - 1].size) {
            uint64_t e = R.res[R.n_res - 1].base + R.res[R.n_res - 1].size;
            if (end[i] > e)
                R.res[R.n_res - 1].size = end[i] - R.res[R.n_res - 1].base;
            continue;
        }
        R.res[R.n_res].base = base[i], R.res[R.n_res].size = end[i] - base[i];
        R.n_res++;
    }
    for (uint32_t i = 0; i < R.n_res; i++)
        if (DMA_VA < R.res[i].base + R.res[i].size && DMA_VA + GRANULE > R.res[i].base) {
            SAY1("FAIL the package maps over the DMA buffer's VA %x", DMA_VA);
            return -1;
        }
    R.res[R.n_res].base = DMA_VA, R.res[R.n_res].size = GRANULE;
    R.n_res++;
    uint64_t fence = 0;
    for (uint32_t i = 0; i < R.n_res; i++) {
        struct kmt_reservegpuva r;
        memset(&r, 0, sizeof(r));
        r.u0.hPagingQueue = G.queue;
        r.BaseAddress = R.res[i].base;
        r.MinimumAddress = R.res[i].base;
        r.MaximumAddress = R.res[i].base + R.res[i].size;
        r.Size = R.res[i].size;
        r.u1.ReservationType = KMT_GPUVA_RESERVE_NO_ACCESS;
        kmt_status st = K.ReserveGpuVirtualAddress(&r);
        say("ReserveGpuVirtualAddress %x..+%x: %x, at %x", R.res[i].base, R.res[i].size, (uint32_t)st,
            r.VirtualAddress, NULL);
        if (KMT_SUCCESS(st))
            G.reservations = i + 1u;
        if (!KMT_SUCCESS(st) || r.VirtualAddress != R.res[i].base)
            return -1;
        if (r.u3.PagingFenceValue > fence)
            fence = r.u3.PagingFenceValue;
    }
    return wait_paging(fence, "render reservations");
}

static int render_alloc(kmt_handle *h, uint64_t bytes, uint8_t **cpu)
{
    struct agxw_alloc_private priv;
    struct kmt_allocationinfo2 info;
    struct kmt_createallocation c;
    memset(&priv, 0, sizeof(priv));
    priv.version = AGXW_ALLOC_PRIVATE_VERSION;
    priv.struct_size = (uint32_t)sizeof(priv);
    priv.size = bytes;
    priv.align_log2 = 16;
    memset(&info, 0, sizeof(info));
    info.pPrivateDriverData = &priv;
    info.PrivateDriverDataSize = sizeof(priv);
    memset(&c, 0, sizeof(c));
    c.hDevice = G.device;
    c.NumAllocations = 1;
    c.u1.pAllocationInfo2 = &info;
    kmt_status st = K.CreateAllocation2(&c);
    if (!KMT_SUCCESS(st)) {
        SAY2("FAIL CreateAllocation2 %x bytes: %x", bytes, (uint32_t)st);
        return -1;
    }
    *h = info.hAllocation;
    (void)cpu;
    return 0;
}

static int render_lock(kmt_handle h, uint8_t **cpu)
{
    struct kmt_lock2 l;
    memset(&l, 0, sizeof(l));
    l.hDevice = G.device;
    l.hAllocation = h;
    kmt_status st = K.Lock2(&l);
    if (!KMT_SUCCESS(st) || l.pData == NULL) {
        SAY1("FAIL Lock2: %x", (uint32_t)st);
        return -1;
    }
    *cpu = (uint8_t *)l.pData;
    return 0;
}

static int render_map(uint64_t va, kmt_handle h, uint64_t off, uint64_t size, uint64_t prot, uint64_t drv,
                      uint64_t *fence)
{
    struct kmt_mapgpuva mp;
    memset(&mp, 0, sizeof(mp));
    mp.hPagingQueue = G.queue;
    mp.BaseAddress = va;
    mp.MinimumAddress = va;
    mp.MaximumAddress = va + size;
    mp.hAllocation = h;
    mp.OffsetInPages = off / WDDM_4K;
    mp.SizeInPages = size / WDDM_4K;
    mp.Protection = prot;
    mp.DriverProtection = drv;
    kmt_status st = K.MapGpuVirtualAddress(&mp);
    if (!KMT_SUCCESS(st) || mp.VirtualAddress != va) {
        say("FAIL MapGpuVirtualAddress %x..+%x: %x, at %x", va, size, (uint32_t)st, mp.VirtualAddress, NULL);
        return -1;
    }
    if (mp.PagingFenceValue > *fence)
        *fence = mp.PagingFenceValue;
    return 0;
}

static int render_setup(void)
{
    kmt_handle handles[R_MAX + 1];
    uint64_t fence = 0;
    for (uint32_t i = 0; i < R.n_back; i++) {
        if (render_alloc(&R.back[i].h, R.back[i].alloc, NULL))
            return -1;
        handles[i] = R.back[i].h;
    }
    if (render_alloc(&R.dma, GRANULE, NULL))
        return -1;
    handles[R.n_back] = R.dma;
    struct kmt_makeresident mr;
    memset(&mr, 0, sizeof(mr));
    mr.hPagingQueue = G.queue;
    mr.NumAllocations = R.n_back + 1u;
    mr.AllocationList = handles;
    kmt_status st = K.MakeResident(&mr);
    SAY2("MakeResident %x: paging fence %u", (uint32_t)st, mr.PagingFenceValue);
    if (!KMT_SUCCESS(st) || wait_paging(mr.PagingFenceValue, "render residency"))
        return -1;
    for (uint32_t i = 0; i < R.n_back; i++) {
        if (render_lock(R.back[i].h, &R.back[i].cpu))
            return -1;
        memcpy(R.back[i].cpu, R.pkg + R.back[i].data, (size_t)R.back[i].size);
        if (R.back[i].alloc > R.back[i].size)
            memset(R.back[i].cpu + R.back[i].size, 0, (size_t)(R.back[i].alloc - R.back[i].size));
    }
    if (render_lock(R.dma, &R.dma_cpu))
        return -1;
    memset(R.dma_cpu, 0, (size_t)GRANULE);
    /* the target: the first fragment attachment, through the map that holds it */
    const uint64_t tp = rd64(R.att + 24u * R.n_vatt), tsz = rd64(R.att + 24u * R.n_vatt + 8);
    for (uint32_t i = 0; i < R.n_maps && R.target == NULL; i++)
        if (tp >= R.map[i].va && tp + R_W * R_H * 4u <= R.map[i].va + R.map[i].size)
            R.target = R.back[R.map[i].back].cpu + R.map[i].off + (tp - R.map[i].va);
    if (R.target == NULL || tsz < R_W * R_H * 4u) {
        SAY2("FAIL the render target %x (%u bytes) is not mapped whole", tp, tsz);
        return -1;
    }
    FlushProcessWriteBuffers();
    for (uint32_t i = 0; i < R.n_maps; i++) {
        const int usc = R.map[i].va >= R.usc && R.map[i].va < R.usc + (UINT64_C(1) << 32);
        if (render_map(R.map[i].va, R.back[R.map[i].back].h, R.map[i].off, R.map[i].size,
                       KMT_GPUVA_PROT_WRITE | (usc ? KMT_GPUVA_PROT_EXECUTE : 0u),
                       usc ? AGXW_VAPROT_USC : 0u, &fence))
            return -1;
    }
    if (render_map(DMA_VA, R.dma, 0, GRANULE, 0, 0, &fence))
        return -1;
    SAY1("%u maps in place", R.n_maps + 1u);
    return wait_paging(fence, "render mappings");
}

/* ADM1: SET_VERTEX_ATTACHMENTS (when any), SET_FRAGMENT_ATTACHMENTS, then the RENDER; and the v5
 * record: every map (merged) and the DMA buffer read and cleaned whole. */
static int render_commands(void)
{
    uint8_t *o = R.dma_cpu + sizeof(struct agxw_dma_header);
    struct ntasi_kmd_uapi_cmd_header ch;
    ch.vdm_barrier = NTASI_KMD_UAPI_BARRIER_NONE;
    ch.cdm_barrier = NTASI_KMD_UAPI_BARRIER_NONE;
    if (R.n_vatt) {
        ch.cmd_type = NTASI_KMD_UAPI_SET_VERTEX_ATTACHMENTS;
        ch.size = (uint16_t)(24u * R.n_vatt);
        memcpy(o, &ch, sizeof(ch)), o += sizeof(ch);
        memcpy(o, R.att, ch.size), o += ch.size;
    }
    ch.cmd_type = NTASI_KMD_UAPI_SET_FRAGMENT_ATTACHMENTS;
    ch.size = (uint16_t)(24u * R.n_fatt);
    memcpy(o, &ch, sizeof(ch)), o += sizeof(ch);
    memcpy(o, R.att + 24u * R.n_vatt, ch.size), o += ch.size;
    ch.cmd_type = NTASI_KMD_UAPI_CMD_RENDER;
    ch.size = 320u;
    memcpy(o, &ch, sizeof(ch)), o += sizeof(ch);
    memcpy(o, R.cmd, 320u), o += 320u;
    struct agxw_dma_header dh;
    dh.magic = AGXW_DMA_MAGIC;
    dh.header_size = (uint32_t)sizeof(dh);
    dh.cmdbuf_size = (uint32_t)(o - R.dma_cpu - sizeof(dh));
    dh.reserved = 0;
    memcpy(R.dma_cpu, &dh, sizeof(dh));
    G.dma_bytes = (uint32_t)(o - R.dma_cpu);

    /* read ranges: the maps sorted and merged, then the DMA buffer in order */
    struct agxw_submit_read_range rr[R_MAX + 1];
    uint32_t n = 0;
    for (uint32_t i = 0; i < R.n_maps; i++) {
        uint32_t k = n++;
        while (k > 0 && rr[k - 1].gpu_va > R.map[i].va) {
            rr[k] = rr[k - 1];
            k--;
        }
        rr[k].gpu_va = R.map[i].va, rr[k].length = R.map[i].size;
    }
    uint32_t m = 0;
    for (uint32_t i = 0; i < n; i++) {
        if (m > 0 && rr[i].gpu_va <= rr[m - 1].gpu_va + rr[m - 1].length) {
            uint64_t e = rr[i].gpu_va + rr[i].length;
            if (e > rr[m - 1].gpu_va + rr[m - 1].length)
                rr[m - 1].length = e - rr[m - 1].gpu_va;
            continue;
        }
        rr[m++] = rr[i];
    }
    /* the DMA buffer at its place in the order */
    uint32_t k = m++;
    while (k > 0 && rr[k - 1].gpu_va > DMA_VA) {
        rr[k] = rr[k - 1];
        k--;
    }
    rr[k].gpu_va = DMA_VA, rr[k].length = GRANULE;
    if ((sizeof(struct agxw_submit_private_v5) + 2u * m * sizeof(rr[0])) > sizeof(g_private))
        return -1;
    struct agxw_submit_private_v5 v5;
    memset(&v5, 0, sizeof(v5));
    v5.base.version = AGXW_SUBMIT_PRIVATE_VERSION_V5;
    v5.base.struct_size = (uint32_t)sizeof(v5);
    v5.base.flags = AGXW_SUBMIT_READ_SET_COMPLETE | AGXW_SUBMIT_CLEAN_SET_COMPLETE |
                    AGXW_SUBMIT_HOST_WRITES_RELEASED;
    v5.read_range_count = m;
    v5.clean_range_count = m;
    uint8_t *p = (uint8_t *)g_private;
    memcpy(p, &v5, sizeof(v5));
    memcpy(p + sizeof(v5), rr, m * sizeof(rr[0]));
    memcpy(p + sizeof(v5) + m * sizeof(rr[0]), rr, m * sizeof(rr[0]));
    g_private_bytes = (uint32_t)(sizeof(v5) + 2u * m * sizeof(rr[0]));
    say("render packet: %u bytes, %u read ranges", G.dma_bytes, m, 0, 0, NULL);
    return 0;
}

/* The expected triangle (tools/agx16_render_run.py expected_image) in half-pixel units: vertices
 * (8,56), (56,56), (32,8); a pixel (x,y) is inside when its centre (2x+1, 2y+1) is strictly
 * inside every edge; inside (255,71,13,255), outside (0,0,255,255); a channel may be off by 1. */
static uint32_t render_check(void)
{
    static const int32_t vx[3] = {8, 56, 32}, vy[3] = {56, 56, 8};
    const volatile uint8_t *img = R.target;
    uint32_t good = 0;
    for (int32_t y = 0; y < (int32_t)R_H; y++)
        for (int32_t x = 0; x < (int32_t)R_W; x++) {
            const int32_t px = 2 * x + 1, py = 2 * y + 1;
            int inside = 1;
            for (int e = 0; e < 3; e++) {
                const int32_t ax = vx[e], ay = vy[e], bx = vx[(e + 1) % 3], by = vy[(e + 1) % 3];
                /* the triangle winds negatively: the inside has negative edge values */
                if (-((bx - ax) * (py - ay) - (by - ay) * (px - ax)) <= 0)
                    inside = 0;
            }
            const uint8_t want[4] = {(uint8_t)(inside ? 255 : 0), (uint8_t)(inside ? 71 : 0),
                                     (uint8_t)(inside ? 13 : 255), 255};
            const volatile uint8_t *q = img + 4u * ((uint32_t)y * R_W + (uint32_t)x);
            int ok = 1;
            for (int c = 0; c < 4; c++) {
                const int d = (int)q[c] - (int)want[c];
                if (d > 1 || d < -1)
                    ok = 0;
            }
            good += (uint32_t)ok;
        }
    return good;
}

static int run_render(const WCHAR *pkg)
{
    uint64_t took;
    if (load_d3dkmt() || find_adapter() || setup_device() || load_package(pkg) || render_reserve() ||
        render_setup() || render_commands())
        return 2;
    struct agxw_context_private cp;
    struct kmt_createcontextvirtual cc;
    memset(&cp, 0, sizeof(cp));
    cp.version = AGXW_CONTEXT_PRIVATE_VERSION;
    cp.struct_size = (uint32_t)sizeof(cp);
    cp.priority = AGXW_PRIORITY_MEDIUM;
    cp.usc_exec_base = R.usc;
    memset(&cc, 0, sizeof(cc));
    cc.hDevice = G.device;
    cc.NodeOrdinal = AGXW_NODE_3D;
    cc.EngineAffinity = 1;
    cc.pPrivateDriverData = &cp;
    cc.PrivateDriverDataSize = sizeof(cp);
    kmt_status st = K.CreateContextVirtual(&cc);
    SAY2("CreateContextVirtual %x: context %x", (uint32_t)st, cc.hContext);
    if (!KMT_SUCCESS(st))
        return 2;
    G.context = cc.hContext;
    struct kmt_createsyncobj2 so;
    memset(&so, 0, sizeof(so));
    so.hDevice = G.device;
    so.Info.Type = KMT_SYNC_MONITORED_FENCE;
    st = K.CreateSynchronizationObject2(&so);
    if (!KMT_SUCCESS(st))
        return 2;
    G.fence = so.hSyncObject;
    G.fence_cpu = (const volatile uint64_t *)so.Info.u.MonitoredFence.FenceValueCPUVirtualAddress;
    for (uint32_t g = 1; g <= R_RENDERS; g++) {
        memset((void *)R.target, 0x5a, R_W * R_H * 4u); /* nothing left from the last render */
        FlushProcessWriteBuffers();
        if (submit(g, 0) || wait_fence(g, &took))
            return 3;
        const uint32_t good = render_check();
        say("render %u: %u/1024 pixels match the expected triangle, %u ms", g, good, took, 0, NULL);
        if (good != R_W * R_H) {
            const volatile uint8_t *q = R.target;
            say("  pixel 0 = %x, pixel 528 = %x", (uint64_t)q[0] | (uint64_t)q[1] << 8 | (uint64_t)q[2] << 16,
                (uint64_t)q[2112] | (uint64_t)q[2113] << 8 | (uint64_t)q[2114] << 16, 0, 0, NULL);
            return 4;
        }
    }
    say("RESULT: PASS: %u renders, every pixel of the 32x32 triangle right", R_RENDERS, 0, 0, 0, NULL);
    return 0;
}

static void render_teardown(void)
{
    if (G.timed_out) {
        SAY0("teardown skipped: a fence timed out, the GPU may still use the memory");
        return;
    }
    if (G.context) {
        struct kmt_destroycontext d = {G.context};
        K.DestroyContext(&d);
    }
    if (G.fence) {
        struct kmt_destroysyncobj d = {G.fence};
        K.DestroySynchronizationObject(&d);
    }
    kmt_handle handles[R_MAX + 1];
    uint32_t n = 0;
    for (uint32_t i = 0; i < R.n_back; i++)
        if (R.back[i].h) {
            if (R.back[i].cpu) {
                struct kmt_unlock2 u = {G.device, R.back[i].h};
                K.Unlock2(&u);
            }
            handles[n++] = R.back[i].h;
        }
    if (R.dma) {
        if (R.dma_cpu) {
            struct kmt_unlock2 u = {G.device, R.dma};
            K.Unlock2(&u);
        }
        handles[n++] = R.dma;
    }
    for (uint32_t i = 0; i < G.reservations && K.FreeGpuVirtualAddress != NULL; i++) {
        struct kmt_freegpuva f = {G.adapter, R.res[i].base, R.res[i].size};
        K.FreeGpuVirtualAddress(&f);
    }
    if (n) {
        struct kmt_destroyallocation2 d;
        memset(&d, 0, sizeof(d));
        d.hDevice = G.device;
        d.phAllocationList = handles;
        d.AllocationCount = n;
        K.DestroyAllocation2(&d);
    }
    if (G.queue) {
        struct kmt_destroypagingqueue d = {G.queue};
        K.DestroyPagingQueue(&d);
    }
    if (G.device) {
        struct kmt_destroydevice d = {G.device};
        K.DestroyDevice(&d);
    }
    if (G.adapter) {
        struct kmt_closeadapter c = {G.adapter};
        K.CloseAdapter(&c);
    }
}

static int run(const WCHAR *job, int quick)
{
    uint64_t took, total = 0, g = 0;
    uint32_t bad, good;
    int rc;
    if (load_d3dkmt() || find_adapter() || setup() || load_job(job) || map_all() || make_context())
        return 2;

    SAY0("tier 1: the carrier (no GPU write to client memory)");
    for (uint32_t k = 0; k < SINGLES; k++) {
        g++;
        if (submit(g, 1) || wait_fence(g, &took))
            return 3;
        say("carrier generation %u: fence in %u ms", g, took, 0, 0, NULL);
    }
    for (uint32_t k = 0; k < BURST; k++)
        if (submit(g + 1u + k, 1))
            return 3;
    g += BURST;
    if (wait_fence(g, &took))
        return 3;
    SAY3("carrier burst of 8 queued: fence reads %u (want %u) in %u ms", G.fence_cpu ? *G.fence_cpu : g, g, took);

    SAY0("tier 2: the shader job (3 * tid + 7 for 64 threads)");
    for (uint32_t k = 0; k < SINGLES; k++)
        if ((rc = shader_gen(++g, &total)) != 0)
            return rc;
    refill();
    for (uint32_t k = 0; k < BURST; k++)
        if (submit(g + 1u + k, 0))
            return 3;
    g += BURST;
    if (wait_fence(g, &took))
        return 3;
    good = check(&bad);
    say("shader burst of %u queued: fence reads %u in %u ms, %u/64 exact", BURST,
        G.fence_cpu ? *G.fence_cpu : g, took, good, NULL);
    if (good != THREADS || bad != 0xffffffffu)
        return 4;
    if (quick) {
        say("RESULT: PASS: %u fences, every shader result exact (quick: tiers 1 and 2, %u ms in single waits)",
            g, total, 0, 0, NULL);
        return 0;
    }

    SAY1("tier 3: %u ms idle, then more shader jobs", IDLE_MS);
    ResetEvent(G.event); /* the last fence wait left it set; nothing signals it now */
    WaitForSingleObject(G.event, IDLE_MS);
    for (uint32_t k = 0; k < AFTER_IDLE; k++)
        if ((rc = shader_gen(++g, &total)) != 0)
            return rc;
    say("RESULT: PASS: %u fences, every shader result exact (%u ms in single waits)", g, total, 0, 0,
        NULL);
    return 0;
}

/* ---- same-boot recovery triggers (session 189) -------------------------------------------- */

/* What became of a job the GPU must not finish (its fence `value`): 0 its device was lost (the fence
 * reads all ones, the wait is refused, or the device refuses the next submit), 5 it completed, 6 the
 * device still takes work FAULT_WAIT_MS later. *took: ms from the call. */
static int lost_device(uint64_t value, uint64_t *took)
{
    const uint64_t t0 = ms();
    uint64_t seen = 0;
    for (;;) {
        struct kmt_waitsyncfromcpu w;
        memset(&w, 0, sizeof(w));
        w.hDevice = G.device;
        w.ObjectCount = 1;
        w.ObjectHandleArray = &G.fence;
        w.FenceValueArray = &value;
        w.hAsyncEvent = G.event;
        ResetEvent(G.event);
        const kmt_status st = K.WaitForSynchronizationObjectFromCpu(&w);
        const DWORD r = KMT_SUCCESS(st) ? WaitForSingleObject(G.event, 500) : WAIT_FAILED;
        seen = G.fence_cpu != NULL ? *G.fence_cpu : 0;
        *took = ms() - t0;
        if (seen == UINT64_MAX) {
            SAY1("the fence reads all ones after %u ms: the device was lost (DEVICE REMOVED/RESET)", *took);
            return 0;
        }
        if (!KMT_SUCCESS(st)) {
            SAY2("the wait was refused (%x) after %u ms: the device was lost", (uint32_t)st, *took);
            return 0;
        }
        if (r == WAIT_OBJECT_0 && seen == value) {
            SAY1("UNEXPECTED: the job completed after %u ms", *took);
            return 5;
        }
        if (*took >= FAULT_WAIT_MS)
            break;
    }
    /* no fence signal: does the device still take work? (the carrier, one more fence) */
    struct kmt_submitcommand sc;
    memset(&sc, 0, sizeof(sc));
    sc.Commands = DMA_VA + CARRIER_OFF;
    sc.CommandLength = G.dma_bytes;
    sc.BroadcastContextCount = 1;
    sc.BroadcastContext[0] = G.context;
    sc.pPrivateDriverData = g_private;
    sc.PrivateDriverDataSize = g_private_bytes;
    const kmt_status st = K.SubmitCommand(&sc);
    if (!KMT_SUCCESS(st)) {
        say("no fence signal in %u ms (fence %x), and the device refuses work (%x): lost", *took, seen,
            (uint32_t)st, 0, NULL);
        return 0;
    }
    say("FAIL nothing in %u ms: the fence stays at %x and the device still takes work", *took, seen, 0, 0, NULL);
    return 6;
}

/* One carrier (the device works), then the trigger job, whose device must be lost: the USC window
 * mapped where it lacks bit 40 (fault_usc), or a kernel that never ends (spin.job). */
static int run_trigger(const WCHAR *job, int fault_usc)
{
    uint64_t took;
    if (fault_usc) {
        /* plain data where it lies: no USC range (the KMD's USC shadows stay out of it), not executable */
        g_mem[M_USC].va = USC_FAULT_VA;
        g_mem[M_USC].protection = KMT_GPUVA_PROT_WRITE;
        g_mem[M_USC].driver_protection = 0;
    }
    if (load_d3dkmt() || find_adapter() || setup() || load_job(job) || map_all() || make_context())
        return 2;
    if (fault_usc)
        SAY1("trigger: the USC window mapped at %x (no bit 40), nothing at 2^40 (the queue's USC base): "
             "the GPU reads an unmapped window", USC_FAULT_VA);
    else
        SAY0("trigger: a kernel that never ends (the firmware kills a pass without progress at about 3 s)");
    if (submit(1, 1) || wait_fence(1, &took))
        return 3;
    SAY1("carrier generation 1: fence in %u ms (the device works)", took);
    refill();
    if (submit(2, 0))
        return 3;
    SAY0("trigger submitted (generation 2)");
    const int rc = lost_device(2, &took);
    G.timed_out = 1; /* teardown: leave the memory to dxgkrnl, whatever the GPU did */
    if (rc == 0)
        SAY1("RESULT: PASS: the faulting job's device was lost after %u ms (this process only, if the others run on)",
             took);
    else
        SAY1("RESULT: FAIL: the faulting job's device was not lost (%u)", (uint64_t)rc);
    return rc;
}

/* The second process: shader jobs one after another for `seconds`, each checked, 20 ms apart. */
static int run_keepalive(const WCHAR *job, uint32_t seconds)
{
    uint64_t took, total = 0, g = 1;
    uint32_t n = 0;
    int rc;
    if (load_d3dkmt() || find_adapter() || setup() || load_job(job) || map_all() || make_context())
        return 2;
    if (submit(1, 1) || wait_fence(1, &took))
        return 3;
    SAY1("keepalive: %u s of shader jobs, each checked", seconds);
    g_quiet = 1;
    const uint64_t t0 = ms(), end = t0 + (uint64_t)seconds * 1000u;
    while (ms() < end) {
        if ((rc = shader_gen(++g, &total)) != 0) {
            SAY2("keepalive: job %u failed %u ms after the start", n + 1u, ms() - t0);
            say("RESULT: FAIL: keepalive lost its device or a result after %u good jobs", n, 0, 0, 0, NULL);
            return rc;
        }
        n++;
        if (n % 100u == 0u)
            SAY2("keepalive: %u jobs exact at %u ms", n, ms() - t0);
        Sleep(20);
    }
    say("RESULT: PASS: keepalive: %u shader jobs in %u s, every result exact (%u ms in waits)", n, seconds, total, 0,
        NULL);
    return 0;
}

/* `*p` starts with the option `name` (then a space or the end): consumed with the spaces after it. */
static int option(const WCHAR **p, const WCHAR *name)
{
    size_t i = 0;
    while (name[i] && (*p)[i] == name[i])
        i++;
    if (name[i] || ((*p)[i] != L' ' && (*p)[i] != 0))
        return 0;
    *p += i;
    while (**p == L' ')
        (*p)++;
    return 1;
}

void g16cc_entry(void)
{
    enum { M_RUN, M_RENDER, M_QUICK, M_FAULT, M_SPIN, M_KEEPALIVE } mode = M_RUN;
    static const WCHAR *const logs[6] = {L"g16cc.log", L"g16cc.log", L"g16cc-quick.log", L"g16cc-fault.log",
                                         L"g16cc-spin.log", L"g16cc-keepalive.log"};
    static const WCHAR *const jobs[6] = {L"tid3p7u.job", L"triangle.rpkg", L"tid3p7u.job", L"tid3p7u.job",
                                         L"spin.job", L"tid3p7u.job"};
    uint32_t seconds = 60;
    WCHAR *cmd = GetCommandLineW();
    G.out = GetStdHandle(STD_OUTPUT_HANDLE);
    G.log = INVALID_HANDLE_VALUE;
    QueryPerformanceFrequency(&G.freq);
    QueryPerformanceCounter(&G.start);
    /* the program's own folder: the log and the default job live there */
    DWORD n = GetModuleFileNameW(NULL, g_dir, sizeof(g_dir) / sizeof(g_dir[0]));
    while (n > 0 && g_dir[n - 1] != L'\\')
        n--;
    g_dir[n] = 0;
    /* arguments: an optional mode, then an optional job path (the rest of the line) */
    const WCHAR *p = cmd;
    if (*p == L'"') {
        p++;
        while (*p && *p != L'"')
            p++;
        if (*p)
            p++;
    } else {
        while (*p && *p != L' ')
            p++;
    }
    while (*p == L' ')
        p++;
    if (option(&p, L"--render"))
        mode = M_RENDER;
    else if (option(&p, L"--quick"))
        mode = M_QUICK;
    else if (option(&p, L"--fault-usc"))
        mode = M_FAULT;
    else if (option(&p, L"--spin"))
        mode = M_SPIN;
    else if (option(&p, L"--keepalive")) {
        mode = M_KEEPALIVE;
        seconds = 0;
        while (*p >= L'0' && *p <= L'9' && seconds < 100000u)
            seconds = seconds * 10u + (uint32_t)(*p++ - L'0');
        while (*p == L' ')
            p++;
        if (seconds == 0u)
            seconds = 60u;
    }
    wcopy(g_path, g_dir, 600);
    wcat(g_path, logs[mode], 600);
    G.log = CreateFileW(g_path, GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS, 0, NULL);
    SAY0("g16cc: G16G compute through AppleAgxWddm (WDDM 2, D3DKMT)");
    if (*p) {
        wcopy(g_path, p, 600);
    } else {
        wcopy(g_path, g_dir, 600);
        wcat(g_path, jobs[mode], 600);
    }
    static const char *const names[6] = {"three tiers", "one captured render, 10 times", "quick: tiers 1 and 2",
                                         "trigger: the USC window without bit 40",
                                         "trigger: a kernel that never ends", "keepalive"};
    SAYS("mode: %s", 0, names[mode]);
    int code;
    switch (mode) {
    case M_RENDER: code = run_render(g_path); break;
    case M_QUICK: code = run(g_path, 1); break;
    case M_FAULT: code = run_trigger(g_path, 1); break;
    case M_SPIN: code = run_trigger(g_path, 0); break;
    case M_KEEPALIVE: code = run_keepalive(g_path, seconds); break;
    default: code = run(g_path, 0); break;
    }
    if (code != 0 && mode != M_FAULT && mode != M_SPIN && mode != M_KEEPALIVE)
        SAY1("RESULT: FAIL (exit %u)", code);
    if (mode == M_RENDER)
        render_teardown();
    else
        teardown();
    if (G.log != INVALID_HANDLE_VALUE)
        CloseHandle(G.log);
    ExitProcess((UINT)code);
}
