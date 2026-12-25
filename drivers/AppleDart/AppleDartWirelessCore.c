/* SPDX-License-Identifier: MIT */
#include "AppleDartWirelessCore.h"

#define NTASI_DART_WIRELESS_MAGIC 0x57445254u
#define NTASI_DART_WIRELESS_CLIENT_BITS 2u
#define NTASI_DART_WIRELESS_CLIENT_MASK 0x3ull
#define NTASI_DART_WIRELESS_HANDLE_BITS 12u
#define NTASI_DART_WIRELESS_HANDLE_MASK 0xfffull

#define NTASI_DART_WIRELESS_OWNER_WIFI 0u
#define NTASI_DART_WIRELESS_OWNER_BLUETOOTH 1u
#define NTASI_DART_WIRELESS_OWNER_COUNT 2u
#define NTASI_DART_WIRELESS_OWNER_NONE 0xffffffffu
#define NTASI_DART_WIRELESS_STATE_FREE 0u

_Static_assert(NTASI_DART_WIRELESS_WIFI_BASE ==
                   NTASI_DART_WIRELESS_IOVA_BASE,
               "Wi-Fi partition must start at the shared aperture base");
_Static_assert(NTASI_DART_WIRELESS_BLUETOOTH_BASE ==
                   NTASI_DART_WIRELESS_WIFI_BASE +
                       NTASI_DART_WIRELESS_WIFI_LENGTH,
               "wireless accounting partitions must be contiguous");
_Static_assert(NTASI_DART_WIRELESS_BLUETOOTH_BASE +
                       NTASI_DART_WIRELESS_BLUETOOTH_LENGTH ==
                   NTASI_DART_WIRELESS_IOVA_BASE +
                       NTASI_DART_L2_WINDOW_SIZE,
               "wireless partitions must cover one L2 aperture");
_Static_assert(NTASI_DART_WIRELESS_BLUETOOTH_BASE +
                       NTASI_DART_WIRELESS_BLUETOOTH_LENGTH <
                   NTASI_DART_WIRELESS_IOVA_LIMIT,
               "wireless aperture must remain below the low IOVA limit");
_Static_assert(NTASI_DART_WIRELESS_WIFI_LENGTH >=
                       2u * NTASI_DART_WIRELESS_GUARD_LENGTH &&
                   NTASI_DART_WIRELESS_BLUETOOTH_LENGTH >=
                       2u * NTASI_DART_WIRELESS_GUARD_LENGTH,
               "each client partition must contain both guard pages");

struct ntasi_dart_wireless_partition {
    uint32_t rid;
    uint32_t sid;
    uint64_t base;
    uint64_t length;
    size_t usable_first_page;
    size_t usable_end_page;
};

static const struct ntasi_dart_wireless_partition partitions[2] = {
    {
        NTASI_DART_WIRELESS_WIFI_RID,
        NTASI_DART_WIRELESS_SID,
        NTASI_DART_WIRELESS_WIFI_BASE,
        NTASI_DART_WIRELESS_WIFI_LENGTH,
        1u,
        1535u,
    },
    {
        NTASI_DART_WIRELESS_BLUETOOTH_RID,
        NTASI_DART_WIRELESS_SID,
        NTASI_DART_WIRELESS_BLUETOOTH_BASE,
        NTASI_DART_WIRELESS_BLUETOOTH_LENGTH,
        1537u,
        2047u,
    },
};

static int core_valid(const struct ntasi_dart_wireless_core *core)
{
    return core != NULL && core->magic == NTASI_DART_WIRELESS_MAGIC &&
           core->allocations != NULL && core->page_bitmap != NULL &&
           core->allocation_capacity != 0u &&
           core->allocation_capacity <= NTASI_DART_WIRELESS_MAX_RECORDS;
}

static int bitmap_get(const uint8_t *bitmap, size_t page)
{
    return (int)(((unsigned)bitmap[page / 8u] >> (page % 8u)) & 1u);
}

static void bitmap_set(uint8_t *bitmap, size_t page, int value)
{
    uint8_t mask = (uint8_t)(1u << (page % 8u));

    if (value != 0)
        bitmap[page / 8u] |= mask;
    else
        bitmap[page / 8u] &= (uint8_t)~mask;
}

static uint64_t next_generation(uint64_t generation, uint64_t maximum)
{
    if (generation == 0u || generation >= maximum)
        return 1u;
    return generation + 1u;
}

