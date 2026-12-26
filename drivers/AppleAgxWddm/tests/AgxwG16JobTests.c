/* SPDX-License-Identifier: MIT */
/*
 * The J715 (G16G) job backend end to end on the host: core/agxw_g16_job.c through the real agx3
 * dispatcher, the real agx16 session (g16/, on a fake platform whose firmware retires by script),
 * the real kernel UAT mapper and the KMD's census verifier (agxw_g17_vm_objects_check with the
 * driver-range rule). Open and census, command checks, submit/busy/service/retire with the tag,
 * the proofs and timestamps, hand-off to a second VM (a new binding generation) and back, the
 * attachment lists, a TTBAT mismatch, a timeout that faults the boot and stops the ASC.
 * G6's cases are listed where they run: above g6_tests (render coverage) and g6_timestamp_tests.
 *
 * G2 (FAILURE-MODES-g16g-25g83.md; the case names are the document's):
 *   - flush (C3): J715 never skips the direct WriteBack flush; other profiles keep upstream's rule;
 *   - context (F8): a queue's USC base is 2^40 only;
 *   - G5, offscreen v6: only J715's render-only start offers submit private v6
 *     (agxw_profile_offscreen_v6), keeps v1/v3/v5; every other profile answers every v6 record as
 *     before (checked against the pre-G5 rule);
 *   - G5b (research/g5b-v6-diagnosis.md): J715 takes v6 records with writes, by the generic v6
 *     rule (G5 refused every one: session 190's 12 refused fences), session 190's records in
 *     Mesa's shape included, and still refuses every malformed one; the driver-key switch
 *     AgxwJ715OffscreenV6 at 0 makes no offer and keeps the pre-G5 identity (v5), any other value
 *     is the default; on the live job, session 190's refused submits are admitted, posted and
 *     retired with their own fences;
 *   - settle (P3, P4, P6, I3): needs_settle once the last stage's stamp lands, not for a pipe's
 *     first job; the KMD's spin (25 service calls 2 us apart) retires a compute and a render at
 *     AGXW_G16_JOB_SETTLE_US and not at 100 us; a sign that drops, or a counter that steps back,
 *     restarts the settle;
 *   - refusals (F1-F5, G1-G4, G7, G9, G10): every render refusal fills the refusal record in the
 *     render translator's terms (and the REFUSAL line names the payload field), attachments are
 *     all or nothing, no refusal leaves anything armed or faults the job or the boot, a valid
 *     command still runs after them, a refused open publishes nothing;
 *   - losses (R5, R6, R7): a pipe that is not idle at the post (-62, -84) is a loss, not a
 *     refusal; every path that ends the session (a boot fault, the GPU-off, a failed run after
 *     RUN, a retained stop) publishes S1 through the backend's lost hook before the ASC stops.
 *
 * G4, same-boot recovery (R1 with recovery; the fake firmware below runs the 25G83 handshake):
 *   - a compute that halts: service reports FIRMWARE with the job in flight and nothing faulted;
 *     agxw_g17_job_recover answers 1 -> 2 -> 3 -> 0 in place (the generation unchanged), records
 *     the halt (AgxwG17Recovery, one AgxwG17RecoveryLog event with the fault bank's status and
 *     address, AgxwG15RecoverDiag), bumps the binding generation, loses nothing (no S1, no ASC
 *     stop), and the next compute runs and retires in the same boot;
 *   - the faulting bank selected already with a status that clears on read: the event keeps the
 *     read agx16 took before its scan;
 *   - a render that halts before its TA stage ends: its TPC storage cleared before the answer (zero
 *     when the host writes its 2, before the resync's scrub), the next render installs the unit
 *     again behind an InitBM and retires;
 *   - further halts while draining are answered (the job layer's drain); a halt with nothing in
 *     flight is reported by the boot poll and answered by the boot hook; a phantom (phase 0 for
 *     50 ms) answers nothing;
 *   - losses, each on a boot of its own: no phase 1 within 1 s, the generation changed, queues that
 *     never drain (at the 500 ms window), further halts without end (at the 1.5 s total, agx16's
 *     last answer cut to what was left), a halt every 300 ms with queues that never drain (at the
 *     1.5 s total, no window running out): recover fails, the KMD's fail-stop publishes S1 before the
 *     ASC stop; with the session's recovery off a halt is the loss it always was.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "agxw_agx3_job.h"
#include "agxw_agx3_boot.h"
#include "agxw_agx3_refusal.h"
#include "agxw_g15_boot.h"
#include "agxw_g16_boot.h"
#include "agxw_g16_job.h"
#include "agxw_agx3_params.h"
#include "agxw_clock.h"
#include "agxw_contract.h"
#include "agxw_kernel_uat.h"
#include "agxw_profile.h"
#include "agx16_session.h"
#include "agx16_render.h"

static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } else { printf("ok   "); printf(__VA_ARGS__); printf("\n"); } } while (0)

/* ---- fake RAM: host memory behind fake 16 KiB-aligned PAs ---- */
#define RAM_PA UINT64_C(0x800000000)
#define RAM_BYTES (UINT64_C(512) << 20)
static uint8_t *ram;
static uint64_t ram_used;
static uint64_t now_us_v = 1000;

static uint8_t *pa_cpu(uint64_t pa) { return (pa >= RAM_PA && pa < RAM_PA + RAM_BYTES) ? ram + (pa - RAM_PA) : NULL; }

static int fail_chunk; /* G6: the next 4 MiB request (agx16's render chunk) finds no RAM */
static int p_alloc(void *c, uint64_t bytes, uint64_t *pa, uint8_t **cpu)
{
    (void)c;
    uint64_t b = (bytes + 0x3fff) & ~UINT64_C(0x3fff);
    if (b == AGX16_GROW_CHUNK && fail_chunk) {
        fail_chunk = 0;
        return -1;
    }
    if (ram_used + b > RAM_BYTES)
        return -1;
    *pa = RAM_PA + ram_used;
    *cpu = ram + ram_used;
    memset(*cpu, 0, b);
    ram_used += b;
    return 0;
}
static uint8_t *p_ram(void *c, uint64_t pa, uint64_t bytes) { (void)c; (void)bytes; return pa_cpu(pa); }
static uint32_t p_rd32(void *c, uint64_t pa) { (void)c; return (pa & 0xffff) == 0x8114 ? (1u << 17) : 0u; } /* I2A empty, A2I not full */
static void p_wr32(void *c, uint64_t pa, uint32_t v) { (void)c; (void)pa; (void)v; }
/* the GPU MMU's fault banks (SGX +0xd800 selector, +0xd8c0 status, +0xd8c8 address): bank 3 holds
 * the 2026-12-03 fault (status 0x81690a2311, VA 0x10000000480) once the fake firmware halts */
#define FAKE_SGX UINT64_C(0x300000000)
static uint64_t bank_sel = 5, bank_status[8], bank_addr[8];
static unsigned bank_sel_writes;
static int bank_clear_on_read; /* a status register that clears when read (the address stays) */
static uint64_t p_rd64(void *c, uint64_t pa)
{
    (void)c;
    if (pa == FAKE_SGX + 0xd800u) return bank_sel;
    if (pa == FAKE_SGX + 0xd8c0u) {
        if (bank_sel >= 8u) return 0u;
        const uint64_t v = bank_status[bank_sel];
        if (bank_clear_on_read) bank_status[bank_sel] = 0u;
        return v;
    }
    if (pa == FAKE_SGX + 0xd8c8u) return bank_sel < 8u ? bank_addr[bank_sel] : 0u;
    return 0;
}
static uint64_t doorbells;
static void p_wr64(void *c, uint64_t pa, uint64_t v)
{
    (void)c;
    if (pa == FAKE_SGX + 0xd800u) { bank_sel = v; bank_sel_writes++; return; }
    if ((pa & 0xffff) == 0x8808) doorbells++;
}
static void p_nop(void *c, void *p, uint64_t n) { (void)c; (void)p; (void)n; }
static struct agx16_session sess;

/* ---- the fake firmware's recovery handshake (25G83: FirmwareData phase +0x4fb0, generation +0x4fa0) ----
 * It halts the next job when asked (phase 1, the fault banks and the snapshot filled), waits for the
 * host's 2, then aborts the work (its queue entries consumed, no stamp written) and writes 3 (ack_us
 * after the 2; 0: 2 ms), and goes on at the host's 0, halting again `further` times: at its next step,
 * as the host writes the 0 (rehalt_now: before the host can poll), or rehalt_after us later. It steps
 * whenever the host waits. When the host writes its 2, the first tpc_check TPC bytes are looked at
 * (tpc_at_2: 1 zero, 0 not, -1 no 2 seen). */
static struct {
    int halt, idle_halt, state, never3, gen_change, no_consume, further, rehalt_now, tpc_at_2;
    uint64_t ack_at, generation, ack_us, rehalt_after, resumed_at, tpc_check;
    uint32_t dead_kind, dead_n;
    uint32_t host_wrote[16];
    unsigned n_host;
} fwr;
static void fwr_reset(void) { memset(&fwr, 0, sizeof fwr); fwr.generation = 0x2a; fwr.tpc_at_2 = -1; bank_sel = 5; memset(bank_status, 0, sizeof bank_status); memset(bank_addr, 0, sizeof bank_addr); bank_sel_writes = 0; bank_clear_on_read = 0; }
static uint32_t fd_phase(void) { uint32_t v = 0; if (sess.obj[AGX16_FIRMWARE_DATA].cpu) memcpy(&v, sess.obj[AGX16_FIRMWARE_DATA].cpu + AGX16_FD_PHASE, 4); return v; }
static void fd_put_phase(uint32_t v) { memcpy(sess.obj[AGX16_FIRMWARE_DATA].cpu + AGX16_FD_PHASE, &v, 4); }
static void fwr_halt(void)
{
    uint8_t *fd = sess.obj[AGX16_FIRMWARE_DATA].cpu;
    const uint64_t entry = ((uint64_t)sess.job.target << 32) | 0xf7u;
    memcpy(fd + AGX16_FD_GENERATION, &fwr.generation, 8);
    memset(fd + AGX16_FD_SNAPSHOT, 0, 8u * AGX16_FD_SNAPSHOT_ENTRIES);
    if (sess.job.kind)
        memcpy(fd + AGX16_FD_SNAPSHOT + 8u * 3u, &entry, 8);
    bank_status[3] = UINT64_C(0x81690a2311);
    bank_addr[3] = UINT64_C(0x10000000480) >> 6;
    fd_put_phase(1);
    fwr.state = 1;
}
static void fwr_consume(void)
{
    static const int q[3] = {G_TA_QSTATE, G_FS_QSTATE, G_C_QSTATE};
    static const int ch[3] = {AGX16_CH_TA, AGX16_CH_FS, AGX16_CH_COMPUTE};
    for (int i = 0; i < 3; i++) {
        uint32_t w;
        memcpy(&w, sess.g[q[i]].cpu + AGX16_QSTATE_WRITE, 4);
        memcpy(sess.g[q[i]].cpu + AGX16_QSTATE_READ, &w, 4);
        memcpy(sess.chan_state[ch[i]].cpu + AGX16_STATE_READ, &sess.producer[ch[i]], 4);
        memcpy(sess.chan_state[ch[i]].cpu + AGX16_STATE_COMPLETION, &sess.producer[ch[i]], 4);
    }
}
static void fwr_step(void)
{
    if (sess.obj[AGX16_FIRMWARE_DATA].cpu == NULL)
        return;
    const uint32_t ph = fd_phase();
    switch (fwr.state) {
    case 0:
        if ((fwr.halt && sess.job.kind && !(sess.job.kind == fwr.dead_kind && sess.job.n == fwr.dead_n)) || fwr.idle_halt) {
            fwr.halt = fwr.idle_halt = 0;
            fwr_halt();
        } else if (fwr.further > 0 && fwr.rehalt_after != 0u && now_us_v - fwr.resumed_at >= fwr.rehalt_after) {
            fwr.further--;
            fwr_halt();
        }
        break;
    case 1:
        if (ph == 2) { fwr.state = 2; fwr.ack_at = now_us_v; }
        break;
    case 2:
        if (now_us_v - fwr.ack_at >= (fwr.ack_us != 0u ? fwr.ack_us : 2000u)) {
            fwr.dead_kind = sess.job.kind;
            fwr.dead_n = sess.job.n;
            if (!fwr.no_consume) fwr_consume();
            if (fwr.gen_change) { const uint64_t g = fwr.generation + 1u; memcpy(sess.obj[AGX16_FIRMWARE_DATA].cpu + AGX16_FD_GENERATION, &g, 8); }
            if (!fwr.never3) { fd_put_phase(3); fwr.state = 3; }
        }
        break;
    case 3:
        if (ph == 0) {
            fwr.state = 0;
            fwr.resumed_at = now_us_v;
            if (fwr.further > 0 && fwr.rehalt_after == 0u) { fwr.further--; fwr_halt(); }
        }
        break;
    }
}
/* the first n bytes of the TPC read zero: pass slot 0's object, then its chunks (G6) */
static int tpc_zero(uint64_t n)
{
    const struct agx16_obj *t = &sess.g[G_PS_TPC];
    for (uint64_t i = 0; i < n && i < t->bytes; i++)
        if (t->cpu[i] != 0u)
            return 0;
    n = n > t->bytes ? n - t->bytes : 0u;
    for (uint32_t k = 0; k < sess.room.chunks && n != 0u; k++) {
        const struct agx16_obj *ch = &sess.room.chunk[k];
        if (sess.room.span[k] != AGX16_SPAN_TPC)
            continue;
        for (uint64_t i = 0; i < n && i < ch->bytes; i++)
            if (ch->cpu[i] != 0u)
                return 0;
        n = n > ch->bytes ? n - ch->bytes : 0u;
    }
    return 1;
}

/* the first n bytes of the TPC, its chunks included, set to v (G6) */
static void tpc_fill(uint64_t n, uint8_t v)
{
    const struct agx16_obj *t = &sess.g[G_PS_TPC];
    memset(t->cpu, v, (size_t)(n < t->bytes ? n : t->bytes));
    n = n > t->bytes ? n - t->bytes : 0u;
    for (uint32_t k = 0; k < sess.room.chunks && n != 0u; k++) {
        const struct agx16_obj *ch = &sess.room.chunk[k];
        if (sess.room.span[k] != AGX16_SPAN_TPC)
            continue;
        memset(ch->cpu, v, (size_t)(n < ch->bytes ? n : ch->bytes));
        n = n > ch->bytes ? n - ch->bytes : 0u;
    }
}

/* the host's writes of the phase word, seen as it writes them back */
static void p_clean(void *c, void *p, uint64_t n)
{
    (void)c;
    const uint8_t *w = sess.obj[AGX16_FIRMWARE_DATA].cpu ? sess.obj[AGX16_FIRMWARE_DATA].cpu + AGX16_FD_PHASE : NULL;
    if (!w || w < (const uint8_t *)p || w + 4 > (const uint8_t *)p + n)
        return;
    const uint32_t v = fd_phase();
    if (fwr.n_host < 16u && (fwr.n_host == 0u || fwr.host_wrote[fwr.n_host - 1u] != v))
        fwr.host_wrote[fwr.n_host++] = v;
    if (v == 2u && fwr.tpc_check != 0u)
        fwr.tpc_at_2 = tpc_zero(fwr.tpc_check);
    if (v == 0u && fwr.rehalt_now && fwr.state == 3 && fwr.further > 0) {
        fwr.state = 0;
        fwr.further--;
        fwr_halt();
    }
}
static void p_udelay(void *c, uint32_t us) { (void)c; now_us_v += us; fwr_step(); }
/* the firmware runs for `us` while the host does nothing */
static void fw_run(uint32_t us) { for (uint32_t t = 0; t < us; t += 100u) { now_us_v += 100u; fwr_step(); } }
static uint64_t p_now(void *c) { (void)c; return now_us_v; }
static void p_log(void *c, const char *m) { (void)c; printf("     agx16: %s\n", m); }
static const struct agx16_platform_ops pops = {
    .rd32 = p_rd32, .wr32 = p_wr32, .rd64 = p_rd64, .wr64 = p_wr64, .alloc = p_alloc, .ram = p_ram,
    .clean = p_clean, .invalidate = p_nop, .udelay = p_udelay, .now_us = p_now, .log = p_log,
};

/* ---- fake boot ---- */
static uint8_t handoff_buf[0x4000], ttbat_buf[0x4000];
static int b_run(struct agxw_g17_boot *b) { (void)b; return 0; }
static int b_poll(struct agxw_g17_boot *b) { (void)b; return 0; }
static int stops, losts;
/* the order of the backend's lost hook (L) and ASC stops (S) */
static char events[64];
static size_t n_events;
static void event(char c) { if (n_events + 1 < sizeof(events)) { events[n_events++] = c; events[n_events] = 0; } }
static void events_reset(void) { n_events = 0; events[0] = 0; }
static void b_stop(struct agxw_g17_boot *b) { (void)b; stops++; event('S'); }
static void b_asc(struct agxw_g17_boot *b, uint32_t *x, uint32_t *y, uint32_t *z) { (void)b; *x = *y = *z = 0; }
static struct agx16_session *b_sess(struct agxw_g17_boot *b) { (void)b; return &sess; }
/* what km/AppleAgxWddmJ715Gpu.c J715Lost does */
static void b_lost(struct agxw_g17_boot *b) { (void)b; losts++; event('L'); sess.ready = false; (void)agx16_session_set_pstate(&sess, AGX16_PSTATE_BOOT); }
/* what km/AppleAgxWddmJ715Gpu.c J715Poll and J715RecoverDiag do */
static int b_poll_service(struct agxw_g17_boot *b) { (void)b; return agx16_session_service(&sess) < 0 ? AGXW_G17_BOOT_ERR_PROTOCOL : 0; }
static struct agxw_g15_recover_diag diag;
static struct agxw_g15_recover_diag *b_diag(struct agxw_g17_boot *b) { (void)b; return &diag; }
static const struct agxw_g16_backend backend = {b_run, b_poll_service, b_stop, b_asc, b_sess, b_lost,
                                                agxw_g16_job_backend_handshake, agxw_g16_job_backend_phase,
                                                b_diag};
/* a run that fails after it started the ASC */
static int b_run_fails(struct agxw_g17_boot *b) { b->trace.cpu_started_mask = 1u; return AGXW_G17_BOOT_ERR_PROTOCOL; }
static const struct agxw_g16_backend backend_fails = {b_run_fails, b_poll, b_stop, b_asc, b_sess, b_lost, NULL, NULL, NULL};
static uint32_t o_r32(void *c, uint32_t w, uint32_t o) { (void)c; (void)w; (void)o; return 0; }
static void o_w32(void *c, uint32_t w, uint32_t o, uint32_t v) { (void)c; (void)w; (void)o; (void)v; }
static uint64_t o_r64(void *c, uint32_t w, uint32_t o) { (void)c; (void)w; (void)o; return 0; }
static void o_w64(void *c, uint32_t w, uint32_t o, uint64_t v) { (void)c; (void)w; (void)o; (void)v; }
static void o_us(void *c, uint32_t us) { (void)c; now_us_v += us; fwr_step(); }
static uint64_t ctr_per_us = 24u; /* the fake boot counter's rate (G6 timestamps: 1000, J715's 1 GHz) */
static uint64_t o_ctr(void *c) { (void)c; return now_us_v * ctr_per_us; }
static void o_bar(void *c) { (void)c; }
static int tlbis;
static void o_tlbi(void *c) { (void)c; tlbis++; }
static void o_tlbi_asid(void *c, uint32_t a) { (void)c; (void)a; tlbis++; }
static struct agxw_g17_boot boot;

/* ---- fake VidMm/KMD page tables for the mapper (any RAM page) ---- */
static int32_t m_alloc(void *c, uint32_t level, struct agxw_kernel_uat_page *out)
{
    (void)c; (void)level;
    uint64_t pa; uint8_t *cpu;
    if (p_alloc(NULL, 0x4000, &pa, &cpu)) return -1;
    out->physical_address = pa; out->cpu_cookie = (uint64_t)(uintptr_t)cpu; out->platform_cookie = pa;
    return 0;
}
static void m_free(void *c, const struct agxw_kernel_uat_page *p) { (void)c; (void)p; }
static int32_t m_rd(void *c, const struct agxw_kernel_uat_page *p, uint32_t off, uint64_t *v)
{ (void)c; memcpy(v, (uint8_t *)(uintptr_t)p->cpu_cookie + off, 8); return 0; }
static int32_t m_wr(void *c, const struct agxw_kernel_uat_page *p, uint32_t off, uint64_t v)
{ (void)c; memcpy((uint8_t *)(uintptr_t)p->cpu_cookie + off, &v, 8); return 0; }
static void m_sync(void *c) { (void)c; }
static int32_t m_resolve(void *c, uint64_t pa, struct agxw_kernel_uat_page *out)
{ (void)c; uint8_t *cpu = pa_cpu(pa); if (!cpu) return -1; out->physical_address = pa; out->cpu_cookie = (uint64_t)(uintptr_t)cpu; out->platform_cookie = 0; return 0; }

struct vmx { struct agxw_kernel_uat_mapper m; uint64_t root, empty; };
static void vm_make(struct vmx *v)
{
    static const struct ntasi_agx_uat_params geo = {42, 42};
    static int ctx_token; struct agxw_kernel_uat_ops ops = {&ctx_token, m_alloc, m_free, m_rd, m_wr, m_sync, m_resolve};
    struct agxw_kernel_uat_page r0, r1;
    uint8_t *cpu;
    p_alloc(NULL, 0x4000, &v->root, &cpu); r0.physical_address = v->root; r0.cpu_cookie = (uint64_t)(uintptr_t)cpu; r0.platform_cookie = v->root;
    p_alloc(NULL, 0x4000, &v->empty, &cpu); r1.physical_address = v->empty; r1.cpu_cookie = (uint64_t)(uintptr_t)cpu; r1.platform_cookie = v->empty;
    agxw_kernel_uat_init(&v->m, &ops);
    int rc = agxw_kernel_uat_configure_geometry(&v->m, &r0, &r1, 0x4000, (UINT64_C(1) << 42) - 0x8000, &geo);
    CHECK(rc == 0, "mapper configure %d", rc);
}

/* a client page with the user class (VidMm-like) */
static uint64_t client_page(struct vmx *v, uint64_t va, uint8_t **cpu_out)
{
    struct ntasi_agx_uat_prot prot;
    struct ntasi_agx_uat_path_snapshot j[1];
    uint64_t pa; uint8_t *cpu;
    ntasi_agx_uat_user_protection(true, true, &prot);
    p_alloc(NULL, 0x4000, &pa, &cpu);
    int rc = agxw_kernel_uat_map_pages(&v->m, va, &pa, 1, &prot, j, 1);
    CHECK(rc == 0, "client page map at 0x%llx rc %d", (unsigned long long)va, rc);
    if (cpu_out) *cpu_out = cpu;
    return pa;
}

static void wr32(uint8_t *b, size_t o, uint32_t v) { memcpy(b + o, &v, 4); }

