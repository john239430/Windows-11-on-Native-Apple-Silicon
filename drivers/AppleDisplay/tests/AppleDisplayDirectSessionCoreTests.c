/* SPDX-License-Identifier: MIT */
/*
 * End-to-end replay of the J813 DCP session (AppleDisplayDirectSessionCore)
 * against a simulated DCP.
 *
 * The simulated firmware is written from the Linux e50ba38 protocol notes
 * (side-session notes linux-j813-dcp-startup-spec.md sections 1-3), not from
 * our codecs: it decodes every mailbox word with its own bit layouts, reaches
 * shared memory only by walking the T8110 tables the driver wrote (TTBR root
 * indexed by DVA bits 35:25, then the leaf by 24:14, as the boot-56 probe
 * walked the real tables, including the subpage window), and records a
 * violation for every rule in
 * tests/DIRECT-SESSION-FAILURE-MODEL.md. Physical pages are scattered and sit
 * above bit 40, like Windows MDL pages on J813.
 *
 * Every mailbox word is written to a transcript (argv[1] directory, if given)
 * so a run is a repeatable artifact.
 */
#include "../AppleDisplayModeCore.h"
#include "../AppleDisplayDirectSessionCore.h"
#include "../AppleDisplayDirectScanoutCore.h"
#include "../../AppleDart/AppleDartT8110HandoffMmioCore.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(cond)                                                          \
    do {                                                                     \
        if (!(cond)) {                                                       \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, \
                    #cond);                                                  \
            exit(1);                                                         \
        }                                                                    \
    } while (0)

#define PAGE 0x4000u
#define POOL_PAGES 1024u
#define POOL_PA UINT64_C(0x10800000000)  /* "Windows RAM" for the driver */
#define CARVE_PA UINT64_C(0x10000200000) /* iBoot/DCP-private tables */
#define FB_PA UINT64_C(0x103e1e40000)
#define FB_IOVA UINT64_C(0x10001f34000)
#define CRASHLOG_IOVA UINT64_C(0x10000100000)
#define CRASHLOG_PA UINT64_C(0x100002cc000)
#define OSLOG_IOVA UINT64_C(0x10000110000)
#define OSLOG_PA UINT64_C(0x100002d4000)
#define OSLOG_LOG_MSG ((UINT64_C(2) << 56) | 0x10u)
#define GENMASK64(h, l) (((~UINT64_C(0)) >> (63 - (h))) & ~((UINT64_C(1) << (l)) - 1))

/* ------------------------------------------------------------------ */
/* Scenario knobs                                                       */
/* ------------------------------------------------------------------ */

struct scenario {
    uint32_t stride;          /* AFK ring header stride: 0x40 or 0x80 */
    int afk_init_ack;         /* firmware sends RBEP_INIT_ACK */
    int afk_start_ack;        /* firmware sends RBEP_START_ACK */
    int init_complete;        /* firmware answers SET_SHMEM */
    int busy_arena_stream;    /* -1, or a stream whose slot 6 is taken */
    int report_nits;          /* D300 at A412 and after every swap (5d) */
    int reject_submit;        /* A408 answers status 5 */
    unsigned reject_nth;      /* only the Nth A408 answers status 5 */
    uint64_t vblank_us;       /* gate 8: D590 this long after A408 (0: at once) */
};

/* ------------------------------------------------------------------ */
/* Simulated memory and DART                                           */
/* ------------------------------------------------------------------ */

struct page_map {
    uint64_t pa;
    uint8_t *host;
};

struct alloc_rec {
    uint8_t *host;
    uint64_t *phys;
    size_t pages;
    int released;
    int handed;              /* the firmware was given its address */
};

struct call_rec {
    char tag[5];
    unsigned ctx;
    char in_callback[5];
};

struct word {
    char dir;   /* 'A' = AP->DCP, 'I' = DCP->AP */
    uint32_t ep;
    uint64_t payload;
};

#define MAX_PAGES 8192u
#define MAX_ALLOCS 128u
#define MAX_CALLS 128u
#define MAX_WORDS 4096u
#define QUEUE 256u

static struct asi_direct_session session;

static struct sim {
    struct scenario sc;
    /* memory */
    struct page_map map[MAX_PAGES];
    unsigned map_count;
    unsigned pool_cursor;
    struct alloc_rec allocs[MAX_ALLOCS];
    unsigned alloc_count;
    unsigned tables_allocated;
    unsigned released_handed;
    /* DART: the TTBR root table of each stream, which the driver gets. */
    uint64_t *root[ASI_DIRECT_STREAM_COUNT];
    uint64_t root_pa[ASI_DIRECT_STREAM_COUNT];
    uint64_t root_before[ASI_DIRECT_STREAM_COUNT][ASI_DIRECT_ROOT_ENTRIES];
    /* C21: what the DART caches of each root page, as of the last
     * whole-stream invalidate (DCP and PIODMA; SCANOUT is range-tracked). */
    uint64_t root_seen[ASI_DIRECT_STREAM_COUNT][ASI_DIRECT_ROOT_ENTRIES];
    uint64_t *iboot_leaf[8];
    uint64_t iboot_leaf_copy[8][2048];
    unsigned iboot_leaf_count;
    unsigned invalidations[ASI_DIRECT_STREAM_COUNT];
    unsigned invalidate_bad_sid;
    /* mailbox */
    struct { uint64_t payload; uint32_t ep; } q[QUEUE];
    unsigned q_head, q_tail;
    uint64_t a2i0;
    int a2i0_valid;
    struct word words[MAX_WORDS];
    unsigned word_count;
    uint64_t clock_us;
    unsigned cpu_reads;
    /* violations */
    unsigned violations;
    char first_violation[200];
    /* RTKit */
    int wake_seen, hello_done, epmap0_done, epmap_done;
    uint32_t system_started_mask;
    int last_system_started;
    int iop_acked, ap_on;
    int s2r;                  /* the S2R stop is expected: 0x201 is legal */
    int s2r_idle;             /* both sides went idle: the CPU may stop */
    unsigned app_started;     /* 0x20, 0x2d, 0x37 in order: count */
    int syslog_ready, ioreport_ready;
    uint64_t syslog_log, ioreport_msg;
    int syslog_echoed, ioreport_echoed;
    uint64_t syslog_late;
    int syslog_late_echoed;
    int oslog_echoed;
    unsigned syslog_owed; /* items 88-95: extra SYSLOG_LOG echoes owed */
    uint64_t syslog_iova, ioreport_iova;
    /* AFK */
    int afk_init_seen, afk_rings_sent, afk_started;
    uint64_t afk_dva;
    uint32_t afk_tx_base, afk_rx_base, afk_bufsz;
    uint32_t afk_rx_wptr;
    unsigned afk_batches;
    /* remote allocator */
    unsigned remote_sent;
    /* IOMFB */
    int shmem_set;
    uint64_t shmem_dva;
    int cmd_pending;
    uint32_t cmd_off, cmd_len, cmd_reply_off, cmd_out_len;
    char cmd_tag[5];
    int cb_pending;
    char cb_tag[5];
    uint32_t cb_in_len, cb_out_len;
    unsigned storm_index;
    int storm_active;
    struct call_rec calls[MAX_CALLS];
    unsigned call_count;
    unsigned a411;
    uint8_t cb_reply[0x1100];
    /* storm results */
    uint8_t d121_ok, d000_ok, d206_ok, d207_ok, d582_ok;
    uint64_t d451_dva, d451_pa[2];
    uint32_t d451_id, d452_id;
    uint64_t d452_dva;
    int d451_checked, d201_checked, d202_checked, d452_checked;
    int d454_452_checked, d454_451_checked, d209_ok, d114_ok;
    /* Swaps (gate 5d). */
    uint32_t next_swap_id;
    uint32_t open_swap_id;
    unsigned swaps_started, swaps_submitted, submits_seen;
    int blank_checked, restore_checked;
    int last_kind;              /* 1 iBoot L10R scanout, 2 Windows BGRA */
    int submit_shows;           /* what the last A408 puts on the panel */
    int shown;                  /* on the panel: -1 unknown, 0 shadow, 1 back,
                                   2 iBoot, 3 blank */
    int pending;                /* submitted, D590 not sent: same codes */
    int hold_d590;              /* gate 8: D590s wait until this is cleared */
    int bgra_submitted;         /* a swap showing one of our buffers went out */
    unsigned sid0_inval_scanning; /* item 69: sid-0 invalidates after that */
    /* Range build: every DART register write the range form made, through
     * the real AppleDartT8110HandoffMmioCore code, and the fault state the
     * simulated DARTs report. */
    uint32_t range_log[2048][2];
    unsigned range_writes, range_calls, range_reads;
    unsigned whole_sid0_calls;
    struct asi_direct_dart_snapshot dart_state;
    /* Rulings E, F: a range command that never completes (1-based call),
     * a whole-stream sid-0 flush that never completes, a DART record that
     * changes after the given range command. */
    unsigned range_stuck_at, whole_stuck_at, dart_move_at;
    uint32_t last_present_nits;
    uint32_t panel_nits;
    int async_active;
    unsigned dead_words;        /* item 72: words sent after the crash */
} sim;

/* Callbacks the firmware sends on its own (D590, D300), one at a time. */
struct async_cb {
    char tag[5];
    uint32_t in_len, out_len;
    uint8_t in[0x730];
    uint64_t due_us;          /* gate 8: not sent before this sim time */
    int shows;                /* D590: what goes on the panel, else -1 */
};
#define ASYNC_MAX 16u
static struct async_cb async_q[ASYNC_MAX];
static unsigned async_head, async_tail;

static void violation(const char *fmt, ...)
{
    va_list ap;

    if (sim.violations++ == 0) {
        va_start(ap, fmt);
        vsnprintf(sim.first_violation, sizeof(sim.first_violation), fmt, ap);
        va_end(ap);
    }
}

static void map_page(uint64_t pa, uint8_t *host)
{
    CHECK(sim.map_count < MAX_PAGES);
    sim.map[sim.map_count].pa = pa;
    sim.map[sim.map_count].host = host;
    sim.map_count++;
}

static void unmap_page(uint64_t pa)
{
    for (unsigned i = 0; i < sim.map_count; i++) {
        if (sim.map[i].pa == pa)
            sim.map[i].host = NULL;
    }
}

static uint8_t *host_of(uint64_t pa)
{
    for (unsigned i = 0; i < sim.map_count; i++) {
        if (sim.map[i].pa == (pa & ~(uint64_t)(PAGE - 1)) &&
            sim.map[i].host != NULL)
            return sim.map[i].host + (pa & (PAGE - 1));
    }
    return NULL;
}

/* Scattered pool pages: index * 389 mod 1024 (389 is coprime to 1024). */
static uint64_t next_pool_pa(void)
{
    CHECK(sim.pool_cursor < POOL_PAGES);
    return POOL_PA +
           (uint64_t)((sim.pool_cursor++ * 389u) % POOL_PAGES) * PAGE;
}

static uint8_t *page_alloc(size_t bytes)
{
    uint8_t *p = aligned_alloc(PAGE, bytes);
    CHECK(p != NULL);
    memset(p, 0, bytes);
    return p;
}

static uint8_t *sim_pages[MAX_PAGES];
static unsigned sim_page_count;

static uint8_t *sim_page_alloc(void)
{
    uint8_t *p = page_alloc(PAGE);
    CHECK(sim_page_count < MAX_PAGES);
    sim_pages[sim_page_count++] = p;
    return p;
}

/* Linux io-pgtable-dart, DART2: paddr = (pte & GENMASK(37,10)) << 4. */
static uint64_t pte_pa(uint64_t pte)
{
    return (pte & GENMASK64(37, 10)) << 4;
}

static uint64_t make_pte(uint64_t pa)
{
    return ((pa >> 4) & GENMASK64(37, 10)) | (UINT64_C(0xfff) << 40) | 1u;
}

static uint64_t make_table(uint64_t pa)
{
    return ((pa >> 4) & GENMASK64(37, 10)) | 1u;
}

/* The stream's DVA window is [0x100_0000_0000, +64 GiB) behind TTBR0:
 * root[35:25] -> leaf[24:14]. */
static int translate(unsigned stream, uint64_t dva, uint64_t *pa)
{
    uint64_t e;
    uint64_t *t;

    if (dva < ASI_J813_DVA_BASE || dva - ASI_J813_DVA_BASE >= (UINT64_C(1) << 36))
        return -1;
    e = sim.root[stream][(dva >> 25) & 0x7ff];
    if (!(e & 1))
        return -1;
    t = (uint64_t *)(void *)host_of(pte_pa(e));
    if (t == NULL)
        return -1;
    e = t[(dva >> 14) & 0x7ff];
    if (!(e & 1))
        return -1;
    /* The subpage window must cover the whole page. */
    if (((e >> 40) & 0xfff) != 0xfff || (e >> 52) != 0)
        return -2;
    *pa = pte_pa(e) | (dva & (PAGE - 1));
    return 0;
}

static int dma(unsigned stream, uint64_t dva, void *buf, size_t len, int write)
{
    uint8_t *b = buf;

    while (len != 0) {
        uint64_t pa;
        uint8_t *h;
        size_t chunk = PAGE - (size_t)(dva & (PAGE - 1));

        if (chunk > len)
            chunk = len;
        if (stream != ASI_DIRECT_STREAM_SCANOUT && dva >= ASI_J813_DVA_BASE) {
            unsigned i = (unsigned)((dva >> 25) & 0x7ff);

            if (sim.root[stream][i] != sim.root_seen[stream][i]) {
                violation("DMA through root entry %u of stream %u before an "
                          "invalidate", i, stream);
                return -1;
            }
        }
        if (translate(stream, dva, &pa) != 0 || (h = host_of(pa)) == NULL) {
            violation("DMA fault: stream %u dva 0x%llx", stream,
                      (unsigned long long)dva);
            return -1;
        }
        if (write)
            memcpy(h, b, chunk);
        else
            memcpy(b, h, chunk);
        b += chunk;
        dva += chunk;
        len -= chunk;
    }
    return 0;
}

static int range_mapped_ram(unsigned stream, uint64_t dva, uint64_t len)
{
    for (uint64_t off = 0; off < len; off += PAGE) {
        uint64_t pa;
        if (translate(stream, dva + off, &pa) != 0 || host_of(pa) == NULL)
            return 0;
    }
    return 1;
}

static uint32_t rd32(unsigned stream, uint64_t dva)
{
    uint8_t b[4] = {0};
    (void)dma(stream, dva, b, 4, 0);
    return (uint32_t)b[0] | (uint32_t)b[1] << 8 | (uint32_t)b[2] << 16 |
           (uint32_t)b[3] << 24;
}

static void wr32(unsigned stream, uint64_t dva, uint32_t v)
{
    uint8_t b[4] = {(uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16),
                    (uint8_t)(v >> 24)};
    (void)dma(stream, dva, b, 4, 1);
}

static void put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static void put64(uint8_t *p, uint64_t v)
{
    put32(p, (uint32_t)v);
    put32(p + 4, (uint32_t)(v >> 32));
}

static uint32_t get32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 |
           (uint32_t)p[3] << 24;
}

static uint64_t get64(const uint8_t *p)
{
    return (uint64_t)get32(p) | (uint64_t)get32(p + 4) << 32;
}

/* iBoot's state: TTBR -> L1[0x10] -> root; root slots used by iBoot point at
 * leaf tables with the boot framebuffer and the firmware-placed buffers. */
static uint64_t carve_cursor;

static uint64_t *carve_table(uint64_t *pa)
{
    uint8_t *h = sim_page_alloc();
    *pa = CARVE_PA + carve_cursor;
    carve_cursor += PAGE;
    map_page(*pa, h);
    return (uint64_t *)(void *)h;
}

static void iboot_map(unsigned stream, uint64_t iova, uint64_t pa,
                      uint64_t len)
{
    for (uint64_t off = 0; off < len; off += PAGE) {
        uint64_t v = iova + off;
        uint64_t *root = sim.root[stream];
        uint64_t slot = (v >> 25) & 0x7ff;
        uint64_t *leaf;

        if (!(root[slot] & 1)) {
            uint64_t leaf_pa;
            CHECK(sim.iboot_leaf_count < 8);
            leaf = carve_table(&leaf_pa);
            sim.iboot_leaf[sim.iboot_leaf_count++] = leaf;
            root[slot] = make_table(leaf_pa);
        }
        leaf = (uint64_t *)(void *)host_of(pte_pa(root[slot]));
        leaf[(v >> 14) & 0x7ff] = make_pte(pa + off);
    }
}

/* Probe of boot 56: FB shared by stream 23 and 0; DCP-private runs. */
static void sim_iboot_maps(void)
{
    iboot_map(ASI_DIRECT_STREAM_DCP, FB_IOVA, FB_PA, 0x3f70000);
    iboot_map(ASI_DIRECT_STREAM_SCANOUT, FB_IOVA, FB_PA, 0x3f70000);
    iboot_map(ASI_DIRECT_STREAM_DCP, CRASHLOG_IOVA, CRASHLOG_PA, 0x4000);
    iboot_map(ASI_DIRECT_STREAM_DCP, OSLOG_IOVA, OSLOG_PA, 0x8000);
    iboot_map(ASI_DIRECT_STREAM_DCP, UINT64_C(0x10006000000),
              UINT64_C(0x100002e0000), 0x8000); /* slot 3 */
    iboot_map(ASI_DIRECT_STREAM_PIODMA, UINT64_C(0x10000400000),
              UINT64_C(0x100002f0000), 0x4000);
}

static void sim_snapshot_iboot(void)
{
    for (unsigned s = 0; s < ASI_DIRECT_STREAM_COUNT; s++) {
        memcpy(sim.root_before[s], sim.root[s], sizeof(sim.root_before[s]));
        memcpy(sim.root_seen[s], sim.root[s], sizeof(sim.root_seen[s]));
    }
    for (unsigned i = 0; i < sim.iboot_leaf_count; i++)
        memcpy(sim.iboot_leaf_copy[i], sim.iboot_leaf[i], PAGE);
}

static void sim_free(void)
{
    for (unsigned i = 0; i < sim.alloc_count; i++) {
        free(sim.allocs[i].host);
        free(sim.allocs[i].phys);
    }
    for (unsigned i = 0; i < sim_page_count; i++)
        free(sim_pages[i]);
    sim_page_count = 0;
    memset(&sim, 0, sizeof(sim));
}

static void sim_reset(const struct scenario *sc)
{
    sim_free();
    sim.sc = *sc;
    sim.shown = sim.pending = -1;
    async_head = async_tail = 0;
    sim.next_swap_id = 0x40;
    carve_cursor = 0;
    for (unsigned s = 0; s < ASI_DIRECT_STREAM_COUNT; s++) {
        sim.root[s] = carve_table(&sim.root_pa[s]);
    }
    sim_iboot_maps();
    map_page(CRASHLOG_PA, sim_page_alloc());
    map_page(OSLOG_PA, sim_page_alloc());
    map_page(OSLOG_PA + PAGE, sim_page_alloc());
    if (sc->busy_arena_stream >= 0)
        sim.root[sc->busy_arena_stream][6] = make_table(CARVE_PA + 0x100000);
    sim_snapshot_iboot();
}

/* ------------------------------------------------------------------ */
/* Simulated firmware                                                   */
/* ------------------------------------------------------------------ */

static void fw_send(uint32_t ep, uint64_t payload)
{
    CHECK((sim.q_tail - sim.q_head) < QUEUE);
    sim.q[sim.q_tail % QUEUE].payload = payload;
    sim.q[sim.q_tail % QUEUE].ep = ep;
    sim.q_tail++;
    if (sim.word_count < MAX_WORDS)
        sim.words[sim.word_count++] = (struct word){'I', ep, payload};
}

static uint64_t mgmt(uint64_t type)
{
    return type << 52;
}

/* ---- RTKit management and system endpoints (rtkit.c) ---- */

static const uint8_t system_eps[] = {1, 2, 3, 4, 8, 0xa};

/* Item 72: the J813 firmware says nothing on the crashlog endpoint at boot;
 * its first crashlog message is the crash (boots 77, 83, 85). sim_dead: the
 * crashed firmware answers nothing and sends nothing more. */
static int sim_quiet_crashlog;
static int sim_dead;
/* Item 73: the next A406's ACK comes this late (0: at once); or the clock
 * jumps this far right after the next A406 is answered, as if the waiting
 * thread were descheduled across its deadline with the reply queued. */
static uint64_t sim_late_a406_us;
static uint64_t sim_late_ack_due;
/* Storm callbacks the firmware leaves out at the end: 2 keeps the D451
 * buffer mapped in both streams, as a firmware that holds one would. */
static unsigned sim_storm_drop;
static uint64_t sim_stall_after_a406_us;

static void fw_system_started(uint8_t ep)
{
    switch (ep) {
    case 1: /* crashlog placed by the firmware: Linux sends no reply */
        if (sim_quiet_crashlog)
            break;
        fw_send(1, mgmt(1) | (UINT64_C(4) << 44) |
                       (CRASHLOG_IOVA & GENMASK64(41, 0)));
        break;
    case 2: /* syslog: AP allocates 4 pages of 4 KiB */
        fw_send(2, mgmt(1) | (UINT64_C(4) << 44));
        break;
    case 4:
        fw_send(4, mgmt(1) | (UINT64_C(4) << 44));
        break;
    case 8: /* OSLog placed; then a log message only an S2R session echoes */
        fw_send(8, (UINT64_C(1) << 56) | (UINT64_C(0x8000) << 36) |
                       (OSLOG_IOVA >> 12));
        fw_send(8, OSLOG_LOG_MSG);
        break;
    default:
        break;
    }
}

static void fw_mgmt(uint64_t p)
{
    uint64_t type = (p >> 52) & 0xff;

    switch (type) {
    case 6: /* SET_IOP_PWR_STATE */
        if (sim.s2r && !sim.ap_on && (p & 0xffff) == 0x201) {
            sim.s2r_idle = 1;
            fw_send(0, mgmt(7) | 0x201u);
            break;
        }
        if (sim.wake_seen || (p & 0xffff) != 0x220)
            violation("unexpected SET_IOP_PWR_STATE 0x%llx",
                      (unsigned long long)p);
        sim.wake_seen = 1;
        fw_send(0, mgmt(1) | (UINT64_C(12) << 16) | 11u); /* HELLO 11..12 */
        break;
    case 2: { /* HELLO reply */
        uint64_t min = p & 0xffff, max = (p >> 16) & 0xffff;
        if (!sim.wake_seen || sim.hello_done || min != max || min < 11 ||
            min > 12)
            violation("bad HELLO reply 0x%llx", (unsigned long long)p);
        sim.hello_done = 1;
        fw_send(0, mgmt(8) | 0x51eu); /* EPMAP base 0: 1 2 3 4 8 0xa */
        break;
    }
    case 8: { /* EPMAP reply */
        uint64_t base = (p >> 32) & 7;
        int last = (int)((p >> 51) & 1), more = (int)(p & 1);
        if (!sim.epmap0_done) {
            if (base != 0 || last || !more)
                violation("bad EPMAP reply 0x%llx", (unsigned long long)p);
            sim.epmap0_done = 1;
            fw_send(0, mgmt(8) | (UINT64_C(1) << 51) | (UINT64_C(1) << 32) |
                           (1u << 0) | (1u << 13) | (1u << 23));
        } else {
            if (base != 1 || !last || sim.epmap_done)
                violation("bad last EPMAP reply 0x%llx",
                          (unsigned long long)p);
            sim.epmap_done = 1;
        }
        break;
    }
    case 5: { /* STARTEP */
        uint8_t ep = (uint8_t)((p >> 32) & 0xff);
        if (!(p & 2))
            violation("STARTEP without flag");
        if (ep < 0x20) {
            unsigned idx = 0;
            while (idx < sizeof(system_eps) && system_eps[idx] != ep)
                idx++;
            if (!sim.epmap_done || idx == sizeof(system_eps) ||
                (sim.system_started_mask >> ep) & 1u ||
                (int)ep <= sim.last_system_started)
                violation("system STARTEP 0x%x out of order", ep);
            sim.system_started_mask |= 1u << ep;
            sim.last_system_started = ep;
            fw_system_started(ep);
            if (ep == 0xa) {
                sim.iop_acked = 1;
                fw_send(0, mgmt(7) | 0x20u); /* IOP power ON */
            }
        } else {
            static const uint8_t order[] = {0x20, 0x2d, 0x37};
            if (!sim.ap_on || sim.app_started >= 3 ||
                order[sim.app_started] != ep)
                violation("application STARTEP 0x%x out of order", ep);
            sim.app_started++;
            if (ep == 0x2d) {
                fw_send(0x2d, UINT64_C(0x0040000000001000));
                sim.remote_sent++;
            }
        }
        break;
    }
    case 0xb: /* SET_AP_PWR_STATE */
        if (!sim.iop_acked)
            violation("AP power before IOP power");
        if (sim.s2r && (p & 0xffff) == 0x201) {
            sim.ap_on = 0;
            fw_send(0, mgmt(0xb) | 0x201u);
            break;
        }
        if ((p & 0xffff) != 0x20)
            violation("AP power state 0x%llx", (unsigned long long)(p & 0xffff));
        sim.ap_on = 1;
        fw_send(0, mgmt(0xb) | 0x20u);
        break;
    default:
        violation("unexpected management type 0x%llx",
                  (unsigned long long)type);
    }
}

static void fw_buffer_reply(uint32_t ep, uint64_t p)
{
    uint64_t type = (p >> 52) & 0xff;

    if (ep == 2 && type == 1 && !sim.syslog_ready) {
        uint64_t iova = p & GENMASK64(41, 0);
        if (((p >> 44) & 0xff) != 4 || !range_mapped_ram(0, iova, 0x4000))
            violation("syslog buffer not mapped");
        sim.syslog_ready = 1;
        sim.syslog_iova = iova;
        /* An entry: stride 0x20 + 0x80, context at +8, text at +32. */
        (void)dma(0, iova + 32, "dcp: hello", 10, 1);
        /* SYSLOG_INIT: 0x40 entries of 0x80 bytes (0x2800 of the 0x4000). */
        fw_send(2, mgmt(8) | 0x40u | (UINT64_C(0x80) << 24));
        sim.syslog_log = mgmt(5) | 0u;                      /* SYSLOG_LOG 0 */
        fw_send(2, sim.syslog_log);
        return;
    }
    if (ep == 2 && sim.syslog_ready && p == sim.syslog_log &&
        !sim.syslog_echoed) {
        sim.syslog_echoed = 1;
        return;
    }
    if (ep == 2 && sim.syslog_late != 0 && p == sim.syslog_late &&
        !sim.syslog_late_echoed) {
        sim.syslog_late_echoed = 1;
        return;
    }
    if (ep == 2 && type == 5 && sim.syslog_owed != 0) {
        sim.syslog_owed--;
        return;
    }
    if (ep == 4 && type == 1 && !sim.ioreport_ready) {
        uint64_t iova = p & GENMASK64(41, 0);
        if (((p >> 44) & 0xff) != 4 || !range_mapped_ram(0, iova, 0x4000))
            violation("ioreport buffer not mapped");
        sim.ioreport_ready = 1;
        sim.ioreport_iova = iova;
        sim.ioreport_msg = mgmt(8) | 0x1234u;
        fw_send(4, sim.ioreport_msg);
        return;
    }
    if (ep == 4 && sim.ioreport_ready && p == sim.ioreport_msg &&
        !sim.ioreport_echoed) {
        sim.ioreport_echoed = 1;
        return;
    }
    violation("unexpected message on endpoint %u: 0x%llx", ep,
              (unsigned long long)p);
}

/* ---- AFK system endpoint 0x20 (afk.c) ---- */

#define AFK_TAG 0x5au
#define AFK_RING 0x400u
#define QE_MAGIC 0x20504f49u

static uint64_t afk(uint64_t type)
{
    return type << 48;
}

static uint32_t afk_ring_total(void)
{
    return AFK_RING + 3u * sim.sc.stride;
}

/* ---- EPIC as the H17G firmware writes it (Linux afk.c, afk.h, parser.c) ---- */

enum epic_kind { EPIC_RAW, EPIC_ANNOUNCE, EPIC_MNITS };

/* epic_hdr (16) with the channel at +2, epic_sub_hdr_h17p (8). */
static uint32_t epic_header(uint8_t *p, uint16_t channel, uint8_t subtype)
{
    static uint8_t seq;

    memset(p, 0, 24);
    p[0] = ++seq;
    p[2] = (uint8_t)channel;
    p[3] = (uint8_t)(channel >> 8);
    p[16] = subtype; /* 0x11 announce, 0xc0 standard service */
    p[17] = 0x00;    /* category REPORT */
    return 24;
}

/* parser.c: 4-byte aligned tags {size:24, type:5, padding:2, last:1}. */
static uint32_t ser_tag(uint8_t *p, uint32_t at, uint32_t type, uint32_t size,
                        int last)
{
    at = (at + 3u) & ~3u;
    put32(p + at, (size & 0xffffffu) | type << 24 | (last ? 1u << 31 : 0u));
    return at + 4;
}

static uint32_t ser_str(uint8_t *p, uint32_t at, const char *v, int last)
{
    uint32_t n = (uint32_t)strlen(v) + 1u; /* Apple strings carry the NUL */

    at = ser_tag(p, at, 9, n, last);
    memcpy(p + at, v, n);
    return at + n;
}

static uint32_t ser_int(uint8_t *p, uint32_t at, uint64_t v, int last)
{
    at = ser_tag(p, at, 4, 8, last);
    put64(p + at, v);
    return at + 8;
}

/* systemep.c powerlog_report: {logEvent, mNits, uAmps (unknown, skipped),
 * iDAC, timestamp}. */
static uint32_t epic_mnits(uint8_t *p, uint16_t channel, uint32_t millinits)
{
    uint32_t at = epic_header(p, channel, 0xc0);
    uint8_t *b = p + at;
    uint32_t n = 0;

    put32(b, 0xd3);
    n = ser_tag(b, 4, 1, 5, 1);
    n = ser_str(b, n, "logEvent", 0);
    n = ser_str(b, n, "Display (Event Forward)", 0);
    n = ser_str(b, n, "mNits", 0);
    n = ser_int(b, n, millinits, 0);
    n = ser_str(b, n, "uAmps", 0);
    n = ser_int(b, n, 4321, 0);
    n = ser_str(b, n, "iDAC", 0);
    n = ser_int(b, n, 1234, 0);
    n = ser_str(b, n, "timestamp", 0);
    n = ser_int(b, n, UINT64_C(0x123456789), 1);
    return at + n;
}

static void afk_put_entry(enum epic_kind kind, uint16_t channel,
                          const char *name, uint32_t millinits, uint32_t size)
{
    uint32_t pos = sim.afk_rx_wptr;
    uint64_t data = sim.afk_dva + sim.afk_rx_base + 3u * sim.sc.stride;
    uint8_t qe[16];
    uint8_t payload[0x200];
    uint32_t next, used = 0;

    CHECK(size <= sizeof(payload));
    memset(payload, 0, size);
    if (kind == EPIC_ANNOUNCE) {
        used = epic_header(payload, channel, 0x11);
        memcpy(payload + used, name, strlen(name)); /* char name[32] */
        used += 32;
    } else if (kind == EPIC_MNITS) {
        used = epic_mnits(payload, channel, millinits);
    } else {
        used = epic_header(payload, channel, 0x00);
    }
    CHECK(used <= size);
    put32(qe, QE_MAGIC);
    put32(qe + 4, size);
    put32(qe + 8, 0); /* H17P multiplexes every service on queue channel 0 */
    put32(qe + 12, 0); /* EPIC_TYPE_NOTIFY */
    if (pos + 16u + size > AFK_RING) {
        /* Dummy header where it does not fit; the real one at 0. */
        (void)dma(0, data + pos, qe, 16, 1);
        pos = 0;
    }
    (void)dma(0, data + pos, qe, 16, 1);
    (void)dma(0, data + pos + 16, payload, size, 1);
    next = pos + 16u + size;
    next = (next + sim.sc.stride - 1u) / sim.sc.stride * sim.sc.stride;
    sim.afk_rx_wptr = next == AFK_RING ? 0 : next;
}

static uint32_t afk_rx_rptr(void)
{
    return rd32(0, sim.afk_dva + sim.afk_rx_base + sim.sc.stride);
}

static void afk_batch(unsigned batch)
{
    uint64_t hdr = sim.afk_dva + sim.afk_rx_base;

    if (afk_rx_rptr() != sim.afk_rx_wptr)
        violation("AFK RX ring not drained before batch %u (rptr 0x%x wptr 0x%x)",
                  batch, afk_rx_rptr(), sim.afk_rx_wptr);
    if (batch == 1) {
        afk_put_entry(EPIC_ANNOUNCE, 1, "system", 0, 0x60);
        afk_put_entry(EPIC_ANNOUNCE, 3, "powerlog-service", 0, 0xe0);
        afk_put_entry(EPIC_MNITS, 3, NULL, 140000, 0x150);
    } else if (batch == 2) {
        afk_put_entry(EPIC_MNITS, 3, NULL, 140000, 0x100); /* wraps to 0 */
        afk_put_entry(EPIC_RAW, 1, NULL, 0, 0x20);
    } else {
        /* After a swap: the backlight the firmware now drives. */
        afk_put_entry(EPIC_MNITS, 3, NULL, sim.panel_nits * 1000u, 0x100);
    }
    wr32(0, hdr + 2u * sim.sc.stride, sim.afk_rx_wptr);
    sim.afk_batches++;
    fw_send(0x20, afk(0x85)); /* RBEP_RECV */
}

static void fw_afk(uint64_t p)
{
    uint64_t type = (p >> 48) & 0xffff;

    switch (type) {
    case 0x80: { /* INIT */
        uint32_t blocks;
        if (sim.app_started < 1 || sim.afk_init_seen)
            violation("AFK INIT unexpected");
        sim.afk_init_seen = 1;
        if (sim.sc.afk_init_ack)
            fw_send(0x20, afk(0xa0));
        sim.afk_bufsz = 2u * afk_ring_total();
        blocks = sim.afk_bufsz / 0x40u;
        fw_send(0x20, afk(0x89) | ((uint64_t)blocks << 16) | AFK_TAG);
        break;
    }
    case 0xa1: { /* GETBUF_ACK */
        uint64_t dva = p & GENMASK64(47, 0);
        uint32_t total = afk_ring_total();
        if (!sim.afk_init_seen || sim.afk_rings_sent ||
            !range_mapped_ram(0, dva, sim.afk_bufsz))
            violation("AFK GETBUF_ACK bad: 0x%llx", (unsigned long long)p);
        sim.afk_dva = dva;
        sim.afk_tx_base = 0;
        sim.afk_rx_base = total;
        wr32(0, dva + sim.afk_tx_base, AFK_RING);
        wr32(0, dva + sim.afk_rx_base, AFK_RING);
        fw_send(0x20, afk(0x8a) | ((uint64_t)(sim.afk_tx_base / 0x40) << 32) |
                          ((uint64_t)(total / 0x40) << 16) | AFK_TAG);
        fw_send(0x20, afk(0x8b) | ((uint64_t)(sim.afk_rx_base / 0x40) << 32) |
                          ((uint64_t)(total / 0x40) << 16) | AFK_TAG);
        sim.afk_rings_sent = 1;
        break;
    }
    case 0xa3: /* START */
        if (!sim.afk_rings_sent || sim.afk_started)
            violation("AFK START unexpected");
        sim.afk_started = 1;
        if (sim.sc.afk_start_ack) {
            fw_send(0x20, afk(0x86));
            afk_batch(1);
        }
        break;
    default:
        violation("AP transmitted on the system endpoint: 0x%llx",
                  (unsigned long long)p);
    }
}

/* ---- IOMFB endpoint 0x37 (iomfb.c, tmpl.c, h17p.c) ---- */

#define CTX_CB 0u
#define CTX_CMD 2u
#define CB_BASE 0x60000u

static uint64_t dcpep_word(unsigned ctx, int ack, uint32_t off, uint32_t len)
{
    return 2u | ((uint64_t)ctx << 8) | (ack ? 0x40u : 0u) |
           ((uint64_t)off << 16) | ((uint64_t)len << 32);
}

/* The storm DCP runs inside A401: a subset of what Linux handles, with the
 * nested-call callbacks and every buffer callback. */
struct storm_cb {
    const char *tag;
    uint32_t in_len, out_len;
};

static const struct storm_cb storm[] = {
    {"D121", 0, 4},       {"D582", 8, 4},       {"D000", 0, 4},
    {"D100", 0, 0},       {"D206", 0, 4},       {"D207", 0, 4},
    {"D003", 4, 0x14},    {"D209", 0, 8},       {"D114", 0x1044, 0x1004},
    {"D411", 0x10, 0x1c}, {"D451", 0x14, 0x1c}, {"D201", 0xc, 0x10},
    {"D452", 0x18, 0x14}, {"D454", 4, 1},       {"D202", 0x1a, 0},
    {"D454", 4, 1},
};
#define STORM_COUNT (sizeof(storm) / sizeof(storm[0]))

