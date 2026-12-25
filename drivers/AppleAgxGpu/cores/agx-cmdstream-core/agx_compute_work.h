/* SPDX-License-Identifier: MIT */
#ifndef NTASI_AGX_COMPUTE_WORK_H
#define NTASI_AGX_COMPUTE_WORK_H

/*
 * Byte-exact T6020/G14X firmware-13.5 RunCompute WorkCommand and
 * microsequence materializer. The layout and values mirror Linux Asahi
 * commit 030248d39b401c94695c9f7df2fed630d35120cd fw/{compute,job,microseq}.rs
 * and queue/compute.rs. This module writes caller-owned buffers only;
 * allocation, UAT ownership, cache maintenance, ring publication, and the
 * doorbell transaction remain the KMD's responsibility.
 */

#include "agx_submit_plan.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define NTASI_AGX_G14X_COMPUTE_WORK_SIZE 0x87cu
#define NTASI_AGX_G14X_COMPUTE_MICROSEQ_SIZE 0x1f8u
#define NTASI_AGX_G14X_COMPUTE_MICROSEQ_TS_SIZE 0x270u
#define NTASI_AGX_T6020_COMPUTE_PREEMPT1_SIZE 0x25980u
#define NTASI_AGX_T6020_COMPUTE_PREEMPT_SIZE \
    (NTASI_AGX_T6020_COMPUTE_PREEMPT1_SIZE + 4u * (uint32_t)sizeof(uint64_t))
#define NTASI_AGX_G14X_COMPUTE_REGISTER_COUNT 12u

/* G13 fw 13.5, fw/compute.rs G < G14X and hw/t600x.rs. */
#define NTASI_AGX_G13_COMPUTE_WORK_SIZE 0x31cu
#define NTASI_AGX_G13_COMPUTE_MICROSEQ_SIZE 0x1f0u
#define NTASI_AGX_G13_COMPUTE_MICROSEQ_TS_SIZE 0x268u
#define NTASI_AGX_T6000_COMPUTE_PREEMPT1_SIZE 0x3bd00u
#define NTASI_AGX_T6000_COMPUTE_PREEMPT_SIZE \
    (NTASI_AGX_T6000_COMPUTE_PREEMPT1_SIZE + 4u * (uint32_t)sizeof(uint64_t))

/* RunCompute V13_5/G14X offsets, independently checked with a repr(C)
 * layout probe using packed(1) firmware pointer/U64 wrappers. */
#define NTASI_AGX_G14X_CP_NOTIFIER 0x014u
#define NTASI_AGX_G14X_CP_UNK_POINTEE 0x01cu
#define NTASI_AGX_G14X_CP_REGISTERS 0x020u
#define NTASI_AGX_G14X_CP_REGISTERS_ADDR 0x720u
#define NTASI_AGX_G14X_CP_REGISTER_COUNT 0x728u
#define NTASI_AGX_G14X_CP_REGISTER_LENGTH 0x72au
#define NTASI_AGX_G14X_CP_MICROSEQUENCE 0x750u
#define NTASI_AGX_G14X_CP_MICROSEQUENCE_SIZE 0x758u
#define NTASI_AGX_G14X_CP_JOB_PARAMS2 0x75cu
#define NTASI_AGX_G14X_CP_ENCODER_PARAMS 0x7bcu
#define NTASI_AGX_G14X_CP_JOB_META 0x7e4u
#define NTASI_AGX_G14X_CP_COMMAND_TIME 0x810u
#define NTASI_AGX_G14X_CP_TIMESTAMP_POINTERS 0x818u
#define NTASI_AGX_G14X_CP_USER_TIMESTAMP_POINTERS 0x828u
#define NTASI_AGX_G14X_CP_CLIENT_SEQUENCE 0x838u
#define NTASI_AGX_G14X_CP_CONTEXT_STORE_REQ 0x841u
#define NTASI_AGX_G14X_CP_CONTEXT_STORE_COMPL 0x849u
#define NTASI_AGX_G14X_CP_UNK_FLAG 0x865u

/* RunCompute V13_5/G13 offsets from the same repr(C) probe with
 * fw/compute.rs G < G14X fields. */