/* simulate the firmware retiring compute job n */
static void fw_retire(uint32_t n)
{
    struct agx16_obj *g = sess.g;
    wr32(g[G_C_USER_STAMP].cpu, 0, agx16_stamp(n));
    wr32(g[G_C_FW_STAMP].cpu, 0, agx16_stamp(n));
    wr32(g[G_C_QSTATE].cpu, AGX16_QSTATE_READ, n % AGX16_QUEUE_CAP);
    wr32(sess.chan_state[AGX16_CH_COMPUTE].cpu, AGX16_STATE_COMPLETION, sess.producer[AGX16_CH_COMPUTE]);
    wr32(sess.chan_state[AGX16_CH_COMPUTE].cpu, AGX16_STATE_READ, sess.producer[AGX16_CH_COMPUTE]);
}

static const struct ntasi_agx_uat_prot kmd_prot = {1, 2, 1, 0, 2, 0, 1}; /* AgxwG17rObjectProt */

static int kmd_census_ok(struct agxw_g17_job *job, struct vmx *v, uint32_t *count_out)
{
    const struct agxw_g17_job_object *list[AGXW_G17_JOB_MAX_USER_OBJECTS];
    static struct agxw_g17_vm_object objs[AGXW_G17_JOB_MAX_USER_OBJECTS];
    static uint64_t pages[256];
    static struct ntasi_agx_uat_path_snapshot jr[256];
    struct agxw_g17_vm_check chk;
    const struct agxw_hardware_profile *prof = agxw_profile_lookup(AGXW_PROFILE_J715);
    uint32_t n = agxw_g17_job_collect_objects(job, list, AGXW_G17_JOB_MAX_USER_OBJECTS);
    if (count_out) *count_out = n;
    if (n == 0) return 0;
    for (uint32_t i = 0; i < n; i++) {
        if (list[i]->bytes / 0x4000 > 256 || !agxw_profile_in_driver_range(prof, list[i]->va, list[i]->bytes)) {
            printf("     census %u va 0x%llx bytes 0x%llx refused by the KMD's collect check\n", i,
                   (unsigned long long)list[i]->va, (unsigned long long)list[i]->bytes);
            return 0;
        }
        objs[i].va = list[i]->va; objs[i].physical = list[i]->memory.physical;
        objs[i].pages = (uint32_t)(list[i]->bytes / 0x4000); objs[i].reserved = 0;
    }
    int rc = agxw_g17_vm_objects_check(&v->m, objs, n, &kmd_prot, pages, jr, 256, 0, &chk);
    if (rc != 0) printf("     vm_objects_check rc %d mismatched %u first_bad 0x%llx\n", rc, chk.mismatched, (unsigned long long)chk.first_bad_va);
    return rc == 0;
}

static void compute_payload(uint8_t *p, uint64_t base, uint64_t end)
{
    memset(p, 0, AGXW_G17_UAPI_COMPUTE_SIZE);
    memcpy(p + 8, &base, 8);
    memcpy(p + 16, &end, 8);
}

/* simulate the firmware retiring the render in flight (agx16's job record names it) */
static void fw_retire_render(void)
{
    struct agx16_obj *g = sess.g;
    const uint32_t t = sess.job.target;
    wr32(g[G_TA_USER_STAMP].cpu, 0, t);
    wr32(g[G_FS_USER_STAMP].cpu, 0, t);
    wr32(g[G_TA_FW_STAMP].cpu, 0, t);
    wr32(g[G_FS_FW_STAMP].cpu, 0, t);
    wr32(g[G_TA_QSTATE].cpu, AGX16_QSTATE_READ, sess.job.ta_head);
    wr32(g[G_FS_QSTATE].cpu, AGX16_QSTATE_READ, sess.job.fs_head);
    static const int ch[2] = {AGX16_CH_TA, AGX16_CH_FS};
    for (int i = 0; i < 2; i++) {
        wr32(sess.chan_state[ch[i]].cpu, AGX16_STATE_COMPLETION, sess.producer[ch[i]]);
        wr32(sess.chan_state[ch[i]].cpu, AGX16_STATE_READ, sess.producer[ch[i]]);
    }
}

/* the GLOBALS p-state selectors as the firmware reads them */
static int selectors_are(uint32_t v)
{
    static const uint32_t at[3] = {AGX16_GLOBALS_PSTATE0, AGX16_GLOBALS_PSTATE1, AGX16_GLOBALS_PSTATE2};
    for (int k = 0; k < 3; k++) {
        uint32_t x;
        memcpy(&x, sess.obj[AGX16_GLOBALS].cpu + at[k], 4);
        if (x != v)
            return 0;
    }
    return 1;
}

/* AgxwG17RenderService's spin after a pending service when needs_settle says so
 * (km/AppleAgxWddmUnifiedRender.c): up to 25 service calls, each after a 2 us stall. */
static int kmd_spin(struct agxw_g17_job *job, uint64_t *tag, uint32_t *polls)
{
    int rc = AGXW_G17_JOB_SERVICE_PENDING;
    uint32_t i;
    for (i = 0; i < AGXW_G16_JOB_KMD_SPIN_POLLS && rc == AGXW_G17_JOB_SERVICE_PENDING; i++) {
        now_us_v += AGXW_G16_JOB_KMD_SPIN_STALL_US;
        rc = agxw_g17_job_service(job, tag);
    }
    if (polls)
        *polls = i;
    return rc;
}

/* a valid 32x32 render: one layer, one sample, 32x32 utiles, the VDM stream at `vdm` */
static void render_command(uint8_t p[528], uint64_t vdm)
{
    struct agx16_cmd_render c;
    memset(p, 0, 528);
    memset(&c, 0, sizeof c);
    c.vdm_ctrl_stream_base = vdm;
    c.width_px = 32;
    c.height_px = 32;
    c.layers = 1;
    c.samples = 1;
    c.utile_width_px = 32;
    c.utile_height_px = 32;
    c.sample_size_B = 8;
    memcpy(p, &c, sizeof c);
}

/* the refusal record a command check left */
static int refusal_is(const struct agxw_g17_job *job, int status, uint32_t step, int32_t translate)
{
    return job->refusal.status == status && job->refusal.detail.step == step &&
           job->refusal.translate_status == translate && job->refusal.job_check == 0u;
}

/* The REFUSAL line the KMD journals for the record (agxw_g17_refusal_account): the payload field
 * it names, bits [27:16] of `where` (0xfff: none). */
static uint32_t refusal_field(const struct agxw_g17_job *job, const uint8_t *payload, uint32_t bytes)
{
    static uint8_t command[8 + 528];
    static struct agxw_g17_refusal_ledger ledger;
    struct agxw_g17_refusal_origin origin;
    struct agxw_g17_refusal_note note;
    const uint32_t header[2] = {0u /* RENDER */, bytes};
    memcpy(command, header, sizeof header);
    memcpy(command + 8, payload, bytes);
    agxw_g17_refusal_ledger_init(&ledger);
    memset(&origin, 0, sizeof origin);
    origin.site = AGXW_G17_REFUSAL_SITE_SUBMIT;
    agxw_g17_refusal_account(&ledger, command, 8u + bytes, &job->refusal, &origin, &note);
    return note.journal ? (note.where >> 16) & 0xfffu : 0xffffffffu;
}

/* C3: the per-submit direct WriteBack flush (AgxwSkipDirectFlush) */
static void flush_policy_tests(void)
{
    const struct agxw_hardware_profile *j715 = agxw_profile_lookup(AGXW_PROFILE_J715);
    for (int32_t policy = -1; policy <= 1; policy++)
        for (uint32_t gen = 13; gen <= 17; gen += 3)
            CHECK(agxw_profile_skip_direct_flush(j715, gen, policy) == 0,
                  "flush: J715 never skips (policy %d, generation %u)", policy, gen);
    CHECK(agxw_profile_gpu_generation(j715) == 16, "flush: J715 is generation 16");
    CHECK(agxw_profile_skip_direct_flush(agxw_profile_lookup(AGXW_PROFILE_T6000_G13), 13, -1) == 0,
          "flush: other profiles unchanged: auto cleans on G13");
    CHECK(agxw_profile_skip_direct_flush(agxw_profile_lookup(AGXW_PROFILE_G14), 14, -1) == 1 &&
              agxw_profile_skip_direct_flush(agxw_profile_lookup(AGXW_PROFILE_J516C), 15, -1) == 1 &&
              agxw_profile_skip_direct_flush(agxw_profile_lookup(AGXW_PROFILE_J813), 17, -1) == 1,
          "flush: other profiles unchanged: auto skips on G14, G15C, G17G");
    CHECK(agxw_profile_skip_direct_flush(agxw_profile_lookup(AGXW_PROFILE_T8132), 16, -1) == 1,
          "flush: other profiles unchanged: upstream's T8132 profile (26B123) keeps upstream's rule");
    CHECK(agxw_profile_skip_direct_flush(NULL, 16, -1) == 1 && agxw_profile_skip_direct_flush(NULL, 13, -1) == 0,
          "flush: other profiles unchanged: no profile yet, the generation decides");
    CHECK(agxw_profile_skip_direct_flush(agxw_profile_lookup(AGXW_PROFILE_G14), 14, 0) == 0 &&
              agxw_profile_skip_direct_flush(agxw_profile_lookup(AGXW_PROFILE_T6000_G13), 13, 1) == 1,
          "flush: other profiles unchanged: the registry decides (0 cleans, 1 skips)");
}

/* F8: the USC window of a J715 queue is 2^40 only */
static void context_tests(void)
{
    const struct agxw_hardware_profile *prof = agxw_profile_lookup(AGXW_PROFILE_J715);
    struct agxw_context_private c;
    memset(&c, 0, sizeof c);
    c.version = AGXW_CONTEXT_PRIVATE_VERSION;
    c.struct_size = sizeof c;
    c.usc_exec_base = UINT64_C(1) << 40;
    CHECK(agxw_profile_context_private_validate(prof, &c, sizeof c) == 0, "context: USC base 2^40 admitted");
    c.usc_exec_base = UINT64_C(0x4c00000000);
    CHECK(agxw_profile_context_private_validate(prof, &c, sizeof c) == -1,
          "context: USC base 0x4c_0000_0000 refused (G16G needs bit 40)");
    c.usc_exec_base = UINT64_C(2) << 40;
    CHECK(agxw_profile_context_private_validate(prof, &c, sizeof c) == -1, "context: USC base 2^41 refused");
}

/* ======== G5: submit private v6 for offscreen work (research/glass-plan-2026-12-25.md, G5 (a)) ========
 * ======== G5b: its write vector and its switch (research/g5b-v6-diagnosis.md) ======== */

/* A v6 record: header, `reads` read ranges from 4 GiB, then `writes` write ranges from 8 GiB
 * (16 KiB each, user VA on every profile: below every driver range and G14's carve-out). */
static uint32_t v6_blob(uint8_t *buf, uint32_t reads, uint32_t writes, uint32_t flags)
{
    struct agxw_submit_private_v6 h;
    struct agxw_submit_read_range r;
    uint32_t off = (uint32_t)sizeof h;
    memset(&h, 0, sizeof h);
    h.base.version = AGXW_SUBMIT_PRIVATE_VERSION_V6;
    h.base.struct_size = (uint32_t)sizeof h;
    h.base.flags = flags;
    h.read_range_count = reads;
    h.primary_write_range_count = writes;
    memcpy(buf, &h, sizeof h);
    for (uint32_t i = 0; i < reads + writes; i++) {
        r.gpu_va = (i < reads ? UINT64_C(0x100000000) + (uint64_t)i * 0x8000u
                              : UINT64_C(0x200000000) + (uint64_t)(i - reads) * 0x8000u);
        r.length = 0x4000u;
        memcpy(buf + off, &r, sizeof r);
        off += (uint32_t)sizeof r;
    }
    return off;
}

/* A v6 record as Mesa builds it on J715 (agx_device_d3dkmt.c, the v6 branch of the submit):
 * flags READ_SET_COMPLETE | PRIMARY_WRITE_SET_COMPLETE | HOST_WRITES_RELEASED (+ `extra`), then
 * the read vector (whole 64 KiB BOs in the data window from 0x50_0000_0000, touching), then the
 * write vector: first the BOs the job both reads and writes (every second read BO: a CPU-visible
 * buffer a compute writes is in both vectors), then targets of its own (256 KiB render targets
 * and copy destinations from 0x58_0000_0000, touching). Each vector ascending, no overlap. */
static uint32_t v6_mesa_shape(uint8_t *buf, uint32_t reads, uint32_t writes, uint32_t extra)
{
    struct agxw_submit_private_v6 h;
    struct agxw_submit_read_range r;
    uint32_t off = (uint32_t)sizeof h;
    memset(&h, 0, sizeof h);
    h.base.version = AGXW_SUBMIT_PRIVATE_VERSION_V6;
    h.base.struct_size = (uint32_t)sizeof h;
    h.base.flags = AGXW_SUBMIT_READ_SET_COMPLETE | AGXW_SUBMIT_PRIMARY_WRITE_SET_COMPLETE |
                   AGXW_SUBMIT_HOST_WRITES_RELEASED | extra;
    h.read_range_count = reads;
    h.primary_write_range_count = writes;
    memcpy(buf, &h, sizeof h);
    for (uint32_t i = 0; i < reads; i++) {
        r.gpu_va = UINT64_C(0x5000000000) + (uint64_t)i * 0x10000u;
        r.length = 0x10000u;
        memcpy(buf + off, &r, sizeof r);
        off += (uint32_t)sizeof r;
    }
    for (uint32_t i = 0; i < writes; i++) {
        if (2u * i < reads) {
            r.gpu_va = UINT64_C(0x5000000000) + (uint64_t)(2u * i) * 0x10000u;
            r.length = 0x10000u;
        } else {
            r.gpu_va = UINT64_C(0x5800000000) + (uint64_t)i * 0x40000u;
            r.length = 0x40000u;
        }
        memcpy(buf + off, &r, sizeof r);
        off += (uint32_t)sizeof r;
    }
    return off;
}

/* The generic v6 rule: what agxw_profile_submit_private_validate answered for v6 before G5, on
 * every profile, J715 included; and what J715 answers again since G5b. */
static int v6_before_g5(const struct agxw_hardware_profile *p, const uint8_t *blob, uint32_t n)
{
    const struct agxw_va_layout layout = {p->user_start, p->user_end, p->private_start,
                                          p->private_end, p->private2_start, p->private2_end};
    if (!agxw_profile_is_unified(p) && p->id != AGXW_PROFILE_T6000_G13)
        return -1;
    return agxw_submit_private_validate_layout((const struct agxw_submit_private *)blob, n, &layout);
}

/* Session 190's v6 records (runs/s190; research/g5b-v6-diagnosis.md 2.1-2.4). `bytes`: the size
 * Mesa logged (privLen) or the DDI journal kept (0x1c0, 0x1f0, 0x1e0); 0 where neither kept it
 * (the read/write split is then an assumption; every one of these declared at least one write). */
static const struct {
    const char *what;
    uint32_t reads, writes, extra, bytes;
} s190_refused[] = {
    {"vkcompute: copy, dispatch, copy (the conservative set of a compute outside a transfer scope)", 10, 2, 0, 0},
    {"vkladder const: the rung's clear-only pass as a deferred-clear fill of its image", 8, 1, 0, 0},
    {"vkladder copybuf: the same fill", 8, 1, 0, 0},
    {"vkladder img2buf: the same fill", 8, 1, 0, 0},
    {"vkladder copyimg: the same fill", 8, 1, 0, 0},
    {"vkcube --linear: the render into its CPU-mappable LINEAR target", 8, 1, 0, 0},
    {"d3d11clear: the clear and CopyResource into DXVK's shareable resources", 25, 2, 0, 0},
    {"d3dcompute: the dispatch's conservative set (ranges=1)", 26, 1, 0, 0},
    {"d3d11probe --compute-only (fence 48)", 24, 2, 0, 0x1c0},
    {"d3d11probe --graphics-only (fence 49)", 26, 3, 0, 0x1f0},
    {"d3d11probe --system-hardware (fence 51)", 23, 3, 0, 0x1c0},
    {"d3dgolden shader 01 (fence 52)", 25, 3, 0, 0x1e0},
}, s190_hidden[] = {
    /* the rungs' work submits, which dxgkrnl failed (0xC01E0200) on the device the fill's
     * refusal had put in error, so the KMD never saw them; sizes as Mesa logged them */
    {"vkladder const work (reads 10, writes 7)", 10, 7, 0, 304},
    {"vkladder copybuf work (reads 9, writes 0)", 9, 0, 0, 176},
    {"vkladder img2buf work (reads 10, writes 0)", 10, 0, 0, 192},
    {"vkladder copyimg work (reads 15, writes 1)", 15, 1, 0, 288},
};

