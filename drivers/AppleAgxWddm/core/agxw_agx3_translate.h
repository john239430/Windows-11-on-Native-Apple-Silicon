/* SPDX-License-Identifier: MIT */
/* WDK-free C11 port of the M5 (J813, G17G) render-command translation in
 * public Linux drivers/gpu/drm/asahi/m5/command.rs and the render half of
 * m5/drm.rs M5Queue::submit at e50ba38b24140fc0751b811ea093c8f843bcec76
 * (GPL-2.0-only OR MIT; this port uses the MIT option). Pure: no allocation,
 * no I/O, no hardware access; the GPU address space is a caller callback.
 *
 * One deliberate difference: the render payload is parsed in the drm_asahi
 * layout of Mesa cd05d39's asahi_drm.h, which Linux e50ba38 itself parses in
 * g18/uapi/command.rs, not at the m5 offsets (m5 reads prior_vdm/prior_cdm at
 * 0x100/0x108, inside ts_frag_end_copies, and the G18 suffix at 272 behind
 * bit 21). G17 implements no exact-prior ordinals, so the submit path refuses
 * nonzero ones. integration/agx-wddm-g17-translate/run.py proves equality with
 * the Rust carrying that parser and classifies every difference from the
 * unchanged m5 code. */
#ifndef AGXW_G17_TRANSLATE_H
#define AGXW_G17_TRANSLATE_H

#include <stddef.h>
#include <stdint.h>

#include "agxw_agx3_render.h"