static int partition_for_identity(uint32_t rid, uint32_t sid, size_t *owner)
{
    size_t index;

    if (owner == NULL)
        return NTASI_DART_WIRELESS_ERR_ARGUMENT;
    for (index = 0u; index < NTASI_DART_WIRELESS_OWNER_COUNT; index++) {
        if (partitions[index].rid == rid && partitions[index].sid == sid) {
            *owner = index;
            return NTASI_DART_WIRELESS_OK;
        }
    }
    return NTASI_DART_WIRELESS_ERR_UNSUPPORTED;
}

static struct ntasi_dart_wireless_client_token make_token(
    const struct ntasi_dart_wireless_core *core, size_t owner)
{
    struct ntasi_dart_wireless_client_token token;

    token.opaque =
        (core->clients[owner].generation << NTASI_DART_WIRELESS_CLIENT_BITS) |
        ((uint64_t)owner + 1u);
    return token;
}

static int validate_token(const struct ntasi_dart_wireless_core *core,
                          struct ntasi_dart_wireless_client_token token,
                          size_t *owner)
{
    uint64_t owner_value;
    uint64_t generation;
    size_t owner_index;

    if (!core_valid(core) || owner == NULL)
        return NTASI_DART_WIRELESS_ERR_ARGUMENT;
    owner_value = token.opaque & NTASI_DART_WIRELESS_CLIENT_MASK;
    generation = token.opaque >> NTASI_DART_WIRELESS_CLIENT_BITS;
    if (owner_value == 0u ||
        owner_value > (uint64_t)NTASI_DART_WIRELESS_OWNER_COUNT ||
        generation == 0u)
        return NTASI_DART_WIRELESS_ERR_STALE_TOKEN;
    owner_index = (size_t)(owner_value - 1u);
    if (core->clients[owner_index].acquired == 0 ||
        core->clients[owner_index].generation != generation)
        return NTASI_DART_WIRELESS_ERR_STALE_TOKEN;
    *owner = owner_index;
    return NTASI_DART_WIRELESS_OK;
}

static struct ntasi_dart_wireless_allocation_handle make_handle(
    const struct ntasi_dart_wireless_core *core, size_t slot)
{
    struct ntasi_dart_wireless_allocation_handle handle;

    handle.opaque =
        (core->allocations[slot].generation <<
         NTASI_DART_WIRELESS_HANDLE_BITS) |
        ((uint64_t)slot + 1u);
    return handle;
}

static int resolve_allocation(
    const struct ntasi_dart_wireless_core *core,
    struct ntasi_dart_wireless_client_token token,
    struct ntasi_dart_wireless_allocation_handle handle,
    size_t *owner, size_t *slot)
{
    uint64_t slot_value;
    uint64_t generation;
    size_t owner_index;
    size_t slot_index;
    int status;

    if (slot == NULL)
        return NTASI_DART_WIRELESS_ERR_ARGUMENT;
    status = validate_token(core, token, &owner_index);
    if (status != NTASI_DART_WIRELESS_OK)
        return status;
    slot_value = handle.opaque & NTASI_DART_WIRELESS_HANDLE_MASK;
    generation = handle.opaque >> NTASI_DART_WIRELESS_HANDLE_BITS;
    if (slot_value == 0u ||
        slot_value > (uint64_t)core->allocation_capacity ||
        generation == 0u)
        return NTASI_DART_WIRELESS_ERR_STALE_HANDLE;
    slot_index = (size_t)(slot_value - 1u);
    if (core->allocations[slot_index].state ==
            NTASI_DART_WIRELESS_STATE_FREE ||
        core->allocations[slot_index].generation != generation)
        return NTASI_DART_WIRELESS_ERR_STALE_HANDLE;
    if (core->allocations[slot_index].owner != (uint32_t)owner_index)
        return NTASI_DART_WIRELESS_ERR_OWNER;
    if (owner != NULL)
        *owner = owner_index;
    *slot = slot_index;
    return NTASI_DART_WIRELESS_OK;
}

static void mark_iova(struct ntasi_dart_wireless_core *core, uint64_t iova,
                      uint64_t length, int value)
{
    size_t first = (size_t)((iova - NTASI_DART_WIRELESS_IOVA_BASE) /
                            NTASI_DART_PAGE_SIZE);
    size_t pages = (size_t)(length / NTASI_DART_PAGE_SIZE);
    size_t index;

    for (index = 0u; index < pages; index++)
        bitmap_set(core->page_bitmap, first + index, value);
}

