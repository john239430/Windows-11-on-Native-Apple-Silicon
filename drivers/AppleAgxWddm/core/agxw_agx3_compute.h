/* SPDX-License-Identifier: MIT */
/* WDK-free C11 port of the M5 (J813, G17G) application compute path of public
 * Linux drivers/gpu/drm/asahi/m5 at e50ba38b24140fc0751b811ea093c8f843bcec76
 * (GPL-2.0-only OR MIT; this port uses the MIT option):
 *
 *   command.rs:1086-1199   translate_compute_command, TranslatedComputeCommand
 *   drm.rs:272-303         the compute admission (one dispatch: 48 bytes)
 *   compute.rs             the 40-register program and 4 KiB descriptor prefix
 *   resources/application_compute.rs  queue 12 install, per-generation
 *                          descriptor, SKSM entry, kick, publish, completion
 *   resources.rs:496-562   the session gate and the outer ring record
 *   live_boot.rs:449-455   the runtime gate
 *
 * Pure: no allocation, no I/O, no hardware access. The GPU address space is
 * the caller's covers() callback (struct agxw_g17_translate_space); the
 * firmware objects are caller-owned CPU views; the firmware's queue
 * registration is an input. Nothing here maps, publishes a producer or rings
 * a doorbell.
 *
 * One deliberate difference, as in the render port: the compute payload is
 * parsed in the asahi_drm.h layout (Mesa include/drm-uapi/asahi_drm.h), which
 * Linux e50ba38 itself parses in g18/uapi/command.rs:476-514, not at m5's
 * 88-byte offsets; and a nonzero prior_vdm/prior_cdm is refused (G17 has no
 * EXACT_PRIOR_BARRIERS). integration/agx-wddm-g17-compute/run.py proves byte
 * equality with the Rust and classifies every difference from unchanged m5.
 * Failure modes: drivers/AppleAgxWddm/FAILURE-MODES-g17-compute.md. */
#ifndef AGXW_G17_COMPUTE_H
#define AGXW_G17_COMPUTE_H

#include <stddef.h>
#include <stdint.h>

#include "agxw_agx3_sksm.h"
#include "agxw_agx3_translate.h"

