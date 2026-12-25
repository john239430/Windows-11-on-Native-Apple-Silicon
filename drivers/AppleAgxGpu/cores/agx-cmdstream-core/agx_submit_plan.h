/* SPDX-License-Identifier: MIT */
#ifndef NTASI_AGX_SUBMIT_PLAN_H
#define NTASI_AGX_SUBMIT_PLAN_H

/*
 * Allocation-free, two-pass translation plan for drm_asahi SUBMIT cmdbufs.
 * It mirrors Linux Asahi queue/mod.rs parsing and the fixed validation in
 * queue/{render,compute}.rs without allocating firmware WorkCommands.
 */

#include "../kmd-uapi-core/kmd_uapi.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define NTASI_AGX_SUBMIT_MAX_HW_COMMANDS 64u
#define NTASI_AGX_SUBMIT_MAX_ATTACHMENTS 16u

/* 0 keeps the shipped T6020/G14X firmware-13.5 layouts. Only 13 selects the
 * G13/G13S variants in fw/{compute,vertex,fragment,microseq}.rs. */
#define NTASI_AGX_GPU_GENERATION_DEFAULT 0u
#define NTASI_AGX_GPU_GENERATION_G13 13u
#define NTASI_AGX_GPU_GENERATION_G14X 14u

enum ntasi_agx_submit_plan_status {
    NTASI_AGX_SUBMIT_PLAN_OK = 0,
    NTASI_AGX_SUBMIT_PLAN_ERR_ARGUMENT = -1,
    NTASI_AGX_SUBMIT_PLAN_ERR_TRUNCATED = -2,
    NTASI_AGX_SUBMIT_PLAN_ERR_COMMAND = -3,
    NTASI_AGX_SUBMIT_PLAN_ERR_COUNT = -4,
    NTASI_AGX_SUBMIT_PLAN_ERR_BARRIER = -5,
    NTASI_AGX_SUBMIT_PLAN_ERR_ATTACHMENT = -6,
    NTASI_AGX_SUBMIT_PLAN_ERR_RENDER = -7,
    NTASI_AGX_SUBMIT_PLAN_ERR_COMPUTE = -8,
};

struct ntasi_agx_submit_attachment {
    uint64_t address;
    uint32_t cache_lines;
    uint16_t unk_c;
    uint16_t unk_e;
};

struct ntasi_agx_submit_attachment_set {
    uint32_t count;
    struct ntasi_agx_submit_attachment items[NTASI_AGX_SUBMIT_MAX_ATTACHMENTS];
};

struct ntasi_agx_submit_hw_command {
    uint16_t cmd_type;
    uint16_t payload_size;
    uint32_t stream_index; /* one-based, including synthetic attachment records */
    uint32_t payload_offset;
    uint8_t explicit_barrier_mask; /* bit 0 VDM, bit 1 CDM; only emitted barriers */
    bool flush_stamps;
    uint16_t explicit_barrier_index[2]; /* source event index, VDM/CDM */
    union {
        struct ntasi_kmd_uapi_cmd_render render;
        struct ntasi_kmd_uapi_cmd_compute compute;
    } payload;
    struct ntasi_agx_submit_attachment_set attachments[2];
};

struct ntasi_agx_submit_plan {
    uint32_t hardware_command_count;
    uint32_t stream_record_count;
    uint32_t notification_count;
    uint32_t command_count[3]; /* vertex, fragment, compute ring entries */
    uint32_t event_count[3];   /* vertex, fragment, compute stamp increments */
    uint32_t optional_vertex_init_count;
    struct ntasi_agx_submit_hw_command commands[NTASI_AGX_SUBMIT_MAX_HW_COMMANDS];
};

/*
 * prior_*_event describes whether barrier index zero has a real event from a
 * previous submit. The function validates the entire stream without touching
 * `out`, then performs a second deterministic pass to materialize the plan.
 */
int ntasi_agx_submit_plan_build(const uint8_t *cmdbuf, size_t cmdbuf_size,
                                bool prior_render_event, bool prior_compute_event,
                                struct ntasi_agx_submit_plan *out);

#endif /* NTASI_AGX_SUBMIT_PLAN_H */
