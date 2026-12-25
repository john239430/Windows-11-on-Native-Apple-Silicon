/* SPDX-License-Identifier: MIT */
#include "agx_submission_bindings.h"

#include <string.h>

static bool is_power_of_two(uint64_t value)
{
    return value != 0 && (value & (value - 1u)) == 0;
}

static bool binding_range_valid(
    const struct ntasi_agx_submission_binding *binding)
{
    return binding->dva != 0 && binding->cpu_address != 0 &&
           binding->size != 0 && binding->reserved_size >= binding->size &&
           binding->dva <= UINT64_MAX - binding->reserved_size &&
           binding->reserved_size <= UINTPTR_MAX &&
           binding->cpu_address <=
               UINTPTR_MAX - (uintptr_t)binding->reserved_size &&
           binding->reserved == 0;
}

static bool ranges_overlap(uint64_t a, uint64_t as, uint64_t b, uint64_t bs)
{
    if (a < b)
        return b - a < as;
    return a - b < bs;
}

static bool bindings_overlap(
    const struct ntasi_agx_submission_binding *a,
    const struct ntasi_agx_submission_binding *b)
{
    return ranges_overlap(a->dva, a->reserved_size,
                          b->dva, b->reserved_size) ||
           ranges_overlap((uint64_t)a->cpu_address, a->reserved_size,
                          (uint64_t)b->cpu_address, b->reserved_size);
}

static bool global_spec_valid(
    const struct ntasi_agx_submission_global_spec *spec,
    uint16_t command_index)
{
    return spec->size != 0 && is_power_of_two(spec->alignment) &&
           spec->role >= NTASI_AGX_MEMORY_COMPUTE_WORK &&
           spec->role <= NTASI_AGX_MEMORY_AUX_FB &&
           spec->command_index == command_index &&
           spec->heap_class < NTASI_AGX_HEAP_CLASS_COUNT &&
           spec->lifetime == NTASI_AGX_MEMORY_LIFETIME_SUBMISSION &&
           spec->reserved[0] == 0 && spec->reserved[1] == 0;
}

static bool vm_spec_valid(const struct ntasi_agx_submission_vm_spec *spec,
                          uint16_t command_index)
{
    return spec->size != 0 && is_power_of_two(spec->alignment) &&
           spec->role >= NTASI_AGX_MEMORY_COMPUTE_WORK &&
           spec->role <= NTASI_AGX_MEMORY_AUX_FB &&
           spec->command_index == command_index &&
           spec->memory_class <= NTASI_AGX_VM_MEMORY_GPU_FW_PRIVATE_RW &&
           spec->lifetime <= NTASI_AGX_MEMORY_LIFETIME_QUEUE_BUFFER &&
           spec->reserved[0] == 0 && spec->reserved[1] == 0;
}

static bool global_role(const struct ntasi_agx_submission_memory_plan *plan,
                        uint32_t command_index, uint32_t relative_index,
                        uint16_t role)
{
    const struct ntasi_agx_submission_command_memory *command =
        &plan->commands[command_index];

    return relative_index < command->global_count &&
           plan->global[command->global_first + relative_index].role == role;
}

static bool vm_role(const struct ntasi_agx_submission_memory_plan *plan,
                    uint32_t command_index, uint32_t relative_index,
                    uint16_t role)
{
    const struct ntasi_agx_submission_command_memory *command =
        &plan->commands[command_index];

    return relative_index < command->vm_count &&
           plan->vm[command->vm_first + relative_index].role == role;
}

