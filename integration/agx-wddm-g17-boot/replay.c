/* SPDX-License-Identifier: MIT */
/*
 * Offline replay of the production J813 G17 startup core
 * (drivers/AppleAgxWddm/core/agxw_agx3_boot.c) against a model of the J813
 * SGX/PMGR registers, both ASCWrap v6 mailboxes and both 25G76 firmware
 * roles. The model enforces the public Linux ordering and protocol
 * (FAILURE-MODEL.md) and injects one failure per case. It walks the real
 * page tables the driver wrote with its own, independent walker.
 *
 * usage: replay <output-directory>
 *
 * The model is reusable: a replay that defines AGXW_G17_BOOT_MODEL_ONLY and
 * includes this file gets the model and run_case() without the startup cases
 * and main(), plus the `ext` hooks below (all NULL here).
 */
#include "agxw_agx3_boot.h"
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PAGE UINT64_C(0x4000)
#define PA_MASK UINT64_C(0x3ffffffc000)
#define VA_UPPER UINT64_C(0xfffffc0000000000)

static int checks, failures;
static void check(int ok, const char *fmt, ...)
{
    va_list ap;
    checks++;
    if (!ok)
        failures++;
    printf("%s ", ok ? "PASS" : "FAIL");
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    printf("\n");
}

/* ---- Physical memory ------------------------------------------------------------- */

struct phys
{
    uint64_t pa, size;
    uint8_t *cpu;
    int object; /* graph object id, or -1 */
};
static struct phys mem[2048];
static int nmem;
static uint64_t next_pa;
static void *page_arrays[64];
static int npage_arrays;

static uint8_t *pa_cpu(uint64_t pa)
{
    for (int i = 0; i < nmem; i++)
        if (mem[i].cpu && pa >= mem[i].pa && pa < mem[i].pa + mem[i].size)
            return mem[i].cpu + (pa - mem[i].pa);
    return NULL;
}
static int pa_object(uint64_t pa)
{
    for (int i = 0; i < nmem; i++)
        if (pa >= mem[i].pa && pa < mem[i].pa + mem[i].size)
            return mem[i].object;
    return -2;
}
static uint8_t *add_region(uint64_t pa, uint64_t size, int with_cpu)
{
    uint8_t *cpu = NULL;
    if (nmem >= (int)(sizeof(mem) / sizeof(mem[0])))
        abort();
    if (with_cpu)
    {
        if (posix_memalign((void **)&cpu, PAGE, size))
            abort();
        memset(cpu, 0, size);
    }
    mem[nmem++] = (struct phys){pa, size, cpu, -1};
    return cpu;
}
static uint64_t phys_alloc(uint64_t size, int object, uint8_t **cpu)
{
    uint64_t pa = next_pa;
    size = (size + PAGE - 1) & ~(PAGE - 1);
    next_pa += size + PAGE;
    *cpu = add_region(pa, size, 1);
    mem[nmem - 1].object = object;
    return pa;
}
static void reset_memory(void)
{
    for (int i = 0; i < nmem; i++)
        free(mem[i].cpu);
    for (int i = 0; i < npage_arrays; i++)
        free(page_arrays[i]);
    npage_arrays = 0;
    nmem = 0;
    next_pa = UINT64_C(0x10100000000);
}
static uint64_t ld64(const uint8_t *p, size_t o)
{
    uint64_t v;
    memcpy(&v, p + o, 8);
    return v;
}
static void st64(uint8_t *p, size_t o, uint64_t v)
{
    memcpy(p + o, &v, 8);
}
static uint32_t ld32(const uint8_t *p, size_t o)
{
    uint32_t v;
    memcpy(&v, p + o, 4);
    return v;
}
static void st32(uint8_t *p, size_t o, uint32_t v)
{
    memcpy(p + o, &v, 4);
}

/* Independent 42/42 three-level walker (public pgtable.rs layout). */
static int walk(uint64_t root, uint64_t va, uint64_t *pa, uint64_t *pte)
{
    uint64_t idx[3] = {(va >> 36) & 0x3f, (va >> 25) & 0x7ff, (va >> 14) & 0x7ff};
    uint64_t table = root;
    for (int level = 0; level < 3; level++)
    {
        uint8_t *t = pa_cpu(table);
        uint64_t e;
        if (!t)
            return -1;
        e = ld64(t, idx[level] * 8);
        if ((e & 1) == 0)
            return -2;
        if (level < 2)
        {
            if ((e & 3) != 3)
                return -3;
            table = e & PA_MASK;
        }
        else
        {
            *pte = e;
            *pa = (e & PA_MASK) | (va & (PAGE - 1));
        }
    }
    return 0;
}

/* ---- Fixed J813 regions (plausible ADT placement) --------------------------------- */
#define PA_PAGETABLES UINT64_C(0x103fff30000)
#define PA_SHARED_L2 UINT64_C(0x103fff74000)
#define PA_HANDOFF UINT64_C(0x103fff78000)
#define PA_TTBS UINT64_C(0x103fff7c000)
#define PA_DATA_GFX UINT64_C(0x1000248c000)
#define PA_DATA_GFX1 UINT64_C(0x100025c0000)

/* ---- Hardware and firmware model --------------------------------------------------- */

/* Extension points for replays built on this model. Not reset by run_case. */
static struct
{
    /* An EP 0x21 message the startup model does not know; return 1 if handled. */
    int (*control)(int role, uint64_t message);
    void (*tick)(void);
    void (*sleep)(uint32_t us);
    /* Busy-wait steps (stall_us), counted apart from sleeps; NULL = treat as a sleep. */
    void (*stall)(uint32_t us);
    void (*tlbi)(void);
    /* Nonzero: role's outbound FIFO reports full. */
    int (*a2i_full)(int role);
} ext;

/* Model clock (stage B, waits design section 5). Time mode (the default):
 * every sleep and stall advances the clock by its requested length times
 * num/den, and each counter read costs read_ps picoseconds, so a wait that
 * counts iterations and a wait that reads the clock give different results
 * when an iteration gets cheaper. Count mode: one 1 us tick per sleep or
 * stall call whatever its length, exactly as before stage B; kept only to
 * compare the happy path byte for byte with the pre-stage-B receipts.
 * Frozen: the counter never advances (the iteration backstop must fire).
 * The firmware model's countdowns run per call in every mode. Not reset by
 * run_case. */
static struct
{
    int count_mode, frozen;
    uint64_t num, den, read_ps;
} vclock = {0, 0, 1, 1, 0};
/* COUNTER-RATE-FAILURES.md: the counter's real rate (24 MHz on earlier Apple
 * silicon, 1 GHz on this J813) and what the KMD's self-check measured;
 * run_case hands the admit both. 0 measured = the KMD did not measure. */
static uint64_t model_hz = UINT64_C(24000000), model_measured_hz = UINT64_C(24000000);
/* The counter's value at model time 0 (uptime before the boot), and one
 * self-check window whose counter delta runs `model_stolen_x` times fast (a
 * long hypervisor exit inside that window; 0 = none). */
static uint64_t model_counter_base, model_stolen_x;
static uint32_t model_stolen_window;

struct knobs
{
    int cpu_busy_after_stop, other_queue_selected, gpc_nonzero;
    int gfx_off, power_stuck, bad_family, bad_cores, bad_boot_control, hello_bad,
        hello_silent, ap_bad, ack_bad, crash_initdata, recovery, corrupt_cursor,
        root_change, root2_absent, a2i_stuck, openings_stuck, idle_stuck, dma_fail,
        lock_fw_stuck, data_size_bad, lower_dirty, trace_flags_bad, noise, perf_no_boost,
        perf_policy_bad;
    /* Stage B: the IOP or AP power reply never comes; the firmware holds the
     * handoff turn as well as its lock; CNTFRQ is not 24 MHz. */
    int iop_silent, ap_silent, lock_turn_stuck, counter_hz_bad;
};

#define QCAP 32
struct queue
{
    uint64_t m[256];
    uint8_t ep[256];
    int head, count;
};
struct fw
{
    int started, hello_replied, epmap_done, ap_on, crash_req_sent, crash_echoed, doorbell,
        acked, ack_countdown, opened, idle, syslog_buf, stopped_run, stopped_bit5;
    uint64_t crash_req;
    uint32_t started_eps;
};
static struct
{
    struct knobs k;
    uint32_t pwr[2];
    /* Items P1-P2: the controller words as each role's initdata doorbell saw them. */
    uint32_t perf_seen[2][4];
    int pwr_countdown[2];
    uint32_t boot_control, gating, cpu[2];
    struct queue i2a[2];
    struct fw fw[2];
    uint64_t send0[2];
    uint64_t vtime;
    /* Stage B: picoseconds of model time, and the calls that spent it. */
    uint64_t vps, sleeps, stalls, counter_reads;
    int violations;
    char order[128][24];
    int norder;
    int tlbi, adopt_done;
    int stop_order[4], nstop;
    int graph_frees, table_frees;
    uint8_t *pagetables, *ttbs, *handoff, *shared_l2;
    FILE *transcript;
} m;

static void violation(const char *fmt, ...)
{
    va_list ap;
    m.violations++;
    printf("VIOLATION ");
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    printf("\n");
}
static void note(const char *e)
{
    if (m.norder < 128)
        snprintf(m.order[m.norder++], 24, "%s", e);
}
static int powered(void)
{
    return ((m.pwr[0] >> 4) & 0xf) == 0xf && ((m.pwr[1] >> 4) & 0xf) == 0xf;
}
static void push(int role, uint8_t ep, uint64_t msg)
{
    struct queue *q = &m.i2a[role];
    if (q->count >= 256)
        abort();
    q->m[(q->head + q->count) % 256] = msg;
    q->ep[(q->head + q->count) % 256] = ep;
    q->count++;
    if (m.transcript)
        fprintf(m.transcript, "fw%d -> ep %02x %016llx\n", role, ep, (unsigned long long)msg);
}

static uint64_t ttb(int slot, int upper)
{
    return ld64(m.ttbs, (size_t)slot * 16 + (upper ? 8 : 0)) & PA_MASK;
}
static uint8_t *fw_va(uint64_t va)
{
    uint64_t pa, pte;
    if (walk(ttb(0, va >= VA_UPPER), va, &pa, &pte))
        return NULL;
    return pa_cpu(pa);
}
#define PRIVATE_VA UINT64_C(0xfffffc2000020000)
#define SHARED_VA UINT64_C(0xfffffc20c0788000)