static void storm_input(unsigned i, uint8_t *in)
{
    memset(in, 0, storm[i].in_len);
    switch (i) {
    case 9: /* D411 map_reg: PIOD window 0 */
        memcpy(in, "PIOD", 4);
        break;
    case 10: /* D451 allocate 0x5000 bytes */
        put64(in + 4, 0x5000);
        break;
    case 11: /* D201 map_piodma(mem_desc_id) */
        put64(in, sim.d451_id);
        break;
    case 12: /* D452 map_physical: 0x40 bytes of disp-3, 8 KiB into a page */
        put64(in, UINT64_C(0x286e02000));
        put64(in + 8, 0x40);
        break;
    case 13: /* D454 release the register mapping */
        put32(in, sim.d452_id);
        break;
    case 14: /* D202 unmap_piodma(id, dva) */
        put64(in, sim.d451_id);
        put64(in + 16, sim.d451_dva);
        break;
    case 15:
        put32(in, sim.d451_id);
        break;
    default:
        break;
    }
}

static void storm_check(unsigned i, const uint8_t *out)
{
    uint64_t pa = 0;

    switch (i) {
    case 0: sim.d121_ok = out[0]; break;
    case 1: sim.d582_ok = 1; break;
    case 2: sim.d000_ok = out[0]; break;
    case 4: sim.d206_ok = out[0]; break;
    case 5: sim.d207_ok = out[0]; break;
    case 7: sim.d209_ok = get64(out) == UINT64_C(1762646400000); break;
    case 8: sim.d114_ok = out[0] == 'd'; break;
    case 10: { /* D451: {paddr, dva, dva_size, id} */
        uint8_t zero[0x8000], buf[0x8000];
        sim.d451_dva = get64(out + 8);
        sim.d451_id = get32(out + 24);
        memset(zero, 0, sizeof(zero));
        if (get64(out) != 0 || get64(out + 16) != 0x5000 || sim.d451_id == 0 ||
            sim.d451_dva < ASI_J813_ARENA_BASE ||
            sim.d451_dva >= ASI_J813_ARENA_BASE + ASI_J813_ARENA_LENGTH ||
            !range_mapped_ram(ASI_DIRECT_STREAM_DCP, sim.d451_dva, 0x8000) ||
            translate(ASI_DIRECT_STREAM_PIODMA, sim.d451_dva, &pa) == 0)
            violation("D451 buffer wrong");
        else if (dma(0, sim.d451_dva, buf, sizeof(buf), 0) == 0 &&
                 memcmp(buf, zero, sizeof(buf)) != 0)
            violation("D451 buffer not zeroed");
        (void)translate(ASI_DIRECT_STREAM_DCP, sim.d451_dva, &sim.d451_pa[0]);
        (void)translate(ASI_DIRECT_STREAM_DCP, sim.d451_dva + PAGE,
                        &sim.d451_pa[1]);
        sim.d451_checked = 1;
        break;
    }
    case 11: { /* D201: same pages at the same DVA in stream 16 */
        uint64_t a = 0, b = 0;
        if (get32(out) != sim.d451_id || get64(out + 4) != sim.d451_dva ||
            translate(ASI_DIRECT_STREAM_PIODMA, sim.d451_dva, &a) != 0 ||
            translate(ASI_DIRECT_STREAM_PIODMA, sim.d451_dva + PAGE, &b) != 0 ||
            a != sim.d451_pa[0] || b != sim.d451_pa[1])
            violation("D201 PIODMA mapping wrong");
        sim.d201_checked = 1;
        break;
    }
    case 12: { /* D452: {dva, size, id} -> the register PA */
        sim.d452_dva = get64(out);
        sim.d452_id = get32(out + 16);
        if (sim.d452_id == 0 ||
            translate(ASI_DIRECT_STREAM_DCP, sim.d452_dva, &pa) != 0 ||
            pa != UINT64_C(0x286e02000) || get64(out + 8) != 0x1000)
            violation("D452 mapping wrong (pa 0x%llx)", (unsigned long long)pa);
        sim.d452_checked = 1;
        break;
    }
    case 13:
        if (out[0] != 1 ||
            translate(ASI_DIRECT_STREAM_DCP, sim.d452_dva, &pa) == 0)
            violation("D454 left the register mapping in place");
        sim.d454_452_checked = 1;
        break;
    case 14:
        if (translate(ASI_DIRECT_STREAM_PIODMA, sim.d451_dva, &pa) == 0)
            violation("D202 left the PIODMA mapping in place");
        sim.d202_checked = 1;
        break;
    case 15:
        if (out[0] != 1 ||
            translate(ASI_DIRECT_STREAM_DCP, sim.d451_dva, &pa) == 0)
            violation("D454 left the buffer mapped");
        sim.d454_451_checked = 1;
        break;
    default:
        break;
    }
}

static void tag_encode(const char *tag, uint8_t *out)
{
    out[0] = (uint8_t)tag[3];
    out[1] = (uint8_t)tag[2];
    out[2] = (uint8_t)tag[1];
    out[3] = (uint8_t)tag[0];
}

static void send_raw(const char *tag, const uint8_t *in, uint32_t in_len,
                     uint32_t out_len)
{
    static uint8_t rec[12 + 0x1044];
    uint32_t len = 12u + in_len + out_len;

    CHECK(in_len <= 0x1044);
    tag_encode(tag, rec);
    put32(rec + 4, in_len);
    put32(rec + 8, out_len);
    memcpy(rec + 12, in, in_len);
    (void)dma(0, sim.shmem_dva + CB_BASE, rec, 12u + in_len, 1);
    sim.cb_pending = 1;
    memcpy(sim.cb_tag, tag, 5);
    sim.cb_in_len = in_len;
    sim.cb_out_len = out_len;
    fw_send(0x37, dcpep_word(CTX_CB, 0, 0, len));
}

static void send_callback(unsigned i)
{
    static uint8_t in[0x1044];

    storm_input(i, in);
    send_raw(storm[i].tag, in, storm[i].in_len, storm[i].out_len);
}

static void async_enqueue(const char *tag, const uint8_t *in, uint32_t in_len,
                          uint32_t out_len)
{
    struct async_cb *a;

    CHECK(async_tail - async_head < ASYNC_MAX && in_len <= sizeof(a->in));
    a = &async_q[async_tail++ % ASYNC_MAX];
    memcpy(a->tag, tag, 5);
    memset(a->in, 0, sizeof(a->in));
    memcpy(a->in, in, in_len);
    a->in_len = in_len;
    a->out_len = out_len;
    a->due_us = 0;
    a->shows = -1;
}

static void async_pump(void)
{
    struct async_cb *a;

    if (sim_dead)
        return;
    if (sim.cb_pending || sim.storm_active || async_head == async_tail ||
        !sim.shmem_set)
        return;
    a = &async_q[async_head % ASYNC_MAX];
    if (a->shows >= 0 && (sim.hold_d590 || sim.clock_us < a->due_us))
        return;
    if (a->shows >= 0) {
        sim.shown = a->shows;  /* latched at vblank, then reported */
        sim.pending = -1;
    }
    sim.async_active = 1;
    send_raw(a->tag, a->in, a->in_len, a->out_len);
}

static void report_nits(uint32_t nits)
{
    uint8_t in[0x10] = {0};

    sim.panel_nits = nits;
    put32(in, 15);              /* NITS */
    put32(in + 4, nits << 16);  /* Brightness_Scale 65536 */
    async_enqueue("D300", in, sizeof(in), 0);
}

static void ack_cmd(void)
{
    sim.cmd_pending = 0;
    fw_send(0x37, dcpep_word(CTX_CMD, 1, 0, 0));
}

static void reply_call(const char *tag, uint64_t reply, uint32_t out_len)
{
    uint8_t out[0x400];

    if (out_len > sizeof(out))
        return;
    memset(out, 0, out_len);
    if (strcmp(tag, "A445") == 0 && out_len >= 8) {
        put32(out, 2560);
        put32(out + 4, 1664);
    } else if (strcmp(tag, "A412") == 0 && out_len >= 1) {
        out[0] = 1;
    }
    (void)dma(0, reply, out, out_len, 1);
}

/* ---- Swaps: iomfb_template.c and the H17G record the firmware reads ---- */

#define SUBMIT_SIZE 0xe9cu
#define R_SWAP_ID 0x098u
#define R_ENABLED 0x14cu
#define R_COMPLETED 0x150u
#define R_BG 0x154u
#define R_NITS 0x35eu
#define R_SURFACES 0x58au
#define R_SURFACE_SIZE 0x22cu
#define R_SURF_IOVA 0xe38u
#define R_SURF_NULL 0xe93u
#define SHADOW_PA UINT64_C(0x1000a6fc000) /* Aura's BGRA shadow on boot 67 */
#define BACK_PA UINT64_C(0x1001a000000)   /* gate 8's second scanout buffer */
#define FB_W 2560u
#define FB_H 1664u
#define FB_STRIDE 10240u
/* Independent producer snapshots for the external-scanout E2E only. The
 * firmware validator still walks actual SID0 page tables for every page. */
#define EXT_PAGES ((FB_STRIDE * FB_H) / PAGE)
static struct {
    uint64_t dva, pages[EXT_PAGES];
    uint8_t *bytes;
    uint32_t seed;
} ext_expected[2];
static uint32_t *external_published_id;
static uint32_t ext_word(uint32_t seed, uint32_t page, uint32_t word)
{
    return seed ^ (page * 0x01010101u) ^ (word * 0x9e3779b9u);
}


static uint64_t binary64(double v)
{
    uint64_t bits;
    memcpy(&bits, &v, sizeof(bits));
    return bits;
}

static void fw_swap_start(uint64_t in, uint32_t in_len, uint32_t out_len)
{
    uint8_t req[0x10], zero[0x10] = {0}, out[8];

    if (in_len != 0x10 || out_len != 8) {
        violation("A406 sizes 0x%x/0x%x", in_len, out_len);
        ack_cmd();
        return;
    }
    (void)dma(0, in, req, sizeof(req), 0);
    if (memcmp(req, zero, sizeof(req)) != 0)
        violation("A406 request not zero (Linux sends zeros on H17)");
    if (sim.open_swap_id != 0)
        violation("A406 while swap 0x%x is still open", sim.open_swap_id);
    sim.open_swap_id = ++sim.next_swap_id;
    sim.swaps_started++;
    put32(out, sim.open_swap_id);
    put32(out + 4, 0);
    (void)dma(0, in + in_len, out, sizeof(out), 1);
    if (sim_late_a406_us != 0) {
        sim_late_ack_due = sim.clock_us + sim_late_a406_us;
        sim_late_a406_us = 0; /* the reply is written; the ACK waits */
        return;
    }
    ack_cmd();
    sim.clock_us += sim_stall_after_a406_us;
    sim_stall_after_a406_us = 0;
}

static void late_ack_pump(void)
{
    if (sim_late_ack_due != 0 && sim.clock_us >= sim_late_ack_due) {
        sim_late_ack_due = 0;
        ack_cmd();
    }
}

static void check_blank(const uint8_t *r)
{
    if (get32(r + R_ENABLED) != 0x80000007u ||
        get32(r + R_COMPLETED) != 0x80000007u ||
        get32(r + R_BG) != 0xff000000u || get64(r + R_NITS) != binary64(0.0))
        violation("blank record: enabled 0x%x bg 0x%x nits 0x%llx",
                  get32(r + R_ENABLED), get32(r + R_BG),
                  (unsigned long long)get64(r + R_NITS));
    for (unsigned i = 0; i < 4; i++)
        if (r[R_SURF_NULL + i] != 1)
            violation("blank record: surface %u not null", i);
    sim.blank_checked = 1;
}

static void check_restore(const uint8_t *r, uint32_t *nits)
{
    const uint8_t *surf = r + R_SURFACES + 2u * R_SURFACE_SIZE;
    uint64_t pa = 0, last = 0;
    double v;

    memcpy(&v, r + R_NITS, sizeof(v));
    *nits = (uint32_t)v;
    if ((get32(r + R_ENABLED) & 0x80000007u) != 0x80000007u ||
        get32(r + R_COMPLETED) != get32(r + R_ENABLED) ||
        get32(r + R_BG) != 0xff000000u)
        violation("restore record: enabled 0x%x bg 0x%x",
                  get32(r + R_ENABLED), get32(r + R_BG));
    for (unsigned i = 0; i < 4; i++)
        if (r[R_SURF_NULL + i] != (i == 2 ? 0 : 1))
            violation("restore record: surface %u null %u", i,
                      r[R_SURF_NULL + i]);
    if (get32(surf + 0x09) == 0x42475241u /* 'ARGB': Windows' BGRA buffer */) {
        uint64_t iova = get64(r + R_SURF_IOVA + 16u);

        if (get32(surf + 0x13) != FB_STRIDE || get32(surf + 0x1f) != FB_W ||
            get32(surf + 0x23) != FB_H)
            violation("BGRA surface geometry");
        /* Every page of it must be one scanout buffer (the shadow, or gate
         * 8's back buffer), through sid 0. */
        uint64_t base = 0, first = 0;

        (void)translate(ASI_DIRECT_STREAM_SCANOUT, iova, &first);
        base = first == BACK_PA ? BACK_PA : SHADOW_PA;
        for (uint64_t off = 0; off < (uint64_t)FB_STRIDE * FB_H; off += PAGE) {
            uint64_t page_pa = 0;
            if (translate(ASI_DIRECT_STREAM_SCANOUT, iova + off, &page_pa) != 0 ||
                page_pa != ((iova == ext_expected[0].dva ||
                             iova == ext_expected[1].dva) ?
                    ext_expected[iova == ext_expected[0].dva ? 0 : 1]
                        .pages[off / PAGE] : base + off)) {
                violation("BGRA surface page 0x%llx not one scanout buffer",
                          (unsigned long long)off);
                break;
            }
        }
        for (unsigned k = 0; k < 2u; k++) {
            if (ext_expected[k].dva != 0 && iova == ext_expected[k].dva) {
                for (uint32_t page = 0; page < EXT_PAGES; page++) {
                    uint64_t page_pa = 0;
                    CHECK(translate(ASI_DIRECT_STREAM_SCANOUT,
                              iova + (uint64_t)page * PAGE, &page_pa) == 0);
                    const uint32_t *words = (const uint32_t *)(const void *)
                        host_of(page_pa);
                    CHECK(words != NULL);
                    for (uint32_t w = 0; w < PAGE / 4u; w++)
                        if (words[w] != ext_word(ext_expected[k].seed, page, w))
                            violation("external GPU producer bytes changed");
                }
            }
        }
        sim.submit_shows = base == BACK_PA ? 1 : 0;
        sim.bgra_submitted = 1;
        sim.last_kind = 2;
    } else if (get64(r + R_SURF_IOVA + 16u) != FB_IOVA ||
        get32(surf + 0x09) != 0x6c313072u /* 'r01l' */ ||
        get32(surf + 0x13) != FB_STRIDE || get32(surf + 0x1f) != FB_W ||
        get32(surf + 0x23) != FB_H) {
        violation("restore surface: iova 0x%llx fmt 0x%x stride %u %ux%u",
                  (unsigned long long)get64(r + R_SURF_IOVA + 16u),
                  get32(surf + 0x09), get32(surf + 0x13), get32(surf + 0x1f),
                  get32(surf + 0x23));
    } else {
        sim.last_kind = 1;
    }
    sim.last_present_nits = (uint32_t)v;
    if (v < 1.0 || v > 500.0 || v != (double)*nits)
        violation("restore nits %f", v);
    /* The scanout reads the surface through stream 0. */
    if (sim.last_kind == 1 &&
        (translate(ASI_DIRECT_STREAM_SCANOUT, FB_IOVA, &pa) != 0 || pa != FB_PA ||
        translate(ASI_DIRECT_STREAM_SCANOUT,
                  FB_IOVA + (uint64_t)FB_STRIDE * FB_H - 1u, &last) != 0))
        violation("restore surface not mapped in stream 0");
    sim.restore_checked = 1;
}

static void fw_swap_submit(uint64_t in, uint32_t in_len, uint32_t out_len)
{
    static uint8_t r[SUBMIT_SIZE];
    uint8_t out[0xc] = {0}, done[0x730] = {0};
    uint32_t nits = 0;
    int reject;

    if (in_len != SUBMIT_SIZE || out_len != 0xc) {
        violation("A408 sizes 0x%x/0x%x", in_len, out_len);
        ack_cmd();
        return;
    }
    (void)dma(0, in, r, sizeof(r), 0);
    if (sim.open_swap_id == 0 || get32(r + R_SWAP_ID) != sim.open_swap_id)
        violation("A408 swap id 0x%x, open 0x%x", get32(r + R_SWAP_ID),
                  sim.open_swap_id);
    if (r[R_SURF_NULL + 2] == 1) {
        check_blank(r);
        sim.submit_shows = 3;
    } else {
        check_restore(r, &nits);
        if (sim.last_kind == 1)
            sim.submit_shows = 2;
    }
    if (external_published_id != NULL &&
        *external_published_id != sim.open_swap_id)
        violation("external swap ID not published before A408");
    sim.submits_seen++;
    reject = sim.sc.reject_submit ||
             (sim.sc.reject_nth != 0 && sim.submits_seen == sim.sc.reject_nth);
    put32(out + 5, reject ? 5u : 0u); /* ret */
    (void)dma(0, in + in_len, out, sizeof(out), 1);
    ack_cmd();
    if (!reject) {
        sim.swaps_submitted++;
        put32(done, sim.open_swap_id);
        async_enqueue("D590", done, sizeof(done), 0);
        async_q[(async_tail - 1u) % ASYNC_MAX].shows = sim.submit_shows;
        async_q[(async_tail - 1u) % ASYNC_MAX].due_us =
            sim.clock_us + sim.sc.vblank_us;
        sim.pending = sim.submit_shows;
        if (sim.sc.report_nits) {
            report_nits(nits);
            if (sim.afk_started)
                afk_batch(3);
        }
    }
    sim.open_swap_id = 0;
}

static void fw_iomfb(uint64_t p)
{
    unsigned type = (unsigned)(p & 0xf);
    unsigned ctx = (unsigned)((p >> 8) & 0xf);
    int ack = (int)((p >> 6) & 1);
    uint32_t off = (uint32_t)((p >> 16) & 0xffff);
    uint32_t len = (uint32_t)(p >> 32);
    uint8_t hdr[12];
    char tag[5];
    uint32_t in_len, out_len;
    uint64_t rec;

    if (!sim.shmem_set) {
        uint64_t dva = p >> 16;
        if (sim.app_started < 3 || type != 0 || ((p >> 4) & 0xf) != 4 ||
            !range_mapped_ram(0, dva, ASI_DIRECT_SESSION_SHMEM_SIZE))
            violation("bad SET_SHMEM 0x%llx", (unsigned long long)p);
        sim.shmem_set = 1;
        sim.shmem_dva = dva;
        if (sim.sc.init_complete)
            fw_send(0x37, (UINT64_C(5) << 48) | 1u); /* INITIALIZED */
        return;
    }
    if (type != 2) {
        violation("IOMFB message type %u", type);
        return;
    }
    if (ack) {
        if (ctx != CTX_CB || !sim.cb_pending) {
            violation("ack on ctx %u without a callback", ctx);
            return;
        }
        (void)dma(0, sim.shmem_dva + CB_BASE + 12u + sim.cb_in_len,
                  sim.cb_reply, sim.cb_out_len, 0);
        sim.cb_pending = 0;
        if (sim.async_active) {
            sim.async_active = 0;
            async_head++;
            return;
        }
        storm_check(sim.storm_index, sim.cb_reply);
        if (++sim.storm_index < STORM_COUNT - sim_storm_drop) {
            send_callback(sim.storm_index);
        } else {
            sim.storm_active = 0;
            ack_cmd(); /* A401 */
        }
        return;
    }
    /* A call. */
    if (off % 0x40u != 0 || len < 12u || off + len > 0x8000u) {
        violation("call record 0x%x+0x%x outside its channel", off, len);
        return;
    }
    rec = sim.shmem_dva + off; /* CB and CMD transmit at 0x0 */
    (void)dma(0, rec, hdr, 12, 0);
    tag[0] = (char)hdr[3];
    tag[1] = (char)hdr[2];
    tag[2] = (char)hdr[1];
    tag[3] = (char)hdr[0];
    tag[4] = 0;
    in_len = get32(hdr + 4);
    out_len = get32(hdr + 8);
    if (12u + in_len + out_len != len)
        violation("%s: length 0x%x != 12+0x%x+0x%x", tag, len, in_len, out_len);
    if (sim.call_count < MAX_CALLS) {
        struct call_rec *c = &sim.calls[sim.call_count++];
        memcpy(c->tag, tag, 5);
        c->ctx = ctx;
        if (sim.cb_pending)
            memcpy(c->in_callback, sim.cb_tag, 5);
        else
            c->in_callback[0] = 0;
    }
    if (strcmp(tag, "A413") == 0 || strcmp(tag, "A471") == 0 ||
        strcmp(tag, "A473") == 0)
        violation("forbidden call %s", tag);
    if (strcmp(tag, "A411") == 0)
        sim.a411++;
    if (sim.cb_pending && sim.async_active && ctx == CTX_CMD) {
        /* A top-level call sent before the AP read our own callback. */
    } else if (sim.cb_pending) {
        /* Nested inside a callback: CTX_CB, and clear of the open A401. */
        if (ctx != CTX_CB)
            violation("%s inside %s on ctx %u", tag, sim.cb_tag, ctx);
        if (sim.cmd_pending && off < sim.cmd_off + sim.cmd_len &&
            sim.cmd_off < off + len)
            violation("%s overlaps the open %s record", tag, sim.cmd_tag);
        reply_call(tag, rec + 12u + in_len, out_len);
        fw_send(0x37, dcpep_word(CTX_CB, 1, 0, 0));
        return;
    }
    if (ctx != CTX_CMD || sim.cmd_pending) {
        violation("%s on ctx %u (command pending %d)", tag, ctx,
                  sim.cmd_pending);
        return;
    }
    sim.cmd_pending = 1;
    sim.cmd_off = off;
    sim.cmd_len = len;
    memcpy(sim.cmd_tag, tag, 5);
    reply_call(tag, rec + 12u + in_len, out_len);
    if (strcmp(tag, "A401") == 0) {
        sim.storm_active = 1;
        sim.storm_index = 0;
        send_callback(0);
        return;
    }
    if (strcmp(tag, "A427") == 0) {
        /* Traffic on the other endpoints while a call waits. */
        if (sim.afk_started && sim.sc.afk_start_ack)
            afk_batch(2);
        fw_send(0x2d, UINT64_C(0x0040000000002000));
        sim.remote_sent++;
    }
    if (strcmp(tag, "A406") == 0) {
        fw_swap_start(rec + 12u, in_len, out_len);
        return;
    }
    if (strcmp(tag, "A408") == 0) {
        fw_swap_submit(rec + 12u, in_len, out_len);
        return;
    }
    ack_cmd();
    if (strcmp(tag, "A534") == 0) {
        static const uint8_t off[4] = {0};

        async_enqueue("D572", off, sizeof(off), 4); /* powerUpDART(0) */
    }
    if (strcmp(tag, "A412") == 0 && sim.sc.report_nits)
        report_nits(140);
}

static void fw_deliver(uint64_t payload, uint32_t ep)
{
    if (sim.word_count < MAX_WORDS)
        sim.words[sim.word_count++] = (struct word){'A', ep, payload};
    if (sim_dead) {
        sim.dead_words++;
        return;
    }
    switch (ep) {
    case 0:
        fw_mgmt(payload);
        break;
    case 2:
    case 4:
        fw_buffer_reply(ep, payload);
        break;
    case 0x20:
        fw_afk(payload);
        break;
    case 0x37:
        fw_iomfb(payload);
        break;
    case 8:
        /* A session with the S2R stop echoes the OSLog counter (Linux:
         * without the echo the DCP refuses its next idle); one without it
         * never does. */
        if (payload != OSLOG_LOG_MSG || sim.oslog_echoed ||
            session.ops.s2r_power_down == NULL ||
            session.ops.s2r_power_up == NULL)
            violation("unexpected OSLog word 0x%llx",
                      (unsigned long long)payload);
        sim.oslog_echoed = 1;
        break;
    default: /* 1 is placed, 0x2d is never answered */
        violation("unexpected message on endpoint 0x%x: 0x%llx", ep,
                  (unsigned long long)payload);
    }
    async_pump();
}

/* A log line after the start: only the service loop can echo it. */
static void fw_syslog_late(void)
{
    (void)dma(0, sim.syslog_iova + 0xa0u + 32u, "dcp: late", 9, 1);
    sim.syslog_late = mgmt(5) | 1u;
    fw_send(2, sim.syslog_late);
}

/* ------------------------------------------------------------------ */
/* Platform ops for the session                                         */
/* ------------------------------------------------------------------ */

static uint32_t op_cpu_read32(void *o, uint32_t off)
{
    (void)o;
    sim.cpu_reads++;
    if (off == NTASI_ASC_CPU_CONTROL)
        return 0x10;
    if (off == NTASI_ASC_CPU_STATUS)
        return 0xec;
    violation("CPU read at 0x%x", off);
    return 0;
}

static uint32_t op_mb_read32(void *o, uint32_t off)
{
    (void)o;
    late_ack_pump();
    if (off == NTASI_ASC_MBOX_A2I_CONTROL)
        return NTASI_ASC_MBOX_CONTROL_EMPTY;
    if (off == NTASI_ASC_MBOX_I2A_CONTROL)
        return sim.q_head == sim.q_tail ? NTASI_ASC_MBOX_CONTROL_EMPTY : 0;
    violation("mailbox read32 at 0x%x", off);
    return 0;
}

static uint64_t op_mb_read64(void *o, uint32_t off)
{
    (void)o;
    if (sim.q_head == sim.q_tail) {
        violation("read of an empty I2A FIFO");
        return 0;
    }
    if (off == NTASI_ASC_MBOX_I2A_RECV0)
        return sim.q[sim.q_head % QUEUE].payload;
    if (off == NTASI_ASC_MBOX_I2A_RECV1)
        return sim.q[sim.q_head++ % QUEUE].ep;
    violation("mailbox read64 at 0x%x", off);
    return 0;
}

static void op_mb_write64(void *o, uint32_t off, uint64_t v)
{
    (void)o;
    if (off == NTASI_ASC_MBOX_A2I_SEND0) {
        sim.a2i0 = v;
        sim.a2i0_valid = 1;
    } else if (off == NTASI_ASC_MBOX_A2I_SEND1 && sim.a2i0_valid) {
        sim.a2i0_valid = 0;
        fw_deliver(sim.a2i0, (uint32_t)v);
    } else {
        violation("mailbox write64 at 0x%x", off);
    }
}

static void op_barrier(void *o)
{
    (void)o;
}

static int op_allocate_pages(void *o, size_t size, struct asi_direct_pages *p)
{
    struct alloc_rec *a;
    size_t n = size / PAGE;

    (void)o;
    CHECK(size % PAGE == 0 && sim.alloc_count < MAX_ALLOCS);
    a = &sim.allocs[sim.alloc_count];
    a->host = page_alloc(size);
    a->phys = calloc(n, sizeof(uint64_t));
    CHECK(a->phys != NULL);
    a->pages = n;
    for (size_t i = 0; i < n; i++) {
        a->phys[i] = next_pool_pa();
        map_page(a->phys[i], a->host + i * PAGE);
    }
    p->cpu_address = a->host;
    p->size = size;
    p->physical_pages = a->phys;
    p->page_count = n;
    p->cookie = (void *)(uintptr_t)(sim.alloc_count + 1u);
    sim.alloc_count++;
    return 0;
}

static void op_release_pages(void *o, struct asi_direct_pages *p)
{
    uintptr_t id = (uintptr_t)p->cookie;
    struct alloc_rec *a;

    (void)o;
    CHECK(id >= 1 && id <= sim.alloc_count);
    a = &sim.allocs[id - 1];
    CHECK(!a->released);
    a->released = 1;
    for (size_t i = 0; i < a->pages; i++) {
        uint64_t ignored;
        for (unsigned s = 0; s < ASI_DIRECT_STREAM_COUNT; s++) {
            for (uint64_t v = ASI_J813_ARENA_BASE;
                 v < ASI_J813_ARENA_BASE + ASI_J813_ARENA_LENGTH; v += PAGE) {
                if (translate(s, v, &ignored) == 0 && ignored == a->phys[i])
                    violation("released page still mapped in stream %u", s);
            }
        }
        unmap_page(a->phys[i]);
    }
}

static int op_allocate_table(void *o, uint64_t **cpu, uint64_t *phys)
{
    uint8_t *h = sim_page_alloc();

    (void)o;
    *phys = next_pool_pa();
    map_page(*phys, h);
    *cpu = (uint64_t *)(void *)h;
    sim.tables_allocated++;
    return 0;
}

static void op_release_table(void *o, uint64_t *cpu, uint64_t phys)
{
    (void)o;
    (void)cpu;
    unmap_page(phys);
}

static int op_invalidate(void *o, uint32_t sid)
{
    (void)o;
    if (sid == ASI_J813_DCP_SID) {
        sim.invalidations[ASI_DIRECT_STREAM_DCP]++;
        memcpy(sim.root_seen[ASI_DIRECT_STREAM_DCP],
               sim.root[ASI_DIRECT_STREAM_DCP],
               sizeof(sim.root_seen[ASI_DIRECT_STREAM_DCP]));
    } else if (sid == ASI_J813_PIODMA_SID) {
        sim.invalidations[ASI_DIRECT_STREAM_PIODMA]++;
        memcpy(sim.root_seen[ASI_DIRECT_STREAM_PIODMA],
               sim.root[ASI_DIRECT_STREAM_PIODMA],
               sizeof(sim.root_seen[ASI_DIRECT_STREAM_PIODMA]));
    }
    else if (sid == ASI_J813_SCANOUT_SID) {
        sim.invalidations[ASI_DIRECT_STREAM_SCANOUT]++;
        if (sim.bgra_submitted)
            sim.sid0_inval_scanning++;
        if (++sim.whole_sid0_calls == sim.whole_stuck_at) {
            sim.clock_us += 2000u;
            return ASI_DIRECT_INVALIDATE_TIMEOUT;
        }
    }
    else
        sim.invalidate_bad_sid++;
    return 0;
}

static int fake_dart_read32(void *context, uint32_t offset, uint32_t *value)
{
    (void)context;
    (void)offset;
    sim.range_reads++;
    if (sim.range_stuck_at != 0 && sim.range_calls == sim.range_stuck_at) {
        sim.clock_us++; /* the platform stalls 1 us per poll */
        *value = 0x80000000u; /* BUSY for good */
        return 0;
    }
    *value = 0; /* TLB_CMD never busy */
    return 0;
}

static int fake_dart_write32(void *context, uint32_t offset, uint32_t value)
{
    (void)context;
    CHECK(sim.range_writes < 2048u);
    sim.range_log[sim.range_writes][0] = offset;
    sim.range_log[sim.range_writes][1] = value;
    sim.range_writes++;
    return 0;
}

static int fake_dart_barrier(void *context)
{
    (void)context;
    CHECK(sim.range_writes < 2048u);
    sim.range_log[sim.range_writes][0] = 0xffffffffu; /* the barrier */
    sim.range_log[sim.range_writes][1] = 0;
    sim.range_writes++;
    return 0;
}

static int op_invalidate_range(void *o, uint32_t sid, uint64_t first,
                               uint64_t last)
{
    static const struct ntasi_dart_t8110_handoff_mmio_io io = {
        NULL, fake_dart_read32, fake_dart_write32, fake_dart_barrier};
    uint32_t reads = 0;

    (void)o;
    CHECK(sid == ASI_J813_SCANOUT_SID);
    sim.range_calls++;
    sim.invalidations[ASI_DIRECT_STREAM_SCANOUT]++;
    if (sim.bgra_submitted)
        sim.sid0_inval_scanning++;
    {
        int st = ntasi_dart_t8110_handoff_invalidate_range(
            &io, sid, first, last, 2000u, &reads);

        if (sim.dart_move_at != 0 && sim.range_calls == sim.dart_move_at)
            sim.dart_state.disp0_bitmap = 1u; /* sid 0 latched a fault */
        if (st == NTASI_DART_T8110_HANDOFF_MMIO_ERR_TIMEOUT)
            return ASI_DIRECT_INVALIDATE_TIMEOUT;
        return st == NTASI_DART_T8110_HANDOFF_MMIO_OK ? 0 : -1;
    }
}

static int op_dart_errors(void *o, struct asi_direct_dart_snapshot *snap)
{
    (void)o;
    snap->disp0_bitmap = sim.dart_state.disp0_bitmap;
    snap->disp0_block = sim.dart_state.disp0_block;
    snap->sid0_status = sim.dart_state.sid0_status;
    snap->sid0_lo = sim.dart_state.sid0_lo;
    snap->sid0_hi = sim.dart_state.sid0_hi;
    snap->dcp_bitmap = sim.dart_state.dcp_bitmap;
    snap->sid23_status = sim.dart_state.sid23_status;
    return 0;
}

static int op_pump(void *o)
{
    (void)o;
    sim.clock_us += 10;
    if (sim.sc.vblank_us != 0)
        async_pump();
    return 0;
}

static uint64_t op_now_us(void *o)
{
    (void)o;
    return ++sim.clock_us;
}

static uint64_t op_wall_ms(void *o)
{
    (void)o;
    return UINT64_C(1762646400000);
}

static int op_prop_alloc(void *o, size_t size, void **buffer)
{
    (void)o;
    *buffer = calloc(1, size);
    return *buffer != NULL ? 0 : -1;
}

static void op_prop_free(void *o, void *buffer)
{
    (void)o;
    free(buffer);
}

static unsigned crashes;

static void op_crashed(void *o, const struct ntasi_rtkit_shared_buffer *c)
{
    (void)o;
    (void)c;
    crashes++;
}

static const struct asi_direct_session_ops ops = {
    .cpu_read32 = op_cpu_read32,
    .mailbox_read32 = op_mb_read32,
    .mailbox_read64 = op_mb_read64,
    .mailbox_write64 = op_mb_write64,
    .dma_read_barrier = op_barrier,
    .dma_write_barrier = op_barrier,
    .allocate_pages = op_allocate_pages,
    .release_pages = op_release_pages,
    .allocate_table = op_allocate_table,
    .release_table = op_release_table,
    .publish_barrier = op_barrier,
    .invalidate = op_invalidate,
    .invalidate_range = op_invalidate_range,
    .dart_errors = op_dart_errors,
    .pump = op_pump,
    .now_us = op_now_us,
    .wall_clock_ms = op_wall_ms,
    .prop_alloc = op_prop_alloc,
    .prop_free = op_prop_free,
    .crashed = op_crashed,
};

static void session_config(struct asi_direct_session_config *cfg)
{
    memset(cfg, 0, sizeof(*cfg));
    for (unsigned s = 0; s < ASI_DIRECT_STREAM_COUNT; s++)
        cfg->roots[s] = sim.root[s];
    memcpy(cfg->regs, asi_direct_dcp_registers, sizeof(cfg->regs));
    cfg->clock_hz = 24000000;
    cfg->poll_limit = 20000;
}

/* The gate record the kernel side writes, built from a simulated run, plus
 * what the decoder must read back from it. */
static void write_gate_record(const char *dir, const char *name, uint32_t arm,
                              int start_status, int service_status,
                              uint32_t service_messages,
                              const struct asi_direct_session *s)
{
    static struct asi_direct_gate gate;
    static uint8_t record[ASI_DIRECT_GATE_RECORD_MAX];
    char path[1024];
    FILE *f;
    size_t n;
    uint64_t bytes = 0;

    memset(&gate, 0, sizeof(gate));
    gate.arm = arm;
    gate.platform_status = ASI_DIRECT_GATE_OK;
    gate.probe_status = 0;
    gate.probe_cpu_control = 0x10;
    gate.probe_i2a_control = NTASI_ASC_MBOX_CONTROL_EMPTY;
    gate.probe_a2i_control = NTASI_ASC_MBOX_CONTROL_EMPTY;
    for (unsigned i = 0; i < ASI_DIRECT_STREAM_COUNT; i++) {
        gate.streams[i].tcr = 1;
        gate.streams[i].pa_width = 42;
        gate.streams[i].root_physical = sim.root_pa[i];
        gate.streams[i].ttbr = (uint32_t)(sim.root_pa[i] >> 12) | 1u;
        gate.streams[i].invalidations = sim.invalidations[i];
    }
    for (unsigned i = 0; i < sim.alloc_count; i++)
        bytes += (uint64_t)sim.allocs[i].pages * PAGE;
    gate.allocations = sim.alloc_count;
    gate.allocated_bytes = bytes;
    gate.tables = sim.tables_allocated;
    gate.start_status = start_status;
    gate.service_status = service_status;
    gate.service_rounds = 1;
    gate.service_messages = service_messages;
    gate.gate_us = sim.clock_us;
    asi_direct_gate_snapshot_syslog(&gate, s);
    CHECK(gate.syslog_length == ASI_DIRECT_GATE_SYSLOG_MAX);
    CHECK(asi_direct_gate_record(&gate, s, record, 0x3ff) == 0);
    n = asi_direct_gate_record(&gate, s, record, sizeof(record));
    CHECK(n == ASI_DIRECT_GATE_FIXED_SIZE + gate.syslog_length);
    CHECK(get32(record) == ASI_DIRECT_GATE_MAGIC && get32(record + 8) == n);
    CHECK(get32(record + 0xc8) == s->step);
    if (dir == NULL)
        return;
    snprintf(path, sizeof(path), "%s/%s.record.bin", dir, name);
    f = fopen(path, "wb");
    CHECK(f != NULL && fwrite(record, 1, n, f) == n);
    fclose(f);
    snprintf(path, sizeof(path), "%s/%s.expect.json", dir, name);
    f = fopen(path, "w");
    CHECK(f != NULL);
    fprintf(f, "{\"gate\":\"%s\",\"verdict\":\"pass\",\"step\":%u,"
               "\"status\":%d,\"stopped_early\":%s,\"start_complete\":%s,"
               "\"afk_entries\":%u,\"callbacks_seen\":%u,"
               "\"remote_alloc\":%u,\"allocations\":%u,"
               "\"service_messages\":%u,\"syslog_contains\":\"dcp: hello\"}\n",
            arm == ASI_DIRECT_GATE_ARM_B ? "5b" : "5c", s->step, s->status,
            s->stopped_early ? "true" : "false",
            s->client.start_complete ? "true" : "false", s->afk_entries,
            s->dcpep.callbacks_seen, s->remote_alloc_messages, sim.alloc_count,
            service_messages);
    fclose(f);
}