static void offscreen_v6_tests(void)
{
    const uint32_t complete = AGXW_SUBMIT_READ_SET_COMPLETE | AGXW_SUBMIT_PRIMARY_WRITE_SET_COMPLETE;
    const struct agxw_hardware_profile *j715 = agxw_profile_lookup(AGXW_PROFILE_J715);
    const struct agxw_hardware_profile *j813 = agxw_profile_lookup(AGXW_PROFILE_J813);
    static uint8_t blob[sizeof(struct agxw_submit_private_v6) +
                        (256u + AGXW_MAX_PRIMARY_WRITE_RANGES + 1u) * sizeof(struct agxw_submit_read_range)];
    static const uint32_t policies[] = {AGXW_OFFSCREEN_V6_OFF, AGXW_OFFSCREEN_V6_DEFAULT, 2u, 0xffffffffu};
    struct {
        uint32_t reads, writes, flags;
    } kinds[] = {
        {1, 0, complete},                                       /* offscreen: reads, no write */
        {0, 0, complete},                                       /* nothing declared */
        {2, 0, complete | AGXW_SUBMIT_HOST_WRITES_RELEASED},    /* as Mesa sends it */
        {1, 0, complete | AGXW_SUBMIT_SYNC_EXPLICIT_CPU_SHADOWS},
        {1, 1, complete},                                       /* one write */
        {0, 1, complete},
        {2, 1, complete | AGXW_SUBMIT_HOST_WRITES_RELEASED |   /* Mesa's explicit-sync fallback */
                   AGXW_SUBMIT_SYNC_EXPLICIT_CPU_SHADOWS},
        {3, AGXW_MAX_PRIMARY_WRITE_RANGES, complete},
        {1, 0, AGXW_SUBMIT_READ_SET_COMPLETE},                  /* write set not complete: bad */
        {1, 0, complete | AGXW_SUBMIT_CLEAN_SET_COMPLETE},      /* a v5 flag: bad */
    };
    struct agxw_va_layout mesa;
    uint32_t n;
    int same = 1, offered = 0, kept = 1;

    /* The offer: J715's render-only start, nothing else; the switch absent is the default. */
    CHECK(AGXW_OFFSCREEN_V6_OFF == 0u && AGXW_OFFSCREEN_V6_DEFAULT == 1u,
          "G5b: AgxwJ715OffscreenV6: 0 off, 1 the default");
    CHECK(agxw_profile_offscreen_v6(j715, 0, AGXW_OFFSCREEN_V6_DEFAULT) == 1,
          "G5: J715's render-only start (G17R) offers v6 offscreen (the switch at its default)");
    CHECK(agxw_profile_offscreen_v6(j715, 1, AGXW_OFFSCREEN_V6_DEFAULT) == 0,
          "G5: J715's unified start would not (no contract to skip)");
    CHECK(agxw_profile_offscreen_v6(NULL, 0, AGXW_OFFSCREEN_V6_DEFAULT) == 0, "G5: no profile, no offer");
    /* G5b: the switch. 0 is the start as it was before G5; any other value is the default. */
    CHECK(agxw_profile_offscreen_v6(j715, 0, AGXW_OFFSCREEN_V6_OFF) == 0,
          "G5b: AgxwJ715OffscreenV6 = 0: J715's render-only start makes no v6 offer");
    CHECK(agxw_profile_offscreen_v6(j715, 0, 2u) == 1 && agxw_profile_offscreen_v6(j715, 0, 0xffffffffu) == 1,
          "G5b: any value of the switch but 0 is the default (2, 0xffffffff: the offer)");
    for (uint32_t id = 0; id <= AGXW_PROFILE_J715; id++) {
        const struct agxw_hardware_profile *p = agxw_profile_lookup(id);
        if (p == NULL)
            continue;
        for (size_t k = 0; k < sizeof policies / sizeof policies[0]; k++)
            offered += agxw_profile_offscreen_v6(p, 0, policies[k]) + agxw_profile_offscreen_v6(p, 1, policies[k]);
    }
    CHECK(offered == 3,
          "G5/G5b: of every profile, both starts and 4 switch values only J715 G17R with the switch not 0 "
          "gets the offscreen v6 offer (%d of 3)", offered);

    /* The identity's submit_private_max_version: v6 with the offer, otherwise what the start had. */
    CHECK(agxw_profile_offscreen_v6_max_version(j715, 0, AGXW_OFFSCREEN_V6_DEFAULT, AGXW_SUBMIT_PRIVATE_VERSION_V5) ==
              AGXW_SUBMIT_PRIVATE_VERSION_V6,
          "G5: J715's render-only start reports submit private v6 (the switch at its default)");
    CHECK(agxw_profile_offscreen_v6_max_version(j715, 0, AGXW_OFFSCREEN_V6_OFF, AGXW_SUBMIT_PRIVATE_VERSION_V5) ==
              AGXW_SUBMIT_PRIVATE_VERSION_V5,
          "G5b: AgxwJ715OffscreenV6 = 0 keeps the identity J715 had before G5 (v5: Mesa sends v3, as in session 188)");
    for (uint32_t id = 0; id <= AGXW_PROFILE_J715; id++) {
        const struct agxw_hardware_profile *p = agxw_profile_lookup(id);
        if (p == NULL)
            continue;
        for (int unified = 0; unified <= 1; unified++) {
            for (size_t k = 0; k < sizeof policies / sizeof policies[0]; k++) {
                for (uint32_t v = AGXW_SUBMIT_PRIVATE_VERSION_V5; v <= AGXW_SUBMIT_PRIVATE_VERSION_V6; v++) {
                    const uint32_t got = agxw_profile_offscreen_v6_max_version(p, unified, policies[k], v);
                    const uint32_t want = (id == AGXW_PROFILE_J715 && !unified && policies[k] != 0u)
                                              ? AGXW_SUBMIT_PRIVATE_VERSION_V6
                                              : v;
                    if (got != want) {
                        kept = 0;
                        printf("     profile %u, unified %d, switch 0x%x, reported %u: %u\n", id, unified,
                               policies[k], v, got);
                    }
                }
            }
        }
    }
    CHECK(kept, "G5b: every other profile and start keeps the version it reported (v5, or v6 for T6000_G13 and "
                "the J813 lift) whatever the switch says");

    /* G5b: J715 takes v6 with writes, as J813 does: the write vector is every write the CPU or another
     * device may observe, not a list of primaries (G5 refused 1 and 20 writes here). */
    n = v6_blob(blob, 1, 0, complete);
    CHECK(agxw_profile_submit_private_validate(j715, (const struct agxw_submit_private *)blob, n) == 0,
          "G5: J715 takes a v6 submit with reads and no write");
    n = v6_blob(blob, 2, 0, complete | AGXW_SUBMIT_HOST_WRITES_RELEASED);
    CHECK(agxw_profile_submit_private_validate(j715, (const struct agxw_submit_private *)blob, n) == 0,
          "G5: J715 takes Mesa's v6 shape (HOST_WRITES_RELEASED, no write)");
    for (uint32_t w = 1; w <= AGXW_MAX_PRIMARY_WRITE_RANGES; w += 19u) {
        for (uint32_t r = 0; r <= 1; r++) {
            n = v6_blob(blob, r, w, complete);
            CHECK(agxw_profile_submit_private_validate(j715, (const struct agxw_submit_private *)blob, n) == 0,
                  "G5b: J715 takes a v6 submit with %u write(s) and %u read(s)", w, r);
            CHECK(agxw_profile_submit_private_validate(j813, (const struct agxw_submit_private *)blob, n) == 0,
                  "G5b: ... as J813 does (%u write(s), %u read(s))", w, r);
        }
    }
    /* Session 190's records, in Mesa's shape: J715 takes every one, as J813 and as Mesa's own pre-submit
     * check in the layout Mesa derives from J715's GET_PARAMS (agx_device_d3dkmt.c, the v6 branch). */
    CHECK(agxw_va_layout_from_params_ex(16u, 'G', j715->user_start, j715->user_end, UINT64_C(0x20000000),
                                        &mesa) == 0 &&
              mesa.user_start == j715->user_start && mesa.user_end == j715->user_end &&
              mesa.internal_start == j715->private_start && mesa.internal_end == j715->private_end &&
              mesa.internal2_start == j715->private2_start && mesa.internal2_end == j715->private2_end,
          "G5b: Mesa's layout from J715's GET_PARAMS is J715's profile layout");
    for (int list = 0; list < 2; list++) {
        const size_t count = list == 0 ? sizeof s190_refused / sizeof s190_refused[0]
                                       : sizeof s190_hidden / sizeof s190_hidden[0];
        for (size_t k = 0; k < count; k++) {
            const uint32_t reads = list == 0 ? s190_refused[k].reads : s190_hidden[k].reads;
            const uint32_t writes = list == 0 ? s190_refused[k].writes : s190_hidden[k].writes;
            const uint32_t extra = list == 0 ? s190_refused[k].extra : s190_hidden[k].extra;
            const uint32_t bytes = list == 0 ? s190_refused[k].bytes : s190_hidden[k].bytes;
            const char *what = list == 0 ? s190_refused[k].what : s190_hidden[k].what;
            const struct agxw_submit_private *s = (const struct agxw_submit_private *)blob;
            n = v6_mesa_shape(blob, reads, writes, extra);
            CHECK((bytes == 0u || n == bytes) && agxw_submit_private_validate_layout(s, n, &mesa) == 0 &&
                      agxw_profile_submit_private_validate(j715, s, n) == 0 &&
                      agxw_profile_submit_private_validate(j813, s, n) == 0,
                  "G5b: J715 takes session 190's %s (%u bytes: %u reads, %u writes), as Mesa's own check and J813 do",
                  what, n, reads, writes);
        }
    }
    /* What the write vector may still not be: J715 refuses a malformed record by the generic rule, and
     * reads a record no further than the layout check proves (the 24-byte header under ASan/UBSan). */
    {
        static uint8_t bad[sizeof blob];
        struct agxw_submit_private_v6 *h = (struct agxw_submit_private_v6 *)bad;
        struct agxw_submit_read_range *rg = (struct agxw_submit_read_range *)(h + 1);
        const uint32_t good = v6_mesa_shape(bad, 4, 3, 0);
        int refused = 1;
        struct {
            const char *what;
            int edit;
        } cases[] = {
            {"a write into the first driver range", 0},     {"a write into the runtime graph", 1},
            {"a write above the user window", 2},           {"writes out of order", 3},
            {"overlapping writes", 4},                      {"a zero-length write", 5},
            {"one range short of its counts", 6},           {"one range past its counts", 7},
            {"a sync count", 8},                            {"a result allocation", 9},
            {"no PRIMARY_WRITE_SET_COMPLETE", 10},          {"a v5 flag (CLEAN_SET_COMPLETE)", 11},
            {"21 writes", 12},                              {"16385 write pages", 13},
        };
        CHECK(agxw_profile_submit_private_validate(j715, (const struct agxw_submit_private *)bad, good) == 0,
              "G5b: the base record of the malformed set is taken (4 reads, 3 writes)");
        for (size_t c = 0; c < sizeof cases / sizeof cases[0]; c++) {
            uint32_t size = v6_mesa_shape(bad, 4, 3, 0);
            struct agxw_submit_read_range *w = rg + 4;
            switch (cases[c].edit) {
            /* each edit breaks one rule only: the range it moves stays in order */
            case 0: w[0].gpu_va = j715->private_start; w[0].length = 0x4000u; break;
            case 1: w[2].gpu_va = j715->private2_start + 0x100000u; w[2].length = 0x4000u; break;
            case 2: w[2].gpu_va = j715->user_end; w[2].length = 0x4000u; break;
            case 3: { struct agxw_submit_read_range t = w[0]; w[0] = w[1]; w[1] = t; } break;
            case 4: w[1].gpu_va = w[0].gpu_va + 0x4000u; break;
            case 5: w[1].length = 0u; break;
            case 6: size -= (uint32_t)sizeof(struct agxw_submit_read_range); break;
            case 7: size += (uint32_t)sizeof(struct agxw_submit_read_range); break;
            case 8: h->base.in_sync_count = 1u; break;
            case 9: h->base.result_allocation = 1u; break;
            case 10: h->base.flags &= ~AGXW_SUBMIT_PRIMARY_WRITE_SET_COMPLETE; break;
            case 11: h->base.flags |= AGXW_SUBMIT_CLEAN_SET_COMPLETE; break;
            case 12: size = v6_blob(bad, 4, AGXW_MAX_PRIMARY_WRITE_RANGES + 1u,
                                    complete | AGXW_SUBMIT_HOST_WRITES_RELEASED); break;
            case 13: size = v6_mesa_shape(bad, 4, 1, 0);
                     w[0].gpu_va = UINT64_C(0x5800000000);
                     w[0].length = (uint64_t)(AGXW_MAX_PRIMARY_WRITE_PAGES + 1u) * 0x4000u; break;
            default: break;
            }
            const int got = agxw_profile_submit_private_validate(j715, (const struct agxw_submit_private *)bad, size);
            if (got != -1) {
                refused = 0;
                printf("     %s: J715 %d\n", cases[c].what, got);
            }
        }
        CHECK(refused, "G5b: J715 still refuses every malformed v6 record (%zu kinds: both driver ranges, the user "
                       "window, order, overlap, size, syncs, flags, counts, pages)",
              sizeof cases / sizeof cases[0]);
    }
    {
        uint8_t *shorty = malloc(sizeof(struct agxw_submit_private));
        struct agxw_submit_private h;
        memset(&h, 0, sizeof h);
        h.version = AGXW_SUBMIT_PRIVATE_VERSION_V6;
        h.struct_size = (uint32_t)sizeof(struct agxw_submit_private_v6);
        h.flags = complete;
        if (shorty != NULL) {
            memcpy(shorty, &h, sizeof h);
            CHECK(agxw_profile_submit_private_validate(j715, (const struct agxw_submit_private *)shorty,
                                                       (uint32_t)sizeof h) == -1,
                  "G5: a 24-byte v6 record is refused on J715");
            free(shorty);
        }
    }
    /* v1, v3 and v5 still pass on J715 (the start keeps them; no contract). */
    {
        struct agxw_submit_private v1;
        struct { struct agxw_submit_private_v3 h; struct agxw_submit_read_range r; } v3;
        struct { struct agxw_submit_private_v5 h; struct agxw_submit_read_range r[2]; } v5;
        memset(&v1, 0, sizeof v1);
        v1.version = AGXW_SUBMIT_PRIVATE_VERSION_V1;
        v1.struct_size = (uint32_t)sizeof v1;
        memset(&v3, 0, sizeof v3);
        v3.h.base.version = AGXW_SUBMIT_PRIVATE_VERSION_V3;
        v3.h.base.struct_size = (uint32_t)sizeof v3.h;
        v3.h.base.flags = AGXW_SUBMIT_READ_SET_COMPLETE;
        v3.h.read_range_count = 1;
        v3.r.gpu_va = UINT64_C(0x100000000);
        v3.r.length = 0x4000u;
        memset(&v5, 0, sizeof v5);
        v5.h.base.version = AGXW_SUBMIT_PRIVATE_VERSION_V5;
        v5.h.base.struct_size = (uint32_t)sizeof v5.h;
        v5.h.base.flags = AGXW_SUBMIT_READ_SET_COMPLETE | AGXW_SUBMIT_CLEAN_SET_COMPLETE;
        v5.h.read_range_count = 1;
        v5.h.clean_range_count = 1;
        v5.r[0].gpu_va = v5.r[1].gpu_va = UINT64_C(0x100000000);
        v5.r[0].length = v5.r[1].length = 0x4000u;
        CHECK(agxw_profile_submit_private_validate(j715, &v1, (uint32_t)sizeof v1) == 0 &&
                  agxw_profile_submit_private_validate(j715, &v3.h.base, (uint32_t)sizeof v3) == 0 &&
                  agxw_profile_submit_private_validate(j715, &v5.h.base, (uint32_t)sizeof v5) == 0,
              "G5: J715 still takes v1, v3 and v5");
    }

    /* Every other profile answers every v6 record exactly as before G5. */
    for (uint32_t id = 0; id <= AGXW_PROFILE_J715; id++) {
        const struct agxw_hardware_profile *p = agxw_profile_lookup(id);
        if (p == NULL || id == AGXW_PROFILE_J715)
            continue;
        for (size_t k = 0; k < sizeof kinds / sizeof kinds[0]; k++) {
            n = v6_blob(blob, kinds[k].reads, kinds[k].writes, kinds[k].flags);
            if (agxw_profile_submit_private_validate(p, (const struct agxw_submit_private *)blob, n) !=
                v6_before_g5(p, blob, n)) {
                same = 0;
                printf("     profile %u, record %zu differs\n", id, k);
            }
        }
    }
    CHECK(same, "G5: every other profile answers all %zu v6 records as before",
          sizeof kinds / sizeof kinds[0]);
    /* ...and J715 by the same generic rule again: G5's write rule is gone (G5b). */
    same = 1;
    for (size_t k = 0; k < sizeof kinds / sizeof kinds[0]; k++) {
        n = v6_blob(blob, kinds[k].reads, kinds[k].writes, kinds[k].flags);
        if (agxw_profile_submit_private_validate(j715, (const struct agxw_submit_private *)blob, n) !=
            v6_before_g5(j715, blob, n)) {
            same = 0;
            printf("     J715, record %zu: not as expected\n", k);
        }
    }
    CHECK(same, "G5b: J715 answers every v6 record by the generic v6 rule, writes and all");
    CHECK(v6_before_g5(j715, blob, v6_blob(blob, 1, 0, complete)) == 0 &&
              v6_before_g5(j715, blob, v6_blob(blob, 1, 1, complete)) == 0 &&
              v6_before_g5(agxw_profile_lookup(AGXW_PROFILE_G14), blob, v6_blob(blob, 1, 0, complete)) == -1,
          "G5: the reference itself: v6 (with or without a write) was valid in J715's VA, never on G14");
}

/* G5b on the live job: session 190's twelve refused submits as AgxwSubmitG17Locked takes them
 * (km/AppleAgxWddmSubmitSync.c): the profile check first, whose refusal is a refused fence that
 * dxgkrnl completes with nothing run (journal PRIVATE_DATA, AgxwRefusedFenceSeen; Mesa's wait then
 * returns on memory the GPU never wrote); an admitted one goes to the job, which the firmware runs
 * and whose retirement reports that fence (the KMD's DMA_COMPLETED, after which dxgkrnl signals
 * the monitored fence the CPU waits on). Each must now reach the GPU and retire with its own fence. */
static void g5b_s190_sequence(struct agxw_g17_job *job, const uint8_t *pay, uint32_t pay_bytes)
{
    const struct agxw_hardware_profile *j715 = agxw_profile_lookup(AGXW_PROFILE_J715);
    static uint8_t blob[sizeof(struct agxw_submit_private_v6) + 64u * sizeof(struct agxw_submit_read_range)];
    const uint32_t retired0 = sess.c_jobs; /* compute jobs retired on pipe 0 so far */
    uint32_t refused = 0, posted = 0, retired = 0;

    for (size_t k = 0; k < sizeof s190_refused / sizeof s190_refused[0]; k++) {
        const uint64_t fence = UINT64_C(0x19000) + (uint64_t)k;
        const uint32_t n = v6_mesa_shape(blob, s190_refused[k].reads, s190_refused[k].writes,
                                         s190_refused[k].extra);
        uint64_t tag = 0;
        int rc;
        if (agxw_profile_submit_private_validate(j715, (const struct agxw_submit_private *)blob, n) != 0) {
            refused++; /* PRIVATE_DATA: a refused fence, nothing posted */
            continue;
        }
        const uint32_t next = sess.c_jobs + 1u;
        rc = agxw_g17_job_submit_compute_ex(job, pay, pay_bytes, NULL, fence);
        if (rc != 0) {
            printf("     %s: submit %d\n", s190_refused[k].what, rc);
            continue;
        }
        posted++;
        rc = agxw_g17_job_service(job, &tag);
        fw_retire(next);
        if (rc == AGXW_G17_JOB_SERVICE_PENDING)
            rc = agxw_g17_job_service(job, &tag);
        if (rc == AGXW_G17_JOB_SERVICE_PENDING)
            rc = kmd_spin(job, &tag, NULL);
        if (rc == AGXW_G17_JOB_SERVICE_RETIRED && tag == fence)
            retired++;
        else
            printf("     %s: service %d, tag 0x%llx (fence 0x%llx)\n", s190_refused[k].what, rc,
                   (unsigned long long)tag, (unsigned long long)fence);
    }
    CHECK(refused == 0 && posted == sizeof s190_refused / sizeof s190_refused[0] && retired == posted &&
              sess.c_jobs - retired0 == retired && !job->faulted,
          "G5b: session 190's %zu refused submits reach the GPU: %u refused fence(s) (s190: 12), %u posted, "
          "%u retired with their own fence",
          sizeof s190_refused / sizeof s190_refused[0], refused, posted, retired);
}

/* ======== G4: same-boot recovery ======== */

static int host_wrote_is(const uint32_t *want, unsigned n)
{
    if (fwr.n_host != n)
        return 0;
    for (unsigned i = 0; i < n; i++)
        if (fwr.host_wrote[i] != want[i])
            return 0;
    return 1;
}

/* On the live boot and job: a compute halt and a render halt recovered in place, further halts, an
 * idle halt and a phantom; the next jobs run in the same boot. */
/* ======== G6: render coverage (FAILURE-MODES-g16g-25g83.md G1, G4-G6, G12-G17) ========
 * On the live job, through the real agx3 dispatcher and the KMD's census checks:
 *   - layers: a 6-layer cube map checked, prepared (no growth), posted as one layered TA/FS pass and retired;
 *     J715's bounds: 16385 pixels (DIMENSIONS), a 64 KiB tile buffer (TILEBUFFER_SIZE), a layered depth buffer
 *     whose last layer is not mapped (ADDRESS_RANGE, that layer's address);
 *   - growth: the prepare makes room for 64 layers of 2048x2048 (TPC 2 chunks, tilemap 1): the census grows by
 *     those 3 records at its end (its prefix unchanged), the KMD's verifier accepts it in VM A,
 *     retired_target_count moves (the KMD's signal), the post takes it; a hand-off to VM B maps the chunks there;
 *   - refusal past the bound: 128 layers of 2048x2048 (TPC 16 MiB, past 13): UNSUPPORTED with agx16's -83, no
 *     chunk, no census change, nothing faulted, a valid render after it;
 *   - partial render: 16384x16384 wants 2048 PB blocks: the PB grows to its cap (512) with the TPC and tilemap,
 *     the render posts (not refused), its partial pass stores the bound depth;
 *   - a chunk without RAM: ALLOCATION with agx16's -120, nothing faulted, the next prepare grows. */
static uint32_t census_snapshot(struct agxw_g17_job *job, uint64_t *va, uint64_t *pa, uint32_t cap)
{
    const struct agxw_g17_job_object *list[AGXW_G17_JOB_MAX_USER_OBJECTS];
    const uint32_t n = agxw_g17_job_collect_objects(job, list, AGXW_G17_JOB_MAX_USER_OBJECTS);
    for (uint32_t i = 0; i < n && i < cap; i++) {
        va[i] = list[i]->va;
        pa[i] = list[i]->memory.physical;
    }
    return n;
}

/* G6 part 3 (session 191's evidence): the AgxwJ715Room record after g6_tests' renders, against the record taken
 * before them (r0): agx16's room as the session holds it (caps, chunks per span, bytes, refusals, the last
 * render's PB shortfall), the room preparations that succeeded (6: the cube map, 64 layers, 64x64, 4096x64,
 * 16384x16384, 96 layers; the refused, busy and failed ones not counted), 3 of them layered, the most layers 96, the
 * largest size 16384x16384, one left short of PB; then scripted event records (a stage event, a kind agx16 does not
 * answer, a stage event) counted by type in it, the unknown one kept whole; no job, no record. */
static void room_record_tests(struct agxw_g17_job *job, const struct agxw_g16_room_record *r0)
{
    struct agxw_g16_room_record r;
    int rc = agxw_g16_job_room_record(job, &r);
    CHECK(rc == 0 && r.magic == AGXW_G16_ROOM_MAGIC && r.version == 1u && r.size == 256u && sizeof r == 256u,
          "G6 room record: G6RM, version 1, 256 bytes (%d)", rc);
    int same = r.max_layers == sess.room.max_layers && r.chunks == sess.room.chunks && r.calls == sess.room.calls &&
               r.refused == sess.room.refused && r.alloc_failed == sess.room.alloc_failed &&
               r.pb_short == sess.room.pb_short && r.broken == (sess.room.broken ? 1u : 0u);
    for (unsigned sp = 0; sp < AGX16_SPANS; sp++)
        same = same && r.cap[sp] == sess.room.cap[sp] && r.grown[sp] == sess.room.grown[sp] &&
               r.span_bytes[sp] == agx16_span_bytes(&sess, sp);
    CHECK(same && r.max_layers == 2048u && r.cap[AGX16_SPAN_TPC] == 3u && r.cap[AGX16_SPAN_TILEMAP] == 3u &&
              r.cap[AGX16_SPAN_PB] == 14u && r.grown[AGX16_SPAN_PB] == 14u &&
              r.span_bytes[AGX16_SPAN_PB] == (uint64_t)512u * AGX16_PB_BLOCK_BYTES &&
              r.refused == r0->refused + 1u && r.alloc_failed == r0->alloc_failed + 1u,
          "G6 room record: agx16's room as the session holds it (TPC %u, tilemap %u, PB %u chunks; PB %llu blocks; "
          "1 refusal, 1 failed chunk)", r.grown[0], r.grown[1], r.grown[2],
          (unsigned long long)(r.span_bytes[AGX16_SPAN_PB] / AGX16_PB_BLOCK_BYTES));
    CHECK(r.renders == r0->renders + 6u && r.layered_renders == r0->layered_renders + 3u &&
              r.max_render_layers == 96u && r.max_render_width == 16384u && r.max_render_height == 16384u &&
              r.pb_short_renders == r0->pb_short_renders + 1u,
          "G6 room record: 6 renders prepared, 3 layered, at most 96 layers and 16384x16384, 1 short of PB "
          "(%u, %u, %u, %ux%u, %u)", r.renders - r0->renders, r.layered_renders - r0->layered_renders,
          r.max_render_layers, r.max_render_width, r.max_render_height, r.pb_short_renders - r0->pb_short_renders);
    /* the firmware's event ring: a stage event, a kind agx16 does not answer, a stage event */
    {
        uint8_t *st = sess.obj[AGX16_EVENT_STATE].cpu, *ring = sess.obj[AGX16_EVENT_DATA].cpu;
        uint32_t w;
        memcpy(&w, st + AGX16_STATE_WRITE, 4);
        static const uint32_t kinds[3] = {1u, 6u, 1u};
        for (unsigned k = 0; k < 3; k++) {
            for (unsigned i = 0; i < 18; i++)
                wr32(ring, (size_t)((w + k) % AGX16_RING_SLOTS) * AGX16_EVENT_RECORD + 4u * i,
                     i == 0 ? kinds[k] : 0x6000u + 16u * k + i);
        }
        wr32(st, AGX16_STATE_WRITE, (w + 3u) % AGX16_RING_SLOTS);
    }
    const uint32_t ev0 = sess.events, t1 = sess.event_types[1], t6 = sess.event_types[6];
    rc = agx16_session_service(&sess);
    struct agxw_g16_room_record e;
    rc |= agxw_g16_job_room_record(job, &e);
    int types = 1;
    for (unsigned t = 0; t < 16; t++)
        types = types && e.event_types[t] == sess.event_types[t];
    CHECK(rc == 0 && e.events == ev0 + 3u && e.events == sess.events && types && e.event_types[1] == t1 + 2u &&
              e.event_types[6] == t6 + 1u && e.last_other_event[0] == 6u && e.last_other_event[1] == 0x6011u &&
              e.last_other_event[17] == 0x6021u && e.fault_events == sess.rec.fault_events,
          "G6 room record: the event records by type (two stage events, one of kind 6 kept whole) (%d)", rc);
    struct agxw_g16_room_record z;
    memset(&z, 0x5a, sizeof z);
    rc = agxw_g16_job_room_record(NULL, &z);
    int zeroed = 1;
    for (size_t i = 0; i < sizeof z; i++)
        zeroed = zeroed && ((const uint8_t *)&z)[i] == 0u;
    CHECK(rc == AGXW_G17_JOB_ERR_STATE && zeroed && agxw_g16_job_room_record(job, NULL) == AGXW_G17_JOB_ERR_ARGUMENT,
          "G6 room record: no job: STATE and a zeroed record; no record to fill: ARGUMENT (%d)", rc);
}

/*
 * G6, render coverage (the session set up as J715Run sets it: 2048 layers, growth, the partial store):
 *   - layers: a 6-layer cube map checked, prepared, posted as one layered pass and retired; 2049 layers
 *     refused (LAYERS); J715's bounds: 16385 pixels (DIMENSIONS), a 64 KiB tile buffer
 *     (TILEBUFFER_SIZE); a layered depth buffer whose last layer is not mapped (ADDRESS_RANGE);
 *   - growth through the KMD's prepare: the census grows at its end (its prefix unchanged), the new
 *     records mapped in the VM and accepted by the KMD's verifier, retired_target_count moves; a
 *     hand-off maps them into another VM; a job opened later has them; no prepare while a job is in
 *     flight; a submit without the prepare is refused as before;
 *   - refusal past the bound (UNSUPPORTED with agx16's -83, nothing grown), a chunk without RAM
 *     (ALLOCATION with -120, nothing faulted, the next prepare goes on);
 *   - partial render: the PB grows to its cap and is installed with the render (an InitBM), the render
 *     is admitted, its partial pass stores the bound depth;
 *   - recovery: a 64-layer render's TPC is cleared into its chunks before the answer.
 */
