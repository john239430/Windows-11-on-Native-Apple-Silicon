/* SPDX-License-Identifier: MIT */
/*
 * J715 (T8132, G16G, 25G83) single-ASC GPU firmware startup behind the agx3
 * boot API. See agxw_g16_boot.h. The context publication follows
 * agxw_g15_boot.c's write_context_locked (the same Peterson handoff lock, a
 * G13..G16 constant), with ttb1 = 0 admitted: the agx16 client contexts run
 * with an empty ttb1, measured on J715.
 */
#include <string.h>

#include "agxw_agx3_boot.h"
#include "agxw_g15_boot.h"
#include "agxw_g16_boot.h"

#define HANDOFF_LOCK_AP 0x10u
#define HANDOFF_LOCK_FW 0x11u
#define HANDOFF_TURN 0x14u
#define TTB_VALID UINT64_C(1)
#define CONTEXT_MIN 1u
#define CONTEXT_MAX 63u
/* 20 ms, as the G15C handoff lock (wait class 1j). */
#define WAIT_HANDOFF_LOCK_US 20000u

static void enter(struct agxw_g17_boot *b, enum agxw_g17_stage stage)
{
    b->trace.stage = (uint32_t)stage;
}

static int fail(struct agxw_g17_boot *b, int status, uint64_t detail)
{
    if (b->trace.failed_stage == 0u) {
        b->trace.failed_stage = b->trace.stage;
        b->trace.status = status;
        b->trace.detail = detail;
    }
    return status;
}

static uint64_t ticks(const struct agxw_g17_boot *b)
{
    return b->ops.counter != NULL ? b->ops.counter(b->ops.context) : 0u;
}

static void clean_poc(struct agxw_g17_boot *b, const void *ptr, size_t len)
{
    if (b->ops.clean_poc != NULL)
        b->ops.clean_poc(b->ops.context, ptr, len);
}

static void barrier(struct agxw_g17_boot *b)
{
    b->ops.barrier(b->ops.context);
}

/* Every path that ends the firmware's session publishes S1 first (the backend's lost hook),
 * then stops the ASC (FAILURE-MODES-g16g-25g83.md R6). */
static void session_lost(struct agxw_g17_boot *b)
{
    if (b->config.g16 != NULL && b->config.g16->lost != NULL)
        b->config.g16->lost(b);
}

int agxw_g16_boot_run(struct agxw_g17_boot *b, const struct agxw_g17_boot_ops *ops,
                      const struct agxw_g17_boot_config *config)
{
    int status;

    if (b == NULL || ops == NULL || config == NULL || config->g16 == NULL)
        return AGXW_G17_BOOT_ERR_ARGUMENT;
    if (b->attempted)
        return AGXW_G17_BOOT_ERR_STATE;
    b->attempted = 1u;
    b->ops = *ops;
    b->config = *config;
    b->roles[0].window = AGXW_G17_WINDOW_GFX;
    b->trace.magic = AGXW_G17_TRACE_MAGIC;
    b->trace.version = AGXW_G17_TRACE_VERSION;
    b->trace.size = (uint32_t)sizeof(b->trace);

    enter(b, AGXW_G17_STAGE_ADMIT);
    if (ops->read32 == NULL || ops->write32 == NULL || ops->barrier == NULL ||
        ops->tlbi_all == NULL || ops->counter == NULL || ops->stall_us == NULL ||
        config->g16->run == NULL || config->g16->poll == NULL || config->g16->stop == NULL)
        return fail(b, AGXW_G17_BOOT_ERR_ARGUMENT, 1u);
    if (config->regions[AGXW_G17_REGION_HANDOFF].cpu == NULL ||
        config->regions[AGXW_G17_REGION_HANDOFF].size < 0x4000u ||
        config->regions[AGXW_G17_REGION_TTBS].cpu == NULL ||
        config->regions[AGXW_G17_REGION_TTBS].size < 0x400u)
        return fail(b, AGXW_G17_BOOT_ERR_REGION, 2u);
    /* The counter's rate (the G15C/G17 admits measure it against QPC; the
     * agx16 session times itself, so only the waits here use it). */
    {
        uint64_t hz = config->counter_hz;
        uint32_t tpu = hz >= 1000000u ? (uint32_t)(hz / 1000000u) : 0u;
        if (tpu == 0u || tpu > AGXW_G17_COUNTER_MAX_TICKS_PER_US)
            return fail(b, AGXW_G17_BOOT_ERR_ARGUMENT, 3u);
        b->ticks_per_us = tpu;
    }

    /* Power, identity, UAT publication, RTKit, InitData READY and the
     * scheduling-context registration: the KMD's agx16 session. It enters
     * the stages itself so a failure names the step. */
    status = config->g16->run(b);
    if (status != 0) {
        b->faulted = 1u;
        /* the backend sets cpu_started_mask when it starts the ASC: S1, then stop it again */
        if (b->trace.cpu_started_mask != 0u) {
            session_lost(b);
            config->g16->stop(b);
        }
        return fail(b, status, b->trace.detail);
    }
    b->running = 1u;
    enter(b, AGXW_G17_STAGE_RUNNING);
    return 0;
}