/* ------------------------------------------------------------------ */
/* Checks shared by the runs                                            */
/* ------------------------------------------------------------------ */

static void check_iboot_untouched(void)
{
    for (unsigned s = 0; s < ASI_DIRECT_STREAM_COUNT; s++) {
        for (unsigned i = 0; i < ASI_DIRECT_ROOT_ENTRIES; i++) {
            int arena = i >= 4 && i < 12;
            if (!arena && sim.root[s][i] != sim.root_before[s][i])
                violation("stream %u root slot %u rewritten", s, i);
        }
    }
    for (unsigned i = 0; i < sim.iboot_leaf_count; i++) {
        if (memcmp(sim.iboot_leaf[i], sim.iboot_leaf_copy[i], PAGE) != 0)
            violation("iBoot leaf table %u modified", i);
    }
}

static void write_transcript(const char *dir, const char *name,
                             const struct asi_direct_session *s)
{
    char path[1024];
    FILE *f;
    uint64_t h = UINT64_C(0xcbf29ce484222325);

    for (unsigned i = 0; i < sim.word_count; i++) {
        const uint8_t *b = (const uint8_t *)&sim.words[i].payload;
        h = (h ^ (uint8_t)sim.words[i].dir) * UINT64_C(0x100000001b3);
        h = (h ^ (uint8_t)sim.words[i].ep) * UINT64_C(0x100000001b3);
        for (unsigned k = 0; k < 8; k++)
            h = (h ^ b[k]) * UINT64_C(0x100000001b3);
    }
    printf("  %s: %u mailbox words, fnv1a64 %016llx, %u IOMFB calls\n", name,
           sim.word_count, (unsigned long long)h, sim.call_count);
    if (dir == NULL)
        return;
    snprintf(path, sizeof(path), "%s/%s.jsonl", dir, name);
    f = fopen(path, "w");
    CHECK(f != NULL);
    fprintf(f, "{\"run\":\"%s\",\"words\":%u,\"fnv1a64\":\"%016llx\","
               "\"step\":%u,\"status\":%d,\"afk_entries\":%u,"
               "\"afk_init_ack_missing\":%u,\"afk_stride\":%u,"
               "\"remote_alloc_dropped\":%u,\"buffers_mapped\":%u,"
               "\"cpu_writes_refused\":%u,\"violations\":%u}\n",
            name, sim.word_count, (unsigned long long)h, s->step, s->status,
            s->afk_entries, s->afk_init_ack_missing,
            (unsigned)s->afk_stride_blocks * 0x40u, s->remote_alloc_messages,
            s->buffers_mapped, s->cpu_writes_refused, sim.violations);
    for (unsigned i = 0; i < sim.word_count; i++)
        fprintf(f, "{\"dir\":\"%s\",\"ep\":\"0x%02x\",\"payload\":\"0x%016llx\"}\n",
                sim.words[i].dir == 'A' ? "ap>dcp" : "dcp>ap", sim.words[i].ep,
                (unsigned long long)sim.words[i].payload);
    for (unsigned i = 0; i < sim.call_count; i++)
        fprintf(f, "{\"call\":\"%s\",\"ctx\":%u,\"inside\":\"%s\"}\n",
                sim.calls[i].tag, sim.calls[i].ctx, sim.calls[i].in_callback);
    fclose(f);
}

static const char *const expected_calls[] = {
    "A401",
    "A385", "A446", "A039", "A038", "A103", "A445", "A104", "A105",
    "A029", "A468", "A037", "A000", "A380", "A465", /* D121 */
    "A472", /* D582 */
    "A037", /* D000 */
    "A386", /* D100 */
    "A131", /* D206 */
    "A132", /* D207 */
    "A427",
    "A445", "A411", "A445", "A415", "A450",
    "A035", "A035", "A035", "A035", "A035", "A035", "A035", "A035", "A035",
    "A414", "A478", "A457", "A474", "A478", "A476", "A478",
    "A412",
};
#define EXPECTED_CALLS (sizeof(expected_calls) / sizeof(expected_calls[0]))


static void run_full(const char *dir, const char *name,
                     const struct scenario *sc)
{
    struct asi_direct_session_config cfg;
    int status;

    sim_reset(sc);
    crashes = 0;
    session_config(&cfg);
    CHECK(asi_direct_session_init(&session, &ops, NULL, &cfg) ==
          ASI_DIRECT_SESSION_OK);
    status = asi_direct_session_start(&session);
    if (status != ASI_DIRECT_SESSION_OK || sim.violations != 0)
        fprintf(stderr, "%s: status %d step %u cause %d; %u violations: %s\n",
                name, status, session.step, session.cause, sim.violations,
                sim.first_violation);
    CHECK(status == ASI_DIRECT_SESSION_OK);
    CHECK(session.step == ASI_DIRECT_STEP_RUNNING && session.started);
    fw_syslog_late();
    {
        uint32_t handled = 0;
        CHECK(asi_direct_session_service(&session, 64, &handled) ==
              ASI_DIRECT_SESSION_OK);
        CHECK(handled == 1 && sim.syslog_late_echoed);
        write_gate_record(dir, name, ASI_DIRECT_GATE_ARM_C, status,
                          ASI_DIRECT_SESSION_OK, handled, &session);
    }
    check_iboot_untouched();
    write_transcript(dir, name, &session);
    if (sim.violations != 0)
        fprintf(stderr, "%s: %s\n", name, sim.first_violation);
    CHECK(sim.violations == 0);

    /* RTKit: WAKE, ascending STARTEPs, echoes, placed buffers unanswered. */
    CHECK(session.cpu_writes_refused == 0 && crashes == 0);
    CHECK(sim.wake_seen && sim.epmap_done && sim.system_started_mask == 0x51eu);
    CHECK(sim.iop_acked);
    CHECK(sim.ap_on && sim.app_started == 3);
    CHECK(sim.syslog_echoed && sim.ioreport_echoed);
    CHECK(session.rtkit.rtkit.crashlog.device_address == CRASHLOG_IOVA &&
          session.rtkit.rtkit.crashlog.cpu_address == NULL);
    CHECK(session.rtkit.rtkit.oslog.device_address == OSLOG_IOVA);
    /* AFK: rings at the firmware's stride, every entry consumed. */
    CHECK(sim.afk_started && session.afk_started);
    CHECK((uint32_t)session.afk_stride_blocks * 0x40u == sc->stride);
    CHECK(sim.afk_batches == 2 && session.afk_entries == 5);
    CHECK(afk_rx_rptr() == sim.afk_rx_wptr);
    CHECK(session.afk_errors == 0);
    /* EPIC: two announces, powerlog on channel 3, two mNits reports. */
    CHECK(session.sys_announces == 2 && session.powerlog_channel == 3 &&
          session.sys_parse_errors == 0);
    CHECK(session.mnits_reports == 2 && session.last_millinits == 140000 &&
          session.last_idac == 1234 &&
          session.last_mnits_timestamp == INT64_C(0x123456789));
    CHECK(session.afk_init_ack_missing == (sc->afk_init_ack ? 0u : 1u));
    /* Remote allocator: two messages, none answered. */
    CHECK(sim.remote_sent == 2 && session.remote_alloc_messages == 2);
    /* IOMFB: exact Linux call order, contexts, no forbidden calls. */
    CHECK(sim.call_count == EXPECTED_CALLS);
    for (unsigned i = 0; i < EXPECTED_CALLS; i++) {
        CHECK(strcmp(sim.calls[i].tag, expected_calls[i]) == 0);
        CHECK(sim.calls[i].ctx == (i >= 1 && i <= 19 ? CTX_CB : CTX_CMD));
    }
    for (unsigned i = 1; i <= 14; i++)
        CHECK(strcmp(sim.calls[i].in_callback, "D121") == 0);
    CHECK(sim.a411 == 1);
    CHECK(session.client.start_complete && session.client.is_main_display);
    CHECK(session.client.boot_ok && session.client.dfb_width == 2560 &&
          session.client.dfb_height == 1664);
    CHECK(sim.d121_ok == 1 && sim.d000_ok == 1 && sim.d206_ok == 1 &&
          sim.d207_ok == 1 && sim.d582_ok && sim.d209_ok && sim.d114_ok);
    /* Buffers: D451/D201/D452/D454/D202 through the real tables. */
    CHECK(sim.d451_checked && sim.d201_checked && sim.d452_checked &&
          sim.d454_452_checked && sim.d202_checked && sim.d454_451_checked);
    CHECK(session.buffers_mapped == 2 && session.buffer_failures == 0);
    CHECK(sim.invalidations[ASI_DIRECT_STREAM_DCP] != 0 &&
          sim.invalidations[ASI_DIRECT_STREAM_PIODMA] != 0 &&
          sim.invalidations[ASI_DIRECT_STREAM_SCANOUT] == 0 &&
          sim.invalidate_bad_sid == 0);
    CHECK(sim.q_head == sim.q_tail);
}

/* A busy arena slot stops the session before a single mailbox word. */
static void run_busy_arena(unsigned stream)
{
    struct asi_direct_session_config cfg;
    struct scenario sc = {0x40, 1, 1, 1, (int)stream, 0, 0, 0, 0};

    sim_reset(&sc);
    session_config(&cfg);
    CHECK(asi_direct_session_init(&session, &ops, NULL, &cfg) ==
          ASI_DIRECT_SESSION_OK);
    CHECK(asi_direct_session_start(&session) == ASI_DIRECT_SESSION_ERR_ARENA);
    CHECK(session.step == ASI_DIRECT_STEP_ARENA);
    CHECK(session.first_busy_slot == ((stream << 16) | 6u));
    CHECK(sim.word_count == 0 && sim.cpu_reads == 0 && sim.alloc_count == 0);
    check_iboot_untouched();
    CHECK(sim.violations == 0);
}

/* No INITIALIZED: the start ends at a bounded deadline, and every buffer the
 * firmware was given stays allocated and mapped. */
static void run_no_init_complete(void)
{
    struct asi_direct_session_config cfg;
    struct scenario sc = {0x40, 1, 1, 0, -1, 0, 0, 0, 0};
    uint64_t start;

    sim_reset(&sc);
    session_config(&cfg);
    CHECK(asi_direct_session_init(&session, &ops, NULL, &cfg) ==
          ASI_DIRECT_SESSION_OK);
    start = sim.clock_us;
    CHECK(asi_direct_session_start(&session) == ASI_DIRECT_SESSION_ERR_DCPEP);
    CHECK(session.step == ASI_DIRECT_STEP_INIT_COMPLETE);
    CHECK(session.cause == ASI_DCP_DCPEP_RUNTIME_ERR_TIMEOUT);
    CHECK(sim.clock_us - start < UINT64_C(5000000));
    for (unsigned i = 0; i < sim.alloc_count; i++)
        CHECK(!sim.allocs[i].released);
    CHECK(range_mapped_ram(0, sim.shmem_dva, ASI_DIRECT_SESSION_SHMEM_SIZE));
    CHECK(range_mapped_ram(0, sim.afk_dva, sim.afk_bufsz));
    CHECK(range_mapped_ram(0, sim.syslog_iova, 0x4000));
    CHECK(session.cpu_writes_refused == 0);
    check_iboot_untouched();
    CHECK(sim.violations == 0);
}

/* No AFK start ack: Linux's systemep_init() carries on, so does the session. */
static void run_no_afk_start_ack(const char *dir)
{
    struct asi_direct_session_config cfg;
    struct scenario sc = {0x40, 1, 0, 1, -1, 0, 0, 0, 0};

    sim_reset(&sc);
    session_config(&cfg);
    CHECK(asi_direct_session_init(&session, &ops, NULL, &cfg) ==
          ASI_DIRECT_SESSION_OK);
    CHECK(asi_direct_session_start(&session) == ASI_DIRECT_SESSION_OK);
    write_transcript(dir, "j813-session-no-afk-start-ack", &session);
    CHECK(!session.afk_started && session.afk_entries == 0);
    CHECK(session.client.start_complete);
    check_iboot_untouched();
    if (sim.violations != 0)
        fprintf(stderr, "no-afk-start-ack: %s\n", sim.first_violation);
    CHECK(sim.violations == 0);
}

/* Gate 5b: RTKit only. No application endpoint, no IOMFB, and the service
 * loop keeps answering system traffic afterwards. */
static void run_level_b(const char *dir)
{
    struct asi_direct_session_config cfg;
    struct scenario sc = {0x40, 1, 1, 1, -1, 0, 0, 0, 0};
    uint32_t handled = 0;
    int status;

    sim_reset(&sc);
    session_config(&cfg);
    cfg.last_step = ASI_DIRECT_STEP_POWER;
    CHECK(asi_direct_session_init(&session, &ops, NULL, &cfg) ==
          ASI_DIRECT_SESSION_OK);
    status = asi_direct_session_start(&session);
    CHECK(status == ASI_DIRECT_SESSION_OK);
    CHECK(session.step == ASI_DIRECT_STEP_POWER && session.stopped_early &&
          session.serviceable && !session.started);
    CHECK(sim.ap_on && sim.app_started == 0 && !sim.shmem_set &&
          !sim.afk_init_seen && sim.call_count == 0);
    CHECK(sim.syslog_echoed && sim.ioreport_echoed);
    for (unsigned i = 0; i < sim.word_count; i++)
        CHECK(sim.words[i].ep < 0x20u);
    fw_syslog_late();
    CHECK(asi_direct_session_service(&session, 64, &handled) ==
          ASI_DIRECT_SESSION_OK);
    CHECK(handled == 1 && sim.syslog_late_echoed);
    CHECK(session.step_us[ASI_DIRECT_STEP_POWER] >=
          session.step_us[ASI_DIRECT_STEP_RTKIT]);
    write_gate_record(dir, "j813-session-gate5b", ASI_DIRECT_GATE_ARM_B, status,
                      ASI_DIRECT_SESSION_OK, handled, &session);
    write_transcript(dir, "j813-session-gate5b", &session);
    check_iboot_untouched();
    if (sim.violations != 0)
        fprintf(stderr, "gate5b: %s\n", sim.first_violation);
    CHECK(sim.violations == 0 && session.cpu_writes_refused == 0);
}

/* ---- Gate 5d: screen sleep ---- */

static void start_for_5d(const struct scenario *sc)
{
    struct asi_direct_session_config cfg;

    sim_reset(sc);
    session_config(&cfg);
    CHECK(asi_direct_session_init(&session, &ops, NULL, &cfg) ==
          ASI_DIRECT_SESSION_OK);
    CHECK(asi_direct_session_start(&session) == ASI_DIRECT_SESSION_OK);
}

static const struct asi_direct_scanout boot_scanout = {
    FB_IOVA, 0x3f70000, FB_W, FB_H, FB_STRIDE, ASI_DIRECT_SCANOUT_L10R, 0, 0, 0};

static void run_level_d(const char *dir)
{
    static const struct scenario sc = {0x80, 1, 1, 1, -1, 1, 0, 0, 0};
    static struct asi_direct_gate gate;
    static uint8_t record[ASI_DIRECT_GATE_RECORD_MAX];
    struct asi_direct_swap_result *b = &gate.sleep.blank, *r = &gate.sleep.restore;
    uint64_t t0;
    size_t n;

    start_for_5d(&sc);
    memset(&gate, 0, sizeof(gate));
    gate.arm = ASI_DIRECT_GATE_ARM_D;
    t0 = sim.clock_us;
    CHECK(asi_direct_gate_screen_sleep(&session, &gate, &boot_scanout) ==
          ASI_DIRECT_SESSION_OK);
    if (sim.violations != 0)
        fprintf(stderr, "gate5d: %s\n", sim.first_violation);
    CHECK(sim.violations == 0);
    /* Two swaps, one at a time, both checked field by field and completed. */
    CHECK(sim.swaps_started == 2 && sim.swaps_submitted == 2);
    CHECK(sim.blank_checked && sim.restore_checked);
    CHECK(b->status == ASI_DIRECT_SESSION_OK && b->submitted && b->completed &&
          b->start_ret == 0 && b->submit_ret == 0 && b->swap_id == 0x41);
    CHECK(r->status == ASI_DIRECT_SESSION_OK && r->submitted && r->completed &&
          r->swap_id == 0x42 && r->start_us > b->complete_us);
    /* The firmware reported 140 before, 0 while blank, 140 after. */
    CHECK(gate.sleep.nits_before == 140 && gate.sleep.restore_nits == 140);
    CHECK(gate.sleep.hold_reports == 1 && gate.sleep.hold_min_nits == 0 &&
          gate.sleep.hold_last_nits == 0);
    CHECK(gate.sleep.after_reports == 1 && gate.sleep.nits_after == 140);
    /* The powerlog report says the same: 140 nits, 0 while blank, 140. */
    CHECK(gate.sleep.millinits_before == 140000);
    CHECK(gate.sleep.hold_mnits_reports == 1 &&
          gate.sleep.hold_min_millinits == 0);
    CHECK(gate.sleep.after_mnits_reports == 1 &&
          gate.sleep.after_last_millinits == 140000);
    CHECK(sim.panel_nits == 140 && session.client.swap_completions == 2);
    CHECK(sim.clock_us - t0 >= ASI_DIRECT_GATE_BEFORE_BLANK_US +
                                   ASI_DIRECT_GATE_HOLD_US +
                                   ASI_DIRECT_GATE_WATCH_US);
    CHECK(sim.q_head == sim.q_tail && async_head == async_tail);
    check_iboot_untouched();
    CHECK(sim.violations == 0 && session.cpu_writes_refused == 0);
    asi_direct_gate_snapshot_syslog(&gate, &session);
    n = asi_direct_gate_record(&gate, &session, record, sizeof(record));
    CHECK(n != 0 && get32(record + 0x320) == 1 && get32(record + 0x360) == 0x41 &&
          get32(record + 0x398) == 0x42);
    write_transcript(dir, "j813-session-gate5d", &session);
    if (dir != NULL) {
        char path[1024];
        FILE *f;

        snprintf(path, sizeof(path), "%s/j813-session-gate5d.record.bin", dir);
        f = fopen(path, "wb");
        CHECK(f != NULL && fwrite(record, 1, n, f) == n);
        fclose(f);
        snprintf(path, sizeof(path), "%s/j813-session-gate5d.expect.json", dir);
        f = fopen(path, "w");
        CHECK(f != NULL);
        fprintf(f, "{\"gate\":\"5d\",\"verdict\":\"pass\",\"step\":%u,\"status\":0,"
                   "\"blank_completed\":true,\"restore_completed\":true,"
                   "\"nits_before\":140,\"hold_min_nits\":0,\"nits_after\":140,"
                   "\"backlight_off_seen\":true,\"hold_min_millinits\":0,"
                   "\"after_last_millinits\":140000,\"mnits_reports\":4,"
                   "\"syslog_contains\":\"dcp: hello\"}\n",
                session.step);
        fclose(f);
    }
}

/* A408 rejected: the blank fails with the firmware's status and no further
 * swap is issued (item 18). */
static void run_level_d_rejected(void)
{
    static const struct scenario sc = {0x40, 1, 1, 1, -1, 1, 1, 0, 0};
    static struct asi_direct_gate gate;

    start_for_5d(&sc);
    memset(&gate, 0, sizeof(gate));
    CHECK(asi_direct_gate_screen_sleep(&session, &gate, &boot_scanout) ==
          ASI_DIRECT_SESSION_ERR_SWAP);
    CHECK(gate.sleep.blank.submit_ret == 5 && !gate.sleep.blank.submitted);
    CHECK(sim.swaps_started == 1 && gate.sleep.restore.swap_id == 0);
    CHECK(sim.violations == 0);
}

/* A restore surface that does not match the DCP's DFB is refused before
 * any A406 (item 20); the blank still happened. */
static void run_level_d_bad_scanout(void)
{
    static const struct scenario sc = {0x40, 1, 1, 1, -1, 1, 0, 0, 0};
    static struct asi_direct_gate gate;
    struct asi_direct_scanout bad = boot_scanout;

    start_for_5d(&sc);
    memset(&gate, 0, sizeof(gate));
    bad.length = (uint64_t)FB_STRIDE * FB_H - 1u; /* run too short */
    CHECK(asi_direct_gate_screen_sleep(&session, &gate, &bad) ==
          ASI_DIRECT_SESSION_ERR_SCANOUT);
    CHECK(sim.swaps_started == 1 && gate.sleep.blank.completed);
    bad = boot_scanout;
    bad.width = 2561;
    CHECK(asi_direct_session_present_scanout(&session, &bad, 140,
                                           &gate.sleep.restore) ==
          ASI_DIRECT_SESSION_ERR_SCANOUT);
    /* Self-consistent and inside the run, but not the DCP's DFB size. */
    bad = boot_scanout;
    bad.width = FB_W / 2u;
    bad.height = FB_H / 2u;
    bad.stride = FB_STRIDE / 2u;
    CHECK(asi_direct_session_present_scanout(&session, &bad, 140,
                                           &gate.sleep.restore) ==
          ASI_DIRECT_SESSION_ERR_SCANOUT);
    bad = boot_scanout;
    CHECK(asi_direct_session_present_scanout(&session, &bad, 501,
                                           &gate.sleep.restore) ==
          ASI_DIRECT_SESSION_ERR_SCANOUT);
    CHECK(sim.swaps_started == 1 && sim.violations == 0);
}

/* ---- Gate 6: the panel owner ---- */

static void serve(uint64_t us)
{
    uint64_t until = sim.clock_us + us;

    while (sim.clock_us < until) {
        uint32_t handled = 0;

        CHECK(asi_direct_session_service(&session, 64, &handled) ==
              ASI_DIRECT_SESSION_OK);
        if (handled == 0)
            (void)op_pump(NULL);
    }
}

static void run_owner(const char *dir)
{
    static const struct scenario sc = {0x80, 1, 1, 1, -1, 1, 0, 0, 0};
    static struct asi_direct_gate gate;
    static struct asi_direct_owner owner;
    static uint8_t rec[ASI_DIRECT_OWNER_RECORD_SIZE];

    start_for_5d(&sc);
    serve(100000); /* the D300 the firmware sends after A412 */
    memset(&gate, 0, sizeof(gate));
    gate.arm = ASI_DIRECT_GATE_ARM_G;
    CHECK(asi_direct_owner_init(&owner, &session, &gate, &boot_scanout) ==
          ASI_DIRECT_SESSION_OK);
    CHECK(owner.panel_on && owner.saved_nits == 140);
    /* A D0 while on sends nothing (item 30). */
    CHECK(asi_direct_owner_panel_power(&owner, &session, &gate, 1) ==
          ASI_DIRECT_SESSION_OK);
    CHECK(owner.redundant_requests == 1 && sim.swaps_started == 0);
    /* D3: the blank, then the firmware reports 0. */
    CHECK(asi_direct_owner_panel_power(&owner, &session, &gate, 0) ==
          ASI_DIRECT_SESSION_OK);
    CHECK(!owner.panel_on && sim.swaps_started == 1 && sim.blank_checked &&
          gate.sleep.blank.completed && gate.sleep.blank.swap_id == 0x41);
    serve(200000);
    CHECK(gate.sleep.hold_reports == 1 && gate.sleep.hold_min_nits == 0 &&
          gate.sleep.hold_mnits_reports == 1 &&
          gate.sleep.hold_min_millinits == 0);
    CHECK(asi_direct_owner_panel_power(&owner, &session, &gate, 0) ==
          ASI_DIRECT_SESSION_OK);
    CHECK(owner.redundant_requests == 2 && sim.swaps_started == 1);
    /* D0: the restore at the saved level. */
    CHECK(asi_direct_owner_panel_power(&owner, &session, &gate, 1) ==
          ASI_DIRECT_SESSION_OK);
    CHECK(owner.panel_on && sim.swaps_started == 2 && sim.restore_checked &&
          gate.sleep.restore.completed && gate.sleep.restore_nits == 140);
    serve(200000);
    CHECK(gate.sleep.nits_after == 140 &&
          gate.sleep.after_last_millinits == 140000);
    /* A second cycle, as an idle desktop would do. */
    CHECK(asi_direct_owner_panel_power(&owner, &session, &gate, 0) ==
          ASI_DIRECT_SESSION_OK);
    serve(100000);
    CHECK(asi_direct_owner_panel_power(&owner, &session, &gate, 1) ==
          ASI_DIRECT_SESSION_OK);
    serve(100000);
    CHECK(gate.sleep.blank.swap_id == 0x43 && gate.sleep.restore.swap_id == 0x44);
    CHECK(owner.blanks == 2 && owner.restores == 2 && owner.d3_requests == 3 &&
          owner.d0_requests == 3 && owner.blank_failures == 0 &&
          owner.restore_failures == 0 && owner.panel_on);
    CHECK(asi_direct_owner_record(&owner, &gate, &session, rec, sizeof(rec) - 1) == 0);
    CHECK(asi_direct_owner_record(&owner, &gate, &session, rec, sizeof(rec)) ==
          ASI_DIRECT_OWNER_RECORD_SIZE);
    CHECK(get32(rec) == ASI_DIRECT_OWNER_MAGIC && get32(rec + 0x1c) == 2);
    if (dir != NULL) {
        char path[1024];
        FILE *f;

        snprintf(path, sizeof(path), "%s/j813-owner.record.bin", dir);
        f = fopen(path, "wb");
        CHECK(f != NULL && fwrite(rec, 1, sizeof(rec), f) == sizeof(rec));
        fclose(f);
        snprintf(path, sizeof(path), "%s/j813-owner.expect.json", dir);
        f = fopen(path, "w");
        CHECK(f != NULL);
        fprintf(f, "{\"kind\":\"owner\",\"panel_on\":true,\"d3_requests\":3,"
                   "\"d0_requests\":3,\"redundant_requests\":2,\"blanks\":2,"
                   "\"restores\":2,\"blank_failures\":0,\"restore_failures\":0,"
                   "\"saved_nits\":140,\"last_status\":\"ok\"}\n");
        fclose(f);
    }
    check_iboot_untouched();
    if (sim.violations != 0)
        fprintf(stderr, "owner: %s\n", sim.first_violation);
    CHECK(sim.violations == 0 && session.cpu_writes_refused == 0);
}

/* Gate 7: Windows' framebuffer on the panel, brightness (items 37-42). */
/* Range build, item 3: the DART register writes of one owner run, for the
 * differential against Linux (tests/check-direct-range-invalidate.sh). One
 * line per write: "w <offset> <value>", "b" for the barrier. Every command
 * is START, END, barrier, CMD = 0xe100 on chunk ranges of 64 pages; one
 * command per chunk, 17 per buffer. */
static void check_and_dump_ranges(const char *dir, const char *name,
                                  unsigned buffers)
{
    char path[1024];
    FILE *f;

    CHECK(sim.range_calls == 17u * buffers &&
          sim.range_writes == 4u * sim.range_calls &&
          session.range_invalidates == sim.range_calls &&
          session.range_refused == 0 && session.whole_sid0 == 0);
    for (unsigned k = 0; k < sim.range_calls; k++) {
        const uint32_t(*w)[2] = &sim.range_log[4u * k];
        uint32_t chunk = k % 17u, buffer = k / 17u;
        uint32_t start = 0x10008000u + 0x2000u * buffer + 0x100u * chunk;

        CHECK(w[0][0] == 0x98u && w[0][1] == start && w[1][0] == 0xa0u &&
              w[1][1] == start + (chunk < 16u ? 0xfcu : 0x3cu) &&
              w[2][0] == 0xffffffffu && w[3][0] == 0x80u &&
              w[3][1] == 0xe100u);
    }
    if (dir == NULL)
        return;
    snprintf(path, sizeof(path), "%s/%s.writes", dir, name);
    f = fopen(path, "w");
    CHECK(f != NULL);
    for (unsigned i = 0; i < sim.range_writes; i++) {
        if (sim.range_log[i][0] == 0xffffffffu)
            fprintf(f, "b\n");
        else
            fprintf(f, "w 0x%x 0x%x\n", sim.range_log[i][0],
                    sim.range_log[i][1]);
    }
    fclose(f);
}

/* Range build, item 6: the burst on the live gate-8 owner, against the
 * simulated DCP (B1-B9 of the build note). */
static int burst_call(struct asi_direct_owner *owner, uint8_t *io, uint32_t mode,
                      uint32_t number, uint32_t magic)
{
    memset(io, 0, ASI_DIRECT_BURST_IO_SIZE);
    put32(io, magic);
    put32(io + 4, ASI_DIRECT_BURST_VERSION);
    put32(io + 8, number);
    put32(io + 12, mode);
    return asi_direct_owner_burst(owner, &session, ASI_DIRECT_CALLER_ADMIN, io,
                                ASI_DIRECT_BURST_IO_SIZE);
}

static void run_burst(const char *dir, struct asi_direct_owner *owner,
                      const struct asi_direct_gate *gate)
{
    uint8_t io[ASI_DIRECT_BURST_IO_SIZE];
    uint8_t rec[ASI_DIRECT_OWNER_RECORD_SIZE];
    unsigned words = sim.word_count;
    unsigned whole = sim.invalidations[ASI_DIRECT_STREAM_SCANOUT];
    const uint32_t m = ASI_DIRECT_BURST_MAGIC;

    /* B1: switch off: inert, says so, sends and flushes nothing. The flips
     * are put back on (the replay stopped them for item 66) so that quiet
     * has to stop them. */
    owner->flip.enabled = 1;
    CHECK(owner->burst_enabled == 0 && !owner->flip.in_flight);
    for (uint32_t mode = 1; mode <= ASI_DIRECT_BURST_MODE_COLLECT; mode++)
        CHECK(burst_call(owner, io, mode, 1, m) == ASI_DIRECT_BURST_ERR_OFF &&
              (int32_t)get32(io + 0x10) == ASI_DIRECT_BURST_ERR_OFF);
    CHECK(sim.word_count == words && owner->flip.enabled &&
          sim.invalidations[ASI_DIRECT_STREAM_SCANOUT] == whole);
    owner->burst_enabled = 1; /* DcpBurstEnable at the arm's start */
    /* Ruling 02:06: the token check fails closed; each refusal counted,
     * nothing sent. */
    for (uint32_t c = ASI_DIRECT_CALLER_NOT_ADMIN; c < ASI_DIRECT_CALLERS; c++) {
        uint32_t before = owner->burst_refusals;

        memset(io, 0, sizeof(io));
        put32(io, m);
        put32(io + 4, ASI_DIRECT_BURST_VERSION);
        put32(io + 12, ASI_DIRECT_BURST_MODE_QUIET);
        CHECK(asi_direct_owner_burst(owner, &session, c, io, sizeof(io)) ==
                  ASI_DIRECT_BURST_ERR_ADMIN &&
              (int32_t)get32(io + 0x10) == ASI_DIRECT_BURST_ERR_ADMIN &&
              owner->burst_caller_refusals[c] == 1u &&
              owner->burst_refusals == before + 1u && !owner->burst_quiet &&
              sim.word_count == words);
    }
    /* B3 and input: bad magic or mode, steps out of order. */
    CHECK(burst_call(owner, io, ASI_DIRECT_BURST_MODE_QUIET, 0, m + 1u) ==
              ASI_DIRECT_BURST_ERR_INPUT &&
          burst_call(owner, io, 9, 0, m) == ASI_DIRECT_BURST_ERR_INPUT &&
          burst_call(owner, io, ASI_DIRECT_BURST_MODE_CONTROL, 1, m) ==
              ASI_DIRECT_BURST_ERR_ORDER &&
          burst_call(owner, io, ASI_DIRECT_BURST_MODE_BATCH, 1, m) ==
              ASI_DIRECT_BURST_ERR_ORDER);
    CHECK(sim.word_count == words);
    /* Ruling 4: a command pending is not quiet. */
    session.open_swap_id = 0x77;
    CHECK(burst_call(owner, io, ASI_DIRECT_BURST_MODE_QUIET, 0, m) ==
              ASI_DIRECT_BURST_ERR_NOT_QUIET &&
          (get32(io + 0x18) & 2u) != 0 && !owner->burst_quiet);
    session.open_swap_id = 0;
    owner->flip.enabled = 1;
    /* Quiet: flips stopped, nothing in flight or pending. */
    CHECK(burst_call(owner, io, ASI_DIRECT_BURST_MODE_QUIET, 0, m) ==
              ASI_DIRECT_BURST_OK &&
          get32(io + 0x14) == 0 && get32(io + 0x18) == 0 &&
          !owner->flip.enabled && owner->burst_quiet);
    /* Ruling 3d: five exchange-only controls, no flush. */
    whole = sim.invalidations[ASI_DIRECT_STREAM_SCANOUT];
    for (uint32_t n = 1; n <= ASI_DIRECT_BURST_CONTROLS; n++)
        CHECK(burst_call(owner, io, ASI_DIRECT_BURST_MODE_CONTROL, n, m) ==
                  ASI_DIRECT_BURST_OK &&
              get32(io + 0x1c) == 0 && get32(io + 0x20) == n &&
              get32(io + 0x34) == 1 && get32(io + 0x2c) != 0);
    CHECK(sim.invalidations[ASI_DIRECT_STREAM_SCANOUT] == whole &&
          burst_call(owner, io, ASI_DIRECT_BURST_MODE_CONTROL, 6, m) ==
              ASI_DIRECT_BURST_ERR_ORDER &&
          burst_call(owner, io, ASI_DIRECT_BURST_MODE_BATCH, 2, m) ==
              ASI_DIRECT_BURST_ERR_ORDER);
    /* B6: each batch is 17 whole-stream FLUSH_SID(0), then the exchange. */
    for (uint32_t n = 1; n <= 3u; n++) {
        unsigned before = sim.invalidations[ASI_DIRECT_STREAM_SCANOUT];

        CHECK(burst_call(owner, io, ASI_DIRECT_BURST_MODE_BATCH, n, m) ==
                  ASI_DIRECT_BURST_OK &&
              get32(io + 0x1c) == ASI_DIRECT_BURST_FLUSHES &&
              get32(io + 0x24) == n && get32(io + 0x34) == 1 &&
              get32(io + 0x40) != 0 /* the snapshot was taken */ &&
              sim.invalidations[ASI_DIRECT_STREAM_SCANOUT] ==
                  before + ASI_DIRECT_BURST_FLUSHES);
    }
    CHECK(burst_call(owner, io, ASI_DIRECT_BURST_MODE_COLLECT, 0, m) ==
              ASI_DIRECT_BURST_OK &&
          session.dart_collect.taken == 1 && get32(io + 0x40 + 16) == 5u);
    /* B4: a failed exchange (A408 refused) latches for the boot. */
    sim.sc.reject_submit = 1;
    CHECK(burst_call(owner, io, ASI_DIRECT_BURST_MODE_BATCH, 4, m) ==
              ASI_DIRECT_BURST_ERR_EXCHANGE &&
          owner->burst_batches == 3);
    sim.sc.reject_submit = 0;
    CHECK(burst_call(owner, io, ASI_DIRECT_BURST_MODE_BATCH, 4, m) ==
              ASI_DIRECT_BURST_ERR_LATCHED &&
          burst_call(owner, io, ASI_DIRECT_BURST_MODE_BATCH, 5, m) ==
              ASI_DIRECT_BURST_ERR_LATCHED);
    CHECK(asi_direct_owner_record(owner, gate, &session, rec, sizeof(rec)) ==
              ASI_DIRECT_OWNER_RECORD_SIZE &&
          get32(rec + 0x7a0) == 1u && get32(rec + 0x7a4) == 1u &&
          get32(rec + 0x7a8) == 5u && get32(rec + 0x7ac) == 3u &&
          (int32_t)get32(rec + 0x7b0) == ASI_DIRECT_BURST_ERR_EXCHANGE &&
          get32(rec + 0x794) >= 3u * ASI_DIRECT_BURST_FLUSHES &&
          get32(rec + 0x500 + 0x50 * 6u) != 0 /* burst snapshot */ &&
          get32(rec + 0x500 + 0x50 * 3u) != 0 /* first D590 */ &&
          get32(rec + 0x500 + 0x50 * 1u + 12u) == 1u /* front batch */ &&
          get32(rec + 0x500 + 0x50 * 2u + 12u) == 2u /* back batch */ &&
          get32(rec + 0x884) == 1u && get32(rec + 0x888) == 1u &&
          get32(rec + 0x88c) == 1u && get32(rec + 0x890) == 1u &&
          get32(rec + 0x880) >= 4u);
    if (dir != NULL) {
        char path[1024];
        FILE *f;

        snprintf(path, sizeof(path), "%s/j813-owner-burst.record.bin", dir);
        f = fopen(path, "wb");
        CHECK(f != NULL && fwrite(rec, 1, sizeof(rec), f) == sizeof(rec));
        fclose(f);
        snprintf(path, sizeof(path), "%s/j813-owner-burst.expect.json", dir);
        f = fopen(path, "w");
        CHECK(f != NULL);
        fprintf(f, "{\"kind\":\"owner\",\"burst_enabled\":true,"
                   "\"burst_quiet\":true,\"burst_controls\":5,"
                   "\"burst_batches\":3,\"burst_latched\":-507,"
                   "\"range_invalidates\":34,\"map_batches\":2}\n");
        fclose(f);
    }
    /* Ruling 3d: a failed control exchange voids the experiment. */
    owner->burst_latched = 0;
    owner->burst_controls = 0;
    owner->burst_batches = 0;
    sim.sc.reject_submit = 1;
    CHECK(burst_call(owner, io, ASI_DIRECT_BURST_MODE_CONTROL, 1, m) ==
              ASI_DIRECT_BURST_ERR_VOID &&
          burst_call(owner, io, ASI_DIRECT_BURST_MODE_CONTROL, 1, m) ==
              ASI_DIRECT_BURST_ERR_LATCHED);
    sim.sc.reject_submit = 0;
    /* Ruling E: a flush that times out inside a burst batch ends the
     * burst: its own result, no exchange, the owner stopped. */
    owner->burst_latched = 0;
    owner->burst_controls = ASI_DIRECT_BURST_CONTROLS;
    owner->burst_batches = 3;
    sim.whole_stuck_at = sim.whole_sid0_calls + 5u;
    words = sim.word_count;
    CHECK(burst_call(owner, io, ASI_DIRECT_BURST_MODE_BATCH, 4, m) ==
              ASI_DIRECT_BURST_ERR_TIMEOUT &&
          get32(io + 0x1c) == 5u && get32(io + 0x34) == 0 &&
          sim.word_count == words &&
          session.dart_stopped == ASI_DIRECT_STOP_TIMEOUT &&
          session.stop_chunk == (4u << 8 | 5u) &&
          session.stop_command == 0x100u && session.stop_elapsed_us >= 2000u &&
          session.dart_stop.taken == 1 && session.dart_stop.kind == 8u);
    CHECK(burst_call(owner, io, ASI_DIRECT_BURST_MODE_BATCH, 5, m) ==
              ASI_DIRECT_BURST_ERR_LATCHED &&
          asi_direct_session_service(&session, 64, NULL) ==
              ASI_DIRECT_SESSION_ERR_DART_TIMEOUT &&
          sim.word_count == words);
    sim.whole_stuck_at = 0;
    CHECK(sim.violations == 0);
}

