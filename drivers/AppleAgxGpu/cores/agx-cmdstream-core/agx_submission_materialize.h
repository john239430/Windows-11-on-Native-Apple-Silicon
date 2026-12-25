/* SPDX-License-Identifier: MIT */
#ifndef NTASI_AGX_SUBMISSION_MATERIALIZE_H
#define NTASI_AGX_SUBMISSION_MATERIALIZE_H

/*
 * Atomic preflight + byte-exact T6020/G14X/V13.5 submission materializer.
 * It consumes an already validated allocation binding set and queue/event
 * reservation. It does not publish a heap, write a live ring, arm a sync,
 * send a channel message, or ring a doorbell.
 */

#include "agx_event_backing.h"
#include "agx_queue.h"
#include "agx_submission_bindings.h"

#define NTASI_AGX_SUBMISSION_MAX_RING_ENTRIES \
    (NTASI_AGX_SUBMIT_MAX_HW_COMMANDS * 4u)

enum ntasi_agx_submission_materialize_status {
    NTASI_AGX_SUBMISSION_MATERIALIZE_OK = 0,
    NTASI_AGX_SUBMISSION_MATERIALIZE_ERR_ARGUMENT = -1,
    NTASI_AGX_SUBMISSION_MATERIALIZE_ERR_PLAN = -2,
    NTASI_AGX_SUBMISSION_MATERIALIZE_ERR_BINDING = -3,
    NTASI_AGX_SUBMISSION_MATERIALIZE_ERR_RESERVATION = -4,
    NTASI_AGX_SUBMISSION_MATERIALIZE_ERR_RESOURCE = -5,
    NTASI_AGX_SUBMISSION_MATERIALIZE_ERR_SERIALIZER = -6,
};

struct ntasi_agx_submission_queue_resources {
    uint32_t queue_id;
    /* NTASI_AGX_GPU_GENERATION_DEFAULT keeps the G14X layouts. */
    uint32_t gpu_generation;
    uint32_t core_mask[2]; /* packed SGX CORE_MASKS words, G13 only */
    /* Globally monotonic firmware queue identity.  queue_id above is the
     * bounded logical/KMD ledger slot and may be reused after DestroyContext;
     * firmware_queue_id must not be reused within one firmware epoch. */
    uint32_t firmware_queue_id;
    uint32_t vm_slot;
    uint64_t counter_base;
    uint64_t notifier_dva;
    uint64_t queue_info_dva[NTASI_AGX_QUEUE_PIPE_COUNT];
    uint64_t stats_dva[NTASI_AGX_QUEUE_PIPE_COUNT];
    uint64_t buffer_info_dva;
    uint64_t buffer_kernel_dva;
    uint64_t buffer_stats_dva;
    uint64_t usc_exec_base;
    uint32_t tvb_block_count;
    /* Internal serialization A/B. The validated plan remains unchanged so
     * KMD residency/writeback ownership still covers every attachment; only
     * the firmware StartFragment/Finalize attachment table is omitted. */
    uint8_t suppress_fragment_attachments;
    struct ntasi_agx_event_backing_config events;
};

struct ntasi_agx_submission_user_timestamps {
    uint64_t vertex_start_dva;
    uint64_t vertex_end_dva;
    uint64_t fragment_start_dva;
    uint64_t fragment_end_dva;
    uint64_t compute_start_dva;
    uint64_t compute_end_dva;
};

struct ntasi_agx_submission_command_result {
    uint64_t work_dva[2]; /* render: vertex, fragment; compute: [0] */
    uint32_t stamp[2];
    uint64_t event_seq[2];
    uint32_t scene_slot;
};

