/* SPDX-License-Identifier: MIT */
#ifndef AGXW_G16_JOB_H
#define AGXW_G16_JOB_H
/*
 * J715 (MacBook Air 15" M4, T8132, G16G, firmware 25G83) job backend behind
 * the agx3 job API, WDK-free and polled.
 *
 * Dispatched from core/agxw_agx3_job.c when boot->config.g16 != NULL, before
 * the is_g15c test. The firmware session is the agx16 core's (windows-boot-air
 * agx16/, MIT; aurora-silicon/linux g16, GPL-2.0-only OR MIT, used under MIT),
 * which the KMD backend hands out through agxw_g16_backend.session. agx16 owns
 * every firmware object and encodes, publishes and retires each job on its one
 * compute pipe and render pair; this file keeps the agx3 contract:
 *
 *   - The job's GPU VM is Windows' page tables. TTBAT[context] holds the root
 *     the KMD published (ttb1 0 on G16G, as agx16 proved), and agx16's
 *     client-aperture objects (its UMA pools, unit state, PB and pass-slot
 *     buffers, at fixed GPU VAs in the J715 driver range [0x70_0000_0000,
 *     0x71_0000_0000)) are mapped into it at those VAs with the user class, as
 *     census records of at most 4 MiB.
 *   - One job is in flight at a time: submit posts it (agx16_session_*_post),
 *     service polls it (agx16_session_poll, never blocking) and reports it
 *     retired with its tag. can_pipeline* is 0, so the KMD queues the rest.
 *
 * Compute and render (the 320-byte drm_asahi_cmd_render prefix); each command's
 * attachment lists come through agxw_g16_job_set_attachments, and a VM hand-off that
 * changes the roots starts a new binding generation (G15C's rule).
 *
 * Two outcomes (FAILURE-MODES-g16g-25g83.md): a refusal (nothing reached the firmware; the job
 * and boot stay unfaulted, a command check fills job->refusal, nothing stays armed) or a loss
 * (agx16 found the firmware's state unknown; the job and boot fault, S1, the ASC stops). Since G4 a
 * third: a halt for recovery, answered in place (agxw_g16_job_recover, below).
 */
#include <stddef.h>
#include <stdint.h>
#include "agxw_agx3_job.h"