static void set_counters(int role, uint32_t a, uint32_t b, uint32_t c)
{
    static const uint32_t off[2][3] = {{0x300, 0x310, 0x320}, {0x1773c0, 0x1773d0, 0x1773e0}};
    uint8_t *p = fw_va(PRIVATE_VA);
    uint32_t v[3] = {a, b, c};
    if (!p)
    {
        violation("private object not mapped for firmware");
        return;
    }
    for (int i = 0; i < 3; i++)
        st32(p, off[role][i], v[i]);
}
static void report(int role, int channel, uint32_t type)
{
    static const uint32_t status[2] = {0xee40, 0xc3100};
    static const uint32_t cursor[2] = {0x40, 0x240}, records[2] = {0x2c0, 0xa6ac0},
                          capacity[2] = {256, 512};
    uint8_t *p = fw_va(PRIVATE_VA);
    uint32_t prod;
    if (!p)
        return;
    prod = ld32(p, status[role] + cursor[channel] + 0x20);
    st32(p, status[role] + records[channel] + prod * 0x48, type);
    st32(p, status[role] + cursor[channel] + 0x20, (prod + 1) % capacity[channel]);
}

static void tick(void)
{
    m.vtime++;
    for (int i = 0; i < 2; i++)
        if (m.pwr_countdown[i] > 0 && --m.pwr_countdown[i] == 0)
            m.pwr[i] = (m.pwr[i] & ~0xf0u) | ((m.pwr[i] & 0xf) << 4);
    for (int r = 0; r < 2; r++)
        if (m.fw[r].ack_countdown > 0 && --m.fw[r].ack_countdown == 0)
        {
            if (m.k.crash_initdata && r == 1)
                push(r, 1, m.fw[r].crash_req); /* second request = crash */
            else
            {
                push(r, 0x20, m.k.ack_bad ? UINT64_C(0x0009000000000001)
                                          : UINT64_C(0x0009000000000000));
                m.fw[r].acked = !m.k.ack_bad;
            }
            if (r == 1)
            {
                report(1, 1, 7); /* trace channel traffic */
                report(1, 1, 8);
            }
        }
    if (ext.tick)
        ext.tick();
}

static void fw_boot_writes(int role)
{
    /* Measured on J813 (boot 55): all three root entries are zero before
     * start; each role publishes entries 0 and 1 and the kernel-window entry
     * 2 (-> gfx-shared-l2-region, with attribute bits) while it boots. */
    uint8_t *root = m.pagetables + (role ? 0x40000 : 0);
    st64(root, 0, (PA_PAGETABLES + (role ? 0x44000 : 0x4000)) | 0x403);
    st64(root, 8, (PA_PAGETABLES + (role ? 0x50000 : 0x10000)) | UINT64_C(0x04200000000004cb));
    if (!m.k.root2_absent)
        st64(root, 16, PA_SHARED_L2 | UINT64_C(0x00200000000004cb));
}

static void fw_receive(int r, uint8_t ep, uint64_t msg)
{
    struct fw *f = &m.fw[r];
    uint32_t type = (uint32_t)((msg >> 52) & 0xff);
    char e[24];
    if (m.transcript)
        fprintf(m.transcript, "ap  -> fw%d ep %02x %016llx\n", r, ep, (unsigned long long)msg);
    if (!f->started || f->stopped_run)
        violation("message to a stopped role %d", r);
    if (ep == 0)
    {
        if (type == 2)
        {
            if (msg != UINT64_C(0x00200000000c000c))
                violation("HELLO_REPLY %llx", (unsigned long long)msg);
            f->hello_replied = 1;
            push(r, 0, UINT64_C(0x0080000100000003)); /* base 1: EPs 0x20, 0x21 */
            push(r, 0, UINT64_C(0x0088000000000000) | (1u << 0) | (1u << 1) | (1u << 2) |
                           (1u << 3) | (1u << 4) | (1u << 7) | (1u << 8) | (1u << 0xa));
        }
        else if (type == 8)
        {
            uint64_t base = (msg >> 32) & 7;
            int last = (msg >> 51) & 1;
            if ((msg & ~(UINT64_C(0x00800007ffffffff) | (UINT64_C(1) << 51))) != 0 ||
                (!last && (msg & 1) == 0))
                violation("EPMAP_REPLY %llx", (unsigned long long)msg);
            if (last)
            {
                if (base != 0)
                    violation("LAST on wrong base");
                f->epmap_done = 1;
                if (!m.k.iop_silent)
                    push(r, 0, UINT64_C(0x0070000000000020)); /* IOP power ACK: ON */
            }
        }
        else if (type == 5)
        {
            uint32_t sep = (uint32_t)((msg >> 32) & 0xff);
            if ((msg & 2) == 0 || (msg & ~(UINT64_C(0x00500000000000ff) << 0) &
                                   ~(UINT64_C(0xff) << 32)) != 0)
                violation("STARTEP form %llx", (unsigned long long)msg);
            if (sep < 32)
                f->started_eps |= 1u << sep;
            if (sep == 7)
                violation("coreanalytics started");
            if (sep >= 0x20 && !f->ap_on)
                violation("app endpoint before AP power on");
            if (sep == 1)
            {
                uint64_t view = ((r ? PA_DATA_GFX1 : PA_DATA_GFX) + 0xa0000) &
                                ((UINT64_C(1) << 40) - 1);
                uint64_t pa = 0, pte = 0;
                if (walk(ttb(0, 0), view, &pa, &pte) ||
                    pa != (r ? PA_DATA_GFX1 : PA_DATA_GFX) + 0xa0000 ||
                    (pte & ~PA_MASK) != UINT64_C(0x00C0000000000C4B))
                    violation("crash view not mapped as PROT_FW_SHARED_RW");
                if (walk(ttb(1, 0), view + 0x4000, &pa, &pte) ||
                    ld64(m.ttbs, 16) != (ld64(m.ttbs, 0) | (UINT64_C(1) << 48)))
                    violation("alias context missing");
                /* As measured: the full DATA + 0xa0000 address, not the view. */
                f->crash_req = (UINT64_C(1) << 52) | (UINT64_C(8) << 44) |
                               ((r ? PA_DATA_GFX1 : PA_DATA_GFX) + 0xa0000);
                f->crash_req_sent = 1;
                push(r, 1, f->crash_req);
            }
            if (sep == 2)
            {
                push(r, 2, UINT64_C(0x0080000000000000) | 0x40000001u); /* INIT */
                push(r, 2, (UINT64_C(1) << 52) | (UINT64_C(4) << 44));    /* buffer, no iova */
                push(r, 2, UINT64_C(0x0050000000000123));                 /* LOG */
            }
            if (sep == 4)
                push(r, 4, UINT64_C(0x0080000000000042)); /* must be echoed */
            if (sep == 8)
                push(r, 8, UINT64_C(0x0200000000000077)); /* LOG: not acked on T8142 */
            if (sep == 3 && m.k.noise)
            {
                push(r, 3, 0x1234);
                push(r, 0, UINT64_C(0x0030000000000000)); /* unknown mgmt type */
            }
        }
        else if (type == 0xb)
        {
            if ((msg & 0xffff) != 0x20)
                violation("AP power state %llx", (unsigned long long)msg);
            f->ap_on = 1;
            fw_boot_writes(r);
            if (!m.k.ap_silent)
                push(r, 0, UINT64_C(0x00b0000000000000) | (m.k.ap_bad ? 0x10 : 0x20));
        }
        else
            violation("unexpected management type %u", type);
        return;
    }
    if (ep == 1)
    {
        if (msg != f->crash_req)
            violation("crash log not echoed unchanged");
        f->crash_echoed = 1;
        return;
    }
    if (ep == 2)
    {
        if (((msg >> 52) & 0xff) == 1)
        {
            uint64_t pa = msg & ((UINT64_C(1) << 44) - 1);
            if (((msg >> 44) & 0xff) != 4 || pa == 0 || !pa_cpu(pa))
                violation("syslog buffer reply %llx", (unsigned long long)msg);
            f->syslog_buf = 1;
        }
        else if (msg != UINT64_C(0x0050000000000123))
            violation("syslog LOG not echoed");
        return;
    }
    if (ep == 4)
    {
        if (msg != UINT64_C(0x0080000000000042))
            violation("ioreport not echoed");
        return;
    }
    if (ep == 8)
    {
        violation("oslog LOG acknowledged on T8142");
        return;
    }
    if (ep == 0x20)
    {
        uint64_t expected = r ? UINT64_C(0xfffffc20001b0000) : UINT64_C(0xfffffc20001a8000);
        uint64_t va = (msg & UINT64_C(0xfffffffffff)) | UINT64_C(0xfffff00000000000);
        uint64_t pa = 0, pte = 0;
        uint8_t *root = m.pagetables + (r ? 0x40000 : 0);
        snprintf(e, sizeof(e), "doorbell%d", r);
        note(e);
        if ((msg >> 48) != 0x81 || va != expected)
            violation("doorbell %llx", (unsigned long long)msg);
        if (r == 0 && !m.fw[1].acked)
            violation("GFX doorbell before GFX1 ACK");
        if ((m.gating & 6) || m.boot_control != 0x30001)
            violation("gating/boot control not ready at doorbell");
        for (int i = 3; i < 2048; i++)
            if (ld64(m.pagetables, i * 8))
            {
                violation("primary root entry %d not adopted", i);
                break;
            }
        if (ld64(root, 16) != ld64(m.pagetables, 16) || ld64(root, 16) == 0)
            violation("secondary root not mirrored");
        if (walk(PA_PAGETABLES + (r ? 0x40000 : 0), va, &pa, &pte) ||
            pa_object(pa) != (r ? AGXW_G17_SECONDARY_INITDATA : AGXW_G17_PRIMARY_INITDATA) ||
            (pte & (1u << 11)))
            violation("initdata root not reachable as a global leaf by role %d", r);
        {
            uint8_t *sh = fw_va(SHARED_VA);
            if (sh)
            {
                m.perf_seen[r][0] = ld32(sh, 0x5d68);
                m.perf_seen[r][1] = ld32(sh, 0x5d70);
                m.perf_seen[r][2] = ld32(sh, 0x5dcc);
                m.perf_seen[r][3] = ld32(sh, 0x5d74);
            }
        }
        f->doorbell = 1;
        f->ack_countdown = 3;
        return;
    }
    if (ep == 0x21)
    {
        if (msg == UINT64_C(0x0089000000000000))
        {
            snprintf(e, sizeof(e), "open%d", r);
            note(e);
            if (!m.fw[0].acked || !m.fw[1].acked)
                violation("power-transition-end before both ACKs");
            if (r == 1 && !m.fw[0].opened)
                violation("GFX1 opened before GFX");
            f->opened = 1;
            if (m.k.recovery && r == 0)
                report(0, 0, 4);
            if (m.k.corrupt_cursor && r == 0)
            {
                uint8_t *p = fw_va(PRIVATE_VA);
                if (p)
                    st32(p, 0xee40 + 0x40 + 0x20, 999);
            }
            if (!m.k.openings_stuck)
                set_counters(r, 1, 1, 1);
            return;
        }
        if (msg == UINT64_C(0x0084000000000011))
        {
            uint8_t *p = fw_va(PRIVATE_VA), *s = fw_va(SHARED_VA);
            note("idle");
            if (r != 0 || !p || !s || ld32(s, 0x1eac0) != 0x0a || ld32(p, 0x320) != 2)
                violation("idle policy record/producer");
            f->idle = 1;
            if (!m.k.idle_stuck)
                set_counters(0, 2, 2, 2);
            return;
        }
        if (ext.control && ext.control(r, msg))
            return;
        violation("unexpected control %llx", (unsigned long long)msg);
        return;
    }
    violation("unexpected endpoint %02x", ep);
}

