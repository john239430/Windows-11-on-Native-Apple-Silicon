/* SPDX-License-Identifier: MIT */
/*
 * Per-command allocation roles from Linux Asahi 030248d39b401c94695c9f7df2fed630d35120cd
 * queue/{compute,render}.rs and buffer.rs. This layer only plans ownership;
 * platform backing, UAT maps, cache maintenance, and publication are separate
 * transactions.
 */
#include "agx_submission_memory.h"

#include <string.h>

static bool timestamps_any(const struct ntasi_kmd_uapi_timestamps *timestamps)
{
    return timestamps->start.handle != 0 || timestamps->end.handle != 0;
}

static int add_global(struct ntasi_agx_submission_memory_plan *out,
                      uint16_t command_index, uint16_t role,
                      enum ntasi_agx_heap_class heap_class,
                      uint64_t size)
{
    struct ntasi_agx_submission_global_spec *spec;

    if (out->global_count >= NTASI_AGX_HEAP_SET_MAX_ALLOCATIONS)
        return NTASI_AGX_SUBMISSION_MEMORY_ERR_CAPACITY;
    spec = &out->global[out->global_count++];
    spec->size = size;
    spec->alignment = 0x80;
    spec->role = role;
    spec->command_index = command_index;
    spec->heap_class = (uint8_t)heap_class;
    return NTASI_AGX_SUBMISSION_MEMORY_OK;
}

static int add_vm(struct ntasi_agx_submission_memory_plan *out,
                  uint16_t command_index, uint16_t role,
                  enum ntasi_agx_vm_memory_class memory_class,
                  enum ntasi_agx_submission_memory_lifetime lifetime,
                  uint64_t size)
{
    struct ntasi_agx_submission_vm_spec *spec;

    if (size == 0 || out->vm_count >= NTASI_AGX_SUBMISSION_MAX_VM_ALLOCATIONS)
        return NTASI_AGX_SUBMISSION_MEMORY_ERR_CAPACITY;
    spec = &out->vm[out->vm_count++];
    spec->size = size;
    spec->alignment = NTASI_AGX_VM_MIN_ALIGNMENT;
    spec->role = role;
    spec->command_index = command_index;
    spec->memory_class = (uint8_t)memory_class;
    spec->lifetime = (uint8_t)lifetime;
    return NTASI_AGX_SUBMISSION_MEMORY_OK;
}

static int validate_plan(const struct ntasi_agx_submit_plan *submit,
                         const struct ntasi_agx_submission_memory_options *options,
                         uint64_t *target_tpc_size)
{
    uint64_t tpc_size = options->existing_tpc_size;

    if (submit->hardware_command_count == 0 ||
        submit->hardware_command_count > NTASI_AGX_SUBMIT_MAX_HW_COMMANDS ||
        options->measured_clusters == 0 || options->measured_clusters > 2 ||
        (submit->hardware_command_count < 64 &&
         (options->init_buffer_mask >> submit->hardware_command_count) != 0))
        return NTASI_AGX_SUBMISSION_MEMORY_ERR_ARGUMENT;
    for (uint32_t i = 0; i < submit->hardware_command_count; i++) {
        const struct ntasi_agx_submit_hw_command *command =
            &submit->commands[i];

        if (command->cmd_type == NTASI_KMD_UAPI_CMD_COMPUTE)
            continue;
        if (command->cmd_type == NTASI_KMD_UAPI_CMD_RENDER) {
            struct ntasi_agx_g14x_render_tile_info tile;

            if (ntasi_agx_render_tile_info_build(
                    options->gpu_generation, &command->payload.render,
                    options->measured_clusters,
                    options->debug_disable_clustering, &tile) !=
                NTASI_AGX_RENDER_WORK_OK)
                return NTASI_AGX_SUBMISSION_MEMORY_ERR_RENDER;
            if (tile.tpc_allocation_size > tpc_size)
                tpc_size = tile.tpc_allocation_size;
            continue;
        }
        return NTASI_AGX_SUBMISSION_MEMORY_ERR_COMMAND;
    }
    *target_tpc_size = tpc_size;
    return NTASI_AGX_SUBMISSION_MEMORY_OK;
}