/* Rulings E and F on the attach: a range command that times out (the first,
 * or one mid-batch), or a DART record that leaves its baseline after a
 * chunk. Each stops the owner before the first swap: no DCP message after
 * it, the record says which and at which chunk. */
static void run_dart_stops(const char *dir)
{
    static const struct scenario sc = {0x80, 1, 1, 1, -1, 1, 0, 0, 16000};
    static const struct {
        const char *name;
        unsigned stuck, move;
        uint8_t reason;
        uint32_t chunk;
        int status;
    } cases[] = {
        {"timeout-first", 1, 0, ASI_DIRECT_STOP_TIMEOUT, 1,
         ASI_DIRECT_SESSION_ERR_DART_TIMEOUT},
        {"timeout-mid", 9, 0, ASI_DIRECT_STOP_TIMEOUT, 9,
         ASI_DIRECT_SESSION_ERR_DART_TIMEOUT},
        {"moved", 0, 5, ASI_DIRECT_STOP_MOVED, 5, ASI_DIRECT_SESSION_ERR_DART_MOVED},
    };
    static struct asi_direct_gate gate;
    static struct asi_direct_owner owner;
    static uint8_t rec[ASI_DIRECT_OWNER_RECORD_SIZE];
    uint8_t io[ASI_DIRECT_BURST_IO_SIZE];

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        unsigned words;

        sim_dead = 0;
        start_for_5d(&sc);
        serve(100000);
        memset(&gate, 0, sizeof(gate));
        gate.arm = ASI_DIRECT_GATE_ARM_I;
        CHECK(asi_direct_owner_init(&owner, &session, &gate, &boot_scanout) == 0);
        owner.burst_enabled = 1;
        sim.range_stuck_at = cases[i].stuck;
        sim.dart_move_at = cases[i].move;
        CHECK(asi_direct_owner_attach_surfaces(&owner, &session, &gate,
                                             SHADOW_PA, BACK_PA,
                                             (uint64_t)FB_STRIDE * FB_H, FB_W,
                                             FB_H, FB_STRIDE) != 0);
        words = sim.word_count;
        CHECK(session.dart_stopped == cases[i].reason &&
              session.stop_chunk == cases[i].chunk &&
              session.stop_command == 0xe100u && session.stop_stream == 0 &&
              session.range_invalidates == cases[i].chunk &&
              !owner.attach.completed && sim.swaps_started == 0 &&
              session.dart_stop.taken == 1);
        if (cases[i].reason == ASI_DIRECT_STOP_TIMEOUT)
            CHECK(session.stop_elapsed_us >= 2000u &&
                  session.dart_stop.kind == 8u);
        else
            CHECK(session.dart_stop.kind == 9u &&
                  session.dart_stop.disp0_bitmap == 1u);
        /* No DCP exchange after the stop: swaps, service, the escape. */
        CHECK(asi_direct_owner_set_brightness(&owner, &session, &gate, 120) != 0 &&
              asi_direct_session_service(&session, 64, NULL) == cases[i].status &&
              burst_call(&owner, io, ASI_DIRECT_BURST_MODE_QUIET, 0,
                         ASI_DIRECT_BURST_MAGIC) ==
                  (cases[i].reason == ASI_DIRECT_STOP_TIMEOUT
                       ? ASI_DIRECT_BURST_ERR_TIMEOUT
                       : ASI_DIRECT_BURST_ERR_MOVED) &&
              sim.word_count == words);
        CHECK(asi_direct_owner_record(&owner, &gate, &session, rec,
                                    sizeof(rec)) == sizeof(rec) &&
              get32(rec + 0x7c0) == cases[i].reason &&
              get32(rec + 0x7c4) == cases[i].chunk &&
              get32(rec + 0x7cc) == 0xe100u &&
              get32(rec + 0x500 + 0x50 * 7u) == 1u);
        if (dir != NULL) {
            char path[1024];
            FILE *f;

            snprintf(path, sizeof(path), "%s/j813-owner-stop-%s.record.bin",
                     dir, cases[i].name);
            f = fopen(path, "wb");
            CHECK(f != NULL && fwrite(rec, 1, sizeof(rec), f) == sizeof(rec));
            fclose(f);
            snprintf(path, sizeof(path), "%s/j813-owner-stop-%s.expect.json",
                     dir, cases[i].name);
            f = fopen(path, "w");
            CHECK(f != NULL);
            fprintf(f, "{\"kind\":\"owner\",\"stop_reason\":\"%s\","
                       "\"stop_chunk\":%u,\"stop_command\":\"0xe100\"}\n",
                    cases[i].reason == ASI_DIRECT_STOP_TIMEOUT
                        ? "invalidate timeout"
                        : "DART record left baseline",
                    cases[i].chunk);
            fclose(f);
        }
        sim.range_stuck_at = 0;
        sim.dart_move_at = 0;
        CHECK(sim.violations == 0);
    }
}

static void flip_frame(struct asi_direct_owner *owner, int32_t l, int32_t t,
                       int32_t r, int32_t b, uint32_t *index,
                       struct asi_direct_rect *copy);

/* Ruling B: with the switch set and no escape call, the owner behaves
 * exactly as with it clear: every DCP message, every DART register write
 * and the owner record (apart from the switch word, +0x7a0) are the same. */
static void run_switch_trace(void)
{
    static const struct scenario sc = {0x80, 1, 1, 1, -1, 1, 0, 0, 16000};
    static struct asi_direct_gate gate;
    static struct asi_direct_owner owner;
    static struct word words[2][MAX_WORDS];
    static uint32_t ranges[2][2048][2];
    static uint8_t rec[2][ASI_DIRECT_OWNER_RECORD_SIZE];
    unsigned nwords[2], nranges[2];

    for (unsigned set = 0; set < 2u; set++) {
        uint32_t index = 9;
        struct asi_direct_rect copy;

        sim_dead = 0;
        start_for_5d(&sc);
        serve(100000);
        memset(&gate, 0, sizeof(gate));
        gate.arm = ASI_DIRECT_GATE_ARM_I;
        CHECK(asi_direct_owner_init(&owner, &session, &gate, &boot_scanout) == 0);
        owner.burst_enabled = (uint8_t)set; /* as the platform sets it */
        CHECK(asi_direct_owner_attach_surfaces(&owner, &session, &gate,
                                             SHADOW_PA, BACK_PA,
                                             (uint64_t)FB_STRIDE * FB_H, FB_W,
                                             FB_H, FB_STRIDE) == 0);
        flip_frame(&owner, 0, 0, (int32_t)FB_W, (int32_t)FB_H, &index, &copy);
        flip_frame(&owner, 0, 0, 64, 64, &index, &copy);
        flip_frame(&owner, 32, 32, 96, 96, &index, &copy);
        serve(100000);
        nwords[set] = sim.word_count;
        memcpy(words[set], sim.words, sizeof(sim.words[0]) * sim.word_count);
        nranges[set] = sim.range_writes;
        memcpy(ranges[set], sim.range_log, sizeof(sim.range_log));
        CHECK(asi_direct_owner_record(&owner, &gate, &session, rec[set],
                                    sizeof(rec[set])) == sizeof(rec[set]));
        CHECK(sim.violations == 0);
    }
    CHECK(nwords[0] == nwords[1] && nranges[0] == nranges[1] &&
          nranges[0] == 4u * 34u);
    for (unsigned i = 0; i < nwords[0]; i++)
        CHECK(words[0][i].dir == words[1][i].dir &&
              words[0][i].ep == words[1][i].ep &&
              words[0][i].payload == words[1][i].payload);
    CHECK(memcmp(ranges[0], ranges[1], sizeof(ranges[0])) == 0);
    CHECK(get32(rec[0] + 0x7a0) == 0 && get32(rec[1] + 0x7a0) == 1u);
    put32(rec[1] + 0x7a0, 0);
    CHECK(memcmp(rec[0], rec[1], sizeof(rec[0])) == 0);
    printf("J813 range build: switch set vs clear, no escape: %u DCP words, "
           "%u DART writes, owner record equal but +0x7a0\n",
           nwords[0], nranges[0]);
}

static void run_owner_surface(const char *dir)
{
    static const struct scenario sc = {0x80, 1, 1, 1, -1, 1, 0, 0, 0};
    static struct asi_direct_gate gate;
    static struct asi_direct_owner owner;
    static uint8_t rec[ASI_DIRECT_OWNER_RECORD_SIZE];
    unsigned before;

    start_for_5d(&sc);
    serve(100000);
    memset(&gate, 0, sizeof(gate));
    gate.arm = ASI_DIRECT_GATE_ARM_H;
    CHECK(asi_direct_owner_init(&owner, &session, &gate, &boot_scanout) == 0);
    /* Attach while on: one BGRA swap of the shadow, at the current level. */
    CHECK(asi_direct_owner_attach_surface(&owner, &session, &gate, SHADOW_PA,
                                        FB_W, FB_H, FB_STRIDE) == 0);
    CHECK(owner.surface_attached && owner.attach.completed &&
          sim.last_kind == 2 && sim.last_present_nits == 140);
    /* Brightness while on: a present at that level, then the firmware says so. */
    CHECK(asi_direct_owner_set_brightness(&owner, &session, &gate, 70) == 0);
    CHECK(sim.last_kind == 2 && sim.last_present_nits == 70 &&
          owner.saved_nits == 70 && owner.brightness_sets == 1);
    serve(100000);
    CHECK(session.client.reported_nits == 70 && session.last_millinits == 70000);
    /* Off; a level set while off is only remembered (item 38). */
    CHECK(asi_direct_owner_panel_power(&owner, &session, &gate, 0) == 0);
    before = sim.swaps_started;
    CHECK(asi_direct_owner_set_brightness(&owner, &session, &gate, 200) == 0);
    CHECK(sim.swaps_started == before && owner.brightness_deferred == 1 &&
          owner.saved_nits == 200);
    /* On: Windows' surface again, at the remembered level. */
    CHECK(asi_direct_owner_panel_power(&owner, &session, &gate, 1) == 0);
    CHECK(sim.last_kind == 2 && sim.last_present_nits == 200);
    /* Clamped (item 39). */
    CHECK(asi_direct_owner_set_brightness(&owner, &session, &gate, 0) == 0 &&
          sim.last_present_nits == 1);
    CHECK(asi_direct_owner_set_brightness(&owner, &session, &gate, 9999) == 0 &&
          sim.last_present_nits == 500);
    serve(100000);
    CHECK(asi_direct_owner_record(&owner, &gate, &session, rec, sizeof(rec)) ==
          ASI_DIRECT_OWNER_RECORD_SIZE);
    check_and_dump_ranges(dir, "j813-range-gate7", 1); /* gate 7: front */
    if (dir != NULL) {
        char path[1024];
        FILE *f;

        snprintf(path, sizeof(path), "%s/j813-owner-surface.record.bin", dir);
        f = fopen(path, "wb");
        CHECK(f != NULL && fwrite(rec, 1, sizeof(rec), f) == sizeof(rec));
        fclose(f);
        snprintf(path, sizeof(path), "%s/j813-owner-surface.expect.json", dir);
        f = fopen(path, "w");
        CHECK(f != NULL);
        fprintf(f, "{\"kind\":\"owner\",\"panel_on\":true,\"surface_attached\":true,"
                   "\"attach_status\":\"ok\",\"surface_physical\":\"0x1000a6fc000\","
                   "\"brightness_sets\":3,\"brightness_deferred\":1,"
                   "\"brightness_failures\":0,\"last_brightness_nits\":500,"
                   "\"saved_nits\":500,\"blanks\":1,\"restores\":1}\n");
        fclose(f);
    }
    check_iboot_untouched();
    if (sim.violations != 0)
        fprintf(stderr, "owner-surface: %s\n", sim.first_violation);
    CHECK(sim.violations == 0 && session.cpu_writes_refused == 0);
}

/* Attach while off sends nothing; a bad buffer is refused and the panel
 * keeps iBoot's scanout (items 37, 38). */
static void run_owner_surface_edges(void)
{
    static const struct scenario sc = {0x40, 1, 1, 1, -1, 1, 0, 0, 0};
    static struct asi_direct_gate gate;
    static struct asi_direct_owner owner;
    unsigned before;

    start_for_5d(&sc);
    serve(100000);
    memset(&gate, 0, sizeof(gate));
    CHECK(asi_direct_owner_init(&owner, &session, &gate, &boot_scanout) == 0);
    CHECK(asi_direct_owner_panel_power(&owner, &session, &gate, 0) == 0);
    before = sim.swaps_started;
    CHECK(asi_direct_owner_attach_surface(&owner, &session, &gate, SHADOW_PA,
                                        FB_W, FB_H, FB_STRIDE) == 0);
    CHECK(owner.surface_attached && sim.swaps_started == before);
    CHECK(asi_direct_owner_panel_power(&owner, &session, &gate, 1) == 0);
    CHECK(sim.last_kind == 2 && sim.violations == 0);

    start_for_5d(&sc);
    serve(100000);
    memset(&gate, 0, sizeof(gate));
    CHECK(asi_direct_owner_init(&owner, &session, &gate, &boot_scanout) == 0);
    before = sim.swaps_started;
    CHECK(asi_direct_owner_attach_surface(&owner, &session, &gate,
                                        SHADOW_PA + 0x1000u, FB_W, FB_H,
                                        FB_STRIDE) != 0);
    CHECK(asi_direct_owner_attach_surface(&owner, &session, &gate, SHADOW_PA,
                                        FB_W / 2u, FB_H, FB_STRIDE) != 0);
    CHECK(!owner.surface_attached && sim.swaps_started == before);
    CHECK(asi_direct_owner_panel_power(&owner, &session, &gate, 0) == 0);
    CHECK(asi_direct_owner_panel_power(&owner, &session, &gate, 1) == 0);
    CHECK(sim.last_kind == 1 && sim.violations == 0);
}

/* Item 32: a rejected swap changes nothing; the next request tries again. */
static void run_owner_failures(void)
{
    static const struct scenario restore_rejected = {0x40, 1, 1, 1, -1, 1, 0, 2, 0};
    static const struct scenario blank_rejected = {0x40, 1, 1, 1, -1, 1, 0, 1, 0};
    static struct asi_direct_gate gate;
    static struct asi_direct_owner owner;

    start_for_5d(&restore_rejected);
    serve(100000);
    memset(&gate, 0, sizeof(gate));
    CHECK(asi_direct_owner_init(&owner, &session, &gate, &boot_scanout) == 0);
    CHECK(asi_direct_owner_panel_power(&owner, &session, &gate, 0) == 0);
    CHECK(asi_direct_owner_panel_power(&owner, &session, &gate, 1) ==
          ASI_DIRECT_SESSION_ERR_SWAP);
    CHECK(!owner.panel_on && owner.restore_failures == 1 &&
          gate.sleep.restore.submit_ret == 5);
    CHECK(asi_direct_owner_panel_power(&owner, &session, &gate, 1) == 0);
    CHECK(owner.panel_on && owner.restores == 1 && sim.swaps_started == 3);
    CHECK(sim.violations == 0);

    start_for_5d(&blank_rejected);
    serve(100000);
    memset(&gate, 0, sizeof(gate));
    CHECK(asi_direct_owner_init(&owner, &session, &gate, &boot_scanout) == 0);
    CHECK(asi_direct_owner_panel_power(&owner, &session, &gate, 0) ==
          ASI_DIRECT_SESSION_ERR_SWAP);
    CHECK(owner.panel_on && owner.blank_failures == 1 && owner.blanks == 0);
    CHECK(asi_direct_owner_panel_power(&owner, &session, &gate, 0) == 0);
    CHECK(!owner.panel_on && owner.blanks == 1 && sim.violations == 0);
}

/* Gate 8: vsync-paced, tear-free flips (items 55-67). The simulated DCP
 * latches a submitted buffer a "vblank" after A408 and only then sends D590;
 * sim.shown / sim.pending say what the panel shows and what is queued. */
static void flip_frame(struct asi_direct_owner *owner, int32_t l, int32_t t,
                       int32_t r, int32_t b, uint32_t *index,
                       struct asi_direct_rect *copy)
{
    struct asi_direct_rect d = {l, t, r, b};
    int valid = 0;

    CHECK(asi_direct_owner_flip_begin(owner, &session, &d, index, copy, &valid) ==
          ASI_DIRECT_SESSION_OK);
    /* Item 55: never the buffer on the panel or the one queued for it
     * (item 71: a degraded owner draws the front on purpose). */
    if (owner->panel_on && !owner->flip.degraded)
        CHECK((int)*index != sim.shown && (int)*index != sim.pending);
    /* The copy covers the damage, clipped to the screen. */
    l = l < 0 ? 0 : l;
    t = t < 0 ? 0 : t;
    r = r > (int32_t)FB_W ? (int32_t)FB_W : r;
    b = b > (int32_t)FB_H ? (int32_t)FB_H : b;
    CHECK(valid && copy->left <= l && copy->top <= t && copy->right >= r &&
          copy->bottom >= b);
    CHECK(asi_direct_owner_flip_commit(owner, &session, 1) == ASI_DIRECT_SESSION_OK);
}

static void run_owner_flips(const char *dir)
{
    static const struct scenario sc = {0x80, 1, 1, 1, -1, 1, 0, 0, 16000};
    static struct asi_direct_gate gate;
    static struct asi_direct_owner owner;
    static uint8_t rec[ASI_DIRECT_OWNER_RECORD_SIZE];
    struct asi_direct_rect copy, d;
    uint32_t index = 9, flips;
    unsigned before;
    int valid = 0;

    start_for_5d(&sc);
    serve(100000);
    memset(&gate, 0, sizeof(gate));
    gate.arm = ASI_DIRECT_GATE_ARM_I;
    CHECK(asi_direct_owner_init(&owner, &session, &gate, &boot_scanout) == 0);
    /* Item 61: no flips without an attached surface, or with a wrong size. */
    CHECK(asi_direct_owner_flip_enable(&owner, &session, BACK_PA,
                                     (uint64_t)FB_STRIDE * FB_H) != 0 &&
          !owner.flip.enabled);
    CHECK(asi_direct_owner_flip_begin(&owner, &session, NULL, &index, &copy,
                                    &valid) == ASI_DIRECT_SESSION_ERR_STATE);
    /* Items 69, 70: both buffers mapped, each at its own DART window,
     * before the swap that shows the first. */
    CHECK(asi_direct_owner_attach_surfaces(&owner, &session, &gate, SHADOW_PA,
                                         BACK_PA, (uint64_t)FB_STRIDE * FB_H,
                                         FB_W, FB_H, FB_STRIDE) == 0);
    CHECK(owner.attach.completed && sim.shown == 0 && owner.flip.enabled &&
          owner.flip.front == 0 && owner.flip.enable_status == 0);
    CHECK(owner.flip.buffer[0].iova % 0x2000000u == 0 &&
          owner.flip.buffer[1].iova % 0x2000000u == 0 &&
          owner.flip.buffer[1].iova != owner.flip.buffer[0].iova);
    CHECK(sim.sid0_inval_scanning == 0);

    /* Frame 1 goes to the back buffer, whole screen (item 57). */
    flip_frame(&owner, 10, 10, 100, 100, &index, &copy);
    CHECK(index == 1 && copy.left == 0 && copy.top == 0 &&
          copy.right == (int32_t)FB_W && copy.bottom == (int32_t)FB_H);
    CHECK(owner.flip.in_flight && sim.pending == 1 && sim.shown == 0);
    /* Frame 2 at once: waits for the vblank, then the old front, which
     * still lacks everything (it never had the source's frame). */
    flip_frame(&owner, 200, 200, 300, 300, &index, &copy);
    CHECK(index == 0 && owner.flip.front == 1 && sim.shown == 1 &&
          copy.right == (int32_t)FB_W && owner.flip.waits >= 1 &&
          owner.flip.max_wait_us > 0);
    /* Frame 3: buffer 1 lacks only frames 2 and 3 (bounding box). */
    flip_frame(&owner, 5, 5, 6, 6, &index, &copy);
    CHECK(index == 1 && copy.left == 5 && copy.top == 5 && copy.right == 300 &&
          copy.bottom == 300);
    /* Damage is clipped to the screen. */
    flip_frame(&owner, -50, -50, 10000, 2, &index, &copy);
    CHECK(index == 0 && copy.left == 0 && copy.top == 0 &&
          copy.right == (int32_t)FB_W);

    /* Items 60, 63: brightness waits for the flip, presents the new front. */
    CHECK(owner.flip.in_flight);
    CHECK(asi_direct_owner_set_brightness(&owner, &session, &gate, 100) == 0);
    CHECK(!owner.flip.in_flight && owner.flip.front == 0 && sim.shown == 0 &&
          sim.last_present_nits == 100 && owner.surface_physical == SHADOW_PA);
    serve(50000);

    /* Item 59: off, a frame goes to the front and lights nothing. */
    CHECK(asi_direct_owner_panel_power(&owner, &session, &gate, 0) == 0);
    serve(50000);
    CHECK(sim.shown == 3);
    before = sim.swaps_started;
    flip_frame(&owner, 0, 0, 10, 10, &index, &copy);
    CHECK(index == owner.flip.front && sim.swaps_started == before &&
          owner.flip.front_draws == 1);
    CHECK(copy.right == 10 && copy.bottom == 10); /* the front had the rest */
    /* On: the restore shows the front, at the saved level. */
    CHECK(asi_direct_owner_panel_power(&owner, &session, &gate, 1) == 0);
    serve(50000);
    CHECK(sim.shown == (int)owner.flip.front && sim.last_present_nits == 100);

    /* Item 56: no D590 in time: skipped, nothing lost. */
    flip_frame(&owner, 0, 0, 1, 1, &index, &copy);
    sim.hold_d590 = 1;
    d = (struct asi_direct_rect){700, 700, 800, 800};
    CHECK(asi_direct_owner_flip_begin(&owner, &session, &d, &index, &copy,
                                    &valid) == ASI_DIRECT_SESSION_ERR_BUSY);
    CHECK(owner.flip.wait_timeouts == 1 && owner.flip.in_flight);
    sim.hold_d590 = 0;
    d = (struct asi_direct_rect){0, 0, 2, 2};
    CHECK(asi_direct_owner_flip_begin(&owner, &session, &d, &index, &copy,
                                    &valid) == 0);
    CHECK(valid && copy.right >= 800 && copy.bottom >= 800 &&
          (int)index != sim.shown);
    /* A failed copy: no flip, the region stays owed. */
    flips = owner.flip.flips;
    CHECK(asi_direct_owner_flip_commit(&owner, &session, 0) == 0);
    CHECK(owner.flip.flips == flips && owner.flip.copy_failures == 1);
    CHECK(asi_direct_owner_flip_begin(&owner, &session, NULL, &index, &copy,
                                    &valid) == 0);
    CHECK(valid && copy.right == (int32_t)FB_W);
    CHECK(asi_direct_owner_flip_commit(&owner, &session, 1) == 0);

    /* Item 69: no sid-0 change while the DCP scanned our buffers. */
    CHECK(sim.sid0_inval_scanning == 0);
    /* Item 66: stop shows the POST buffer again. */
    CHECK(asi_direct_owner_flip_disable(&owner, &session) == 0);
    serve(50000);
    CHECK(sim.shown == 0 && !owner.flip.enabled &&
          owner.surface_physical == SHADOW_PA);
    CHECK(asi_direct_owner_record(&owner, &gate, &session, rec, sizeof(rec)) ==
          ASI_DIRECT_OWNER_RECORD_SIZE);
    CHECK(get32(rec + 0x04) == ASI_DIRECT_OWNER_VERSION && get32(rec + 0x88) == owner.flip.flips &&
          get32(rec + 0x94) == 1 && get64(rec + 0xb0) == BACK_PA &&
          get64(rec + 0xc0) == owner.flip.buffer[1].iova &&
          (get32(rec + 0xc8) & 0xffu) == 0);
    check_and_dump_ranges(dir, "j813-range-gate8", 2); /* front, then back */
    run_burst(dir, &owner, &gate);
    if (dir != NULL) {
        char path[1024];
        FILE *f;

        snprintf(path, sizeof(path), "%s/j813-owner-flip.record.bin", dir);
        f = fopen(path, "wb");
        CHECK(f != NULL && fwrite(rec, 1, sizeof(rec), f) == sizeof(rec));
        fclose(f);
        snprintf(path, sizeof(path), "%s/j813-owner-flip.expect.json", dir);
        f = fopen(path, "w");
        CHECK(f != NULL);
        fprintf(f, "{\"kind\":\"owner\",\"panel_on\":true,\"flip_enabled\":false,"
                   "\"flips\":%u,\"flips_completed\":%u,\"flip_wait_timeouts\":1,"
                   "\"flip_copy_failures\":1,\"flip_front_draws\":1,"
                   "\"flip_back_physical\":\"0x1001a000000\","
                   "\"flip_degraded\":false,\"first_failure\":\"none\"}\n",
                owner.flip.flips, owner.flip.completed);
        fclose(f);
    }
    check_iboot_untouched();
    if (sim.violations != 0)
        fprintf(stderr, "owner-flips: %s\n", sim.first_violation);
    CHECK(sim.violations == 0 && session.cpu_writes_refused == 0);
}

/* Item 71: a refused flip degrades to the front; item 61: a wrong-size back
 * buffer leaves gate 7 running. */
static void run_owner_flip_degrade(void)
{
    static const struct scenario first_flip_rejected =
        {0x80, 1, 1, 1, -1, 1, 0, 2, 16000};
    static const struct scenario plain = {0x80, 1, 1, 1, -1, 1, 0, 0, 16000};
    static struct asi_direct_gate gate;
    static struct asi_direct_owner owner;
    static uint8_t rec[ASI_DIRECT_OWNER_RECORD_SIZE];
    struct asi_direct_rect copy;
    uint32_t index = 9;
    unsigned before;

    start_for_5d(&first_flip_rejected);
    serve(100000);
    memset(&gate, 0, sizeof(gate));
    CHECK(asi_direct_owner_init(&owner, &session, &gate, &boot_scanout) == 0);
    CHECK(asi_direct_owner_attach_surfaces(&owner, &session, &gate, SHADOW_PA,
                                         BACK_PA, (uint64_t)FB_STRIDE * FB_H,
                                         FB_W, FB_H, FB_STRIDE) == 0);
    CHECK(owner.flip.enabled && sim.shown == 0);
    /* The first flip's A408 answers 5: degraded, the failure kept. */
    {
        struct asi_direct_rect d = {0, 0, 50, 50};
        int valid = 0;

        CHECK(asi_direct_owner_flip_begin(&owner, &session, &d, &index, &copy,
                                        &valid) == 0 && index == 1);
        CHECK(asi_direct_owner_flip_commit(&owner, &session, 1) ==
              ASI_DIRECT_SESSION_ERR_SWAP);
    }
    CHECK(owner.flip.degraded && owner.first_failure_kind == ASI_DIRECT_FAILURE_FLIP &&
          owner.first_failure.submit_ret == 5 && owner.flip.failures == 1);
    /* From now on the front (what the panel shows), no swaps, no waits. */
    before = sim.swaps_started;
    flip_frame(&owner, 100, 100, 200, 200, &index, &copy);
    CHECK(index == owner.flip.front && index == 0 && sim.shown == 0 &&
          sim.swaps_started == before && owner.flip.front_draws == 1);
    /* Buffer 0 was never drawn since the attach: the whole screen. */
    CHECK(copy.left == 0 && copy.right == (int32_t)FB_W);
    flip_frame(&owner, 10, 10, 20, 20, &index, &copy);
    CHECK(index == 0 && copy.left == 10 && copy.right == 20 &&
          sim.swaps_started == before);
    /* Brightness still works on the front (the channel is fine). */
    CHECK(asi_direct_owner_set_brightness(&owner, &session, &gate, 90) == 0 &&
          sim.last_present_nits == 90 && sim.shown == 0);
    CHECK(asi_direct_owner_record(&owner, &gate, &session, rec, sizeof(rec)) ==
          ASI_DIRECT_OWNER_RECORD_SIZE);
    CHECK((get32(rec + 0xc8) & 1u) == 1u &&
          ((get32(rec + 0xc8) >> 8) & 0xffu) == ASI_DIRECT_FAILURE_FLIP &&
          (get32(rec + 0xd8) & 0x7fffffffu) == 5u);
    CHECK(sim.violations == 0);

    /* A dirty dcpep channel (boot 77) degrades at the next frame. */
    start_for_5d(&plain);
    serve(100000);
    memset(&gate, 0, sizeof(gate));
    CHECK(asi_direct_owner_init(&owner, &session, &gate, &boot_scanout) == 0);
    CHECK(asi_direct_owner_attach_surfaces(&owner, &session, &gate, SHADOW_PA,
                                         BACK_PA, (uint64_t)FB_STRIDE * FB_H,
                                         FB_W, FB_H, FB_STRIDE) == 0);
    flip_frame(&owner, 0, 0, 8, 8, &index, &copy); /* one flip in flight */
    session.dcpep.channel_dirty = 1;
    before = sim.swaps_started;
    flip_frame(&owner, 0, 0, 8, 8, &index, &copy);
    CHECK(owner.flip.degraded && !owner.flip.in_flight &&
          owner.first_failure_kind == ASI_DIRECT_FAILURE_WAIT &&
          index == owner.flip.front && sim.swaps_started == before);
    session.dcpep.channel_dirty = 0;

    /* Item 61: a back buffer of the wrong size: gate 7 goes on. */
    start_for_5d(&plain);
    serve(100000);
    memset(&gate, 0, sizeof(gate));
    CHECK(asi_direct_owner_init(&owner, &session, &gate, &boot_scanout) == 0);
    CHECK(asi_direct_owner_attach_surfaces(&owner, &session, &gate, SHADOW_PA,
                                         BACK_PA, 4096, FB_W, FB_H,
                                         FB_STRIDE) == 0);
    CHECK(owner.surface_attached && !owner.flip.enabled &&
          owner.flip.enable_status == ASI_DIRECT_SESSION_ERR_SCANOUT &&
          sim.violations == 0);
}

/* Item 72: the DCP crashes. Hardware (boots 77, 83, 85): one crashlog
 * message 0x116100070c4000 (type 1, 0x16 pages, the firmware's own buffer),
 * then nothing: no ACK, no D590, no D300. */
static void fw_crash(void)
{
    fw_send(1, mgmt(1) | (UINT64_C(0x16) << 44) |
                   (CRASHLOG_IOVA & GENMASK64(41, 0)));
    sim_dead = 1;
}

/* Items 88-95: the firmware writes syslog line `index` into our buffer
 * (stride 0x20 + 0x80: context at +8, text at +0x20) and logs it. */
static void fw_syslog_line(uint32_t index, const char *text)
{
    uint64_t at = sim.syslog_iova + (uint64_t)index * 0xa0u;
    char line[0x80];

    snprintf(line, sizeof(line), "%s", text);
    (void)dma(0, at + 8, "dcp-ctx", 8, 1);
    (void)dma(0, at + 0x20, line, strlen(line) + 1u, 1);
    sim.syslog_owed++;
    fw_send(2, mgmt(5) | index);
}

/* Items 88-95: a crashlog record with the owner's tail, written for the
 * decoder with what it must show. */
static void write_tail_case(const char *dir, const char *name,
                            const uint8_t *tail, const char *expect)
{
    static uint8_t rec[ASI_DIRECT_CRASHLOG_HEADER + ASI_DIRECT_CRASHLOG_TAIL_SIZE];
    struct asi_direct_crashlog_where w;
    struct asi_direct_crashlog_extra x;
    char path[1024];
    size_t n;
    FILE *f;

    memset(&w, 0, sizeof(w));
    w.iova = UINT64_C(0x100070c4000);
    w.size = 0x16000;
    memset(&x, 0, sizeof(x));
    x.dart[0].status = ASI_DIRECT_ERR_INCOMPLETE;
    x.dart[1].status = ASI_DIRECT_ERR_INCOMPLETE;
    x.tail = tail;
    x.tail_size = ASI_DIRECT_CRASHLOG_TAIL_SIZE;
    /* The simulated DCP has no crashlog bytes: not located, tail only. */
    n = asi_direct_crashlog_record(ASI_DIRECT_ERR_NOT_FOUND,
                                 ASI_DIRECT_CRASHLOG_SOURCE_CRASH, &w, 7u, NULL,
                                 0, &x, rec, sizeof(rec));
    CHECK(n == sizeof(rec) &&
          get32(rec + 0x120) == ASI_DIRECT_CRASHLOG_TAIL_SIZE &&
          memcmp(rec + ASI_DIRECT_CRASHLOG_HEADER, tail,
                 ASI_DIRECT_CRASHLOG_TAIL_SIZE) == 0);
    CHECK(asi_direct_crashlog_record(ASI_DIRECT_ERR_NOT_FOUND, 2, &w, 7u, NULL, 0,
                                   &x, rec, sizeof(rec) - 1u) == 0);
    n = asi_direct_crashlog_record(ASI_DIRECT_ERR_NOT_FOUND,
                                 ASI_DIRECT_CRASHLOG_SOURCE_CRASH, &w, 7u, NULL,
                                 0, &x, rec, sizeof(rec));
    if (dir == NULL)
        return;
    snprintf(path, sizeof(path), "%s/%s.crashlog.bin", dir, name);
    f = fopen(path, "wb");
    CHECK(f != NULL && fwrite(rec, 1, n, f) == n);
    fclose(f);
    snprintf(path, sizeof(path), "%s/%s.expect.json", dir, name);
    f = fopen(path, "w");
    CHECK(f != NULL && fputs(expect, f) >= 0);
    fclose(f);
}

/* What the decoder must say about a saved ring record: the queue header in
 * the window against the one noted at drain (items 89, 93). */
static const char *ring_state(const uint8_t *tail, uint32_t slot)
{
    const uint8_t *r = tail + 0xa60u + slot * 0x120u;
    uint32_t ring = get32(tail + 0xa24), off = get32(r), size;

    if (get32(r + 0x14) < 16u)
        return "outside";
    size = get32(r + 0x24);
    if (get32(r + 0x20) != 0x20504f49u)
        return "overwritten";
    if (size > ring - off - 16u)
        return "refused";
    if (size != get32(r + 8) || get32(r + 0x28) != get32(r + 0xc) ||
        get32(r + 0x2c) != get32(r + 0x10))
        return "overwritten";
    return "ok";
}