static void g6_tests(struct agxw_g17_job *job, struct vmx *A, struct vmx *B, const struct agxw_g17_job_vm *jvmA,
                     const struct agxw_g17_job_vm *jvmB, uint64_t ttbA, uint64_t ttbB)
{
    static uint8_t rp[528];
    static uint64_t va0[AGXW_G17_JOB_MAX_USER_OBJECTS], pa0[AGXW_G17_JOB_MAX_USER_OBJECTS];
    static uint64_t va1[AGXW_G17_JOB_MAX_USER_OBJECTS], pa1[AGXW_G17_JOB_MAX_USER_OBJECTS];
    struct agx16_cmd_render c;
    uint64_t tag = 0;
    uint32_t polls = 0, cnt = 0;
    const uint64_t vdm = UINT64_C(0x200000000) + 0x100u;
    const int stops0 = stops;
    int rc;
#define G6CMD(stmt) do { render_command(rp, vdm); memcpy(&c, rp, sizeof c); stmt; memcpy(rp, &c, sizeof c); } while (0)
    struct agxw_g16_room_record room0;
    CHECK(agxw_g16_job_room_record(job, &room0) == 0, "G6 room record: taken before the G6 renders");

    /* ---- layers ---- */
    G6CMD(c.width_px = 1024u; c.height_px = 1024u; c.layers = 6u);
    rc = agxw_g17_job_check_render_vm(job, &A->m, rp, 320);
    CHECK(rc == 0 && job->refusal.status == 0, "G6 layers: a 6-layer cube map passes the check (%d)", rc);
    const uint32_t census0 = census_snapshot(job, va0, pa0, AGXW_G17_JOB_MAX_USER_OBJECTS);
    const uint32_t retired0 = job->retired_target_count;
    rc = agxw_g17_job_prepare_graphics_ex(job, rp, 320, NULL);
    CHECK(rc == 0 && job->retired_target_count == retired0 && census_snapshot(job, va1, pa1, 0) == census0,
          "G6 layers: the prepare has room without growth (%d)", rc);
    rc = agxw_g17_job_submit_ex(job, rp, 320, NULL, 0x9000, NULL);
    CHECK(rc == 0 && sess.job.kind == AGX16_JOB_RENDER &&
              agx16_get32(sess.g[G_PS_TA_WORK].cpu, AGX16_TA_REGS + 12u * 39u + 4u) == 0xd005u &&
              agx16_get32(sess.g[G_PS_FS_WORK].cpu, AGX16_FS_REGS + 12u * 55u + 4u) == 0x281u,
          "G6 layers: posted as one layered pass (layer mode 0xd005, tile mode 0x281) (%d)", rc);
    fw_retire_render();
    (void)agxw_g17_job_service(job, &tag);
    rc = kmd_spin(job, &tag, &polls);
    CHECK(rc == AGXW_G17_JOB_SERVICE_RETIRED && tag == 0x9000, "G6 layers: the cube map retired (%d)", rc);
    G6CMD(c.width_px = 16385u);
    rc = agxw_g17_job_check_render_vm(job, &A->m, rp, 320);
    CHECK(rc == AGXW_G17_JOB_ERR_UNSUPPORTED &&
              refusal_is(job, AGXW_G17_JOB_ERR_UNSUPPORTED, AGXW_G17_TRANSLATE_STEP_COMMAND, AGXW_G17_TRANSLATE_DIMENSIONS) &&
              refusal_field(job, rp, 320) == 0x94u,
          "G6 bounds: 16385 pixels wide: DIMENSIONS, the line names 0x94 (%d)", rc);
    G6CMD(c.sample_size_B = 64u);
    rc = agxw_g17_job_check_render_vm(job, &A->m, rp, 320);
    CHECK(rc == AGXW_G17_JOB_ERR_UNSUPPORTED &&
              refusal_is(job, AGXW_G17_JOB_ERR_UNSUPPORTED, AGXW_G17_TRANSLATE_STEP_COMMAND, AGXW_G17_TRANSLATE_TILEBUFFER_SIZE) &&
              refusal_field(job, rp, 320) == 0x9fu,
          "G6 bounds: a 64 KiB tile buffer (64 B x 32 x 32): TILEBUFFER_SIZE, the line names 0x9f (%d)", rc);
    G6CMD(c.sample_size_B = 32u);
    rc = agxw_g17_job_check_render_vm(job, &A->m, rp, 320);
    CHECK(rc == 0, "G6 bounds: 32 KiB, J715's tile buffer, passes (%d)", rc);
    {
        uint8_t *zcpu;
        client_page(A, UINT64_C(0x200008000), &zcpu);
        (void)zcpu;
    }
    /* 4 pages a layer: ((4 - 1) << 14) | 1; layer 5 at +0x50000, not mapped */
    G6CMD(c.layers = 6u; c.depth.base = UINT64_C(0x200008000); c.depth.stride = (3u << 14) | 1u);
    rc = agxw_g17_job_check_render_vm(job, &A->m, rp, 320);
    CHECK(rc == AGXW_G17_JOB_ERR_TRANSLATE &&
              refusal_is(job, AGXW_G17_JOB_ERR_TRANSLATE, AGXW_G17_TRANSLATE_STEP_COMMAND, AGXW_G17_TRANSLATE_ADDRESS_RANGE) &&
              job->refusal.detail.range_address == UINT64_C(0x200058000) &&
              job->refusal.detail.range_access == (uint32_t)AGXW_G17_GPU_WRITE,
          "G6 layers: a layered depth buffer whose last layer is not mapped: ADDRESS_RANGE at layer 5 (0x%llx) (%d)",
          (unsigned long long)job->refusal.detail.range_address, rc);
    client_page(A, UINT64_C(0x200058000), NULL);
    rc = agxw_g17_job_check_render_vm(job, &A->m, rp, 320);
    CHECK(rc == 0, "G6 layers: with layer 5's page mapped it passes (%d)", rc);

    /* ---- growth: 64 layers of 2048x2048 with 16 px utiles (TPC 8 MiB, tilemap 5 MiB) ---- */
    G6CMD(c.width_px = 2048u; c.height_px = 2048u; c.layers = 64u; c.utile_width_px = 16u; c.utile_height_px = 16u);
    rc = agxw_g17_job_check_render_vm(job, &A->m, rp, 320);
    const int big_submit = agxw_g17_job_submit_ex(job, rp, 320, NULL, 0x9100, NULL);
    CHECK(rc == 0 && big_submit == AGXW_G17_JOB_ERR_UNSUPPORTED && job->refusal.translate_status == -83 &&
              sess.job.kind == 0u,
          "G6 growth: without the prepare the submit still refuses it (-83) (%d, %d)", rc, big_submit);
    const uint32_t before = census_snapshot(job, va0, pa0, AGXW_G17_JOB_MAX_USER_OBJECTS);
    rc = agxw_g17_job_prepare_graphics_ex(job, rp, 320, NULL);
    const uint32_t after = census_snapshot(job, va1, pa1, AGXW_G17_JOB_MAX_USER_OBJECTS);
    int prefix = after == before + 3u;
    for (uint32_t i = 0; prefix && i < before; i++)
        prefix = va0[i] == va1[i] && pa0[i] == pa1[i];
    CHECK(rc == 0 && job->refusal.status == 0 && prefix && job->retired_target_count == retired0 + 3u &&
              sess.room.chunks == retired0 + 3u,
          "G6 growth: the prepare grows TPC 2 and tilemap 1: 3 records at the census's end, its prefix unchanged, "
          "retired_target_count %u -> %u (%d)", retired0, job->retired_target_count, rc);
    CHECK(va1[before] == sess.g[G_PS_TPC].client + sess.g[G_PS_TPC].bytes &&
              va1[before + 1u] == va1[before] + AGX16_GROW_CHUNK &&
              va1[before + 2u] == sess.g[G_PS_TILEMAP].client + sess.g[G_PS_TILEMAP].bytes,
          "G6 growth: the records sit right after the TPC and the tilemap, in agx16's order");
    CHECK(kmd_census_ok(job, A, &cnt) && cnt == after,
          "G6 growth: the KMD's verifier accepts the grown census in A (%u records)", cnt);
    rc = agxw_g17_job_submit_ex(job, rp, 320, NULL, 0x9101, NULL);
    CHECK(rc == 0 && sess.job.kind == AGX16_JOB_RENDER && sess.job.tpc_dirty == UINT64_C(8) << 20,
          "G6 growth: the post takes it (TPC 8 MiB) (%d)", rc);
    rc = agxw_g17_job_prepare_graphics_ex(job, rp, 320, NULL);
    CHECK(rc == AGXW_G17_JOB_ERR_BUSY && sess.room.chunks == retired0 + 3u,
          "G6 growth: no prepare while it is in flight (BUSY) (%d)", rc);
    fw_retire_render();
    (void)agxw_g17_job_service(job, &tag);
    rc = kmd_spin(job, &tag, &polls);
    CHECK(rc == AGXW_G17_JOB_SERVICE_RETIRED && tag == 0x9101, "G6 growth: it retired (%d)", rc);
    /* the grown census in another VM: hand-off to B and back */
    rc = agxw_g17_boot_redirect_context(&boot, 5, A->empty | 1 | (UINT64_C(5) << 48), 0);
    rc |= agxw_g17_job_handoff(job, jvmB);
    rc |= agxw_g17_boot_replace_context(&boot, 5, ttbB, 0);
    CHECK(rc == 0 && kmd_census_ok(job, B, &cnt) && cnt == after,
          "G6 growth: after a hand-off to B the chunks are mapped there too (%u) (%d)", cnt, rc);
    rc = agxw_g17_boot_redirect_context(&boot, 5, B->empty | 1 | (UINT64_C(5) << 48), 0);
    rc |= agxw_g17_job_handoff(job, jvmA);
    rc |= agxw_g17_boot_replace_context(&boot, 5, ttbA, 0);
    CHECK(rc == 0 && kmd_census_ok(job, A, &cnt), "G6 growth: and back in A (%d)", rc);

    /* ---- refusal past the bound: 128 layers (TPC 16 MiB) ---- */
    G6CMD(c.width_px = 2048u; c.height_px = 2048u; c.layers = 128u; c.utile_width_px = 16u; c.utile_height_px = 16u);
    const uint32_t chunks1 = sess.room.chunks, rt1 = job->retired_target_count;
    rc = agxw_g17_job_prepare_graphics_ex(job, rp, 320, NULL);
    CHECK(rc == AGXW_G17_JOB_ERR_UNSUPPORTED &&
              refusal_is(job, AGXW_G17_JOB_ERR_UNSUPPORTED, AGXW_G17_TRANSLATE_STEP_COMMAND, -83) &&
              job->refusal.command[2] == 128u && sess.room.chunks == chunks1 && job->retired_target_count == rt1 &&
              census_snapshot(job, va1, pa1, 0) == after && !job->faulted && !boot.faulted && stops == stops0,
          "G6 bound: a TPC past its cap: UNSUPPORTED with -83, no chunk, the census as it was, nothing faulted (%d)", rc);
    G6CMD(c.width_px = 64u; c.height_px = 64u);
    rc = agxw_g17_job_prepare_graphics_ex(job, rp, 320, NULL);
    rc |= agxw_g17_job_submit_ex(job, rp, 320, NULL, 0x9200, NULL);
    fw_retire_render();
    (void)agxw_g17_job_service(job, &tag);
    const int ok_after = kmd_spin(job, &tag, &polls);
    CHECK(rc == 0 && job->refusal.status == 0 && ok_after == AGXW_G17_JOB_SERVICE_RETIRED && tag == 0x9200,
          "G6 bound: a valid render after it runs, the record cleared (%d, %d)", rc, ok_after);
    /* G6 part 3: a render wider than tall, so the room record's largest width and height are told apart */
    G6CMD(c.width_px = 4096u; c.height_px = 64u);
    rc = agxw_g17_job_prepare_graphics_ex(job, rp, 320, NULL);
    rc |= agxw_g17_job_submit_ex(job, rp, 320, NULL, 0x9250, NULL);
    fw_retire_render();
    (void)agxw_g17_job_service(job, &tag);
    rc |= kmd_spin(job, &tag, &polls) == AGXW_G17_JOB_SERVICE_RETIRED ? 0 : 1;
    {
        struct agxw_g16_room_record wide;
        rc |= agxw_g16_job_room_record(job, &wide);
        CHECK(rc == 0 && tag == 0x9250 && wide.max_render_width == 4096u && wide.max_render_height < 4096u,
              "G6 room record: a 4096x64 render: the largest width 4096, the largest height below it (%u x %u) (%d)",
              wide.max_render_width, wide.max_render_height, rc);
    }

    /* ---- partial render: 16384x16384 wants 2048 PB blocks; depth bound, its ZLS without a store ---- */
    G6CMD(c.width_px = 16384u; c.height_px = 16384u; c.depth.base = UINT64_C(0x200008000));
    rc = agxw_g17_job_prepare_graphics_ex(job, rp, 320, NULL);
    CHECK(rc == 0 && sess.room.grown[AGX16_SPAN_PB] == AGX16_GROW_PB_MAX &&
              agx16_span_bytes(&sess, AGX16_SPAN_PB) / AGX16_PB_BLOCK_BYTES == 512u && sess.room.pb_short == 1536u &&
              job->retired_target_count == sess.room.chunks && kmd_census_ok(job, A, &cnt),
          "G6 partial: the PB grows to its cap (512 blocks, 1536 short: the firmware's partial renders), the census "
          "verified (%u records) (%d)", cnt, rc);
    const uint32_t ta_w = agx16_get32(sess.g[G_TA_QSTATE].cpu, AGX16_QSTATE_WRITE);
    rc = agxw_g17_job_submit_ex(job, rp, 320, NULL, 0x9300, NULL);
    {
        uint64_t zls;
        memcpy(&zls, sess.g[G_PS_FS_WORK].cpu + AGX16_FS_PARTIAL_ZLS, 8);
        CHECK(rc == 0 && zls == AGX16_ZLS_Z_STORE,
              "G6 partial: the render posts, its partial pass stores the bound depth (0x%llx) (%d)",
              (unsigned long long)zls, rc);
        CHECK(agx16_get32(sess.g[G_TA_RING].cpu, 8u * ta_w) == (uint32_t)(sess.g[G_PB_CACHED].va + AGX16_PB_INITBM_OFF) &&
                  agx16_get32(sess.g[G_PB_CACHED].cpu, 0x3cu) == 512u && agx16_get32(sess.g[G_PB_NC].cpu, 0u) == 512u,
              "G6 partial: the grown PB installed with it: an InitBM first, the manager and the posted blocks 512");
    }
    fw_retire_render();
    (void)agxw_g17_job_service(job, &tag);
    rc = kmd_spin(job, &tag, &polls);
    CHECK(rc == AGXW_G17_JOB_SERVICE_RETIRED && tag == 0x9300, "G6 partial: it retired (%d)", rc);

    /* ---- a chunk without RAM: 96 layers of 2048x2048 want a third TPC chunk and a second tilemap one ---- */
    G6CMD(c.width_px = 2048u; c.height_px = 2048u; c.layers = 96u; c.utile_width_px = 16u; c.utile_height_px = 16u);
    const uint32_t chunks2 = sess.room.chunks, rt2 = job->retired_target_count;
    fail_chunk = 1;
    rc = agxw_g17_job_prepare_graphics_ex(job, rp, 320, NULL);
    CHECK(rc == AGXW_G17_JOB_ERR_ALLOCATION &&
              refusal_is(job, AGXW_G17_JOB_ERR_ALLOCATION, AGXW_G17_TRANSLATE_STEP_COMMAND, -120) &&
              sess.room.chunks == chunks2 && job->retired_target_count == rt2 && !job->faulted && !boot.faulted,
          "G6 growth: a chunk without RAM: ALLOCATION with agx16's -120, nothing added, nothing faulted (%d)", rc);
    rc = agxw_g17_job_prepare_graphics_ex(job, rp, 320, NULL);
    CHECK(rc == 0 && sess.room.chunks == chunks2 + 2u && job->retired_target_count == chunks2 + 2u &&
              kmd_census_ok(job, A, &cnt),
          "G6 growth: the next prepare grows (TPC at its cap, tilemap 2) and the census verifies (%u) (%d)", cnt, rc);
    rc = agxw_g17_job_submit_ex(job, rp, 320, NULL, 0x9400, NULL);
    fw_retire_render();
    (void)agxw_g17_job_service(job, &tag);
    rc |= kmd_spin(job, &tag, &polls) == AGXW_G17_JOB_SERVICE_RETIRED ? 0 : 1;
    CHECK(rc == 0 && tag == 0x9400 && !job->faulted && !boot.faulted && stops == stops0,
          "G6: 96 layers of 2048x2048 retired; nothing faulted in any G6 step (%d)", rc);
    room_record_tests(job, &room0);
#undef G6CMD
}

/* ======== G6 part 2: firmware timestamps and soft faults (FAILURE-MODES-g16g-25g83.md T1-T8, S1-S2) ========
 * The cases, with the boot counter at J715's 1 GHz:
 *   - gate off: agx16 leaves the ITS cells alone, a compute's and a render's timestamps are the boot counter
 *     before the post and at the retirement (one span for TA and FS, the last generation only), the ticks at
 *     the counter's rate, no calibration record, J715's GET_PARAMS byte for byte as before;
 *   - the gates: no enable while a job is in flight or without a session; enabled between jobs, the ticks are
 *     24 MHz; GPU_TIMESTAMPS_PUBLISHED only with the mode on, SOFT_FAULTS only with the firmware's word at 3;
 *     the fault reports agx16 drained;
 *   - gate on: each job's own ITS (the post cleared the cells), TA/FS pairs, 64 generations kept, the KMD's
 *     conversion (agxw_clock_ticks_to_ns at the job layer's rate) to exact nanosecond spans, monotonic across
 *     jobs; a job that writes no ITS or a pair whose end is before its start reads 0 and counts as missing; a
 *     start before the last end counts as backwards;
 *   - the measurement: seconds of jobs pin 24 MHz between hz_low and hz_high (within 0.1 %), 20 minutes within
 *     a few Hz; a counter window that reads backwards is no sample; a firmware at 25 MHz falls outside the
 *     bounds and its long jobs outside their windows; the bounds' arithmetic equals 128-bit integer division on
 *     20000 crafted records (carries out of every limb) and keeps its edge rules.
 */

#define ITS_EPOCH UINT64_C(0x100000000) /* where the fake firmware's ITS clock stands at t = 0 */
static uint64_t its_at(uint64_t t_us, uint64_t ticks_per_us) { return ITS_EPOCH + t_us * ticks_per_us; }
static void its_put64(uint8_t *b, size_t o, uint64_t v) { memcpy(b + o, &v, 8); }
static uint64_t its_get64(const uint8_t *b, size_t o) { uint64_t v; memcpy(&v, b + o, 8); return v; }

/* One compute through the job layer: the fake firmware runs it from run0 to run1 us after the post, its ITS at
 * tpu ticks per us (0: it writes none), then the KMD's spin retires it. *post_us, *retire_us: the fake clock
 * when the job layer read the boot counter for each. */
static int its_compute(struct agxw_g17_job *job, const uint8_t *pay, size_t bytes, uint64_t tag, uint64_t tpu,
                       uint64_t run0, uint64_t run1, uint64_t *post_us, uint64_t *retire_us)
{
    uint64_t got = 0;
    uint32_t polls = 0;
    const uint32_t n = sess.c_jobs + 1u;
    *post_us = now_us_v;
    if (agxw_g17_job_submit_compute_ex(job, pay, bytes, NULL, tag) != 0)
        return -1;
    if (tpu != 0u)
    {
        its_put64(sess.g[G_CU_ITS].cpu, 0, its_at(*post_us + run0, tpu));
        its_put64(sess.g[G_CU_ITS].cpu, 8, its_at(*post_us + run1, tpu));
    }
    now_us_v += run1 + 5u;
    fw_retire(n);
    (void)agxw_g17_job_service(job, &got);
    const int rc = kmd_spin(job, &got, &polls);
    *retire_us = now_us_v;
    return rc == AGXW_G17_JOB_SERVICE_RETIRED && got == tag ? 0 : -2;
}

/* One render the same way: run[] = TA start, TA end, FS start, FS end in us after the post. */
static int its_render(struct agxw_g17_job *job, const uint8_t *rp, uint64_t tag, uint64_t tpu,
                      const uint64_t run[4], uint64_t *post_us, uint64_t *retire_us)
{
    uint64_t got = 0;
    uint32_t polls = 0;
    *post_us = now_us_v;
    if (agxw_g17_job_submit_ex(job, rp, 320, NULL, tag, NULL) != 0)
        return -1;
    if (tpu != 0u)
        for (unsigned i = 0; i < 4u; i++)
            its_put64(sess.g[G_PS_SCENE].cpu, AGX16_SCENE_ITS + (i / 2u) * 0x20u + (i % 2u) * 8u,
                      its_at(*post_us + run[i], tpu));
    now_us_v += run[3] + 5u;
    fw_retire_render();
    (void)agxw_g17_job_service(job, &got);
    const int rc = kmd_spin(job, &got, &polls);
    *retire_us = now_us_v;
    return rc == AGXW_G17_JOB_SERVICE_RETIRED && got == tag ? 0 : -2;
}

/* The bounds' arithmetic against the host's 128-bit integers: crafted records whose products carry out of
 * every 32-bit limb, counter rates up to 64 bits, windows from 1 tick to 2^63 - 1, and the edge rules. */
__extension__ typedef unsigned __int128 ts_u128;
static uint64_t ref_mul_div(uint64_t a, uint64_t b, uint64_t d)
{
    const ts_u128 q = (ts_u128)a * b / d;
    return q > (ts_u128)UINT64_MAX ? UINT64_MAX : (uint64_t)q;
}
static uint64_t ts_rand_state = UINT64_C(0x9e3779b97f4a7c15);
static uint64_t ts_rand_bits(void) /* xorshift64*, then a random bit length: small and large values alike */
{
    ts_rand_state ^= ts_rand_state >> 12;
    ts_rand_state ^= ts_rand_state << 25;
    ts_rand_state ^= ts_rand_state >> 27;
    const uint64_t v = ts_rand_state * UINT64_C(0x2545f4914f6cdd1d);
    const unsigned len = (unsigned)(v >> 58) + 1u; /* 1..64 */
    return len >= 64u ? v : v & ((UINT64_C(1) << len) - 1u);
}
static void ts_bounds_tests(void)
{
    struct agxw_g16_ts_calib c;
    uint32_t bad = 0u, n = 0u;
    for (uint32_t k = 0; k < 20000u; k++)
    {
        const uint64_t ticks = ts_rand_bits() | 1u, hz = ts_rand_bits() | 1u;
        uint64_t wlow = ts_rand_bits() & (UINT64_MAX >> 1), whigh = ts_rand_bits() & (UINT64_MAX >> 2);
        if (wlow == 0u)
            wlow = 1u;
        if (whigh == 0u)
            whigh = 1u;
        memset(&c, 0, sizeof c);
        c.samples = 2u;
        c.counter_hz = hz;
        c.first.its_start = 7u;
        c.last.its_end = 7u + ticks;
        if (c.last.its_end <= 7u)
            continue;
        c.first.cpu_post = 0u; /* the latest retirement - first post = wlow; latest post - first retirement = whigh */
        c.last.cpu_retire = wlow;
        c.first.cpu_retire = 1u;
        c.last.cpu_post = 1u + whigh;
        agxw_g16_ts_calib_bounds(&c);
        n++;
        if (c.hz_low != ref_mul_div(ticks, hz, wlow) || c.hz_high != ref_mul_div(ticks, hz, whigh))
        {
            if (bad++ == 0u)
                printf("     bounds: ticks 0x%llx hz 0x%llx windows 0x%llx 0x%llx: 0x%llx 0x%llx, want 0x%llx 0x%llx\n",
                       (unsigned long long)ticks, (unsigned long long)hz, (unsigned long long)wlow,
                       (unsigned long long)whigh, (unsigned long long)c.hz_low, (unsigned long long)c.hz_high,
                       (unsigned long long)ref_mul_div(ticks, hz, wlow), (unsigned long long)ref_mul_div(ticks, hz, whigh));
        }
    }
    CHECK(bad == 0u && n > 19000u, "G6 timestamps: the bounds equal 128-bit integer division in %u crafted records (%u off)",
          n, bad);
    memset(&c, 0, sizeof c);
    c.samples = 2u;
    c.counter_hz = UINT64_C(1000000000);
    c.first.its_start = 100u;
    c.last.its_end = 100u + 24000000u;
    c.first.cpu_post = 0u;
    c.first.cpu_retire = 10u;
    c.last.cpu_post = 5u; /* the latest post not after the first retirement: no upper bound */
    c.last.cpu_retire = UINT64_C(1000000000);
    agxw_g16_ts_calib_bounds(&c);
    CHECK(c.hz_low == 24000000u && c.hz_high == UINT64_MAX, "G6 timestamps: no upper bound before a second window");
    c.last.cpu_retire = UINT64_C(1) << 63; /* a window of 2^63 counter ticks or more: refused, never divided */
    agxw_g16_ts_calib_bounds(&c);
    CHECK(c.hz_low == UINT64_MAX, "G6 timestamps: a window of 2^63 ticks is not divided by");
    c.last.cpu_retire = UINT64_C(1000000000);
    c.samples = 1u;
    agxw_g16_ts_calib_bounds(&c);
    CHECK(c.hz_low == 0u && c.hz_high == 0u, "G6 timestamps: one sample bounds nothing");
    c.samples = 2u;
    c.last.its_end = 100u;
    agxw_g16_ts_calib_bounds(&c);
    CHECK(c.hz_low == 0u && c.hz_high == 0u, "G6 timestamps: a latest end not after the first start bounds nothing");
    c.last.its_end = 200u;
    c.counter_hz = 0u;
    agxw_g16_ts_calib_bounds(&c);
    CHECK(c.hz_low == 0u && c.hz_high == 0u, "G6 timestamps: no counter rate bounds nothing");
    agxw_g16_ts_calib_bounds(NULL);
}

