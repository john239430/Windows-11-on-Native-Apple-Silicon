/* SPDX-License-Identifier: MIT */

#include "agxw_context.h"

static void agxw_context_zero(void *value, uint32_t size)
{
    unsigned char *bytes = (unsigned char *)value;
    uint32_t i;

    for (i = 0; i < size; i++) {
        bytes[i] = 0;
    }
}

static int agxw_context_id_valid(uint32_t context_id)
{
    return context_id != 0u && context_id <= AGXW_MAX_CONTEXTS;
}

static int agxw_context_description_valid(
    const struct agxw_context_description *description)
{
    if (description == NULL || description->runtime_context_cookie == 0u ||
        description->vm_id == 0u ||
        description->vm_id > AGXW_VM_MAX_USER_CONTEXTS ||
        description->node_ordinal >= AGXW_NODE_COUNT ||
        description->engine_affinity != 1u ||
        description->create_flags != AGXW_CONTEXT_VIRTUAL_ADDRESSING_FLAG ||
        description->priority > (uint32_t)AGXW_PRIORITY_REALTIME ||
        (description->private_flags &
         ~AGXW_CONTEXT_PRIVATE_FLAGS_KNOWN) != 0u) {
        return 0;
    }
    if ((description->usc_exec_base & AGXW_PAGE_MASK) != 0u ||
        !agxw_va_range_is_user(description->usc_exec_base,
                               AGXW_PAGE_SIZE)) {
        return 0;
    }
    return 1;
}

uint32_t agxw_set_root_context_kind_classify(
    const struct agxw_set_root_context_shape *shape)
{
    if (shape == NULL) {
        return AGXW_SET_ROOT_CONTEXT_NONE;
    }
    if (shape->system_context != 0u) {
        if (shape->internal_context != 0u || shape->gdi_context != 0u ||
            shape->context_id != 0u || shape->generation != 0u ||
            shape->system_context_count == 0u) {
            return AGXW_SET_ROOT_CONTEXT_NONE;
        }
        if (shape->system_device != 0u) {
            if (shape->vm_id != 0u || shape->gdi_device != 0u ||
                shape->system_registry_class !=
                    AGXW_SET_ROOT_SYSTEM_CONTEXT_GLOBAL) {
                return AGXW_SET_ROOT_CONTEXT_NONE;
            }
            return AGXW_SET_ROOT_CONTEXT_SYSTEM_ROOTLESS;
        }
        if (shape->vm_id == 0u ||
            shape->system_registry_class !=
                AGXW_SET_ROOT_SYSTEM_CONTEXT_COMPANION) {
            return AGXW_SET_ROOT_CONTEXT_NONE;
        }
        return AGXW_SET_ROOT_CONTEXT_SYSTEM_COMPANION;
    }
    if (shape->internal_context != 0u) {
        if (shape->context_id != 0u || shape->generation != 0u ||
            shape->system_device != 0u ||
            shape->internal_context_count == 0u || shape->vm_id == 0u) {
            return AGXW_SET_ROOT_CONTEXT_NONE;
        }
        if (shape->gdi_context != 0u) {
            if (shape->gdi_device == 0u ||
                shape->gdi_identity_matches == 0u) {
                return AGXW_SET_ROOT_CONTEXT_NONE;
            }
            return AGXW_SET_ROOT_CONTEXT_GDI_INTERNAL;
        }
        return AGXW_SET_ROOT_CONTEXT_INTERNAL;
    }
    if (shape->gdi_context != 0u || shape->system_device != 0u ||
        shape->context_id == 0u || shape->generation == 0u ||
        shape->vm_id == 0u) {
        return AGXW_SET_ROOT_CONTEXT_NONE;
    }
    return AGXW_SET_ROOT_CONTEXT_USER;
}

int agxw_context_backend_is_ready(const struct agxw_context_backend *backend)
{
    return backend != NULL && backend->context != NULL &&
           backend->create_queue != NULL && backend->destroy_queue != NULL;
}

void agxw_context_table_init(struct agxw_context_table *table)
{
    if (table != NULL) {
        agxw_context_zero(table, (uint32_t)sizeof(*table));
    }
}

