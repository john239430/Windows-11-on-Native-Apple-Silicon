/* SPDX-License-Identifier: MIT */
#ifndef AGXW_G15_JOB_H
#define AGXW_G15_JOB_H
/*
 * J516c (T6031, M3 Max, G15C, macOS 27.2 / 26B123 / RTKit-3514.41.1)
 * render & compute job engine, WDK-free and polled.
 *
 * Dispatched from core/agxw_agx3_job.c when boot->config.is_g15c != 0.
 * Implements the exact 26B123 single-ASC HAL200 work/microsequence/QueueInfo/
 * PB/UMA ABI verified on live J516c hardware and T6031 G15C 4-cluster
 * hardware register sets (0x10061/0x10069/0x10071 USC_EXEC_BASE = 0x100_0000_0000).
 */
#include <stddef.h>
#include <stdint.h>
#include "agxw_agx3_job.h"

#if defined(__cplusplus)
extern "C" {
#endif

int agxw_g15_job_open(struct agxw_g17_job *job, struct agxw_g17_boot *boot,
                      const struct agxw_g17_job_ops *ops, const uint8_t *gfx_data_view,
                      const struct agxw_g17_job_vm *vm, const void *first, size_t first_bytes);

int agxw_g15_job_open_compute(struct agxw_g17_job *job, struct agxw_g17_boot *boot,
                              const struct agxw_g17_job_ops *ops, const uint8_t *gfx_data_view,
                              const struct agxw_g17_job_vm *vm, const void *first,
                              size_t first_bytes);

int agxw_g15_job_prepare_graphics(struct agxw_g17_job *job, const void *command, size_t bytes);

int agxw_g15_job_check_command(struct agxw_g17_job *job, const void *command, size_t command_bytes,
                               int compare,
                               int (*vm_covers)(void *context, uint64_t va, uint64_t size,
                                                int write),
                               void *vm_context, struct agxw_g17_job_refusal *refusal);

int agxw_g15_job_check_compute(struct agxw_g17_job *job, const void *payload, size_t bytes);

int agxw_g15_job_check_compute_vm(struct agxw_g17_job *job,
                                  struct agxw_kernel_uat_mapper *mapper, const void *payload,
                                  size_t bytes);

int agxw_g15_job_check_render_vm(struct agxw_g17_job *job,
                                 struct agxw_kernel_uat_mapper *mapper, const void *payload,
                                 size_t bytes);

int agxw_g15_job_submit(struct agxw_g17_job *job, const void *command, size_t command_bytes,
                        uint64_t tag, const struct agxw_g17_job_expect *expect);

int agxw_g15_job_submit_compute(struct agxw_g17_job *job, const void *payload, size_t bytes,
                                uint64_t tag);
int agxw_g15_job_flush_doorbell(struct agxw_g17_job *job);

void agxw_g15_job_set_barriers(struct agxw_g17_job *job, uint32_t submit_fence,
                               uint16_t vdm_barrier, uint16_t cdm_barrier);
void agxw_g15_job_set_barriers_ctx(struct agxw_g17_job *job, uint32_t submit_fence,
                                   uint64_t context_key,
                                   uint16_t vdm_barrier, uint16_t cdm_barrier);
void agxw_g15_job_set_cross_slot_barrier(struct agxw_g17_job *job);
void agxw_g15_job_forget_vm(struct agxw_g17_job *job, uint64_t vm_ttb0);
void agxw_g15_job_set_cluster_ta_mode(struct agxw_g17_job *job, uint32_t mode);
void agxw_g15_job_set_barrier_mode(struct agxw_g17_job *job, uint32_t mode);
void agxw_g15_job_set_scrub_mode(struct agxw_g17_job *job, uint32_t mode);

int agxw_g15_job_service(struct agxw_g17_job *job, uint64_t *tag);
int agxw_g15_job_recover(struct agxw_g17_job *job);
void agxw_g15_job_fail_stop(struct agxw_g17_job *job, int status, uint64_t detail);

int agxw_g15_job_retirement_proven(struct agxw_g17_job *job);
int agxw_g15_job_generation_retired_proven(struct agxw_g17_job *job, uint32_t generation);
int agxw_g15_job_compute_generation_retired_proven(struct agxw_g17_job *job, uint32_t generation);
int agxw_g15_job_can_pipeline(const struct agxw_g17_job *job, const void *command, size_t bytes);
int agxw_g15_job_can_pipeline_compute(const struct agxw_g17_job *job);
int agxw_g15_job_can_pipeline_compute_cmd(const struct agxw_g17_job *job, const void *payload,
                                          size_t bytes);
int agxw_g15_job_needs_settle(const struct agxw_g17_job *job);
int agxw_g15_job_tail_needs_settle(const struct agxw_g17_job *job);
int agxw_g15_job_read_timestamps(const struct agxw_g17_job *job, uint32_t generation,
                                 uint64_t *ta_start, uint64_t *ta_end,
                                 uint64_t *frag_start, uint64_t *frag_end);
int agxw_g15_job_read_compute_timestamps(const struct agxw_g17_job *job, uint32_t generation,
                                         uint64_t *start_out, uint64_t *end_out);
int agxw_g15_job_handoff_ready(struct agxw_g17_job *job);

uint32_t agxw_g15_job_collect_objects(struct agxw_g17_job *job,
                                      const struct agxw_g17_job_object **out, uint32_t capacity);

int agxw_g15_job_scrub(struct agxw_g17_job *job);

int agxw_g15_job_rebind_ex(struct agxw_g17_job *job, const struct agxw_g17_job_vm *vm,
                           uint32_t flags);

int agxw_g15_job_handoff_fast(struct agxw_g17_job *job, const struct agxw_g17_job_vm *vm);

int agxw_g15_job_ta_split_ready_at(const struct agxw_g17_job *job, uint32_t expected_outer_head);

void agxw_g15_job_stall_progress(struct agxw_g17_job *job, int snapshot_trace,
                                 struct agxw_g17_stall_progress *out);

uint32_t agxw_g15_job_copy_fault_work_regs(const struct agxw_g17_job *job, uint8_t *dst,
                                           size_t dst_cap, uint32_t *out_cdm_len);

void agxw_g15_job_record_fault_log(struct agxw_g17_job *job, uint32_t pid, int32_t result);

#if defined(__cplusplus)
}
#endif
#endif /* AGXW_G15_JOB_H */