static void release_allocation(struct ntasi_dart_wireless_core *core,
                               size_t slot)
{
    struct ntasi_dart_wireless_allocation_storage *allocation =
        &core->allocations[slot];

    mark_iova(core, allocation->iova, allocation->length, 0);
    allocation->iova = 0u;
    allocation->length = 0u;
    allocation->owner = NTASI_DART_WIRELESS_OWNER_NONE;
    allocation->state = NTASI_DART_WIRELESS_STATE_FREE;
    allocation->generation = next_generation(
        allocation->generation,
        UINT64_MAX >> NTASI_DART_WIRELESS_HANDLE_BITS);
}

int ntasi_dart_wireless_init(
    struct ntasi_dart_wireless_core *core,
    struct ntasi_dart_wireless_allocation_storage *allocations,
    size_t allocation_capacity,
    uint8_t *page_bitmap)
{
    size_t index;

    if (core == NULL || allocations == NULL || page_bitmap == NULL ||
        allocation_capacity == 0u ||
        allocation_capacity > NTASI_DART_WIRELESS_MAX_RECORDS)
        return NTASI_DART_WIRELESS_ERR_ARGUMENT;

    for (index = 0u; index < NTASI_DART_WIRELESS_PAGE_BITMAP_BYTES; index++)
        page_bitmap[index] = 0u;
    bitmap_set(page_bitmap, 0u, 1);
    bitmap_set(page_bitmap, 1535u, 1);
    bitmap_set(page_bitmap, 1536u, 1);
    bitmap_set(page_bitmap, 2047u, 1);

    for (index = 0u; index < allocation_capacity; index++) {
        allocations[index].iova = 0u;
        allocations[index].length = 0u;
        allocations[index].generation = 1u;
        allocations[index].owner = NTASI_DART_WIRELESS_OWNER_NONE;
        allocations[index].state = NTASI_DART_WIRELESS_STATE_FREE;
    }
    core->allocations = allocations;
    core->page_bitmap = page_bitmap;
    core->allocation_capacity = allocation_capacity;
    for (index = 0u; index < NTASI_DART_WIRELESS_OWNER_COUNT; index++) {
        core->clients[index].generation = 1u;
        core->clients[index].acquired = 0;
    }
    core->magic = NTASI_DART_WIRELESS_MAGIC;
    return NTASI_DART_WIRELESS_OK;
}

int ntasi_dart_wireless_acquire_client(
    struct ntasi_dart_wireless_core *core, uint32_t rid, uint32_t sid,
    struct ntasi_dart_wireless_client_token *token)
{
    size_t owner;
    int status;

    if (!core_valid(core) || token == NULL)
        return NTASI_DART_WIRELESS_ERR_ARGUMENT;
    status = partition_for_identity(rid, sid, &owner);
    if (status != NTASI_DART_WIRELESS_OK)
        return status;
    if (core->clients[owner].acquired != 0)
        return NTASI_DART_WIRELESS_ERR_DUPLICATE;
    core->clients[owner].acquired = 1;
    *token = make_token(core, owner);
    return NTASI_DART_WIRELESS_OK;
}

int ntasi_dart_wireless_release_client(
    struct ntasi_dart_wireless_core *core,
    struct ntasi_dart_wireless_client_token token)
{
    size_t owner;
    size_t index;
    int status = validate_token(core, token, &owner);

    if (status != NTASI_DART_WIRELESS_OK)
        return status;
    for (index = 0u; index < core->allocation_capacity; index++) {
        if (core->allocations[index].state !=
                NTASI_DART_WIRELESS_STATE_FREE &&
            core->allocations[index].owner == (uint32_t)owner)
            return NTASI_DART_WIRELESS_ERR_BUSY;
    }
    core->clients[owner].acquired = 0;
    core->clients[owner].generation = next_generation(
        core->clients[owner].generation,
        UINT64_MAX >> NTASI_DART_WIRELESS_CLIENT_BITS);
    return NTASI_DART_WIRELESS_OK;
}

int ntasi_dart_wireless_reserve(
    struct ntasi_dart_wireless_core *core,
    struct ntasi_dart_wireless_client_token token, uint64_t length,
    struct ntasi_dart_wireless_reservation *reservation)
{
    const struct ntasi_dart_wireless_partition *partition;
    size_t owner;
    size_t slot;
    size_t page;
    size_t pages;
    size_t run = 0u;
    size_t first = 0u;
    int status;

