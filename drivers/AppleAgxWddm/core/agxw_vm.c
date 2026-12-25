/* SPDX-License-Identifier: MIT */

#include "agxw_vm.h"

static void agxw_vm_zero(void *value, uint32_t size)
{
    unsigned char *bytes = (unsigned char *)value;
    uint32_t i;

    for (i = 0; i < size; i++) {
        bytes[i] = 0;
    }
}

static int agxw_vm_id_valid(uint32_t vm_id)
{
    return vm_id != 0u && vm_id <= AGXW_VM_MAX_USER_CONTEXTS;
}

static int agxw_vm_description_valid(
    const struct agxw_vm_description *description,
    const struct agxw_hardware_profile *profile)
{
    if (!agxw_profile_valid(profile) || description == NULL || description->kernel_start >= description->kernel_end) {
        return 0;
    }
    if ((description->kernel_start & (AGXW_VM_PAGE_SIZE - 1u)) != 0u ||
        (description->kernel_end & (AGXW_VM_PAGE_SIZE - 1u)) != 0u) {
        return 0;
    }
    if (agxw_profile_is_unified(profile)) {
        /* The command reader excludes this exact reservation. Variable M5/G15C/J313
         * arenas need per-VM range propagation before they can be admitted. */
        return description->kernel_start == profile->private_start &&
               description->kernel_end == profile->private_end;
    }
    if (description->kernel_end - description->kernel_start <
        AGXW_VM_KERNEL_SIZE) {
        return 0;
    }
    if (description->kernel_end > AGXW_VM_ADDRESS_END) {
        return 0;
    }
    return 1;
}

static int agxw_vm_backend_valid(const struct agxw_vm_backend *backend)
{
    return backend != NULL && backend->context != NULL &&
           backend->create_context != NULL && backend->destroy_context != NULL;
}

void agxw_vm_table_init(struct agxw_vm_table *table)
{
    if (table != NULL) {
        agxw_vm_zero(table, (uint32_t)sizeof(*table));
    }
}

void agxw_vm_description_init(struct agxw_vm_description *description)
{
    (void)agxw_vm_description_init_profile(description, agxw_profile_lookup(AGXW_PROFILE_G14));
}

int agxw_vm_description_init_profile(struct agxw_vm_description *description,
                                     const struct agxw_hardware_profile *profile)
{
    if (description == NULL || !agxw_profile_valid(profile)) {
        return -1;
    }
    agxw_vm_zero(description, (uint32_t)sizeof(*description));
    description->kernel_start = profile->private_start;
    description->kernel_end = profile->private_end;
    return 0;
}

int agxw_vm_create_profile(const struct agxw_hardware_profile *profile,
                   struct agxw_vm_table *table,
                   const struct agxw_vm_backend *backend,
                   const struct agxw_vm_description *description,
                   uint32_t *out_vm_id,
                   int32_t *out_backend_status)
{
    uint32_t i;
    struct agxw_vm_slot *slot = NULL;
    int32_t backend_status;

    if (out_vm_id != NULL) {
        *out_vm_id = 0;
    }
    if (out_backend_status != NULL) {
        *out_backend_status = 0;
    }
    if (table == NULL || description == NULL || out_vm_id == NULL ||
        out_backend_status == NULL || !agxw_vm_description_valid(description, profile)) {
        return AGXW_VM_ERR_ARGUMENT;
    }
    if (!agxw_vm_backend_valid(backend)) {
        return AGXW_VM_ERR_BACKEND_UNAVAILABLE;
    }
    if (table->live_count >= AGXW_VM_MAX_USER_CONTEXTS) {
        return AGXW_VM_ERR_CAPACITY;
    }

    for (i = 0; i < AGXW_VM_MAX_USER_CONTEXTS; i++) {
        if (table->slots[i].state == AGXW_VM_SLOT_FREE) {
            slot = &table->slots[i];
            break;
        }
    }
    if (slot == NULL) {
        return AGXW_VM_ERR_STATE;
    }

    slot->state = AGXW_VM_SLOT_CREATING;
    slot->vm_id = i + 1u;
    slot->description = *description;
    slot->live_references = 0;

    backend_status =
        backend->create_context(backend->context, slot->vm_id, description);
    if (backend_status != 0) {
        *out_backend_status = backend_status;
        agxw_vm_zero(slot, (uint32_t)sizeof(*slot));
        return AGXW_VM_ERR_BACKEND;
    }

    slot->state = AGXW_VM_SLOT_LIVE;
    table->live_count++;
    *out_vm_id = slot->vm_id;
    return AGXW_VM_OK;
}