static int validate_compute_shape(
    const struct ntasi_agx_submission_memory_plan *plan,
    uint32_t command_index)
{
    const struct ntasi_agx_submission_command_memory *command =
        &plan->commands[command_index];

    uint32_t global_index = 0;

    if ((command->explicit_barrier_mask & 1u) != 0 &&
        !global_role(plan, command_index, global_index++,
                     NTASI_AGX_MEMORY_EXPLICIT_VDM_BARRIER))
        return NTASI_AGX_SUBMISSION_BINDINGS_ERR_MISMATCH;
    if ((command->explicit_barrier_mask & 2u) != 0 &&
        !global_role(plan, command_index, global_index++,
                     NTASI_AGX_MEMORY_EXPLICIT_CDM_BARRIER))
        return NTASI_AGX_SUBMISSION_BINDINGS_ERR_MISMATCH;
    if (!global_role(plan, command_index, global_index++,
                     NTASI_AGX_MEMORY_COMPUTE_WORK) ||
        !global_role(plan, command_index, global_index++,
                     NTASI_AGX_MEMORY_COMPUTE_MICROSEQ) ||
        !global_role(plan, command_index, global_index++,
                     NTASI_AGX_MEMORY_COMPUTE_TIMESTAMPS) ||
        global_index != command->global_count ||
        !vm_role(plan, command_index, 0,
                 NTASI_AGX_MEMORY_COMPUTE_PREEMPT) ||
        command->has_vertex_timestamps || command->has_fragment_timestamps ||
        command->emit_init_buffer ||
        command->explicit_barrier_mask > 3u || command->reserved[0] != 0 ||
        command->reserved[1] != 0 ||
        command->tile_info.tpc_allocation_size != 0)
        return NTASI_AGX_SUBMISSION_BINDINGS_ERR_MISMATCH;
    return NTASI_AGX_SUBMISSION_BINDINGS_OK;
}

static int validate_render_shape(
    const struct ntasi_agx_submission_memory_plan *plan,
    uint32_t command_index, uint32_t *queue_tpc_count)
{
    const struct ntasi_agx_submission_command_memory *command =
        &plan->commands[command_index];
    uint32_t global_index = 0;
    uint32_t vm_index = 0;

    if (command->explicit_barrier_mask > 3u)
        return NTASI_AGX_SUBMISSION_BINDINGS_ERR_MISMATCH;
    if ((command->explicit_barrier_mask & 1u) != 0 &&
        !global_role(plan, command_index, global_index++,
                     NTASI_AGX_MEMORY_EXPLICIT_VDM_BARRIER))
        return NTASI_AGX_SUBMISSION_BINDINGS_ERR_MISMATCH;
    if ((command->explicit_barrier_mask & 2u) != 0 &&
        !global_role(plan, command_index, global_index++,
                     NTASI_AGX_MEMORY_EXPLICIT_CDM_BARRIER))
        return NTASI_AGX_SUBMISSION_BINDINGS_ERR_MISMATCH;
    if (!global_role(plan, command_index, global_index++,
                     NTASI_AGX_MEMORY_RENDER_INTERNAL_BARRIER) ||
        !global_role(plan, command_index, global_index++,
                     NTASI_AGX_MEMORY_RENDER_TIMESTAMPS) ||
        !global_role(plan, command_index, global_index++,
                     NTASI_AGX_MEMORY_FRAGMENT_WORK) ||
        !global_role(plan, command_index, global_index++,
                     NTASI_AGX_MEMORY_FRAGMENT_MICROSEQ) ||
        !global_role(plan, command_index, global_index++,
                     NTASI_AGX_MEMORY_VERTEX_WORK) ||
        !global_role(plan, command_index, global_index++,
                     NTASI_AGX_MEMORY_VERTEX_MICROSEQ))
        return NTASI_AGX_SUBMISSION_BINDINGS_ERR_MISMATCH;
    if (command->emit_init_buffer &&
        !global_role(plan, command_index, global_index++,
                     NTASI_AGX_MEMORY_INIT_BUFFER))
        return NTASI_AGX_SUBMISSION_BINDINGS_ERR_MISMATCH;
    if (!global_role(plan, command_index, global_index++,
                     NTASI_AGX_MEMORY_SCENE))
        return NTASI_AGX_SUBMISSION_BINDINGS_ERR_MISMATCH;
    if (plan->gpu_generation != NTASI_AGX_GPU_GENERATION_G13) {
        if (!global_role(plan, command_index, global_index++,
                         NTASI_AGX_MEMORY_CONTROL_WORD))
            return NTASI_AGX_SUBMISSION_BINDINGS_ERR_MISMATCH;
    }
    if (global_index != command->global_count)
        return NTASI_AGX_SUBMISSION_BINDINGS_ERR_MISMATCH;

    if (!vm_role(plan, command_index, vm_index++,
                 NTASI_AGX_MEMORY_USER_BUFFER) ||
        !vm_role(plan, command_index, vm_index++,
                 NTASI_AGX_MEMORY_TVB_HEAPMETA) ||
        !vm_role(plan, command_index, vm_index++,
                 NTASI_AGX_MEMORY_TVB_TILEMAP) ||
        !vm_role(plan, command_index, vm_index++,
                 NTASI_AGX_MEMORY_RENDER_PREEMPT))
        return NTASI_AGX_SUBMISSION_BINDINGS_ERR_MISMATCH;
    if (vm_role(plan, command_index, vm_index, NTASI_AGX_MEMORY_TPC)) {
        (*queue_tpc_count)++;
        vm_index++;
    }
    if (vm_role(plan, command_index, vm_index,
                NTASI_AGX_MEMORY_CLUSTER_TILEMAPS)) {
        vm_index++;
        if (!vm_role(plan, command_index, vm_index++,
                     NTASI_AGX_MEMORY_CLUSTER_META))
            return NTASI_AGX_SUBMISSION_BINDINGS_ERR_MISMATCH;
    }
    if (!vm_role(plan, command_index, vm_index++, NTASI_AGX_MEMORY_AUX_FB) ||
        vm_index != command->vm_count ||
        command->has_compute_timestamps || command->reserved[0] != 0 ||
        command->reserved[1] != 0 ||
        command->tile_info.tpc_allocation_size == 0 ||
        command->tile_info.tpc_allocation_size > plan->final_tpc_size)
        return NTASI_AGX_SUBMISSION_BINDINGS_ERR_MISMATCH;
    return NTASI_AGX_SUBMISSION_BINDINGS_OK;
}