    if (reservation == NULL || length == 0u)
        return NTASI_DART_WIRELESS_ERR_ARGUMENT;
    status = validate_token(core, token, &owner);
    if (status != NTASI_DART_WIRELESS_OK)
        return status;
    if ((length & (NTASI_DART_PAGE_SIZE - 1u)) != 0u)
        return NTASI_DART_WIRELESS_ERR_ALIGN;
    partition = &partitions[owner];
    pages = (size_t)(length / NTASI_DART_PAGE_SIZE);
    if (pages > partition->usable_end_page - partition->usable_first_page)
        return NTASI_DART_WIRELESS_ERR_QUOTA;

    for (slot = 0u; slot < core->allocation_capacity; slot++) {
        if (core->allocations[slot].state ==
            NTASI_DART_WIRELESS_STATE_FREE)
            break;
    }
    if (slot == core->allocation_capacity)
        return NTASI_DART_WIRELESS_ERR_CAPACITY;

    for (page = partition->usable_first_page;
         page < partition->usable_end_page; page++) {
        if (!bitmap_get(core->page_bitmap, page)) {
            if (run == 0u)
                first = page;
            run++;
            if (run == pages)
                break;
        } else {
            run = 0u;
        }
    }
    if (run != pages)
        return NTASI_DART_WIRELESS_ERR_QUOTA;

    core->allocations[slot].iova =
        NTASI_DART_WIRELESS_IOVA_BASE +
        (uint64_t)first * NTASI_DART_PAGE_SIZE;
    core->allocations[slot].length = length;
    core->allocations[slot].owner = (uint32_t)owner;
    core->allocations[slot].state =
        NTASI_DART_WIRELESS_ALLOCATION_RESERVED;
    mark_iova(core, core->allocations[slot].iova, length, 1);

    reservation->handle = make_handle(core, slot);
    reservation->iova = core->allocations[slot].iova;
    reservation->length = length;
    return NTASI_DART_WIRELESS_OK;
}

int ntasi_dart_wireless_publish_mapping(
    struct ntasi_dart_wireless_core *core,
    struct ntasi_dart_wireless_client_token token,
    struct ntasi_dart_wireless_allocation_handle handle,
    int publication_completed)
{
    size_t slot;
    int status;

    if (publication_completed != 0 && publication_completed != 1)
        return NTASI_DART_WIRELESS_ERR_ARGUMENT;
    status = resolve_allocation(core, token, handle, NULL, &slot);
    if (status != NTASI_DART_WIRELESS_OK)
        return status;
    if (core->allocations[slot].state !=
        NTASI_DART_WIRELESS_ALLOCATION_RESERVED)
        return NTASI_DART_WIRELESS_ERR_STATE;
    if (publication_completed == 0)
        return NTASI_DART_WIRELESS_ERR_TRANSITION;
    core->allocations[slot].state =
        NTASI_DART_WIRELESS_ALLOCATION_PUBLISHED;
    return NTASI_DART_WIRELESS_OK;
}

int ntasi_dart_wireless_begin_unmap(
    struct ntasi_dart_wireless_core *core,
    struct ntasi_dart_wireless_client_token token,
    struct ntasi_dart_wireless_allocation_handle handle,
    int unmap_completed)
{
    size_t slot;
    int status;

    if (unmap_completed != 0 && unmap_completed != 1)
        return NTASI_DART_WIRELESS_ERR_ARGUMENT;
    status = resolve_allocation(core, token, handle, NULL, &slot);
    if (status != NTASI_DART_WIRELESS_OK)
        return status;
    if (core->allocations[slot].state !=
        NTASI_DART_WIRELESS_ALLOCATION_PUBLISHED)
        return NTASI_DART_WIRELESS_ERR_STATE;
    if (unmap_completed == 0)
        return NTASI_DART_WIRELESS_ERR_TRANSITION;
    core->allocations[slot].state =
        NTASI_DART_WIRELESS_ALLOCATION_AWAIT_INVALIDATION;
    return NTASI_DART_WIRELESS_OK;
}