/* Item 78: the position (0 = oldest kept) of the first event of `kind` with
 * `tag` at or after `from`, or -1. */
static int find_event(uint32_t from, uint32_t kind, const char *tag)
{
    uint32_t n = session.events < ASI_DIRECT_TIMELINE ? session.events
                                                    : ASI_DIRECT_TIMELINE;

    for (uint32_t i = from; i < n; i++) {
        const struct asi_direct_event *e =
            &session.timeline[(session.events - n + i) % ASI_DIRECT_TIMELINE];

        if (e->kind == kind && (tag == NULL || memcmp(e->tag, tag, 4) == 0))
            return (int)i;
    }
    return -1;
}

static void check_crashed_fast(uint64_t t0, const char *what)
{
    uint64_t took = sim.clock_us - t0;

    if (took >= 50000u)
        fprintf(stderr, "%s took %llu us after the crash\n", what,
                (unsigned long long)took);
    /* Far inside the 500 ms call deadline: not abandoned, not dirty. */
    CHECK(took < 50000u);
    CHECK(session.crashed && session.rtkit.rtkit.crashed &&
          session.crash_us != 0 && crashes == 1 &&
          !session.dcpep.channel_dirty &&
          session.dcpep.deadline_abandoned_calls == 0);
}

/* Item 72: a DCP crash is recognised at once, ends any wait, fails every
 * later swap without touching the mailbox, never dirties the channel, and
 * degrades gate 8 to the front buffer even with a flip in flight. */
static void run_owner_crash(const char *dir)
{
    static const struct scenario gate7 = {0x80, 1, 1, 1, -1, 1, 0, 0, 0};
    static const struct scenario gate8 = {0x80, 1, 1, 1, -1, 1, 0, 0, 16000};
    static struct asi_direct_gate gate;
    static struct asi_direct_owner owner;
    static uint8_t rec[ASI_DIRECT_GATE_RECORD_MAX];
    struct asi_direct_rect copy;
    uint32_t index = 9, handled = 0;
    unsigned words, before;
    uint64_t t0;
    size_t n;

    /* A, boots 77 and 83: the attach went out, then the DCP crashed; the
     * brightness at start used to wait 500 ms and dirty the channel. */
    sim_quiet_crashlog = 1;
    sim_dead = 0;
    crashes = 0;
    start_for_5d(&gate7);
    serve(100000);
    CHECK(!session.crashlog_at_boot && !session.crashed &&
          session.rtkit.rtkit.crashlog.device_address == 0);
    memset(&gate, 0, sizeof(gate));
    gate.arm = ASI_DIRECT_GATE_ARM_H;
    CHECK(asi_direct_owner_init(&owner, &session, &gate, &boot_scanout) == 0);
    CHECK(asi_direct_owner_attach_surface(&owner, &session, &gate, SHADOW_PA,
                                        FB_W, FB_H, FB_STRIDE) == 0 &&
          owner.attach.completed);
    /* Items 88-95, boot 109: the firmware logs lines 0x31 and 0x32 just
     * before the panic; the driver acks them without reading them. */
    fw_syslog_line(0x31, "IOMFB: synthetic line 0x31 before the panic");
    fw_syslog_line(0x32, "IOMFB: synthetic line 0x32 before the panic");
    CHECK(asi_direct_session_service(&session, 64, &handled) ==
              ASI_DIRECT_SESSION_OK &&
          sim.syslog_owed == 0);
    fw_crash();
    t0 = sim.clock_us;
    CHECK(asi_direct_owner_set_brightness(&owner, &session, &gate, 249) ==
          ASI_DIRECT_SESSION_ERR_CRASHED);
    check_crashed_fast(t0, "brightness");
    CHECK(owner.brightness_failures == 1 &&
          owner.first_failure_kind == ASI_DIRECT_FAILURE_BRIGHTNESS &&
          owner.first_failure.status == ASI_DIRECT_SESSION_ERR_CRASHED);
    /* Item 78: the timeline orders it: attach A406/A408 replied, its D590,
     * then the brightness A406 sent, the crash notice, the A406 failing. */
    {
        int a406 = find_event(0, ASI_DIRECT_EV_REPLY, "A406");
        int a408 = find_event(0, ASI_DIRECT_EV_REPLY, "A408");
        int d590 = find_event(0, ASI_DIRECT_EV_CALLBACK, "D590");
        int send = a408 < 0 ? -1 : find_event((uint32_t)d590 + 1u,
                                              ASI_DIRECT_EV_SEND, "A406");
        int crash = send < 0 ? -1 : find_event((uint32_t)send,
                                               ASI_DIRECT_EV_CRASH, NULL);
        int fail = crash < 0 ? -1 : find_event((uint32_t)crash,
                                               ASI_DIRECT_EV_FAIL, "A406");

        CHECK(a406 >= 0 && a408 > a406 && d590 > a408 && send > d590 &&
              crash > send && fail > crash);
    }
    /* Later requests fail at once and send nothing. */
    words = sim.word_count;
    CHECK(asi_direct_owner_set_brightness(&owner, &session, &gate, 100) ==
          ASI_DIRECT_SESSION_ERR_CRASHED);
    CHECK(asi_direct_owner_panel_power(&owner, &session, &gate, 0) ==
          ASI_DIRECT_SESSION_ERR_CRASHED && owner.panel_on);
    CHECK(asi_direct_session_service(&session, 64, &handled) ==
          ASI_DIRECT_SESSION_ERR_CRASHED && handled == 0);
    CHECK(sim.word_count == words);
    /* The record says so: crashed, and when. */
    n = asi_direct_gate_record(&gate, &session, rec, sizeof(rec));
    CHECK(n != 0 && (get32(rec + 0xd8) & 2u) != 0 &&
          get32(rec + 0x31c) == (uint32_t)((session.crash_us + 999u) / 1000u) &&
          get32(rec + 0x31c) != 0);
    if (dir != NULL) {
        char path[1024];
        FILE *f;

        snprintf(path, sizeof(path), "%s/j813-owner-crash.record.bin", dir);
        f = fopen(path, "wb");
        CHECK(f != NULL && fwrite(rec, 1, n, f) == n);
        fclose(f);
        snprintf(path, sizeof(path), "%s/j813-owner-crash.expect.json", dir);
        f = fopen(path, "w");
        CHECK(f != NULL);
        fprintf(f, "{\"verdict\":\"fail\",\"crashed\":true,\"crash_ms\":%u}\n",
                get32(rec + 0x31c));
        fclose(f);
    }
    /* Items 88-95: the owner's capture (under its lock, after the crash)
     * keeps the last syslog lines and ep 0x20 records from our buffers. */
    {
        static uint8_t tail[ASI_DIRECT_CRASHLOG_TAIL_SIZE];
        char expect[4096], states[512];
        uint32_t lines, saved, drained;
        size_t at = 0;

        CHECK(asi_direct_crashlog_tail(&session, tail, sizeof(tail)) ==
              sizeof(tail));
        CHECK(asi_direct_crashlog_tail(&session, tail, sizeof(tail) - 1u) == 0);
        lines = get32(tail + 0x1c);
        CHECK(get32(tail) == 0u && get32(tail + 4) == 0x4000u &&
              get32(tail + 8) == 1u && get32(tail + 0x0c) == 0x40u &&
              get32(tail + 0x10) == 0x80u && get32(tail + 0x14) == 3u &&
              get32(tail + 0x18) == 0u && lines == 3u);
        CHECK(get32(tail + 0x20) == 0u && get32(tail + 0x160) == 0x31u &&
              get32(tail + 0x2a0) == 0x32u &&
              get32(tail + 0x2a0 + 8) == 0x32u * 0xa0u &&
              get32(tail + 0x2a0 + 0xc) == 0x120u &&
              memcmp(tail + 0x2a0 + 0x40, "IOMFB: synthetic line 0x32", 26) ==
                  0 &&
              memcmp(tail + 0x2a0 + 0x28, "dcp-ctx", 8) == 0);
        drained = get32(tail + 0xa34);
        saved = get32(tail + 0xa38);
        CHECK(get32(tail + 0xa20) == 0u && get32(tail + 0xa24) == 0x400u &&
              drained == session.afk_entries && drained != 0 &&
              saved == (drained < 8u ? drained : 8u) &&
              get32(tail + 0xa2c) == get32(tail + 0xa30));
        for (uint32_t i = 0; i < saved; i++)
            at += (size_t)snprintf(states + at, sizeof(states) - at, "%s\"%s\"",
                                   i != 0 ? "," : "", ring_state(tail, i));
        snprintf(expect, sizeof(expect),
                 "{\"record_version\":3,\"captured\":false,"
                 "\"locate_status\":\"not_found\",\"kept\":0,"
                 "\"syslog_status\":\"ok\",\"syslog_buffer\":16384,"
                 "\"syslog_entries\":64,\"syslog_msg_size\":128,"
                 "\"syslog_logs\":3,\"syslog_backwards\":0,"
                 "\"syslog_indexes\":[0,49,50],\"syslog_flags\":[[],[],[]],"
                 "\"syslog_saved\":[288,288,288],"
                 "\"syslog_texts\":[\"dcp: hello\","
                 "\"IOMFB: synthetic line 0x31 before the panic\","
                 "\"IOMFB: synthetic line 0x32 before the panic\"],"
                 "\"ring_status\":\"ok\",\"ring_size\":1024,"
                 "\"ring_drained\":%u,\"ring_saved\":%u,"
                 "\"ring_record_states\":[%s],\"ring_unread_states\":[],"
                 "\"ring_check\":\"ok\",\"ring_refused\":0}\n",
                 drained, saved, states);
        write_tail_case(dir, "j813-owner-crash-capture", tail, expect);
    }
    CHECK(sim.violations == 0);

    /* B, boot 85: the crash comes before the attach's A406 is answered. */
    sim_dead = 0;
    crashes = 0;
    start_for_5d(&gate7);
    serve(100000);
    memset(&gate, 0, sizeof(gate));
    CHECK(asi_direct_owner_init(&owner, &session, &gate, &boot_scanout) == 0);
    fw_crash();
    t0 = sim.clock_us;
    CHECK(asi_direct_owner_attach_surface(&owner, &session, &gate, SHADOW_PA,
                                        FB_W, FB_H, FB_STRIDE) ==
          ASI_DIRECT_SESSION_ERR_CRASHED);
    check_crashed_fast(t0, "attach");
    CHECK(!owner.surface_attached &&
          owner.first_failure_kind == ASI_DIRECT_FAILURE_ATTACH);
    t0 = sim.clock_us;
    CHECK(asi_direct_owner_set_brightness(&owner, &session, &gate, 249) ==
          ASI_DIRECT_SESSION_ERR_CRASHED && sim.clock_us - t0 < 1000u);
    CHECK(sim.violations == 0);

    /* C, gate 8: a flip is in flight when the DCP crashes. Its D590 never
     * comes; 0.8.1.0 waited 40 ms and skipped every frame from then on (a
     * frozen picture). Now the next frame degrades and draws the front. */
    sim_dead = 0;
    crashes = 0;
    start_for_5d(&gate8);
    serve(100000);
    memset(&gate, 0, sizeof(gate));
    CHECK(asi_direct_owner_init(&owner, &session, &gate, &boot_scanout) == 0);
    CHECK(asi_direct_owner_attach_surfaces(&owner, &session, &gate, SHADOW_PA,
                                         BACK_PA, (uint64_t)FB_STRIDE * FB_H,
                                         FB_W, FB_H, FB_STRIDE) == 0 &&
          owner.flip.enabled);
    flip_frame(&owner, 0, 0, 64, 64, &index, &copy);
    CHECK(owner.flip.in_flight && index == 1);
    fw_crash();
    before = sim.swaps_started;
    t0 = sim.clock_us;
    flip_frame(&owner, 0, 0, 32, 32, &index, &copy);
    check_crashed_fast(t0, "flip");
    CHECK(owner.flip.degraded && !owner.flip.in_flight &&
          owner.first_failure_kind == ASI_DIRECT_FAILURE_WAIT &&
          index == owner.flip.front && index == 0 &&
          sim.swaps_started == before);
    flip_frame(&owner, 100, 100, 120, 120, &index, &copy);
    CHECK(index == 0 && owner.flip.front_draws == 2 &&
          sim.swaps_started == before && sim.violations == 0);
    sim_dead = 0;
    sim_quiet_crashlog = 0;
}

/* Item 73: replies that come late are matched, and the channel comes back
 * clean; a service stall alone loses nothing. */
static void run_owner_late_reply(void)
{
    static const struct scenario sc = {0x80, 1, 1, 1, -1, 1, 0, 0, 0};
    static struct asi_direct_gate gate;
    static struct asi_direct_owner owner;
    unsigned before;
    uint64_t t0;

    /* A, the brightness at start: its A406 reply comes 700 ms late. The call
     * gives up and fails, the channel is held (nothing else goes out), the
     * late reply is matched by the service loop, and the next swap submits
     * the swap the firmware started instead of starting another. */
    start_for_5d(&sc);
    serve(100000);
    memset(&gate, 0, sizeof(gate));
    CHECK(asi_direct_owner_init(&owner, &session, &gate, &boot_scanout) == 0);
    CHECK(asi_direct_owner_attach_surface(&owner, &session, &gate, SHADOW_PA,
                                        FB_W, FB_H, FB_STRIDE) == 0 &&
          owner.attach.completed);
    sim_late_a406_us = 700000;
    before = sim.swaps_started;
    CHECK(asi_direct_owner_set_brightness(&owner, &session, &gate, 249) ==
          ASI_DIRECT_SESSION_ERR_SWAP);
    CHECK(owner.brightness_failures == 1 && session.dcpep.channel_dirty &&
          session.owed.active && session.late_replies == 0 &&
          sim.swaps_started == before + 1u);
    /* Nothing may go out while it is owed. */
    CHECK(asi_direct_owner_set_brightness(&owner, &session, &gate, 200) ==
          ASI_DIRECT_SESSION_ERR_STATE);
    serve(800000);
    CHECK(!session.dcpep.channel_dirty && !session.owed.active &&
          session.late_replies == 1 && session.open_swap_id != 0 &&
          session.max_late_us > 0);
    CHECK(find_event(0, ASI_DIRECT_EV_LATE, "A406") >
          find_event(0, ASI_DIRECT_EV_FAIL, "A406"));
    CHECK(asi_direct_owner_set_brightness(&owner, &session, &gate, 150) == 0);
    CHECK(session.late_swaps_reused == 1 && session.open_swap_id == 0 &&
          sim.swaps_started == before + 1u && sim.last_present_nits == 150 &&
          owner.brightness_sets == 1 && owner.saved_nits == 150);
    serve(100000);
    CHECK(asi_direct_owner_set_brightness(&owner, &session, &gate, 120) == 0 &&
          sim.swaps_started == before + 2u && sim.last_present_nits == 120);
    CHECK(sim.violations == 0 && !session.crashed);

    /* B, the waiting thread descheduled across its deadline with the reply
     * already queued: the final drain matches it and the call succeeds. */
    start_for_5d(&sc);
    serve(100000);
    memset(&gate, 0, sizeof(gate));
    CHECK(asi_direct_owner_init(&owner, &session, &gate, &boot_scanout) == 0);
    sim_stall_after_a406_us = 600000;
    CHECK(asi_direct_owner_attach_surface(&owner, &session, &gate, SHADOW_PA,
                                        FB_W, FB_H, FB_STRIDE) == 0);
    CHECK(owner.surface_attached && owner.attach.completed &&
          session.late_in_drain == 1 && session.late_replies == 1 &&
          !session.dcpep.channel_dirty && !session.owed.active &&
          session.dcpep.deadline_abandoned_calls == 1);
    CHECK(asi_direct_owner_set_brightness(&owner, &session, &gate, 249) == 0 &&
          sim.violations == 0);

    /* C, a 600 ms service stall with callbacks pending: all of them are
     * served afterwards, in order, and nothing is abandoned or dirty. */
    start_for_5d(&sc);
    serve(100000);
    memset(&gate, 0, sizeof(gate));
    CHECK(asi_direct_owner_init(&owner, &session, &gate, &boot_scanout) == 0);
    CHECK(asi_direct_owner_attach_surface(&owner, &session, &gate, SHADOW_PA,
                                        FB_W, FB_H, FB_STRIDE) == 0);
    report_nits(180); /* a D300 the firmware sends on its own */
    t0 = sim.clock_us;
    sim.clock_us += 600000; /* nobody polls */
    CHECK(sim.q_tail != sim.q_head);
    serve(10000);
    CHECK(sim.clock_us - t0 >= 600000 && sim.q_tail == sim.q_head &&
          session.client.reported_nits == 180 &&
          !session.dcpep.channel_dirty &&
          session.dcpep.deadline_abandoned_calls == 0);
    CHECK(asi_direct_owner_set_brightness(&owner, &session, &gate, 90) == 0 &&
          sim.last_present_nits == 90 && sim.violations == 0);
}

/* Items 74-76: the crashlog dump's address checks, and a synthetic RTKit
 * crashlog in Linux's rtkit-crashlog.c layout through the record builder
 * to tools/decode-apple-display-direct-crashlog.py. */
static uint32_t cl_section(uint8_t *b, uint32_t off, const char tag[4],
                           const void *payload, uint32_t len)
{
    uint32_t v = (uint32_t)tag[0] << 24 | (uint32_t)tag[1] << 16 |
                 (uint32_t)tag[2] << 8 | (uint32_t)tag[3];

    memset(b + off, 0, 16);
    put32(b + off, v);
    put32(b + off + 12, 16u + len);
    if (len != 0)
        memcpy(b + off + 16, payload, len);
    return off + 16u + len;
}

static uint32_t synthetic_crashlog(uint8_t *b, size_t cap)
{
    static const char panic[] =
        "dcp: panic: synthetic: UnifiedPipeline swap 4 never latched";
    uint8_t p[0x400];
    uint32_t off = 0x20;

    memset(b, 0, cap);
    /* Cver: 16-byte uuid, then the firmware's version string. */
    memset(p, 0, sizeof(p));
    for (unsigned i = 0; i < 16u; i++)
        p[i] = (uint8_t)(0xa0u + i);
    memcpy(p + 16, "RTKit_iOS-3000.1 synthetic", 27);
    off = cl_section(b, off, "Cver", p, 16u + 27u);
    /* Ctim. */
    memset(p, 0, 8);
    put64(p, UINT64_C(0x123456789a));
    off = cl_section(b, off, "Ctim", p, 8);
    /* Cstr: id, text. */
    memset(p, 0, sizeof(p));
    put32(p, 7);
    memcpy(p + 4, panic, sizeof(panic));
    off = cl_section(b, off, "Cstr", p, 4u + (uint32_t)sizeof(panic));
    /* Crg8: 0x350 bytes; pc, esr, far where Linux reads them. */
    memset(p, 0, 0x350);
    put64(p + 8 + 31 * 8, UINT64_C(0xfffffe00000c1000));           /* sp */
    put64(p + 8 + 32 * 8, UINT64_C(0xfffffe0007a01234));           /* pc */
    put64(p + 8 + 37 * 8 + 64 * 8, UINT64_C(0x10008000040));        /* far */
    put64(p + 8 + 37 * 8 + 64 * 8 + 16, UINT64_C(0x96000045));      /* esr */
    off = cl_section(b, off, "Crg8", p, 0x350);
    /* Cmbx: 16 bytes, type @16, unk @20, index @24, entries from 28. */
    memset(p, 0, 28 + 2 * 24);
    put32(p + 16, 1);
    put32(p + 24, 2);
    put64(p + 28, 0x37);
    put64(p + 36, UINT64_C(0x2400000202));
    put32(p + 44, 0x1000);
    put64(p + 52, 0x37);
    put64(p + 60, UINT64_C(0x00004c4000000342));
    put32(p + 68, 0x1010);
    off = cl_section(b, off, "Cmbx", p, 28 + 2 * 24);
    off = cl_section(b, off, "CLHE", p, 0); /* footer */
    put32(b, ASI_DIRECT_CRASHLOG_CLHE);
    put32(b + 4, 1);
    put32(b + 8, off);
    return off;
}

static void run_crashlog(const char *dir)
{
    static struct asi_direct_probe_result probe;
    static uint8_t fw[ASI_DIRECT_CRASHLOG_SIZE];
    static uint8_t rec[ASI_DIRECT_CRASHLOG_HEADER + ASI_DIRECT_CRASHLOG_MAX];
    static const uint8_t abc_sha[32] = {
        0xba, 0x78, 0x16, 0xbf, 0x8f, 0x01, 0xcf, 0xea, 0x41, 0x41, 0x40,
        0xde, 0x5d, 0xae, 0x22, 0x23, 0xb0, 0x03, 0x61, 0xa3, 0x96, 0x17,
        0x7a, 0x9c, 0xb4, 0x10, 0xff, 0x61, 0xf2, 0x00, 0x15, 0xad};
    struct asi_direct_crashlog_where w;
    struct asi_direct_crashlog_shape shape;
    struct asi_direct_crashlog_extra x;
    uint8_t digest[32];
    uint32_t used;
    size_t n;

    /* Item 86: what the capture read from the DARTs. disp0 latched a
     * translation fault (no PTE) on sid 0 at DVA 0x10009a40000; the DCP's
     * DART holds nothing. Item 84: both reads agreed. */
    memset(&x, 0, sizeof(x));
    x.compared = sizeof(fw);
    /* v2.4 (PARAMS3 0x2a2a0204): sid 0's bitmap bit and its record: code 0
     * level 3 (PTE invalid), a read, DVA 0x10009a40000. */
    x.dart[ASI_DIRECT_CRASHLOG_DART_DISP0] = (struct asi_direct_crashlog_dart){
        ASI_DIRECT_OK, UINT32_C(0x2a2a0204), 0, 0, 0, 0, 1u, 0, 0,
        {{0, UINT32_C(0x3000), UINT32_C(0x09a40000), 0x100u},
         {16, 0, 0, 0}}};
    x.dart[ASI_DIRECT_CRASHLOG_DART_DCP] = (struct asi_direct_crashlog_dart){
        ASI_DIRECT_OK, UINT32_C(0x2a2a0204), 0, 0, 0, 0, 0, 0, 0,
        {{23, 0, 0, 0}, {ASI_DIRECT_DART_NO_SID, 0, 0, 0}}};

    /* SHA-256 known answers ("abc"; and two-block padding at 56 bytes). */
    asi_direct_sha256((const uint8_t *)"abc", 3, digest);
    CHECK(memcmp(digest, abc_sha, 32) == 0);

    /* Boot 109's probe: sid 23 walked, run 9 holds the crashlog. */
    asi_direct_probe_init(&probe);
    probe.streams[2].walked = 1;
    probe.streams[2].walk_status = ASI_DIRECT_OK;
    probe.streams[0].walked = 1;
    probe.run_count = 3;
    probe.runs[0] = (struct asi_direct_probe_run){UINT64_C(0x100070c4000),
                                                UINT64_C(0x103e1e40000),
                                                0x20000, 0, 0}; /* sid 0 */
    probe.runs[1] = (struct asi_direct_probe_run){UINT64_C(0x100070c4000),
                                                UINT64_C(0x103e1390000),
                                                0x20000, 2, 0};
    probe.runs[2] = (struct asi_direct_probe_run){UINT64_C(0x10005ea4000),
                                                UINT64_C(0x100002cc000),
                                                0x7dc000, 2, 1}; /* OS RAM */
    CHECK(probe.streams[2].sid == ASI_J813_DCP_SID &&
          probe.streams[2].dart_role == ASI_DIRECT_DCP_DART);
    CHECK(asi_direct_crashlog_locate(&probe, ASI_DIRECT_CRASHLOG_IOVA,
                                   ASI_DIRECT_CRASHLOG_SIZE, &w) == ASI_DIRECT_OK);
    CHECK(w.physical == UINT64_C(0x103e1390000) &&
          w.run_iova == UINT64_C(0x100070c4000) && w.run_length == 0x20000);
    /* Inside the run but offset: the PA follows. */
    CHECK(asi_direct_crashlog_locate(&probe, UINT64_C(0x100070c8000), 0x4000,
                                   &w) == ASI_DIRECT_OK &&
          w.physical == UINT64_C(0x103e1394000));
    /* Straddles the run's end, past it, OS RAM, bad sizes, not walked. */
    CHECK(asi_direct_crashlog_locate(&probe, UINT64_C(0x100070d0000), 0x16000,
                                   &w) == ASI_DIRECT_ERR_NOT_FOUND);
    CHECK(asi_direct_crashlog_locate(&probe, UINT64_C(0x100070e4000), 0x1000,
                                   &w) == ASI_DIRECT_ERR_NOT_FOUND);
    CHECK(asi_direct_crashlog_locate(&probe, UINT64_C(0x10005ea4000), 0x4000,
                                   &w) == ASI_DIRECT_ERR_TABLE_IN_OS_RAM);
    CHECK(asi_direct_crashlog_locate(&probe, ASI_DIRECT_CRASHLOG_IOVA, 0, &w) ==
          ASI_DIRECT_ERR_ARGUMENT);
    CHECK(asi_direct_crashlog_locate(&probe, ASI_DIRECT_CRASHLOG_IOVA,
                                   ASI_DIRECT_CRASHLOG_MAX + 0x1000u, &w) ==
          ASI_DIRECT_ERR_ARGUMENT);
    CHECK(asi_direct_crashlog_locate(&probe, ASI_DIRECT_CRASHLOG_IOVA + 4u, 0x1000,
                                   &w) == ASI_DIRECT_ERR_ARGUMENT);
    CHECK(asi_direct_crashlog_locate(&probe, UINT64_MAX - 0xfffu, 0x2000, &w) ==
          ASI_DIRECT_ERR_ARGUMENT);
    probe.streams[2].walked = 0;
    CHECK(asi_direct_crashlog_locate(&probe, ASI_DIRECT_CRASHLOG_IOVA,
                                   ASI_DIRECT_CRASHLOG_SIZE, &w) ==
          ASI_DIRECT_ERR_INCOMPLETE);
    probe.streams[2].walked = 1;

    /* Parse rules. */
    used = synthetic_crashlog(fw, sizeof(fw));
    CHECK(asi_direct_crashlog_used(fw, sizeof(fw)) == used);
    CHECK(asi_direct_crashlog_parse(fw, used, &shape) == ASI_DIRECT_OK &&
          shape.sections == 5 && shape.size == used &&
          shape.layout == ASI_DIRECT_CRASHLOG_LAYOUT_CLHE && shape.logs == 1u &&
          shape.flags == (ASI_DIRECT_CRASHLOG_HAS_FOOTER |
                          ASI_DIRECT_CRASHLOG_HAS_CSTR |
                          ASI_DIRECT_CRASHLOG_HAS_CVER |
                          ASI_DIRECT_CRASHLOG_HAS_CTIM |
                          ASI_DIRECT_CRASHLOG_HAS_CMBX |
                          ASI_DIRECT_CRASHLOG_HAS_CRG8));
    {
        static uint8_t bad[0x1000];

        memset(bad, 0, sizeof(bad));
        CHECK(asi_direct_crashlog_parse(bad, sizeof(bad), &shape) ==
              ASI_DIRECT_ERR_WIRE);
        CHECK(asi_direct_crashlog_used(bad, sizeof(bad)) == sizeof(bad));
        memcpy(bad, fw, 0x100);
        put32(bad + 8, 0x2000); /* header.size past the buffer */
        CHECK(asi_direct_crashlog_parse(bad, sizeof(bad), &shape) ==
              ASI_DIRECT_ERR_SIZE);
        memcpy(bad, fw, used < sizeof(bad) ? used : sizeof(bad));
        put32(bad + 0x20 + 12, 0x5000); /* a section overruns */
        CHECK(asi_direct_crashlog_parse(bad, used, &shape) == ASI_DIRECT_ERR_SIZE);
    }

    /* The dump record: located, read, parsed: captured; SHA of the kept
     * bytes; the kept bytes are header.size, not the whole 0x16000. */
    CHECK(asi_direct_crashlog_locate(&probe, ASI_DIRECT_CRASHLOG_IOVA,
                                   ASI_DIRECT_CRASHLOG_SIZE, &w) == ASI_DIRECT_OK);
    n = asi_direct_crashlog_record(ASI_DIRECT_OK, ASI_DIRECT_CRASHLOG_SOURCE_DUMP,
                                 &w, 0, fw, sizeof(fw), &x, rec, sizeof(rec));
    CHECK(n == ASI_DIRECT_CRASHLOG_HEADER + used);
    CHECK(get32(rec) == ASI_DIRECT_CRASHLOG_MAGIC && get32(rec + 4) == 3u &&
          get32(rec + 0x38) == used && (get32(rec + 0x48) >> 31) == 1u &&
          get32(rec + 0x40) == 0u);
    CHECK(get32(rec + 0x70) == ASI_DIRECT_CRASHLOG_LAYOUT_CLHE &&
          get32(rec + 0x74) == 1u && get32(rec + 0x84) == sizeof(fw) &&
          get32(rec + 0x88) == 0u && get32(rec + 0x90) == 0u &&
          get32(rec + 0x94) == UINT32_C(0x2a2a0204) &&
          get32(rec + 0xa8) == 1u && get32(rec + 0xb4) == 0u &&
          get32(rec + 0xb8) == UINT32_C(0x3000) &&
          get32(rec + 0xbc) == UINT32_C(0x09a40000) &&
          get32(rec + 0xc0) == 0x100u && get32(rec + 0xc4) == 16u &&
          get32(rec + 0xd8) == 0u && get32(rec + 0xfc) == 23u &&
          get32(rec + 0x10c) == ASI_DIRECT_DART_NO_SID &&
          get32(rec + 0x120) == 0u);
    asi_direct_sha256(rec + ASI_DIRECT_CRASHLOG_HEADER, used, digest);
    CHECK(memcmp(digest, rec + 0x50, 32) == 0);
    CHECK(asi_direct_crashlog_record(ASI_DIRECT_OK, 1, &w, 0, fw, sizeof(fw), &x,
                                   rec, ASI_DIRECT_CRASHLOG_HEADER + used - 1u) ==
          0);
    /* Item 84: one word differed on the second read: kept, never captured;
     * no re-read at all (extra NULL): never captured, DARTs "not read". */
    x.mismatches = 1;
    x.first_mismatch = 0x40;
    CHECK(asi_direct_crashlog_record(ASI_DIRECT_OK, 1, &w, 0, fw, sizeof(fw), &x,
                                   rec, sizeof(rec)) == n &&
          (get32(rec + 0x48) >> 31) == 0u && get32(rec + 0x40) == 0u &&
          get32(rec + 0x88) == 1u && get32(rec + 0x8c) == 0x40u);
    x.mismatches = 0;
    x.first_mismatch = 0;
    CHECK(asi_direct_crashlog_record(ASI_DIRECT_OK, 1, &w, 0, fw, sizeof(fw), NULL,
                                   rec, sizeof(rec)) == n &&
          (get32(rec + 0x48) >> 31) == 0u &&
          (int32_t)get32(rec + 0x90) == ASI_DIRECT_ERR_INCOMPLETE &&
          (int32_t)get32(rec + 0xd8) == ASI_DIRECT_ERR_INCOMPLETE);
    n = asi_direct_crashlog_record(ASI_DIRECT_OK, ASI_DIRECT_CRASHLOG_SOURCE_DUMP,
                                 &w, 0, fw, sizeof(fw), &x, rec, sizeof(rec));
    if (dir != NULL) {
        char path[1024];
        FILE *f;

        snprintf(path, sizeof(path), "%s/j813-crashlog-dump.crashlog.bin", dir);
        f = fopen(path, "wb");
        CHECK(f != NULL && fwrite(rec, 1, n, f) == n);
        fclose(f);
        snprintf(path, sizeof(path), "%s/j813-crashlog-dump.expect.json", dir);
        f = fopen(path, "w");
        CHECK(f != NULL);
        fprintf(f, "{\"captured\":true,\"sha_ok\":true,\"locate_status\":\"ok\","
                   "\"record_version\":3,\"layout\":\"CLHE\","
                   "\"walk_status\":\"ok\",\"stable\":true,"
                   "\"source\":\"dump arm D13L\",\"physical\":\"0x103e1390000\","
                   "\"kept\":%u,\"footer\":true,\"error\":null,"
                   "\"panic_contains\":\"swap 4 never latched\","
                   "\"firmware\":\"RTKit_iOS-3000.1 synthetic\","
                   "\"time\":78187493530,\"pc\":\"0xfffffe0007a01234\","
                   "\"esr\":\"0x96000045\",\"far\":\"0x10008000040\","
                   "\"mailbox_count\":2,\"mailbox_index\":2,"
                   "\"mailbox_first\":{\"endpoint\":\"0x37\","
                   "\"message\":\"0x2400000202\",\"timestamp\":\"0x1000\"},"
                   "\"dart_disp0_status\":\"ok\",\"dart_disp0_fault\":true,"
                   "\"dart_disp0_sid\":0,\"dart_disp0_codes\":[\"PTE invalid\"],"
                   "\"dart_disp0_address\":\"0x10009a40000\","
                   "\"dart_disp0_version\":\"0x204\","
                   "\"dart_disp0_exceptions\":\"0x1\","
                   "\"dart_dcp_status\":\"ok\",\"dart_dcp_fault\":false}\n",
                used);
        fclose(f);
    }
    /* Not a crashlog (an idle area): read but not captured. */
    memset(fw, 0, sizeof(fw));
    n = asi_direct_crashlog_record(ASI_DIRECT_OK, ASI_DIRECT_CRASHLOG_SOURCE_DUMP,
                                 &w, 0, fw, sizeof(fw), &x, rec, sizeof(rec));
    CHECK(n == ASI_DIRECT_CRASHLOG_HEADER + sizeof(fw) &&
          (get32(rec + 0x48) >> 31) == 0u &&
          (int32_t)get32(rec + 0x40) == ASI_DIRECT_ERR_WIRE &&
          get32(rec + 0x70) == ASI_DIRECT_CRASHLOG_LAYOUT_NONE);
    /* Not located: a header only, never "captured". */
    n = asi_direct_crashlog_record(ASI_DIRECT_ERR_NOT_FOUND,
                                 ASI_DIRECT_CRASHLOG_SOURCE_DUMP, &w, 0, NULL, 0,
                                 &x, rec, sizeof(rec));
    CHECK(n == ASI_DIRECT_CRASHLOG_HEADER && (get32(rec + 0x48) >> 31) == 0u &&
          (int32_t)get32(rec + 0x0c) == ASI_DIRECT_ERR_NOT_FOUND);
}

/* Items 80-84 against boot 109's real crashlog bytes, read from the
 * hypervisor after the crash (n1-109-host-crashlog/out-01). The file is
 * evidence and stays out of the repository: J813_CRASHLOG_CAPTURE names it.
 * When that is set, a missing file or a different SHA-256 fails the run.
 * Every corrupt case is made here, in memory, from the real bytes. */
#define B109_BYTES 0x20000u
#define B109_SIZE 0x16000u
#define B109_RTAL 0x1000u /* the app log's offset in the capture */
static const uint8_t b109_sha256[32] = {
    0xa8, 0x82, 0xb0, 0x58, 0xab, 0x62, 0x64, 0x3c, 0xcb, 0x40, 0xd1,
    0x5b, 0xda, 0xdd, 0x23, 0x4e, 0xdc, 0x74, 0x57, 0xb4, 0xfa, 0x1f,
    0x34, 0x7d, 0xd5, 0x1e, 0x9f, 0xfa, 0x86, 0x35, 0x47, 0xfc};

enum b109_mutation {
    B109_REAL, B109_ZERO, B109_TAG, B109_SIZE_PAST, B109_SIZE_BELOW_TABLE,
    B109_COUNT, B109_ENTRY_PAST, B109_ENTRY_IN_TABLE, B109_OVERLAP,
    B109_DEPTH, B109_LOG_SIZE_OFF, B109_LOG_SIZE_PAST, B109_LOG_SIZE_SHORT,
    B109_NO_FOOTER, B109_TORN_FOOTER, B109_NO_PANIC, B109_OTHER_ENTRY,
    B109_BARE
};

static void b109_container(uint8_t *p, uint32_t size, uint32_t offset,
                           uint32_t length)
{
    memset(p, 0, 44);
    put32(p, ASI_DIRECT_CRASHLOG_CLGH);
    put32(p + 4, 0x202u);
    put32(p + 8, size);
    put32(p + 12, UINT32_C(0x64656570)); /* 'deep' */
    put32(p + 16, 1u);
    put32(p + 20, UINT32_C(0x64656570));
    put32(p + 36, offset);
    put32(p + 40, length);
}