#if defined(__cplusplus)
extern "C" {
#endif

/* agx16's settle on J715 (agx16_session.settle_us, set by the KMD's J715 start): how long every
 * completion sign of a job must hold before agx16 retires it. The rule is agx16's
 * (agx16_session_poll) and does not change. The settle stays below the KMD's needs_settle spin,
 * AGXW_G16_JOB_KMD_SPIN_POLLS service calls at least AGXW_G16_JOB_KMD_SPIN_STALL_US apart
 * (AgxwG17RenderService, km/AppleAgxWddmUnifiedRender.c), so a job whose signs held at the spin's
 * first poll retires inside the spin instead of at the next 250 us poll tick
 * (FAILURE-MODES-g16g-25g83.md P4). agx16kmd keeps 100 us, its hardware value; 40 us is untested
 * on the Air. */
#define AGXW_G16_JOB_SETTLE_US 40u
#define AGXW_G16_JOB_KMD_SPIN_POLLS 25u
#define AGXW_G16_JOB_KMD_SPIN_STALL_US 2u
_Static_assert(AGXW_G16_JOB_SETTLE_US < AGXW_G16_JOB_KMD_SPIN_POLLS * AGXW_G16_JOB_KMD_SPIN_STALL_US,
               "agx16's settle must end inside the KMD's needs_settle spin");

int agxw_g16_job_open(struct agxw_g17_job *job, struct agxw_g17_boot *boot,
                      const struct agxw_g17_job_ops *ops, const uint8_t *gfx_data_view,
                      const struct agxw_g17_job_vm *vm, const void *first, size_t first_bytes);
int agxw_g16_job_open_compute(struct agxw_g17_job *job, struct agxw_g17_boot *boot,
                              const struct agxw_g17_job_ops *ops, const uint8_t *gfx_data_view,
                              const struct agxw_g17_job_vm *vm, const void *first,
                              size_t first_bytes);
int agxw_g16_job_prepare_graphics(struct agxw_g17_job *job, const void *command, size_t bytes);
int agxw_g16_job_check_command(struct agxw_g17_job *job, const void *command, size_t command_bytes,
                               int compare,
                               int (*vm_covers)(void *context, uint64_t va, uint64_t size,
                                                int write),
                               void *vm_context, struct agxw_g17_job_refusal *refusal);
int agxw_g16_job_check_compute_vm(struct agxw_g17_job *job,
                                  struct agxw_kernel_uat_mapper *mapper, const void *payload,
                                  size_t bytes);
int agxw_g16_job_check_render_vm(struct agxw_g17_job *job,
                                 struct agxw_kernel_uat_mapper *mapper, const void *payload,
                                 size_t bytes);
int agxw_g16_job_submit(struct agxw_g17_job *job, const void *command, size_t command_bytes,
                        uint64_t tag, const struct agxw_g17_job_expect *expect);
int agxw_g16_job_submit_compute(struct agxw_g17_job *job, const void *payload, size_t bytes,
                                uint64_t tag);
int agxw_g16_job_set_attachments(struct agxw_g17_job *job, const void *vertex, uint32_t vertex_count,
                                 const void *fragment, uint32_t fragment_count,
                                 const void *compute, uint32_t compute_count);
int agxw_g16_job_service(struct agxw_g17_job *job, uint64_t *tag);
int agxw_g16_job_retirement_proven(struct agxw_g17_job *job);
int agxw_g16_job_generation_retired_proven(struct agxw_g17_job *job, uint32_t generation);
int agxw_g16_job_compute_generation_retired_proven(struct agxw_g17_job *job, uint32_t generation);
int agxw_g16_job_can_pipeline(const struct agxw_g17_job *job, const void *command, size_t bytes);
int agxw_g16_job_can_pipeline_compute(const struct agxw_g17_job *job);
/* 1 while the job in flight's last stage reports its completion stamp (firmware or service) at
 * the target, so a short spin of service calls can retire it (G15C's rule); 0 otherwise, and for
 * a pipe's first job, whose 50 ms settle no spin covers. It never retires anything itself. */
int agxw_g16_job_needs_settle(const struct agxw_g17_job *job);
int agxw_g16_job_read_timestamps(const struct agxw_g17_job *job, uint32_t generation,
                                 uint64_t *ta_start, uint64_t *ta_end,
                                 uint64_t *frag_start, uint64_t *frag_end);
int agxw_g16_job_read_compute_timestamps(const struct agxw_g17_job *job, uint32_t generation,
                                         uint64_t *start_out, uint64_t *end_out);

/* ---- Firmware timestamps and soft faults (G6, part 2; FAILURE-MODES-g16g-25g83.md T1-T8, S1-S2) ----------
 * Off by default: read_timestamps and read_compute_timestamps give the CPU counter spans of before G6 (the boot
 * counter before the post and at the retirement, one span for TA and FS), at agxw_g16_job_timestamp_hz = the
 * boot's counter_hz, and GET_PARAMS advertises neither GPU_TIMESTAMPS_PUBLISHED nor SOFT_FAULTS. The J715 start
 * turns them on only behind its registry gates (km/AppleAgxWddmJ715.c AgxwJ715ApplyGates), with the firmware
 * session idle:
 *   firmware timestamps (agxw_g16_job_enable_firmware_timestamps): agx16's its_per_job, so every job's own ITS
 *     (compute start/end; TA start/end, FS start/end) as G15C reads its units' ITS, kept for the last 64
 *     generations of each kind; a pair the firmware did not write, or whose end is before its start, reads 0
 *     (the KMD then writes its "no time"). The KMD converts at AGXW_G16_JOB_ITS_HZ. Each retirement is measured
 *     against the boot counter too (agxw_g16_job_timestamp_calibration);
 *   SOFT_FAULTS: only with the firmware's soft-fault word at 3 (agx16 AGX16_GLOBALS_SOFT_FAULTS).
 * Built and host-tested; untested on the Air (session 191). */
/* The ITS rate the KMD converts at: 24 MHz, unverified on 25G83. Inferred from aura's logged repeated compute
 * runs (windows-boot-air runs/agx16-aura-*.log: the reported ITS ticks span from the first job's start to the
 * last job's end, which fits 24.0 MHz within about 0.3 %); the M4's CPU counter runs at 1 GHz. */
#define AGXW_G16_JOB_ITS_HZ UINT64_C(24000000)
#define AGXW_G16_GATE_TIMESTAMPS 0x1u
#define AGXW_G16_GATE_SOFT_FAULTS 0x2u
/* Firmware timestamps from now on: 0, STATE (no running session) or BUSY (a job in flight). Never turned off. */
int agxw_g16_job_enable_firmware_timestamps(struct agxw_g17_boot *b);
/* 1 when the session reports firmware timestamps. */
int agxw_g16_job_firmware_timestamps(const struct agxw_g17_boot *b);
/* The rate of read_timestamps' and read_compute_timestamps' ticks: AGXW_G16_JOB_ITS_HZ with firmware timestamps,
 * else the boot's counter_hz (24 MHz without one, as AgxwG17rTimestampHz always had it). */
uint64_t agxw_g16_job_timestamp_hz(const struct agxw_g17_boot *b);
/* 1 when the firmware's soft-fault word reads 3 (AGX16_SOFT_FAULTS_ON). */
int agxw_g16_job_soft_faults(const struct agxw_g17_boot *b);
/* The GET_PARAMS feature bits (AGXW_G17_FEATURE_*) the gates (AGXW_G16_GATE_*) may add: GPU_TIMESTAMPS_PUBLISHED
 * with firmware timestamps on, SOFT_FAULTS with the soft-fault word at 3. 0 for gates 0. */
uint64_t agxw_g16_job_gated_features(const struct agxw_g17_boot *b, uint32_t gates);
/* The fault reports (event types 0, 4, 8) agx16 drained this boot, and the last one's first four words (may be
 * NULL): the evidence of an out-of-bounds read under soft faults. */
uint32_t agxw_g16_job_fault_events(const struct agxw_g17_boot *b, uint32_t last[4]);

/* The measurement against the boot counter (CNTVCT on J715), one sample per retirement with a usable ITS:
 * the ITS from the job's start to its end, the counter before its post and at its retirement. In true time the
 * post comes before the start and the end before the retirement, so the first and the latest sample bound the
 * ITS rate: (latest end - first start) ticks over at least (latest post - first retirement) and at most
 * (latest retirement - first post) counter ticks: hz_low and hz_high (UINT64_MAX: no upper bound yet; both 0
 * until two samples). Counts: missing (no usable ITS, or a counter that read backwards between CPUs), backwards
 * (a start before the previous sample's end: one job runs at a time), outside (a job's ITS span, at its_hz,
 * longer than its counter window). The raw first and latest samples also give the epoch offset between ITS and
 * the counter (targets/j715/tools/decode-j715-tscalib.py). Persisted as AgxwJ715TsCalib. */
#define AGXW_G16_TS_CALIB_MAGIC UINT32_C(0x54363147) /* "G16T" */
#define AGXW_G16_TS_CALIB_VERSION 1u
struct agxw_g16_ts_sample {
    uint64_t its_start, its_end;   /* compute: start, end; render: TA start, FS end */
    uint64_t cpu_post, cpu_retire; /* the boot counter before the post and at the retirement */
    uint32_t kind, generation;     /* 1 compute, 2 render (agx16's); the job layer's ordinal of that kind */
};
struct agxw_g16_ts_calib {
    uint32_t magic, version, size;
    uint32_t updates;              /* twice per sample: odd while one is written */
    uint64_t its_hz, counter_hz;
    uint32_t samples, missing, backwards, outside;
    struct agxw_g16_ts_sample first, last;
    uint64_t max_its_span, max_cpu_span; /* the longest job's ITS span and its counter window */
    uint64_t hz_low, hz_high;
};
/* A consistent copy with hz_low and hz_high: 0; STATE (no job, or firmware timestamps off: nothing to persist);
 * BUSY (a sample was being written: try again at the next flush). */
int agxw_g16_job_timestamp_calibration(const struct agxw_g17_job *job, struct agxw_g16_ts_calib *out);
/* hz_low and hz_high from c's samples, counter_hz and first/last, exactly (128-bit products, no compiler helper):
 * both 0 with fewer than two samples, no counter rate, or a latest end not after the first start; hz_high
 * UINT64_MAX when the latest post is not after the first retirement; UINT64_MAX for a quotient past 64 bits. */
void agxw_g16_ts_calib_bounds(struct agxw_g16_ts_calib *c);

/* ---- Session 191's evidence (G6, part 3): what the render room did and which events came ------------------------
 * One record of agx16's pass slot 0 growth (its caps, the chunks each span gained, refusals, allocation failures, the
 * PB blocks the last render wanted past the heap, the bytes each span holds), the renders that reached the room since
 * the job opened (layered ones, the most layers and the largest size, renders that wanted more PB than the heap had)
 * and agx16's event records by type (agx16_session.event_types, last_other_event). The J715 start persists it at
 * every journal flush as AgxwJ715Room (always: diagnostics only; a start deletes an earlier boot's). The flush reads
 * without DeviceLock: every field is an aligned 32- or 64-bit read, so a copy taken while a render grows the room
 * may mix two moments, never a torn word. */
#define AGXW_G16_ROOM_MAGIC UINT32_C(0x4d523647) /* "G6RM" */
#define AGXW_G16_ROOM_VERSION 1u
struct agxw_g16_room_record {
    uint32_t magic, version, size;
    uint32_t max_layers;                         /* the session's layer limit (agx16 room.max_layers) */
    uint32_t cap[3], grown[3];                   /* TPC, tilemap, PB: chunks allowed, chunks added */
    uint32_t chunks, broken;                     /* chunks in all; 1 when a chunk could not be mapped */
    uint32_t calls, refused, alloc_failed, pb_short; /* agx16's room diagnostics (pb_short: the last render's) */
    uint64_t span_bytes[3];                      /* TPC, tilemap, PB heap bytes now (agx16_span_bytes) */
    uint32_t renders, layered_renders, max_render_layers, max_render_width, max_render_height, pb_short_renders;
    uint32_t events, fault_events;               /* agx16's event records drained; the fault, timeout, error ones */
    uint32_t event_types[16];                    /* by type word, 15 and up at [15] */
    uint32_t last_other_event[18];               /* the newest record whose type is not 1 (a stage event) */
};
/* Fills out: 0; STATE (no job or no agx16 session: out zeroed). */
int agxw_g16_job_room_record(const struct agxw_g17_job *job, struct agxw_g16_room_record *out);

int agxw_g16_job_handoff_ready(struct agxw_g17_job *job);
uint32_t agxw_g16_job_collect_objects(struct agxw_g17_job *job,
                                      const struct agxw_g17_job_object **out, uint32_t capacity);
int agxw_g16_job_scrub(struct agxw_g17_job *job);
int agxw_g16_job_rebind_ex(struct agxw_g17_job *job, const struct agxw_g17_job_vm *vm,
                           uint32_t flags);
int agxw_g16_job_handoff_fast(struct agxw_g17_job *job, const struct agxw_g17_job_vm *vm);
int agxw_g16_job_ta_split_ready_at(const struct agxw_g17_job *job, uint32_t expected_outer_head);
void agxw_g16_job_stall_progress(struct agxw_g17_job *job, int snapshot_trace,
                                 struct agxw_g17_stall_progress *out);

/* ---- Same-boot recovery (G4; FAILURE-MODES-g16g-25g83.md R1) -----------------------------------
 * With the session's recovery set (the J715 G17R start sets it), a job whose firmware halts for
 * recovery (FirmwareData phase 1) is no loss: service returns AGXW_G17_JOB_ERR_FIRMWARE with the job
 * still in flight and the boot unfaulted, and the KMD either recovers in place (agxw_g17_job_recover,
 * here agxw_g16_job_recover) or fails stop (agxw_g16_job_fail_stop). A timeout without a phase 1
 * stays a loss. Modelled on agxw_g15_job_recover: (1) the handshake (agxw_g16_boot_recover; agx16
 * clears an unfinished TA stage's TPC storage at phase 1, before its answer), (2) the drain, answering
 * at most AGXW_G16_JOB_RECOVER_MAX_HALTS further halts; the attempt ends within
 * AGXW_G16_JOB_RECOVER_TOTAL_US and each drain within AGXW_G16_JOB_RECOVER_WINDOW_US of its handshake,
 * both checked before every further answer too (G15C skips them there), and a further answer waits at
 * most what is left of the total, so DeviceLock is held that long at most (consumed and idle for 20 ms
 * is drained: aborted work writes no stamps), (3) agx16's resync (the job in flight ends with its
 * ordinal, every completion sign gets the value a finished job leaves, the compute unit and pass slot
 * are scrubbed, the next compute and render install their units again, a new binding generation),
 * then the job layer: the aborted generation counts as done, nothing armed, the next submit needs its
 * own command. Returns 0, STATE (nothing to recover on), FIRMWARE (a handshake or the rings failed) or
 * TIMEOUT (the drain did not end in its window or the total, a further answer that ran out of the
 * total included); the step that ended it is in AgxwG15RecoverDiag. Built and host-tested; untested
 * on the Air (session 189). */
#define AGXW_G16_JOB_RECOVER_MAX_HALTS 32u
#define AGXW_G16_JOB_RECOVER_TOTAL_US 1500000u
#define AGXW_G16_JOB_RECOVER_WINDOW_US 500000u
#define AGXW_G16_JOB_RECOVER_IDLE_US 20000u
int agxw_g16_job_recover(struct agxw_g17_job *job);
/* A recovery that failed or was not tried: the job in flight dropped, the job and the boot faulted
 * (S1 published, the ASC stopped), as every other loss. */
void agxw_g16_job_fail_stop(struct agxw_g17_job *job, int status, uint64_t detail);
/* The backend's recovery hooks (struct agxw_g16_backend handshake and phase) on the session its
 * session hook names; the KMD's J715 backend wires them. */
struct agxw_g16_halt;
int agxw_g16_job_backend_handshake(struct agxw_g17_boot *b, int has_inflight,
                                   void (*on_phase1)(void *ctx), void *ctx, uint32_t limit_us,
                                   struct agxw_g16_halt *out);
uint32_t agxw_g16_job_backend_phase(struct agxw_g17_boot *b);

#if defined(__cplusplus)
}
#endif
#endif /* AGXW_G16_JOB_H */