int ntasi_dart_wireless_complete_invalidation(
    struct ntasi_dart_wireless_core *core,
    struct ntasi_dart_wireless_client_token token,
    struct ntasi_dart_wireless_allocation_handle handle,
    int invalidation_completed)
{
    size_t slot;
    int status;

    if (invalidation_completed != 0 && invalidation_completed != 1)
        return NTASI_DART_WIRELESS_ERR_ARGUMENT;
    status = resolve_allocation(core, token, handle, NULL, &slot);
    if (status != NTASI_DART_WIRELESS_OK)
        return status;
    if (core->allocations[slot].state !=
        NTASI_DART_WIRELESS_ALLOCATION_AWAIT_INVALIDATION)
        return NTASI_DART_WIRELESS_ERR_STATE;
    if (invalidation_completed == 0)
        return NTASI_DART_WIRELESS_ERR_TRANSITION;
    release_allocation(core, slot);
    return NTASI_DART_WIRELESS_OK;
}

int ntasi_dart_wireless_rollback_before_publish(
    struct ntasi_dart_wireless_core *core,
    struct ntasi_dart_wireless_client_token token,
    struct ntasi_dart_wireless_allocation_handle handle)
{
    size_t slot;
    int status = resolve_allocation(core, token, handle, NULL, &slot);

    if (status != NTASI_DART_WIRELESS_OK)
        return status;
    if (core->allocations[slot].state !=
        NTASI_DART_WIRELESS_ALLOCATION_RESERVED)
        return NTASI_DART_WIRELESS_ERR_STATE;
    release_allocation(core, slot);
    return NTASI_DART_WIRELESS_OK;
}

int ntasi_dart_wireless_query_allocation(
    const struct ntasi_dart_wireless_core *core,
    struct ntasi_dart_wireless_client_token token,
    struct ntasi_dart_wireless_allocation_handle handle,
    struct ntasi_dart_wireless_allocation_info *info)
{
    size_t owner;
    size_t slot;
    int status;

    if (info == NULL)
        return NTASI_DART_WIRELESS_ERR_ARGUMENT;
    status = resolve_allocation(core, token, handle, &owner, &slot);
    if (status != NTASI_DART_WIRELESS_OK)
        return status;
    info->rid = partitions[owner].rid;
    info->sid = partitions[owner].sid;
    info->iova = core->allocations[slot].iova;
    info->length = core->allocations[slot].length;
    info->state = (enum ntasi_dart_wireless_allocation_state)
        core->allocations[slot].state;
    return NTASI_DART_WIRELESS_OK;
}

int ntasi_dart_wireless_get_client_stats(
    const struct ntasi_dart_wireless_core *core,
    struct ntasi_dart_wireless_client_token token,
    struct ntasi_dart_wireless_client_stats *stats)
{
    const struct ntasi_dart_wireless_partition *partition;
    uint64_t allocated_bytes = 0u;
    size_t owner;
    size_t index;
    int status;

    if (stats == NULL)
        return NTASI_DART_WIRELESS_ERR_ARGUMENT;
    status = validate_token(core, token, &owner);
    if (status != NTASI_DART_WIRELESS_OK)
        return status;
    partition = &partitions[owner];
    stats->rid = partition->rid;
    stats->sid = partition->sid;
    stats->partition_base = partition->base;
    stats->partition_length = partition->length;
    stats->usable_base = partition->base + NTASI_DART_WIRELESS_GUARD_LENGTH;
    stats->usable_length = partition->length -
                           2u * NTASI_DART_WIRELESS_GUARD_LENGTH;
    stats->guard_bytes = 2u * NTASI_DART_WIRELESS_GUARD_LENGTH;
    stats->reserved_bytes = 0u;
    stats->published_bytes = 0u;
    stats->awaiting_invalidation_bytes = 0u;
    stats->live_allocations = 0u;
    for (index = 0u; index < core->allocation_capacity; index++) {
        const struct ntasi_dart_wireless_allocation_storage *allocation =
            &core->allocations[index];

        if (allocation->state == NTASI_DART_WIRELESS_STATE_FREE ||
            allocation->owner != (uint32_t)owner)
            continue;
        stats->live_allocations++;
        allocated_bytes += allocation->length;
        if (allocation->state == NTASI_DART_WIRELESS_ALLOCATION_RESERVED)
            stats->reserved_bytes += allocation->length;
        else if (allocation->state ==
                 NTASI_DART_WIRELESS_ALLOCATION_PUBLISHED)
            stats->published_bytes += allocation->length;
        else if (allocation->state ==
                 NTASI_DART_WIRELESS_ALLOCATION_AWAIT_INVALIDATION)
            stats->awaiting_invalidation_bytes += allocation->length;
    }
    stats->free_bytes = stats->usable_length - allocated_bytes;
    return NTASI_DART_WIRELESS_OK;
}