int agxw_vm_destroy(struct agxw_vm_table *table,
                    const struct agxw_vm_backend *backend,
                    uint32_t vm_id,
                    int32_t *out_backend_status)
{
    struct agxw_vm_slot *slot;
    int32_t backend_status;

    if (out_backend_status != NULL) {
        *out_backend_status = 0;
    }
    if (table == NULL || out_backend_status == NULL || !agxw_vm_id_valid(vm_id)) {
        return AGXW_VM_ERR_ARGUMENT;
    }
    if (!agxw_vm_backend_valid(backend)) {
        return AGXW_VM_ERR_BACKEND_UNAVAILABLE;
    }

    slot = &table->slots[vm_id - 1u];
    if (slot->state == AGXW_VM_SLOT_FREE) {
        return AGXW_VM_ERR_NOT_FOUND;
    }
    if (slot->state != AGXW_VM_SLOT_LIVE || slot->vm_id != vm_id) {
        return AGXW_VM_ERR_STATE;
    }
    if (slot->live_references != 0u) {
        return AGXW_VM_ERR_BUSY;
    }

    slot->state = AGXW_VM_SLOT_DESTROYING;
    backend_status = backend->destroy_context(
        backend->context, vm_id, &slot->description);
    if (backend_status != 0) {
        *out_backend_status = backend_status;
        slot->state = AGXW_VM_SLOT_LIVE;
        return AGXW_VM_ERR_BACKEND;
    }

    agxw_vm_zero(slot, (uint32_t)sizeof(*slot));
    table->live_count--;
    return AGXW_VM_OK;
}

int agxw_vm_lookup(const struct agxw_vm_table *table,
                   uint32_t vm_id,
                   struct agxw_vm_slot *out_slot)
{
    const struct agxw_vm_slot *slot;

    if (table == NULL || out_slot == NULL || !agxw_vm_id_valid(vm_id)) {
        return AGXW_VM_ERR_ARGUMENT;
    }
    slot = &table->slots[vm_id - 1u];
    if (slot->state != AGXW_VM_SLOT_LIVE || slot->vm_id != vm_id) {
        return AGXW_VM_ERR_NOT_FOUND;
    }
    *out_slot = *slot;
    return AGXW_VM_OK;
}

int agxw_vm_retain(struct agxw_vm_table *table, uint32_t vm_id)
{
    struct agxw_vm_slot *slot;

    if (table == NULL || !agxw_vm_id_valid(vm_id)) {
        return AGXW_VM_ERR_ARGUMENT;
    }
    slot = &table->slots[vm_id - 1u];
    if (slot->state != AGXW_VM_SLOT_LIVE || slot->vm_id != vm_id) {
        return AGXW_VM_ERR_NOT_FOUND;
    }
    if (slot->live_references == UINT32_MAX) {
        return AGXW_VM_ERR_CAPACITY;
    }
    slot->live_references++;
    return AGXW_VM_OK;
}

int agxw_vm_release(struct agxw_vm_table *table, uint32_t vm_id)
{
    struct agxw_vm_slot *slot;

    if (table == NULL || !agxw_vm_id_valid(vm_id)) {
        return AGXW_VM_ERR_ARGUMENT;
    }
    slot = &table->slots[vm_id - 1u];
    if (slot->state != AGXW_VM_SLOT_LIVE || slot->vm_id != vm_id) {
        return AGXW_VM_ERR_NOT_FOUND;
    }
    if (slot->live_references == 0u) {
        return AGXW_VM_ERR_STATE;
    }
    slot->live_references--;
    return AGXW_VM_OK;
}