/* ---- Platform callbacks --------------------------------------------------------------- */

/* Stopped-register list (items 48-50): legal only once both CPUs stopped. */
static unsigned long mmio_writes, stopped_reads, live_reads;
static int both_stopped(void)
{
    return !(m.cpu[0] & 0x30) && !(m.cpu[1] & 0x30) && !m.k.cpu_busy_after_stop;
}
static int stopped_offset(uint32_t off, int width)
{
    static const uint32_t list64[] = {0x21168, 0x21170, 0x21178, 0x21180, 0xc0b0, 0xc0c8, 0xc0d8,
                                      0xc128, 0xc160, 0xc168, 0xc170, 0xc0f0, 0xc0f8, 0xc020,
                                      0xc028, 0xc078, 0x103a8, 0x21008, 0x21020, 0x21028,
                                      0xd800, 0xd8c0};
    if (width == 32)
        return off == 0x10398;
    for (unsigned i = 0; i < sizeof(list64) / sizeof(list64[0]); i++)
        if (list64[i] == off)
            return 1;
    return 0;
}
static uint64_t stopped_value(uint32_t off, int width)
{
    /* Items 48, 62: after the stop these are stopped reads; before it, live
     * reads, which the job replay allows only in the failure path. */
    if (!both_stopped())
    {
        live_reads++;
        if (off == 0x103a8)
            return m.k.other_queue_selected ? 3u : 11u;
        if (off == 0x10398)
            return 1u;
        return ((uint64_t)off << 8) | (uint64_t)width;
    }
    if ((off == 0x21008 || off == 0x21020 || off == 0x21028) && m.k.other_queue_selected)
        violation("queue register %x read with another queue selected", off);
    stopped_reads++;
    if (off == 0x103a8)
        return m.k.other_queue_selected ? 3u : 11u;
    if (off == 0x10398)
        return 1u;
    return ((uint64_t)off << 8) | (uint64_t)width;
}

static unsigned long gpc_reads;
static uint32_t mmio_read32(void *c, uint32_t w, uint32_t off)
{
    (void)c;
    if (w == AGXW_G17_WINDOW_SGX && stopped_offset(off, 32))
        return (uint32_t)stopped_value(off, 32);
    /* Items 59-61: the GPC perf-state words, only while powered and running. */
    if (w == AGXW_G17_WINDOW_SGX && (off == 0xe0141c || off == 0xe01480))
    {
        if (!powered() || ((m.cpu[0] & 0x30) == 0 && (m.cpu[1] & 0x30) == 0))
            violation("GPC perf-state read %x while off or stopped", off);
        gpc_reads++;
        if (!m.k.gpc_nonzero)
            return 0;
        return off == 0xe0141c ? 0x80000003u : 0x000000a5u;
    }
    if (w == AGXW_G17_WINDOW_SGX)
    {
        if (off != 0xe80000 && off != 0xe80110 && !powered())
            violation("SGX read %x before power", off);
        switch (off)
        {
        case 0xe80000:
            return m.pwr[0];
        case 0xe80110:
            return m.pwr[1];
        case 0xd04000:
            return m.k.bad_family ? 0x0a011000u : 0x0b011000u;
        case 0xd04010:
            return 0x00010205u; /* one die, two clusters of five cores */
        case 0xe01500:
            return m.k.bad_cores ? 0x1ffu : 0x3ffu;
        case 0xe01504:
        case 0xe01508:
            return 0;
        case 0xe90000:
            return m.boot_control;
        case 0xd06030:
            return m.gating;
        }
        violation("unexpected SGX read %x", off);
        return 0;
    }
    if (!powered())
        violation("ASC read before power");
    {
        int r = w == AGXW_G17_WINDOW_GFX ? 0 : 1;
        if (off == 0x44)
            return m.cpu[r];
        if (off == 0x48) /* status: bits 1 and 5 once quiescent */
            return !(m.cpu[r] & 0x30) && !m.k.cpu_busy_after_stop ? 0x22u : 0x01u;
        if (off == 0x8110)
            return m.k.a2i_stuck || (ext.a2i_full && ext.a2i_full(r)) ? (1u << 16) : (1u << 17);
        if (off == 0x8114)
        {
            int n = m.i2a[r].count < QCAP ? m.i2a[r].count : QCAP;
            return (n == 0 ? (1u << 17) : 0) | (n == QCAP ? (1u << 16) : 0);
        }
    }
    violation("unexpected ASC read %x", off);
    return 0;
}

static void mmio_write32(void *c, uint32_t w, uint32_t off, uint32_t v)
{
    (void)c;
    mmio_writes++;
    if (w == AGXW_G17_WINDOW_SGX)
    {
        if (off == 0xe80000 || off == 0xe80110)
        {
            int i = off == 0xe80110;
            uint32_t actual = (m.pwr[i] >> 4) & 0xf;
            if ((v & 0xf) == 0xf && actual != 0xf && !m.k.power_stuck)
                m.pwr_countdown[i] = 3;
            m.pwr[i] = (v & ~0xf0u) | (actual << 4);
            return;
        }
        if (!powered())
            violation("SGX write %x before power", off);
        if (off == 0xe90000)
        {
            if (v != (m.boot_control | 1))
                violation("boot control write %x", v);
            m.boot_control = v;
            note("bootctl");
            return;
        }
        if (off == 0xd06030)
        {
            m.gating = v;
            note("gating");
            return;
        }
        violation("unexpected SGX write %x", off);
        return;
    }
    {
        int r = w == AGXW_G17_WINDOW_GFX ? 0 : 1;
        char e[24];
        if (off != 0x44)
        {
            violation("unexpected ASC write %x", off);
            return;
        }
        if (!(m.cpu[r] & 0x10) && (v & 0x10))
        {
            snprintf(e, sizeof(e), "start%d", r);
            note(e);
            if (!powered() || m.boot_control != 0x30001)
                violation("CPU %d started before power/boot control", r);
            if (r == 0 && !m.fw[1].ap_on)
                violation("GFX started before GFX1 booted");
            if (ld64(m.ttbs, 0) == 0 || ld64(m.handoff, 0) != UINT64_C(0x4b1d000000000002))
                violation("CPU %d started before TTBAT/handoff", r);
            m.fw[r].started = 1;
            if (!(r == 1 && m.k.hello_silent))
                push(r, 0, UINT64_C(0x0010000000000000) |
                               (m.k.hello_bad ? 0x000c000du : 0x000c000bu));
        }
        if ((m.cpu[r] & 0x10) && !(v & 0x10))
        {
            m.fw[r].stopped_run = 1;
            m.stop_order[m.nstop++] = r;
        }
        if ((m.cpu[r] & 0x20) && !(v & 0x20))
            m.fw[r].stopped_bit5 = 1;
        m.cpu[r] = v;
    }
}

static uint64_t mmio_read64(void *c, uint32_t w, uint32_t off)
{
    int r = w == AGXW_G17_WINDOW_GFX ? 0 : 1;
    struct queue *q = &m.i2a[r];
    (void)c;
    if (w == AGXW_G17_WINDOW_SGX && stopped_offset(off, 64))
        return stopped_value(off, 64);
    if (w == AGXW_G17_WINDOW_SGX || q->count == 0 || (off != 0x8830 && off != 0x8838))
    {
        violation("bad 64-bit read %x", off);
        return 0;
    }
    if (off == 0x8830)
        return q->m[q->head];
    {
        uint64_t ep = q->ep[q->head];
        q->head = (q->head + 1) % 256;
        q->count--;
        return ep;
    }
}

static void mmio_write64(void *c, uint32_t w, uint32_t off, uint64_t v)
{
    int r = w == AGXW_G17_WINDOW_GFX ? 0 : 1;
    (void)c;
    mmio_writes++;
    if (w == AGXW_G17_WINDOW_SGX || (off != 0x8800 && off != 0x8808))
    {
        violation("bad 64-bit write %x", off);
        return;
    }
    if (m.k.a2i_stuck || (ext.a2i_full && ext.a2i_full(r)))
        violation("write to a full FIFO");
    if (off == 0x8800)
    {
        m.send0[r] = v;
        return;
    }
    if (v > 0xff)
        violation("SEND1 high bits");
    fw_receive(r, (uint8_t)v, m.send0[r]);
}