#if defined(__cplusplus)
extern "C" {
#endif

/* ---- UAPI (asahi_drm.h; Linux e50ba38 g18/uapi/command.rs) ---- */

#define AGXW_G17_UAPI_COMPUTE_SIZE 200u     /* sizeof(drm_asahi_cmd_compute): zero-extended */
#define AGXW_G17_UAPI_G18_COMPUTE_SIZE 264u /* + 64-byte drm_asahi_g18_compute_resources */
#define AGXW_G17_UAPI_COMPUTE_TIMESTAMP_COPIES 0x40u /* ts_end_copies[8] to 0x80: must be zero */
#define AGXW_G17_UAPI_COMPUTE_SCS_LAYOUT 0x80u
#define AGXW_G17_UAPI_COMPUTE_PRIOR_VDM 0x88u
#define AGXW_G17_UAPI_COMPUTE_PRIOR_CDM 0x90u
#define AGXW_G17_UAPI_COMPUTE_UNSUPPORTED 0x98u /* aux allocation .. intersection: must be zero */
#define AGXW_G17_COMPUTE_G17P_ADD3_PROOF (1u << 0) /* DRM_ASAHI_COMPUTE_G17P_ADD3_PROOF */
#define AGXW_G17_COMPUTE_USES_MATRIX (1u << 16) /* DRM_ASAHI_COMPUTE_USES_MATRIX */
#define AGXW_G17_COMPUTE_NO_QUERY_ACCESS (1u << 17) /* DRM_ASAHI_COMPUTE_NO_QUERY_ACCESS */
#define AGXW_G17_COMPUTE_G18_RESOURCES (1u << 19) /* DRM_ASAHI_COMPUTE_G18_RESOURCES */
#define AGXW_G17_COMPUTE_VISIBLE_COMPLETION (1u << 20) /* DRM_ASAHI_COMPUTE_VISIBLE_COMPLETION */
#define AGXW_G17_COMPUTE_ADMITTED_FLAGS \
    (AGXW_G17_COMPUTE_USES_MATRIX | AGXW_G17_COMPUTE_NO_QUERY_ACCESS | \
     AGXW_G17_COMPUTE_VISIBLE_COMPLETION)
#define AGXW_G17_COMPUTE_G17P_ADD3_BUFFER_BYTES UINT64_C(256)
/* Multi-dispatch linear M5 CDM control streams (direct/indirect launches,
 * barriers/flushes, and terminator; no stream links). */
#define AGXW_G17_M5_COMPUTE_STREAM_BYTES UINT64_C(65536)

/* Per-dispatch compute resource plan derived from DRM_ASAHI_SET_COMPUTE_RESOURCES
 * (Linux g17/fw/m5/render_demand.rs + g17/render_resources.rs). */
struct agxw_g17_compute_resource_plan
{
    uint8_t valid;
    uint64_t resource_flags;  /* 0x0d4a1 register value */
    uint32_t pressure;        /* 0x0a599 high 32-bit pressure, clamped [96, 512] */
    uint64_t minimum_bytes;   /* minimum USC bytes required */
};

/* Parse and plan a DRM_ASAHI_SET_COMPUTE_RESOURCES payload for J813 M5
 * (10 cores, 1 cluster, resident_warps=96, shared_budget=114688, active_kicks=2).
 * Returns 0 on success (with `out->valid = 1`), nonzero on malformed input or
 * overflow/capacity refusal (`usc_capacity_bytes` checked when nonzero). */
int agxw_g17_compute_plan_resources(const uint8_t *payload, size_t bytes,
                                    uint64_t usc_capacity_bytes,
                                    struct agxw_g17_compute_resource_plan *out);
int agxw_g17_compute_plan_resources_ex(const uint8_t *payload, size_t bytes,
                                       uint64_t usc_capacity_bytes,
                                       uint32_t clusters, uint32_t cores_per_cluster,
                                       struct agxw_g17_compute_resource_plan *out);
/* Operand-state byte size for (clusters, cores_per_cluster):
 * 1x6 -> 0x14000, 1x10 -> 0x20000, 2x10 -> 0x44000, 4x10 -> 0x80000, 8x10 -> 0xf8000. */
uint64_t agxw_g17_compute_operand_bytes(uint32_t clusters, uint32_t cores_per_cluster);

/* Statuses beyond enum agxw_g17_translate_status (which names every
 * UapiTranslateError; translate failures are those values). drm.rs maps the
 * refusals below to ENOTSUPP and every UapiTranslateError to EINVAL. */
#define AGXW_G17_COMPUTE_PROFILE_REFUSED 0x1000 /* flags, sampler heap/count or timestamps */
#define AGXW_G17_COMPUTE_STREAM_REFUSED 0x2000  /* end - base (saturating) > 48 */
/* AGXW_G17_TRANSLATE_PRIOR_REFUSED (0x800): nonzero prior_vdm / prior_cdm. */

/* UapiComputeCommand, same fields in the same order. */
struct agxw_g17_compute_command
{
    uint32_t flags;
    uint32_t sampler_count;
    uint64_t control_stream_base;
    uint64_t control_stream_end;
    uint64_t sampler_heap;
    struct agxw_g17_uapi_helper helper;
    struct agxw_g17_uapi_stamps timestamps;
    uint64_t scs_layout;
    uint32_t g18_resources[16];
    uint64_t prior_vdm;
    uint64_t prior_cdm;
};

/* TranslatedComputeCommand. Option<T> becomes has_ + value. */
struct agxw_g17_translated_compute
{
    uint64_t compute_sequence; /* 0 */
    uint8_t has_compute_wait_through;
    uint64_t compute_wait_through;
    uint8_t has_render_wait_through;
    uint64_t render_wait_through;
    uint8_t has_render_wait_last;
    uint64_t render_wait_last;
    uint64_t usc_exec_base;
    uint64_t control_stream_base;
    uint64_t control_stream_end;
    uint64_t control_stream_terminator; /* end - 4 */
    uint64_t sampler_heap;
    uint32_t sampler_count;
    struct agxw_g17_attachment_list attachments;
    uint8_t has_add3_buffers;
    uint64_t add3_buffers[3];
    struct agxw_g17_uapi_stamps timestamps;
    uint64_t scs_layout;
    uint8_t matrix_ops;                   /* DRM_ASAHI_COMPUTE_USES_MATRIX */
    struct agxw_g17_compute_resource_plan resource_plan;
    uint8_t g18_texture_state;            /* false */
    uint8_t has_g18_resource_descriptor;  /* None */
    uint32_t g18_resource_descriptor[23];
};

/* UapiComputeCommand::parse in the asahi_drm.h layout (g18/uapi/command.rs):
 * zero-extended to 264 bytes; with flag bit 19 the 264-byte form is required;
 * ts_end_copies, the G17P words 0x98..200 and anything after the structure
 * (or its suffix) must be zero. payload may be NULL when bytes is 0. On
 * refusal `out` is unchanged. */
int agxw_g17_parse_compute_command(const uint8_t *payload, size_t bytes,
                                   struct agxw_g17_compute_command *out);

/* command.rs translate_compute_command. NULL attachments is the empty list.
 * On refusal `out` is unchanged. */
int agxw_g17_translate_compute_command(const struct agxw_g17_compute_command *command,
                                       const struct agxw_g17_attachment_list *attachments,
                                       const struct agxw_g17_translate_space *space,
                                       struct agxw_g17_translated_compute *out);

/* drm.rs:273-298: 0, PROFILE_REFUSED or STREAM_REFUSED (both ENOTSUPP). */
int agxw_g17_admit_compute(const struct agxw_g17_compute_command *command);

/* The drm.rs M5Queue::submit compute path for one compute payload: parse,
 * the G17 exact-prior refusal (PRIOR_REFUSED), the admission, then
 * translate_compute_command. On refusal `out` is unchanged. */
int agxw_g17_translate_compute(const uint8_t *payload, size_t bytes,
                               const struct agxw_g17_attachment_list *attachments,
                               const struct agxw_g17_translate_space *space,
                               struct agxw_g17_translated_compute *out);

/* ---- compute.rs ---- */

#define AGXW_G17_COMPUTE_REGISTER_COUNT 40u
#define AGXW_G17_G17P_COMPUTE_REGISTER_COUNT 36u
#define AGXW_G17_COMPUTE_REGISTER_MAX_COUNT 42u
#define AGXW_G17_COMPUTE_REGISTER_BYTES (12u * AGXW_G17_COMPUTE_REGISTER_COUNT)
#define AGXW_G17_COMPUTE_DESCRIPTOR_BYTES 0x1000u
#define AGXW_G17_COMPUTE_MAX_INFLIGHT 8u

/* M5ComputeError */
enum agxw_g17_compute_status
{
    AGXW_G17_COMPUTE_OK = 0,
    AGXW_G17_COMPUTE_ADDRESS_OVERFLOW = 1,
    AGXW_G17_COMPUTE_BUFFER_TOO_SMALL = 2,
    AGXW_G17_COMPUTE_CDM_TERMINATOR_BEFORE_STREAM = 3
};

/* M5ComputeRegister */
struct agxw_g17_compute_register
{
    uint32_t number;
    uint64_t value;
};

/* M5ComputeParameters (bools: nonzero is true). */
struct agxw_g17_compute_parameters
{
    uint64_t preempt_base;
    uint64_t cdm_base;
    uint64_t dispatch_identity;
    uint8_t context_id;
    uint8_t work_ordinal;
    uint64_t robustness;
    uint64_t operand_state_base;
    uint64_t private_pool_hw_id;
    uint64_t descriptor_control_530;
    uint64_t descriptor_control_538;
    uint8_t descriptor_flag_60a;
    uint8_t descriptor_flag_60b;
    uint8_t matrix_ops;
    /* Multi-SoC extensions (zero preserves J813 G17G 1x10 behavior): */
    uint32_t g17p_regs;
    uint32_t m5_graph;
    uint32_t num_clusters;
    uint32_t cores_per_cluster;
};

/* M5ComputeDescriptor */
struct agxw_g17_compute_descriptor
{
    struct agxw_g17_compute_parameters registers;
    uint64_t submit_sequence;
    uint64_t scheduler_record;
    uint64_t descriptor_low_alias;
    uint64_t cdm_terminator;
    uint64_t dispatch_stamps[2];
    uint32_t event_machine_stamp;
    uint32_t queue_id;
    uint32_t queue_ordinal;
    uint8_t has_event;
    uint32_t submission_index;
    uint64_t status[2];
    uint64_t timestamps[2];
    uint64_t shared_control;
    uint8_t shared_control_enabled;
    uint8_t event_metadata[16];
    uint64_t zero_page;
    uint8_t owner_id;
    uint32_t descriptor_work_ordinal;
};

/* build_m5_compute_registers; on refusal `out` is unchanged. */
int agxw_g17_build_compute_registers(const struct agxw_g17_compute_parameters *p,
                                     struct agxw_g17_compute_register out[AGXW_G17_COMPUTE_REGISTER_COUNT]);
/* encode_m5_compute_registers into bytes[0..480]; bytes[480..len] untouched. */
int agxw_g17_encode_compute_registers(const struct agxw_g17_compute_parameters *p, uint8_t *bytes,
                                      size_t len);
/* encode_m5_compute_descriptor into raw[0..0x1000] (zeroed first, after every
 * check); raw[0x1000..len] untouched. */
int agxw_g17_encode_compute_descriptor(const struct agxw_g17_compute_descriptor *p, uint8_t *raw,
                                       size_t len);

/* ---- application_compute.rs: queue 12 ---- */

#define AGXW_G17_COMPUTE_QUEUE_ID 12u
#define AGXW_G17_COMPUTE_GRAPH UINT64_C(0xfffffc20c0080000)
#define AGXW_G17_COMPUTE_POINTERS 0x4000u
#define AGXW_G17_COMPUTE_ITEMS 0x8000u
#define AGXW_G17_COMPUTE_CONFIG (AGXW_G17_COMPUTE_ITEMS + AGXW_G17_GRAPHICS_POINTER_COUNT * 8u)
#define AGXW_G17_COMPUTE_CONTROL 0xc000u
#define AGXW_G17_COMPUTE_LIST (AGXW_G17_COMPUTE_GRAPH + UINT64_C(0x10000))
#define AGXW_G17_COMPUTE_ENTRY UINT64_C(0xfffffc20003d0000)
#define AGXW_G17_COMPUTE_ENTRY_LOW UINT64_C(0x7000630000)
#define AGXW_G17_COMPUTE_DESC UINT64_C(0xfffffc20c0400000)
#define AGXW_G17_COMPUTE_DESC_LOW UINT64_C(0x7000400000)
#define AGXW_G17_COMPUTE_SCHEDULER (AGXW_G17_COMPUTE_DESC + UINT64_C(0x4000))
#define AGXW_G17_COMPUTE_ZERO (AGXW_G17_COMPUTE_DESC + UINT64_C(0x8000))
#define AGXW_G17_COMPUTE_SIGNALS (AGXW_G17_COMPUTE_DESC + UINT64_C(0x10000))
/* Dedicated 16 KiB-per-slot compute descriptor ring for pipelined slots 1..7
 * (Linux g17/fw/compute.rs COMPUTE_DESCRIPTOR_SIZE = 0x4000; slot 0 stays at
 * DESC/DESC_LOW, keeping SCHEDULER [0x4000..0x8000) and the full 16 KiB ZERO
 * page [0x8000..0xc000) completely isolated). */
#define AGXW_G17_COMPUTE_DESC_SLOT_BYTES 0x4000u
#define AGXW_G17_COMPUTE_DESC_RING_SLOTS (AGXW_G17_COMPUTE_MAX_INFLIGHT - 1u)
#define AGXW_G17_COMPUTE_DESC_RING_BYTES \
    (AGXW_G17_COMPUTE_DESC_RING_SLOTS * AGXW_G17_COMPUTE_DESC_SLOT_BYTES)
#define AGXW_G17_COMPUTE_DESC_RING UINT64_C(0xfffffc20c0420000)
#define AGXW_G17_COMPUTE_DESC_RING_LOW UINT64_C(0x7000420000)
/* Object sizes and protections (MappedObject::new_wc_at / map_alias_at):
 * descriptor FW_PRIV_RW at DESC with a GPU_SHARED_RW alias at DESC_LOW;
 * desc_ring FW_PRIV_RW at DESC_RING with a GPU_SHARED_RW alias at DESC_RING_LOW;
 * entry ring FW_PRIV_RW at ENTRY with an alias at ENTRY_LOW; signals and list
 * FW_SHARED_RW; graph FW_PRIV_RW. Each alias must translate to the same pages
 * (else EFAULT). All zero when created. */
#define AGXW_G17_COMPUTE_DESCRIPTOR_OBJECT_BYTES 0x10000u
#define AGXW_G17_COMPUTE_ENTRY_OBJECT_BYTES 0x20000u
#define AGXW_G17_COMPUTE_SIGNALS_OBJECT_BYTES 0x4000u
#define AGXW_G17_COMPUTE_GRAPH_OBJECT_BYTES 0x10000u
#define AGXW_G17_COMPUTE_LIST_OBJECT_BYTES 0x4000u
/* graphics_usc.rs HARDWARE_ID: the USC owner compute shares. */
#define AGXW_G17_COMPUTE_USC_HARDWARE_ID 1u
/* The job's compute storage: 128 KiB operands, a preemption page at +0x20000
 * and a zero robustness page at +0x24000 (job.c COMPUTE_STORAGE_BYTES). */
#define AGXW_G17_COMPUTE_STORAGE_BYTES UINT64_C(0x28000)
/* live_boot.rs: install retires within 1 s, a dispatch within 10 s, polled
 * every 50 us; the doorbell is the graphics one. */
#define AGXW_G17_COMPUTE_INSTALL_BUDGET_MS 1000u
#define AGXW_G17_COMPUTE_DISPATCH_BUDGET_MS 10000u
#define AGXW_G17_COMPUTE_POLL_US 50u
#define AGXW_G17_COMPUTE_DOORBELL UINT64_C(0x008300000000000a)
#define AGXW_G17_COMPUTE_OUTER_RECORD_BYTES 24u

/* Kernel errno the Rust returns at this layer. */
enum agxw_g17_compute_owner_status
{
    AGXW_G17_COMPUTE_OWNER_OK = 0,
    AGXW_G17_COMPUTE_EINVAL = 1,
    AGXW_G17_COMPUTE_EBUSY = 2,
    AGXW_G17_COMPUTE_ENOTSUPP = 3,
    AGXW_G17_COMPUTE_EFAULT = 4
};

/* What M5GraphicsJob lends the compute owner. */
struct agxw_g17_compute_owner
{
    uint64_t storage;     /* compute_storage(): the job's compute storage VA */
    uint8_t context_id;   /* context_id() */
    uint64_t usc_control; /* usc_control(): JOB_HIGH + 0x1c000 */
    /* Multi-SoC extensions (zero preserves J813 G17G 1x10 behavior): */
    uint32_t g17p_regs;
    uint32_t m5_graph;
    uint32_t num_clusters;
    uint32_t cores_per_cluster;
};

/* FirmwareDataView::queue_registration(12): five slot words and the
 * scheduler word. */
struct agxw_g17_compute_registration
{
    uint64_t slot[5];
    uint64_t scheduler;
};

/* CPU views of the firmware objects, each exactly its *_OBJECT_BYTES.
 * `desc_ring` is AGXW_G17_COMPUTE_DESC_RING_BYTES (slots 1..7 at 16 KiB
 * stride); may be NULL when only slot 0 is used. */
struct agxw_g17_compute_objects
{
    uint8_t *descriptor;
    uint8_t *graph;
    uint8_t *entry;
    uint8_t *list;
    uint8_t *signals;
    uint8_t *desc_ring;
};

/* compute_generation_admitted, compute_pointer_head, queue_address */
int agxw_g17_compute_generation_admitted(uint32_t generation);
uint32_t agxw_g17_compute_pointer_head(uint32_t generation);
uint64_t agxw_g17_compute_queue_address(void);

/* Depth-8 compute pipeline slot addresses and offsets inside DESC, DESC_RING,
 * SIGNALS, and GRAPH (slot 0 preserves the exact legacy single-slot layout). */
uint64_t agxw_g17_compute_slot_desc_va(uint32_t slot);
uint64_t agxw_g17_compute_slot_desc_low_va(uint32_t slot);
size_t agxw_g17_compute_slot_sched_offset(uint32_t slot);
size_t agxw_g17_compute_slot_signals_offset(uint32_t slot);
size_t agxw_g17_compute_slot_kick_offset(uint32_t slot);

/* M5ApplicationCompute::encode_descriptor for `generation`: zero the
 * scheduler record (descriptor +0x4000..+0x40c8), seed it, then encode the
 * 4 KiB prefix. EINVAL for an inadmissible generation (nothing written), a
 * storage within 0x24000 of 2^64 (C only: kernel Rust panics; nothing
 * written) or an encoder refusal (the scheduler record is then already
 * written, as in Rust). */
int agxw_g17_compute_encode_descriptor_object(uint8_t *descriptor,
                                              const struct agxw_g17_compute_owner *owner,
                                              const struct agxw_g17_translated_compute *command,
                                              uint32_t generation);
/* prepare_entry / prepare_kick (EINVAL on refusal, output unchanged). */
int agxw_g17_compute_prepare_entry(uint32_t generation, struct agxw_g17_sksm_prepared *out);
int agxw_g17_compute_prepare_entry_slot(uint32_t generation, uint32_t slot, uint8_t matrix_ops,
                                        struct agxw_g17_sksm_prepared *out);
int agxw_g17_compute_prepare_entry_slot_ex(uint32_t generation, uint32_t slot, uint8_t matrix_ops,
                                           uint8_t g17p_regs,
                                           struct agxw_g17_sksm_prepared *out);
int agxw_g17_compute_prepare_entry_slot_wait(uint32_t generation, uint32_t slot, uint8_t matrix_ops,
                                             uint8_t g17p_regs, uint32_t wait_frag_gen,
                                             struct agxw_g17_sksm_prepared *out);
int agxw_g17_compute_prepare_kick(uint32_t generation, uint8_t out[AGXW_G17_SKSM_ADD_KICKS_BYTES]);

/* M5ApplicationCompute::new before any allocation: ENOTSUPP for a sampler
 * heap/count or the add3 proof, EBUSY unless queue 12's registration is
 * empty. */
int agxw_g17_compute_install_check(const struct agxw_g17_translated_compute *command,
                                   const struct agxw_g17_compute_registration *registration);
/* M5ApplicationCompute::new after allocation and alias checks: every write
 * into the five zeroed objects, in the Rust order. EINVAL on an encoder
 * refusal (the caller then discards the objects, as Rust drops them). */
int agxw_g17_compute_install_encode(const struct agxw_g17_compute_objects *objects,
                                    const struct agxw_g17_compute_owner *owner,
                                    const struct agxw_g17_translated_compute *command);

/* counters(): graph POINTERS+0, +0x30, +0x40. installed(): the registration
 * and the graph control header/bitmap name an installed queue 12. */
void agxw_g17_compute_counters(const uint8_t *graph, uint32_t out[3]);
/* A GPU reset by the firmware. target(): written while the GPU is halted, queue
 * 12 restarts behind everything published so far. rearm(): after the reset, the
 * configuration sent with every dispatch registers the scheduler again. */
void agxw_g17_compute_recovery_target(uint8_t *graph);
void agxw_g17_compute_recovery_rearm(uint8_t *graph);
int agxw_g17_compute_installed(const uint8_t *graph,
                               const struct agxw_g17_compute_registration *registration);

/* prepare_next_dispatch for generation >= 2 (EINVAL, EBUSY; partial writes
 * as in Rust). `owner->storage` is the storage the owner was created with. */
int agxw_g17_compute_stage_next(const struct agxw_g17_compute_objects *objects,
                                const struct agxw_g17_compute_owner *owner,
                                const struct agxw_g17_translated_compute *command,
                                uint32_t generation,
                                const struct agxw_g17_compute_registration *registration);
int agxw_g17_compute_stage_next_staged(const struct agxw_g17_compute_objects *objects,
                                       const struct agxw_g17_compute_owner *owner,
                                       const struct agxw_g17_translated_compute *command,
                                       uint32_t generation,
                                       const struct agxw_g17_compute_registration *registration,
                                       uint8_t *desc_staging);
int agxw_g17_compute_stage_slot(const struct agxw_g17_compute_objects *objects,
                                const struct agxw_g17_compute_owner *owner,
                                const struct agxw_g17_translated_compute *command,
                                uint32_t generation, uint32_t slot, int pipelined,
                                const struct agxw_g17_compute_registration *registration,
                                uint8_t *desc_staging);
int agxw_g17_compute_stage_slot_wait(const struct agxw_g17_compute_objects *objects,
                                     const struct agxw_g17_compute_owner *owner,
                                     const struct agxw_g17_translated_compute *command,
                                     uint32_t generation, uint32_t slot, int pipelined,
                                     uint32_t wait_frag_gen,
                                     const struct agxw_g17_compute_registration *registration,
                                     uint8_t *desc_staging);
/* publish_dispatch: POINTERS+0x40 = head(generation) after the checks. */
int agxw_g17_compute_publish_dispatch(uint8_t *graph, uint32_t generation,
                                      const struct agxw_g17_compute_registration *registration);
int agxw_g17_compute_publish_dispatch_ex(uint8_t *graph, uint32_t generation, int pipelined,
                                         const struct agxw_g17_compute_registration *registration);
/* completion(signalled) from the objects; complete(signalled, generation):
 * returns EINVAL for an inadmissible generation, else 0 with *done set. */
void agxw_g17_compute_read_completion(const struct agxw_g17_compute_objects *objects,
                                      const uint64_t signalled[2],
                                      struct agxw_g17_compute_completion *out);
void agxw_g17_compute_read_completion_slot(const struct agxw_g17_compute_objects *objects,
                                           const uint64_t signalled[2], uint32_t slot,
                                           struct agxw_g17_compute_completion *out);
int agxw_g17_compute_complete(const struct agxw_g17_compute_objects *objects,
                              const uint64_t signalled[2], uint32_t generation, int *done);
int agxw_g17_compute_complete_slot(const struct agxw_g17_compute_objects *objects,
                                   const uint64_t signalled[2], uint32_t generation,
                                   uint32_t slot, int pipelined, int *done);
int agxw_g17_compute_read_timestamps_slot(const struct agxw_g17_compute_objects *objects,
                                          uint32_t slot, uint64_t *start_out,
                                          uint64_t *end_out);

/* ---- resources.rs / live_boot.rs gates and the outer record ---- */

/* live_boot.rs:449-455 and resources.rs:501-503: ENOTSUPP without a retained
 * application render (or crashed, or no render generation yet), EBUSY at the
 * generation cap; for generation 1, ENOTSUPP when a compute owner already
 * exists or outer_head + 2 > 256. *generation is the next compute
 * generation. The retired-graphics test (EBUSY) and the VM handoff are the
 * job's. */
int agxw_g17_compute_session_admit(uint8_t application, uint8_t crashed,
                                   uint32_t common_owner_ready, uint32_t compute_generation,
                                   uint8_t owner_exists, uint32_t outer_head,
                                   uint32_t *generation);
/* publish_application_compute's precondition on the owner for the install
 * record: counters == [0, 0, 1] (else EBUSY). */
int agxw_g17_compute_install_record_ready(const uint8_t *graph);
/* The 24-byte outer ring record: queue address, 2, the inner head
 * (compute_pointer_head(dispatch ? generation : 0)), queue 12, 1. */
int agxw_g17_compute_outer_record(uint8_t dispatch, uint32_t generation,
                                  uint8_t out[AGXW_G17_COMPUTE_OUTER_RECORD_BYTES]);

#if defined(__cplusplus)
}
#endif
#endif
