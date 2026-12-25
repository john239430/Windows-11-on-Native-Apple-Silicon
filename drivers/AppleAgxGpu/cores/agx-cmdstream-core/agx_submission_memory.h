/* SPDX-License-Identifier: MIT */
#ifndef NTASI_AGX_SUBMISSION_MEMORY_H
#define NTASI_AGX_SUBMISSION_MEMORY_H

#include "agx_compute_work.h"
#include "agx_heap_set.h"
#include "agx_render_work.h"

#include <stdbool.h>
#include <stdint.h>

#define NTASI_AGX_SUBMISSION_MAX_VM_ALLOCATIONS 768u
/* fw::buffer::Scene, G >= G14X and V >= V13_3: two control words (0x10) +
 * the 0x38-byte packed body. See the offset table in scene_build(). */
#define NTASI_AGX_G14X_SCENE_SIZE 0x48u
#define NTASI_AGX_G14X_RENDER_TIMESTAMPS_SIZE 0x20u
#define NTASI_AGX_G14X_COMPUTE_TIMESTAMPS_SIZE 0x10u
#define NTASI_AGX_G14X_BARRIER_SIZE 0x40u
#define NTASI_AGX_G14X_AUX_FB_SIZE 0x8000u
#define NTASI_AGX_VM_MIN_ALIGNMENT 0x8000u

_Static_assert(NTASI_AGX_HEAP_SET_MAX_ALLOCATIONS >=
                   NTASI_AGX_SUBMIT_MAX_HW_COMMANDS * 9u,
               "global plan must fit 64 render commands with InitBuffer");
_Static_assert(NTASI_AGX_SUBMISSION_MAX_VM_ALLOCATIONS >=
                   NTASI_AGX_SUBMIT_MAX_HW_COMMANDS * 8u,
               "VM plan must fit 64 first-use clustered render commands");

enum ntasi_agx_submission_memory_status {
    NTASI_AGX_SUBMISSION_MEMORY_OK = 0,
    NTASI_AGX_SUBMISSION_MEMORY_ERR_ARGUMENT = -1,
    NTASI_AGX_SUBMISSION_MEMORY_ERR_COMMAND = -2,
    NTASI_AGX_SUBMISSION_MEMORY_ERR_CAPACITY = -3,
    NTASI_AGX_SUBMISSION_MEMORY_ERR_RENDER = -4,
};

enum ntasi_agx_submission_memory_role {
    NTASI_AGX_MEMORY_COMPUTE_WORK = 1,
    NTASI_AGX_MEMORY_COMPUTE_MICROSEQ,
    NTASI_AGX_MEMORY_COMPUTE_TIMESTAMPS,
    NTASI_AGX_MEMORY_COMPUTE_PREEMPT,
    NTASI_AGX_MEMORY_EXPLICIT_VDM_BARRIER,
    NTASI_AGX_MEMORY_EXPLICIT_CDM_BARRIER,
    NTASI_AGX_MEMORY_RENDER_INTERNAL_BARRIER,
    NTASI_AGX_MEMORY_RENDER_TIMESTAMPS,
    NTASI_AGX_MEMORY_FRAGMENT_WORK,
    NTASI_AGX_MEMORY_FRAGMENT_MICROSEQ,
    NTASI_AGX_MEMORY_VERTEX_WORK,
    NTASI_AGX_MEMORY_VERTEX_MICROSEQ,
    NTASI_AGX_MEMORY_INIT_BUFFER,
    NTASI_AGX_MEMORY_SCENE,
    NTASI_AGX_MEMORY_CONTROL_WORD,
    NTASI_AGX_MEMORY_USER_BUFFER,
    NTASI_AGX_MEMORY_TVB_HEAPMETA,
    NTASI_AGX_MEMORY_TVB_TILEMAP,
    NTASI_AGX_MEMORY_RENDER_PREEMPT,
    NTASI_AGX_MEMORY_TPC,
    NTASI_AGX_MEMORY_CLUSTER_TILEMAPS,
    NTASI_AGX_MEMORY_CLUSTER_META,
    NTASI_AGX_MEMORY_AUX_FB,
};

enum ntasi_agx_vm_memory_class {
    NTASI_AGX_VM_MEMORY_GPU_SHARED_RW = 0,
    NTASI_AGX_VM_MEMORY_GPU_FW_PRIVATE_RW = 1,
};

enum ntasi_agx_submission_memory_lifetime {
    NTASI_AGX_MEMORY_LIFETIME_SUBMISSION = 0,
    /* Retained by the queue-owned Linux BufferInner across submissions. */
    NTASI_AGX_MEMORY_LIFETIME_QUEUE_BUFFER = 1,
};

struct ntasi_agx_submission_global_spec {
    uint64_t size;
    uint64_t alignment;
    uint16_t role;
    uint16_t command_index;
    uint8_t heap_class;
    uint8_t lifetime;
    uint8_t reserved[2];
};

struct ntasi_agx_submission_vm_spec {
    uint64_t size;
    uint64_t alignment;
    uint16_t role;
    uint16_t command_index;
    uint8_t memory_class;
    uint8_t lifetime;
    uint8_t reserved[2];
};

struct ntasi_agx_submission_memory_options {
    /* NTASI_AGX_GPU_GENERATION_DEFAULT keeps the G14X layouts. */
    uint32_t gpu_generation;
    uint32_t measured_clusters;
    bool debug_disable_clustering;
    uint64_t init_buffer_mask; /* one bit per hardware command */
    /*
     * The InitBuffer decision, taken BEFORE the submission reservation and
     * handed down here rather than recomputed.
     *
     * The InitBuffer occupies a vertex-pipe ring entry, so the reservation has
     * to be sized for it -- but the reservation is taken before this prepare
     * can run. Deciding twice is how the two disagreed: the reservation counted
     * without it and validate_topology recomputed with it, so every render was
     * refused with ERR_RESERVATION before reaching the firmware. The caller now
     * predicts once, sizes the reservation, and passes the answer in;
     * prediction_valid licenses it, and the prepare VERIFIES the live
     * conditions still agree instead of quietly overriding them.
     */
    uint32_t init_buffer_prediction_valid;
    uint32_t init_buffer_predicted;
    uint64_t existing_tpc_size;
};

struct ntasi_agx_submission_command_memory {
    uint16_t global_first;
    uint16_t global_count;
    uint16_t vm_first;
    uint16_t vm_count;
    bool has_vertex_timestamps;
    bool has_fragment_timestamps;
    bool has_compute_timestamps;
    bool emit_init_buffer;
    uint8_t explicit_barrier_mask;
    uint8_t reserved[2];
    struct ntasi_agx_g14x_render_tile_info tile_info;
};

struct ntasi_agx_submission_memory_plan {
    uint32_t command_count;
    uint32_t gpu_generation;
    uint32_t global_count;
    uint32_t vm_count;
    uint64_t final_tpc_size;
    struct ntasi_agx_submission_command_memory
        commands[NTASI_AGX_SUBMIT_MAX_HW_COMMANDS];
    struct ntasi_agx_submission_global_spec
        global[NTASI_AGX_HEAP_SET_MAX_ALLOCATIONS];
    struct ntasi_agx_submission_vm_spec
        vm[NTASI_AGX_SUBMISSION_MAX_VM_ALLOCATIONS];
};

int ntasi_agx_submission_memory_plan_build(
    const struct ntasi_agx_submit_plan *submit,
    const struct ntasi_agx_submission_memory_options *options,
    struct ntasi_agx_submission_memory_plan *out);

#endif /* NTASI_AGX_SUBMISSION_MEMORY_H */