static void advance(uint32_t us)
{
    if (!vclock.count_mode)
        m.vps += (uint64_t)us * UINT64_C(1000000) * vclock.num / vclock.den;
}
static void sleep_us(void *c, uint32_t us)
{
    (void)c;
    if (ext.sleep)
        ext.sleep(us);
    m.sleeps++;
    advance(us);
    tick();
}
static void stall_us(void *c, uint32_t us)
{
    (void)c;
    if (ext.stall)
        ext.stall(us);
    else if (ext.sleep)
        ext.sleep(us);
    m.stalls++;
    advance(us);
    tick();
}
static uint64_t counter(void *c)
{
    (void)c;
    m.counter_reads++;
    if (vclock.count_mode)
        return model_counter_base + m.vtime * (model_hz / 1000000u);
    if (vclock.frozen)
        return UINT64_C(24000);
    m.vps += vclock.read_ps;
    return model_counter_base + (uint64_t)((unsigned __int128)m.vps * model_hz / UINT64_C(1000000000000));
}
static void barrier(void *c)
{
    (void)c;
}
static void tlbi_all(void *c)
{
    (void)c;
    m.tlbi++;
    /* The first TLBI after both roles are on is the adoption; a firmware that
     * rewrites a private entry afterwards must be caught by the confirmation. */
    if (m.fw[0].ap_on && m.fw[1].ap_on && !m.adopt_done)
    {
        m.adopt_done = 1;
        if (m.k.root_change)
            st64(m.pagetables, 8, (PA_DATA_GFX + 0xc000) | 3);
    }
    if (ext.tlbi)
        ext.tlbi();
}
static int alloc_dma(void *c, uint32_t role, uint8_t ep, uint64_t size, uint64_t *pa)
{
    uint8_t *cpu;
    (void)c;
    (void)role;
    (void)ep;
    if (m.k.dma_fail)
        return -1;
    *pa = phys_alloc(size, -1, &cpu);
    return 0;
}

/* Kernel UAT callbacks. */
static int32_t uat_allocate(void *c, uint32_t level, struct agxw_kernel_uat_page *out)
{
    uint8_t *cpu;
    (void)c;
    (void)level;
    out->physical_address = phys_alloc(PAGE, -1, &cpu);
    out->cpu_cookie = (uint64_t)(uintptr_t)cpu;
    out->platform_cookie = out->physical_address;
    return 0;
}
static void uat_free(void *c, const struct agxw_kernel_uat_page *p)
{
    (void)c;
    (void)p;
    m.table_frees++;
}
static int32_t uat_read(void *c, const struct agxw_kernel_uat_page *p, uint32_t o, uint64_t *v)
{
    (void)c;
    *v = ld64((uint8_t *)(uintptr_t)p->cpu_cookie, o);
    return 0;
}
static int32_t uat_write(void *c, const struct agxw_kernel_uat_page *p, uint32_t o, uint64_t v)
{
    (void)c;
    st64((uint8_t *)(uintptr_t)p->cpu_cookie, o, v);
    return 0;
}
static void uat_sync(void *c)
{
    tlbi_all(c);
}
static int32_t uat_resolve(void *c, uint64_t pa, struct agxw_kernel_uat_page *out)
{
    uint8_t *cpu = pa_cpu(pa);
    (void)c;
    if (!cpu)
        return -1;
    out->physical_address = pa;
    out->cpu_cookie = (uint64_t)(uintptr_t)cpu;
    out->platform_cookie = pa;
    return 0;
}

/* Graph allocation callbacks. */
static int graph_allocate(void *c, uint32_t object, uint32_t pages, struct agxw_g17_buffer *b)
{
    uint8_t *cpu;
    uint64_t pa;
    (void)c;
    pa = phys_alloc((uint64_t)pages * PAGE, (int)object, &cpu);
    b->cpu = cpu;
    b->pages = calloc(pages, sizeof(uint64_t));
    page_arrays[npage_arrays++] = b->pages;
    for (uint32_t i = 0; i < pages; i++)
        b->pages[i] = pa + (uint64_t)i * PAGE;
    b->cookie = pa;
    b->page_count = pages;
    return 0;
}
static int graph_release(void *c, struct agxw_g17_buffer *b)
{
    (void)c;
    (void)b;
    m.graph_frees++;
    return 0;
}
static int graph_sync(void *c, const struct agxw_g17_buffer *b)
{
    (void)c;
    (void)b;
    return 0;
}

/* ---- Cases --------------------------------------------------------------------------- */

static struct agxw_g17_boot *boot;
/* What the last run_case started with, for the cold-restart cases. */
static struct agxw_g17_boot_ops last_ops;
static struct agxw_g17_boot_config last_cfg;

static int run_case(const struct knobs *k, int *status_out, FILE *transcript)
{
    struct agxw_g17_boot_ops ops = {NULL,     mmio_read32, mmio_write32, mmio_read64,
                                    mmio_write64, sleep_us, stall_us,     counter,
                                    barrier,  tlbi_all,    alloc_dma,    NULL,
                                    NULL,     NULL};
    struct agxw_g17_boot_config cfg;
    struct agxw_kernel_uat_page lower;
    uint8_t *cpu;

    reset_memory();
    memset(&m, 0, sizeof(m));
    m.transcript = transcript;
    m.k = *k;
    m.pwr[0] = 0x000000ff;
    m.pwr[1] = k->gfx_off ? 0x00000000 : 0x000000ff;
    m.boot_control = k->bad_boot_control ? 0x20000 : 0x30000;
    m.gating = 0x6;
    m.pagetables = add_region(PA_PAGETABLES, 0x44000, 1);
    m.shared_l2 = add_region(PA_SHARED_L2, PAGE, 1);
    m.handoff = add_region(PA_HANDOFF, PAGE, 1);
    m.ttbs = add_region(PA_TTBS, PAGE, 1);
    add_region(PA_DATA_GFX, 0x134000, 0);
    add_region(PA_DATA_GFX1, 0x130000, 0);
    /* Entries above the kernel window may hold junk; adoption clears them. */
    for (int i = 3; i < 12; i++)
        st64(m.pagetables, (size_t)i * 8, UINT64_C(0x10000123456) & ~UINT64_C(0x3fff));
    if (k->lock_fw_stuck || k->lock_turn_stuck)
        m.handoff[0x11] = 1;
    if (k->lock_turn_stuck)
        st32(m.handoff, 0x14, 1);

    memset(&cfg, 0, sizeof(cfg));
    cfg.regions[AGXW_G17_REGION_HANDOFF] = (struct agxw_g17_memory_region){PA_HANDOFF, PAGE, m.handoff};
    cfg.regions[AGXW_G17_REGION_TTBS] = (struct agxw_g17_memory_region){PA_TTBS, PAGE, m.ttbs};
    cfg.regions[AGXW_G17_REGION_PAGETABLES] =
        (struct agxw_g17_memory_region){PA_PAGETABLES, 0x44000, m.pagetables};
    cfg.regions[AGXW_G17_REGION_SHARED_L2] =
        (struct agxw_g17_memory_region){PA_SHARED_L2, PAGE, m.shared_l2};
    cfg.regions[AGXW_G17_REGION_DATA_GFX] =
        (struct agxw_g17_memory_region){PA_DATA_GFX, k->data_size_bad ? 0x130000 : 0x134000, NULL};
    cfg.regions[AGXW_G17_REGION_DATA_GFX1] =
        (struct agxw_g17_memory_region){PA_DATA_GFX1, 0x130000, NULL};
    lower.physical_address = phys_alloc(PAGE, -1, &cpu);
    lower.cpu_cookie = (uint64_t)(uintptr_t)cpu;
    lower.platform_cookie = lower.physical_address;
    if (k->lower_dirty)
        st64(cpu, 64, 1);
    cfg.lower_root = lower;
    cfg.uat_ops = (struct agxw_kernel_uat_ops){&m,        uat_allocate, uat_free,   uat_read,
                                               uat_write, uat_sync,     uat_resolve};
    cfg.graph_ops = (struct agxw_g17_ops){&m, graph_allocate, graph_release, graph_sync};
    /* T1: 0x4 is neither power, submission nor recovery. */
    cfg.trace_flags = k->trace_flags_bad ? 0x4u : AGXW_G17_TRACE_ALLOWED;
    cfg.perf_policy = k->perf_policy_bad ? 2u : k->perf_no_boost ? AGXW_G17_PERF_NO_BOOST
                                                                 : AGXW_G17_PERF_NATIVE;
    /* Not a whole number of ticks per microsecond: refused (CR1). */
    cfg.counter_hz = k->counter_hz_bad ? UINT64_C(24576000) : model_hz;
    /* The KMD's self-check: five 1 ms windows on a 1 GHz QPC. */
    cfg.qpc_hz = model_measured_hz ? UINT64_C(1000000000) : 0u;
    for (uint32_t w = 0; w < 5u && model_measured_hz; w++)
    {
        uint64_t rate = k->counter_hz_bad ? UINT64_C(24576000) : model_measured_hz;
        cfg.counter_windows[w].qpc_ticks = UINT64_C(1000000);
        cfg.counter_windows[w].counter_ticks = rate / 1000u;
        if (model_stolen_x && w == model_stolen_window)
            cfg.counter_windows[w].counter_ticks *= model_stolen_x;
    }
    ops.context = &m;
    memset(boot, 0, sizeof(*boot));
    last_ops = ops;
    last_cfg = cfg;
    *status_out = agxw_g17_boot_run(boot, &ops, &cfg);
    return *status_out;
}

#ifndef AGXW_G17_BOOT_MODEL_ONLY
static int order_index(const char *e)
{
    for (int i = 0; i < m.norder; i++)
        if (!strcmp(m.order[i], e))
            return i;
    return -1;
}

/* The hardware and the boot loader's pages as a new boot hands them over; the
 * driver's own memory (the boot record, its tables) stays as it was. */
static void new_boot(void)
{
    uint8_t *pagetables = m.pagetables, *ttbs = m.ttbs, *handoff = m.handoff;
    uint8_t *shared_l2 = m.shared_l2;

    memset(&m, 0, sizeof(m));
    m.pagetables = pagetables;
    m.ttbs = ttbs;
    m.handoff = handoff;
    m.shared_l2 = shared_l2;
    memset(pagetables, 0, 0x44000);
    memset(ttbs, 0, PAGE);
    memset(handoff, 0, PAGE);
    memset(shared_l2, 0, PAGE);
    m.pwr[0] = 0x000000ff;
    m.boot_control = 0x30000;
    m.gating = 0x6;
}

