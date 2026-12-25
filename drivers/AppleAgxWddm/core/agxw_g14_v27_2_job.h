/* SPDX-License-Identifier: MIT */
#ifndef AGXW_G14_V27_2_JOB_H
#define AGXW_G14_V27_2_JOB_H
/*
 * J313 (T8103, Apple M1 G13G, macOS 27.2.1 / 26B131 / RTKit v12)
 * render & compute job engine, WDK-free and polled.
 *
 * Dispatched from core/agxw_agx3_job.c when boot->config.is_g14_v27_2 != 0.
 * Implements Linux's hardware-verified g14_v27_2 (26B131) G13G render/compute
 * submission, tiling parameter calculation, dynamic parameter buffer growth
 * (InitBuffer Rebuild/Grow + synchronous GrowTVB reply), persistent TA/FS/CP
 * queues, 48-slot double-buffered command pool, and 4-phase same-boot recovery.
 */
#include <stddef.h>
#include <stdint.h>
#include "agxw_agx3_job.h"

#if defined(__cplusplus)
extern "C" {
#endif

int agxw_g14_v27_2_job_open(struct agxw_g17_job *job, struct agxw_g17_boot *boot,
                            const struct agxw_g17_job_ops *ops, const uint8_t *gfx_data_view,
                            const struct agxw_g17_job_vm *vm, const void *first,
                            size_t first_bytes);

int agxw_g14_v27_2_job_open_compute(struct agxw_g17_job *job, struct agxw_g17_boot *boot,
                                    const struct agxw_g17_job_ops *ops,
                                    const uint8_t *gfx_data_view,
                                    const struct agxw_g17_job_vm *vm, const void *first,
                                    size_t first_bytes);

int agxw_g14_v27_2_job_prepare_graphics(struct agxw_g17_job *job, const void *command,
                                        size_t bytes);

int agxw_g14_v27_2_job_check_command(
    struct agxw_g17_job *job, const void *command, size_t command_bytes, int compare,
    int (*vm_covers)(void *context, uint64_t va, uint64_t size, int write), void *vm_context,
    struct agxw_g17_job_refusal *refusal);

int agxw_g14_v27_2_job_check_compute(struct agxw_g17_job *job, const void *payload, size_t bytes);

int agxw_g14_v27_2_job_check_compute_vm(struct agxw_g17_job *job,
                                        struct agxw_kernel_uat_mapper *mapper, const void *payload,
                                        size_t bytes);

int agxw_g14_v27_2_job_check_render_vm(struct agxw_g17_job *job,
                                       struct agxw_kernel_uat_mapper *mapper, const void *payload,
                                       size_t bytes);

int agxw_g14_v27_2_job_submit(struct agxw_g17_job *job, const void *command, size_t command_bytes,
                              uint64_t tag, const struct agxw_g17_job_expect *expect);

int agxw_g14_v27_2_job_submit_compute(struct agxw_g17_job *job, const void *payload, size_t bytes,
                                      uint64_t tag);

void agxw_g14_v27_2_job_set_usc_base(struct agxw_g17_job *job, uint64_t usc_base);
void agxw_g14_v27_2_job_set_barriers(struct agxw_g17_job *job, uint32_t submit_fence,
                                     uint16_t vdm_barrier, uint16_t cdm_barrier);
void agxw_g14_v27_2_job_set_barriers_ctx(struct agxw_g17_job *job, uint32_t submit_fence,
                                         uint32_t context_id, uint16_t vdm_barrier,
                                         uint16_t cdm_barrier);
void agxw_g14_v27_2_job_set_cluster_ta_mode(struct agxw_g17_job *job, uint32_t mode);

int agxw_g14_v27_2_job_service(struct agxw_g17_job *job, uint64_t *tag);
int agxw_g14_v27_2_job_recover(struct agxw_g17_job *job);
void agxw_g14_v27_2_job_fail_stop(struct agxw_g17_job *job, int status, uint64_t detail);

int agxw_g14_v27_2_job_retirement_proven(struct agxw_g17_job *job);
int agxw_g14_v27_2_job_generation_retired_proven(struct agxw_g17_job *job, uint32_t generation);
int agxw_g14_v27_2_job_compute_generation_retired_proven(struct agxw_g17_job *job,
                                                         uint32_t generation);
int agxw_g14_v27_2_job_can_pipeline(const struct agxw_g17_job *job, const void *command,
                                    size_t bytes);
int agxw_g14_v27_2_job_can_pipeline_compute(const struct agxw_g17_job *job);
int agxw_g14_v27_2_job_can_pipeline_compute_cmd(const struct agxw_g17_job *job, const void *payload,
                                                size_t bytes);
int agxw_g14_v27_2_job_needs_settle(const struct agxw_g17_job *job);
int agxw_g14_v27_2_job_tail_needs_settle(const struct agxw_g17_job *job);
int agxw_g14_v27_2_job_read_timestamps(const struct agxw_g17_job *job, uint32_t generation,
                                       uint64_t *ta_start, uint64_t *ta_end,
                                       uint64_t *frag_start, uint64_t *frag_end);
int agxw_g14_v27_2_job_read_compute_timestamps(const struct agxw_g17_job *job, uint32_t generation,
                                               uint64_t *start_out, uint64_t *end_out);
int agxw_g14_v27_2_job_handoff_ready(struct agxw_g17_job *job);

uint32_t agxw_g14_v27_2_job_collect_objects(struct agxw_g17_job *job,
                                            const struct agxw_g17_job_object **out,
                                            uint32_t capacity);

int agxw_g14_v27_2_job_scrub(struct agxw_g17_job *job);

int agxw_g14_v27_2_job_rebind_ex(struct agxw_g17_job *job, const struct agxw_g17_job_vm *vm,
                                 uint32_t flags);

int agxw_g14_v27_2_job_handoff_fast(struct agxw_g17_job *job, const struct agxw_g17_job_vm *vm);

int agxw_g14_v27_2_job_ta_split_ready_at(const struct agxw_g17_job *job,
                                         uint32_t expected_outer_head);

void agxw_g14_v27_2_job_stall_progress(struct agxw_g17_job *job, int snapshot_trace,
                                       struct agxw_g17_stall_progress *out);

uint32_t agxw_g14_v27_2_job_copy_fault_work_regs(const struct agxw_g17_job *job, uint8_t *dst,
                                                 size_t dst_cap, uint32_t *out_cdm_len);

#if defined(__cplusplus)
}
#endif
#endif /* AGXW_G14_V27_2_JOB_H */