static void b109_mutate(uint8_t *b, const uint8_t *real, unsigned m)
{
    static const uint32_t cstr[3] = {0x88u + 0xd50u, B109_RTAL + 0x20u,
                                     0x11000u + 0x58u};

    memcpy(b, real, B109_BYTES);
    switch (m) {
    case B109_ZERO: memset(b, 0, B109_BYTES); break;
    case B109_TAG: put32(b, UINT32_C(0x58585858)); break;
    case B109_SIZE_PAST: put32(b + 8, 0x30000u); break;
    case B109_SIZE_BELOW_TABLE: put32(b + 8, 0x30u); break;
    case B109_COUNT: put32(b + 16, 0x10000u); break;
    case B109_ENTRY_PAST: put32(b + 20 + 24 + 20, 0x5004u); break;
    case B109_ENTRY_IN_TABLE: put32(b + 20 + 16, 0x10u); break;
    case B109_OVERLAP: put32(b + 20 + 24 + 16, 0x10000u); break;
    case B109_DEPTH:
        /* 'root' becomes a container holding a container: 4 deep. */
        b109_container(b + 0x88, 0xf78u, 0x100u, 0x200u);
        b109_container(b + 0x188, 0x200u, 0x40u, 0x40u);
        break;
    case B109_LOG_SIZE_OFF: put32(b + B109_RTAL + 8, 0x2e80u); break;
    case B109_LOG_SIZE_PAST: put32(b + B109_RTAL + 8, 0x10020u); break;
    case B109_LOG_SIZE_SHORT: put32(b + B109_RTAL + 8, 0x2e00u); break;
    case B109_NO_FOOTER: put32(b + B109_RTAL + 0x2e50u, 0); break;
    case B109_TORN_FOOTER: put32(b + B109_RTAL + 0x2e54u, 0x304u); break;
    case B109_NO_PANIC:
        for (unsigned i = 0; i < 3u; i++)
            put32(b + cstr[i], UINT32_C(0x58585858));
        break;
    case B109_OTHER_ENTRY: put32(b + 0x11000u, UINT32_C(0x5a5a5a5a)); break;
    case B109_BARE: /* the older layout: the app log alone at offset 0 */
        memset(b, 0, B109_BYTES);
        memcpy(b, real + B109_RTAL, 0x2e70u);
        break;
    default: break;
    }
}

static const char *crashlog_status_name(int s)
{
    switch (s) {
    case ASI_DIRECT_OK: return "ok";
    case ASI_DIRECT_ERR_COUNT: return "count";
    case ASI_DIRECT_ERR_WIRE: return "no_log_header";
    case ASI_DIRECT_ERR_UNSUPPORTED: return "unsupported";
    case ASI_DIRECT_ERR_AMBIGUOUS: return "ambiguous";
    case ASI_DIRECT_ERR_INCOMPLETE: return "incomplete";
    case ASI_DIRECT_ERR_SIZE: return "size";
    default: return "?";
    }
}

static void write_file(const char *dir, const char *name, const char *suffix,
                       const void *p, size_t n)
{
    char path[1024];
    FILE *f;

    snprintf(path, sizeof(path), "%s/%s%s", dir, name, suffix);
    f = fopen(path, "wb");
    CHECK(f != NULL && fwrite(p, 1, n, f) == n);
    fclose(f);
}

static void run_crashlog_capture(const char *dir)
{
    static uint8_t real[B109_BYTES], b[B109_BYTES];
    static uint8_t rec[ASI_DIRECT_CRASHLOG_HEADER + ASI_DIRECT_CRASHLOG_MAX];
    static const char *layouts[3] = {"none", "CLHE", "CLGH"};
    static const struct {
        const char *name;
        unsigned mutation;
        uint32_t read;    /* what the capture read */
        int status;       /* parse status */
        uint32_t layout;
        uint32_t kept;
        uint32_t logs;
        uint32_t mismatches; /* item 84 */
    } cases[] = {
        {"real", B109_REAL, B109_SIZE, ASI_DIRECT_OK, 2, B109_SIZE, 3, 0},
        {"region", B109_REAL, B109_BYTES, ASI_DIRECT_OK, 2, B109_SIZE, 3, 0},
        {"truncated", B109_REAL, 0x10000u, ASI_DIRECT_ERR_SIZE, 2, 0x10000u, 0, 0},
        {"short", B109_REAL, 16u, ASI_DIRECT_ERR_SIZE, 2, 16u, 0, 0},
        {"zero", B109_ZERO, B109_SIZE, ASI_DIRECT_ERR_WIRE, 0, B109_SIZE, 0, 0},
        {"neither-tag", B109_TAG, B109_SIZE, ASI_DIRECT_ERR_WIRE, 0, B109_SIZE, 0, 0},
        {"size-past-region", B109_SIZE_PAST, B109_SIZE, ASI_DIRECT_ERR_SIZE, 2,
         B109_SIZE, 0, 0},
        {"size-below-table", B109_SIZE_BELOW_TABLE, B109_SIZE,
         ASI_DIRECT_ERR_SIZE, 2, B109_SIZE, 0, 0},
        {"huge-count", B109_COUNT, B109_SIZE, ASI_DIRECT_ERR_COUNT, 2, B109_SIZE,
         0, 0},
        {"entry-past-container", B109_ENTRY_PAST, B109_SIZE, ASI_DIRECT_ERR_SIZE,
         2, B109_SIZE, 2, 0},
        {"entry-in-table", B109_ENTRY_IN_TABLE, B109_SIZE, ASI_DIRECT_ERR_SIZE, 2,
         B109_SIZE, 0, 0},
        {"overlap", B109_OVERLAP, B109_SIZE, ASI_DIRECT_ERR_AMBIGUOUS, 2,
         B109_SIZE, 2, 0},
        {"too-deep", B109_DEPTH, B109_SIZE, ASI_DIRECT_ERR_UNSUPPORTED, 2,
         B109_SIZE, 0, 0},
        {"log-size-wrong", B109_LOG_SIZE_OFF, B109_SIZE, ASI_DIRECT_ERR_SIZE, 2,
         B109_SIZE, 1, 0},
        {"log-size-past-entry", B109_LOG_SIZE_PAST, B109_SIZE,
         ASI_DIRECT_ERR_SIZE, 2, B109_SIZE, 1, 0},
        {"log-size-short", B109_LOG_SIZE_SHORT, B109_SIZE,
         ASI_DIRECT_ERR_INCOMPLETE, 2, B109_SIZE, 1, 0},
        {"no-footer", B109_NO_FOOTER, B109_SIZE, ASI_DIRECT_ERR_INCOMPLETE, 2,
         B109_SIZE, 1, 0},
        {"torn-footer", B109_TORN_FOOTER, B109_SIZE, ASI_DIRECT_ERR_INCOMPLETE, 2,
         B109_SIZE, 1, 0},
        {"no-panic", B109_NO_PANIC, B109_SIZE, ASI_DIRECT_ERR_INCOMPLETE, 2,
         B109_SIZE, 3, 0},
        {"other-entry", B109_OTHER_ENTRY, B109_SIZE, ASI_DIRECT_OK, 2, B109_SIZE,
         2, 0},
        {"bare-clhe", B109_BARE, B109_SIZE, ASI_DIRECT_OK, 1, 0x2e70u, 1, 0},
        {"changed-between-reads", B109_REAL, B109_SIZE, ASI_DIRECT_OK, 2,
         B109_SIZE, 3, 3},
    };
    const char *path = getenv("J813_CRASHLOG_CAPTURE");
    struct asi_direct_crashlog_where w;
    struct asi_direct_crashlog_shape shape;
    struct asi_direct_crashlog_extra x;
    uint8_t digest[32];
    char text[4096];
    FILE *f;
    size_t n;

    if (path == NULL || path[0] == '\0') {
        puts("J813 crashlog: boot-109 capture check not run "
             "(J813_CRASHLOG_CAPTURE unset)");
        return;
    }
    /* The evidence first: exactly the bytes boot 109 left, or nothing. */
    f = fopen(path, "rb");
    CHECK(f != NULL);
    n = fread(real, 1, sizeof(real), f);
    CHECK(n == B109_BYTES && fgetc(f) == EOF);
    fclose(f);
    asi_direct_sha256(real, sizeof(real), digest);
    CHECK(memcmp(digest, b109_sha256, sizeof(digest)) == 0);

    memset(&w, 0, sizeof(w));
    w.iova = ASI_DIRECT_CRASHLOG_IOVA;
    w.size = B109_SIZE;
    w.physical = UINT64_C(0x103e1390000);
    w.run_iova = ASI_DIRECT_CRASHLOG_IOVA;
    w.run_length = B109_BYTES;

    /* The real container, walked by the driver's own parse. */
    CHECK(asi_direct_crashlog_used(real, B109_BYTES) == B109_SIZE);
    CHECK(asi_direct_crashlog_parse(real, B109_SIZE, &shape) == ASI_DIRECT_OK);
    CHECK(shape.layout == ASI_DIRECT_CRASHLOG_LAYOUT_CLGH &&
          shape.size == B109_SIZE && shape.version == 0x202u &&
          shape.logs == 3u && shape.entries == 4u && shape.depth == 2u &&
          shape.sections == 21u &&
          shape.flags == (ASI_DIRECT_CRASHLOG_HAS_FOOTER |
                          ASI_DIRECT_CRASHLOG_HAS_CSTR |
                          ASI_DIRECT_CRASHLOG_HAS_CVER |
                          ASI_DIRECT_CRASHLOG_HAS_CTIM |
                          ASI_DIRECT_CRASHLOG_HAS_CMBX |
                          ASI_DIRECT_CRASHLOG_HAS_CCST));

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        char name[128];
        int captured;

        b109_mutate(b, real, cases[i].mutation);
        CHECK(asi_direct_crashlog_parse(b, asi_direct_crashlog_used(b, cases[i].read),
                                      &shape) == cases[i].status);
        CHECK(shape.layout == cases[i].layout && shape.logs == cases[i].logs);
        memset(&x, 0, sizeof(x));
        x.compared = cases[i].read;
        x.mismatches = cases[i].mismatches;
        x.first_mismatch = cases[i].mismatches != 0 ? 0x1234u : 0u;
        /* The host reads no DART: those stay "not read". */
        x.dart[0].status = ASI_DIRECT_ERR_INCOMPLETE;
        x.dart[1].status = ASI_DIRECT_ERR_INCOMPLETE;
        n = asi_direct_crashlog_record(ASI_DIRECT_OK, ASI_DIRECT_CRASHLOG_SOURCE_CRASH,
                                     &w, 1234u, b, cases[i].read, &x, rec,
                                     sizeof(rec));
        CHECK(n == ASI_DIRECT_CRASHLOG_HEADER + cases[i].kept &&
              get32(rec + 0x38) == cases[i].kept &&
              (int32_t)get32(rec + 0x40) == cases[i].status &&
              get32(rec + 0x70) == cases[i].layout);
        captured = cases[i].status == ASI_DIRECT_OK && cases[i].mismatches == 0;
        CHECK((get32(rec + 0x48) >> 31) == (uint32_t)captured);
        asi_direct_sha256(b, cases[i].kept, digest);
        CHECK(memcmp(digest, rec + 0x50, 32) == 0);
        /* Item 83: one byte short of the record is refused whole. */
        CHECK(asi_direct_crashlog_record(ASI_DIRECT_OK, 2, &w, 0, b, cases[i].read,
                                       &x, rec, n - 1u) == 0);
        n = asi_direct_crashlog_record(ASI_DIRECT_OK, ASI_DIRECT_CRASHLOG_SOURCE_CRASH,
                                     &w, 1234u, b, cases[i].read, &x, rec,
                                     sizeof(rec));
        if (dir == NULL)
            continue;
        snprintf(name, sizeof(name), "j813-crashlog-b109-%s", cases[i].name);
        write_file(dir, name, ".crashlog.bin", rec, n);
        snprintf(text, sizeof(text),
                 "{\"record_version\":3,\"layout\":\"%s\",\"parse_status\":\"%s\","
                 "\"walk_status\":\"%s\",\"kept\":%u,\"captured\":%s,"
                 "\"sha_ok\":true,\"logs\":%u,\"stable\":%s}\n",
                 layouts[cases[i].layout], crashlog_status_name(cases[i].status),
                 crashlog_status_name(cases[i].status), cases[i].kept,
                 captured ? "true" : "false", cases[i].logs,
                 cases[i].mismatches == 0 ? "true" : "false");
        write_file(dir, name, ".expect.json", text, strlen(text));
    }
    /* Item 83: a read over the limit is refused, nothing is built. */
    CHECK(asi_direct_crashlog_record(ASI_DIRECT_OK, 2, &w, 0, real,
                                   ASI_DIRECT_CRASHLOG_MAX + 4u, &x, rec,
                                   sizeof(rec)) == 0);
    if (dir == NULL)
        return;
    /* What the decoder must find in the real container: as a record (the
     * capture as the driver stores it) and as the raw region. */
    {
        static const char logs[] =
            "\"logs\":3,\"log_offsets\":[\"0x88\",\"0x1000\",\"0x11000\"],"
            "\"log_sizes\":[\"0xe10\",\"0x2e70\",\"0x4e4\"],"
            "\"log_versions\":[\"0x303\",\"0x303\",\"0x302\"],"
            "\"log_owners\":[\"root\",\"RTAL\",\"\"],"
            "\"log_footers\":[true,true,true],"
            "\"panics\":[\"panic(app): app NMI, pidx: 1\","
            "\"IOMFB int_handler_gated: failure: axi_rd_err [0x40300030]\","
            "\"obj_debug.c:38\"],"
            "\"log_firmware\":[\"roottask.IOP_ASC7.RELEASE\","
            "\"RTKit: RTKit-3255.160.4.release - Client: "
            "AppleDCP-1041.120.7~2508-t8142dcp.RELEASE\",\"\"],"
            "\"log_times\":[14932191049,14932144280,14932191353],"
            "\"call_stack_depths\":[8,10,0],"
            "\"log_tasks\":[null,\"iomfb_driver\",null],"
            "\"mailbox_counts\":[[],[128,8],[]],"
            "\"mailbox_endpoints\":[[],[[\"0x2\",\"0x20\",\"0x37\"],[\"0x20\"]],[]],"
            "\"top_size\":\"0x16000\",\"top_version\":\"0x202\","
            "\"layout\":\"CLGH\",\"walk_status\":\"ok\"";

        snprintf(text, sizeof(text),
                 "{\"record_version\":3,\"captured\":true,\"sha_ok\":true,"
                 "\"parse_status\":\"ok\",\"kept\":%u,\"stable\":true,"
                 "\"source\":\"owner crash\",\"crash_ms\":1234,%s}\n",
                 B109_SIZE, logs);
        write_file(dir, "j813-crashlog-b109-real", ".expect.json", text,
                   strlen(text));
        snprintf(text, sizeof(text),
                 "{\"input\":\"region\",\"region_bytes\":%u,\"region_sha256\":"
                 "\"a882b058ab62643ccb40d15bdadd234edc7457b4fa1f347dd51e9ffa863547fc\","
                 "%s}\n",
                 B109_BYTES, logs);
        write_file(dir, "j813-crashlog-b109-raw", ".expect.json", text,
                   strlen(text));
    }
    puts("J813 crashlog: boot-109 capture (sha256 a882b058...) walked; "
         "22 generated cases agree");
}

/* Items 88-95 by hand: a session nobody started, its syslog buffer and RX
 * ring written here, every case of items 89-93 in one place. */
static void run_crashlog_tail(const char *dir)
{
    static struct asi_direct_session fake;
    static uint8_t syslog_buf[0x3000];
    static uint8_t ring_buf[3u * 0x40u + 0x400u];
    static uint8_t tail[ASI_DIRECT_CRASHLOG_TAIL_SIZE];
    static const uint8_t logs[] = {0x0e, 0x0f, 0x10, 0x05, 0x30,
                                   0x00, 0x45, 0x50, 0x01};
    uint8_t *data = ring_buf + 3u * 0x40u;
    char text[32];

    /* H1: 0x40 entries of 0x80 (stride 0xa0) in a 0x3000-byte buffer. */
    memset(&fake, 0, sizeof(fake));
    memset(syslog_buf, 0, sizeof(syslog_buf));
    memset(ring_buf, 0, sizeof(ring_buf));
    fake.rtkit.rtkit.syslog.cpu_address = syslog_buf;
    fake.rtkit.rtkit.syslog.size = sizeof(syslog_buf);
    fake.rtkit.rtkit.syslog.device_address = UINT64_C(0x10000300000);
    asi_direct_session_note_syslog(&fake, UINT64_C(8) << 52 | 0x40u |
                                            UINT64_C(0x80) << 24);
    for (size_t i = 0; i < sizeof(logs); i++) {
        uint32_t at = logs[i] * 0xa0u;

        if (at + 0x20u + 16u <= sizeof(syslog_buf)) {
            snprintf(text, sizeof(text), "line 0x%02x", logs[i]);
            memcpy(syslog_buf + at + 0x20u, text, strlen(text));
        }
        asi_direct_session_note_syslog(&fake, UINT64_C(5) << 52 | logs[i]);
    }
    /* A 0x400 RX ring, stride 0x40: a record drained and still there; one
     * drained and since overwritten; an unread one whose DCP-written size
     * runs past the ring bound. */
    fake.afk.afk.state = NTASI_AFK_STATE_STARTED;
    fake.afk.afk.rx.ready = true;
    fake.afk.afk.rx.header = ring_buf;
    fake.afk.afk.rx.data = data;
    fake.afk.afk.rx.size = 0x400u;
    fake.afk.afk.rx.stride_blocks = 1;
    put32(data + 0x00, 0x20504f49u);
    put32(data + 0x04, 0x40u);
    put32(data + 0x08, 3u);
    memcpy(data + 0x10 + 24, "powerlog", 8);
    asi_direct_session_note_rx(&fake, 0x00u, 0x40u, 3u, 0u);
    put32(data + 0x80, 0x20504f49u);
    put32(data + 0x84, 0x20u);
    put32(data + 0x88, 1u);
    asi_direct_session_note_rx(&fake, 0x80u, 0x30u, 1u, 0u);
    put32(ring_buf + 0x40, 0x100u); /* rptr */
    put32(ring_buf + 0x80, 0x200u); /* wptr */
    put32(data + 0x100, 0x20504f49u);
    put32(data + 0x104, 0x2000u);
    put32(data + 0x108, 3u);
    CHECK(asi_direct_crashlog_tail(&fake, tail, sizeof(tail)) == sizeof(tail));
    CHECK(get32(tail) == 0u && get32(tail + 0x14) == 9u &&
          get32(tail + 0x18) == 2u && get32(tail + 0x1c) == 8u);
    /* Slots, oldest first: 0x0f 0x10 0x05(back) 0x30 0x00(wrap) 0x45(past)
     * 0x50(past, outside) 0x01(back: only a step to 0 is a wrap). */
    CHECK(get32(tail + 0x20) == 0x0fu && get32(tail + 0x24) == 2u &&
          get32(tail + 0x20 + 2u * 0x140u + 0x10) == 0x8u &&
          get32(tail + 0x20 + 5u * 0x140u + 0x10) == 0x4u &&
          get32(tail + 0x20 + 6u * 0x140u + 0x10) == 0x5u &&
          get32(tail + 0x20 + 6u * 0x140u + 0xc) == 0u &&
          get32(tail + 0x20 + 4u * 0x140u + 0x10) == 0u &&
          get32(tail + 0x20 + 7u * 0x140u + 0xc) == 0x120u &&
          get32(tail + 0x20 + 7u * 0x140u + 0x10) == 0x8u);
    CHECK(get32(tail + 0xa20) == 0u && get32(tail + 0xa38) == 2u &&
          get32(tail + 0xa3c) == 0x100u && get32(tail + 0xa40) == 0x200u &&
          get32(tail + 0xa44) == 0u &&
          strcmp(ring_state(tail, 0), "ok") == 0 &&
          strcmp(ring_state(tail, 1), "overwritten") == 0);
    write_tail_case(
        dir, "j813-crashlog-tail-hand", tail,
        "{\"syslog_status\":\"ok\",\"syslog_buffer\":12288,"
        "\"syslog_entries\":64,\"syslog_msg_size\":128,\"syslog_logs\":9,"
        "\"syslog_backwards\":2,"
        "\"syslog_indexes\":[15,16,5,48,0,69,80,1],"
        "\"syslog_flags\":[[],[],[\"backwards\"],[],[],[\"past entries\"],"
        "[\"outside\",\"past entries\"],[\"backwards\"]],"
        "\"syslog_saved\":[288,288,288,288,288,288,0,288],"
        "\"syslog_texts\":[\"line 0x0f\",\"line 0x10\",\"line 0x05\","
        "\"line 0x30\",\"line 0x00\",\"line 0x45\",\"\",\"line 0x01\"],"
        "\"ring_status\":\"ok\",\"ring_size\":1024,\"ring_drained\":2,"
        "\"ring_saved\":2,\"ring_record_states\":[\"ok\",\"overwritten\"],"
        "\"ring_unread_states\":[\"refused\"],\"ring_check\":\"refused\","
        "\"ring_refused\":1}\n");

    /* H2: DCP's ring has 4 entries and wrapped twice in the last 8 LOGs:
     * the first four lines may have been reused; 3 -> 0 is a wrap. No ring. */
    memset(&fake, 0, sizeof(fake));
    memset(syslog_buf, 0, sizeof(syslog_buf));
    fake.rtkit.rtkit.syslog.cpu_address = syslog_buf;
    fake.rtkit.rtkit.syslog.size = 0x1000u;
    asi_direct_session_note_syslog(&fake, UINT64_C(8) << 52 | 4u |
                                            UINT64_C(0x40) << 24);
    for (uint32_t i = 0; i < 8u; i++) {
        snprintf(text, sizeof(text), "pass %u", i / 4u);
        memcpy(syslog_buf + (i % 4u) * 0x60u + 0x20u, text, strlen(text));
        asi_direct_session_note_syslog(&fake, UINT64_C(5) << 52 | (i % 4u));
    }
    CHECK(asi_direct_crashlog_tail(&fake, tail, sizeof(tail)) == sizeof(tail));
    CHECK(get32(tail + 0x18) == 0u && get32(tail + 0x20 + 0x10) == 0x2u &&
          get32(tail + 0x20 + 3u * 0x140u + 0x10) == 0x2u &&
          get32(tail + 0x20 + 4u * 0x140u + 0x10) == 0u &&
          (int32_t)get32(tail + 0xa20) == ASI_DIRECT_ERR_INCOMPLETE);
    write_tail_case(
        dir, "j813-crashlog-tail-wrapped", tail,
        "{\"syslog_status\":\"ok\",\"syslog_entries\":4,"
        "\"syslog_msg_size\":64,\"syslog_backwards\":0,"
        "\"syslog_indexes\":[0,1,2,3,0,1,2,3],"
        "\"syslog_flags\":[[\"reused\"],[\"reused\"],[\"reused\"],"
        "[\"reused\"],[],[],[],[]],"
        "\"syslog_texts\":[\"pass 1\",\"pass 1\",\"pass 1\",\"pass 1\","
        "\"pass 1\",\"pass 1\",\"pass 1\",\"pass 1\"],"
        "\"ring_status\":\"none\",\"ring_saved\":0,\"ring_check\":\"ok\"}\n");

    /* H3: no SYSLOG_INIT seen: indexes, no bytes. */
    memset(&fake, 0, sizeof(fake));
    fake.rtkit.rtkit.syslog.cpu_address = syslog_buf;
    fake.rtkit.rtkit.syslog.size = 0x1000u;
    asi_direct_session_note_syslog(&fake, UINT64_C(5) << 52 | 3u);
    asi_direct_session_note_syslog(&fake, UINT64_C(5) << 52 | 4u);
    CHECK(asi_direct_crashlog_tail(&fake, tail, sizeof(tail)) == sizeof(tail));
    CHECK((int32_t)get32(tail) == ASI_DIRECT_ERR_WIRE &&
          get32(tail + 0x1c) == 2u && get32(tail + 0x20 + 8) == UINT32_MAX &&
          get32(tail + 0x20 + 0xc) == 0u);
    write_tail_case(dir, "j813-crashlog-tail-noinit", tail,
                    "{\"syslog_status\":\"no_init\",\"syslog_indexes\":[3,4],"
                    "\"syslog_saved\":[0,0],\"syslog_texts\":[\"\",\"\"],"
                    "\"ring_status\":\"none\"}\n");

    /* H4: a firmware-placed syslog buffer (no CPU view): indexes only. Other
     * notes are ignored: a different type, and endpoint traffic that is not
     * syslog never reaches the note. */
    memset(&fake, 0, sizeof(fake));
    fake.rtkit.rtkit.syslog.device_address = UINT64_C(0x10000300000);
    fake.rtkit.rtkit.syslog.size = 0x4000u;
    asi_direct_session_note_syslog(&fake, UINT64_C(8) << 52 | 0x40u |
                                            UINT64_C(0x80) << 24);
    asi_direct_session_note_syslog(&fake, UINT64_C(1) << 52 | 0x77u);
    asi_direct_session_note_syslog(&fake, UINT64_C(5) << 52 | 7u);
    CHECK(asi_direct_crashlog_tail(&fake, tail, sizeof(tail)) == sizeof(tail));
    CHECK((int32_t)get32(tail) == ASI_DIRECT_ERR_UNSUPPORTED &&
          get32(tail + 4) == 0u && get32(tail + 0x14) == 1u &&
          get32(tail + 0x1c) == 1u && get32(tail + 0x20) == 7u &&
          get32(tail + 0x20 + 0xc) == 0u);
    CHECK(asi_direct_crashlog_tail(NULL, tail, sizeof(tail)) == 0);
}

/* Gate failure model item 2: the boot-56 probe values pass, and each
 * condition broken on its own refuses adoption. */
static void boot56_probe(struct asi_direct_probe_result *p)
{
    static const uint8_t sids[3] = {0, 16, 23};
    static const uint64_t roots[3] = {UINT64_C(0x103ffedc000),
                                      UINT64_C(0x103ffe9c000),
                                      UINT64_C(0x103ffeac000)};

    memset(p, 0, sizeof(*p));
    p->status = ASI_DIRECT_OK;
    p->armed = true;
    p->registers_read = true;
    p->asc_cpu_control = 0x10;
    p->asc_cpu_status = 0xec;
    p->mbox_a2i_control = NTASI_ASC_MBOX_CONTROL_EMPTY;
    p->mbox_i2a_control = NTASI_ASC_MBOX_CONTROL_EMPTY;
    for (unsigned i = 0; i < 3; i++) {
        p->streams[i].sid = sids[i];
        p->streams[i].walked = 1;
        p->streams[i].pa_width = 42;
        p->streams[i].tcr = 1;
        p->streams[i].root_physical = roots[i];
    }
}

static void run_probe_gate(void)
{
    static struct asi_direct_probe_result p;
    uint64_t roots[ASI_DIRECT_STREAM_COUNT];

    boot56_probe(&p);
    CHECK(asi_direct_gate_check_probe(&p, roots) == ASI_DIRECT_GATE_OK);
    CHECK(roots[ASI_DIRECT_STREAM_DCP] == UINT64_C(0x103ffeac000) &&
          roots[ASI_DIRECT_STREAM_PIODMA] == UINT64_C(0x103ffe9c000) &&
          roots[ASI_DIRECT_STREAM_SCANOUT] == UINT64_C(0x103ffedc000));
    for (unsigned fault = 0; fault < 12; fault++) {
        boot56_probe(&p);
        switch (fault) {
        case 0: p.armed = false; break;
        case 1: p.status = ASI_DIRECT_ERR_MAP; break;
        case 2: p.registers_read = false; break;
        case 3: p.asc_cpu_control = 0; break;
        case 4: p.mbox_i2a_control = 0; break; /* a message is waiting */
        case 5: p.mbox_a2i_control |= NTASI_ASC_MBOX_CONTROL_FULL; break;
        case 6: p.streams[1].attach_status = -84; break;
        case 7: p.streams[2].walked = 0; break;
        case 8: p.streams[0].walk_status = ASI_DIRECT_ERR_TABLE_IN_OS_RAM; break;
        case 9: p.streams[2].os_ram_pages = 1; break;
        case 10: p.streams[1].sid = 23; break; /* sid 16 missing */
        default: p.streams[0].root_physical = 0; break;
        }
        CHECK(asi_direct_gate_check_probe(&p, roots) == ASI_DIRECT_GATE_ERR_PROBE);
    }
}


/* Primary backend: actual core -> DART -> A406/A408 -> exact D590 ->
 * replacement/restoration -> unmap. GPU lease release is a caller model;
 * no physical GPU or panel timing qualification is implied. */
static int external_submit(struct asi_direct_external *b, uint64_t token,
                            uint32_t nits, uint32_t *id)
{
    int result;
    external_published_id = id;
    result = asi_direct_external_present(b, token, nits, id);
    external_published_id = NULL;
    return result;
}
static void run_external_scanout(const char *dir, unsigned fault)
{
    static const struct scenario sc = {0x80, 1, 1, 1, -1, 1, 0, 0, 0};
    static struct asi_direct_gate gate;
    static struct asi_direct_owner owner;
    struct asi_direct_external b;
    struct apple_display_present_completion e;
    uint64_t a = 0, c = 0, dva = 0, spare[8] = {0};
    uint32_t id = 0, retired = 9;
    unsigned before;
    char name[96];
    start_for_5d(&sc);
    serve(100000);
    memset(&gate, 0, sizeof(gate));
    memset(ext_expected, 0, sizeof(ext_expected));
    gate.arm = ASI_DIRECT_GATE_ARM_H;
    CHECK(asi_direct_owner_init(&owner, &session, &gate, &boot_scanout) == 0);
    asi_direct_external_init(&b);
    CHECK(asi_direct_external_acquire(&b, &session, &owner) != 0);
    CHECK(asi_direct_owner_attach_surface(&owner, &session, &gate, SHADOW_PA,
                                        FB_W, FB_H, FB_STRIDE) == 0);
    CHECK(asi_direct_external_acquire(&b, &session, &owner) == 0);
    for (unsigned k = 0; k < 2u; k++) {
        ext_expected[k].bytes = page_alloc((size_t)EXT_PAGES * PAGE);
        ext_expected[k].seed = 0xa5000000u + k;
        for (uint32_t n = 0; n < EXT_PAGES; n++) {
            /* Descending, noncontiguous 42-bit physical addresses. */
            uint64_t pa = UINT64_C(0x10a00000000) + (uint64_t)k * 0x10000000u +
                (uint64_t)(EXT_PAGES - n) * PAGE * 2u;
            uint32_t *words = (uint32_t *)(void *)(ext_expected[k].bytes +
                                                  (size_t)n * PAGE);
            ext_expected[k].pages[n] = pa;
            map_page(pa, (uint8_t *)(void *)words);
            for (uint32_t w = 0; w < PAGE / 4u; w++)
                words[w] = ext_word(ext_expected[k].seed, n, w);
        }
    }
    /* Invalid map releases an empty exclusive lease, mutates no DART. */
    before = sim.range_calls;
    CHECK(asi_direct_external_map(&b, ext_expected[0].pages, EXT_PAGES,
              FB_W + 1u, FB_H, FB_STRIDE, APPLE_DISPLAY_FMT_BGRA8888,
              &a, &dva) != 0 && !a && !b.active && sim.range_calls == before);
    CHECK(asi_direct_external_acquire(&b, &session, &owner) == 0);
    if (fault == 3u) sim.range_stuck_at = sim.range_calls + 2u;
    int st = asi_direct_external_map(&b, ext_expected[0].pages, EXT_PAGES,
              FB_W, FB_H, FB_STRIDE, APPLE_DISPLAY_FMT_BGRA8888, &a, &dva);
    if (fault == 3u) {
        CHECK(st == ASI_DIRECT_SESSION_ERR_BUSY && a != 0 &&
              session.dart_stopped && b.surfaces[0].mapped == 128u * PAGE);
        CHECK(asi_direct_external_unmap(&b, a) == ASI_DIRECT_SESSION_ERR_BUSY);
        goto done;
    }
    CHECK(st == 0 && a != 0);
    ext_expected[0].dva = dva;
    CHECK(asi_direct_external_map(&b, ext_expected[1].pages, EXT_PAGES,
              FB_W, FB_H, FB_STRIDE, APPLE_DISPLAY_FMT_BGRA8888, &c, &dva) == 0);
    ext_expected[1].dva = dva;
    CHECK(a != c && ext_expected[0].dva != dva);
    before = sim.word_count;
    CHECK(asi_direct_owner_panel_power(&owner, &session, &gate, 0) ==
          ASI_DIRECT_SESSION_ERR_BUSY);
    CHECK(asi_direct_owner_set_brightness(&owner, &session, &gate, 40) ==
          ASI_DIRECT_SESSION_ERR_BUSY && sim.word_count == before);
    if (fault == 4u) {
        unsigned n = 0;
        while (n < 8u && asi_direct_external_map(&b, ext_expected[0].pages,
            EXT_PAGES, FB_W, FB_H, FB_STRIDE, APPLE_DISPLAY_FMT_BGRA8888,
            &spare[n], &dva) == 0) n++;
        CHECK(n > 0 && n < 8u && !spare[n]);
        while (n != 0) CHECK(asi_direct_external_unmap(&b, spare[--n]) == 0);
    }
    /* First exact completion does NOT retire the surface now displayed. */
    CHECK(external_submit(&b, a, owner.saved_nits, &id) == 0 && id);
    serve(20000);
    CHECK(asi_direct_external_event(&b, &e) && e.swap_id == id &&
          e.status == APPLE_DISPLAY_PRESENT_COMPLETED &&
          e.flip_timestamp_qpc == 0 && b.current == a);
    CHECK(asi_direct_external_retired(&b, a, &retired) == 0 && !retired &&
          asi_direct_external_unmap(&b, a) == ASI_DIRECT_SESSION_ERR_BUSY);
    if (fault == 8u) {
        unsigned submits = sim.submits_seen;
        sim.next_swap_id = id - 2u; /* non-adjacent old ID, not merely duplicate */
        CHECK(external_submit(&b, c, owner.saved_nits, &id) != 0 && id == 0 &&
              b.closed && sim.submits_seen == submits);
        CHECK(asi_direct_external_unmap(&b, a) == ASI_DIRECT_SESSION_ERR_BUSY &&
              asi_direct_external_unmap(&b, c) == 0);
        goto done;
    }
    if (fault == 1u) sim.sc.reject_submit = 1;
    if (fault == 2u || fault == 5u || fault == 6u)
        sim.sc.vblank_us = 100000u;
    st = external_submit(&b, c, owner.saved_nits, &id);
    if (fault == 1u) {
        CHECK(st != 0 && asi_direct_external_event(&b, &e) &&
              e.status == APPLE_DISPLAY_PRESENT_ABANDONED && b.current == a);
        CHECK(asi_direct_external_retired(&b, c, &retired) == 0 && retired);
        CHECK(asi_direct_external_retired(&b, a, &retired) == 0 && !retired);
        sim.sc.reject_submit = 0;
        CHECK(external_submit(&b, c, owner.saved_nits, &id) == 0);
    } else CHECK(st == 0);
    if (fault == 2u) {
        uint32_t busy_id = 99;
        CHECK(b.pending && asi_direct_external_unmap(&b, a) != 0 &&
              asi_direct_external_unmap(&b, c) != 0);
        CHECK(external_submit(&b, a, owner.saved_nits, &busy_id) ==
              ASI_DIRECT_SESSION_ERR_BUSY && busy_id == 0);
        serve(50000);
        CHECK(b.pending && !asi_direct_external_event(&b, &e));
    }
    if (fault == 5u || fault == 6u) {
        struct async_cb *wrong = &async_q[async_head % ASYNC_MAX];
        uint8_t done[0x730] = {0};
        CHECK(memcmp(wrong->tag, "D590", 4) == 0);
        if (fault == 5u) put32(wrong->in, id + 100u);
        else memcpy(wrong->tag, "D593", 5);
        serve(120000);
        CHECK(b.closed && b.pending && !asi_direct_external_event(&b, &e));
        CHECK(asi_direct_external_unmap(&b, a) == ASI_DIRECT_SESSION_ERR_BUSY &&
              asi_direct_external_unmap(&b, c) == ASI_DIRECT_SESSION_ERR_BUSY);
        put32(done, id);
        async_enqueue("D590", done, sizeof(done), 0);
        /* A valid late exact completion can retire the old surface even
         * though unknown traffic has closed future presentation. */
        serve(20000);
        CHECK(asi_direct_external_event(&b, &e) && e.swap_id == id &&
              asi_direct_external_unmap(&b, a) == 0);
        CHECK(asi_direct_external_unmap(&b, c) == ASI_DIRECT_SESSION_ERR_BUSY);
        goto done; /* current surface retained, not fake-cleaned */
    }
    serve(120000);
    CHECK(asi_direct_external_event(&b, &e) && e.swap_id == id && b.current == c);
    CHECK(asi_direct_external_retired(&b, a, &retired) == 0 && retired);
    if (fault == 7u) {
        sim.range_stuck_at = sim.range_calls + 1u;
        CHECK(asi_direct_external_unmap(&b, a) == ASI_DIRECT_SESSION_ERR_BUSY &&
              b.surfaces[0].token == a && session.dart_stopped);
        goto done;
    }
    CHECK(asi_direct_external_unmap(&b, a) == 0);
    CHECK(asi_direct_external_unmap(&b, a) == ASI_DIRECT_SESSION_ERR_ARGUMENT);
    CHECK(external_submit(&b, 0, owner.saved_nits, &id) == 0);
    serve(120000);
    CHECK(asi_direct_external_event(&b, &e) && e.swap_id == id && b.current == 0);
    CHECK(asi_direct_external_unmap(&b, c) == 0 && !b.active &&
          session.scanout_opaque == NULL);
    CHECK(asi_direct_owner_set_brightness(&owner, &session, &gate, 40) == 0);
    CHECK(asi_direct_external_acquire(&b, &session, &owner) == 0);
    CHECK(asi_direct_external_map(&b, ext_expected[0].pages, EXT_PAGES,
              FB_W, FB_H, FB_STRIDE, APPLE_DISPLAY_FMT_BGRA8888, &c, &dva) == 0);
    CHECK(c != a && external_submit(&b, a, 40, &id) != 0);
    CHECK(asi_direct_external_unmap(&b, c) == 0);
done:
    check_iboot_untouched();
    CHECK(sim.violations == 0 && session.whole_sid0 == 0);
    snprintf(name, sizeof(name), "j813-primary-backend-%u", fault);
    write_transcript(dir, name, &session);
    if (dir != NULL) {
        char path[1024]; FILE *f;
        snprintf(path, sizeof(path), "%s/%s.ownership.json", dir, name);
        f = fopen(path, "w"); CHECK(f != NULL);
        fprintf(f, "{\"case\":%u,\"panel_bytes\":%u,"
                   "\"pages_per_surface\":%u,\"generation\":%llu,"
                   "\"retained_current\":%llu,\"pending\":%u,"
                   "\"closed\":%u,\"physical_qualified\":false}\n",
                fault, FB_STRIDE * FB_H, EXT_PAGES,
                (unsigned long long)b.generation,
                (unsigned long long)b.current, b.pending, b.closed);
        fclose(f);
    }
    for (unsigned k = 0; k < 2u; k++) {
        for (uint32_t n = 0; n < EXT_PAGES; n++)
            unmap_page(ext_expected[k].pages[n]);
        free(ext_expected[k].bytes);
    }
    memset(ext_expected, 0, sizeof(ext_expected));
}