/* FAILURE-MODEL.md, "Cold restart after a power loss". */
static void cold_restart_cases(void)
{
    static struct agxw_g17_boot before;
    struct knobs k = {0};
    unsigned long w0;
    uint64_t word;
    uint32_t saved;
    int s;

    vclock.num = vclock.den = 1, vclock.read_ps = 0;
    run_case(&k, &s, NULL);
    check(s == 0 && boot->running, "cold restart: the first start runs (status %d)", s);
    w0 = mmio_writes;
    before = *boot;
    check(agxw_g17_boot_power_lost(boot) == AGXW_G17_POWER_KEPT &&
              agxw_g17_boot_run_cold(boot, &last_ops, &last_cfg) == AGXW_G17_BOOT_ERR_STATE &&
              mmio_writes == w0 && boot->running && !memcmp(&before, boot, sizeof(before)),
          "R1: running firmware is never started again; nothing written");

    word = ld64(m.handoff, 0);
    st64(m.handoff, 0, 0);
    check(agxw_g17_boot_power_lost(boot) == AGXW_G17_POWER_LOST_HANDOFF, "R2: a new handoff page");
    st64(m.handoff, 0, word);
    for (size_t o = 0; o < 16; o += 8)
    {
        word = ld64(m.ttbs, o);
        st64(m.ttbs, o, 0);
        check(agxw_g17_boot_power_lost(boot) == AGXW_G17_POWER_LOST_ROOT, "R2: a new TTBAT root %u",
              (unsigned)(o / 8));
        st64(m.ttbs, o, word);
    }
    saved = m.pwr[1];
    m.pwr[1] = 0;
    check(agxw_g17_boot_power_lost(boot) == AGXW_G17_POWER_LOST_DOMAIN && m.violations == 0,
          "R2, R3: GFX off: seen without a coprocessor read");
    m.pwr[1] = saved;
    for (int r = 0; r < 2; r++)
    {
        saved = m.cpu[r];
        m.cpu[r] = 0;
        check(agxw_g17_boot_power_lost(boot) == AGXW_G17_POWER_LOST_CPU, "R2: role %d never started", r);
        m.cpu[r] = saved;
    }
    check(agxw_g17_boot_power_lost(boot) == AGXW_G17_POWER_KEPT && mmio_writes == w0 && m.violations == 0,
          "R3: the probe wrote nothing and every sign put back reads as kept");

    new_boot();
    memset((void *)(uintptr_t)last_cfg.lower_root.cpu_cookie, 0, PAGE); /* the KMD hands over a clean root */
    w0 = mmio_writes;
    check(agxw_g17_boot_power_lost(boot) == AGXW_G17_POWER_LOST_HANDOFF && mmio_writes == w0 &&
              m.violations == 0,
          "R3: after a new boot the loss is seen from memory alone");
    s = agxw_g17_boot_run_cold(boot, &last_ops, &last_cfg);
    check(s == 0 && boot->trace.stage == AGXW_G17_STAGE_RUNNING && boot->trace.failed_stage == 0 &&
              boot->running && m.violations == 0 &&
              boot->trace.power_after[1] == (0xffu | (1u << 28)),
          "R4: cold restart reaches RUNNING (status %d stage %u failed %u detail %llx)", s,
          boot->trace.stage, boot->trace.failed_stage, (unsigned long long)boot->trace.detail);
    {
        uint32_t c[6];
        static const uint32_t want[6] = {2, 2, 2, 1, 1, 1};
        agxw_g17_counters(boot, c);
        check(!memcmp(c, want, sizeof(c)), "R4: control counters start over, [[2,2,2],[1,1,1]]");
    }
    check(agxw_g17_boot_power_lost(boot) == AGXW_G17_POWER_KEPT &&
              agxw_g17_boot_run_cold(boot, &last_ops, &last_cfg) == AGXW_G17_BOOT_ERR_STATE,
          "R1: the restarted session is a running one");

    new_boot();
    memset((void *)(uintptr_t)last_cfg.lower_root.cpu_cookie, 0, PAGE);
    m.k.hello_silent = 1;
    s = agxw_g17_boot_run_cold(boot, &last_ops, &last_cfg);
    check(s == AGXW_G17_BOOT_ERR_TIMEOUT && !boot->running &&
              boot->trace.failed_stage == AGXW_G17_STAGE_RTKIT_GFX1,
          "R5: a cold restart with silent firmware fails closed (status %d)", s);
    w0 = mmio_writes;
    check(agxw_g17_boot_power_lost(boot) == AGXW_G17_POWER_KEPT &&
              agxw_g17_boot_run_cold(boot, &last_ops, &last_cfg) == AGXW_G17_BOOT_ERR_STATE &&
              mmio_writes == w0,
          "R5: and is not tried again");
}

static void expect_failure(const char *name, const struct knobs *k, uint32_t stage, int status,
                           int started_mask)
{
    int s;
    run_case(k, &s, NULL);
    check(s == status && boot->trace.failed_stage == stage && boot->trace.status == status,
          "%s: fails closed at stage %u with %d (got stage %u, %d)", name, stage, status,
          boot->trace.failed_stage, s);
    check((int)boot->trace.cpu_started_mask == started_mask &&
              boot->trace.cpu_stop_requested_mask == boot->trace.cpu_started_mask,
          "%s: exactly the started CPUs (mask %d) were asked to stop", name, started_mask);
    if (started_mask == 3)
        check(m.nstop == 2 && m.stop_order[0] == 0 && m.stop_order[1] == 1 &&
                  !(m.cpu[0] & 0x30) && !(m.cpu[1] & 0x30),
              "%s: stop order GFX then GFX1, RUN and bit 5 clear", name);
    if (started_mask == 2)
        check(m.nstop == 1 && m.stop_order[0] == 1 && !(m.cpu[1] & 0x30) && m.cpu[0] == 0,
              "%s: only GFX1 stopped, GFX never started", name);
    check(!started_mask || boot->trace.retained == 1, "%s: retained after a CPU started", name);
    check(m.graph_frees == 0 && m.table_frees == 0, "%s: nothing freed", name);
    check(stage < AGXW_G17_STAGE_GRAPH_BUILD ||
              boot->graph.state == AGXW_G17_PUBLISHED || boot->graph.state == AGXW_G17_RETAINED,
          "%s: graph can no longer be released (state %u)", name, boot->graph.state);
    check(m.violations == 0, "%s: no protocol/order violation", name);
}

/* ---- Stage B: measured waits (waits design 1a-1j) -------------------------------------- */
/* For every converted wait: (F) the condition never comes at the nominal step:
 * the same status and detail as before stage B, at the deadline; (T) every
 * iteration fifty times cheaper, and three times dearer: still the deadline in
 * model time, and in the cheap run more iterations than the old count (a
 * counted wait would have given up early); a frozen counter: the backstop with
 * its own detail; (E) the condition comes: the wait is counted, no expiry. */

enum timed_kind
{
    TIMED_BOOT,
    TIMED_TX_RUN,
    TIMED_RETAINED,
    TIMED_READBACK
};
struct timed
{
    const char *name;
    uint32_t cls;
    enum timed_kind kind;
    void (*arm)(struct knobs *k);
    uint32_t stage;       /* failed stage (boot path and TX) */
    int status;           /* status as before stage B */
    uint64_t detail;      /* detail as before stage B */
    uint32_t deadline_us; /* the ruling's deadline */
    uint32_t step_us;     /* nominal step: requested sleep or stall; 0 = a spin */
    uint64_t old_count;   /* iterations the wait had before stage B */
    uint64_t backstop;    /* 100 x deadline / nominal step (spin: 100 x old count) */
};

static void arm_a2i(struct knobs *k) { k->a2i_stuck = 1; }
static void arm_hello(struct knobs *k) { k->hello_silent = 1; }
static void arm_iop(struct knobs *k) { k->iop_silent = 1; }
static void arm_ap(struct knobs *k) { k->ap_silent = 1; }
static void arm_ack(struct knobs *k) { k->ack_bad = 1; }
static void arm_openings(struct knobs *k) { k->openings_stuck = 1; }
static void arm_idle(struct knobs *k) { k->idle_stuck = 1; }
static void arm_power(struct knobs *k) { k->gfx_off = k->power_stuck = 1; }
static void arm_lock(struct knobs *k) { k->lock_fw_stuck = 1; }
static void arm_turn(struct knobs *k) { k->lock_turn_stuck = 1; }
static int always_full(int role) { (void)role; return 1; }

#define SPIN_PS UINT64_C(20000) /* nominal cost of one handoff spin: 20 ns */