int agxw_vm_create(struct agxw_vm_table *table,
                   const struct agxw_vm_backend *backend,
                   const struct agxw_vm_description *description,
                   uint32_t *out_vm_id, int32_t *out_backend_status)
{
    return agxw_vm_create_profile(agxw_profile_lookup(AGXW_PROFILE_G14), table,
        backend, description, out_vm_id, out_backend_status);
}

uint32_t agxw_vm_g17_pick_context(uint64_t busy)
{
    uint32_t ctx;

    for (ctx = AGXW_VM_G17_FIRST_CONTEXT; ctx <= AGXW_VM_G17_LAST_CONTEXT; ctx++) {
        if ((busy & (UINT64_C(1) << ctx)) == 0u)
            return ctx;
    }
    return 0u;
}

static struct agxw_vm_g17_fence *agxw_vm_g17_fence_at(struct agxw_vm_g17_fence_ring *ring,
                                                      uint32_t i)
{
    return &ring->entries[(ring->head + i) % AGXW_VM_G17_FENCES];
}

int agxw_vm_g17_fence_newer(uint32_t candidate, uint32_t reference)
{
    /* The scheduler never has half the sequence outstanding. */
    return (int32_t)(candidate - reference) > 0;
}

int agxw_vm_g17_fence_admissible(const struct agxw_vm_g17_fence_ring *ring, uint32_t fence)
{
    if (ring == NULL)
        return -1;
    return ring->pushed == 0u || agxw_vm_g17_fence_newer(fence, ring->newest) ? 0 : -1;
}

int agxw_vm_g17_fence_push(struct agxw_vm_g17_fence_ring *ring, uint32_t fence, uint32_t slot,
                           uint8_t state)
{
    struct agxw_vm_g17_fence *f;

    if (ring == NULL || ring->count >= AGXW_VM_G17_FENCES || slot > 0xffu ||
        (state != AGXW_VM_G17_FENCE_QUEUED && state != AGXW_VM_G17_FENCE_PUBLISHED))
        return -1;
    if (agxw_vm_g17_fence_admissible(ring, fence) != 0)
        return -2;
    f = agxw_vm_g17_fence_at(ring, ring->count);
    agxw_vm_zero(f, (uint32_t)sizeof(*f));
    f->fence = fence;
    f->slot = (uint8_t)slot;
    f->state = state;
    ring->count++;
    ring->newest = fence;
    ring->pushed = 1u;
    return 0;
}

uint32_t agxw_vm_g17_fence_report(const struct agxw_vm_g17_fence_ring *ring,
                                  uint32_t last_completed, struct agxw_vm_g17_fence *head)
{
    const struct agxw_vm_g17_fence *f;

    if (head != NULL)
        agxw_vm_zero(head, (uint32_t)sizeof(*head));
    if (ring == NULL || ring->count == 0u)
        return AGXW_VM_G17_REPORT_WAIT;
    f = &ring->entries[ring->head];
    if (head != NULL)
        *head = *f;
    if (f->state == AGXW_VM_G17_FENCE_DROPPED)
        return AGXW_VM_G17_REPORT_DROP;
    if (f->state != AGXW_VM_G17_FENCE_RETIRED && f->state != AGXW_VM_G17_FENCE_FAULTED)
        return AGXW_VM_G17_REPORT_WAIT;
    return agxw_vm_g17_fence_newer(f->fence, last_completed) ? AGXW_VM_G17_REPORT_SEND
                                                             : AGXW_VM_G17_REPORT_STALE;
}

uint64_t agxw_vm_g17_fence_snapshot(const struct agxw_vm_g17_fence_ring *ring)
{
    if (ring == NULL || ring->count == 0u)
        return 0;
    return ((uint64_t)ring->count << 32) | ring->entries[ring->head].fence;
}