int agxw_g16_boot_poll(struct agxw_g17_boot *b)
{
    int status;

    if (b == NULL || !b->running || b->faulted)
        return AGXW_G17_BOOT_ERR_STATE;
    if ((status = b->config.g16->poll(b)) != 0)
        return status;
    /* A halt the firmware waits on is reported until agxw_g16_boot_recover answers it (G15C's
     * poll): with nothing in flight the KMD's idle poll recovers it before the next command. */
    if (agxw_g16_boot_halted(b)) {
        b->recovery.pending = 1u;
        return AGXW_G17_BOOT_ERR_REPORT;
    }
    return 0;
}

/* ---- TTBAT under the PPL handoff lock ------------------------------------------------- */

static int handoff_lock(struct agxw_g17_boot *b)
{
    volatile uint8_t *h = b->config.regions[AGXW_G17_REGION_HANDOFF].cpu;
    uint64_t start = ticks(b), iters = 0;

    h[HANDOFF_LOCK_AP] = 1u;
    clean_poc(b, (const void *)(h + HANDOFF_LOCK_AP), 8u);
    barrier(b);
    *(volatile uint32_t *)(h + HANDOFF_TURN) = 1u;
    clean_poc(b, (const void *)(h + HANDOFF_LOCK_AP), 8u);
    barrier(b);
    while (h[HANDOFF_LOCK_FW] != 0u && *(volatile uint32_t *)(h + HANDOFF_TURN) == 1u) {
        uint64_t now = ticks(b);
        if ((now > start && now - start >= (uint64_t)WAIT_HANDOFF_LOCK_US * b->ticks_per_us) ||
            iters++ >= 2000000u) {
            h[HANDOFF_LOCK_AP] = 0u;
            clean_poc(b, (const void *)(h + HANDOFF_LOCK_AP), 8u);
            barrier(b);
            return AGXW_G17_BOOT_ERR_TIMEOUT;
        }
        b->ops.stall_us(b->ops.context, 1u);
    }
    return 0;
}

static void handoff_unlock(struct agxw_g17_boot *b)
{
    volatile uint8_t *h = b->config.regions[AGXW_G17_REGION_HANDOFF].cpu;
    barrier(b);
    h[HANDOFF_LOCK_AP] = 0u;
    clean_poc(b, (const void *)(h + HANDOFF_LOCK_AP), 8u);
    barrier(b);
}