static void run_external_brightness_and_sleep(void)
{
    static const struct scenario sc = {0x80, 1, 1, 1, -1, 1, 0, 0, 16000};
    static struct asi_direct_gate gate;
    static struct asi_direct_owner owner;
    static struct asi_direct_external b;
    struct apple_display_present_completion e;
    uint64_t a = 0, c = 0, dva = 0;
    uint32_t id1 = 0, id2 = 0, id3 = 0, retired = 9;
    unsigned before;

    start_for_5d(&sc);
    serve(100000);
    memset(&gate, 0, sizeof(gate));
    memset(ext_expected, 0, sizeof(ext_expected));
    gate.arm = ASI_DIRECT_GATE_ARM_H;
    CHECK(asi_direct_owner_init(&owner, &session, &gate, &boot_scanout) == 0);
    CHECK(asi_direct_owner_attach_surface(&owner, &session, &gate, SHADOW_PA,
                                        FB_W, FB_H, FB_STRIDE) == 0);
    asi_direct_external_init(&b);
    CHECK(asi_direct_external_acquire(&b, &session, &owner) == 0);
    for (unsigned k = 0; k < 2u; k++) {
        ext_expected[k].bytes = page_alloc((size_t)EXT_PAGES * PAGE);
        ext_expected[k].seed = 0xb5000000u + k;
        for (uint32_t n = 0; n < EXT_PAGES; n++) {
            uint64_t pa = UINT64_C(0x10c00000000) + (uint64_t)k * 0x10000000u +
                (uint64_t)(EXT_PAGES - n) * PAGE * 2u;
            uint32_t *words = (uint32_t *)(void *)(ext_expected[k].bytes +
                                                  (size_t)n * PAGE);
            ext_expected[k].pages[n] = pa;
            map_page(pa, (uint8_t *)(void *)words);
            for (uint32_t w = 0; w < PAGE / 4u; w++)
                words[w] = ext_word(ext_expected[k].seed, n, w);
        }
    }
    CHECK(asi_direct_external_map(&b, ext_expected[0].pages, EXT_PAGES,
              FB_W, FB_H, FB_STRIDE, APPLE_DISPLAY_FMT_BGRA8888, &a, &dva) == 0);
    ext_expected[0].dva = dva;
    CHECK(asi_direct_external_map(&b, ext_expected[1].pages, EXT_PAGES,
              FB_W, FB_H, FB_STRIDE, APPLE_DISPLAY_FMT_BGRA8888, &c, &dva) == 0);
    ext_expected[1].dva = dva;

    /* Present surface a and complete it. */
    CHECK(external_submit(&b, a, owner.saved_nits, &id1) == 0 && id1 != 0);
    serve(20000);
    CHECK(asi_direct_external_event(&b, &e) && e.swap_id == id1 && b.current == a);

    /* 1. Brightness while external scanout is active and idle:
     *    updates hardware immediately on active surface a, emits NO spurious
     *    V3 event, keeps a pinned (not retired), advances saved_nits. */
    CHECK(asi_direct_external_set_brightness(&b, &owner, 220) == 0);
    CHECK(owner.saved_nits == 220 && owner.brightness_sets == 1 &&
          sim.last_present_nits == 220 && b.current == a && !b.closed &&
          !asi_direct_external_event(&b, &e));
    CHECK(asi_direct_external_retired(&b, a, &retired) == 0 && !retired);

    /* 2. Brightness while an external flip to c is IN-FLIGHT:
     *    settles the in-flight flip first (retiring a and preserving c's
     *    completion in b.event), then applies brightness on surface c! */
    CHECK(external_submit(&b, c, owner.saved_nits, &id2) == 0 && id2 > id1);
    CHECK(b.pending);
    CHECK(asi_direct_external_set_brightness(&b, &owner, 350) == 0);
    CHECK(!b.pending && b.current == c && owner.saved_nits == 350 &&
          sim.last_present_nits == 350 && owner.brightness_sets == 2 && !b.closed);
    CHECK(asi_direct_external_event(&b, &e) && e.swap_id == id2 &&
          e.status == APPLE_DISPLAY_PRESENT_COMPLETED);
    CHECK(asi_direct_external_retired(&b, a, &retired) == 0 && retired);
    CHECK(asi_direct_external_retired(&b, c, &retired) == 0 && !retired);

    /* 3. Screen sleep (D3) while external scanout is active:
     *    blanks panel (0 nits), keeps c pinned, records blank, no event. */
    CHECK(asi_direct_external_panel_power(&b, &owner, &gate, 0) == 0);
    CHECK(!owner.panel_on && owner.blanks == 1 && b.current == c &&
          !b.closed && !asi_direct_external_event(&b, &e));
    CHECK(asi_direct_external_retired(&b, c, &retired) == 0 && !retired);
    serve(50000);
    CHECK(gate.sleep.hold_min_nits == 0);

    /* 4. Brightness change while asleep (D3): deferred, zero swaps sent. */
    before = sim.swaps_started;
    CHECK(asi_direct_external_set_brightness(&b, &owner, 180) == 0);
    CHECK(sim.swaps_started == before && owner.saved_nits == 180 &&
          owner.brightness_deferred == 1 && !owner.panel_on);

    /* 5. Screen wake (D0): restores surface c at remembered 180 nits! */
    CHECK(asi_direct_external_panel_power(&b, &owner, &gate, 1) == 0);
    CHECK(owner.panel_on && owner.restores == 1 && sim.last_present_nits == 180 &&
          b.current == c && !b.closed && !asi_direct_external_event(&b, &e));

    /* 6. Subsequent external flip after wake succeeds with monotonic swap_id
     *    and cleanly retires c! */
    CHECK(external_submit(&b, a, owner.saved_nits, &id3) == 0 && id3 > id2);
    serve(20000);
    CHECK(asi_direct_external_event(&b, &e) && e.swap_id == id3 && b.current == a);
    CHECK(asi_direct_external_retired(&b, c, &retired) == 0 && retired);

    /* 7. Clean quiesce even while asleep restores POST and unblanks! */
    CHECK(asi_direct_external_panel_power(&b, &owner, &gate, 0) == 0 && !owner.panel_on);
    CHECK(asi_direct_external_quiesce(&b, &session, &owner) == ASI_DIRECT_SESSION_ERR_BUSY);
    serve(20000);
    CHECK(asi_direct_external_event(&b, &e) && b.current == 0);
    CHECK(asi_direct_external_quiesce(&b, &session, &owner) == 0 && owner.panel_on);
    CHECK(asi_direct_external_unmap(&b, a) == 0 && asi_direct_external_unmap(&b, c) == 0);
    CHECK(asi_direct_external_stop_ready(&b, &owner) == 0);
    CHECK(sim.violations == 0 && session.whole_sid0 == 0);

    for (unsigned k = 0; k < 2u; k++) {
        for (uint32_t n = 0; n < EXT_PAGES; n++)
            unmap_page(ext_expected[k].pages[n]);
        free(ext_expected[k].bytes);
    }
    memset(ext_expected, 0, sizeof(ext_expected));
}

/* ---- Hibernation (S4) resume: cold restart, F16 ---- */

/* iBoot cold-booted DCP and built fresh roots (in new pages when `moved`,
 * else the same pages cleared); the RAM holding our tables, surfaces and
 * firmware buffers, and the iBoot framebuffer, came back as they were. The
 * firmware remembers nothing and numbers its swaps from its own start. */
static void sim_cold_boot(int moved)
{
    static struct sim keep;

    keep = sim;
    memset(&sim, 0, sizeof(sim));
    sim.sc = keep.sc;
    memcpy(sim.map, keep.map, sizeof(sim.map));
    sim.map_count = keep.map_count;
    sim.pool_cursor = keep.pool_cursor;
    memcpy(sim.allocs, keep.allocs, sizeof(sim.allocs));
    sim.alloc_count = keep.alloc_count;
    sim.tables_allocated = keep.tables_allocated;
    sim.released_handed = keep.released_handed;
    sim.clock_us = keep.clock_us + UINT64_C(30000000);
    sim.violations = keep.violations;
    memcpy(sim.first_violation, keep.first_violation,
           sizeof(sim.first_violation));
    sim.shown = sim.pending = -1;
    sim.next_swap_id = 0x10;
    async_head = async_tail = 0;
    sim_late_ack_due = 0;
    /* C8: the reset DARTs latch a record of their own. */
    sim.dart_state.dcp_bitmap = 0x20u;
    for (unsigned s = 0; s < ASI_DIRECT_STREAM_COUNT; s++) {
        if (moved) {
            sim.root[s] = carve_table(&sim.root_pa[s]);
        } else {
            sim.root[s] = keep.root[s];
            sim.root_pa[s] = keep.root_pa[s];
            memset(sim.root[s], 0, PAGE);
        }
    }
    sim_iboot_maps();
    sim_snapshot_iboot();
    memset(&keep, 0, sizeof(keep));
}

static void sim_roots(uint64_t *roots[ASI_DIRECT_STREAM_COUNT])
{
    for (unsigned s = 0; s < ASI_DIRECT_STREAM_COUNT; s++)
        roots[s] = sim.root[s];
}

static unsigned live_allocations(void)
{
    unsigned n = 0;

    for (unsigned i = 0; i < sim.alloc_count; i++)
        n += !sim.allocs[i].released;
    return n;
}

static void check_full_start_again(const char *name)
{
    if (session.status != ASI_DIRECT_SESSION_OK || sim.violations != 0)
        fprintf(stderr, "%s: status %d step %u cause %d; %u violations: %s\n",
                name, session.status, session.step, session.cause,
                sim.violations, sim.first_violation);
    CHECK(session.started && session.step == ASI_DIRECT_STEP_RUNNING);
    CHECK(sim.wake_seen && sim.epmap_done && sim.system_started_mask == 0x51eu);
    CHECK(sim.ap_on && sim.app_started == 3 && sim.shmem_set);
    CHECK(sim.afk_started && session.afk_started);
    CHECK(sim.call_count == EXPECTED_CALLS);
    for (unsigned i = 0; i < EXPECTED_CALLS; i++)
        CHECK(strcmp(sim.calls[i].tag, expected_calls[i]) == 0);
    CHECK(sim.a411 == 1 && session.client.start_complete);
    CHECK(sim.d451_checked && sim.d452_checked && sim.d202_checked);
    CHECK(session.s2r_state == ASI_DIRECT_S2R_RUNNING);
    /* C8: the baseline is the reset DARTs' record, not the old one. */
    CHECK(session.dart_baseline.taken != 0 &&
          session.dart_baseline.dcp_bitmap == 0x20u && !session.dart_stopped);
}

static unsigned s2r_downs;
static unsigned s2r_ups;

static int op_s2r_down(void *o)
{
    (void)o;
    s2r_downs++;
    return 0;
}

static int op_s2r_up(void *o)
{
    (void)o;
    s2r_ups++;
    return 0;
}

/* The panel is off: the whole S2R stop, as the platform runs it. */
static void sim_s2r_suspend(void)
{
    unsigned downs = s2r_downs, ups = s2r_ups;

    session.ops.s2r_power_down = op_s2r_down;
    session.ops.s2r_power_up = op_s2r_up;
    session.client.proto_v27_2 = 1;
    sim.s2r = 1;
    CHECK(asi_direct_session_s2r_suspend(&session) == ASI_DIRECT_SESSION_OK);
    sim.s2r = 0;
    CHECK(session.s2r_state == ASI_DIRECT_S2R_DOMAINS_OFF && sim.s2r_idle &&
          s2r_downs == downs + 1u && s2r_ups == ups &&
          !session.serviceable);
    if (sim.violations != 0)
        fprintf(stderr, "s2r suspend: %s\n", sim.first_violation);
}

/* C1-C12, C17, C18: two resumes, the first after a D3 with the roots in the
 * same pages, the second with the panel left on and the roots moved. Each
 * runs the whole start again, shows Windows' surface at the saved level
 * through the new roots and ends with as many live buffers as before. */
static void run_cold_restart(const char *dir)
{
    static const struct scenario sc = {0x80, 1, 1, 1, -1, 1, 0, 0, 0};
    static struct asi_direct_gate gate;
    static struct asi_direct_owner owner;
    uint64_t *roots[ASI_DIRECT_STREAM_COUNT];
    unsigned before, live_before, tables_before;

    start_for_5d(&sc);
    serve(100000);
    sim.dart_state.dcp_bitmap = 0x10u; /* latched before the owner came */
    memset(&gate, 0, sizeof(gate));
    gate.arm = ASI_DIRECT_GATE_ARM_H;
    CHECK(asi_direct_owner_init(&owner, &session, &gate, &boot_scanout) == 0);
    CHECK(session.dart_baseline.taken != 0 &&
          session.dart_baseline.dcp_bitmap == 0x10u);
    CHECK(asi_direct_owner_attach_surface(&owner, &session, &gate, SHADOW_PA,
                                        FB_W, FB_H, FB_STRIDE) == 0);
    CHECK(asi_direct_owner_set_brightness(&owner, &session, &gate, 90) == 0);
    serve(100000);
    CHECK(session.live_slots != 0);
    live_before = live_allocations();
    tables_before = sim.tables_allocated;

    /* C1, C15: a warm resume is LIVE and the restart writes nothing. */
    sim_roots(roots);
    CHECK(asi_direct_session_dart_resume_state(&session, roots) ==
          ASI_DIRECT_DART_RESUME_LIVE);
    before = sim.word_count;
    CHECK(asi_direct_session_restart_cold(&session, roots) ==
          ASI_DIRECT_SESSION_ERR_STATE);
    CHECK(sim.word_count == before && session.started &&
          session.restarts_cold == 0);

    for (unsigned cycle = 0; cycle < 2u; cycle++) {
        int panel_was_on = cycle == 1u;

        if (!panel_was_on) {
            CHECK(asi_direct_owner_panel_power(&owner, &session, &gate, 0) == 0);
            /* C9: a suspend that never resumed before the image was written. */
            sim_s2r_suspend();
        }
        session.cursor_hw_visible = 1; /* C17 */
        sim_cold_boot((int)cycle);
        sim_roots(roots);
        /* P2: the words a cold boot leaves, with the DCP idle. */
        CHECK(asi_direct_session_resume_power(&session, 0x000020ffu,
                                              0x000020ffu, 0x1000030fu) ==
              ASI_DIRECT_RESUME_POWER_ON);
        CHECK(asi_direct_session_dart_resume_state(&session, roots) ==
              ASI_DIRECT_DART_RESUME_COLD);
        (void)asi_direct_session_restart_cold(&session, roots);
        check_full_start_again("cold-restart");
        CHECK(session.restarts_cold == cycle + 1u && session.live_slots == 0 &&
              !session.cursor_hw_visible);
        /* C12: the owner's view is reset without a swap. */
        before = sim.swaps_started;
        CHECK(asi_direct_owner_cold_restarted(&owner, &session, NULL) ==
              panel_was_on);
        CHECK(!owner.panel_on && sim.swaps_started == before);
        /* C6: D0 shows Windows' surface through the new roots. */
        CHECK(asi_direct_owner_panel_power(&owner, &session, &gate, 1) == 0);
        CHECK(owner.panel_on && sim.last_kind == 2 &&
              sim.last_present_nits == 90 && sim.swaps_started > before);
        serve(100000);
        CHECK(!session.dart_stopped && session.live_slots != 0);
        CHECK(asi_direct_owner_set_brightness(&owner, &session, &gate, 90) == 0);
        /* C4, C5: what the old firmware held went back; nothing grew. */
        CHECK(live_allocations() == live_before);
        CHECK(sim.tables_allocated == tables_before);
        check_iboot_untouched();
        if (sim.violations != 0)
            fprintf(stderr, "cold-restart: %s\n", sim.first_violation);
        CHECK(sim.violations == 0 && session.cpu_writes_refused == 0);
    }
    write_transcript(dir, "j813-session-cold-restart", &session);
}

/* P2: the domains' own words decide, and what the image remembers of an S2R
 * only names who lowered them. */
static void run_resume_power(void)
{
    static const uint32_t on[] = {
        0x000020ffu,  /* held on, no AUTO_ENABLE */
        0x1f0003ffu,  /* AUTO_ENABLE, busy */
        0x1000030fu,  /* AUTO_ENABLE, target f, idle: actual 0 */
    };
    static const uint32_t lowered[] = {
        0x0f000100u,  /* as s2r_power_down left DISP_CPU */
        0x00000300u,
        0x0f000900u,  /* the parent went off as well */
    };
    static const uint32_t odd[] = {
        0x000028ffu,  /* PARENT_OFF or still moving, whatever actual says */
        0x1000080fu,
        0x0000000fu,  /* asked to go on by hand, not there yet */
        0x000000f0u + 0x00000800u,
        0x10000000u,  /* AUTO_ENABLE with target 0: nobody here writes that */
        0x00000044u,  /* a retention state */
    };
    static const enum asi_direct_s2r_state states[] = {
        ASI_DIRECT_S2R_RUNNING, ASI_DIRECT_S2R_IDLE_OR_STOPPED,
        ASI_DIRECT_S2R_DOMAINS_OFF, ASI_DIRECT_S2R_FAULTED,
        ASI_DIRECT_S2R_REFUSED_OFF,
    };
    static struct asi_direct_session s;
    uint32_t w[3];

    for (unsigned k = 0; k < sizeof(states) / sizeof(states[0]); k++) {
        int ours = states[k] == ASI_DIRECT_S2R_DOMAINS_OFF ||
                   states[k] == ASI_DIRECT_S2R_FAULTED;

        memset(&s, 0, sizeof(s));
        s.s2r_state = states[k];
        for (unsigned i = 0; i < 27u; i++)
            CHECK(asi_direct_session_resume_power(&s, on[i % 3u],
                      on[i / 3u % 3u], on[i / 9u]) ==
                  ASI_DIRECT_RESUME_POWER_ON);
        for (unsigned i = 0; i < 27u; i++)
            CHECK(asi_direct_session_resume_power(&s, lowered[i % 3u],
                      lowered[i / 3u % 3u], lowered[i / 9u]) ==
                  (ours ? ASI_DIRECT_RESUME_POWER_S2R
                        : ASI_DIRECT_RESUME_POWER_REFUSE));
        for (unsigned at = 0; at < 3u; at++) {
            for (unsigned i = 0; i < sizeof(odd) / sizeof(odd[0]); i++) {
                w[0] = w[1] = w[2] = 0x000020ffu;
                w[at] = odd[i];
                CHECK(asi_direct_session_resume_power(&s, w[0], w[1], w[2]) ==
                      ASI_DIRECT_RESUME_POWER_REFUSE);
                w[0] = w[1] = w[2] = 0x0f000100u;
                w[at] = odd[i];
                CHECK(asi_direct_session_resume_power(&s, w[0], w[1], w[2]) ==
                      ASI_DIRECT_RESUME_POWER_REFUSE);
            }
            /* One domain off under two that are on, and the reverse. */
            w[0] = w[1] = w[2] = 0x000020ffu;
            w[at] = 0x0f000100u;
            CHECK(asi_direct_session_resume_power(&s, w[0], w[1], w[2]) ==
                  ASI_DIRECT_RESUME_POWER_REFUSE);
            w[0] = w[1] = w[2] = 0x0f000100u;
            w[at] = 0x1000030fu;
            CHECK(asi_direct_session_resume_power(&s, w[0], w[1], w[2]) ==
                  ASI_DIRECT_RESUME_POWER_REFUSE);
        }
    }
    CHECK(asi_direct_session_resume_power(NULL, 0x20ffu, 0x20ffu, 0x20ffu) ==
          ASI_DIRECT_RESUME_POWER_REFUSE);
    puts("resume power words: passed");
}

/* C3, C15: a foreign entry where one of our tables was, or a session that
 * never started: refused, and nothing written anywhere. */
static void run_cold_restart_refused(void)
{
    static const struct scenario sc = {0x80, 1, 1, 1, -1, 1, 0, 0, 0};
    struct asi_direct_session_config cfg;
    uint64_t *roots[ASI_DIRECT_STREAM_COUNT];
    uint64_t snapshot[ASI_DIRECT_STREAM_COUNT][ASI_DIRECT_ROOT_ENTRIES];
    const struct ntasi_dart_handoff_table *t = NULL;
    unsigned before, invals, live;

    sim_reset(&sc);
    session_config(&cfg);
    CHECK(asi_direct_session_init(&session, &ops, NULL, &cfg) ==
          ASI_DIRECT_SESSION_OK);
    sim_roots(roots);
    CHECK(asi_direct_session_dart_resume_state(&session, roots) ==
          ASI_DIRECT_DART_RESUME_MIXED);
    CHECK(asi_direct_session_restart_cold(&session, roots) ==
          ASI_DIRECT_SESSION_ERR_STATE);
    CHECK(sim.word_count == 0 && sim.alloc_count == 0);

    start_for_5d(&sc);
    serve(100000);
    sim_cold_boot(0);
    for (uint32_t w = 0; w < session.dart[ASI_DIRECT_STREAM_DCP].window_count;
         w++) {
        if (session.dart[ASI_DIRECT_STREAM_DCP].tables[w].owned) {
            t = &session.dart[ASI_DIRECT_STREAM_DCP].tables[w];
            break;
        }
    }
    CHECK(t != NULL);
    sim.root[ASI_DIRECT_STREAM_DCP][t->root_index] =
        make_table(CARVE_PA + 0x180000); /* iBoot put something there */
    for (unsigned s = 0; s < ASI_DIRECT_STREAM_COUNT; s++)
        memcpy(snapshot[s], sim.root[s], sizeof(snapshot[s]));
    sim_roots(roots);
    CHECK(asi_direct_session_dart_resume_state(&session, roots) ==
          ASI_DIRECT_DART_RESUME_MIXED);
    before = sim.word_count;
    live = live_allocations();
    invals = sim.invalidations[0] + sim.invalidations[1] + sim.invalidations[2];
    CHECK(asi_direct_session_restart_cold(&session, roots) ==
          ASI_DIRECT_SESSION_ERR_STATE);
    CHECK(sim.word_count == before && session.restarts_cold == 0 &&
          sim.invalidations[0] + sim.invalidations[1] + sim.invalidations[2] ==
              invals);
    for (unsigned s = 0; s < ASI_DIRECT_STREAM_COUNT; s++)
        CHECK(memcmp(snapshot[s], sim.root[s], sizeof(snapshot[s])) == 0);
    CHECK(live_allocations() == live);
    CHECK(sim.violations == 0);
}

/* C14: the new firmware never answers SET_SHMEM. The restart stops at
 * INIT_COMPLETE with the session down, every new buffer still mapped, and
 * a D0 afterwards sends nothing. */
static void run_cold_restart_fails(void)
{
    static const struct scenario sc = {0x80, 1, 1, 1, -1, 1, 0, 0, 0};
    static struct asi_direct_gate gate;
    static struct asi_direct_owner owner;
    uint64_t *roots[ASI_DIRECT_STREAM_COUNT];
    unsigned before;

    start_for_5d(&sc);
    serve(100000);
    memset(&gate, 0, sizeof(gate));
    gate.arm = ASI_DIRECT_GATE_ARM_H;
    CHECK(asi_direct_owner_init(&owner, &session, &gate, &boot_scanout) == 0);
    CHECK(asi_direct_owner_attach_surface(&owner, &session, &gate, SHADOW_PA,
                                        FB_W, FB_H, FB_STRIDE) == 0);
    sim_cold_boot(1);
    sim.sc.init_complete = 0;
    sim_roots(roots);
    CHECK(asi_direct_session_restart_cold(&session, roots) ==
          ASI_DIRECT_SESSION_ERR_DCPEP);
    CHECK(session.step == ASI_DIRECT_STEP_INIT_COMPLETE && !session.started &&
          session.restarts_cold == 1);
    CHECK(range_mapped_ram(0, sim.shmem_dva, ASI_DIRECT_SESSION_SHMEM_SIZE));
    CHECK(range_mapped_ram(0, sim.afk_dva, sim.afk_bufsz));
    CHECK(asi_direct_owner_cold_restarted(&owner, &session, NULL) ==
          ASI_DIRECT_SESSION_ERR_STATE);
    before = sim.word_count;
    CHECK(asi_direct_owner_panel_power(&owner, &session, &gate, 1) != 0);
    CHECK(sim.word_count == before);
    /* C15: not again on top of a failed one. */
    CHECK(asi_direct_session_restart_cold(&session, roots) ==
          ASI_DIRECT_SESSION_ERR_STATE);
    check_iboot_untouched();
    CHECK(sim.violations == 0 && session.cpu_writes_refused == 0);
}

/* C13: hibernation with an external flip in flight. Its completion died with
 * the old firmware: ABANDONED, its surface retired, the current one shown
 * again on D0, and flips numbered by the new firmware go through. */
/* C19/C20: what the old firmware left behind. A D451 buffer it still held is
 * unmapped from both streams and its pages go back; a swap a late A406 left
 * started, or a call still owed, belongs to the old firmware and the new one
 * never sees an A408 for it. */
static unsigned buffers_used(void)
{
    unsigned n = 0;

    for (unsigned i = 0; i < ASI_DIRECT_SESSION_MAX_BUFFERS; i++)
        n += session.buffers[i].used != 0;
    return n;
}

static void run_cold_restart_leftovers(void)
{
    static const struct scenario sc = {0x80, 1, 1, 1, -1, 1, 0, 0, 0};
    static struct asi_direct_gate gate;
    static struct asi_direct_owner owner;
    uint64_t *roots[ASI_DIRECT_STREAM_COUNT];
    uint64_t held = 0, pa = 0;
    unsigned live = 0, reused = 0;

    for (unsigned pass = 0; pass < 2u; pass++) {
        sim_storm_drop = pass == 0 ? 2u : 0u;
        start_for_5d(&sc);
        sim_storm_drop = 0;
        serve(100000);
        memset(&gate, 0, sizeof(gate));
        CHECK(asi_direct_owner_init(&owner, &session, &gate, &boot_scanout) == 0);
        CHECK(asi_direct_owner_attach_surface(&owner, &session, &gate,
                  SHADOW_PA, FB_W, FB_H, FB_STRIDE) == 0 &&
              owner.attach.completed);
        if (pass == 0) {
            held = sim.d451_dva;
            CHECK(buffers_used() == 1 &&
                  translate(ASI_DIRECT_STREAM_DCP, held, &pa) == 0 &&
                  translate(ASI_DIRECT_STREAM_PIODMA, held, &pa) == 0);
        }
        sim_late_a406_us = 700000;
        CHECK(asi_direct_owner_set_brightness(&owner, &session, &gate, 249) ==
              ASI_DIRECT_SESSION_ERR_SWAP);
        CHECK(session.owed.active && session.dcpep.channel_dirty);
        if (pass == 0) {
            /* The late reply lands: the swap stays open in the old firmware. */
            serve(800000);
            CHECK(!session.owed.active && session.open_swap_id != 0);
        }
        live = live_allocations();
        reused = session.late_swaps_reused;

        sim_cold_boot(0);
        sim_roots(roots);
        CHECK(asi_direct_session_restart_cold(&session, roots) ==
              ASI_DIRECT_SESSION_OK);
        check_full_start_again(pass == 0 ? "leftover buffer, open swap"
                                         : "call owed");
        CHECK(session.open_swap_id == 0 && !session.owed.active &&
              !session.dcpep.channel_dirty && buffers_used() == 0);
        if (pass == 0) {
            CHECK(translate(ASI_DIRECT_STREAM_DCP, held, &pa) != 0 &&
                  translate(ASI_DIRECT_STREAM_PIODMA, held, &pa) != 0);
            CHECK(live_allocations() < live);
        } else {
            CHECK(live_allocations() == live);
        }
        CHECK(asi_direct_owner_cold_restarted(&owner, &session, NULL) == 1);
        CHECK(asi_direct_owner_panel_power(&owner, &session, &gate, 1) == 0 &&
              sim.last_present_nits == owner.saved_nits);
        serve(800000);
        CHECK(session.late_replies == (pass == 0 ? 1u : 0u) &&
              session.late_swaps_reused == reused);
        CHECK(asi_direct_owner_set_brightness(&owner, &session, &gate, 120) == 0 &&
              sim.last_present_nits == 120);
        CHECK(sim.violations == 0 && !session.crashed &&
              !session.dart_stopped);
    }
    printf("cold restart drops what the old firmware held: passed\n");
}

static void run_cold_restart_external(void)
{
    static const struct scenario sc = {0x80, 1, 1, 1, -1, 1, 0, 0, 16000};
    static struct asi_direct_gate gate;
    static struct asi_direct_owner owner;
    static struct asi_direct_external b;
    struct apple_display_present_completion e;
    uint64_t *roots[ASI_DIRECT_STREAM_COUNT];
    uint64_t a = 0, c = 0, dva = 0;
    uint32_t id1 = 0, id2 = 0, id3 = 0, retired = 9;

    start_for_5d(&sc);
    serve(100000);
    memset(&gate, 0, sizeof(gate));
    memset(ext_expected, 0, sizeof(ext_expected));
    gate.arm = ASI_DIRECT_GATE_ARM_H;
    CHECK(asi_direct_owner_init(&owner, &session, &gate, &boot_scanout) == 0);
    CHECK(asi_direct_owner_attach_surface(&owner, &session, &gate, SHADOW_PA,
                                        FB_W, FB_H, FB_STRIDE) == 0);
    asi_direct_external_init(&b);
    CHECK(asi_direct_external_acquire(&b, &session, &owner) == 0);
    for (unsigned k = 0; k < 2u; k++) {
        ext_expected[k].bytes = page_alloc((size_t)EXT_PAGES * PAGE);
        ext_expected[k].seed = 0xc5000000u + k;
        for (uint32_t n = 0; n < EXT_PAGES; n++) {
            uint64_t pa = UINT64_C(0x10c00000000) + (uint64_t)k * 0x10000000u +
                (uint64_t)(EXT_PAGES - n) * PAGE * 2u;
            uint32_t *words = (uint32_t *)(void *)(ext_expected[k].bytes +
                                                  (size_t)n * PAGE);
            ext_expected[k].pages[n] = pa;
            map_page(pa, (uint8_t *)(void *)words);
            for (uint32_t w = 0; w < PAGE / 4u; w++)
                words[w] = ext_word(ext_expected[k].seed, n, w);
        }
    }
    CHECK(asi_direct_external_map(&b, ext_expected[0].pages, EXT_PAGES,
              FB_W, FB_H, FB_STRIDE, APPLE_DISPLAY_FMT_BGRA8888, &a, &dva) == 0);
    ext_expected[0].dva = dva;
    CHECK(asi_direct_external_map(&b, ext_expected[1].pages, EXT_PAGES,
              FB_W, FB_H, FB_STRIDE, APPLE_DISPLAY_FMT_BGRA8888, &c, &dva) == 0);
    ext_expected[1].dva = dva;
    CHECK(external_submit(&b, a, owner.saved_nits, &id1) == 0 && id1 != 0);
    serve(20000);
    CHECK(asi_direct_external_event(&b, &e) && e.swap_id == id1 && b.current == a);
    CHECK(external_submit(&b, c, owner.saved_nits, &id2) == 0 && b.pending);

    sim_cold_boot(1); /* the D590 for id2 never comes */
    sim_roots(roots);
    CHECK(asi_direct_session_restart_cold(&session, roots) ==
          ASI_DIRECT_SESSION_OK);
    CHECK(asi_direct_owner_cold_restarted(&owner, &session, NULL) == 1);
    CHECK(asi_direct_external_cold_restarted(&b) == ASI_DIRECT_SESSION_OK);
    CHECK(!b.pending && !b.closed && b.current == a);
    CHECK(asi_direct_external_event(&b, &e) && e.swap_id == id2 &&
          e.status == APPLE_DISPLAY_PRESENT_ABANDONED);
    CHECK(asi_direct_external_retired(&b, c, &retired) == 0 && retired);
    CHECK(asi_direct_external_retired(&b, a, &retired) == 0 && !retired);
    CHECK(asi_direct_external_panel_power(&b, &owner, &gate, 1) == 0);
    CHECK(owner.panel_on && sim.last_present_nits == owner.saved_nits);
    /* The new firmware's ids start below id2. */
    CHECK(external_submit(&b, c, owner.saved_nits, &id3) == 0 && id3 != 0 &&
          id3 < id2);
    serve(20000);
    CHECK(asi_direct_external_event(&b, &e) && e.swap_id == id3 &&
          e.status == APPLE_DISPLAY_PRESENT_COMPLETED && b.current == c);
    CHECK(asi_direct_external_retired(&b, a, &retired) == 0 && retired);
    check_iboot_untouched();
    if (sim.violations != 0)
        fprintf(stderr, "cold-restart-external: %s\n", sim.first_violation);
    CHECK(sim.violations == 0 && !session.dart_stopped);

    for (unsigned k = 0; k < 2u; k++) {
        for (uint32_t n = 0; n < EXT_PAGES; n++)
            unmap_page(ext_expected[k].pages[n]);
        free(ext_expected[k].bytes);
    }
    memset(ext_expected, 0, sizeof(ext_expected));
}

/* The panel is off, the machine was hibernated and the new firmware runs:
 * the surface that was on screen must be releasable without a swap, or its
 * pages stay mapped until the panel comes on. */