static uint32_t agxw_context_next_generation(uint32_t previous)
{
    uint32_t generation = previous + 1u;

    if (generation == 0u) {
        generation = 1u;
    }
    return generation;
}

static int agxw_context_vm_retain(struct agxw_vm_table *vm_table,
                                  uint32_t vm_id)
{
    int result = agxw_vm_retain(vm_table, vm_id);

    if (result == AGXW_VM_OK) {
        return AGXW_CONTEXT_OK;
    }
    if (result == AGXW_VM_ERR_CAPACITY) {
        return AGXW_CONTEXT_ERR_CAPACITY;
    }
    if (result == AGXW_VM_ERR_NOT_FOUND) {
        return AGXW_CONTEXT_ERR_NOT_FOUND;
    }
    return AGXW_CONTEXT_ERR_STATE;
}

int agxw_context_create(
    struct agxw_context_table *table,
    struct agxw_vm_table *vm_table,
    const struct agxw_context_backend *backend,
    const struct agxw_context_description *description,
    uint32_t *out_context_id,
    uint32_t *out_generation,
    int32_t *out_backend_status)
{
    struct agxw_context_slot *slot = NULL;
    uint64_t backend_cookie = 0;
    uint32_t generation;
    uint32_t i;
    int32_t backend_status;
    int result;

    if (out_context_id != NULL) {
        *out_context_id = 0;
    }
    if (out_generation != NULL) {
        *out_generation = 0;
    }
    if (out_backend_status != NULL) {
        *out_backend_status = 0;
    }
    if (table == NULL || vm_table == NULL || description == NULL ||
        out_context_id == NULL || out_generation == NULL ||
        out_backend_status == NULL ||
        !agxw_context_description_valid(description)) {
        return AGXW_CONTEXT_ERR_ARGUMENT;
    }
    /* This preflight must remain before the VM retain and slot reservation.
     * An incomplete WDDM port is therefore observably inert. */
    if (!agxw_context_backend_is_ready(backend)) {
        return AGXW_CONTEXT_ERR_BACKEND_UNAVAILABLE;
    }
    if (table->live_count >= AGXW_MAX_CONTEXTS) {
        return AGXW_CONTEXT_ERR_CAPACITY;
    }
    for (i = 0; i < AGXW_MAX_CONTEXTS; i++) {
        if (table->slots[i].state == AGXW_CONTEXT_SLOT_FREE) {
            slot = &table->slots[i];
            break;
        }
    }
    if (slot == NULL) {
        return AGXW_CONTEXT_ERR_STATE;
    }

    generation = agxw_context_next_generation(table->last_generation[i]);
    slot->state = AGXW_CONTEXT_SLOT_CREATING;
    slot->context_id = i + 1u;
    slot->generation = generation;
    slot->description = *description;

    result = agxw_context_vm_retain(vm_table, description->vm_id);
    if (result != AGXW_CONTEXT_OK) {
        agxw_context_zero(slot, (uint32_t)sizeof(*slot));
        return result;
    }

    /* VidMm calls SetRootPageTable through the context created for
     * UpdateGpuVirtualAddress, so this object necessarily exists before the
     * user TTBR0 is usable. Keep generation-safe context/VM ownership but do
     * not invoke the queue backend or allocate GPU-visible queue backing. */
    if ((description->private_flags &
         AGXW_CONTEXT_PRIVATE_FLAG_VA_INTERLOCK) != 0u ||
        description->node_ordinal != AGXW_NODE_3D) {
        slot->backend_cookie = 0u;
        slot->backend_materialized = 0u;
        slot->state = AGXW_CONTEXT_SLOT_LIVE;
        table->last_generation[i] = generation;
        table->live_count++;
        *out_context_id = slot->context_id;
        *out_generation = generation;
        return AGXW_CONTEXT_OK;
    }

    backend_status = backend->create_queue(
        backend->context, slot->context_id, description, &backend_cookie);
    if (backend_status != 0) {
        *out_backend_status = backend_status;
        /* The core is the sole owner of this retain. With external locking
         * held and backend callbacks forbidden from mutating VmTable, this
         * release cannot legitimately fail. Preserve evidence if corrupted. */
        if (agxw_vm_release(vm_table, description->vm_id) != AGXW_VM_OK) {
            slot->state = AGXW_CONTEXT_SLOT_DESTROYING;
            return AGXW_CONTEXT_ERR_STATE;
        }
        agxw_context_zero(slot, (uint32_t)sizeof(*slot));
        return AGXW_CONTEXT_ERR_BACKEND;
    }

    slot->backend_cookie = backend_cookie;
    slot->backend_materialized = 1u;
    slot->state = AGXW_CONTEXT_SLOT_LIVE;
    table->last_generation[i] = generation;
    table->live_count++;
    *out_context_id = slot->context_id;
    *out_generation = generation;
    return AGXW_CONTEXT_OK;
}