static const struct timed timed[] = {
    {"1a outbound FIFO full while booting", AGXW_G17_WAIT_TX_BOOT, TIMED_BOOT, arm_a2i,
     AGXW_G17_STAGE_RTKIT_GFX1, AGXW_G17_BOOT_ERR_TRANSPORT, UINT64_C(0x010000000000F011),
     12000000u, 1000u, 500u, 1200000u},
    {"1a outbound FIFO full once running", AGXW_G17_WAIT_TX_RUN, TIMED_TX_RUN, NULL,
     AGXW_G17_STAGE_RUNNING, AGXW_G17_BOOT_ERR_TRANSPORT, UINT64_C(0x002100000000F011),
     1500000u, 1000u, 500u, 150000u},
    {"1b EPMAP never comes", AGXW_G17_WAIT_EPMAP, TIMED_BOOT, arm_hello,
     AGXW_G17_STAGE_RTKIT_GFX1, AGXW_G17_BOOT_ERR_TIMEOUT, 0u, 25000000u, 1000u, 1000u, 2500000u},
    {"1c IOP power ACK never comes", AGXW_G17_WAIT_IOP, TIMED_BOOT, arm_iop,
     AGXW_G17_STAGE_RTKIT_GFX1, AGXW_G17_BOOT_ERR_TIMEOUT, 0x7u, 25000000u, 1000u, 1000u, 2500000u},
    {"1d AP power ACK never comes", AGXW_G17_WAIT_AP, TIMED_BOOT, arm_ap,
     AGXW_G17_STAGE_RTKIT_GFX1, AGXW_G17_BOOT_ERR_TIMEOUT, 0xbu, 25000000u, 1000u, 1000u, 2500000u},
    {"1e initdata ACK never comes", AGXW_G17_WAIT_INITDATA, TIMED_BOOT, arm_ack,
     AGXW_G17_STAGE_INITDATA_GFX1, AGXW_G17_BOOT_ERR_TIMEOUT, UINT64_C(0x00810c20001b0000),
     5000000u, 10000u, 200u, 50000u},
    {"1f openings never retire", AGXW_G17_WAIT_COUNTERS, TIMED_BOOT, arm_openings,
     AGXW_G17_STAGE_OPENINGS, AGXW_G17_BOOT_ERR_TIMEOUT, UINT64_C(0x100000001),
     25000000u, 1000u, 1000u, 2500000u},
    {"1f idle policy never retires", AGXW_G17_WAIT_COUNTERS, TIMED_BOOT, arm_idle,
     AGXW_G17_STAGE_IDLE_POLICY, AGXW_G17_BOOT_ERR_TIMEOUT, UINT64_C(0x1010200010101),
     25000000u, 1000u, 1000u, 2500000u},
    {"1g power state never active", AGXW_G17_WAIT_POWER, TIMED_BOOT, arm_power,
     AGXW_G17_STAGE_POWER, AGXW_G17_BOOT_ERR_POWER, UINT64_C(0x10000000f), 5000u, 1u,
     100u, 500000u},
    {"1j handoff lock held by the firmware", AGXW_G17_WAIT_HANDOFF, TIMED_BOOT, arm_lock,
     AGXW_G17_STAGE_UAT_PREPARE, AGXW_G17_BOOT_ERR_UAT, 0x10CDu, 20000u, 0u, 1000000u,
     100000000u},
    {"1j handoff turn held by the firmware", AGXW_G17_WAIT_HANDOFF, TIMED_BOOT, arm_turn,
     AGXW_G17_STAGE_UAT_PREPARE, AGXW_G17_BOOT_ERR_UAT, 0x10CCu, 20000u, 0u, 1000000u,
     100000000u},
    {"1h retained-stop readback never quiescent", AGXW_G17_WAIT_RETAINED, TIMED_RETAINED, NULL, 0,
     AGXW_G17_BOOT_ERR_STATE, 0u, 2500000u, 1000u, 100u, 250000u},
    {"1i fault readback never quiescent", AGXW_G17_WAIT_READBACK, TIMED_READBACK, NULL, 0,
     AGXW_G17_STOPPED_NOT_QUIESCED, 0u, 2500000u, 1000u, 100u, 250000u},
};

struct timed_result
{
    int status;
    uint64_t detail;
    uint32_t stage, elapsed_us, timeouts, backstops, retained_stop;
    uint64_t iterations;
};

/* One run of a timed case. `stuck` 0 is the (E) run: the condition comes. */
static struct timed_result timed_run(const struct timed *t, int stuck)
{
    struct knobs k = {0};
    struct timed_result r = {0};
    uint64_t before = 0;
    const struct agxw_g17_wait_record *w = &boot->trace.waits;

    if (t->kind == TIMED_BOOT && stuck)
        t->arm(&k);
    if (t->kind == TIMED_BOOT)
    {
        run_case(&k, &r.status, NULL);
        before = 0;
    }
    else
    {
        int frozen = vclock.frozen;
        vclock.frozen = 0; /* boot normally, freeze only the wait under test */
        run_case(&k, &r.status, NULL);
        vclock.frozen = frozen;
        if (r.status != 0)
            return r;
        if (t->kind == TIMED_TX_RUN)
        {
            ext.a2i_full = stuck ? always_full : NULL;
            before = m.sleeps;
            r.status = agxw_g17_boot_send_control(boot, 0, UINT64_C(0x0089000000000000));
            ext.a2i_full = NULL;
        }
        else if (t->kind == TIMED_RETAINED)
        {
            m.k.cpu_busy_after_stop = stuck;
            before = m.sleeps;
            r.status = agxw_g17_boot_stop_retained(boot);
            r.retained_stop = boot->retained_stop;
        }
        else
        {
            struct agxw_g17_stopped_regs regs;
            agxw_g17_boot_fault(boot, AGXW_G17_BOOT_ERR_TIMEOUT, 1u);
            m.k.cpu_busy_after_stop = stuck;
            before = m.sleeps;
            agxw_g17_boot_read_stopped(boot, &regs);
            r.status = (int)regs.flags;
        }
    }
    r.iterations = t->step_us == 0u ? m.counter_reads
                   : t->cls == AGXW_G17_WAIT_POWER ? m.stalls : m.sleeps - before;
    r.detail = t->kind == TIMED_TX_RUN || t->kind == TIMED_BOOT ? boot->trace.detail : 0u;
    r.stage = boot->trace.failed_stage;
    r.elapsed_us = w->timeout_us[t->cls];
    r.timeouts = w->timeouts[t->cls];
    r.backstops = w->backstops[t->cls];
    return r;
}

static void timed_cases(void)
{
    static const uint64_t scale[3][2] = {{1, 50}, {1, 1}, {3, 1}};
    for (size_t i = 0; i < sizeof(timed) / sizeof(timed[0]); i++)
    {
        const struct timed *t = &timed[i];
        struct timed_result r, e;
        const uint64_t want_detail = t->detail;

        /* (F) at the nominal step. The details are the ones the counted
         * waits gave (receipt stageB-g1/g17-boot-01-cases-vs-old). */
        vclock.num = 1, vclock.den = 1, vclock.read_ps = t->step_us ? 0 : SPIN_PS;
        r = timed_run(t, 1);
        check(r.status == t->status && r.detail == want_detail &&
                  (t->kind != TIMED_BOOT || r.stage == t->stage),
              "%s (F): status %d detail %llx stage %u as before stage B (got %d, %llx, %u)", t->name,
              t->status, (unsigned long long)want_detail, t->stage, r.status,
              (unsigned long long)r.detail, r.stage);
        for (int sidx = 0; sidx < 3; sidx++)
        {
            uint64_t num = scale[sidx][0], den = scale[sidx][1];
            uint64_t step_ps = t->step_us ? (uint64_t)t->step_us * 1000000u * num / den
                                          : SPIN_PS * num / den;
            uint64_t slack_us = 2u * (step_ps / 1000000u) + 2u;
            vclock.num = num, vclock.den = den, vclock.read_ps = t->step_us ? 0 : SPIN_PS * num / den;
            r = timed_run(t, 1);
            check(r.status == t->status && r.detail == want_detail && r.timeouts == 1 &&
                      r.backstops == 0 && r.elapsed_us >= t->deadline_us &&
                      r.elapsed_us <= t->deadline_us + slack_us,
                  "%s (T x%llu/%llu): expires at %u us of model time (got %u us, %llu iterations, "
                  "status %d, detail %llx)",
                  t->name, (unsigned long long)num, (unsigned long long)den, t->deadline_us,
                  r.elapsed_us, (unsigned long long)r.iterations, r.status,
                  (unsigned long long)r.detail);
            if (den == 50)
                check(r.iterations > t->old_count,
                      "%s (T x1/50): %llu iterations, more than the old count %llu: a time, not a count",
                      t->name, (unsigned long long)r.iterations, (unsigned long long)t->old_count);
        }
        /* Frozen counter: only the backstop ends it, with its own detail. */
        vclock.num = 1, vclock.den = 1, vclock.read_ps = 0, vclock.frozen = 1;
        r = timed_run(t, 1);
        vclock.frozen = 0;
        check(r.status == t->status &&
                  (t->kind == TIMED_RETAINED || t->kind == TIMED_READBACK ||
                   r.detail == AGXW_G17_WAIT_BACKSTOP(t->cls, want_detail)) &&
                  r.timeouts == 1 && r.backstops == 1 && r.iterations >= t->backstop &&
                  r.iterations <= t->backstop + 64u,
              "%s (frozen counter): the backstop ends it after %llu iterations with detail %llx "
              "(got %llu, %llx)",
              t->name, (unsigned long long)t->backstop,
              (unsigned long long)AGXW_G17_WAIT_BACKSTOP(t->cls, want_detail),
              (unsigned long long)r.iterations, (unsigned long long)r.detail);
        /* (E) the condition comes: counted, no expiry. */
        e = timed_run(t, 0);
        check(e.status == 0 && e.timeouts == 0 && e.backstops == 0 &&
                  (t->kind != TIMED_RETAINED || e.retained_stop == 2u),
              "%s (E): the condition comes, status 0, no expiry recorded", t->name);
    }
    {
        /* (E) happy path in time mode: waits counted per class, nothing expired. */
        struct knobs k = {0};
        int s;
        const struct agxw_g17_wait_record *w = &boot->trace.waits;
        uint32_t expired = 0;
        vclock.num = vclock.den = 1, vclock.read_ps = 0;
        run_case(&k, &s, NULL);
        for (uint32_t c = 0; c < AGXW_G17_WAIT_SLOTS; c++)
            expired += w->timeouts[c] + w->backstops[c] + w->timeout_us[c];
        check(s == 0 && expired == 0 && w->waits[AGXW_G17_WAIT_EPMAP] == 2 &&
                  w->waits[AGXW_G17_WAIT_IOP] == 2 && w->waits[AGXW_G17_WAIT_AP] == 2 &&
                  w->waits[AGXW_G17_WAIT_INITDATA] == 2 && w->waits[AGXW_G17_WAIT_COUNTERS] == 2 &&
                  w->waits[AGXW_G17_WAIT_HANDOFF] == 1 && w->waits[AGXW_G17_WAIT_POWER] == 0 &&
                  w->max_us[AGXW_G17_WAIT_INITDATA] ==
                      10000u * (boot->trace.role[1].ack_polls > boot->trace.role[0].ack_polls
                                    ? boot->trace.role[1].ack_polls - 1u
                                    : boot->trace.role[0].ack_polls - 1u),
              "happy path (E, time mode): EPMAP/IOP/AP/initdata/counters counted twice, handoff "
              "once, initdata ACK after %u us (ack_polls %u/%u, one 10 ms step between polls), "
              "nothing expired",
              w->max_us[AGXW_G17_WAIT_INITDATA], boot->trace.role[0].ack_polls,
              boot->trace.role[1].ack_polls);
        k.gfx_off = 1;
        run_case(&k, &s, NULL);
        check(s == 0 && w->waits[AGXW_G17_WAIT_POWER] == 1 && w->timeouts[AGXW_G17_WAIT_POWER] == 0 &&
                  w->max_us[AGXW_G17_WAIT_POWER] >= 1u && w->max_us[AGXW_G17_WAIT_POWER] <= 4u,
              "gfx domain off (E): one power wait of %u us (three 1 us stalls), no expiry",
              w->max_us[AGXW_G17_WAIT_POWER]);
    }
}