#define NTASI_AGX_G13_CP_NOTIFIER 0x014u
#define NTASI_AGX_G13_CP_JOB_PARAMS1 0x070u
#define NTASI_AGX_G13_CP_MICROSEQUENCE 0x1f0u
#define NTASI_AGX_G13_CP_JOB_PARAMS2 0x1fcu
#define NTASI_AGX_G13_CP_ENCODER_PARAMS 0x25cu
#define NTASI_AGX_G13_CP_JOB_META 0x284u
#define NTASI_AGX_G13_CP_COMMAND_TIME 0x2b0u
#define NTASI_AGX_G13_CP_TIMESTAMP_POINTERS 0x2b8u
#define NTASI_AGX_G13_CP_USER_TIMESTAMP_POINTERS 0x2c8u
#define NTASI_AGX_G13_CP_CLIENT_SEQUENCE 0x2d8u
#define NTASI_AGX_G13_CP_CONTEXT_STORE_REQ 0x2e1u
#define NTASI_AGX_G13_CP_CONTEXT_STORE_COMPL 0x2e9u
#define NTASI_AGX_G13_CP_UNK_FLAG 0x305u

enum ntasi_agx_compute_work_status {
    NTASI_AGX_COMPUTE_WORK_OK = 0,
    NTASI_AGX_COMPUTE_WORK_ERR_ARGUMENT = -1,
    NTASI_AGX_COMPUTE_WORK_ERR_RANGE = -2,
    NTASI_AGX_COMPUTE_WORK_ERR_OVERLAP = -3,
    NTASI_AGX_COMPUTE_WORK_ERR_STREAM = -4,
};

struct ntasi_agx_g14x_compute_config {
    /* NTASI_AGX_GPU_GENERATION_DEFAULT keeps the G14X layout. */
    uint32_t gpu_generation;
    uint64_t work_command_dva;
    uint64_t microsequence_dva;
    uint64_t notifier_dva;
    uint64_t queue_info_dva;
    uint64_t stats_dva;
    uint64_t preempt_dva;
    uint64_t preempt_size;
    uint64_t timestamps_dva; /* 16-byte JobTimestamps object */
    uint64_t stamp_dva;
    uint64_t fw_stamp_dva;

    uint32_t queue_id;
    uint32_t vm_slot;
    uint64_t counter;
    uint64_t event_seq;
    uint32_t stamp_value;
    uint32_t event_slot;
    bool flush_stamps;

    uint64_t cdm_ctrl_stream_base;
    uint64_t cdm_ctrl_stream_end;
    uint64_t usc_exec_base;
    uint32_t helper_binary;
    uint64_t helper_data;
    uint32_t helper_cfg;
    uint64_t sampler_heap;
    uint32_t sampler_count;

    uint64_t user_timestamp_start_dva;
    uint64_t user_timestamp_end_dva;
    const struct ntasi_agx_submit_attachment_set *attachments;
};

struct ntasi_agx_g14x_compute_blob {
    uint8_t *data;
    size_t size;
};

struct ntasi_agx_g14x_compute_buffers {
    struct ntasi_agx_g14x_compute_blob work_command;
    struct ntasi_agx_g14x_compute_blob microsequence;
};

size_t ntasi_agx_g14x_compute_microsequence_size(bool has_user_timestamps);
size_t ntasi_agx_compute_work_size(uint32_t gpu_generation);
size_t ntasi_agx_compute_microsequence_size(uint32_t gpu_generation,
                                            bool has_user_timestamps);
size_t ntasi_agx_compute_preempt_size(uint32_t gpu_generation);

int ntasi_agx_g14x_compute_work_validate(
    const struct ntasi_agx_g14x_compute_config *config,
    const struct ntasi_agx_g14x_compute_buffers *buffers);

/* Validates the complete config and both CPU/DVA output extents before
 * mutating either output buffer. */
int ntasi_agx_g14x_compute_work_init(
    const struct ntasi_agx_g14x_compute_config *config,
    const struct ntasi_agx_g14x_compute_buffers *buffers);

#endif /* NTASI_AGX_COMPUTE_WORK_H */