static int validate_plan(
    const struct ntasi_agx_submission_memory_plan *plan,
    uint32_t *expected_submission_vm, uint64_t *render_command_mask)
{
    uint32_t global_next = 0;
    uint32_t vm_next = 0;
    uint32_t queue_tpc_count = 0;
    uint64_t render_mask = 0;

    if (plan->command_count == 0 ||
        plan->command_count > NTASI_AGX_SUBMIT_MAX_HW_COMMANDS ||
        plan->global_count > NTASI_AGX_HEAP_SET_MAX_ALLOCATIONS ||
        plan->vm_count > NTASI_AGX_SUBMISSION_MAX_VM_ALLOCATIONS)
        return NTASI_AGX_SUBMISSION_BINDINGS_ERR_ARGUMENT;
    for (uint32_t i = 0; i < plan->command_count; i++) {
        const struct ntasi_agx_submission_command_memory *command =
            &plan->commands[i];
        int rc;

        if (command->global_first != global_next ||
            command->vm_first != vm_next ||
            command->global_count > plan->global_count - global_next ||
            command->vm_count > plan->vm_count - vm_next)
            return NTASI_AGX_SUBMISSION_BINDINGS_ERR_MISMATCH;
        for (uint32_t j = 0; j < command->global_count; j++) {
            if (!global_spec_valid(&plan->global[global_next + j],
                                   (uint16_t)i))
                return NTASI_AGX_SUBMISSION_BINDINGS_ERR_MISMATCH;
        }
        for (uint32_t j = 0; j < command->vm_count; j++) {
            if (!vm_spec_valid(&plan->vm[vm_next + j], (uint16_t)i))
                return NTASI_AGX_SUBMISSION_BINDINGS_ERR_MISMATCH;
        }
        if (global_role(plan, i,
                        (command->explicit_barrier_mask & 1u) +
                        ((command->explicit_barrier_mask >> 1) & 1u),
                        NTASI_AGX_MEMORY_COMPUTE_WORK)) {
            rc = validate_compute_shape(plan, i);
        } else {
            rc = validate_render_shape(plan, i, &queue_tpc_count);
            render_mask |= UINT64_C(1) << i;
        }
        if (rc != NTASI_AGX_SUBMISSION_BINDINGS_OK)
            return rc;
        global_next += command->global_count;
        vm_next += command->vm_count;
    }
    if (global_next != plan->global_count || vm_next != plan->vm_count ||
        queue_tpc_count > 1 ||
        (render_mask != 0 && plan->final_tpc_size == 0))
        return NTASI_AGX_SUBMISSION_BINDINGS_ERR_MISMATCH;
    for (uint32_t i = 0; i < plan->vm_count; i++) {
        const struct ntasi_agx_submission_vm_spec *spec = &plan->vm[i];

        if (spec->lifetime == NTASI_AGX_MEMORY_LIFETIME_SUBMISSION) {
            (*expected_submission_vm)++;
        } else if (spec->role != NTASI_AGX_MEMORY_TPC ||
                   spec->memory_class !=
                       NTASI_AGX_VM_MEMORY_GPU_FW_PRIVATE_RW ||
                   spec->size != plan->final_tpc_size) {
            return NTASI_AGX_SUBMISSION_BINDINGS_ERR_MISMATCH;
        }
    }
    *render_command_mask = render_mask;
    return NTASI_AGX_SUBMISSION_BINDINGS_OK;
}

