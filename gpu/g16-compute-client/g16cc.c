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
static uint64_t g_private[(sizeof(struct agxw_submit_private_v5) + 6u * sizeof(struct agxw_submit_read_range)) / 8u + 1u];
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

static int setup(void)
{
    kmt_status st;
    uint64_t fence = 0;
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

    /* reservations at exact bases: the USC window, OUT+CDM, the DMA buffer */
    static const uint64_t res[3][2] = {{USC_VA, USC_BYTES}, {OUT_VA, DATA_RES_BYTES}, {DMA_VA, GRANULE}};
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
        {DMA_VA, GRANULE}, {OUT_VA, DATA_RES_BYTES}, {USC_VA, USC_BYTES}};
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
    static const uint64_t res[3][2] = {{USC_VA, USC_BYTES}, {OUT_VA, DATA_RES_BYTES}, {DMA_VA, GRANULE}};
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
    say("shader generation %u: %u/64 exact, first bad %x, %u ms", g, good, bad, took, NULL);
    if (good != THREADS || bad != 0xffffffffu) {
        const volatile uint32_t *o = (const volatile uint32_t *)g_mem[M_OUT].cpu;
        say("  out[0..3] = %x %x %x %x", o[0], o[1], o[2], o[3], NULL);
        return 4;
    }
    return 0;
}

static int run(const WCHAR *job)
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

void g16cc_entry(void)
{
    int argc = 0;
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
    wcopy(g_path, g_dir, 600);
    wcat(g_path, L"g16cc.log", 600);
    G.log = CreateFileW(g_path, GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS, 0, NULL);
    SAY0("g16cc: G16G compute through AppleAgxWddm (WDDM 2, D3DKMT)");
    /* argument: an optional job path (the first token after the program name) */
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
    if (*p) {
        wcopy(g_path, p, 600);
        argc = 1;
    } else {
        wcopy(g_path, g_dir, 600);
        wcat(g_path, L"tid3p7u.job", 600);
    }
    (void)argc;
    int code = run(g_path);
    if (code != 0)
        SAY1("RESULT: FAIL (exit %u)", code);
    teardown();
    if (G.log != INVALID_HANDLE_VALUE)
        CloseHandle(G.log);
    ExitProcess((UINT)code);
}
