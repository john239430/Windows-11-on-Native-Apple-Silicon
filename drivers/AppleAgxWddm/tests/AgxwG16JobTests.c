/* SPDX-License-Identifier: MIT */
/*
 * The J715 (G16G) job backend end to end on the host: core/agxw_g16_job.c through the real agx3
 * dispatcher, the real agx16 session (g16/, on a fake platform whose firmware retires by script),
 * the real kernel UAT mapper and the KMD's census verifier (agxw_g17_vm_objects_check with the
 * driver-range rule). Open and census, command checks, submit/busy/service/retire with the tag,
 * the proofs and timestamps, hand-off to a second VM (a new binding generation) and back, the
 * attachment lists, a TTBAT mismatch, a timeout that faults the boot and stops the ASC.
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

static int p_alloc(void *c, uint64_t bytes, uint64_t *pa, uint8_t **cpu)
{
    (void)c;
    uint64_t b = (bytes + 0x3fff) & ~UINT64_C(0x3fff);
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
    if (v == 2u && fwr.tpc_check != 0u) {
        int zero = 1;
        for (uint64_t i = 0; i < fwr.tpc_check; i++)
            zero &= sess.g[G_PS_TPC].cpu[i] == 0u;
        fwr.tpc_at_2 = zero;
    }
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
static uint64_t o_ctr(void *c) { (void)c; return now_us_v * 24u; }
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
    MUTATE(c.layers = 2u);
    rc = agxw_g17_job_check_render_vm(&job, &A.m, rbad, 320);
    CHECK(rc == AGXW_G17_JOB_ERR_UNSUPPORTED &&
              refusal_is(&job, AGXW_G17_JOB_ERR_UNSUPPORTED, AGXW_G17_TRANSLATE_STEP_COMMAND, AGXW_G17_TRANSLATE_LAYERS) &&
              job.refusal.command[2] == 2u && refusal_field(&job, rbad, 320) == 0x98u,
          "refusal: render layers 2: LAYERS, the line names 0x98 (%d)", rc);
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
    /* agx16's own post refuses a target beyond pass slot 0's TPC: evidence, no fault, nothing posted */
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
    MUTATE(c.layers = 2u);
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