int agxw_vm_g17_fence_holds(uint64_t snapshot, uint32_t fence)
{
    return (snapshot >> 32) != 0u && agxw_vm_g17_fence_newer(fence, (uint32_t)snapshot);
}

struct agxw_vm_g17_fence *agxw_vm_g17_fence_find(struct agxw_vm_g17_fence_ring *ring,
                                                 uint32_t fence, uint32_t slot)
{
    uint32_t i;

    if (ring == NULL)
        return NULL;
    for (i = 0; i < ring->count; i++) {
        struct agxw_vm_g17_fence *f = agxw_vm_g17_fence_at(ring, i);
        if (f->fence == fence && f->slot == slot &&
            (f->state == AGXW_VM_G17_FENCE_QUEUED || f->state == AGXW_VM_G17_FENCE_PUBLISHED))
            return f;
    }
    return NULL;
}

uint32_t agxw_vm_g17_fence_relocate(struct agxw_vm_g17_fence_ring *ring, uint32_t from,
                                    uint32_t to)
{
    uint32_t i, moved = 0;

    if (ring == NULL || to > 0xffu)
        return 0;
    for (i = 0; i < ring->count; i++) {
        struct agxw_vm_g17_fence *f = agxw_vm_g17_fence_at(ring, i);
        if (f->slot == from && f->state != AGXW_VM_G17_FENCE_DROPPED) {
            f->slot = (uint8_t)to;
            moved++;
        }
    }
    return moved;
}

uint32_t agxw_vm_g17_fence_drop(struct agxw_vm_g17_fence_ring *ring, uint32_t slot)
{
    uint32_t i, dropped = 0;

    if (ring == NULL)
        return 0;
    for (i = 0; i < ring->count; i++) {
        struct agxw_vm_g17_fence *f = agxw_vm_g17_fence_at(ring, i);
        if ((slot == AGXW_VM_G17_ALL_SLOTS || f->slot == slot) &&
            (f->state == AGXW_VM_G17_FENCE_QUEUED || f->state == AGXW_VM_G17_FENCE_PUBLISHED)) {
            f->state = AGXW_VM_G17_FENCE_DROPPED;
            dropped++;
        }
    }
    return dropped;
}

uint32_t agxw_vm_g17_fence_live(const struct agxw_vm_g17_fence_ring *ring, uint32_t slot)
{
    uint32_t i, live = 0;

    if (ring == NULL)
        return 0;
    for (i = 0; i < ring->count; i++) {
        const struct agxw_vm_g17_fence *f =
            &ring->entries[(ring->head + i) % AGXW_VM_G17_FENCES];
        if (f->slot == slot &&
            (f->state == AGXW_VM_G17_FENCE_QUEUED || f->state == AGXW_VM_G17_FENCE_PUBLISHED))
            live++;
    }
    return live;
}

int agxw_vm_g17_fence_pop(struct agxw_vm_g17_fence_ring *ring, uint32_t fence)
{
    struct agxw_vm_g17_fence *f;

    if (ring == NULL || ring->count == 0u)
        return -1;
    f = &ring->entries[ring->head];
    if (f->state != AGXW_VM_G17_FENCE_DROPPED &&
        !(f->fence == fence &&
          (f->state == AGXW_VM_G17_FENCE_RETIRED || f->state == AGXW_VM_G17_FENCE_FAULTED)))
        return -1;
    agxw_vm_zero(f, (uint32_t)sizeof(*f));
    ring->head = (ring->head + 1u) % AGXW_VM_G17_FENCES;
    ring->count--;
    return 0;
}

uint32_t agxw_vm_g17_destroy_action(int published, int job_owned, int idle)
{
    uint32_t action = 0;

    if (!idle)
        action |= AGXW_VM_G17_DESTROY_LOSE | AGXW_VM_G17_DESTROY_RETAIN;
    if (job_owned)
        action |= AGXW_VM_G17_DESTROY_RETAIN;
    if (published)
        action |= (job_owned || !idle) ? AGXW_VM_G17_DESTROY_REDIRECT
                                       : AGXW_VM_G17_DESTROY_CLEAR;
    return action;
}