/* the KMD's conversion (AgxwG17rTimestampHz, agxw_clock_ticks_to_ns) */
static uint64_t kmd_ns(const struct agxw_g17_boot *b, uint64_t ticks)
{
    uint64_t ns = 0;
    return agxw_clock_ticks_to_ns(agxw_g16_job_timestamp_hz(b), ticks, &ns) == AGXW_CLOCK_OK ? ns : 0u;
}

static void g6_timestamp_tests(struct agxw_g17_job *job, const uint8_t *pay, size_t pay_bytes, const uint8_t *rp,
                               const struct agxw_g17_boot_ops *bops, const struct agxw_g17_boot_config *cfg,
                               const struct agxw_g17_job_ops *jops, const struct agxw_g17_job_vm *jvm)
{
    static const uint64_t run[4] = {5u, 25u, 30u, 80u};
    struct agxw_g16_ts_calib cal;
    uint64_t p = 0, r = 0, s0 = 0, e0 = 0, ta0 = 0, ta1 = 0, fs0 = 0, fs1 = 0, tag = 0;
    uint32_t polls = 0, gen, rgen, n;
    const int stops0 = stops;
    int rc, rc2;

    ts_bounds_tests();

    /* J715's CPU counter runs at 1 GHz (AgxwTicksPerUs 1000 in s184 and s188): the boot counter and the ITS differ */
    ctr_per_us = 1000u;
    boot.config.counter_hz = UINT64_C(1000000000);

    /* ---- gate off: what the KMD sees is what it saw before G6 (T1) ---- */
    CHECK(agxw_g16_job_firmware_timestamps(&boot) == 0 && !sess.its_per_job &&
              agxw_g16_job_timestamp_hz(&boot) == UINT64_C(1000000000),
          "G6 timestamps: gate off: no firmware timestamps, ticks at the boot counter's rate (1 GHz)");
    CHECK(agxw_g16_job_timestamp_calibration(job, &cal) == AGXW_G17_JOB_ERR_STATE && cal.magic == 0u,
          "G6 timestamps: gate off: no calibration record (nothing to persist)");
    its_put64(sess.g[G_CU_ITS].cpu, 0, its_at(1u, 24u));
    its_put64(sess.g[G_CU_ITS].cpu, 8, its_at(2u, 24u));
    rc = its_compute(job, pay, pay_bytes, 0xa000, 0u, 0u, 30u, &p, &r);
    gen = job->compute_generation;
    CHECK(rc == 0 && its_get64(sess.g[G_CU_ITS].cpu, 0) == its_at(1u, 24u) &&
              its_get64(sess.g[G_CU_ITS].cpu, 8) == its_at(2u, 24u),
          "G6 timestamps: gate off: agx16 left the ITS cells as they were (%d)", rc);
    rc = agxw_g17_job_read_compute_timestamps(job, gen, &s0, &e0);
    CHECK(rc == 1 && s0 == p * 1000u && e0 == r * 1000u,
          "G6 timestamps: gate off: a compute's span is the boot counter before its post and at its retirement, as "
          "before G6 (%llu..%llu)", (unsigned long long)s0, (unsigned long long)e0);
    CHECK(agxw_g17_job_read_compute_timestamps(job, gen - 1u, &s0, &e0) == 0,
          "G6 timestamps: gate off: only the last compute's span, as before");
    rc = its_render(job, rp, 0xa001, 0u, run, &p, &r);
    rgen = job->generation;
    rc2 = agxw_g17_job_read_timestamps(job, rgen, &ta0, &ta1, &fs0, &fs1);
    CHECK(rc == 0 && rc2 == 1 && ta0 == p * 1000u && fs0 == p * 1000u && ta1 == r * 1000u && fs1 == r * 1000u,
          "G6 timestamps: gate off: a render's one span covers TA and FS, as before (%d, %d)", rc, rc2);
    {
        const struct agxw_g17_params_identity id = {
            .id_version = 0x0a021100u, .id_counts_1 = 0x0011010au, .core_masks = {0x3ffu, 0u, 0u}};
        static struct agxw_g17_params_global before, after;
        rc = agxw_g17_params_build(&id, agxw_profile_lookup(AGXW_PROFILE_J715), &before);
        after = before;
        after.features |= agxw_g16_job_gated_features(&boot, 0u);
        CHECK(rc == AGXW_G17_PARAMS_OK && before.features == 0u && memcmp(&before, &after, sizeof before) == 0,
              "G6 gates: gates off: J715's GET_PARAMS reply byte for byte as before (features 0) (%d)", rc);
        CHECK(agxw_g16_job_gated_features(&boot, AGXW_G16_GATE_TIMESTAMPS) == 0u,
              "G6 gates: the timestamp gate without the mode advertises nothing (T8)");
    }

    /* ---- soft faults (S1) and the fault reports (S2) ---- */
    CHECK(agxw_g16_job_soft_faults(&boot) == 1 &&
              agxw_g16_job_gated_features(&boot, AGXW_G16_GATE_SOFT_FAULTS) == AGXW_G17_FEATURE_SOFT_FAULTS,
          "G6 gates: soft faults: InitData's word at 3 and the gate: SOFT_FAULTS");
    wr32(sess.obj[AGX16_GLOBALS].cpu, AGX16_GLOBALS_SOFT_FAULTS, 0u);
    CHECK(agxw_g16_job_soft_faults(&boot) == 0 &&
              agxw_g16_job_gated_features(&boot, AGXW_G16_GATE_SOFT_FAULTS) == 0u,
          "G6 gates: soft faults: the word not 3: not advertised, gate or not");
    wr32(sess.obj[AGX16_GLOBALS].cpu, AGX16_GLOBALS_SOFT_FAULTS, AGX16_SOFT_FAULTS_ON);
    CHECK(agxw_g16_job_soft_faults(NULL) == 0 && agxw_g16_job_gated_features(NULL, 3u) == 0u &&
              agxw_g16_job_firmware_timestamps(NULL) == 0,
          "G6 gates: no boot: nothing");
    {
        const uint32_t events0 = sess.rec.fault_events;
        uint32_t saved[4], last[4];
        memcpy(saved, sess.rec.last_fault_event, sizeof saved);
        sess.rec.fault_events = 3u;
        sess.rec.last_fault_event[0] = 4u;
        sess.rec.last_fault_event[3] = 0x1234u;
        CHECK(agxw_g16_job_fault_events(&boot, last) == 3u && last[0] == 4u && last[3] == 0x1234u &&
                  agxw_g16_job_fault_events(&boot, NULL) == 3u,
              "G6 gates: the fault reports agx16 drained and the last one's words (S2)");
        sess.rec.fault_events = events0;
        memcpy(sess.rec.last_fault_event, saved, sizeof saved);
    }

    /* ---- the enable (T8): with the session idle only; the mode stays ---- */
    n = sess.c_jobs + 1u;
    rc = agxw_g17_job_submit_compute_ex(job, pay, pay_bytes, NULL, 0xa002);
    rc2 = agxw_g16_job_enable_firmware_timestamps(&boot);
    CHECK(rc == 0 && rc2 == AGXW_G17_JOB_ERR_BUSY && !sess.its_per_job,
          "G6 gates: no enable while a job is in flight: BUSY, the mode unchanged (%d)", rc2);
    fw_retire(n);
    (void)agxw_g17_job_service(job, &tag);
    rc = kmd_spin(job, &tag, &polls);
    {
        static struct agxw_g17_boot none;
        CHECK(rc == AGXW_G17_JOB_SERVICE_RETIRED && agxw_g16_job_enable_firmware_timestamps(&none) == AGXW_G17_JOB_ERR_STATE &&
                  agxw_g16_job_enable_firmware_timestamps(NULL) == AGXW_G17_JOB_ERR_STATE,
              "G6 gates: no enable without a running session: STATE");
    }
    rc = agxw_g16_job_enable_firmware_timestamps(&boot);
    CHECK(rc == 0 && sess.its_per_job && agxw_g16_job_firmware_timestamps(&boot) == 1 &&
              agxw_g16_job_timestamp_hz(&boot) == AGXW_G16_JOB_ITS_HZ,
          "G6 gates: enabled between jobs: firmware timestamps at 24 MHz, the rate the KMD converts at (%d)", rc);
    CHECK(agxw_g16_job_gated_features(&boot, AGXW_G16_GATE_TIMESTAMPS) == AGXW_G17_FEATURE_GPU_TIMESTAMPS_PUBLISHED &&
              agxw_g16_job_gated_features(&boot, AGXW_G16_GATE_TIMESTAMPS | AGXW_G16_GATE_SOFT_FAULTS) ==
                  (AGXW_G17_FEATURE_GPU_TIMESTAMPS_PUBLISHED | AGXW_G17_FEATURE_SOFT_FAULTS) &&
              agxw_g16_job_gated_features(&boot, 0u) == 0u,
          "G6 gates: the mode on: GPU_TIMESTAMPS_PUBLISHED with the gate, both with both, none without");

    /* ---- gate on: each job's own ITS (T1, T3) ---- */
    its_put64(sess.g[G_CU_ITS].cpu, 0, its_at(1u, 24u));
    its_put64(sess.g[G_CU_ITS].cpu, 8, its_at(2u, 24u));
    n = sess.c_jobs + 1u;
    p = now_us_v;
    rc = agxw_g17_job_submit_compute_ex(job, pay, pay_bytes, NULL, 0xa010);
    CHECK(rc == 0 && its_get64(sess.g[G_CU_ITS].cpu, 0) == 0u && its_get64(sess.g[G_CU_ITS].cpu, 8) == 0u,
          "G6 timestamps: each job's own start: the post cleared the ITS cells (T3) (%d)", rc);
    its_put64(sess.g[G_CU_ITS].cpu, 0, its_at(p + 10u, 24u));
    its_put64(sess.g[G_CU_ITS].cpu, 8, its_at(p + 60u, 24u));
    now_us_v += 65u;
    fw_retire(n);
    (void)agxw_g17_job_service(job, &tag);
    rc = kmd_spin(job, &tag, &polls);
    const uint32_t gen1 = job->compute_generation;
    rc2 = agxw_g17_job_read_compute_timestamps(job, gen1, &s0, &e0);
    const uint64_t first_s = s0, first_e = e0;
    CHECK(rc == AGXW_G17_JOB_SERVICE_RETIRED && rc2 == 1 && s0 == its_at(p + 10u, 24u) && e0 == its_at(p + 60u, 24u),
          "G6 timestamps: gate on: a compute's start and end are the firmware's (%llx..%llx)", (unsigned long long)s0,
          (unsigned long long)e0);
    CHECK(kmd_ns(&boot, e0) - kmd_ns(&boot, s0) == 50000u && kmd_ns(&boot, s0) != 0u,
          "G6 timestamps: the KMD converts at 24 MHz: the 50 us job is 50000 ns (%llu)",
          (unsigned long long)(kmd_ns(&boot, e0) - kmd_ns(&boot, s0)));
    now_us_v += 1000000u;
    rc = its_compute(job, pay, pay_bytes, 0xa011, 24u, 3u, 403u, &p, &r);
    const uint32_t gen2 = job->compute_generation;
    uint64_t s1 = 0, e1 = 0;
    rc2 = agxw_g17_job_read_compute_timestamps(job, gen2, &s1, &e1);
    CHECK(rc == 0 && rc2 == 1 && s1 == its_at(p + 3u, 24u) && e1 == its_at(p + 403u, 24u) &&
              kmd_ns(&boot, e1) - kmd_ns(&boot, s1) == 400000u && kmd_ns(&boot, s1) > kmd_ns(&boot, e0),
          "G6 timestamps: the next compute has its own start (not the first job's), 400 us, after the last (%d)", rc);
    rc2 = agxw_g17_job_read_compute_timestamps(job, gen1, &s0, &e0);
    CHECK(rc2 == 1 && s0 == first_s && e0 == first_e,
          "G6 timestamps: the earlier generation stays readable (G15C's last 64 kept)");
    rc = its_render(job, rp, 0xa012, 24u, run, &p, &r);
    rgen = job->generation;
    rc2 = agxw_g17_job_read_timestamps(job, rgen, &ta0, &ta1, &fs0, &fs1);
    CHECK(rc == 0 && rc2 == 1 && ta0 == its_at(p + 5u, 24u) && ta1 == its_at(p + 25u, 24u) &&
              fs0 == its_at(p + 30u, 24u) && fs1 == its_at(p + 80u, 24u),
          "G6 timestamps: gate on: a render's TA and FS pairs are the firmware's (%d, %d)", rc, rc2);
    CHECK(ta0 < ta1 && ta1 < fs0 && fs0 < fs1 && kmd_ns(&boot, ta0) > kmd_ns(&boot, e1) &&
              kmd_ns(&boot, fs1) - kmd_ns(&boot, ta0) == 75000u,
          "G6 timestamps: monotonic within the render and after the last compute; TA start to FS end 75000 ns");
    CHECK(agxw_g17_job_read_timestamps(job, rgen + 1u, &ta0, &ta1, &fs0, &fs1) == 0 &&
              agxw_g17_job_read_compute_timestamps(job, gen2 + 1u, &s0, &e0) == 0,
          "G6 timestamps: a generation that has not retired reads nothing");

    /* ---- what the firmware may get wrong (T4, T5) ---- */
    rc = its_compute(job, pay, pay_bytes, 0xa013, 0u, 0u, 20u, &p, &r);
    rc2 = agxw_g17_job_read_compute_timestamps(job, job->compute_generation, &s0, &e0);
    CHECK(rc == 0 && rc2 == 1 && s0 == 0u && e0 == 0u,
          "G6 timestamps: a job that writes no ITS reads 0, 0 (the KMD writes its no-time) (%d)", rc);
    n = sess.c_jobs + 1u;
    p = now_us_v;
    rc = agxw_g17_job_submit_compute_ex(job, pay, pay_bytes, NULL, 0xa014);
    its_put64(sess.g[G_CU_ITS].cpu, 0, its_at(p + 50u, 24u));
    its_put64(sess.g[G_CU_ITS].cpu, 8, its_at(p + 10u, 24u));
    now_us_v += 60u;
    fw_retire(n);
    (void)agxw_g17_job_service(job, &tag);
    (void)kmd_spin(job, &tag, &polls);
    rc2 = agxw_g17_job_read_compute_timestamps(job, job->compute_generation, &s0, &e0);
    CHECK(rc == 0 && rc2 == 1 && s0 == 0u && e0 == 0u, "G6 timestamps: an end before its start reads 0, 0 (%d)", rc);
    /* a render whose FS stage wrote no ITS: the post cleared its cells and nothing came */
    p = now_us_v;
    rc = agxw_g17_job_submit_ex(job, rp, 320, NULL, 0xa015, NULL);
    its_put64(sess.g[G_PS_SCENE].cpu, AGX16_SCENE_ITS, its_at(p + 5u, 24u));
    its_put64(sess.g[G_PS_SCENE].cpu, AGX16_SCENE_ITS + 8u, its_at(p + 25u, 24u));
    now_us_v += 85u;
    fw_retire_render();
    (void)agxw_g17_job_service(job, &tag);
    (void)kmd_spin(job, &tag, &polls);
    rc2 = agxw_g17_job_read_timestamps(job, job->generation, &ta0, &ta1, &fs0, &fs1);
    CHECK(rc == 0 && rc2 == 1 && ta0 == its_at(p + 5u, 24u) && ta1 == its_at(p + 25u, 24u) && fs0 == 0u && fs1 == 0u,
          "G6 timestamps: a render whose FS wrote no ITS: its TA pair, FS 0, 0 (%d)", rc);
    rc = agxw_g16_job_timestamp_calibration(job, &cal);
    CHECK(rc == 0 && cal.missing == 3u && cal.backwards == 0u && cal.samples == 3u,
          "G6 timestamps: the three jobs without a usable ITS counted missing (T4), none backwards (%u, %u, %u)",
          cal.missing, cal.backwards, cal.samples);
    /* an ITS clock that went back: a start before the last sample's end */
    n = sess.c_jobs + 1u;
    rc = agxw_g17_job_submit_compute_ex(job, pay, pay_bytes, NULL, 0xa016);
    its_put64(sess.g[G_CU_ITS].cpu, 0, its_at(1u, 24u));
    its_put64(sess.g[G_CU_ITS].cpu, 8, its_at(2u, 24u));
    now_us_v += 10u;
    fw_retire(n);
    (void)agxw_g17_job_service(job, &tag);
    (void)kmd_spin(job, &tag, &polls);
    rc2 = agxw_g16_job_timestamp_calibration(job, &cal);
    CHECK(rc == 0 && rc2 == 0 && cal.backwards == 1u && cal.samples == 4u,
          "G6 timestamps: a start before the last end counted backwards, not clamped (T5) (%u)", cal.backwards);
    /* the retirement polled on a CPU whose counter reads behind the post's (aura's per-vCPU offsets, I3) */
    n = sess.c_jobs + 1u;
    p = now_us_v;
    rc = agxw_g17_job_submit_compute_ex(job, pay, pay_bytes, NULL, 0xa017);
    its_put64(sess.g[G_CU_ITS].cpu, 0, its_at(p + 3u, 24u));
    its_put64(sess.g[G_CU_ITS].cpu, 8, its_at(p + 20u, 24u));
    now_us_v -= 1000u;
    fw_retire(n);
    (void)agxw_g17_job_service(job, &tag);
    rc2 = kmd_spin(job, &tag, &polls);
    const uint64_t behind = now_us_v;
    now_us_v = p + 30u;
    rc = rc == 0 && rc2 == AGXW_G17_JOB_SERVICE_RETIRED && behind < p ? agxw_g16_job_timestamp_calibration(job, &cal) : -1;
    CHECK(rc == 0 && cal.missing == 4u && cal.samples == 4u && cal.backwards == 1u &&
              agxw_g17_job_read_compute_timestamps(job, job->compute_generation, &s0, &e0) == 1 &&
              s0 == its_at(p + 3u, 24u) && e0 == its_at(p + 20u, 24u),
          "G6 timestamps: a counter window that reads backwards is no sample (I3); the job's ITS still read (%d)", rc);

    /* ---- the measurement (T2): seconds of jobs pin the rate ---- */
    for (uint32_t k = 0; k < 3u; k++)
    {
        now_us_v += 1000000u;
        rc = its_compute(job, pay, pay_bytes, 0xa020 + k, 24u, 3u, 40u, &p, &r);
        CHECK(rc == 0, "G6 timestamps: measured compute %u retired (%d)", k, rc);
    }
    rc = agxw_g16_job_timestamp_calibration(job, &cal);
    CHECK(rc == 0 && cal.magic == AGXW_G16_TS_CALIB_MAGIC && cal.version == AGXW_G16_TS_CALIB_VERSION &&
              cal.size == sizeof cal && cal.its_hz == AGXW_G16_JOB_ITS_HZ && cal.counter_hz == UINT64_C(1000000000) &&
              cal.samples == 7u && cal.missing == 4u && cal.updates == 2u * (cal.samples + cal.missing) &&
              cal.first.generation == gen1 && cal.first.kind == AGX16_JOB_COMPUTE &&
              cal.last.generation == job->compute_generation,
          "G6 timestamps: the record: 7 samples, 4 missing, first = the first ITS job, last = the latest (%d)", rc);
    CHECK(cal.hz_low != 0u && cal.hz_low <= AGXW_G16_JOB_ITS_HZ && cal.hz_high >= AGXW_G16_JOB_ITS_HZ &&
              cal.hz_high - cal.hz_low < AGXW_G16_JOB_ITS_HZ / 1000u && cal.outside == 0u,
          "G6 timestamps: the bounds hold 24 MHz within 0.1 %% (%llu .. %llu), no job outside its window",
          (unsigned long long)cal.hz_low, (unsigned long long)cal.hz_high);
    /* 20 minutes on: ITS ticks times the counter's rate pass 2^64, the exact 128-bit path */
    now_us_v += UINT64_C(1200000000);
    rc = its_compute(job, pay, pay_bytes, 0xa023, 24u, 3u, 40u, &p, &r);
    rc2 = agxw_g16_job_timestamp_calibration(job, &cal);
    CHECK(rc == 0 && rc2 == 0 && cal.samples == 8u &&
              (cal.last.its_end - cal.first.its_start) > UINT64_MAX / cal.counter_hz &&
              cal.hz_low <= AGXW_G16_JOB_ITS_HZ && cal.hz_high >= AGXW_G16_JOB_ITS_HZ &&
              cal.hz_high - cal.hz_low < 50u,
          "G6 timestamps: 20 minutes of jobs: 24 MHz within %llu .. %llu (products past 2^64, exact)",
          (unsigned long long)cal.hz_low, (unsigned long long)cal.hz_high);
    CHECK(cal.max_its_span == 400u * 24u && cal.max_cpu_span >= 400u * 1000u,
          "G6 timestamps: the longest job (400 us) and its counter window kept");
    {
        /* the record as the KMD persists it, for targets/j715/tools/decode-j715-tscalib.py */
        const uint8_t *b = (const uint8_t *)&cal;
        printf("     AgxwJ715TsCalib = ");
        for (size_t i = 0; i < sizeof cal; i++)
            printf("%02x", b[i]);
        printf("\n");
    }
    CHECK(!job->faulted && !boot.faulted && stops == stops0, "G6 timestamps: nothing faulted, no ASC stop");

    /* ---- a firmware whose ITS runs at 25 MHz: 24 MHz outside the bounds, long jobs outside their windows ---- */
    {
        static struct agxw_g17_boot boot8;
        static struct agxw_g17_job job8;
        rc = agxw_g17_boot_run(&boot8, bops, cfg);
        boot8.config.counter_hz = UINT64_C(1000000000);
        rc |= agxw_g17_job_open_compute(&job8, &boot8, jops, NULL, jvm, pay, pay_bytes);
        CHECK(rc == 0 && job8.published && agxw_g16_job_firmware_timestamps(&boot8) == 1,
              "G6 timestamps: another job on the session (the mode is the session's) (%d)", rc);
        for (uint32_t k = 0; k < 2u; k++)
        {
            now_us_v += 1000000u;
            rc = its_compute(&job8, pay, pay_bytes, 0xa030 + k, 25u, 0u, 10000u, &p, &r);
            CHECK(rc == 0, "G6 timestamps: a 10 ms job at 25 MHz retired (%d)", rc);
        }
        rc = agxw_g16_job_timestamp_calibration(&job8, &cal);
        CHECK(rc == 0 && cal.samples == 2u && cal.hz_low > AGXW_G16_JOB_ITS_HZ && cal.hz_high >= cal.hz_low &&
                  cal.outside == 2u,
              "G6 timestamps: a 25 MHz ITS: 24 MHz below the bounds (%llu .. %llu), both 10 ms jobs outside their "
              "windows (%u)", (unsigned long long)cal.hz_low, (unsigned long long)cal.hz_high, cal.outside);
    }

    /* the rest of the suite as before G6 part 2: the mode off (the test's own reset), the counter at 24 per us */
    sess.its_per_job = false;
    ctr_per_us = 24u;
    boot.config.counter_hz = UINT64_C(24000000);
}

