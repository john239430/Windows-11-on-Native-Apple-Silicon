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