static int valid_context(uint32_t ctx, uint64_t ttb0, uint64_t ttb1, int allow_zero)
{
    if (ctx < CONTEXT_MIN || ctx > CONTEXT_MAX)
        return 0;
    if (allow_zero && ttb0 == 0u && ttb1 == 0u)
        return 1;
    if ((ttb0 & TTB_VALID) == 0u || (ttb0 >> 48) != ctx)
        return 0;
    if (ttb1 != 0u && ((ttb1 & TTB_VALID) == 0u || (ttb1 >> 48) != ctx))
        return 0;
    return 1;
}

static int write_context(struct agxw_g17_boot *b, uint32_t ctx, uint64_t ttb0, uint64_t ttb1,
                         int require_empty)
{
    volatile uint8_t *ttbs = b->config.regions[AGXW_G17_REGION_TTBS].cpu;
    volatile uint64_t *slot = (volatile uint64_t *)(ttbs + (size_t)ctx * 16u);
    int st;

    if (ttb0 == 0u && ttb1 == 0u && (b->job_contexts & (UINT64_C(1) << ctx)) != 0u)
        return AGXW_G17_BOOT_ERR_BUSY;
    /* A stopped firmware takes no part in the handoff lock: write directly. */
    if (!b->running || b->faulted || b->powered_off) {
        if (require_empty && (slot[0] != 0u || slot[1] != 0u))
            return AGXW_G17_BOOT_ERR_BUSY;
        slot[0] = ttb0;
        slot[1] = ttb1;
        clean_poc(b, (const void *)slot, 16u);
        barrier(b);
        if (b->ops.tlbi_asid != NULL)
            b->ops.tlbi_asid(b->ops.context, ctx);
        else
            b->ops.tlbi_all(b->ops.context);
        return 0;
    }
    if ((st = handoff_lock(b)) != 0)
        return st;
    if (require_empty && (slot[0] != 0u || slot[1] != 0u)) {
        handoff_unlock(b);
        return AGXW_G17_BOOT_ERR_BUSY;
    }
    slot[0] = ttb0;
    slot[1] = ttb1;
    clean_poc(b, (const void *)slot, 16u);
    barrier(b);
    handoff_unlock(b);
    if (b->ops.tlbi_asid != NULL)
        b->ops.tlbi_asid(b->ops.context, ctx);
    else
        b->ops.tlbi_all(b->ops.context);
    return 0;
}

int agxw_g16_boot_publish_context(struct agxw_g17_boot *b, uint32_t ctx, uint64_t ttb0,
                                  uint64_t ttb1)
{
    if (b == NULL || !b->running || b->faulted)
        return AGXW_G17_BOOT_ERR_STATE;
    if (!valid_context(ctx, ttb0, ttb1, 0))
        return AGXW_G17_BOOT_ERR_ARGUMENT;
    return write_context(b, ctx, ttb0, ttb1, 1);
}

int agxw_g16_boot_replace_context(struct agxw_g17_boot *b, uint32_t ctx, uint64_t ttb0,
                                  uint64_t ttb1)
{
    if (b == NULL || !b->running || b->faulted)
        return AGXW_G17_BOOT_ERR_STATE;
    if (!valid_context(ctx, ttb0, ttb1, 1))
        return AGXW_G17_BOOT_ERR_ARGUMENT;
    return write_context(b, ctx, ttb0, ttb1, 0);
}

int agxw_g16_boot_redirect_context(struct agxw_g17_boot *b, uint32_t ctx, uint64_t ttb0,
                                   uint64_t ttb1)
{
    /* as G15C's: also after a fault or a stop, so a context can be pointed away from a
     * root Windows is about to free */
    if (b == NULL || !b->attempted || b->config.regions[AGXW_G17_REGION_TTBS].cpu == NULL)
        return AGXW_G17_BOOT_ERR_STATE;
    if (!valid_context(ctx, ttb0, ttb1, 0))
        return AGXW_G17_BOOT_ERR_ARGUMENT;
    return write_context(b, ctx, ttb0, ttb1, 0);
}

/* ---- fault and stop ------------------------------------------------------------------- */