static void recovery_tests(struct agxw_g17_job *job, const uint8_t *pay, size_t pay_bytes,
                           const uint8_t *rp)
{
    static const uint32_t two_zero[2] = {2u, 0u};
    uint64_t tag = 0;
    uint32_t polls = 0;
    int rc;

    sess.recover = true; /* as AgxwJ715BootRender sets it after the carrier job */
    sess.ready = true;   /* as agx16_session_ready leaves it (the fake has no firmware to boot) */
    fwr_reset();
    memset(&diag, 0, sizeof diag);
    const int stops0 = stops;
    const uint8_t gen0 = sess.binding_generation ? sess.binding_generation : 1u;
    const uint32_t halts0 = boot.recovery.halts, log0 = boot.recovery_log.count;
    CHECK(agx16_session_set_pstate(&sess, 5) == 0 && selectors_are(500), "recovery: S5 before the halt");

    /* ---- a compute halts (the 2026-12-03 GMMU fault's shape) ---- */
    const uint32_t n = sess.c_jobs + 1u;
    rc = agxw_g17_job_submit_compute_ex(job, pay, pay_bytes, NULL, 0x8000);
    CHECK(rc == 0, "recovery: a compute posted (%d)", rc);
    const uint32_t gen_cp = job->compute_submitted_generation;
    fwr.halt = 1;
    fw_run(500);
    rc = agxw_g17_job_service(job, &tag);
    CHECK(rc == AGXW_G17_JOB_ERR_FIRMWARE && !job->faulted && !boot.faulted && boot.running && sess.ready &&
              sess.job.kind == AGX16_JOB_COMPUTE && job->inflight_generation == gen_cp,
          "recovery: a halt is reported FIRMWARE with the job in flight and nothing faulted (%d)", rc);
    CHECK(agxw_g16_boot_phase(&boot) == 1u && agxw_g16_boot_halted(&boot) == 1 &&
              agxw_g17_job_retirement_proven(job) == 0,
          "recovery: the boot sees the halt; nothing retired");
    events_reset();
    rc = agxw_g17_job_recover(job);
    CHECK(rc == 0, "recovery: agxw_g17_job_recover recovers the compute in place (%d)", rc);
    CHECK(host_wrote_is(two_zero, 2u) && fd_phase() == 0u,
          "recovery: phase 1 -> host 2 -> firmware 3 -> host 0 (host wrote %u values)", fwr.n_host);
    CHECK(n_events == 0u && stops == stops0 && boot.running && !boot.faulted && sess.ready && selectors_are(500),
          "recovery: no loss: no S1, no ASC stop, the boot running (%s)", events);
    CHECK(job->inflight_generation == 0u && job->inflight_count == 0u && !job->faulted && job->needs_command &&
              job->compute_generation == gen_cp && agxw_g17_job_compute_generation_retired_proven(job, gen_cp) == 1 &&
              agxw_g17_job_retirement_proven(job) == 1,
          "recovery: the aborted generation counts as done, nothing in flight, the next submit needs its command");
    CHECK(sess.c_jobs == n && sess.binding_generation == (uint8_t)(gen0 + 1u),
          "recovery: agx16 ended the job with its ordinal (%u) and started a new binding epoch (%u -> %u)",
          sess.c_jobs, gen0, sess.binding_generation);
    CHECK(boot.recovery.halts == halts0 + 1u && boot.recovery.completed >= 1u && boot.recovery.pending == 0u &&
              boot.recovery.generation == 0x2au,
          "recovery: AgxwG17Recovery: one halt answered, generation 0x2a");
    {
        const struct agxw_g17_recovery_event *e = agxw_g17_boot_recovery_event(&boot);
        CHECK(boot.recovery_log.count == log0 + 1u && e != NULL && e->kind == AGXW_G17_RECOVERY_EVENT_HALT &&
                  e->fault_info == UINT64_C(0x81690a2311) && (e->fault_address << 6) == UINT64_C(0x10000000480) &&
                  e->halt.slot_word == 3u && e->halt.slots_walked == 8u && e->halt.slot_mask == 0x8u &&
                  e->blamed == 3u && e->computes == 1u && e->newest[1] == n && e->generation == 0x2au,
              "recovery: AgxwG17RecoveryLog: the fault bank (3), its status and address, the snapshot entry naming the job");
        CHECK(agxw_g16_boot_fault_va(&boot) == UINT64_C(0x10000000480) && bank_sel == 5u && bank_sel_writes == 9u,
              "recovery: the fault VA 0x10000000480 for the KMD's context fault; the bank selector restored");
    }
    CHECK(diag.magic == AGXW_G15_RECOVER_DIAG_MAGIC && diag.attempts == 1u && diag.succeeded == 1u &&
              diag.fail_step == AGXW_G15_RECOVER_OK && diag.entry_compute_inflight == 1u &&
              diag.boot_recoveries_ok >= 1u && diag.further_halts == 0u,
          "recovery: AgxwG15RecoverDiag: one attempt, succeeded, a compute in flight at entry");
    /* the next compute: the next ordinal, the unit installed again, retired in the same boot */
    rc = agxw_g17_job_submit_compute_ex(job, pay, pay_bytes, NULL, 0x8001);
    CHECK(rc == 0 && sess.job.n == n + 1u &&
              agx16_get32(sess.g[G_CU_UMA_PAGE].cpu, AGX16_UMA_COMPLETED) == n,
          "recovery: the next compute posts as job %u with the unit installed again (UMA completed %u) (%d)",
          n + 1u, agx16_get32(sess.g[G_CU_UMA_PAGE].cpu, AGX16_UMA_COMPLETED), rc);
    fw_retire(n + 1u);
    (void)agxw_g17_job_service(job, &tag);
    rc = kmd_spin(job, &tag, &polls);
    CHECK(rc == AGXW_G17_JOB_SERVICE_RETIRED && tag == 0x8001, "recovery: the next compute retires in the same boot (%d)", rc);

    /* ---- the faulting bank selected already, its status cleared by a read: the record keeps the read
     * agx16 took before its scan ---- */
    rc = agxw_g17_job_submit_compute_ex(job, pay, pay_bytes, NULL, 0x8010);
    CHECK(rc == 0, "recovery (clear on read): a compute posted (%d)", rc);
    fwr.halt = 1;
    fw_run(500);
    bank_sel = 3;
    bank_clear_on_read = 1;
    rc = agxw_g17_job_service(job, &tag);
    CHECK(rc == AGXW_G17_JOB_ERR_FIRMWARE && !job->faulted, "recovery (clear on read): halted (%d)", rc);
    rc = agxw_g17_job_recover(job);
    {
        const struct agxw_g17_recovery_event *e = agxw_g17_boot_recovery_event(&boot);
        CHECK(rc == 0 && e != NULL && e->fault_info == UINT64_C(0x81690a2311) &&
                  (e->fault_address << 6) == UINT64_C(0x10000000480) && e->halt.slot_word == 3u &&
                  (e->halt.slot_mask & 0x8u) != 0u && sess.rec.fault_status[3] == 0u &&
                  agxw_g16_boot_fault_va(&boot) == UINT64_C(0x10000000480) && bank_sel == 3u,
              "recovery (clear on read): bank 3's status and address from the read before the scan, whose own read "
              "found it cleared (%d)", rc);
    }
    bank_clear_on_read = 0;
    bank_sel = 5;
    {
        const uint32_t n2 = sess.c_jobs + 1u;
        rc = agxw_g17_job_submit_compute_ex(job, pay, pay_bytes, NULL, 0x8011);
        fw_retire(n2);
        (void)agxw_g17_job_service(job, &tag);
        rc = kmd_spin(job, &tag, &polls);
        CHECK(rc == AGXW_G17_JOB_SERVICE_RETIRED && tag == 0x8011, "recovery (clear on read): the next compute retires (%d)", rc);
    }

    /* ---- a render halts before its TA stage ends ---- */
    rc = agxw_g17_job_submit_ex(job, rp, 320, NULL, 0x8100, NULL);
    CHECK(rc == 0 && sess.job.kind == AGX16_JOB_RENDER, "recovery: a render posted (%d)", rc);
    const uint64_t tpc = sess.job.tpc_dirty;
    memset(sess.g[G_PS_TPC].cpu, 0xcc, (size_t)tpc);
    fwr.halt = 1;
    fw_run(500);
    rc = agxw_g17_job_service(job, &tag);
    CHECK(rc == AGXW_G17_JOB_ERR_FIRMWARE && !job->faulted, "recovery: the render's halt (%d)", rc);
    fwr.tpc_check = tpc;
    rc = agxw_g17_job_recover(job);
    fwr.tpc_check = 0u;
    {
        int zero = 1;
        for (uint64_t i = 0; i < tpc; i++)
            zero &= sess.g[G_PS_TPC].cpu[i] == 0u;
        CHECK(rc == 0 && tpc != 0u && zero && sess.rec.tpc_cleared == tpc && sess.rec.ta_unfinished == 1u &&
                  diag.entry_render_inflight == 1u,
              "recovery: the render recovered, its %llu TPC bytes cleared (%d)", (unsigned long long)tpc, rc);
        /* the resync scrubs the TPC too: only the bytes at the answer itself show the clear before it */
        CHECK(fwr.tpc_at_2 == 1, "recovery: the TPC bytes read zero when the host wrote its 2 (%d)", fwr.tpc_at_2);
    }
    {
        const uint32_t ta_w = agx16_get32(sess.g[G_TA_QSTATE].cpu, AGX16_QSTATE_WRITE);
        const uint32_t rn = sess.r_draws;
        rc = agxw_g17_job_submit_ex(job, rp, 320, NULL, 0x8101, NULL);
        CHECK(rc == 0 && sess.job.target == agx16_stamp(rn + 1u) && sess.job.ta_head == (ta_w + 2u) % AGX16_QUEUE_CAP &&
                  agx16_get32(sess.g[G_TA_RING].cpu, 8u * ta_w) ==
                      (uint32_t)(sess.g[G_PB_CACHED].va + AGX16_PB_INITBM_OFF) &&
                  !sess.job.first,
              "recovery: the next render installs the unit again: an InitBM, then its TA work; the next stamp (%d)", rc);
        fw_retire_render();
        (void)agxw_g17_job_service(job, &tag);
        rc = kmd_spin(job, &tag, &polls);
        CHECK(rc == AGXW_G17_JOB_SERVICE_RETIRED && tag == 0x8101, "recovery: the next render retires (%d)", rc);
    }

    /* ---- G6: a layered render whose TPC runs into its chunks halts before its TA stage ends ---- */
    {
        static uint8_t lp[528];
        struct agx16_cmd_render lc;
        render_command(lp, UINT64_C(0x200000000) + 0x100u);
        memcpy(&lc, lp, sizeof lc);
        lc.width_px = 2048u;
        lc.height_px = 2048u;
        lc.layers = 64u;
        lc.utile_width_px = 16u;
        lc.utile_height_px = 16u;
        memcpy(lp, &lc, sizeof lc);
        rc = agxw_g17_job_prepare_graphics_ex(job, lp, 320, NULL);
        rc |= agxw_g17_job_submit_ex(job, lp, 320, NULL, 0x8150, NULL);
        const uint64_t ltpc = sess.job.tpc_dirty;
        tpc_fill(ltpc, 0xcc);
        fwr.halt = 1;
        fw_run(500);
        const int halted = agxw_g17_job_service(job, &tag);
        fwr.tpc_check = ltpc;
        const int rr = agxw_g17_job_recover(job);
        fwr.tpc_check = 0u;
        CHECK(rc == 0 && halted == AGXW_G17_JOB_ERR_FIRMWARE && rr == 0 && ltpc == UINT64_C(8) << 20 &&
                  fwr.tpc_at_2 == 1 && sess.rec.tpc_cleared == ltpc && tpc_zero(ltpc),
              "recovery (G6): a 64-layer render's 8 MiB of TPC, its two chunks included, cleared before the answer "
              "(%d, %d, %d)", rc, halted, rr);
        rc = agxw_g17_job_submit_ex(job, rp, 320, NULL, 0x8151, NULL);
        fw_retire_render();
        (void)agxw_g17_job_service(job, &tag);
        const int next = kmd_spin(job, &tag, &polls);
        CHECK(rc == 0 && next == AGXW_G17_JOB_SERVICE_RETIRED && tag == 0x8151,
              "recovery (G6): the next render retires (%d, %d)", rc, next);
    }

    /* ---- further halts while the job layer drains ---- */
    rc = agxw_g17_job_submit_compute_ex(job, pay, pay_bytes, NULL, 0x8200);
    fwr.halt = 1;
    fwr.further = 2;
    fw_run(500);
    rc = agxw_g17_job_service(job, &tag);
    const uint32_t halts1 = boot.recovery.halts;
    rc = agxw_g17_job_recover(job);
    CHECK(rc == 0 && diag.further_halts == 2u && boot.recovery.halts == halts1 + 3u,
          "recovery: two further halts answered while draining (%d, %u)", rc, diag.further_halts);
    const uint32_t nn = sess.c_jobs + 1u;
    rc = agxw_g17_job_submit_compute_ex(job, pay, pay_bytes, NULL, 0x8201);
    fw_retire(nn);
    (void)agxw_g17_job_service(job, &tag);
    rc = kmd_spin(job, &tag, &polls);
    CHECK(rc == AGXW_G17_JOB_SERVICE_RETIRED && tag == 0x8201, "recovery: a compute after them retires (%d)", rc);

    /* ---- a halt with nothing in flight: the boot poll reports it, the boot hook answers it ---- */
    fwr.idle_halt = 1;
    fw_run(200);
    rc = agxw_g17_boot_poll(&boot);
    CHECK(rc == AGXW_G17_BOOT_ERR_REPORT && boot.recovery.pending == 1u,
          "recovery: an idle halt: the boot poll reports it (%d)", rc);
    const uint32_t halts2 = boot.recovery.halts;
    rc = agxw_g16_boot_recover(&boot, 0, NULL, NULL);
    CHECK(rc == 0 && boot.recovery.pending == 0u && boot.recovery.halts == halts2 + 1u && fd_phase() == 0u &&
              agxw_g17_boot_poll(&boot) == 0,
          "recovery: the boot hook answers an idle halt; the poll is quiet again (%d)", rc);

    /* ---- a phantom: nothing in flight, phase 0 for 50 ms ---- */
    {
        const unsigned host0 = fwr.n_host;
        const uint32_t ok0 = diag.boot_recoveries_ok, logn = boot.recovery_log.count;
        const uint64_t t0 = now_us_v;
        rc = agxw_g16_boot_recover(&boot, 0, NULL, NULL);
        CHECK(rc == 0 && now_us_v - t0 >= 50000u && fwr.n_host == host0 && diag.boot_recoveries_ok == ok0 + 1u &&
                  boot.recovery_log.count == logn,
              "recovery: a phantom (phase 0 for 50 ms) answers nothing and logs no halt (%d)", rc);
    }
    CHECK(stops == stops0 && !boot.faulted && sess.ready, "recovery: no loss in any of them");
    CHECK(agx16_session_set_pstate(&sess, 1) == 0, "recovery: S1 again");
}

/* The session as a fresh boot finds it: ready, recovery set, every pipe idle at its ordinal. */
static void session_idle(void)
{
    static const int q[3] = {G_TA_QSTATE, G_FS_QSTATE, G_C_QSTATE};
    static const int ch[3] = {AGX16_CH_TA, AGX16_CH_FS, AGX16_CH_COMPUTE};
    sess.ready = true;
    sess.recover = true;
    sess.job.kind = 0;
    fd_put_phase(0);
    for (int i = 0; i < 3; i++) {
        uint32_t w;
        memcpy(&w, sess.g[q[i]].cpu + AGX16_QSTATE_WRITE, 4);
        memcpy(sess.g[q[i]].cpu + AGX16_QSTATE_READ, &w, 4);
        memcpy(sess.chan_state[ch[i]].cpu + AGX16_STATE_READ, &sess.producer[ch[i]], 4);
        memcpy(sess.chan_state[ch[i]].cpu + AGX16_STATE_COMPLETION, &sess.producer[ch[i]], 4);
    }
    /* the compute ordinal where the queue stands (a job a loss dropped advanced the queue alone) */
    {
        const uint32_t w = agx16_get32(sess.g[G_C_QSTATE].cpu, AGX16_QSTATE_WRITE);
        sess.c_jobs = sess.c_jobs - sess.c_jobs % AGX16_QUEUE_CAP + w;
    }
    wr32(sess.g[G_C_USER_STAMP].cpu, 0, agx16_stamp(sess.c_jobs));
    wr32(sess.g[G_C_FW_STAMP].cpu, 0, agx16_stamp(sess.c_jobs));
    fwr_reset();
}

/* Recoveries that fail, each on a boot of its own: the KMD's fail-stop is the loss it always was. */
static void recovery_loss_tests(const struct agxw_g17_boot_ops *bops, const struct agxw_g17_boot_config *cfg,
                                const struct agxw_g17_job_ops *jops, const struct agxw_g17_job_vm *jvm,
                                const uint8_t *pay, size_t pay_bytes)
{
    static struct agxw_g17_boot rb[6];
    static struct agxw_g17_job rj[6];
    static const char *const what[6] = {"no phase 1 within 1 s", "the generation changed", "queues that never drain",
                                        "recovery off: a halt",
                                        "further halts without end, each answered in 120 ms, the next at once",
                                        "a further halt every 300 ms with queues that never drain"};
    uint64_t tag = 0;
    for (int k = 0; k < 6; k++) {
        session_idle();
        int rc = agxw_g17_boot_run(&rb[k], bops, cfg);
        rc |= agxw_g17_boot_replace_context(&rb[k], jvm->context, jvm->ttb0, jvm->ttb1);
        rc |= agxw_g17_job_open_compute(&rj[k], &rb[k], jops, NULL, jvm, pay, pay_bytes);
        CHECK(rc == 0 && rj[k].published, "recovery loss %d: a boot and a job (%d)", k, rc);
        memset(&diag, 0, sizeof diag);
        CHECK(agx16_session_set_pstate(&sess, 9) == 0 && selectors_are(900), "recovery loss %d: S9", k);
        rc = agxw_g17_job_submit_compute_ex(&rj[k], pay, pay_bytes, NULL, 0x9000u + (uint64_t)k);
        CHECK(rc == 0 && sess.job.kind == AGX16_JOB_COMPUTE, "recovery loss %d: a compute posted (%d)", k, rc);
        if (k == 0) {
            /* the firmware never halts the job: the KMD's TDR path asks for a recovery anyway */
            events_reset();
            rc = agxw_g17_job_recover(&rj[k]);
            CHECK(rc == AGXW_G17_JOB_ERR_FIRMWARE && diag.fail_step == AGXW_G15_RECOVER_HANDSHAKE &&
                      diag.fail_status == AGXW_G17_BOOT_ERR_TIMEOUT && !sess.ready && selectors_are(100),
                  "recovery loss: %s: recover fails (TIMEOUT at the handshake), agx16 published S1 (%d)", what[k], rc);
        } else if (k != 3) {
            fwr.halt = 1;
            if (k == 1) {
                fwr.gen_change = 1;
            } else if (k == 2) {
                fwr.no_consume = 1;
            } else if (k == 4) {
                fwr.further = 40;
                fwr.rehalt_now = 1;
                fwr.ack_us = 120000u;
            } else {
                fwr.further = 40;
                fwr.rehalt_after = 300000u;
                fwr.no_consume = 1;
            }
            fw_run(500);
            rc = agxw_g17_job_service(&rj[k], &tag);
            CHECK(rc == AGXW_G17_JOB_ERR_FIRMWARE && !rj[k].faulted, "recovery loss %d: halted (%d)", k, rc);
            events_reset();
            const uint64_t t0 = now_us_v;
            rc = agxw_g17_job_recover(&rj[k]);
            const unsigned long long took = (unsigned long long)(now_us_v - t0);
            if (k == 1)
                CHECK(rc == AGXW_G17_JOB_ERR_FIRMWARE && diag.fail_step == AGXW_G15_RECOVER_HANDSHAKE &&
                          diag.fail_status == AGXW_G17_BOOT_ERR_PROTOCOL && !sess.ready && selectors_are(100) &&
                          rb[k].recovery.failed == 1u,
                      "recovery loss: %s: recover fails (PROTOCOL at the handshake), S1 (%d)", what[k], rc);
            else if (k == 2)
                CHECK(rc == AGXW_G17_JOB_ERR_TIMEOUT && diag.fail_step == AGXW_G15_RECOVER_DRAIN_WINDOW &&
                          took >= AGXW_G16_JOB_RECOVER_WINDOW_US && took < AGXW_G16_JOB_RECOVER_WINDOW_US + 10000u,
                      "recovery loss: %s: recover fails at the 500 ms drain window after the handshake (%d, %llu us)",
                      what[k], rc, took);
            else if (k == 4)
                /* the budget ran out in agx16's answer to the last halt (cut to what was left): agx16's loss */
                CHECK(rc == AGXW_G17_JOB_ERR_TIMEOUT && diag.fail_step == AGXW_G15_RECOVER_TOTAL_BUDGET &&
                          took <= AGXW_G16_JOB_RECOVER_TOTAL_US + 1000u && diag.further_halts >= 2u &&
                          diag.further_halts < AGXW_G16_JOB_RECOVER_MAX_HALTS && rb[k].recovery.last_error == -104 &&
                          !sess.ready && selectors_are(100),
                      "recovery loss: %s: recover fails at the 1.5 s total, within 1.5 s (%d, %llu us, %u further halts)",
                      what[k], rc, took, diag.further_halts);
            else
                /* no window runs out (each halt opens a new one): the job layer's total check ends it */
                CHECK(rc == AGXW_G17_JOB_ERR_TIMEOUT && diag.fail_step == AGXW_G15_RECOVER_TOTAL_BUDGET &&
                          took >= AGXW_G16_JOB_RECOVER_TOTAL_US && took <= AGXW_G16_JOB_RECOVER_TOTAL_US + 1000u &&
                          diag.further_halts >= 3u,
                      "recovery loss: %s: recover fails at the 1.5 s total (%d, %llu us, %u further halts)",
                      what[k], rc, took, diag.further_halts);
        } else {
            sess.recover = false; /* the session never allowed a recovery: as before G4 */
            fwr.halt = 1;
            fw_run(500);
            events_reset();
            rc = agxw_g17_job_service(&rj[k], &tag);
            CHECK(rc == AGXW_G17_JOB_ERR_FIRMWARE && rj[k].faulted && rb[k].faulted && strcmp(events, "LS") == 0 &&
                      selectors_are(100),
                  "recovery loss: %s with recovery off is the loss it always was: S1 before the ASC stop (%d, %s)",
                  what[k], rc, events);
            continue;
        }
        if (agx16_session_set_pstate(&sess, 9) != 0) {}
        events_reset();
        if (k == 1) {
            /* no fail-stop from the KMD: agx16 dropped the job, so the next service is the loss */
            rc = agxw_g17_job_service(&rj[k], &tag);
            CHECK(rc == AGXW_G17_JOB_ERR_FIRMWARE && rj[k].faulted && rb[k].faulted && strcmp(events, "LS") == 0 &&
                      selectors_are(100),
                  "recovery loss: %s: the job agx16 dropped is a loss at the next service, S1 before the ASC stop (%d, %s)",
                  what[k], rc, events);
            continue;
        }
        /* the KMD's answer to a failed recovery (AgxwG17rV27JobFailStop) */
        agxw_g16_job_fail_stop(&rj[k], AGXW_G17_JOB_ERR_FIRMWARE, 0u);
        CHECK(rj[k].faulted && rb[k].faulted && strcmp(events, "LS") == 0 && selectors_are(100) &&
                  agxw_g17_job_service(&rj[k], &tag) < 0,
              "recovery loss: %s: the fail-stop publishes S1 before the ASC stop; the job stays failed (%s)", what[k], events);
    }
}