static void run_release_dark(void)
{
    static const struct scenario sc = {0x80, 1, 1, 1, -1, 1, 0, 0, 16000};
    static struct asi_direct_gate gate;
    static struct asi_direct_owner owner;
    static struct asi_direct_external b;
    struct apple_display_present_completion e;
    uint64_t *roots[ASI_DIRECT_STREAM_COUNT];
    uint64_t a = 0, c = 0, dva = 0, generation;
    uint32_t id = 0, retired = 9, live;

    start_for_5d(&sc);
    serve(100000);
    memset(&gate, 0, sizeof(gate));
    memset(ext_expected, 0, sizeof(ext_expected));
    gate.arm = ASI_DIRECT_GATE_ARM_H;
    CHECK(asi_direct_owner_init(&owner, &session, &gate, &boot_scanout) == 0);
    CHECK(asi_direct_owner_attach_surface(&owner, &session, &gate, SHADOW_PA,
                                        FB_W, FB_H, FB_STRIDE) == 0);
    asi_direct_external_init(&b);
    CHECK(asi_direct_external_release_dark(NULL, &owner) ==
          ASI_DIRECT_SESSION_ERR_ARGUMENT);
    CHECK(asi_direct_external_release_dark(&b, NULL) ==
          ASI_DIRECT_SESSION_ERR_ARGUMENT);
    CHECK(asi_direct_external_release_dark(&b, &owner) ==
          ASI_DIRECT_SESSION_ERR_STATE); /* no lease */
    CHECK(asi_direct_external_acquire(&b, &session, &owner) == 0);
    for (unsigned k = 0; k < 2u; k++) {
        ext_expected[k].bytes = page_alloc((size_t)EXT_PAGES * PAGE);
        ext_expected[k].seed = 0xd5000000u + k;
        for (uint32_t n = 0; n < EXT_PAGES; n++) {
            uint64_t pa = UINT64_C(0x10c00000000) + (uint64_t)k * 0x10000000u +
                (uint64_t)(EXT_PAGES - n) * PAGE * 2u;
            uint32_t *words = (uint32_t *)(void *)(ext_expected[k].bytes +
                                                  (size_t)n * PAGE);
            ext_expected[k].pages[n] = pa;
            map_page(pa, (uint8_t *)(void *)words);
            for (uint32_t w = 0; w < PAGE / 4u; w++)
                words[w] = ext_word(ext_expected[k].seed, n, w);
        }
    }
    CHECK(asi_direct_external_map(&b, ext_expected[0].pages, EXT_PAGES,
              FB_W, FB_H, FB_STRIDE, APPLE_DISPLAY_FMT_BGRA8888, &a, &dva) == 0);
    ext_expected[0].dva = dva;
    CHECK(asi_direct_external_map(&b, ext_expected[1].pages, EXT_PAGES,
              FB_W, FB_H, FB_STRIDE, APPLE_DISPLAY_FMT_BGRA8888, &c, &dva) == 0);
    ext_expected[1].dva = dva;
    /* Nothing of ours is on screen yet: nothing to release, panel on. */
    CHECK(asi_direct_external_release_dark(&b, &owner) ==
          ASI_DIRECT_SESSION_ERR_BUSY);
    CHECK(external_submit(&b, a, owner.saved_nits, &id) == 0 && id != 0);
    serve(20000);
    CHECK(asi_direct_external_event(&b, &e) && b.current == a);

    CHECK(owner.panel_on && asi_direct_external_release_dark(&b, &owner) ==
          ASI_DIRECT_SESSION_ERR_BUSY);
    CHECK(asi_direct_external_panel_power(&b, &owner, &gate, 0) == 0);
    CHECK(!owner.panel_on && b.current == a);
    /* The same firmware still runs: a blank does not prove the slot idle. */
    live = session.live_slots;
    CHECK(live != 0 && asi_direct_external_release_dark(&b, &owner) ==
          ASI_DIRECT_SESSION_ERR_BUSY);
    CHECK(b.current == a && session.live_slots == live);
    CHECK(asi_direct_external_retired(&b, a, &retired) == 0 && !retired);

    sim_s2r_suspend();
    CHECK(asi_direct_external_release_dark(&b, &owner) ==
          ASI_DIRECT_SESSION_ERR_STATE);

    sim_cold_boot(1);
    sim_roots(roots);
    CHECK(asi_direct_session_restart_cold(&session, roots) ==
          ASI_DIRECT_SESSION_OK);
    (void)asi_direct_owner_cold_restarted(&owner, &session, NULL);
    CHECK(asi_direct_external_cold_restarted(&b) == ASI_DIRECT_SESSION_OK);
    CHECK(!owner.panel_on && b.current == a);
    CHECK(asi_direct_external_retired(&b, a, &retired) == 0 && !retired);
    CHECK(asi_direct_external_unmap(&b, a) != 0);
    generation = b.generation;
    CHECK(asi_direct_external_release_dark(&b, &owner) == ASI_DIRECT_SESSION_OK);
    CHECK(b.current == 0 && b.generation == generation + 1u);
    CHECK(asi_direct_external_release_dark(&b, &owner) == ASI_DIRECT_SESSION_OK);
    CHECK(b.generation == generation + 1u); /* once is enough */
    CHECK(asi_direct_external_retired(&b, a, &retired) == 0 && retired);
    CHECK(asi_direct_external_unmap(&b, a) == 0);
    /* The pages go back to Windows here; the firmware must never read them. */
    for (uint32_t n = 0; n < EXT_PAGES; n++)
        unmap_page(ext_expected[0].pages[n]);
    free(ext_expected[0].bytes);
    memset(&ext_expected[0], 0, sizeof(ext_expected[0]));

    CHECK(asi_direct_external_panel_power(&b, &owner, &gate, 1) == 0);
    CHECK(owner.panel_on && sim.last_present_nits == owner.saved_nits);
    CHECK(external_submit(&b, c, owner.saved_nits, &id) == 0 && id != 0);
    serve(20000);
    CHECK(asi_direct_external_event(&b, &e) && e.swap_id == id &&
          e.status == APPLE_DISPLAY_PRESENT_COMPLETED && b.current == c);
    check_iboot_untouched();
    if (sim.violations != 0)
        fprintf(stderr, "release-dark: %s\n", sim.first_violation);
    CHECK(sim.violations == 0 && !session.dart_stopped);

    for (uint32_t n = 0; n < EXT_PAGES; n++)
        unmap_page(ext_expected[1].pages[n]);
    free(ext_expected[1].bytes);
    memset(ext_expected, 0, sizeof(ext_expected));
    printf("surface released while the panel is dark: passed\n");
}

static unsigned dark_up_range_calls, dark_up_words;
static int dark_flush_fail;

static int op_dark_up(void *o)
{
    (void)o;
    s2r_ups++;
    dark_up_range_calls = sim.range_calls;
    dark_up_words = sim.word_count;
    return 0;
}

static int op_dark_flush_fails(void *o, uint32_t sid, uint64_t first,
                               uint64_t last)
{
    (void)o; (void)sid; (void)first; (void)last;
    dark_flush_fail++;
    return ASI_DIRECT_INVALIDATE_TIMEOUT;
}

/* A surface Windows frees while the display domains are off goes back at once.
 * The TLB command waits for the power, and runs before the firmware does. */
static void run_unmap_dark(void)
{
    static const struct scenario sc = {0x80, 1, 1, 1, -1, 1, 0, 0, 16000};
    static struct asi_direct_gate gate;
    static struct asi_direct_owner owner;
    static struct asi_direct_external b;
    struct apple_display_present_completion e;
    int (*range)(void *, uint32_t, uint64_t, uint64_t);
    uint64_t *roots[ASI_DIRECT_STREAM_COUNT];
    uint64_t t[2] = {0, 0}, extra = 0, dva = 0;
    uint32_t id = 0, retired = 9, slot, calls, words;

    start_for_5d(&sc);
    serve(100000);
    memset(&gate, 0, sizeof(gate));
    memset(ext_expected, 0, sizeof(ext_expected));
    gate.arm = ASI_DIRECT_GATE_ARM_H;
    CHECK(asi_direct_owner_init(&owner, &session, &gate, &boot_scanout) == 0);
    CHECK(asi_direct_owner_attach_surface(&owner, &session, &gate, SHADOW_PA,
                                        FB_W, FB_H, FB_STRIDE) == 0);
    asi_direct_external_init(&b);
    CHECK(asi_direct_external_acquire(&b, &session, &owner) == 0);
    for (unsigned k = 0; k < 2u; k++) {
        ext_expected[k].bytes = page_alloc((size_t)EXT_PAGES * PAGE);
        ext_expected[k].seed = 0xd6000000u + k;
        for (uint32_t n = 0; n < EXT_PAGES; n++) {
            uint64_t pa = UINT64_C(0x10c00000000) + (uint64_t)k * 0x10000000u +
                (uint64_t)(EXT_PAGES - n) * PAGE * 2u;
            uint32_t *w32 = (uint32_t *)(void *)(ext_expected[k].bytes +
                                                (size_t)n * PAGE);
            ext_expected[k].pages[n] = pa;
            map_page(pa, (uint8_t *)(void *)w32);
            for (uint32_t w = 0; w < PAGE / 4u; w++)
                w32[w] = ext_word(ext_expected[k].seed, n, w);
        }
        CHECK(asi_direct_external_map(&b, ext_expected[k].pages, EXT_PAGES,
                  FB_W, FB_H, FB_STRIDE, APPLE_DISPLAY_FMT_BGRA8888, &t[k],
                  &dva) == 0);
        ext_expected[k].dva = dva;
    }
    for (unsigned k = 0; k < 2u; k++) {
        CHECK(external_submit(&b, t[k], owner.saved_nits, &id) == 0 && id != 0);
        serve(20000);
        CHECK(asi_direct_external_event(&b, &e) && b.current == t[k]);
    }
    CHECK(asi_direct_external_retired(&b, t[0], &retired) == 0 && retired);
    CHECK(asi_direct_external_panel_power(&b, &owner, &gate, 0) == 0);
    sim_s2r_suspend();

    /* Off: no register, no word; the surface on screen stays. */
    calls = sim.range_calls;
    words = sim.word_count;
    slot = (uint32_t)((ext_expected[0].dva - session.board->arena_base) >> 25);
    CHECK(asi_direct_external_unmap(&b, t[1]) != 0 && b.current == t[1]);
    CHECK(asi_direct_external_unmap(&b, t[0]) == 0);
    CHECK(session.dark_slots == UINT32_C(1) << slot &&
          session.dark_unmaps != 0 && session.dark_flushes == 0);
    CHECK(sim.range_calls == calls && sim.word_count == words);
    CHECK(asi_direct_external_retired(&b, t[0], &retired) != 0); /* gone */
    /* The slot can't be used again before the flush. */
    CHECK(asi_direct_external_map(&b, ext_expected[0].pages, EXT_PAGES,
              FB_W, FB_H, FB_STRIDE, APPLE_DISPLAY_FMT_BGRA8888, &extra,
              &dva) != 0);
    for (uint32_t n = 0; n < EXT_PAGES; n++)
        unmap_page(ext_expected[0].pages[n]);

    /* A flush that fails stops the resume before the firmware, and is owed. */
    session.ops.s2r_power_up = op_dark_up;
    range = session.ops.invalidate_range;
    session.ops.invalidate_range = op_dark_flush_fails;
    CHECK(asi_direct_session_s2r_resume(&session) ==
          ASI_DIRECT_SESSION_ERR_DART);
    CHECK(dark_flush_fail == 1 && sim.word_count == dark_up_words &&
          session.s2r_state == ASI_DIRECT_S2R_FAULTED &&
          session.dark_slots == UINT32_C(1) << slot && !session.dart_stopped);
    session.ops.invalidate_range = range;

    /* The next resume runs it. The simulated firmware has no warm start, so
     * the resume itself ends there. */
    (void)asi_direct_session_s2r_resume(&session);
    CHECK(sim.range_calls == dark_up_range_calls + 1u &&
          session.dark_slots == 0 && session.dark_flushes == 1u);

    /* A cold restart flushes every window itself. */
    session.dark_slots = UINT32_C(1) << slot;
    sim_cold_boot(1);
    sim_roots(roots);
    CHECK(asi_direct_session_restart_cold(&session, roots) ==
          ASI_DIRECT_SESSION_OK);
    CHECK(session.dark_slots == 0 && session.dark_flushes == 1u);
    CHECK(sim.violations == 0 && !session.dart_stopped);

    for (unsigned k = 0; k < 2u; k++) {
        for (uint32_t n = 0; k != 0 && n < EXT_PAGES; n++)
            unmap_page(ext_expected[k].pages[n]);
        free(ext_expected[k].bytes);
    }
    memset(ext_expected, 0, sizeof(ext_expected));
    printf("surface freed while the display domains are off: passed\n");
}

struct t8020_mmio_mock {
    uint32_t stream_select;
    uint32_t stream_command;
    uint32_t busy_after_write;
    unsigned barriers;
    unsigned select_writes;
    unsigned cmd_writes;
};

static int t8020_mock_read32(void *ctx, uint32_t offset, uint32_t *val)
{
    struct t8020_mmio_mock *m = ctx;
    if (offset == NTASI_DART_T8020_HANDOFF_STREAM_COMMAND_OFFSET) {
        if (m->cmd_writes > 0u && m->busy_after_write > 0u) {
            m->busy_after_write--;
            *val = NTASI_DART_T8020_HANDOFF_TLB_BUSY;
        } else {
            *val = m->stream_command;
        }
        return 0;
    }
    return -1;
}

static int t8020_mock_write32(void *ctx, uint32_t offset, uint32_t val)
{
    struct t8020_mmio_mock *m = ctx;
    if (offset == NTASI_DART_T8020_HANDOFF_STREAM_SELECT_OFFSET) {
        m->stream_select = val;
        m->select_writes++;
        return 0;
    }
    if (offset == NTASI_DART_T8020_HANDOFF_STREAM_COMMAND_OFFSET) {
        m->stream_command = val;
        m->cmd_writes++;
        return 0;
    }
    return -1;
}

static int t8020_mock_barrier(void *ctx)
{
    struct t8020_mmio_mock *m = ctx;
    m->barriers++;
    return 0;
}

struct j313_dart_mock {
    uint64_t tables[4][2048];
    uint64_t table_pa[4];
    unsigned table_next;
    unsigned barriers;
    unsigned inv_stream_calls[ASI_DIRECT_STREAM_COUNT];
    uint32_t inv_last_sid[ASI_DIRECT_STREAM_COUNT];
    unsigned legacy_inv_calls;
};

static int j313_alloc_table(void *opaque, uint64_t **cpu, uint64_t *pa)
{
    struct j313_dart_mock *m = opaque;
    if (m->table_next >= 4u)
        return -1;
    memset(m->tables[m->table_next], 0, sizeof(m->tables[0]));
    *cpu = m->tables[m->table_next];
    *pa = m->table_pa[m->table_next];
    m->table_next++;
    return 0;
}

static void j313_rel_table(void *opaque, uint64_t *cpu, uint64_t pa)
{
    (void)opaque;
    (void)cpu;
    (void)pa;
}

static void j313_barrier(void *opaque)
{
    struct j313_dart_mock *m = opaque;
    m->barriers++;
}

static int j313_inv_handoff(void *opaque)
{
    struct j313_dart_mock *m = opaque;
    m->legacy_inv_calls++;
    return 0;
}

static uint32_t j313_dummy_r32(void *opaque, uint32_t off)
{
    (void)opaque;
    (void)off;
    return 0u;
}
static uint64_t j313_dummy_r64(void *opaque, uint32_t off)
{
    (void)opaque;
    (void)off;
    return 0u;
}
static void j313_dummy_w64(void *opaque, uint32_t off, uint64_t v)
{
    (void)opaque;
    (void)off;
    (void)v;
}
static int j313_dummy_alloc_pages(void *opaque, size_t sz,
                                  struct asi_direct_pages *p)
{
    (void)opaque;
    (void)sz;
    (void)p;
    return -1;
}
static void j313_dummy_rel_pages(void *opaque, struct asi_direct_pages *p)
{
    (void)opaque;
    (void)p;
}
static int j313_dummy_inv(void *opaque, uint32_t sid)
{
    struct j313_dart_mock *m = opaque;
    (void)sid;
    m->legacy_inv_calls++;
    return 0;
}
static int j313_inv_stream(void *opaque, uint32_t stream, uint32_t sid)
{
    struct j313_dart_mock *m = opaque;
    if (stream >= ASI_DIRECT_STREAM_COUNT)
        return -1;
    m->inv_stream_calls[stream]++;
    m->inv_last_sid[stream] = sid;
    return 0;
}
static int j313_dummy_dart_errors(void *opaque,
                                  struct asi_direct_dart_snapshot *snap)
{
    (void)opaque;
    (void)snap;
    return 0;
}
static int j313_dummy_pump(void *opaque)
{
    (void)opaque;
    return 0;
}
static uint64_t j313_dummy_now(void *opaque)
{
    (void)opaque;
    return 1000u;
}
static int j313_dummy_prop_alloc(void *opaque, size_t sz, void **buf)
{
    (void)opaque;
    (void)sz;
    (void)buf;
    return -1;
}
static void j313_dummy_prop_free(void *opaque, void *buf)
{
    (void)opaque;
    (void)buf;
}

static void run_j313_t8020_contract(void)
{
    /* 1. T8020 MMIO invalidation sequence and error gates. */
    {
        struct t8020_mmio_mock m;
        struct ntasi_dart_t8110_handoff_mmio_io io = {
            &m, t8020_mock_read32, t8020_mock_write32, t8020_mock_barrier};
        uint32_t reads = 0u;

        memset(&m, 0, sizeof(m));
        CHECK(ntasi_dart_t8020_handoff_invalidate(&io, 4u, 16u, &reads) ==
              NTASI_DART_T8110_HANDOFF_MMIO_OK);
        CHECK(m.barriers == 1u && m.select_writes == 1u &&
              m.stream_select == (1u << 4u) && m.cmd_writes == 1u &&
              m.stream_command == NTASI_DART_T8020_HANDOFF_TLB_INVALIDATE &&
              reads == 1u);

        /* Reject SID > 15 (T8103 max_sid_count == 16). */
        CHECK(ntasi_dart_t8020_handoff_invalidate(&io, 16u, 16u, &reads) ==
              NTASI_DART_T8110_HANDOFF_MMIO_ERR_ARGUMENT);

        /* Pre-busy rejected without writing. */
        memset(&m, 0, sizeof(m));
        m.stream_command = NTASI_DART_T8020_HANDOFF_TLB_BUSY;
        CHECK(ntasi_dart_t8020_handoff_invalidate(&io, 0u, 16u, &reads) ==
              NTASI_DART_T8110_HANDOFF_MMIO_ERR_BUSY);
        CHECK(m.select_writes == 0u && m.cmd_writes == 0u);

        /* Stuck busy after issue returns ERR_TIMEOUT with exact poll count. */
        memset(&m, 0, sizeof(m));
        m.busy_after_write = 100u;
        CHECK(ntasi_dart_t8020_handoff_invalidate(&io, 0u, 8u, &reads) ==
              NTASI_DART_T8110_HANDOFF_MMIO_ERR_TIMEOUT);
        CHECK(reads == 8u && m.select_writes == 1u && m.cmd_writes == 1u);
        CHECK(ntasi_dart_t8020_handoff_invalidate(&io, 0u, 0u, &reads) ==
              NTASI_DART_T8110_HANDOFF_MMIO_ERR_ARGUMENT);
    }

    /* 2. T8020 handoff page-table encoding (L1 & L2) at 0xc0000000..0xd0000000. */
    {
        static uint64_t root[2048];
        uint64_t *const roots[NTASI_DART_HANDOFF_ROOT_COUNT] = {root};
        struct ntasi_dart_handoff_runtime rt;
        static struct j313_dart_mock mock;
        const struct ntasi_dart_handoff_ops hops = {
            j313_alloc_table, j313_rel_table, j313_barrier, j313_inv_handoff};
        const uint64_t pages[2] = {UINT64_C(0x880000000),
                                   UINT64_C(0x880004000)};
        uint64_t iova = 0u;

        memset(root, 0, sizeof(root));
        memset(&mock, 0, sizeof(mock));
        mock.table_pa[0] = UINT64_C(0x801234000);
        /* 40-bit DVA must be rejected on T8020 (32-bit IAS). */
        CHECK(ntasi_dart_handoff_init_with_params(
                  &rt, roots, ASI_J813_ARENA_BASE, ASI_J813_ARENA_LENGTH, &hops,
                  &mock, &ntasi_dart_params_t8020) ==
              NTASI_DART_HANDOFF_ERR_RANGE);
        CHECK(ntasi_dart_handoff_init_with_params(
                  &rt, roots, ASI_J313_ARENA_BASE, ASI_J313_ARENA_LENGTH, &hops,
                  &mock, &ntasi_dart_params_t8020) == NTASI_DART_HANDOFF_OK);
        CHECK(ntasi_dart_handoff_map_pages(&rt, pages, 2u, &iova) ==
              NTASI_DART_HANDOFF_OK);
        CHECK(iova == ASI_J313_ARENA_BASE);
        /* T8020 L1 entry at slot 96: PA in bits 39:14 | VALID (bit 0). */
        CHECK(root[96] == (UINT64_C(0x801234000) | NTASI_DART_PTE_VALID));
        /* T8020 L2 leaf PTEs: PA in bits 39:14 | SP_END=0xfff | DISABLE_SP | VALID. */
        CHECK(mock.tables[0][0] == UINT64_C(0x000fff0880000003));
        CHECK(mock.tables[0][1] == UINT64_C(0x000fff0880004003));
        CHECK(ntasi_dart_handoff_unmap(&rt, iova, 2u * PAGE) ==
              NTASI_DART_HANDOFF_OK);
        CHECK(ntasi_dart_handoff_detach(&rt) == NTASI_DART_HANDOFF_OK);
        CHECK(root[96] == 0u);
    }

    /* 3. Probe gate & crashlog lookup with sid_dcp == sid_scanout == 0. */
    {
        static struct asi_direct_probe_result p;
        uint64_t roots[ASI_DIRECT_STREAM_COUNT];
        struct asi_direct_crashlog_where where;

        asi_direct_probe_init_ex(&asi_dcp_board_j313, &p);
        p.armed = true;
        p.registers_read = true;
        p.status = ASI_DIRECT_OK;
        p.asc_cpu_control = ASI_J813_ASC_CPU_CONTROL_RUN;
        p.mbox_a2i_control = NTASI_ASC_MBOX_CONTROL_EMPTY;
        p.mbox_i2a_control = NTASI_ASC_MBOX_CONTROL_EMPTY;
        for (unsigned i = 0; i < ASI_DIRECT_PROBE_STREAMS; i++) {
            p.streams[i].attach_status = 0;
            p.streams[i].walked = 1u;
            p.streams[i].walk_status = ASI_DIRECT_OK;
            p.streams[i].os_ram_pages = 0u;
            p.streams[i].pa_width = 36u;
        }
        p.streams[0].root_physical = UINT64_C(0x8ff004000); /* disp0 sid 0 */
        p.streams[1].root_physical = UINT64_C(0x8ff008000); /* disp0 sid 4 */
        p.streams[2].root_physical = UINT64_C(0x8ff00c000); /* dcp sid 0 */
        CHECK(asi_direct_gate_check_probe_ex(&asi_dcp_board_j313, &p, roots) ==
              ASI_DIRECT_GATE_OK);
        CHECK(roots[ASI_DIRECT_STREAM_SCANOUT] == UINT64_C(0x8ff004000));
        CHECK(roots[ASI_DIRECT_STREAM_PIODMA] == UINT64_C(0x8ff008000));
        CHECK(roots[ASI_DIRECT_STREAM_DCP] == UINT64_C(0x8ff00c000));

        /* Crashlog must resolve against stream 2 (DCP sid 0), not stream 0 (scanout sid 0). */
        p.run_count = 2u;
        p.runs[0] = (struct asi_direct_probe_run){
            UINT64_C(0x1000000), UINT64_C(0x811100000), 0x20000u, 0u, 0u};
        p.runs[1] = (struct asi_direct_probe_run){
            UINT64_C(0x1000000), UINT64_C(0x822200000), 0x20000u, 2u, 0u};
        CHECK(asi_direct_crashlog_locate_ex(&asi_dcp_board_j313, &p,
                                            UINT64_C(0x1000000), 0x10000u,
                                            &where) == ASI_DIRECT_OK);
        CHECK(where.physical == UINT64_C(0x822200000));

        /* Wrong dart_role on DCP stream must be rejected even though sid == 0. */
        p.streams[2].dart_role = ASI_DIRECT_DISP0_DART;
        CHECK(asi_direct_gate_check_probe_ex(&asi_dcp_board_j313, &p, roots) ==
              ASI_DIRECT_GATE_ERR_PROBE);
    }

    /* 4. Session stream-aware invalidation & T8020 scanout 36-bit PA gate. */
    {
        static uint64_t r_dcp[2048], r_pio[2048], r_scan[2048];
        static struct asi_direct_session s;
        static struct j313_dart_mock mock;
        static struct asi_direct_external ext;
        struct asi_direct_session_ops ops;
        struct asi_direct_session_config cfg;
        uint64_t iova = 0u;
        const uint64_t good_page = UINT64_C(0x881000000);
        const uint64_t bad_page = UINT64_C(0x1080000000); /* > 36 bits */
        uint64_t token = 0u, dva = 0u;

        memset(r_dcp, 0, sizeof(r_dcp));
        memset(r_pio, 0, sizeof(r_pio));
        memset(r_scan, 0, sizeof(r_scan));
        memset(&mock, 0, sizeof(mock));
        mock.table_pa[0] = UINT64_C(0x802000000);
        mock.table_pa[1] = UINT64_C(0x802004000);
        mock.table_pa[2] = UINT64_C(0x802008000);

        memset(&ops, 0, sizeof(ops));
        ops.cpu_read32 = j313_dummy_r32;
        ops.mailbox_read32 = j313_dummy_r32;
        ops.mailbox_read64 = j313_dummy_r64;
        ops.mailbox_write64 = j313_dummy_w64;
        ops.dma_read_barrier = j313_barrier;
        ops.dma_write_barrier = j313_barrier;
        ops.allocate_pages = j313_dummy_alloc_pages;
        ops.release_pages = j313_dummy_rel_pages;
        ops.allocate_table = j313_alloc_table;
        ops.release_table = j313_rel_table;
        ops.publish_barrier = j313_barrier;
        ops.invalidate = j313_dummy_inv;
        ops.invalidate_stream = j313_inv_stream;
        ops.dart_errors = j313_dummy_dart_errors;
        ops.pump = j313_dummy_pump;
        ops.now_us = j313_dummy_now;
        ops.wall_clock_ms = j313_dummy_now;
        ops.prop_alloc = j313_dummy_prop_alloc;
        ops.prop_free = j313_dummy_prop_free;

        memset(&cfg, 0, sizeof(cfg));
        cfg.board = &asi_dcp_board_j313;
        cfg.roots[ASI_DIRECT_STREAM_DCP] = r_dcp;
        cfg.roots[ASI_DIRECT_STREAM_PIODMA] = r_pio;
        cfg.roots[ASI_DIRECT_STREAM_SCANOUT] = r_scan;
        cfg.clock_hz = ASI_J313_CLOCK0_HZ;
        cfg.poll_limit = 16u;

        CHECK(asi_direct_session_init(&s, &ops, &mock, &cfg) ==
              ASI_DIRECT_SESSION_OK);
        CHECK(s.streams[ASI_DIRECT_STREAM_DCP].stream == ASI_DIRECT_STREAM_DCP &&
              s.streams[ASI_DIRECT_STREAM_DCP].sid == 0u);
        CHECK(s.streams[ASI_DIRECT_STREAM_SCANOUT].stream ==
                  ASI_DIRECT_STREAM_SCANOUT &&
              s.streams[ASI_DIRECT_STREAM_SCANOUT].sid == 0u);

        /* Initialize DART handoff runtimes as start() does (via start helper). */
        for (uint32_t i = 0; i < ASI_DIRECT_STREAM_COUNT; i++) {
            uint64_t *const roots_i[1] = {cfg.roots[i]};
            CHECK(ntasi_dart_handoff_init_with_params(
                      &s.dart[i], roots_i, s.board->arena_base,
                      s.board->arena_length, s.dart[i].initialized
                                                 ? &s.dart[i].ops
                                                 : NULL,
                      &s.streams[i], &ntasi_dart_params_t8020) ==
                  NTASI_DART_HANDOFF_ERR_ARGUMENT);
        }
        /* Start up to arena+DART by calling start() — RTKit will time out on
         * empty mailbox AFTER initializing all 3 DART handoff runtimes! */
        (void)asi_direct_session_start(&s);
        CHECK(s.step >= ASI_DIRECT_STEP_RTKIT);
        CHECK(s.dart[ASI_DIRECT_STREAM_DCP].initialized == 1u &&
              s.dart[ASI_DIRECT_STREAM_SCANOUT].initialized == 1u);

        /* Mapping on DCP stream (sid 0) MUST route to DCP invalidate, NEVER scanout! */
        CHECK(ntasi_dart_handoff_map_pages(&s.dart[ASI_DIRECT_STREAM_DCP],
                                           &good_page, 1u, &iova) ==
              NTASI_DART_HANDOFF_OK);
        CHECK(iova == ASI_J313_ARENA_BASE);
        CHECK(s.range_refused == 0u && s.whole_sid0 == 0u);
        CHECK(mock.inv_stream_calls[ASI_DIRECT_STREAM_DCP] == 1u &&
              mock.inv_last_sid[ASI_DIRECT_STREAM_DCP] == 0u);
        CHECK(mock.inv_stream_calls[ASI_DIRECT_STREAM_SCANOUT] == 0u &&
              mock.legacy_inv_calls == 0u);
        CHECK(r_dcp[96] == (UINT64_C(0x802000000) | NTASI_DART_PTE_VALID));
        CHECK(mock.tables[0][0] == (good_page | (UINT64_C(0xfff) << 40) |
                                    NTASI_DART_PTE_DISABLE_SP |
                                    NTASI_DART_PTE_VALID));

        /* Mapping on SCANOUT stream (sid 0) MUST route to SCANOUT whole-SID invalidate! */
        s.started = 1;
        CHECK(asi_direct_session_map_scanout(&s, good_page, PAGE, &iova) ==
              ASI_DIRECT_SESSION_OK);
        CHECK(iova == ASI_J313_ARENA_BASE);
        CHECK(s.whole_sid0 == 1u && s.range_invalidates == 0u);
        CHECK(mock.inv_stream_calls[ASI_DIRECT_STREAM_SCANOUT] == 1u &&
              mock.inv_last_sid[ASI_DIRECT_STREAM_SCANOUT] == 0u);
        CHECK(r_scan[96] == (UINT64_C(0x802004000) | NTASI_DART_PTE_VALID));

        /* External scanout map on J313 must reject >36-bit PA and map 36-bit PA
         * with T8020 PTEs via stream-aware whole-SID invalidation! */
        memset(&ext, 0, sizeof(ext));
        ext.session = &s;
        ext.active = 1u;
        ext.next_token = 1u;
        ext.inherited.width = 64u;
        ext.inherited.height = 64u;
        ext.inherited.stride = 256u;
        CHECK(asi_direct_external_map(&ext, &bad_page, 1u, 64u, 64u, 256u,
                                      APPLE_DISPLAY_FMT_BGRA8888, &token,
                                      &dva) == ASI_DIRECT_SESSION_ERR_ARGUMENT);
        ext.active = 1u;
        CHECK(asi_direct_external_map(&ext, &good_page, 1u, 64u, 64u, 256u,
                                      APPLE_DISPLAY_FMT_BGRA8888, &token,
                                      &dva) == ASI_DIRECT_SESSION_OK);
        CHECK(token == 1u && dva == ASI_J313_ARENA_BASE + UINT64_C(0x2000000));
        CHECK(r_scan[97] == (UINT64_C(0x802008000) | NTASI_DART_PTE_VALID));
        CHECK(mock.tables[2][0] == (good_page | (UINT64_C(0xfff) << 40) |
                                    NTASI_DART_PTE_DISABLE_SP |
                                    NTASI_DART_PTE_VALID));
        CHECK(mock.inv_stream_calls[ASI_DIRECT_STREAM_SCANOUT] == 2u);
    }
}

static void run_scaled_external_scanout(void)
{
    static uint64_t r_dcp[2048], r_pio[2048], r_scan[2048];
    static struct asi_direct_session s;
    static struct j313_dart_mock mock;
    static struct asi_direct_external ext;
    struct asi_direct_session_ops ops;
    struct asi_direct_session_config cfg;
    uint64_t pages[16];
    uint64_t token = 0u, dva = 0u;
    struct asi_disp_rect dst;
    uint32_t i;

    memset(r_dcp, 0, sizeof(r_dcp));
    memset(r_pio, 0, sizeof(r_pio));
    memset(r_scan, 0, sizeof(r_scan));
    memset(&mock, 0, sizeof(mock));
    mock.table_pa[0] = UINT64_C(0x802000000);
    mock.table_pa[1] = UINT64_C(0x802004000);
    mock.table_pa[2] = UINT64_C(0x802008000);

    memset(&ops, 0, sizeof(ops));
    ops.cpu_read32 = j313_dummy_r32;
    ops.mailbox_read32 = j313_dummy_r32;
    ops.mailbox_read64 = j313_dummy_r64;
    ops.mailbox_write64 = j313_dummy_w64;
    ops.dma_read_barrier = j313_barrier;
    ops.dma_write_barrier = j313_barrier;
    ops.allocate_pages = j313_dummy_alloc_pages;
    ops.release_pages = j313_dummy_rel_pages;
    ops.allocate_table = j313_alloc_table;
    ops.release_table = j313_rel_table;
    ops.publish_barrier = j313_barrier;
    ops.invalidate = j313_dummy_inv;
    ops.invalidate_stream = j313_inv_stream;
    ops.dart_errors = j313_dummy_dart_errors;
    ops.pump = j313_dummy_pump;
    ops.now_us = j313_dummy_now;
    ops.wall_clock_ms = j313_dummy_now;
    ops.prop_alloc = j313_dummy_prop_alloc;
    ops.prop_free = j313_dummy_prop_free;

    memset(&cfg, 0, sizeof(cfg));
    cfg.board = &asi_dcp_board_j313;
    cfg.roots[ASI_DIRECT_STREAM_DCP] = r_dcp;
    cfg.roots[ASI_DIRECT_STREAM_PIODMA] = r_pio;
    cfg.roots[ASI_DIRECT_STREAM_SCANOUT] = r_scan;
    cfg.clock_hz = ASI_J313_CLOCK0_HZ;
    cfg.poll_limit = 16u;

    CHECK(asi_direct_session_init(&s, &ops, &mock, &cfg) == ASI_DIRECT_SESSION_OK);
    (void)asi_direct_session_start(&s);
    s.started = 1;

    /* Test scaling rect calculation in session layer directly. */
    asi_direct_session_set_scaling(&s, ASI_DISP_SCALING_ASPECT_RATIO_CENTERED_MAX);
    CHECK(s.scaling_mode == ASI_DISP_SCALING_ASPECT_RATIO_CENTERED_MAX);
    CHECK(asi_disp_compute_scaled_dst_rect(
              1920u, 1080u, 2560u, 1600u,
              (enum asi_disp_scaling)s.scaling_mode, &dst) == ASI_DISP_OK);
    CHECK(dst.x == 0u && dst.y == 80u && dst.width == 2560u && dst.height == 1440u);

    /* External scanout accepts scaled map and in-place reconfigure while retired,
     * and rejects >4x upscale or busy reconfigure. */
    for (i = 0u; i < 16u; i++)
        pages[i] = UINT64_C(0x881000000) + (uint64_t)i * 16384u;
    memset(&ext, 0, sizeof(ext));
    ext.session = &s;
    ext.active = 1u;
    ext.next_token = 1u;
    ext.inherited.width = 256u;
    ext.inherited.height = 192u;
    ext.inherited.stride = 256u * 4u;
    /* Map full native size first (12 pages = 196608 B = 256*192*4). */
    CHECK(asi_direct_external_map(&ext, pages, 12u, 256u, 192u, 256u * 4u,
                                  APPLE_DISPLAY_FMT_BGRA8888, &token, &dva) == 0);
    CHECK(token == 1u);
    /* Reconfigure retired surface down to 128x96 (stride 512), then back to 256x192. */
    CHECK(asi_direct_external_reconfigure(&ext, token, 128u, 96u, 512u) == 0);
    CHECK(ext.surfaces[0].fb.width == 128u &&
          ext.surfaces[0].fb.height == 96u &&
          ext.surfaces[0].fb.stride == 512u);
    /* Reject >4x upscale (48x48 on 256x192 => 256 > 48*4). */
    CHECK(asi_direct_external_reconfigure(&ext, token, 48u, 48u, 192u) ==
          ASI_DIRECT_SESSION_ERR_ARGUMENT);
    /* Reject unretired surface reconfigure. */
    ext.surfaces[0].retired = 0u;
    CHECK(asi_direct_external_reconfigure(&ext, token, 256u, 192u, 1024u) ==
          ASI_DIRECT_SESSION_ERR_BUSY);
    ext.surfaces[0].retired = 1u;
    CHECK(asi_direct_external_reconfigure(&ext, token, 256u, 192u, 1024u) == 0);
}

int main(int argc, char **argv)
{
    const char *dir = argc > 1 ? argv[1] : getenv("J813_SESSION_REPLAY_DIR");
    static const struct scenario linux_0x40 = {0x40, 1, 1, 1, -1, 0, 0, 0, 0};
    static const struct scenario stride_0x80 = {0x80, 0, 1, 1, -1, 0, 0, 0, 0};

    run_full(dir, "j813-session-stride40-initack", &linux_0x40);
    run_full(dir, "j813-session-stride80-no-initack", &stride_0x80);
    run_level_b(dir);
    run_level_d(dir);
    run_level_d_rejected();
    run_level_d_bad_scanout();
    run_owner(dir);
    run_owner_failures();
    run_owner_surface(dir);
    run_owner_surface_edges();
    run_owner_flips(dir);
    run_owner_flip_degrade();
    run_owner_crash(dir);
    run_crashlog(dir);
    run_crashlog_capture(dir);
    run_crashlog_tail(dir);
    run_dart_stops(dir);
    run_switch_trace();
    run_owner_late_reply();
    run_busy_arena(ASI_DIRECT_STREAM_DCP);
    run_busy_arena(ASI_DIRECT_STREAM_PIODMA);
    run_busy_arena(ASI_DIRECT_STREAM_SCANOUT);
    run_no_init_complete();
    run_no_afk_start_ack(dir);
    run_probe_gate();
    for (unsigned fault = 0; fault < 9u; fault++)
        run_external_scanout(dir, fault);
    run_external_brightness_and_sleep();
    run_resume_power();
    run_cold_restart(dir);
    run_cold_restart_refused();
    run_cold_restart_fails();
    run_cold_restart_external();
    run_release_dark();
    run_unmap_dark();
    run_cold_restart_leftovers();
    run_j313_t8020_contract();
    run_scaled_external_scanout();
    sim_free();
    puts("J813 DCP session: simulated-DCP replay (RTKit WAKE, AFK rings at "
         "0x40/0x80, remote allocator, SET_SHMEM, A401..A412, DART buffers) "
         "passed");
    return 0;
}