/* The GPU off as far as G16G is proven: the ASC stopped, confirmed by its CPU_STATUS (not running;
 * stopped or idle). The GFX power domain stays on: gating it on T8132 is not yet tested, and an
 * unconfirmed off ends in a bugcheck. With the firmware stopped no work is dispatched; a shader
 * already running on the GPU still finishes. */
int agxw_g16_boot_gpu_off(struct agxw_g17_boot *b, struct agxw_g17_gpu_off_result *out)
{
    uint32_t control = 0, status = 0, power = 0;
    uint64_t start, iters = 0;

    if (out != NULL)
        memset(out, 0, sizeof(*out));
    if (b == NULL || b->config.g16 == NULL || b->config.g16->stop == NULL ||
        b->config.g16->read_asc == NULL)
        return AGXW_G17_BOOT_ERR_ARGUMENT;
    if (b->powered_off)
        return 0;
    b->running = 0u;
    session_lost(b);
    b->config.g16->stop(b);
    start = ticks(b);
    for (;;) {
        b->config.g16->read_asc(b, &control, &status, &power);
        /* the CPU's own report, not the RUN bit just cleared: RUNNING (bit 0) clear and STOPPED
         * (bit 1) or IDLE (bit 5) set, as the agx3 stop confirmation reads it */
        if ((control & 0x10u) == 0u && (status & 1u) == 0u && (status & 0x22u) != 0u)
            break;
        if ((b->ticks_per_us != 0u && ticks(b) - start >= (uint64_t)100000u * b->ticks_per_us) ||
            iters++ >= 1000000u) {
            /* T8132's CPU_STATUS is not yet proven to report the stop: with RUN clear the
             * off stands, marked unconfirmed in the trace (a refused off is a bugcheck, and a
             * crash dump hangs this machine) */
            if ((control & 0x10u) == 0u) {
                b->trace.detail = ((uint64_t)0x47313653u << 32) | status; /* 'G16S' */
                break;
            }
            if (out != NULL) {
                out->step = AGXW_G17_GPU_OFF_STEP_FW_STOP;
                out->control[0] = control;
                out->status[0] = status;
                out->power_gfx = power;
            }
            return AGXW_G17_BOOT_ERR_TIMEOUT;
        }
        b->ops.stall_us(b->ops.context, 10u);
    }
    if (out != NULL) {
        out->control[0] = control;
        out->status[0] = status;
        out->power_gfx = power;
    }
    b->powered_off = 1u;
    return 0;
}

void agxw_g16_boot_fault(struct agxw_g17_boot *b, int status, uint64_t detail)
{
    if (b == NULL)
        return;
    b->faulted = 1u;
    b->running = 0u;
    (void)fail(b, status, detail);
    /* S1 even after a GPU-off: host memory only */
    session_lost(b);
    /* after a GPU-off the ASC is already stopped: no register access */
    if (!b->powered_off && b->config.g16 != NULL && b->config.g16->stop != NULL)
        b->config.g16->stop(b);
}

int agxw_g16_boot_stop_retained(struct agxw_g17_boot *b)
{
    if (b == NULL || b->config.g16 == NULL)
        return AGXW_G17_BOOT_ERR_ARGUMENT;
    b->running = 0u;
    b->retained_stop = 1u;
    session_lost(b); /* J715 never starts this firmware again (one session per boot) */
    b->config.g16->stop(b);
    b->retained_stop = 2u;
    if (b->ops.on_power_state != NULL)
        b->ops.on_power_state(b->ops.context, 0u);
    return 0;
}