static int validate_no_overlap(
    const struct ntasi_agx_submission_binding *global,
    uint32_t global_count,
    const struct ntasi_agx_submission_indexed_binding *vm,
    uint32_t vm_count,
    const struct ntasi_agx_submission_binding *tpc,
    bool has_tpc)
{
    for (uint32_t i = 0; i < global_count; i++) {
        for (uint32_t j = i + 1; j < global_count; j++) {
            if (bindings_overlap(&global[i], &global[j]))
                return NTASI_AGX_SUBMISSION_BINDINGS_ERR_OVERLAP;
        }
        for (uint32_t j = 0; j < vm_count; j++) {
            if (bindings_overlap(&global[i], &vm[j].binding))
                return NTASI_AGX_SUBMISSION_BINDINGS_ERR_OVERLAP;
        }
        if (has_tpc && bindings_overlap(&global[i], tpc))
            return NTASI_AGX_SUBMISSION_BINDINGS_ERR_OVERLAP;
    }
    for (uint32_t i = 0; i < vm_count; i++) {
        for (uint32_t j = i + 1; j < vm_count; j++) {
            if (bindings_overlap(&vm[i].binding, &vm[j].binding))
                return NTASI_AGX_SUBMISSION_BINDINGS_ERR_OVERLAP;
        }
        if (has_tpc && bindings_overlap(&vm[i].binding, tpc))
            return NTASI_AGX_SUBMISSION_BINDINGS_ERR_OVERLAP;
    }
    return NTASI_AGX_SUBMISSION_BINDINGS_OK;
}

int ntasi_agx_submission_binding_set_build(
    const struct ntasi_agx_submission_memory_plan *plan,
    const struct ntasi_agx_submission_binding *global,
    uint32_t global_count,
    const struct ntasi_agx_submission_indexed_binding *vm,
    uint32_t vm_count,
    const struct ntasi_agx_submission_binding *tpc,
    struct ntasi_agx_submission_binding_set *out)
{
    uint32_t expected_vm = 0;
    uint64_t render_command_mask = 0;
    bool has_render;
    int rc;

    if (plan == NULL || global == NULL || out == NULL ||
        (vm_count != 0 && vm == NULL) ||
        plan->global_count != global_count)
        return NTASI_AGX_SUBMISSION_BINDINGS_ERR_ARGUMENT;
    rc = validate_plan(plan, &expected_vm, &render_command_mask);
    if (rc != NTASI_AGX_SUBMISSION_BINDINGS_OK)
        return rc;
    has_render = render_command_mask != 0;
    if (vm_count != expected_vm)
        return NTASI_AGX_SUBMISSION_BINDINGS_ERR_COUNT;

