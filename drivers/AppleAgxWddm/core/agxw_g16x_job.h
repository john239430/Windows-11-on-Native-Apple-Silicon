/* SPDX-License-Identifier: MIT */
#ifndef AGXW_G16X_JOB_H
#define AGXW_G16X_JOB_H
/*
 * T6040 (M4 Pro, G16S) and T6041 (M4 Max, G16C) 26B123 single-ASC HAL200 DUAL
 * kick render & compute job engine. WDK-free and polled. Dispatched from
 * core/agxw_agx3_job.c when boot->config.is_g16x != 0.
 *
 * Clean-room C11 port of public aurora-silicon/linux
 * drivers/gpu/drm/asahi/g17/fw/{queue.rs,kick.rs,render.rs,compute.rs,
 * buffer.rs,context.rs,channels.rs,variant.rs}
 * (GPL-2.0-only OR MIT, MIT option used).
 */
#include <stddef.h>
#include <stdint.h>
#include "agxw_agx3_job.h"

#if defined(__cplusplus)
extern "C" {
#endif

int agxw_g16x_job_open(struct agxw_g17_job *job, struct agxw_g17_boot *boot,
                       const struct agxw_g17_job_ops *ops, const uint8_t *gfx_data_view,
                       const struct agxw_g17_job_vm *vm, const void *first, size_t first_bytes);

int agxw_g16x_job_open_compute(struct agxw_g17_job *job, struct agxw_g17_boot *boot,
                               const struct agxw_g17_job_ops *ops, const uint8_t *gfx_data_view,
                               const struct agxw_g17_job_vm *vm, const void *first,
                               size_t first_bytes);

int agxw_g16x_job_prepare_graphics(struct agxw_g17_job *job, const void *command, size_t bytes);

int agxw_g16x_job_check_command(struct agxw_g17_job *job, const void *command,
                                size_t command_bytes, int compare,
                                int (*vm_covers)(void *context, uint64_t va, uint64_t size,
                                                 int write),
                                void *vm_context, struct agxw_g17_job_refusal *refusal);

int agxw_g16x_job_check_compute_vm(struct agxw_g17_job *job,
                                   struct agxw_kernel_uat_mapper *mapper, const void *payload,
                                   size_t bytes);

int agxw_g16x_job_check_render_vm(struct agxw_g17_job *job,
                                  struct agxw_kernel_uat_mapper *mapper, const void *payload,
                                  size_t bytes);

int agxw_g16x_job_submit(struct agxw_g17_job *job, const void *command, size_t command_bytes,
                         uint64_t tag, const struct agxw_g17_job_expect *expect);

int agxw_g16x_job_submit_compute(struct agxw_g17_job *job, const void *payload, size_t bytes,
                                 uint64_t tag);

int agxw_g16x_job_service(struct agxw_g17_job *job, uint64_t *tag);
int agxw_g16x_job_recover(struct agxw_g17_job *job);

int agxw_g16x_job_retirement_proven(struct agxw_g17_job *job);
int agxw_g16x_job_generation_retired_proven(struct agxw_g17_job *job, uint32_t generation);
int agxw_g16x_job_compute_generation_retired_proven(struct agxw_g17_job *job, uint32_t generation);
int agxw_g16x_job_can_pipeline(const struct agxw_g17_job *job, const void *command, size_t bytes);
int agxw_g16x_job_can_pipeline_compute(const struct agxw_g17_job *job);
int agxw_g16x_job_can_pipeline_compute_cmd(const struct agxw_g17_job *job, const void *payload,
                                           size_t bytes);
int agxw_g16x_job_needs_settle(const struct agxw_g17_job *job);
int agxw_g16x_job_tail_needs_settle(const struct agxw_g17_job *job);
int agxw_g16x_job_read_timestamps(const struct agxw_g17_job *job, uint32_t generation,
                                  uint64_t *ta_start, uint64_t *ta_end,
                                  uint64_t *frag_start, uint64_t *frag_end);
int agxw_g16x_job_read_compute_timestamps(const struct agxw_g17_job *job, uint32_t generation,
                                          uint64_t *start_out, uint64_t *end_out);
int agxw_g16x_job_handoff_ready(struct agxw_g17_job *job);

uint32_t agxw_g16x_job_collect_objects(struct agxw_g17_job *job,
                                       const struct agxw_g17_job_object **out, uint32_t capacity);
int agxw_g16x_job_scrub(struct agxw_g17_job *job);
int agxw_g16x_job_rebind_ex(struct agxw_g17_job *job, const struct agxw_g17_job_vm *vm,
                            uint32_t flags);
int agxw_g16x_job_handoff_fast(struct agxw_g17_job *job, const struct agxw_g17_job_vm *vm);
int agxw_g16x_job_ta_split_ready_at(const struct agxw_g17_job *job, uint32_t expected_outer_head);
void agxw_g16x_job_stall_progress(struct agxw_g17_job *job, int snapshot_trace,
                                  struct agxw_g17_stall_progress *out);

#if defined(__cplusplus)
}
#endif
#endif /* AGXW_G16X_JOB_H */
