/* SPDX-License-Identifier: MIT */
/*
 * The G16G job backend's entry points for host suites that link core/agxw_agx3_job.c
 * without the agx16 core (agxw-g17-pipeline): their boots never set config.g16, so the
 * dispatcher never calls these. Each refuses or reports nothing.
 */
#include "agxw_g16_job.h"

int agxw_g16_job_open(struct agxw_g17_job *job, struct agxw_g17_boot *boot,
                      const struct agxw_g17_job_ops *ops, const uint8_t *gfx_data_view,
                      const struct agxw_g17_job_vm *vm, const void *first, size_t first_bytes)
{
    (void)job, (void)boot, (void)ops, (void)gfx_data_view, (void)vm, (void)first,
        (void)first_bytes;
    return AGXW_G17_JOB_ERR_UNSUPPORTED;
}

int agxw_g16_job_open_compute(struct agxw_g17_job *job, struct agxw_g17_boot *boot,
                              const struct agxw_g17_job_ops *ops, const uint8_t *gfx_data_view,
                              const struct agxw_g17_job_vm *vm, const void *first,
                              size_t first_bytes)
{
    (void)job, (void)boot, (void)ops, (void)gfx_data_view, (void)vm, (void)first,
        (void)first_bytes;
    return AGXW_G17_JOB_ERR_UNSUPPORTED;
}

int agxw_g16_job_prepare_graphics(struct agxw_g17_job *job, const void *command, size_t bytes)
{
    (void)job, (void)command, (void)bytes;
    return AGXW_G17_JOB_ERR_UNSUPPORTED;
}

int agxw_g16_job_check_command(struct agxw_g17_job *job, const void *command, size_t command_bytes,
                               int compare,
                               int (*vm_covers)(void *context, uint64_t va, uint64_t size,
                                                int write),
                               void *vm_context, struct agxw_g17_job_refusal *refusal)
{
    (void)job, (void)command, (void)command_bytes, (void)compare, (void)vm_covers,
        (void)vm_context, (void)refusal;
    return AGXW_G17_JOB_ERR_UNSUPPORTED;
}

int agxw_g16_job_check_compute_vm(struct agxw_g17_job *job,
                                  struct agxw_kernel_uat_mapper *mapper, const void *payload,
                                  size_t bytes)
{
    (void)job, (void)mapper, (void)payload, (void)bytes;
    return AGXW_G17_JOB_ERR_UNSUPPORTED;
}

int agxw_g16_job_check_render_vm(struct agxw_g17_job *job,
                                 struct agxw_kernel_uat_mapper *mapper, const void *payload,
                                 size_t bytes)
{
    (void)job, (void)mapper, (void)payload, (void)bytes;
    return AGXW_G17_JOB_ERR_UNSUPPORTED;
}

int agxw_g16_job_submit(struct agxw_g17_job *job, const void *command, size_t command_bytes,
                        uint64_t tag, const struct agxw_g17_job_expect *expect)
{
    (void)job, (void)command, (void)command_bytes, (void)tag, (void)expect;
    return AGXW_G17_JOB_ERR_UNSUPPORTED;
}

int agxw_g16_job_submit_compute(struct agxw_g17_job *job, const void *payload, size_t bytes,
                                uint64_t tag)
{
    (void)job, (void)payload, (void)bytes, (void)tag;
    return AGXW_G17_JOB_ERR_UNSUPPORTED;
}

int agxw_g16_job_set_attachments(struct agxw_g17_job *job, const void *vertex, uint32_t vertex_count,
                                 const void *fragment, uint32_t fragment_count,
                                 const void *compute, uint32_t compute_count)
{
    (void)job, (void)vertex, (void)vertex_count, (void)fragment, (void)fragment_count,
        (void)compute, (void)compute_count;
    return AGXW_G17_JOB_ERR_UNSUPPORTED;
}

int agxw_g16_job_service(struct agxw_g17_job *job, uint64_t *tag)
{
    (void)job, (void)tag;
    return AGXW_G17_JOB_SERVICE_IDLE;
}

int agxw_g16_job_retirement_proven(struct agxw_g17_job *job)
{
    (void)job;
    return 0;
}

int agxw_g16_job_generation_retired_proven(struct agxw_g17_job *job, uint32_t generation)
{
    (void)job, (void)generation;
    return 0;
}

int agxw_g16_job_compute_generation_retired_proven(struct agxw_g17_job *job, uint32_t generation)
{
    (void)job, (void)generation;
    return 0;
}

int agxw_g16_job_can_pipeline(const struct agxw_g17_job *job, const void *command, size_t bytes)
{
    (void)job, (void)command, (void)bytes;
    return 0;
}

int agxw_g16_job_can_pipeline_compute(const struct agxw_g17_job *job)
{
    (void)job;
    return 0;
}

int agxw_g16_job_needs_settle(const struct agxw_g17_job *job)
{
    (void)job;
    return 0;
}

int agxw_g16_job_read_timestamps(const struct agxw_g17_job *job, uint32_t generation,
                                 uint64_t *ta_start, uint64_t *ta_end,
                                 uint64_t *frag_start, uint64_t *frag_end)
{
    (void)job, (void)generation, (void)ta_start, (void)ta_end, (void)frag_start, (void)frag_end;
    return 0;
}

int agxw_g16_job_read_compute_timestamps(const struct agxw_g17_job *job, uint32_t generation,
                                         uint64_t *start_out, uint64_t *end_out)
{
    (void)job, (void)generation, (void)start_out, (void)end_out;
    return 0;
}

int agxw_g16_job_handoff_ready(struct agxw_g17_job *job)
{
    (void)job;
    return 0;
}

uint32_t agxw_g16_job_collect_objects(struct agxw_g17_job *job,
                                      const struct agxw_g17_job_object **out, uint32_t capacity)
{
    (void)job, (void)out, (void)capacity;
    return 0u;
}

int agxw_g16_job_scrub(struct agxw_g17_job *job)
{
    (void)job;
    return AGXW_G17_JOB_ERR_UNSUPPORTED;
}

int agxw_g16_job_rebind_ex(struct agxw_g17_job *job, const struct agxw_g17_job_vm *vm,
                           uint32_t flags)
{
    (void)job, (void)vm, (void)flags;
    return AGXW_G17_JOB_ERR_UNSUPPORTED;
}

int agxw_g16_job_handoff_fast(struct agxw_g17_job *job, const struct agxw_g17_job_vm *vm)
{
    (void)job, (void)vm;
    return AGXW_G17_JOB_ERR_UNSUPPORTED;
}

int agxw_g16_job_ta_split_ready_at(const struct agxw_g17_job *job, uint32_t expected_outer_head)
{
    (void)job, (void)expected_outer_head;
    return 0;
}

void agxw_g16_job_stall_progress(struct agxw_g17_job *job, int snapshot_trace,
                                 struct agxw_g17_stall_progress *out)
{
    (void)job, (void)snapshot_trace, (void)out;
}

int agxw_g16_job_recover(struct agxw_g17_job *job)
{
    (void)job;
    return AGXW_G17_JOB_ERR_STATE;
}

void agxw_g16_job_fail_stop(struct agxw_g17_job *job, int status, uint64_t detail)
{
    (void)job, (void)status, (void)detail;
}