#if defined(__cplusplus)
extern "C" {
#endif

/* The render payload layout (asahi_drm.h, Mesa cd05d39; Linux e50ba38
 * g18/uapi/command.rs): drm_asahi_cmd_render is 320 bytes, ..._with_prior 336,
 * ..._with_ray_query 448; the G18 suffix follows at 448. */
#define AGXW_G17_UAPI_RENDER_SIZE 448u     /* UAPI_RENDER_SIZE: zero-extended to this */
#define AGXW_G17_UAPI_G18_RENDER_SIZE 528u /* UAPI_G18_RENDER_SIZE: + 80-byte suffix */
#define AGXW_G17_UAPI_RENDER_TIMESTAMP_COPIES 0x100u /* ts_frag_end_copies[8]: must be zero */
#define AGXW_G17_UAPI_RENDER_PRIOR_VDM 0x140u
#define AGXW_G17_UAPI_RENDER_PRIOR_CDM 0x148u
#define AGXW_G17_UAPI_RENDER_RAY_QUERY 0x150u /* ray_query[2] to 448: must be zero */
#define AGXW_G17_UAPI_ATTACHMENT_SIZE 24u
#define AGXW_G17_UAPI_MAX_ATTACHMENTS 16u
#define AGXW_G17_M5_MAX_RENDER_DIMENSION 16384u
#define AGXW_G17_UAPI_BARRIER_NONE 0xffffu
#define AGXW_G17_USC_WINDOW_SIZE (UINT64_C(1) << 32)
#define AGXW_G17_TRANSLATE_TILE_CAPACITY 65536u
/* DRM_ASAHI_RENDER_G18_RESOURCES (asahi_drm.h; m5/command.rs says bit 21). */
#define AGXW_G17_TRANSLATE_RENDER_G18_RESOURCES (1u << 25)
/* RENDER_FLAGS without the two private probe cfgs: VERTEX_SCRATCH,
 * PROCESS_EMPTY_TILES, NO_VERTEX_CLUSTERING, RSRC_SPEC_HI, DBIAS_IS_INT,
 * FRAGMENT_BARRIERS. */
#define AGXW_G17_TRANSLATE_RENDER_FLAGS 0x140017u
/* drm.rs:362 submit_application USC sizes (TA, fragment). */
#define AGXW_G17_TRANSLATE_USC_TA_BYTES UINT64_C(0x7d4000)
#define AGXW_G17_TRANSLATE_USC_FRAGMENT_BYTES UINT64_C(0x934000)

/* 0 is success. 1..27 are UapiTranslateError in declaration order; the
 * parser-only and compute-only variants are named but never produced here.
 * RENDER_BUILD + enum agxw_g17_render_status is RenderBuild(..), which
 * translate_render_command never returns. The drm.rs render path maps
 * REFERENCE_REFUSED and DEPTH_REFUSED | variant to ENOTSUPP and every other
 * error to EINVAL; PRIOR_REFUSED (G17 only) is ENOTSUPP too. */
enum agxw_g17_translate_status
{
    AGXW_G17_TRANSLATE_OK = 0,
    AGXW_G17_TRANSLATE_HEADER_TRUNCATED = 1,
    AGXW_G17_TRANSLATE_PAYLOAD_TRUNCATED = 2,
    AGXW_G17_TRANSLATE_PAYLOAD_TAIL = 3,
    AGXW_G17_TRANSLATE_COMMAND_TYPE = 4,
    AGXW_G17_TRANSLATE_ATTACHMENT_PAYLOAD_SIZE = 5,
    AGXW_G17_TRANSLATE_ATTACHMENT_COUNT = 6,
    AGXW_G17_TRANSLATE_ATTACHMENT_FIELDS = 7,
    AGXW_G17_TRANSLATE_ATTACHMENT_BARRIER = 8,
    AGXW_G17_TRANSLATE_HARDWARE_COMMAND_COUNT = 9,
    AGXW_G17_TRANSLATE_BARRIER_FUTURE = 10,
    AGXW_G17_TRANSLATE_QUEUE_USC_ALIGNMENT = 11,
    AGXW_G17_TRANSLATE_QUEUE_USC_RANGE = 12,
    AGXW_G17_TRANSLATE_ADDRESS_RANGE = 13,
    AGXW_G17_TRANSLATE_ADDRESS_ALIGNMENT = 14,
    AGXW_G17_TRANSLATE_FLAGS_UNKNOWN_BITS = 15,
    AGXW_G17_TRANSLATE_FLAGS_UNSUPPORTED = 16,
    AGXW_G17_TRANSLATE_DIMENSIONS = 17,
    AGXW_G17_TRANSLATE_LAYERS = 18,
    AGXW_G17_TRANSLATE_UTILE_DIMENSIONS = 19,
    AGXW_G17_TRANSLATE_SAMPLES = 20,
    AGXW_G17_TRANSLATE_TILEBUFFER_SIZE = 21,
    AGXW_G17_TRANSLATE_SAMPLER_COUNT = 22,
    AGXW_G17_TRANSLATE_SAMPLER_PAIR = 23,
    AGXW_G17_TRANSLATE_HELPER_PROGRAM = 24,
    AGXW_G17_TRANSLATE_ADD3_PROOF_ATTACHMENTS = 25,
    AGXW_G17_TRANSLATE_PROGRAM_OFFSET = 26,
    AGXW_G17_TRANSLATE_ZLS_FIELDS = 27,
    AGXW_G17_TRANSLATE_RENDER_BUILD = 0x100,
    /* drm.rs admit_reference_render refused (ENOTSUPP). */
    AGXW_G17_TRANSLATE_REFERENCE_REFUSED = 0x200,
    /* drm.rs validate_m5_reference_depth refused (ENOTSUPP); OR'ed with the
     * variant it returned (ZLS_FIELDS or ADDRESS_RANGE). */
    AGXW_G17_TRANSLATE_DEPTH_REFUSED = 0x400,
    /* A nonzero prior_vdm/prior_cdm: G17 advertises no EXACT_PRIOR_BARRIERS
     * (ENOTSUPP, checked before admit_reference_render). */
    AGXW_G17_TRANSLATE_PRIOR_REFUSED = 0x800
};

/* GpuAccess */
enum agxw_g17_gpu_access
{
    AGXW_G17_GPU_READ = 0,
    AGXW_G17_GPU_WRITE = 1,
    AGXW_G17_GPU_READ_WRITE = 2
};

/* GpuAddressSpace plus the queue's QueueUscWindow. covers() returns nonzero
 * when [address, address + size) is mapped for `access`; it is called only
 * with size != 0 and no overflow, in the Rust order. */
struct agxw_g17_translate_space
{
    void *context;
    int (*covers)(void *context, uint64_t address, uint64_t size, enum agxw_g17_gpu_access access);
    uint64_t usc_base;   /* QueueUscWindow::base (queue usc_exec_base) */
    uint64_t user_start; /* QueueUscWindow::user_start (drm.rs: DRIVER_BASE) */
    uint64_t user_end;   /* QueueUscWindow::user_end (drm.rs: USER_END) */
};

/* UapiHelperProgram, UapiProgram, UapiTimestamp(s), UapiZlsBuffer */
struct agxw_g17_uapi_helper
{
    uint32_t binary;
    uint32_t config;
    uint64_t data;
};

struct agxw_g17_uapi_program
{
    uint32_t usc;
    uint64_t resource_spec; /* low word | high word << 32 */
};

struct agxw_g17_uapi_stamp
{
    uint32_t handle;
    uint32_t offset;
};

struct agxw_g17_uapi_stamps
{
    struct agxw_g17_uapi_stamp start;
    struct agxw_g17_uapi_stamp end;
};

struct agxw_g17_uapi_zls
{
    uint64_t base;
    uint64_t compression_base;
    uint32_t stride;
    uint32_t compression_stride;
};

/* UapiRenderCommand, same fields in the same order. */
struct agxw_g17_render_command
{
    uint32_t flags;
    uint32_t depth_dimensions;
    uint64_t vdm_base;
    struct agxw_g17_uapi_helper vertex_helper;
    struct agxw_g17_uapi_helper fragment_helper;
    uint64_t scissor_base;
    uint64_t depth_bias_base;
    uint64_t occlusion_query_base;
    struct agxw_g17_uapi_zls depth;
    struct agxw_g17_uapi_zls stencil;
    uint64_t zls_control;
    uint64_t multisample_control;
    uint64_t sampler_heap;
    uint32_t ppp_control;
    uint16_t width;
    uint16_t height;
    uint16_t layers;
    uint16_t sampler_count;
    uint8_t utile_width;
    uint8_t utile_height;
    uint8_t samples;
    uint8_t sample_size;
    uint32_t merge_upper_x;
    uint32_t merge_upper_y;
    struct agxw_g17_uapi_program background;
    struct agxw_g17_uapi_program end_of_tile;
    struct agxw_g17_uapi_program partial_background;
    struct agxw_g17_uapi_program partial_end_of_tile;
    uint32_t depth_clear;
    uint32_t stencil_clear;
    struct agxw_g17_uapi_stamps vertex_timestamps;
    struct agxw_g17_uapi_stamps fragment_timestamps;
    uint64_t prior_vdm;
    uint64_t prior_cdm;
    uint32_t g18_resources[20];
};

/* UapiAttachment / UapiAttachmentList (all 16 entries; unused ones zero). */
struct agxw_g17_attachment
{
    uint64_t address;
    uint64_t size;
};

struct agxw_g17_attachment_list
{
    struct agxw_g17_attachment entries[AGXW_G17_UAPI_MAX_ATTACHMENTS];
    uint8_t count;
};

/* TranslatedRenderCommand. Option<u64> becomes has_ + value. */
struct agxw_g17_translated_render
{
    uint64_t render_order_sequence;       /* G17PRenderOrder::default() */
    uint8_t render_order_has_wait_through;
    uint64_t render_order_wait_through;
    uint16_t render_barrier;              /* UAPI_BARRIER_NONE */
    uint16_t compute_barrier;             /* UAPI_BARRIER_NONE */
    uint8_t has_compute_wait_through;     /* None */
    uint64_t compute_wait_through;
    uint32_t flags;
    uint64_t vdm_base;
    struct agxw_g17_render_parameters parameters;
    struct agxw_g17_attachment_list vertex_attachments;
    struct agxw_g17_attachment_list fragment_attachments;
    struct agxw_g17_uapi_stamps vertex_timestamps;
    struct agxw_g17_uapi_stamps fragment_timestamps;
};

/* UapiRenderCommand::parse in the asahi_drm.h layout (Linux e50ba38
 * g18/uapi/command.rs) over the raw render payload (bytes may be 0; payload
 * may then be NULL). Short payloads read as zero; timestamp copies, ray-query
 * words and any tail must be zero (see the README). On refusal `out` is
 * unchanged. */
int agxw_g17_parse_render_command(const uint8_t *payload, size_t bytes,
                                  struct agxw_g17_render_command *out);

/* UapiAttachmentList::parse over a SET_*_ATTACHMENTS payload. */
int agxw_g17_parse_attachments(const uint8_t *raw, size_t bytes,
                               struct agxw_g17_attachment_list *out);

/* UapiCommandParser::next_hardware's barrier rule for the only hardware
 * command of a submit (max_commands_per_submission = 1): each barrier is NONE
 * or 0, there being no earlier render or compute command in the submit.
 * Returns 0 or BARRIER_FUTURE. */
int agxw_g17_single_command_barriers(uint16_t vdm_barrier, uint16_t cdm_barrier);

/* Generalized barrier rule for multi-command submits: each barrier is NONE or
 * at most the number of prior commands of its kind in this submit. */
int agxw_g17_command_barriers(uint16_t vdm_barrier, uint16_t cdm_barrier,
                              uint32_t vdm_count, uint32_t cdm_count);

/* QueueUscWindow::validate on space->usc_base/user_start/user_end. */
int agxw_g17_queue_usc_window_validate(const struct agxw_g17_translate_space *space);

/* command.rs validate_m5_reference_depth: ZLS_FIELDS or ADDRESS_RANGE. */
int agxw_g17_validate_m5_reference_depth(const struct agxw_g17_render_command *command,
                                         const struct agxw_g17_translate_space *space);

/* drm.rs admit_reference_render: 0 or REFERENCE_REFUSED. */
int agxw_g17_admit_reference_render(const struct agxw_g17_render_command *command);

/* command.rs translate_render_command (tile capacity 32768, no G18 subpage).
 * `internal` is RenderInternalState::parameters; NULL attachment lists are
 * empty. On refusal `out` is unchanged. */
int agxw_g17_translate_render_command(const struct agxw_g17_render_command *command,
                                      const struct agxw_g17_attachment_list *vertex_attachments,
                                      const struct agxw_g17_attachment_list *fragment_attachments,
                                      const struct agxw_g17_translate_space *space,
                                      const struct agxw_g17_render_parameters *internal,
                                      struct agxw_g17_translated_render *out);

/* G18 variant: 128 KiB wide-single (40/56/72B or 48..128B%16), 96 KiB MSAA2/4,
 * and sub-page (128B) layered ZLS stride support. */
int agxw_g18_translate_render_command(const struct agxw_g17_render_command *command,
                                      const struct agxw_g17_attachment_list *vertex_attachments,
                                      const struct agxw_g17_attachment_list *fragment_attachments,
                                      const struct agxw_g17_translate_space *space,
                                      const struct agxw_g17_render_parameters *internal,
                                      struct agxw_g17_translated_render *out);

/* The drm.rs M5Queue::submit render path for one render payload: parse,
 * the G17 exact-prior refusal, admit_reference_render, validate_m5_reference_depth, translate with the
 * reference profile (`profile`, `profile_controls`: graphics_job.rs
 * triangle_parameters()), then the drm.rs:329-362 adjustments. Writes the
 * parameters, controls and USC sizes passed to submit_application. Outputs
 * may alias the profile; on refusal no output is written. */
int agxw_g17_translate_render(const uint8_t *payload, size_t bytes,
                              const struct agxw_g17_attachment_list *vertex_attachments,
                              const struct agxw_g17_attachment_list *fragment_attachments,
                              const struct agxw_g17_translate_space *space,
                              const struct agxw_g17_render_parameters *profile,
                              const struct agxw_g17_render_controls *profile_controls,
                              struct agxw_g17_render_parameters *out_parameters,
                              struct agxw_g17_render_controls *out_controls,
                              uint64_t usc_required[2]);

/* What agxw_g17_translate_render_detail can say about its run (0.19.18.0,
 * FAILURE-MODES-refusal-evidence.md): the step whose check refused (DONE when
 * none; from the status, the steps' statuses being disjoint), every
 * space->covers() call it made, and the last one when that call refused. It
 * runs agxw_g17_translate_render unchanged; with a NULL detail it is that
 * function. */
enum agxw_g17_translate_step
{
    AGXW_G17_TRANSLATE_STEP_NONE = 0,
    AGXW_G17_TRANSLATE_STEP_PARSE = 1,   /* agxw_g17_parse_render_command */
    AGXW_G17_TRANSLATE_STEP_PRIOR = 2,   /* the G17 exact-prior refusal */
    AGXW_G17_TRANSLATE_STEP_ADMIT = 3,   /* agxw_g17_admit_reference_render */
    AGXW_G17_TRANSLATE_STEP_DEPTH = 4,   /* agxw_g17_validate_m5_reference_depth */
    AGXW_G17_TRANSLATE_STEP_COMMAND = 5, /* agxw_g17_translate_render_command */
    AGXW_G17_TRANSLATE_STEP_DONE = 6     /* accepted */
};

struct agxw_g17_translate_detail
{
    uint32_t step;          /* enum agxw_g17_translate_step */
    uint32_t covers_calls;  /* space->covers() calls, refused one included */
    uint32_t range_refused; /* 1: the last call returned 0 (the range below) */
    uint32_t range_access;  /* its enum agxw_g17_gpu_access */
    uint64_t range_address;
    uint64_t range_size;
};

/* Per-render resource plan derived from DRM_ASAHI_SET_RENDER_RESOURCES
 * (Linux g17/fw/m5/render_demand.rs + g17/render_resources.rs). */
#define AGXW_G17_RENDER_PLAN_EINVAL (-22)
#define AGXW_G17_RENDER_PLAN_ENOTSUPP (-95)

struct agxw_g17_render_resource_plan
{
    uint8_t valid;
    uint64_t ta_resource_flags;       /* 0x0d499 register value */
    uint32_t ta_ptc_max;              /* 0x0a5a1 high 32-bit pressure, clamped [96, 512] */
    uint64_t ta_minimum_bytes;        /* minimum TA USC bytes required */
    uint64_t fragment_resource_flags; /* 0x0d491 register value */
    uint32_t fragment_ptc_max;        /* 0x0a5a9 high 32-bit pressure, clamped [96, 512] */
    uint64_t fragment_minimum_bytes;  /* minimum Fragment USC bytes required */
};

/* Parse and plan a DRM_ASAHI_SET_RENDER_RESOURCES payload for J813 M5
 * (1 cluster, 10 cores, floor=96, active_kicks=4). Returns 0 on success
 * (with out->valid = 1), AGXW_G17_RENDER_PLAN_EINVAL on malformed input or
 * overflow, or AGXW_G17_RENDER_PLAN_ENOTSUPP if minimum USC demand exceeds
 * usc_capacity_bytes (when nonzero). */
int agxw_g17_render_plan_resources(const uint8_t *payload, size_t bytes,
                                   uint64_t usc_capacity_bytes,
                                   struct agxw_g17_render_resource_plan *out);

int agxw_g17_translate_render_detail(const uint8_t *payload, size_t bytes,
                                     const struct agxw_g17_attachment_list *vertex_attachments,
                                     const struct agxw_g17_attachment_list *fragment_attachments,
                                     const struct agxw_g17_translate_space *space,
                                     const struct agxw_g17_render_parameters *profile,
                                     const struct agxw_g17_render_controls *profile_controls,
                                     struct agxw_g17_render_parameters *out_parameters,
                                     struct agxw_g17_render_controls *out_controls,
                                     uint64_t usc_required[2],
                                     struct agxw_g17_translate_detail *detail);

#if defined(__cplusplus)
}
#endif
#endif