int main(void)
{
    ram = aligned_alloc(0x4000, RAM_BYTES);
    if (!ram) return 2;
    memset(ram, 0, RAM_BYTES);

    /* agx16 session as J715Run prepares it */
    sess.ops = &pops;
    sess.r.asc = 0x302600000ull; sess.r.sgx = 0x300000000ull;
    sess.render = true; sess.pb_heap_blocks = 64;
    /* G6: as J715Run sets it */
    sess.room.max_layers = AGX16_MAX_LAYERS;
    sess.room.grow[AGX16_SPAN_TPC] = AGX16_GROW_TPC_MAX;
    sess.room.grow[AGX16_SPAN_TILEMAP] = AGX16_GROW_TILEMAP_MAX;
    sess.room.grow[AGX16_SPAN_PB] = AGX16_GROW_PB_MAX;
    sess.room.partial_zs_store = true;
    {
        static const uint32_t core_mhz[16] = {0, 338, 618, 796, 836, 928, 952, 1056, 1053, 1170, 1152, 1278, 1204, 1338, 1326, 1470};
        static const uint32_t core_mv[16] = {125, 635, 645, 680, 725, 725, 785, 785, 845, 845, 885, 885, 930, 930, 1005, 1005};
        static const uint32_t sram_mv[16] = {780, 780, 780, 780, 780, 780, 785, 785, 845, 845, 885, 885, 930, 930, 1005, 1005};
        CHECK(agx16_perf_from_states(core_mhz, core_mv, core_mhz, sram_mv, &sess.perf) == 0, "perf tables");
        sess.power_sample_clks = 200000;
    }
    int rc = agx16_session_prepare(&sess, NULL);
    CHECK(rc == 0, "agx16_session_prepare (render) rc %d", rc);
    /* the boot-time no-launch job (n = 1) retired */
    sess.c_jobs = 1; sess.producer[AGX16_CH_COMPUTE] = 1;
    wr32(sess.g[G_C_QSTATE].cpu, AGX16_QSTATE_READ, 1); wr32(sess.g[G_C_QSTATE].cpu, AGX16_QSTATE_WRITE, 1);
    wr32(sess.chan_state[AGX16_CH_COMPUTE].cpu, AGX16_STATE_READ, 1);
    sess.settle_us = AGXW_G16_JOB_SETTLE_US; sess.poll_us = 20; /* as AgxwJ715BootRender sets them */

    /* boot */
    struct agxw_g17_boot_config cfg;
    struct agxw_g17_boot_ops bops;
    memset(&cfg, 0, sizeof cfg); memset(&bops, 0, sizeof bops);
    cfg.regions[AGXW_G17_REGION_HANDOFF].cpu = handoff_buf; cfg.regions[AGXW_G17_REGION_HANDOFF].size = 0x4000;
    cfg.regions[AGXW_G17_REGION_TTBS].cpu = ttbat_buf; cfg.regions[AGXW_G17_REGION_TTBS].size = 0x4000;
    cfg.counter_hz = 24000000; cfg.g16 = &backend;
    bops.read32 = o_r32; bops.write32 = o_w32; bops.read64 = o_r64; bops.write64 = o_w64;
    bops.sleep_us = o_us; bops.stall_us = o_us; bops.counter = o_ctr; bops.barrier = o_bar;
    bops.tlbi_all = o_tlbi; bops.tlbi_asid = o_tlbi_asid;
    rc = agxw_g17_boot_run(&boot, &bops, &cfg);
    CHECK(rc == 0 && boot.running, "boot run rc %d running %u", rc, boot.running);

    /* VM A, published at TTBAT[5] as the KMD's shared context does */
    static struct vmx A, B;
    vm_make(&A); vm_make(&B);
    uint64_t ttbA = A.root | 1 | (UINT64_C(5) << 48), ttbB = B.root | 1 | (UINT64_C(5) << 48);
    rc = agxw_g17_boot_publish_context(&boot, 5, ttbA, 0);
    CHECK(rc == 0, "publish TTBAT[5] = A rc %d", rc);
    uint8_t *streamA; client_page(&A, UINT64_C(0x200000000), &streamA);
    uint8_t *streamB; client_page(&B, UINT64_C(0x300000000), &streamB);

    static struct agxw_g17_job job; /* ExAllocatePool2: zeroed */
    struct agxw_g17_job_ops jops;
    memset(&jops, 0, sizeof jops);
    jops.allocate = NULL;
    /* the KMD's allocate: exactly bytes, contiguous */
    extern int harness_alloc(void *, uint32_t, uint64_t, struct agxw_g17_job_memory *);
    jops.allocate = harness_alloc;
    struct agxw_g17_job_vm jvm = {&A.m, 5, ttbA, 0};
    uint8_t pay[AGXW_G17_UAPI_COMPUTE_SIZE];
    compute_payload(pay, UINT64_C(0x200000000), UINT64_C(0x200000000) + 0x30);

    rc = agxw_g17_job_open_compute(&job, &boot, &jops, NULL, &jvm, pay, sizeof pay);
    CHECK(rc == 0 && job.published && job.g16 != NULL, "open_compute rc %d published %u", rc, job.published);
    CHECK((boot.job_contexts & (UINT64_C(1) << 5)) != 0, "job_contexts has 5");
    uint32_t cnt = 0;
    CHECK(kmd_census_ok(&job, &A, &cnt), "KMD collect + vm_objects_check accept the census in A (%u records)", cnt);
    CHECK(agxw_g17_job_retirement_proven(&job) == 1 && agxw_g17_job_handoff_ready(&job) == 1, "idle job: retirement proven");

    rc = agxw_g17_job_check_compute_vm(&job, &A.m, pay, sizeof pay);
    CHECK(rc == 0, "check_compute_vm(A) rc %d", rc);
    /* a stream in the driver range is refused */
    uint8_t bad[AGXW_G17_UAPI_COMPUTE_SIZE];
    compute_payload(bad, UINT64_C(0x7040000000), UINT64_C(0x7040000000) + 0x30);
    rc = agxw_g17_job_check_compute_vm(&job, &A.m, bad, sizeof bad);
    CHECK(rc == AGXW_G17_JOB_ERR_TRANSLATE, "stream in the driver range refused (%d)", rc);
    /* VM B's stream is not mapped in A */
    uint8_t pb[AGXW_G17_UAPI_COMPUTE_SIZE];
    compute_payload(pb, UINT64_C(0x300000000), UINT64_C(0x300000000) + 0x30);
    rc = agxw_g17_job_check_compute_vm(&job, &A.m, pb, sizeof pb);
    CHECK(rc == AGXW_G17_JOB_ERR_TRANSLATE, "B's stream refused against A (%d)", rc);

    /* submit + service */
    rc = agxw_g17_job_submit_compute_ex(&job, pay, sizeof pay, NULL, 0x1234);
    CHECK(rc == 0, "submit_compute rc %d", rc);
    CHECK(job.compute_submitted_generation == 1 && job.inflight_count == 1 && job.inflight_phase == AGXW_G17_JOB_PHASE_COMPUTE,
          "after submit: gen %u count %u phase %u", job.compute_submitted_generation, job.inflight_count, job.inflight_phase);
    CHECK(agxw_g17_job_retirement_proven(&job) == 0, "in flight: retirement not proven");
    CHECK(agxw_g17_job_can_pipeline_compute(&job) == 0, "no pipelining");
    rc = agxw_g17_job_submit_compute_ex(&job, pay, sizeof pay, NULL, 0x1235);
    CHECK(rc == AGXW_G17_JOB_ERR_BUSY, "second submit while in flight: BUSY (%d)", rc);
    uint64_t tag = 0;
    rc = agxw_g17_job_service(&job, &tag);
    CHECK(rc == AGXW_G17_JOB_SERVICE_PENDING, "service pending (%d)", rc);
    fw_retire(2);
    rc = agxw_g17_job_service(&job, &tag);
    CHECK(rc == AGXW_G17_JOB_SERVICE_PENDING, "service settling (%d)", rc);
    now_us_v += 200;
    rc = agxw_g17_job_service(&job, &tag);
    CHECK(rc == AGXW_G17_JOB_SERVICE_RETIRED && tag == 0x1234, "service retired (%d) tag 0x%llx", rc, (unsigned long long)tag);
    CHECK(agxw_g17_job_retirement_proven(&job) == 1, "retirement proven after the last retirement");
    CHECK(agxw_g17_job_compute_generation_retired_proven(&job, 1) == 1, "generation 1 retired proven");
    uint64_t cs = 0, ce = 0;
    CHECK(agxw_g17_job_read_compute_timestamps(&job, 1, &cs, &ce) == 1, "timestamps %llu..%llu", (unsigned long long)cs, (unsigned long long)ce);
    rc = agxw_g17_job_service(&job, &tag);
    CHECK(rc == AGXW_G17_JOB_SERVICE_IDLE, "idle after (%d)", rc);

    /* hand-off to B (slow path): retract, rebind NO_SCRUB|ALLOW_ALIASED, publish */
    rc = agxw_g17_boot_redirect_context(&boot, 5, A.empty | 1 | (UINT64_C(5) << 48), 0);
    CHECK(rc == 0, "retract A rc %d", rc);
    struct agxw_g17_job_vm jvmB = {&B.m, 5, ttbB, 0};
    const uint8_t gen_before = sess.binding_generation ? sess.binding_generation : 1u;
    rc = agxw_g17_job_handoff(&job, &jvmB);
    CHECK(rc == 0, "handoff to B rc %d detail 0x%llx", rc, (unsigned long long)job.handoff_detail);
    CHECK(sess.binding_generation == (uint8_t)(gen_before + 1u),
          "new roots: binding generation %u -> %u", gen_before, sess.binding_generation);
    {
        /* attachments: client memory is taken, the driver range and a zero size are refused */
        struct { uint64_t pointer, size; uint32_t pad, flags; } a[2] = {{UINT64_C(0x300000000), 0x4000, 0, 0},
                                                                         {UINT64_C(0x7041000000), 0x4000, 0, 0}};
        rc = agxw_g17_job_set_attachments(&job, NULL, 0, NULL, 0, &a[0], 1);
        CHECK(rc == 0, "a compute attachment in client memory taken (%d)", rc);
        rc = agxw_g17_job_set_attachments(&job, NULL, 0, NULL, 0, &a[1], 1);
        CHECK(rc == AGXW_G17_JOB_ERR_TRANSLATE, "an attachment in the driver range refused (%d)", rc);
        a[0].size = 0;
        rc = agxw_g17_job_set_attachments(&job, &a[0], 1, NULL, 0, NULL, 0);
        CHECK(rc == AGXW_G17_JOB_ERR_TRANSLATE, "a zero-size attachment refused (%d)", rc);
        rc = agxw_g17_job_set_attachments(&job, NULL, 0, NULL, 0, NULL, 0);
        CHECK(rc == 0, "the lists cleared (%d)", rc);
    }
    CHECK(kmd_census_ok(&job, &B, &cnt), "KMD verifier accepts the census in B (%u)", cnt);
    rc = agxw_g17_boot_replace_context(&boot, 5, ttbB, 0);
    CHECK(rc == 0, "publish B rc %d", rc);
    compute_payload(pb, UINT64_C(0x300000000), UINT64_C(0x300000000) + 0x30);
    rc = agxw_g17_job_submit_compute_ex(&job, pb, sizeof pb, NULL, 0x2000);
    CHECK(rc == 0, "submit in B rc %d", rc);
    fw_retire(3); now_us_v += 200;
    (void)agxw_g17_job_service(&job, &tag);
    now_us_v += 200;
    rc = agxw_g17_job_service(&job, &tag);
    CHECK(rc == AGXW_G17_JOB_SERVICE_RETIRED && tag == 0x2000, "B retired (%d)", rc);

    /* back to A: census already aliased there (ALLOW_ALIASED adopts) */
    rc = agxw_g17_boot_redirect_context(&boot, 5, B.empty | 1 | (UINT64_C(5) << 48), 0);
    rc = agxw_g17_job_handoff(&job, &jvm);
    CHECK(rc == 0, "handoff back to A (aliased census) rc %d", rc);
    rc = agxw_g17_boot_replace_context(&boot, 5, ttbA, 0);
    CHECK(kmd_census_ok(&job, &A, &cnt), "A census still intact (%u)", cnt);

    /* submit while TTBAT names another root: refused, nothing posted */
    rc = agxw_g17_boot_replace_context(&boot, 5, ttbB, 0);
    uint32_t before = sess.c_jobs;
    rc = agxw_g17_job_submit_compute_ex(&job, pay, sizeof pay, NULL, 0x3000);
    CHECK(rc == AGXW_G17_JOB_ERR_STATE && sess.job.kind == 0 && sess.c_jobs == before, "TTBAT mismatch: STATE (%d)", rc);
    rc = agxw_g17_boot_replace_context(&boot, 5, ttbA, 0);

    /* ======== G2 on the live job (FAILURE-MODES-g16g-25g83.md) ======== */
    flush_policy_tests();
    context_tests();
    offscreen_v6_tests();
    g5b_s190_sequence(&job, pay, (uint32_t)sizeof pay);
    const int stops0 = stops;

    /* ---- the settle hook (P3, P4, P6, I3) ---- */
    uint32_t polls = 0, n = sess.c_jobs + 1u;
    rc = agxw_g17_job_submit_compute_ex(&job, pay, sizeof pay, NULL, 0x5000);
    CHECK(rc == 0, "settle: submit rc %d", rc);
    rc = agxw_g17_job_service(&job, &tag);
    CHECK(rc == AGXW_G17_JOB_SERVICE_PENDING && agxw_g17_job_needs_settle(&job) == 0 &&
              agxw_g17_job_tail_needs_settle(&job) == 0,
          "settle: nothing to spin for before the stamps land (%d)", rc);
    fw_retire(n);
    rc = agxw_g17_job_service(&job, &tag);
    CHECK(rc == AGXW_G17_JOB_SERVICE_PENDING && agxw_g17_job_needs_settle(&job) == 1 &&
              agxw_g17_job_tail_needs_settle(&job) == 1,
          "settle: the stamps landed: the KMD spins (%d)", rc);
    rc = kmd_spin(&job, &tag, &polls);
    CHECK(rc == AGXW_G17_JOB_SERVICE_RETIRED && tag == 0x5000,
          "settle: the KMD's spin retires a compute at %u us (poll %u of %u)", AGXW_G16_JOB_SETTLE_US,
          polls, AGXW_G16_JOB_KMD_SPIN_POLLS);
    CHECK(agxw_g17_job_needs_settle(&job) == 0, "settle: nothing in flight, no spin");

    sess.settle_us = 100u; /* agx16kmd's value */
    n = sess.c_jobs + 1u;
    rc = agxw_g17_job_submit_compute_ex(&job, pay, sizeof pay, NULL, 0x5001);
    fw_retire(n);
    (void)agxw_g17_job_service(&job, &tag);
    rc = kmd_spin(&job, &tag, &polls);
    CHECK(rc == AGXW_G17_JOB_SERVICE_PENDING && polls == AGXW_G16_JOB_KMD_SPIN_POLLS,
          "settle: at 100 us the KMD's spin does not retire it (%d)", rc);
    now_us_v += 250u;
    rc = agxw_g17_job_service(&job, &tag);
    CHECK(rc == AGXW_G17_JOB_SERVICE_RETIRED && tag == 0x5001, "settle: at 100 us the next 250 us tick does (%d)", rc);
    sess.settle_us = AGXW_G16_JOB_SETTLE_US;

    n = sess.c_jobs + 1u;
    rc = agxw_g17_job_submit_compute_ex(&job, pay, sizeof pay, NULL, 0x5002);
    fw_retire(n);
    (void)agxw_g17_job_service(&job, &tag);
    now_us_v += 30u;
    {
        const uint32_t p = sess.producer[AGX16_CH_COMPUTE];
        wr32(sess.chan_state[AGX16_CH_COMPUTE].cpu, AGX16_STATE_COMPLETION,
             (p + AGX16_RING_SLOTS - 1u) % AGX16_RING_SLOTS);
        (void)agxw_g17_job_service(&job, &tag);
        wr32(sess.chan_state[AGX16_CH_COMPUTE].cpu, AGX16_STATE_COMPLETION, p);
    }
    (void)agxw_g17_job_service(&job, &tag);
    now_us_v += AGXW_G16_JOB_SETTLE_US - 1u;
    const int held39 = agxw_g17_job_service(&job, &tag);
    now_us_v += 1u;
    rc = agxw_g17_job_service(&job, &tag);
    CHECK(held39 == AGXW_G17_JOB_SERVICE_PENDING && rc == AGXW_G17_JOB_SERVICE_RETIRED && tag == 0x5002,
          "settle: a sign that drops restarts the settle (%d, %d)", held39, rc);

    n = sess.c_jobs + 1u;
    rc = agxw_g17_job_submit_compute_ex(&job, pay, sizeof pay, NULL, 0x5003);
    fw_retire(n);
    (void)agxw_g17_job_service(&job, &tag);
    now_us_v -= 5u; /* another CPU's counter, a little behind */
    const int back = agxw_g17_job_service(&job, &tag);
    now_us_v += AGXW_G16_JOB_SETTLE_US - 1u;
    const int back39 = agxw_g17_job_service(&job, &tag);
    now_us_v += 1u;
    rc = agxw_g17_job_service(&job, &tag);
    CHECK(back == AGXW_G17_JOB_SERVICE_PENDING && back39 == AGXW_G17_JOB_SERVICE_PENDING &&
              rc == AGXW_G17_JOB_SERVICE_RETIRED && tag == 0x5003 && !job.faulted,
          "settle: a counter that steps back restarts the settle, no early retirement, no false timeout (%d, %d, %d)",
          back, back39, rc);

    /* ---- renders: the pipe's first keeps its 50 ms settle, later ones spin (P6, P4); one slot (P2) ---- */
    static uint8_t rp[528], rbad[528];
    const uint64_t vdm = UINT64_C(0x200000000) + 0x100u;
    struct agx16_cmd_render c;
#define MUTATE(stmt) do { render_command(rbad, vdm); memcpy(&c, rbad, sizeof c); stmt; memcpy(rbad, &c, sizeof c); } while (0)
    render_command(rp, vdm);
    rc = agxw_g17_job_check_render_vm(&job, &A.m, rp, 320);
    CHECK(rc == 0 && job.refusal.status == 0, "render: a valid command passes the check, the record empty (%d)", rc);
    rc = agxw_g17_job_submit_ex(&job, rp, 320, NULL, 0x6000, NULL);
    CHECK(rc == 0 && sess.job.kind == AGX16_JOB_RENDER && sess.job.first, "render: the pipe's first render posted (%d)", rc);
    rc = agxw_g17_job_submit_compute_ex(&job, pay, sizeof pay, NULL, 0x6001);
    CHECK(rc == AGXW_G17_JOB_ERR_BUSY && !job.faulted && job.refusal.status == 0,
          "compute while a render is in flight: BUSY, no evidence (%d)", rc);
    fw_retire_render();
    rc = agxw_g17_job_service(&job, &tag);
    CHECK(rc == AGXW_G17_JOB_SERVICE_PENDING && agxw_g17_job_needs_settle(&job) == 0,
          "settle: no spin for the pipe's first job (its 50 ms settle) (%d)", rc);
    now_us_v += 50000u;
    rc = agxw_g17_job_service(&job, &tag);
    CHECK(rc == AGXW_G17_JOB_SERVICE_RETIRED && tag == 0x6000, "render: the first render retired after its 50 ms settle (%d)", rc);
    rc = agxw_g17_job_submit_ex(&job, rp, 320, NULL, 0x6002, NULL);
    CHECK(rc == 0 && !sess.job.first, "render: a second render posted (%d)", rc);
    fw_retire_render();
    rc = agxw_g17_job_service(&job, &tag);
    CHECK(rc == AGXW_G17_JOB_SERVICE_PENDING && agxw_g17_job_needs_settle(&job) == 1, "settle: a later render's stamps landed: spin (%d)", rc);
    rc = kmd_spin(&job, &tag, &polls);
    CHECK(rc == AGXW_G17_JOB_SERVICE_RETIRED && tag == 0x6002,
          "settle: the KMD's spin retires a render at %u us (poll %u)", AGXW_G16_JOB_SETTLE_US, polls);
    n = sess.c_jobs + 1u;
    rc = agxw_g17_job_submit_compute_ex(&job, pay, sizeof pay, NULL, 0x6003);
    const int rbusy = agxw_g17_job_submit_ex(&job, rp, 320, NULL, 0x6004, NULL);
    CHECK(rc == 0 && rbusy == AGXW_G17_JOB_ERR_BUSY && !job.faulted, "render while a compute is in flight: BUSY (%d)", rbusy);
    fw_retire(n);
    (void)agxw_g17_job_service(&job, &tag);
    rc = kmd_spin(&job, &tag, &polls);
    CHECK(rc == AGXW_G17_JOB_SERVICE_RETIRED && tag == 0x6003, "render: the compute retired (%d)", rc);

    /* ---- render refusals: evidence, nothing faulted (F1, F3, G1-G4, G7, G10) ---- */
    rc = agxw_g17_job_check_render_vm(&job, &A.m, rp, 100);
    CHECK(rc == AGXW_G17_JOB_ERR_TRANSLATE &&
              refusal_is(&job, AGXW_G17_JOB_ERR_TRANSLATE, AGXW_G17_TRANSLATE_STEP_PARSE, AGXW_G17_TRANSLATE_PAYLOAD_TRUNCATED),
          "refusal: a 100-byte render: PAYLOAD_TRUNCATED (%d)", rc);
    render_command(rbad, vdm);
    rbad[AGXW_G17_UAPI_RENDER_PRIOR_VDM] = 1u;
    rc = agxw_g17_job_check_render_vm(&job, &A.m, rbad, 336);
    CHECK(rc == AGXW_G17_JOB_ERR_UNSUPPORTED &&
              refusal_is(&job, AGXW_G17_JOB_ERR_UNSUPPORTED, AGXW_G17_TRANSLATE_STEP_PRIOR, AGXW_G17_TRANSLATE_PRIOR_REFUSED) &&
              refusal_field(&job, rbad, 336) == AGXW_G17_UAPI_RENDER_PRIOR_VDM,
          "refusal: render prior_vdm: PRIOR_REFUSED, the line names 0x140 (%d, field 0x%x)", rc, refusal_field(&job, rbad, 336));
    render_command(rbad, vdm);
    rbad[AGXW_G17_UAPI_RENDER_RAY_QUERY] = 1u;
    rc = agxw_g17_job_check_render_vm(&job, &A.m, rbad, AGXW_G17_UAPI_RENDER_SIZE);
    CHECK(rc == AGXW_G17_JOB_ERR_UNSUPPORTED &&
              refusal_is(&job, AGXW_G17_JOB_ERR_UNSUPPORTED, AGXW_G17_TRANSLATE_STEP_PARSE, AGXW_G17_TRANSLATE_PAYLOAD_TAIL) &&
              refusal_field(&job, rbad, AGXW_G17_UAPI_RENDER_SIZE) == AGXW_G17_UAPI_RENDER_RAY_QUERY,
          "refusal: render with a ray-query word: PAYLOAD_TAIL, the line names 0x150 (%d)", rc);
    MUTATE(c.ts_frag_end_copies[0].handle = 1u);
    rc = agxw_g17_job_check_render_vm(&job, &A.m, rbad, 320);
    CHECK(rc == AGXW_G17_JOB_ERR_UNSUPPORTED &&
              refusal_is(&job, AGXW_G17_JOB_ERR_UNSUPPORTED, AGXW_G17_TRANSLATE_STEP_PARSE, AGXW_G17_TRANSLATE_PAYLOAD_TAIL) &&
              refusal_field(&job, rbad, 320) == AGXW_G17_UAPI_RENDER_TIMESTAMP_COPIES,
          "refusal: render with a timestamp copy: PAYLOAD_TAIL, the line names 0x100 (%d)", rc);
    MUTATE(c.layers = 2049u); /* G6: layered targets up to 2048 layers; one more is refused */
    rc = agxw_g17_job_check_render_vm(&job, &A.m, rbad, 320);
    CHECK(rc == AGXW_G17_JOB_ERR_UNSUPPORTED &&
              refusal_is(&job, AGXW_G17_JOB_ERR_UNSUPPORTED, AGXW_G17_TRANSLATE_STEP_COMMAND, AGXW_G17_TRANSLATE_LAYERS) &&
              job.refusal.command[2] == 2049u && refusal_field(&job, rbad, 320) == 0x98u,
          "refusal: render layers 2049: LAYERS, the line names 0x98 (%d)", rc);
    MUTATE(c.samples = 3u);
    rc = agxw_g17_job_check_render_vm(&job, &A.m, rbad, 320);
    CHECK(rc == AGXW_G17_JOB_ERR_UNSUPPORTED &&
              refusal_is(&job, AGXW_G17_JOB_ERR_UNSUPPORTED, AGXW_G17_TRANSLATE_STEP_COMMAND, AGXW_G17_TRANSLATE_SAMPLES) &&
              refusal_field(&job, rbad, 320) == 0x9eu,
          "refusal: render samples 3: SAMPLES, the line names 0x9e (%d)", rc);
    MUTATE(c.utile_width_px = 8u);
    rc = agxw_g17_job_check_render_vm(&job, &A.m, rbad, 320);
    CHECK(rc == AGXW_G17_JOB_ERR_UNSUPPORTED &&
              refusal_is(&job, AGXW_G17_JOB_ERR_UNSUPPORTED, AGXW_G17_TRANSLATE_STEP_COMMAND, AGXW_G17_TRANSLATE_UTILE_DIMENSIONS) &&
              refusal_field(&job, rbad, 320) == 0x9cu,
          "refusal: render utile 8: UTILE_DIMENSIONS, the line names 0x9c (%d)", rc);
    MUTATE(c.width_px = 0u);
    rc = agxw_g17_job_check_render_vm(&job, &A.m, rbad, 320);
    CHECK(rc == AGXW_G17_JOB_ERR_UNSUPPORTED &&
              refusal_is(&job, AGXW_G17_JOB_ERR_UNSUPPORTED, AGXW_G17_TRANSLATE_STEP_COMMAND, AGXW_G17_TRANSLATE_DIMENSIONS) &&
              refusal_field(&job, rbad, 320) == 0x94u,
          "refusal: render width 0: DIMENSIONS, the line names 0x94 (%d)", rc);
    MUTATE(c.vdm_ctrl_stream_base |= 2u);
    rc = agxw_g17_job_check_render_vm(&job, &A.m, rbad, 320);
    CHECK(rc == AGXW_G17_JOB_ERR_TRANSLATE &&
              refusal_is(&job, AGXW_G17_JOB_ERR_TRANSLATE, AGXW_G17_TRANSLATE_STEP_COMMAND, AGXW_G17_TRANSLATE_ADDRESS_ALIGNMENT) &&
              refusal_field(&job, rbad, 320) == 0x08u,
          "refusal: render VDM stream misaligned: ADDRESS_ALIGNMENT, the line names 0x08 (%d)", rc);
    MUTATE(c.vdm_ctrl_stream_base = UINT64_C(0x300000000));
    rc = agxw_g17_job_check_render_vm(&job, &A.m, rbad, 320);
    CHECK(rc == AGXW_G17_JOB_ERR_TRANSLATE &&
              refusal_is(&job, AGXW_G17_JOB_ERR_TRANSLATE, AGXW_G17_TRANSLATE_STEP_COMMAND, AGXW_G17_TRANSLATE_ADDRESS_RANGE) &&
              job.refusal.detail.range_refused == 1u && job.refusal.detail.range_address == UINT64_C(0x300000000) &&
              job.refusal.detail.range_size == 4u && job.refusal.detail.range_access == (uint32_t)AGXW_G17_GPU_READ &&
              job.refusal.detail.covers_calls == 1u && refusal_field(&job, rbad, 320) == 0x08u,
          "refusal: render VDM stream not mapped: ADDRESS_RANGE with the range, the line names 0x08 (%d)", rc);
    {
        struct ntasi_agx_uat_prot ro;
        struct ntasi_agx_uat_path_snapshot jr[1];
        uint64_t pa; uint8_t *cpu;
        ntasi_agx_uat_user_protection(true, false, &ro);
        p_alloc(NULL, 0x4000, &pa, &cpu);
        rc = agxw_kernel_uat_map_pages(&A.m, UINT64_C(0x200004000), &pa, 1, &ro, jr, 1);
        CHECK(rc == 0, "a read-only client page at 0x200004000 (%d)", rc);
    }
    MUTATE(c.depth.base = UINT64_C(0x200004000));
    rc = agxw_g17_job_check_render_vm(&job, &A.m, rbad, 320);
    CHECK(rc == AGXW_G17_JOB_ERR_TRANSLATE &&
              refusal_is(&job, AGXW_G17_JOB_ERR_TRANSLATE, AGXW_G17_TRANSLATE_STEP_COMMAND, AGXW_G17_TRANSLATE_ADDRESS_RANGE) &&
              job.refusal.detail.range_address == UINT64_C(0x200004000) &&
              job.refusal.detail.range_access == (uint32_t)AGXW_G17_GPU_WRITE && job.refusal.detail.covers_calls == 2u &&
              refusal_field(&job, rbad, 320) == 0x48u,
          "refusal: render depth buffer read-only: ADDRESS_RANGE, write, the line names 0x48 (%d)", rc);
    /* agx16's own post refuses a target beyond pass slot 0's TPC: evidence, no fault, nothing posted (a submit
     * without the prepare that would make room for it: G6 below) */
    MUTATE(c.width_px = 16384u; c.height_px = 16384u);
    rc = agxw_g17_job_check_render_vm(&job, &A.m, rbad, 320);
    const int big = agxw_g17_job_submit_ex(&job, rbad, 320, NULL, 0x6005, NULL);
    CHECK(rc == 0 && big == AGXW_G17_JOB_ERR_UNSUPPORTED &&
              refusal_is(&job, AGXW_G17_JOB_ERR_UNSUPPORTED, AGXW_G17_TRANSLATE_STEP_COMMAND, -83) &&
              sess.job.kind == 0u && !job.faulted,
          "refusal: render 16384x16384 (TPC beyond pass slot 0): agx16's -83 in the record (%d, %d)", rc, big);
    CHECK(!job.faulted && !boot.faulted && boot.running && stops == stops0,
          "refusal: render refusals leave the job and boot unfaulted, no ASC stop");
    rc = agxw_g17_job_submit_ex(&job, rp, 320, NULL, 0x6006, NULL);
    fw_retire_render();
    (void)agxw_g17_job_service(&job, &tag);
    const int after = kmd_spin(&job, &tag, &polls);
    CHECK(rc == 0 && job.refusal.status == 0 && after == AGXW_G17_JOB_SERVICE_RETIRED && tag == 0x6006,
          "refusal: a valid render runs after them, the record cleared (%d, %d)", rc, after);

    /* ---- attachments: all or nothing, and no refusal leaves a list armed (G9, F2) ---- */
    {
        struct att { uint64_t pointer, size; uint32_t pad, flags; };
        const struct att good = {UINT64_C(0x200000000), 0x4000, 0, 0};
        const struct att two[2] = {{UINT64_C(0x200000000), 0x4000, 0, 0}, {UINT64_C(0x7041000000), 0x4000, 0, 7}};
        static struct att many[17];
        for (int i = 0; i < 17; i++)
            many[i] = good;
        rc = agxw_g17_job_set_attachments(&job, NULL, 0, NULL, 0, &good, 1);
        CHECK(rc == 0, "attachments: a good compute list armed (%d)", rc);
        rc = agxw_g17_job_set_attachments(&job, NULL, 0, NULL, 0, two, 2);
        CHECK(rc == AGXW_G17_JOB_ERR_TRANSLATE &&
                  refusal_is(&job, AGXW_G17_JOB_ERR_TRANSLATE, AGXW_G17_TRANSLATE_STEP_COMMAND, AGXW_G17_TRANSLATE_ADDRESS_RANGE) &&
                  job.refusal.command[0] == 2u && job.refusal.command[1] == 1u && job.refusal.command[2] == 7u &&
                  job.refusal.detail.range_address == UINT64_C(0x7041000000) && job.refusal.detail.range_size == 0x4000u &&
                  job.refusal.detail.range_access == (uint32_t)AGXW_G17_GPU_WRITE,
              "attachments: a list with an entry in the driver range refused, the record names list 2 entry 1 (%d)", rc);
        n = sess.c_jobs + 1u;
        rc = agxw_g17_job_submit_compute_ex(&job, pay, sizeof pay, NULL, 0x6100);
        fw_retire(n);
        (void)agxw_g17_job_service(&job, &tag);
        (void)kmd_spin(&job, &tag, &polls);
        CHECK(rc == 0 && agx16_get32(sess.g[G_CU_SEQ].cpu, 0x158) == 0u,
              "refusal leaves no attachments armed: after a refused list the next compute ran with none (%u)",
              agx16_get32(sess.g[G_CU_SEQ].cpu, 0x158));
        rc = agxw_g17_job_set_attachments(&job, NULL, 0, NULL, 0, &good, 1);
        rc = agxw_g17_job_submit_compute_ex(&job, bad, sizeof pay, NULL, 0x6101);
        CHECK(rc == AGXW_G17_JOB_ERR_TRANSLATE, "attachments: then a refused compute command (%d)", rc);
        n = sess.c_jobs + 1u;
        rc = agxw_g17_job_submit_compute_ex(&job, pay, sizeof pay, NULL, 0x6102);
        fw_retire(n);
        (void)agxw_g17_job_service(&job, &tag);
        (void)kmd_spin(&job, &tag, &polls);
        CHECK(rc == 0 && agx16_get32(sess.g[G_CU_SEQ].cpu, 0x158) == 0u,
              "refusal leaves no attachments armed: after a refused command the next compute ran with none (%u)",
              agx16_get32(sess.g[G_CU_SEQ].cpu, 0x158));
        rc = agxw_g17_job_set_attachments(&job, NULL, 0, NULL, 0, &good, 1);
        n = sess.c_jobs + 1u;
        const int used = agxw_g17_job_submit_compute_ex(&job, pay, sizeof pay, NULL, 0x6103);
        fw_retire(n);
        (void)agxw_g17_job_service(&job, &tag);
        (void)kmd_spin(&job, &tag, &polls);
        CHECK(rc == 0 && used == 0 && agx16_get32(sess.g[G_CU_SEQ].cpu, 0x158) == 1u,
              "attachments: an armed list reaches the post once (%u)", agx16_get32(sess.g[G_CU_SEQ].cpu, 0x158));
        rc = agxw_g17_job_set_attachments(&job, many, 17, NULL, 0, NULL, 0);
        CHECK(rc == AGXW_G17_JOB_ERR_ARGUMENT &&
                  refusal_is(&job, AGXW_G17_JOB_ERR_ARGUMENT, AGXW_G17_TRANSLATE_STEP_COMMAND, AGXW_G17_TRANSLATE_ATTACHMENT_COUNT) &&
                  job.refusal.command[0] == 0u && job.refusal.command[1] == 17u,
              "attachments: 17 vertex attachments refused, ATTACHMENT_COUNT (%d)", rc);
        CHECK(!job.faulted && !boot.faulted && stops == stops0,
              "refusal: attachment and compute refusals leave the job and boot unfaulted, no ASC stop");
    }

    /* ======== G6: render coverage on the live job ======== */
    g6_tests(&job, &A, &B, &jvm, &jvmB, ttbA, ttbB);

    /* ======== G6 part 2: firmware timestamps and soft faults on the live job ======== */
    g6_timestamp_tests(&job, pay, sizeof pay, rp, &bops, &cfg, &jops, &jvm);

    /* ======== G4: same-boot recovery on the live job ======== */
    recovery_tests(&job, pay, sizeof pay, rp);
    sess.recover = false; /* the timeout below is the pre-G4 path */

    /* a job that never retires: agx16's host timeout (AGX16_JOB_TIMEOUT_US, 5 s) faults the job and the boot,
     * run at a raised state: S1 again before the ASC stops (R2, R6) */
    CHECK(agx16_session_set_pstate(&sess, 9) == 0 && selectors_are(900), "raised to S9 before the timeout");
    events_reset();
    rc = agxw_g17_job_submit_compute_ex(&job, pay, sizeof pay, NULL, 0x4000);
    CHECK(rc == 0, "submit (to time out) rc %d", rc);
    now_us_v += AGX16_JOB_TIMEOUT_US + 100000u;
    rc = agxw_g17_job_service(&job, &tag);
    CHECK(rc == AGXW_G17_JOB_ERR_TIMEOUT && job.faulted && boot.faulted && stops == 1,
          "timeout -> %d faulted %u boot faulted %u stops %d", rc, job.faulted, boot.faulted, stops);
    CHECK(strcmp(events, "LS") == 0 && selectors_are(100), "loss: S1 before the ASC stop after the timeout (%s)", events);
    CHECK(agxw_g17_job_retirement_proven(&job) == 0, "faulted: retirement not proven");
    rc = agxw_g17_job_service(&job, &tag);
    CHECK(rc < 0, "service after fault (%d)", rc);

    /* ======== losses and a refused open, each on a boot of its own (R5, R6, R7, F5) ======== */
    static struct agxw_g17_boot boot2, boot3, boot4, boot5, boot6, boot7;
    static struct agxw_g17_job job2, job2b, job3;
    rc = agxw_g17_boot_run(&boot2, &bops, &cfg);
    rc |= agxw_g17_boot_replace_context(&boot2, 5, ttbA, 0);
    CHECK(rc == 0 && boot2.running, "boot 2 running, TTBAT[5] = A (%d)", rc);
    MUTATE(c.layers = 2049u);
    rc = agxw_g17_job_open(&job2, &boot2, &jops, NULL, &jvm, rbad, 320);
    CHECK(rc == AGXW_G17_JOB_ERR_UNSUPPORTED && !job2.published && boot2.job_contexts == 0u &&
              refusal_is(&job2, AGXW_G17_JOB_ERR_UNSUPPORTED, AGXW_G17_TRANSLATE_STEP_COMMAND, AGXW_G17_TRANSLATE_LAYERS),
          "open refused: nothing published, the record says LAYERS (%d)", rc);
    rc = agxw_g17_job_open_compute(&job2b, &boot2, &jops, NULL, &jvm, pay, sizeof pay);
    CHECK(rc == 0 && job2b.published, "boot 2: a compute job opened after the refused one (%d)", rc);
    /* the timed-out job left compute pipe 0 not idle (its WRITE advanced, its READ not) */
    CHECK(agx16_session_set_pstate(&sess, 9) == 0 && selectors_are(900), "raised to S9 before the post");
    events_reset();
    rc = agxw_g17_job_submit_compute_ex(&job2b, pay, sizeof pay, NULL, 0x7000);
    CHECK(rc == AGXW_G17_JOB_ERR_FIRMWARE && job2b.faulted && boot2.faulted && job2b.refusal.status == 0 &&
              strcmp(events, "LS") == 0 && selectors_are(100),
          "loss: a compute pipe that is not idle at the post (-62) is a loss, S1 before the ASC stop (%d, %s)", rc, events);

    rc = agxw_g17_boot_run(&boot3, &bops, &cfg);
    rc |= agxw_g17_boot_replace_context(&boot3, 5, ttbA, 0);
    rc |= agxw_g17_job_open_compute(&job3, &boot3, &jops, NULL, &jvm, pay, sizeof pay);
    CHECK(rc == 0 && job3.published, "boot 3: a compute job opened (%d)", rc);
    {
        /* G6: a job opened after the spans grew has their chunks in its census, mapped */
        const struct agxw_g17_job_object *l3[AGXW_G17_JOB_MAX_USER_OBJECTS];
        const uint32_t n3 = agxw_g17_job_collect_objects(&job3, l3, AGXW_G17_JOB_MAX_USER_OBJECTS);
        uint32_t c3 = 0;
        int has = 0;
        for (uint32_t i = 0; i < n3; i++)
            has |= l3[i]->va == sess.room.chunk[sess.room.chunks - 1u].client;
        CHECK(sess.room.chunks != 0u && has && job3.retired_target_count == sess.room.chunks &&
                  kmd_census_ok(&job3, &A, &c3) && c3 == n3,
              "G6: a job opened after growth has the %u chunks in its census, mapped (%u records)",
              sess.room.chunks, c3);
    }
    {
        /* the firmware's TA queue is no longer where agx16 left it */
        const uint32_t w = agx16_get32(sess.g[G_TA_QSTATE].cpu, AGX16_QSTATE_WRITE);
        wr32(sess.g[G_TA_QSTATE].cpu, AGX16_QSTATE_READ, (w + 1u) % AGX16_QUEUE_CAP);
    }
    CHECK(agx16_session_set_pstate(&sess, 9) == 0 && selectors_are(900), "raised to S9 before the render");
    events_reset();
    rc = agxw_g17_job_submit_ex(&job3, rp, 320, NULL, 0x7100, NULL);
    CHECK(rc == AGXW_G17_JOB_ERR_FIRMWARE && job3.faulted && boot3.faulted && job3.refusal.status == 0 &&
              strcmp(events, "LS") == 0 && selectors_are(100),
          "loss: a render pair that is not idle at the post (-84) is a loss, S1 before the ASC stop (%d, %s)", rc, events);

    /* the KMD's own losses: a boot fault (AgxwG17rHaltLocked, a TDR), the GPU-off, a run that fails after RUN, a
     * retained stop */
    rc = agxw_g17_boot_run(&boot4, &bops, &cfg);
    CHECK(rc == 0 && agx16_session_set_pstate(&sess, 9) == 0, "boot 4 running, S9");
    sess.ready = true;
    events_reset();
    agxw_g17_boot_fault(&boot4, AGXW_G17_BOOT_ERR_REPORT, UINT64_C(0x544452));
    CHECK(boot4.faulted && !sess.ready && strcmp(events, "LS") == 0 && selectors_are(100),
          "loss: a boot fault publishes S1 before the ASC stop (%s)", events);
    rc = agxw_g17_boot_run(&boot5, &bops, &cfg);
    CHECK(rc == 0 && agx16_session_set_pstate(&sess, 9) == 0, "boot 5 running, S9");
    events_reset();
    {
        struct agxw_g17_gpu_off_result off;
        rc = agxw_g17_boot_gpu_off(&boot5, &off);
    }
    CHECK(rc == 0 && boot5.powered_off && strcmp(events, "LS") == 0 && selectors_are(100),
          "loss: S1 before the ASC stop (GPU-off; the stop accepted with RUN clear) (%d, %s)", rc, events);
    CHECK(agx16_session_set_pstate(&sess, 9) == 0, "S9 again");
    events_reset();
    agxw_g17_boot_fault(&boot5, AGXW_G17_BOOT_ERR_REPORT, 0u);
    CHECK(strcmp(events, "L") == 0 && selectors_are(100),
          "loss: a fault after the GPU-off publishes S1 and stops nothing again (%s)", events);
    {
        struct agxw_g17_boot_config cfg_fails = cfg;
        cfg_fails.g16 = &backend_fails;
        CHECK(agx16_session_set_pstate(&sess, 9) == 0, "S9 before a failing run");
        events_reset();
        rc = agxw_g17_boot_run(&boot6, &bops, &cfg_fails);
        CHECK(rc == AGXW_G17_BOOT_ERR_PROTOCOL && boot6.faulted && strcmp(events, "LS") == 0 && selectors_are(100),
              "loss: a run that fails after RUN publishes S1 before the ASC stop (%d, %s)", rc, events);
    }
    rc = agxw_g17_boot_run(&boot7, &bops, &cfg);
    CHECK(rc == 0 && agx16_session_set_pstate(&sess, 9) == 0, "boot 7 running, S9");
    events_reset();
    rc = agxw_g17_boot_stop_retained(&boot7);
    CHECK(rc == 0 && strcmp(events, "LS") == 0 && selectors_are(100),
          "loss: a retained stop publishes S1 before the ASC stop (%d, %s)", rc, events);

    /* ======== G4: recoveries that fail are losses ======== */
    recovery_loss_tests(&bops, &cfg, &jops, &jvm, pay, sizeof pay);

    printf("%s (%d failures)\n", fails ? "FAILED" : "PASSED", fails);
    return fails != 0;
}

int harness_alloc(void *c, uint32_t purpose, uint64_t bytes, struct agxw_g17_job_memory *out)
{
    (void)c; (void)purpose;
    uint64_t pa; uint8_t *cpu;
    if (p_alloc(NULL, bytes, &pa, &cpu)) return -1;
    out->cpu = cpu; out->physical = pa; out->bytes = bytes;
    return 0;
}