void agxw_g16_boot_read_stopped(struct agxw_g17_boot *b, struct agxw_g17_stopped_regs *out)
{
    uint32_t control = 0, status = 0, power = 0;
    if (out == NULL)
        return;
    memset(out, 0, sizeof(*out));
    out->magic = AGXW_G17_STOPPED_MAGIC;
    out->version = AGXW_G17_STOPPED_VERSION;
    out->size = (uint32_t)sizeof(*out);
    if (b == NULL || !b->faulted) {
        out->flags = AGXW_G17_STOPPED_NOT_FAULTED;
        return;
    }
    if (b->config.g16 != NULL && b->config.g16->read_asc != NULL)
        b->config.g16->read_asc(b, &control, &status, &power);
    out->cpu_control[0] = control;
    out->cpu_status[0] = status;
    out->power[1] = power;
    /* The G17 slot/queue register list is not established for G16G: only the
     * ASC and power words are read. */
    out->flags = AGXW_G17_STOPPED_QUEUE_SKIPPED;
}

/* ---- same-boot recovery (G4) ------------------------------------------------------------------
 *
 * The firmware's handshake as agxw_g15_boot_recover answers it on G15C (26B123), at the 25G83
 * offsets the agx16 session reads (FirmwareData +0x4fb0, generation +0x4fa0): phase 1 the firmware
 * halted; the host captures and answers 2; the firmware aborts the work and writes 3, the generation
 * unchanged; the host writes 0. The agx16 calls go through the backend's hooks (this file stays
 * agx16-free); the records are the boot's: b->recovery (AgxwG17Recovery), one AgxwG17RecoveryLog
 * event per halt, and AgxwG15RecoverDiag's boot counters. Built and host-tested; untested on the Air
 * (session 189). */

uint32_t agxw_g16_boot_phase(struct agxw_g17_boot *b)
{
    if (b == NULL || b->config.g16 == NULL || b->config.g16->phase == NULL)
        return 0u;
    return b->config.g16->phase(b);
}

int agxw_g16_boot_halted(struct agxw_g17_boot *b)
{
    const uint32_t phase = agxw_g16_boot_phase(b);
    return phase == 1u || phase == 3u;
}

struct agxw_g15_recover_diag *agxw_g16_boot_recover_diag(struct agxw_g17_boot *b)
{
    struct agxw_g15_recover_diag *d;
    if (b == NULL || b->config.g16 == NULL || b->config.g16->recover_diag == NULL)
        return NULL;
    if ((d = b->config.g16->recover_diag(b)) == NULL)
        return NULL;
    if (d->magic != AGXW_G15_RECOVER_DIAG_MAGIC) {
        memset(d, 0, sizeof(*d));
        d->magic = AGXW_G15_RECOVER_DIAG_MAGIC;
        d->version = AGXW_G15_RECOVER_DIAG_VERSION;
        d->size = (uint32_t)sizeof(*d);
    }
    return d;
}

uint64_t agxw_g16_boot_fault_va(const struct agxw_g17_boot *b)
{
    const struct agxw_g17_recovery_event *e;
    if (b == NULL || b->config.g16 == NULL)
        return 0u;
    e = agxw_g17_boot_recovery_event((struct agxw_g17_boot *)b);
    if (e == NULL || e->kind != AGXW_G17_RECOVERY_EVENT_HALT || (e->fault_info & 1u) == 0u)
        return 0u;
    return e->fault_address << 6;
}

/* One AgxwG17RecoveryLog event for a halt the host saw (answered, or given up on). The fault banks
 * are agx16's capture at phase 1 (no register is read here); halt.reason names the agx16 job kind,
 * slots_walked the banks read, slot_word the first faulting bank, slot_mask the faulting banks,
 * detail the snapshot's first entry; blamed is the snapshot entry naming the job, if any. */