struct ntasi_agx_submission_materialized {
    uint32_t ring_count[NTASI_AGX_QUEUE_PIPE_COUNT];
    uint64_t ring_dva[NTASI_AGX_QUEUE_PIPE_COUNT]
                     [NTASI_AGX_SUBMISSION_MAX_RING_ENTRIES];
    uint64_t counter_end;
    /*
     * The notifier-threshold increment this submission owes.
     *
     * Asahi raises the notifier threshold by exactly this per job, and
     * firmware withholds the completion event until its processed count
     * reaches it (queue/mod.rs:284-330). It is carried out here because the
     * plan that computes it dies at materialize, and the publication stage --
     * which is the only place that runs exactly once, before any doorbell --
     * already receives this struct. Consumed by
     * ntasi_agx_notifier_threshold_raise(); see agx_notifier_threshold.h for
     * why the arithmetic is not done inline.
     */
    uint32_t notification_count;
    /* Linux Asahi advances the persistent TVB Buffer once per render. */
    uint32_t render_count;
    struct ntasi_agx_submission_command_result
        commands[NTASI_AGX_SUBMIT_MAX_HW_COMMANDS];
};

/* Every render command needs a source-pinned BufferManager slot. Non-render
 * entries in scene_slot must be UINT32_MAX. User timestamp DVAs are resolved
 * by the platform object manager before this call. Failure before the write
 * pass leaves every bound allocation and out unchanged. */
/*
 * Which reconciliation refused, and with what numbers. ERR_RESERVATION is
 * returned from four different comparisons and every one of them collapses to
 * the same code, so the code alone cannot name the defect. `site` names the
 * comparison; `pipe`, `expected` (what the reservation promised) and `actual`
 * (what this pass produced) are the two operands that disagreed.
 *
 * Zero-initialize and pass NULL if not wanted.
 */
#define NTASI_AGX_MATERIALIZE_SITE_NONE            0u
#define NTASI_AGX_MATERIALIZE_SITE_PIPE_MASK       1u
#define NTASI_AGX_MATERIALIZE_SITE_TOPO_COMMANDS   2u
#define NTASI_AGX_MATERIALIZE_SITE_TOPO_EVENTS     3u
#define NTASI_AGX_MATERIALIZE_SITE_EVENT_SLOT      4u
#define NTASI_AGX_MATERIALIZE_SITE_RING_COUNT      5u
#define NTASI_AGX_MATERIALIZE_SITE_ORDINAL         6u
#define NTASI_AGX_MATERIALIZE_SITE_PRIOR_EVENT     7u

struct ntasi_agx_submission_materialize_diag {
    uint32_t site;
    uint32_t pipe;
    uint32_t expected;
    uint32_t actual;
    /* Optional platform clock. The materializer remains freestanding when
     * this is NULL; a platform profiler can supply a monotonic tick source to
     * split the deterministic pass without placing platform APIs in this
     * portable core. */
    uint64_t (*read_clock)(void *context);
    void *clock_context;
    uint64_t validate_ticks;
    uint64_t dry_run_ticks;
    uint64_t global_clear_ticks;
    uint64_t vm_clear_ticks;
    uint64_t write_run_ticks;
    uint64_t global_clear_bytes;
    uint64_t vm_clear_bytes;
};

int ntasi_agx_submission_materialize_ex(
    const struct ntasi_agx_submit_plan *submit,
    const struct ntasi_agx_submission_memory_plan *memory,
    const struct ntasi_agx_submission_binding_set *bindings,
    const struct ntasi_agx_queue_reservation *reservation,
    const struct ntasi_agx_submission_queue_resources *resources,
    const struct ntasi_agx_submission_user_timestamps *timestamps,
    const uint32_t scene_slot[NTASI_AGX_SUBMIT_MAX_HW_COMMANDS],
    struct ntasi_agx_submission_materialized *out,
    struct ntasi_agx_submission_materialize_diag *diag);

int ntasi_agx_submission_materialize(
    const struct ntasi_agx_submit_plan *submit,
    const struct ntasi_agx_submission_memory_plan *memory,
    const struct ntasi_agx_submission_binding_set *bindings,
    const struct ntasi_agx_queue_reservation *reservation,
    const struct ntasi_agx_submission_queue_resources *resources,
    const struct ntasi_agx_submission_user_timestamps *timestamps,
    const uint32_t scene_slot[NTASI_AGX_SUBMIT_MAX_HW_COMMANDS],
    struct ntasi_agx_submission_materialized *out);

#endif /* NTASI_AGX_SUBMISSION_MATERIALIZE_H */