    for (uint32_t i = 0; i < global_count; i++) {
        const struct ntasi_agx_submission_global_spec *spec = &plan->global[i];

        if (!binding_range_valid(&global[i]))
            return NTASI_AGX_SUBMISSION_BINDINGS_ERR_RANGE;
        if (global[i].role != spec->role ||
            global[i].command_index != spec->command_index ||
            global[i].memory_class != spec->heap_class ||
            global[i].lifetime != NTASI_AGX_MEMORY_LIFETIME_SUBMISSION ||
            global[i].size != spec->size ||
            (global[i].dva & (spec->alignment - 1u)) != 0)
            return NTASI_AGX_SUBMISSION_BINDINGS_ERR_MISMATCH;
    }
    for (uint32_t i = 0; i < vm_count; i++) {
        const struct ntasi_agx_submission_vm_spec *spec;

        if (vm[i].reserved != 0 || vm[i].plan_index >= plan->vm_count)
            return NTASI_AGX_SUBMISSION_BINDINGS_ERR_MISMATCH;
        spec = &plan->vm[vm[i].plan_index];
        if (!binding_range_valid(&vm[i].binding))
            return NTASI_AGX_SUBMISSION_BINDINGS_ERR_RANGE;
        if (spec->lifetime != NTASI_AGX_MEMORY_LIFETIME_SUBMISSION ||
            vm[i].binding.role != spec->role ||
            vm[i].binding.command_index != spec->command_index ||
            vm[i].binding.memory_class != spec->memory_class ||
            vm[i].binding.lifetime != spec->lifetime ||
            vm[i].binding.size != spec->size ||
            (vm[i].binding.dva & (spec->alignment - 1u)) != 0)
            return NTASI_AGX_SUBMISSION_BINDINGS_ERR_MISMATCH;
        for (uint32_t j = 0; j < i; j++) {
            if (vm[j].plan_index == vm[i].plan_index)
                return NTASI_AGX_SUBMISSION_BINDINGS_ERR_MISMATCH;
        }
    }
    if (has_render) {
        if (tpc == NULL || !binding_range_valid(tpc))
            return NTASI_AGX_SUBMISSION_BINDINGS_ERR_RANGE;
        if (tpc->role != NTASI_AGX_MEMORY_TPC ||
            tpc->memory_class != NTASI_AGX_VM_MEMORY_GPU_FW_PRIVATE_RW ||
            tpc->lifetime != NTASI_AGX_MEMORY_LIFETIME_QUEUE_BUFFER ||
            tpc->size < plan->final_tpc_size ||
            (tpc->dva & (NTASI_AGX_VM_MIN_ALIGNMENT - 1u)) != 0)
            return NTASI_AGX_SUBMISSION_BINDINGS_ERR_MISMATCH;
    } else if (tpc != NULL) {
        return NTASI_AGX_SUBMISSION_BINDINGS_ERR_MISMATCH;
    }
    rc = validate_no_overlap(global, global_count, vm, vm_count,
                             tpc, has_render);
    if (rc != NTASI_AGX_SUBMISSION_BINDINGS_OK)
        return rc;

    /* All potentially failing work is complete. Populate the pool-owned
     * output directly instead of placing this ~70 KiB object on the kernel
     * stack. */
    memset(out, 0, sizeof(*out));
    out->command_count = plan->command_count;
    out->global_count = global_count;
    out->vm_count = vm_count;
    out->has_tpc = has_render;
    out->render_command_mask = render_command_mask;
    memcpy(out->global, global, global_count * sizeof(*global));
    if (vm_count != 0)
        memcpy(out->vm, vm, vm_count * sizeof(*vm));
    if (has_render) {
        out->tpc = *tpc;
        out->tpc.command_index = UINT16_MAX;
    }
    return NTASI_AGX_SUBMISSION_BINDINGS_OK;
}

int ntasi_agx_submission_binding_find(
    const struct ntasi_agx_submission_binding_set *set,
    uint16_t command_index,
    uint16_t role,
    struct ntasi_agx_submission_binding *out)
{
    const struct ntasi_agx_submission_binding *found = NULL;

    if (set == NULL || out == NULL || set->command_count == 0 ||
        set->command_count > NTASI_AGX_SUBMIT_MAX_HW_COMMANDS ||
        set->global_count > NTASI_AGX_HEAP_SET_MAX_ALLOCATIONS ||
        set->vm_count > NTASI_AGX_SUBMISSION_MAX_VM_ALLOCATIONS ||
        command_index >= set->command_count)
        return NTASI_AGX_SUBMISSION_BINDINGS_ERR_ARGUMENT;
    if (role == NTASI_AGX_MEMORY_TPC && set->has_tpc &&
        (set->render_command_mask & (UINT64_C(1) << command_index)) != 0) {
        *out = set->tpc;
        out->command_index = command_index;
        return NTASI_AGX_SUBMISSION_BINDINGS_OK;
    }
    for (uint32_t i = 0; i < set->global_count; i++) {
        if (set->global[i].command_index == command_index &&
            set->global[i].role == role) {
            if (found != NULL)
                return NTASI_AGX_SUBMISSION_BINDINGS_ERR_MISMATCH;
            found = &set->global[i];
        }
    }
    for (uint32_t i = 0; i < set->vm_count; i++) {
        if (set->vm[i].binding.command_index == command_index &&
            set->vm[i].binding.role == role) {
            if (found != NULL)
                return NTASI_AGX_SUBMISSION_BINDINGS_ERR_MISMATCH;
            found = &set->vm[i].binding;
        }
    }
    if (found == NULL)
        return NTASI_AGX_SUBMISSION_BINDINGS_ERR_NOT_FOUND;
    *out = *found;
    return NTASI_AGX_SUBMISSION_BINDINGS_OK;
}