static void log_halt(struct agxw_g17_boot *b, const struct agxw_g16_halt *h, int status)
{
    struct agxw_g17_recovery_log *log = &b->recovery_log;
    struct agxw_g17_recovery_event *e;

    log->magic = AGXW_G17_RECOVERY_LOG_MAGIC;
    log->version = AGXW_G17_RECOVERY_LOG_VERSION;
    log->size = (uint32_t)sizeof(*log);
    log->count++;
    e = agxw_g17_boot_recovery_event(b);
    if (e == NULL)
        return;
    memset(e, 0, sizeof(*e));
    e->ordinal = log->count;
    e->kind = AGXW_G17_RECOVERY_EVENT_HALT;
    e->blamed = h->snapshot_match >= 0 ? (uint32_t)h->snapshot_match : AGXW_G17_RECOVERY_UNKNOWN;
    e->counter = ticks(b);
    e->generation = h->generation;
    e->fault_info = h->fault_status;
    e->fault_address = h->fault_address;
    e->halt.reason = h->job_kind;
    e->halt.slots_walked = h->banks_read;
    e->halt.slot_word = h->fault_bank;
    e->halt.detail = h->snapshot0;
    e->halt.slot_mask = h->bank_mask;
    e->status = status;
    e->halt_us = h->halt_us;
    e->reset_us = h->ack_us;
    e->draws = h->job_kind == 2u ? 1u : 0u;
    e->computes = h->job_kind == 1u ? 1u : 0u;
    e->newest[0] = h->job_kind == 2u ? h->job_n : 0u;
    e->newest[1] = h->job_kind == 1u ? h->job_n : 0u;
}

int agxw_g16_boot_recover(struct agxw_g17_boot *b, int has_inflight, void (*on_phase1)(void *ctx),
                          void *ctx)
{
    return agxw_g16_boot_recover_within(b, has_inflight, on_phase1, ctx, 0u);
}

int agxw_g16_boot_recover_within(struct agxw_g17_boot *b, int has_inflight,
                                 void (*on_phase1)(void *ctx), void *ctx, uint32_t limit_us)
{
    struct agxw_g15_recover_diag *d;
    struct agxw_g17_recovery *r;
    struct agxw_g16_halt h;
    int status;

    if (b == NULL || b->config.g16 == NULL || b->config.g16->handshake == NULL || !b->running ||
        b->faulted || b->powered_off)
        return AGXW_G17_BOOT_ERR_STATE;
    r = &b->recovery;
    d = agxw_g16_boot_recover_diag(b);
    memset(&h, 0, sizeof(h));
    h.fault_bank = 0xffffffffu;
    h.snapshot_match = -1;
    r->answering = 1u;
    (void)b->config.g16->handshake(b, has_inflight, on_phase1, ctx, limit_us, &h);
    r->answering = 0u;
    r->phase_first = h.phase_first;
    r->phase_last = h.phase_last;
    if (d != NULL) {
        d->error_events = h.fault_events;
        d->last_error_word0 = h.last_fault_event0;
    }
    if (h.status == 1) {
        /* nothing in flight and phase 0 for 50 ms: a trailing report on an idle GPU, no halt */
        r->pending = 0u;
        if (d != NULL)
            d->boot_recoveries_ok++;
        return AGXW_G17_BOOT_OK;
    }
    if (h.status == 0) {
        r->pending = 0u;
        r->halts++;
        r->completed++;
        r->last_error = 0;
        r->generation = h.generation;
        r->halt_us = h.halt_us;
        r->reset_us = h.ack_us;
        log_halt(b, &h, 0);
        if (d != NULL)
            d->boot_recoveries_ok++;
        return AGXW_G17_BOOT_OK;
    }
    /* A loss: agx16 published S1 and no longer drives the session; the caller fails stop. -104: the
     * answer ran out of the drain budget it was given. */
    status = (h.status == -93 || h.status == -104) ? AGXW_G17_BOOT_ERR_TIMEOUT
             : h.status == -30                     ? AGXW_G17_BOOT_ERR_CRASHED
                                                   : AGXW_G17_BOOT_ERR_PROTOCOL;
    r->pending = 1u; /* still halted, as far as the host knows */
    r->failed++;
    r->last_error = h.status;
    if (h.answered)
        log_halt(b, &h, h.status);
    if (d != NULL)
        d->boot_recoveries_failed++;
    return status;
}