int ntasi_agx_submission_memory_plan_build(
    const struct ntasi_agx_submit_plan *submit,
    const struct ntasi_agx_submission_memory_options *options,
    struct ntasi_agx_submission_memory_plan *out)
{
    uint64_t tpc_size;
    uint64_t target_tpc_size;
    int rc;

    if (submit == NULL || options == NULL || out == NULL)
        return NTASI_AGX_SUBMISSION_MEMORY_ERR_ARGUMENT;
    rc = validate_plan(submit, options, &target_tpc_size);
    if (rc != NTASI_AGX_SUBMISSION_MEMORY_OK)
        return rc;

    memset(out, 0, sizeof(*out));
    out->command_count = submit->hardware_command_count;
    out->gpu_generation = options->gpu_generation;
    tpc_size = options->existing_tpc_size;
    for (uint32_t i = 0; i < submit->hardware_command_count; i++) {
        const struct ntasi_agx_submit_hw_command *command =
            &submit->commands[i];
        struct ntasi_agx_submission_command_memory *memory = &out->commands[i];
        uint16_t command_index = (uint16_t)i;

        memory->global_first = (uint16_t)out->global_count;
        memory->vm_first = (uint16_t)out->vm_count;
        memory->explicit_barrier_mask = command->explicit_barrier_mask;
        if ((command->explicit_barrier_mask & 1u) != 0)
            rc = add_global(out, command_index,
                            NTASI_AGX_MEMORY_EXPLICIT_VDM_BARRIER,
                            NTASI_AGX_HEAP_PRIVATE,
                            NTASI_AGX_G14X_BARRIER_SIZE);
        else
            rc = NTASI_AGX_SUBMISSION_MEMORY_OK;
        if (rc == NTASI_AGX_SUBMISSION_MEMORY_OK &&
            (command->explicit_barrier_mask & 2u) != 0)
            rc = add_global(out, command_index,
                            NTASI_AGX_MEMORY_EXPLICIT_CDM_BARRIER,
                            NTASI_AGX_HEAP_PRIVATE,
                            NTASI_AGX_G14X_BARRIER_SIZE);
        if (rc != NTASI_AGX_SUBMISSION_MEMORY_OK)
            return rc;
        if (command->cmd_type == NTASI_KMD_UAPI_CMD_COMPUTE) {
            bool has_timestamps = timestamps_any(&command->payload.compute.ts);

            memory->has_compute_timestamps = has_timestamps;
            rc = add_global(out, command_index, NTASI_AGX_MEMORY_COMPUTE_WORK,
                            NTASI_AGX_HEAP_GPU_RO,
                            ntasi_agx_compute_work_size(
                                options->gpu_generation));
            if (rc == NTASI_AGX_SUBMISSION_MEMORY_OK)
                rc = add_global(
                    out, command_index, NTASI_AGX_MEMORY_COMPUTE_MICROSEQ,
                    NTASI_AGX_HEAP_PRIVATE,
                    ntasi_agx_compute_microsequence_size(
                        options->gpu_generation, has_timestamps));
            if (rc == NTASI_AGX_SUBMISSION_MEMORY_OK)
                rc = add_global(
                    out, command_index, NTASI_AGX_MEMORY_COMPUTE_TIMESTAMPS,
                    NTASI_AGX_HEAP_SHARED,
                    NTASI_AGX_G14X_COMPUTE_TIMESTAMPS_SIZE);
            if (rc == NTASI_AGX_SUBMISSION_MEMORY_OK)
                rc = add_vm(out, command_index,
                            NTASI_AGX_MEMORY_COMPUTE_PREEMPT,
                            NTASI_AGX_VM_MEMORY_GPU_SHARED_RW,
                            NTASI_AGX_MEMORY_LIFETIME_SUBMISSION,
                            ntasi_agx_compute_preempt_size(
                                options->gpu_generation));
        } else {
            const struct ntasi_kmd_uapi_cmd_render *render =
                &command->payload.render;
            bool vertex_ts = timestamps_any(&render->ts_vtx);
            bool fragment_ts = timestamps_any(&render->ts_frag);
            bool emit_init = (options->init_buffer_mask & (UINT64_C(1) << i)) != 0;

            rc = ntasi_agx_render_tile_info_build(
                options->gpu_generation, render, options->measured_clusters,
                options->debug_disable_clustering, &memory->tile_info);
            if (rc != NTASI_AGX_RENDER_WORK_OK)
                return NTASI_AGX_SUBMISSION_MEMORY_ERR_RENDER;
            memory->has_vertex_timestamps = vertex_ts;
            memory->has_fragment_timestamps = fragment_ts;
            memory->emit_init_buffer = emit_init;

            rc = add_global(out, command_index,
                            NTASI_AGX_MEMORY_RENDER_INTERNAL_BARRIER,
                            NTASI_AGX_HEAP_PRIVATE,
                            NTASI_AGX_G14X_BARRIER_SIZE);
            if (rc == NTASI_AGX_SUBMISSION_MEMORY_OK)
                rc = add_global(out, command_index,
                                NTASI_AGX_MEMORY_RENDER_TIMESTAMPS,
                                NTASI_AGX_HEAP_SHARED,
                                NTASI_AGX_G14X_RENDER_TIMESTAMPS_SIZE);
            if (rc == NTASI_AGX_SUBMISSION_MEMORY_OK)
                rc = add_global(out, command_index, NTASI_AGX_MEMORY_FRAGMENT_WORK,
                                NTASI_AGX_HEAP_GPU_RO,
                                ntasi_agx_fragment_work_size(
                                    options->gpu_generation));
            if (rc == NTASI_AGX_SUBMISSION_MEMORY_OK)
                rc = add_global(
                    out, command_index, NTASI_AGX_MEMORY_FRAGMENT_MICROSEQ,
                    NTASI_AGX_HEAP_PRIVATE,
                    ntasi_agx_fragment_microsequence_size(
                        options->gpu_generation, fragment_ts));
            if (rc == NTASI_AGX_SUBMISSION_MEMORY_OK)
                rc = add_global(out, command_index, NTASI_AGX_MEMORY_VERTEX_WORK,
                                NTASI_AGX_HEAP_GPU_RO,
                                ntasi_agx_vertex_work_size(
                                    options->gpu_generation));
            if (rc == NTASI_AGX_SUBMISSION_MEMORY_OK)
                rc = add_global(
                    out, command_index, NTASI_AGX_MEMORY_VERTEX_MICROSEQ,
                    NTASI_AGX_HEAP_PRIVATE,
                    ntasi_agx_vertex_microsequence_size(
                        options->gpu_generation, vertex_ts));
            if (rc == NTASI_AGX_SUBMISSION_MEMORY_OK && emit_init)
                rc = add_global(out, command_index, NTASI_AGX_MEMORY_INIT_BUFFER,
                                NTASI_AGX_HEAP_PRIVATE,
                                NTASI_AGX_G14X_INIT_BUFFER_SIZE);
            if (rc == NTASI_AGX_SUBMISSION_MEMORY_OK)
                rc = add_global(out, command_index, NTASI_AGX_MEMORY_SCENE,
                                NTASI_AGX_HEAP_SHARED,
                                NTASI_AGX_G14X_SCENE_SIZE);
            if (rc == NTASI_AGX_SUBMISSION_MEMORY_OK &&
                options->gpu_generation != NTASI_AGX_GPU_GENERATION_G13)
                rc = add_global(out, command_index, NTASI_AGX_MEMORY_CONTROL_WORD,
                                NTASI_AGX_HEAP_GPU_SHARED, sizeof(uint32_t));

            if (rc == NTASI_AGX_SUBMISSION_MEMORY_OK)
                rc = add_vm(out, command_index, NTASI_AGX_MEMORY_USER_BUFFER,
                            NTASI_AGX_VM_MEMORY_GPU_SHARED_RW,
                            NTASI_AGX_MEMORY_LIFETIME_SUBMISSION,
                            options->measured_clusters > 1 ? 0x10080 : 0x80);
            if (rc == NTASI_AGX_SUBMISSION_MEMORY_OK)
                rc = add_vm(out, command_index, NTASI_AGX_MEMORY_TVB_HEAPMETA,
                            NTASI_AGX_VM_MEMORY_GPU_SHARED_RW,
                            NTASI_AGX_MEMORY_LIFETIME_SUBMISSION,
                            memory->tile_info.heapmeta_size);
            if (rc == NTASI_AGX_SUBMISSION_MEMORY_OK)
                rc = add_vm(out, command_index, NTASI_AGX_MEMORY_TVB_TILEMAP,
                            NTASI_AGX_VM_MEMORY_GPU_SHARED_RW,
                            NTASI_AGX_MEMORY_LIFETIME_SUBMISSION,
                            memory->tile_info.tilemap_size);
            if (rc == NTASI_AGX_SUBMISSION_MEMORY_OK)
                rc = add_vm(out, command_index, NTASI_AGX_MEMORY_RENDER_PREEMPT,
                            NTASI_AGX_VM_MEMORY_GPU_SHARED_RW,
                            NTASI_AGX_MEMORY_LIFETIME_SUBMISSION,
                            ntasi_agx_render_preempt_size(
                                options->gpu_generation,
                                options->measured_clusters));
            if (rc == NTASI_AGX_SUBMISSION_MEMORY_OK &&
                memory->tile_info.tpc_allocation_size > tpc_size) {
                /* A larger TPC is shared by every later Scene. Allocate the
                 * maximum required by this submission at the first growth
                 * point, rather than creating intermediate retained
                 * generations for monotonically increasing render sizes. */
                rc = add_vm(out, command_index, NTASI_AGX_MEMORY_TPC,
                            NTASI_AGX_VM_MEMORY_GPU_FW_PRIVATE_RW,
                            NTASI_AGX_MEMORY_LIFETIME_QUEUE_BUFFER,
                            target_tpc_size);
                if (rc == NTASI_AGX_SUBMISSION_MEMORY_OK)
                    tpc_size = target_tpc_size;
            }
            /* Linux Buffer::new_scene retains the physical-device cluster
             * arrays whenever the GPU has more than one cluster, even when
             * this command disables vertex clustering and uses one cluster
             * for its tile/TPC calculation. */
            if (rc == NTASI_AGX_SUBMISSION_MEMORY_OK &&
                options->measured_clusters > 1)
                rc = add_vm(out, command_index,
                            NTASI_AGX_MEMORY_CLUSTER_TILEMAPS,
                            NTASI_AGX_VM_MEMORY_GPU_SHARED_RW,
                            NTASI_AGX_MEMORY_LIFETIME_SUBMISSION,
                            memory->tile_info.cluster_tilemaps_size);
            if (rc == NTASI_AGX_SUBMISSION_MEMORY_OK &&
                options->measured_clusters > 1)
                rc = add_vm(out, command_index, NTASI_AGX_MEMORY_CLUSTER_META,
                            NTASI_AGX_VM_MEMORY_GPU_SHARED_RW,
                            NTASI_AGX_MEMORY_LIFETIME_SUBMISSION,
                            memory->tile_info.cluster_meta_size);
            if (rc == NTASI_AGX_SUBMISSION_MEMORY_OK)
                rc = add_vm(out, command_index, NTASI_AGX_MEMORY_AUX_FB,
                            NTASI_AGX_VM_MEMORY_GPU_SHARED_RW,
                            NTASI_AGX_MEMORY_LIFETIME_SUBMISSION,
                            NTASI_AGX_G14X_AUX_FB_SIZE);
        }
        if (rc != NTASI_AGX_SUBMISSION_MEMORY_OK)
            return rc;
        memory->global_count = (uint16_t)(out->global_count - memory->global_first);
        memory->vm_count = (uint16_t)(out->vm_count - memory->vm_first);
    }
    out->final_tpc_size = tpc_size;
    return NTASI_AGX_SUBMISSION_MEMORY_OK;
}