int agxw_context_destroy(
    struct agxw_context_table *table,
    struct agxw_vm_table *vm_table,
    const struct agxw_context_backend *backend,
    uint32_t context_id,
    uint32_t expected_generation,
    int32_t *out_backend_status)
{
    struct agxw_context_slot *slot;
    uint32_t index;
    int32_t backend_status;
    int result;

    if (out_backend_status != NULL) {
        *out_backend_status = 0;
    }
    if (table == NULL || vm_table == NULL || out_backend_status == NULL ||
        !agxw_context_id_valid(context_id) || expected_generation == 0u) {
        return AGXW_CONTEXT_ERR_ARGUMENT;
    }
    index = context_id - 1u;
    slot = &table->slots[index];
    if (slot->state == AGXW_CONTEXT_SLOT_FREE ||
        slot->context_id != context_id) {
        return AGXW_CONTEXT_ERR_NOT_FOUND;
    }
    if (slot->generation != expected_generation) {
        return AGXW_CONTEXT_ERR_STALE;
    }
    if (slot->state != AGXW_CONTEXT_SLOT_LIVE &&
        !(slot->state == AGXW_CONTEXT_SLOT_DESTROYING &&
          slot->backend_materialized == 0u)) {
        return AGXW_CONTEXT_ERR_BUSY;
    }

    if (slot->backend_materialized != 0u) {
        if (!agxw_context_backend_is_ready(backend)) {
            return AGXW_CONTEXT_ERR_BACKEND_UNAVAILABLE;
        }
        slot->state = AGXW_CONTEXT_SLOT_DESTROYING;
        backend_status = backend->destroy_queue(
            backend->context, context_id, slot->backend_cookie,
            &slot->description);
        if (backend_status != 0) {
            *out_backend_status = backend_status;
            slot->state = AGXW_CONTEXT_SLOT_LIVE;
            return AGXW_CONTEXT_ERR_BACKEND;
        }
        /* Remember the irreversible hardware boundary before releasing the
         * parent. A defensive retry must never issue DestroyContext twice. */
        slot->backend_materialized = 0u;
    }

    result = agxw_vm_release(vm_table, slot->description.vm_id);
    if (result != AGXW_VM_OK) {
        slot->state = AGXW_CONTEXT_SLOT_DESTROYING;
        return AGXW_CONTEXT_ERR_STATE;
    }

    agxw_context_zero(slot, (uint32_t)sizeof(*slot));
    table->live_count--;
    return AGXW_CONTEXT_OK;
}

int agxw_context_lookup(
    const struct agxw_context_table *table,
    uint32_t context_id,
    uint32_t expected_generation,
    struct agxw_context_slot *out_slot)
{
    const struct agxw_context_slot *slot;

    if (table == NULL || out_slot == NULL ||
        !agxw_context_id_valid(context_id) || expected_generation == 0u) {
        return AGXW_CONTEXT_ERR_ARGUMENT;
    }
    slot = &table->slots[context_id - 1u];
    if (slot->state != AGXW_CONTEXT_SLOT_LIVE ||
        slot->context_id != context_id) {
        return AGXW_CONTEXT_ERR_NOT_FOUND;
    }
    if (slot->generation != expected_generation) {
        return AGXW_CONTEXT_ERR_STALE;
    }
    *out_slot = *slot;
    return AGXW_CONTEXT_OK;
}