int main(int argc, char **argv)
{
    struct knobs ok = {0};
    char path[512];
    FILE *f;
    int s;

    if (argc != 2)
        return 2;
    boot = calloc(1, sizeof(*boot));

    /* Stage B (E, count mode): the happy path with one tick per sleep or stall
     * call, as every receipt before stage B. run.py compares the transcript
     * and the version 1 prefix of this trace with the pinned pre-stage-B shas. */
    snprintf(path, sizeof(path), "%s/transcript-count.txt", argv[1]);
    ok.noise = 1;
    vclock.count_mode = 1;
    {
        FILE *t = fopen(path, "w");
        if (!t)
            return 2;
        run_case(&ok, &s, t);
        fclose(t);
        m.transcript = NULL;
    }
    vclock.count_mode = 0;
    check(s == 0 && boot->trace.stage == AGXW_G17_STAGE_RUNNING && m.violations == 0,
          "count mode: happy path reaches RUNNING with no violation (status %d)", s);
    snprintf(path, sizeof(path), "%s/trace-count.bin", argv[1]);
    f = fopen(path, "wb");
    fwrite(&boot->trace, sizeof(boot->trace), 1, f);
    fclose(f);

    /* Happy path with transcript and trace artifact (time mode). */
    snprintf(path, sizeof(path), "%s/transcript.txt", argv[1]);
    ok.noise = 1;
    {
        FILE *t = fopen(path, "w");
        if (!t)
            return 2;
        run_case(&ok, &s, t);
        fclose(t);
        m.transcript = NULL;
    }
    check(s == 0 && boot->trace.stage == AGXW_G17_STAGE_RUNNING && boot->running,
          "happy path reaches RUNNING (status %d, stage %u, failed %u, detail %llx)", s,
          boot->trace.stage, boot->trace.failed_stage, (unsigned long long)boot->trace.detail);
    check(m.violations == 0, "happy path: no protocol/order violation");
    check(order_index("bootctl") < order_index("start1") &&
              order_index("start1") < order_index("start0") &&
              order_index("start0") < order_index("gating") &&
              order_index("gating") < order_index("doorbell1") &&
              order_index("doorbell1") < order_index("doorbell0") &&
              order_index("doorbell0") < order_index("open0") &&
              order_index("open0") < order_index("open1") &&
              order_index("open1") < order_index("idle"),
          "Linux order: boot control, GFX1, GFX, gating, doorbells GFX1/GFX, openings GFX/GFX1, idle");
    {
        uint32_t c[6];
        static const uint32_t want[6] = {2, 2, 2, 1, 1, 1};
        agxw_g17_counters(boot, c);
        check(!memcmp(c, want, sizeof(c)), "control counters [[2,2,2],[1,1,1]]");
        check(!memcmp(boot->trace.counters_after_openings, (uint32_t[6]){1, 1, 1, 1, 1, 1},
                      sizeof(c)),
              "openings retired to [[1;3];2]");
    }
    check(m.fw[0].crash_echoed && m.fw[1].crash_echoed &&
              boot->trace.role[0].crashlog_matches_view && boot->trace.role[1].crashlog_matches_view,
          "both crash-log requests echoed unchanged at the mapped views");
    check(m.fw[0].syslog_buf && m.fw[1].syslog_buf && boot->trace.role[0].dma_requests == 1,
          "syslog buffer answered with a physical address");
    check(boot->trace.role[0].oslog_logs == 1 && boot->trace.role[1].syslog_logs == 1,
          "oslog LOG not acked; syslog LOG echoed");
    check(boot->trace.role[0].unexpected >= 1 && boot->trace.role[0].version == 12,
          "unknown management message tolerated; RTKit v12");
    check(boot->trace.root_before_start[2] == 0 &&
              boot->trace.root_adopted[2] == (PA_SHARED_L2 | UINT64_C(0x00200000000004cb)) &&
              ld64(m.pagetables + 0x40000, 16) == boot->trace.root_adopted[2] &&
              boot->trace.secondary_mirrored == 0,
          "firmware-published kernel window adopted; secondary already identical (as on J813)");
    check(boot->trace.power_after[0] == (0xffu | (1u << 28)) &&
              boot->trace.power_after[1] == (0xffu | (1u << 28)),
          "active domains get AUTO_ENABLE (Linux pmgr probe)");
    check(boot->trace.total_cores == 10 && boot->trace.boot_control_after == 0x30001 &&
              boot->trace.gating_after == 0,
          "identity 10 cores, boot control 0x30001, gating enabled");
    check(boot->trace.trace_records == 2 && boot->trace.reports_drained == 0,
          "trace channel drained");
    check(m.graph_frees == 0 && m.table_frees == 0 && boot->graph.state == AGXW_G17_PUBLISHED,
          "running graph published (release prohibited), nothing freed");
    check(agxw_g17_boot_run(boot, &(struct agxw_g17_boot_ops){&m, mmio_read32, mmio_write32,
                                                                mmio_read64, mmio_write64,
                                                                sleep_us, sleep_us, counter,
                                                                barrier, tlbi_all, alloc_dma, NULL,
                                                                NULL, NULL},
                            &(struct agxw_g17_boot_config){0}) == AGXW_G17_BOOT_ERR_STATE,
          "second start in the same boot is refused");
    snprintf(path, sizeof(path), "%s/trace.bin", argv[1]);
    f = fopen(path, "wb");
    fwrite(&boot->trace, sizeof(boot->trace), 1, f);
    fclose(f);

    {
        struct knobs k = {0};
        k.gfx_off = 1;
        run_case(&k, &s, NULL);
        check(s == 0 && (boot->trace.power_before[1] & 0xf0) == 0 &&
                  boot->trace.power_after[1] == (0xffu | (1u << 28)) && m.violations == 0,
              "gfx domain off: powered with the Linux sequence, then started");
    }
#define FAILCASE(field, name, stage, status, mask)                                         \
    do                                                                                      \
    {                                                                                       \
        struct knobs k = {0};                                                               \
        k.field = 1;                                                                        \
        expect_failure(name, &k, stage, status, mask);                                     \
    } while (0)
    FAILCASE(data_size_bad, "DATA size", AGXW_G17_STAGE_ADMIT, AGXW_G17_BOOT_ERR_REGION, 0);
    FAILCASE(lower_dirty, "dirty lower root", AGXW_G17_STAGE_ADMIT, AGXW_G17_BOOT_ERR_REGION, 0);
    FAILCASE(trace_flags_bad, "trace flags", AGXW_G17_STAGE_ADMIT, AGXW_G17_BOOT_ERR_ARGUMENT, 0);
    FAILCASE(perf_policy_bad, "performance policy 2", AGXW_G17_STAGE_ADMIT, AGXW_G17_BOOT_ERR_ARGUMENT, 0);
    {
        /* Items P1-P3: no-boost changes exactly the three controller words, before
         * either initdata doorbell; native leaves 74/90/74. */
        struct knobs k = {0};
        run_case(&k, &s, NULL);
        check(s == 0 && boot->perf_policy_applied == AGXW_G17_PERF_NATIVE &&
                  m.perf_seen[0][0] == 74 && m.perf_seen[0][1] == 90 && m.perf_seen[0][2] == 74 &&
                  m.perf_seen[1][0] == 74 && m.perf_seen[1][3] == 50,
              "native policy: both roles start with the generated 74/90/74");
        k.perf_no_boost = 1;
        run_case(&k, &s, NULL);
        check(s == 0 && boot->perf_policy_applied == AGXW_G17_PERF_NO_BOOST && m.violations == 0 &&
                  m.perf_seen[0][0] == 100 && m.perf_seen[0][1] == 100 && m.perf_seen[0][2] == 100 &&
                  m.perf_seen[1][0] == 100 && m.perf_seen[1][1] == 100 && m.perf_seen[1][2] == 100 &&
                  m.perf_seen[0][3] == 50 && m.perf_seen[1][3] == 50,
              "no-boost policy: 100/100/100 before both initdata doorbells, neighbours unchanged, RUNNING");
    }
    {
        struct knobs k = {0};
        k.gfx_off = k.power_stuck = 1;
        expect_failure("power never active", &k, AGXW_G17_STAGE_POWER, AGXW_G17_BOOT_ERR_POWER, 0);
    }
    FAILCASE(bad_family, "family", AGXW_G17_STAGE_IDENTITY, AGXW_G17_BOOT_ERR_IDENTITY, 0);
    FAILCASE(bad_cores, "9 cores", AGXW_G17_STAGE_IDENTITY, AGXW_G17_BOOT_ERR_IDENTITY, 0);
    FAILCASE(lock_fw_stuck, "handoff lock", AGXW_G17_STAGE_UAT_PREPARE, AGXW_G17_BOOT_ERR_UAT, 0);
    FAILCASE(bad_boot_control, "boot control", AGXW_G17_STAGE_PMGR_BOOT_CONTROL,
             AGXW_G17_BOOT_ERR_BOOT_CONTROL, 0);
    FAILCASE(hello_bad, "HELLO version", AGXW_G17_STAGE_RTKIT_GFX1, AGXW_G17_BOOT_ERR_PROTOCOL, 2);
    FAILCASE(hello_silent, "silent GFX1", AGXW_G17_STAGE_RTKIT_GFX1, AGXW_G17_BOOT_ERR_TIMEOUT, 2);
    FAILCASE(ap_bad, "AP power state", AGXW_G17_STAGE_RTKIT_GFX1, AGXW_G17_BOOT_ERR_PROTOCOL, 2);
    FAILCASE(dma_fail, "DMA allocation", AGXW_G17_STAGE_RTKIT_GFX1, AGXW_G17_BOOT_ERR_DMA, 2);
    FAILCASE(root_change, "root entry changed", AGXW_G17_STAGE_CONFIRM_ROOTS,
             AGXW_G17_BOOT_ERR_ROOTS, 3);
    FAILCASE(root2_absent, "no kernel window table", AGXW_G17_STAGE_CONFIRM_ROOTS,
             AGXW_G17_BOOT_ERR_ROOTS, 3);
    FAILCASE(ack_bad, "wrong initdata ACK", AGXW_G17_STAGE_INITDATA_GFX1,
             AGXW_G17_BOOT_ERR_TIMEOUT, 3);
    FAILCASE(crash_initdata, "crash during initdata", AGXW_G17_STAGE_INITDATA_GFX1,
             AGXW_G17_BOOT_ERR_CRASHED, 3);
    FAILCASE(recovery, "recovery report", AGXW_G17_STAGE_OPENINGS, AGXW_G17_BOOT_ERR_REPORT, 3);
    FAILCASE(corrupt_cursor, "corrupt report cursor", AGXW_G17_STAGE_OPENINGS,
             AGXW_G17_BOOT_ERR_REPORT, 3);
    FAILCASE(openings_stuck, "openings never retire", AGXW_G17_STAGE_OPENINGS,
             AGXW_G17_BOOT_ERR_TIMEOUT, 3);
    FAILCASE(idle_stuck, "idle policy never retires", AGXW_G17_STAGE_IDLE_POLICY,
             AGXW_G17_BOOT_ERR_TIMEOUT, 3);
    FAILCASE(a2i_stuck, "outbound FIFO full", AGXW_G17_STAGE_RTKIT_GFX1,
             AGXW_G17_BOOT_ERR_TRANSPORT, 2);
    FAILCASE(counter_hz_bad, "CNTFRQ not a whole number of ticks per microsecond", AGXW_G17_STAGE_ADMIT,
             AGXW_G17_BOOT_ERR_ARGUMENT, 0);
    {
        struct knobs k = {0};
        unsigned long w0;
        k.counter_hz_bad = 1;
        w0 = mmio_writes;
        run_case(&k, &s, NULL);
        check(mmio_writes == w0 && boot->trace.detail == (UINT64_C(0xC0F0000000000000) | 24576000u) &&
                  boot->clock.check == AGXW_G17_CLOCK_UNSUPPORTED && boot->clock.counter_hz == 24576000u,
              "CNTFRQ 24.576 MHz: refused at the admit, no MMIO write, detail and clock record carry it "
              "(detail %llx)", (unsigned long long)boot->trace.detail);
    }
    timed_cases();
    {
        /* COUNTER-RATE-FAILURES.md at 1 GHz, boot 160's reported frequency. */
        struct knobs k = {0};
        static uint8_t *saved[AGXW_G17_OBJECT_COUNT];
        static size_t saved_size[AGXW_G17_OBJECT_COUNT];
        int same = 1;
        unsigned long w0;
        vclock.num = vclock.den = 1, vclock.read_ps = 0;
        k.noise = 1; /* as the pinned time-mode happy path */
        run_case(&k, &s, NULL); /* 24 MHz: the graph bytes handed to the firmware */
        for (uint32_t i = 0; i < AGXW_G17_OBJECT_COUNT; i++)
            if (boot->graph.buffers[i].cpu && boot->graph.buffers[i].page_count)
            {
                saved_size[i] = (size_t)boot->graph.buffers[i].page_count * 16384u;
                saved[i] = malloc(saved_size[i]);
                memcpy(saved[i], boot->graph.buffers[i].cpu, saved_size[i]);
            }
        model_hz = model_measured_hz = UINT64_C(1000000000);
        snprintf(path, sizeof(path), "%s/transcript-1ghz.txt", argv[1]);
        {
            FILE *t1 = fopen(path, "w");
            if (!t1)
                return 2;
            run_case(&k, &s, t1);
            fclose(t1);
            m.transcript = NULL;
        }
        k.noise = 0;
        check(s == 0 && boot->trace.stage == AGXW_G17_STAGE_RUNNING && boot->trace.failed_stage == 0 &&
                  m.violations == 0 && boot->clock.check == AGXW_G17_CLOCK_OK &&
                  boot->clock.ticks_per_us == 1000u && boot->clock.counter_hz == 1000000000u,
              "1 GHz (boot 160): admitted and RUNNING; clock record 1 GHz, 1000 ticks/us "
              "(status %d stage %u failed %u detail %llx)",
              s, boot->trace.stage, boot->trace.failed_stage, (unsigned long long)boot->trace.detail);
        for (uint32_t i = 0; i < AGXW_G17_OBJECT_COUNT; i++)
            if (saved[i])
            {
                if ((size_t)boot->graph.buffers[i].page_count * 16384u != saved_size[i])
                    same = 0;
                else
                    for (size_t b = 0; b < saved_size[i]; b++)
                        if (!(i == 3 && b >= 0xb75c && b < 0xb764) &&
                            saved[i][b] != ((const uint8_t *)boot->graph.buffers[i].cpu)[b])
                            same = 0;
                free(saved[i]);
                saved[i] = NULL;
            }
        check(same, "1 GHz: every graph byte handed to the firmware equals the 24 MHz run's, except the "
                    "boot_timestamp word (the raw counter, as on boot 153)");
        /* The records the KMD persists, as the core wrote them, for the decoders. */
        snprintf(path, sizeof(path), "%s/counter-check-1ghz.bin", argv[1]);
        f = fopen(path, "wb");
        fwrite(&boot->clock, sizeof(boot->clock), 1, f);
        fclose(f);
        snprintf(path, sizeof(path), "%s/waits-1ghz.bin", argv[1]);
        f = fopen(path, "wb");
        fwrite(&boot->waits, sizeof(boot->waits), 1, f);
        fclose(f);
        check(boot->waits.magic == AGXW_G17_WAITS_MAGIC &&
                  boot->waits.last_end[AGXW_G17_WAIT_EPMAP] == AGXW_G17_WAIT_END_CONDITION &&
                  boot->waits.last_polls[AGXW_G17_WAIT_EPMAP] >= 1u &&
                  boot->waits.last_end[AGXW_G17_WAIT_INITDATA] == AGXW_G17_WAIT_END_CONDITION,
              "1 GHz: AgxwWaits holds each wait's elapsed time and polls on success");
        /* The KMD's self-check measured 24 MHz on a counter reporting 1 GHz. */
        model_measured_hz = UINT64_C(24000000);
        w0 = mmio_writes;
        run_case(&k, &s, NULL);
        check(s == AGXW_G17_BOOT_ERR_ARGUMENT && boot->trace.failed_stage == AGXW_G17_STAGE_ADMIT &&
                  mmio_writes == w0 &&
                  boot->trace.detail == (UINT64_C(0xC0F1000000000000) | (UINT64_C(1000) << 32) | 24000u) &&
                  boot->clock.check == AGXW_G17_CLOCK_MISMATCH && boot->clock.measured_hz == 24000000u,
              "1 GHz reported, 24 MHz measured: refused at the admit with both figures (detail %llx)",
              (unsigned long long)boot->trace.detail);
        /* A long hypervisor exit inside one window: that window runs 40 times
         * fast; the others agree; it passes on the best window. */
        model_measured_hz = UINT64_C(1000000000);
        model_stolen_x = 40u, model_stolen_window = 2u;
        run_case(&k, &s, NULL);
        check(s == 0 && boot->trace.stage == AGXW_G17_STAGE_RUNNING && boot->clock.check == AGXW_G17_CLOCK_OK &&
                  boot->clock.best_window != 2u && boot->clock.windows[2].counter_ticks == UINT64_C(40000000) &&
                  boot->clock.measured_hz == UINT64_C(1000000000),
              "one window with a large stolen-time gap among good ones: admitted on the best window, every "
              "window's raw figures recorded (best %u, measured %llu)",
              boot->clock.best_window, (unsigned long long)boot->clock.measured_hz);
        /* Every window stolen-fast by 3x: outside half-to-double, refused. */
        model_stolen_x = 0;
        model_measured_hz = UINT64_C(3000000000);
        run_case(&k, &s, NULL);
        check(s == AGXW_G17_BOOT_ERR_ARGUMENT && boot->clock.check == AGXW_G17_CLOCK_MISMATCH,
              "every window 3x fast: refused (detail %llx)", (unsigned long long)boot->trace.detail);
        model_measured_hz = 0;
        run_case(&k, &s, NULL);
        check(s == AGXW_G17_BOOT_ERR_ARGUMENT && boot->trace.failed_stage == AGXW_G17_STAGE_ADMIT &&
                  boot->trace.detail == (UINT64_C(0xC0F2000000000000) | 1000000000u) &&
                  boot->clock.check == AGXW_G17_CLOCK_NOT_MEASURED,
              "not measured: refused at the admit (detail %llx)", (unsigned long long)boot->trace.detail);
        /* Every wait expires at its deadline in model wall time at 1 GHz too. */
        model_measured_hz = UINT64_C(1000000000);
        printf("TIMED 1GHZ\n");
        model_counter_base = UINT64_C(26) * 3600u * UINT64_C(1000000000); /* 26 h of uptime at 1 GHz */
        run_case(&k, &s, NULL);
        check(s == 0 && boot->trace.stage == AGXW_G17_STAGE_RUNNING &&
                  boot->trace.timestamp >= model_counter_base,
              "1 GHz with the counter 26 hours into uptime: RUNNING; the raw timestamp read as is "
              "(%llu)", (unsigned long long)boot->trace.timestamp);
        timed_cases();
        model_counter_base = 0;
        model_hz = model_measured_hz = UINT64_C(24000000);
    }

    cold_restart_cases();

    printf("RESULT %s %d\n", failures ? "FAIL" : "PASS", checks);
    return failures ? 1 : 0;
}
#endif /* AGXW_G17_BOOT_MODEL_ONLY */
