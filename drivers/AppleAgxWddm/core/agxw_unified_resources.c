/* SPDX-License-Identifier: MIT */
#include "agxw_unified_resources.h"
#include "agxw_agx3_boot.h"
#include <string.h>

static uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static int walk_refuse(struct agxw_unified_walk_report *r, uint32_t code, uint32_t index, uint32_t type)
{
    r->code = code;
    r->first_bad_index = index;
    r->first_bad_type = type;
    return -(int)code;
}

int agxw_unified_resource_walk_ex(const uint8_t *list, size_t bytes,
    struct agxw_unified_resource memory[AGXW_UNIFIED_POOL_RESOURCES], size_t *count,
    size_t *interrupt_count, struct agxw_unified_walk_report *report)
{
    struct agxw_unified_walk_report local, *r = report != NULL ? report : &local;
    uint32_t entries;
    size_t found = 0;
    size_t irqs = 0;

    memset(r, 0, sizeof(*r));
    r->first_bad_index = UINT32_MAX;
    if (count != NULL) *count = 0;
    if (interrupt_count != NULL) *interrupt_count = 0;
    if (list == NULL || memory == NULL || count == NULL ||
        bytes < AGXW_UNIFIED_CM_LIST_HEADER_BYTES)
        return walk_refuse(r, AGXW_UNIFIED_WALK_ARGUMENT, UINT32_MAX, 0);
    r->full_lists = rd32(list);
    if (r->full_lists != 1u)
        return walk_refuse(r, AGXW_UNIFIED_WALK_LISTS, UINT32_MAX, 0); /* one full list */
    entries = rd32(list + 16);
    r->partials = entries;
    if (entries > AGXW_UNIFIED_CM_MAX_PARTIALS)
        return walk_refuse(r, AGXW_UNIFIED_WALK_CAP, UINT32_MAX, 0);
    if (entries > (bytes - AGXW_UNIFIED_CM_LIST_HEADER_BYTES) / AGXW_UNIFIED_CM_DESCRIPTOR_BYTES)
        return walk_refuse(r, AGXW_UNIFIED_WALK_TRUNCATED, UINT32_MAX, 0);
    memset(memory, 0, AGXW_UNIFIED_POOL_RESOURCES * sizeof(*memory));
    for (uint32_t i = 0; i < entries; i++) {
        const uint8_t *d = list + AGXW_UNIFIED_CM_LIST_HEADER_BYTES + (size_t)i * AGXW_UNIFIED_CM_DESCRIPTOR_BYTES;
        uint64_t start = (uint64_t)rd32(d + 4) | (uint64_t)rd32(d + 8) << 32;

        if (d[0] == AGXW_UNIFIED_CM_TYPE_DEVICE_PRIVATE) {
            r->private_entries++;
            continue;
        }
        if (d[0] == AGXW_UNIFIED_CM_TYPE_INTERRUPT) {
            if (irqs >= AGXW_UNIFIED_MAX_INTERRUPTS) {
                r->other++;
                return walk_refuse(r, AGXW_UNIFIED_WALK_OTHER_TYPE, i, d[0]);
            }
            irqs++;
            continue;
        }
        if (d[0] != AGXW_UNIFIED_CM_TYPE_MEMORY) {
            r->other++;
            return walk_refuse(r, AGXW_UNIFIED_WALK_OTHER_TYPE, i, d[0]);
        }
        r->memory++;
        if (found >= AGXW_UNIFIED_POOL_RESOURCES)
            return walk_refuse(r, AGXW_UNIFIED_WALK_TOO_MANY, i, d[0]);
        if (start == 0 || start > (uint64_t)INT64_MAX)
            return walk_refuse(r, AGXW_UNIFIED_WALK_BAD_START, i, d[0]);
        memory[found].start = start;
        memory[found].length = rd32(d + 12);
        memory[found].flags = (uint32_t)d[2] | (uint32_t)d[3] << 8;
        found++;
    }
    if (found != AGXW_UNIFIED_RESOURCES && found != AGXW_UNIFIED_POOL_RESOURCES)
        return walk_refuse(r, AGXW_UNIFIED_WALK_TOO_FEW, UINT32_MAX, 0);
    *count = found;
    if (interrupt_count != NULL) *interrupt_count = irqs;
    return 0;
}

int agxw_unified_resource_walk(const uint8_t *list, size_t bytes,
    struct agxw_unified_resource memory[AGXW_UNIFIED_POOL_RESOURCES], size_t *count,
    struct agxw_unified_walk_report *report)
{
    return agxw_unified_resource_walk_ex(list, bytes, memory, count, NULL, report);
}

int agxw_unified_resources_with_pool(
    const struct agxw_unified_resource *memory, size_t count,
    size_t interrupt_count, agxw_unified_ram_overlap overlap, void *context,
    struct agxw_unified_inventory *out, struct agxw_unified_resource *local_pool_out,
    uint32_t *has_local_pool_out)
{
    const uint64_t bases[3] = {AGXW_G17_SGX_BASE, AGXW_G17_GFX_WRAPPER_BASE,
                               AGXW_G17_GFX1_WRAPPER_BASE};
    const uint64_t sizes[3] = {AGXW_G17_SGX_SIZE, AGXW_G17_WRAPPER_SIZE,
                               AGXW_G17_WRAPPER_SIZE};
    uint64_t minimum[6] = {AGXW_G17_HANDOFF_MIN, AGXW_G17_TTBS_MIN,
        AGXW_G17_PAGETABLES_MIN, 0x4000u,
        AGXW_G17_DATA_SIZE_GFX, AGXW_G17_DATA_SIZE_GFX1};
    struct agxw_unified_inventory result;
    struct agxw_unified_resource local_pool;
    uint32_t has_local_pool = 0u;
    struct asi_direct_range display[ASI_DIRECT_RESOURCE_COUNT];
    if (local_pool_out != NULL) memset(local_pool_out, 0, sizeof(*local_pool_out));
    if (has_local_pool_out != NULL) *has_local_pool_out = 0u;
    if (out == NULL) return -1;
    memset(out, 0, sizeof(*out));
    if (memory == NULL || overlap == NULL ||
        (count != AGXW_UNIFIED_RESOURCES &&
         count != AGXW_UNIFIED_POOL_RESOURCES) ||
        interrupt_count > AGXW_UNIFIED_MAX_INTERRUPTS) return -1;
    memset(&result, 0, sizeof(result));
    memset(&local_pool, 0, sizeof(local_pool));
    /* The DATA pair names the firmware layout, as in the G17 boot admission
     * (agxw_agx3_boot.c admit): 25G76, or 26B123 when both DATA windows have
     * that build's exact sizes. Any other pair is refused below. */
    if (memory[7].length == AGXW_G17_DATA_SIZE_GFX_26B123 &&
        memory[8].length == AGXW_G17_DATA_SIZE_GFX1_26B123) {
        minimum[4] = AGXW_G17_DATA_SIZE_GFX_26B123;
        minimum[5] = AGXW_G17_DATA_SIZE_GFX1_26B123;
    }
    for (size_t i = 0; i < count; i++) {
        uint32_t flags = i == AGXW_UNIFIED_RESOURCES
                             ? AGXW_UNIFIED_MEMORY_COMBINEDWRITE
                             : (i >= 3 && i < 9 ? AGXW_UNIFIED_MEMORY_CACHEABLE : 0u);
        if (memory[i].length == 0 || memory[i].start > UINT64_MAX - memory[i].length ||
            (memory[i].start | memory[i].length) & 0x3fffu || memory[i].flags != flags)
            return -2;
        for (size_t j = 0; j < i; j++)
            if (memory[i].start < memory[j].start + memory[j].length &&
                memory[j].start < memory[i].start + memory[i].length) return -2;
        if (i < 3 && (memory[i].start != bases[i] || memory[i].length != sizes[i])) return -2;
        if (i >= 3 && i < 9) {
            size_t r = i - 3;
            if (memory[i].start < UINT64_C(0x10000000000) ||
                memory[i].start >= (UINT64_C(1) << 42) ||
                memory[i].length > (UINT64_C(1) << 42) - memory[i].start ||
                memory[i].length < minimum[r] ||
                (r >= 4 && memory[i].length != minimum[r]) ||
                (r < 4 && memory[i].length > (16u << 20)) ||
                overlap(context, memory[i].start, memory[i].length) != 0) return -3;
        }
        if (i == AGXW_UNIFIED_RESOURCES) {
            /* Option A (S7, S8): 17th entry is the firmware-reserved contiguous
             * GPU local pool (WriteCombining, 32 MiB aligned, 32 MiB..1 GiB,
             * inside 42-bit DRAM, disjoint from all OS RAM and earlier ranges). */
            if (memory[i].start < UINT64_C(0x10000000000) ||
                memory[i].start >= (UINT64_C(1) << 42) ||
                memory[i].length > (UINT64_C(1) << 42) - memory[i].start ||
                ((memory[i].start | memory[i].length) & (AGXW_UNIFIED_LOCAL_POOL_ALIGN - 1u)) != 0u ||
                memory[i].length < AGXW_UNIFIED_LOCAL_POOL_MIN_SIZE ||
                memory[i].length > AGXW_UNIFIED_LOCAL_POOL_MAX_SIZE ||
                overlap(context, memory[i].start, memory[i].length) != 0)
                return -3;
            local_pool = memory[i];
            has_local_pool = 1u;
        } else if (i < AGXW_UNIFIED_GPU_RESOURCES) {
            result.gpu[i] = memory[i];
        } else {
            display[i - AGXW_UNIFIED_GPU_RESOURCES].start = memory[i].start;
            display[i - AGXW_UNIFIED_GPU_RESOURCES].length = memory[i].length;
        }
    }
    if (asi_direct_resources_validate(display, ASI_DIRECT_RESOURCE_COUNT, 0,
                                    result.display) != ASI_DIRECT_OK) return -4;
    /* Firmware/driver order is an explicit versioned contract, even though
     * the standalone DOD parser can normalize the seven display windows. */
    if (memcmp(display, result.display, sizeof(display)) != 0) return -4;
    *out = result;
    if (local_pool_out != NULL) *local_pool_out = local_pool;
    if (has_local_pool_out != NULL) *has_local_pool_out = has_local_pool;
    return 0;
}

int agxw_unified_resources(const struct agxw_unified_resource *memory,
    size_t count, size_t interrupt_count, agxw_unified_ram_overlap overlap,
    void *context, struct agxw_unified_inventory *out)
{
    return agxw_unified_resources_with_pool(
        memory, count, interrupt_count, overlap, context, out, NULL, NULL);
}

int agxw_j516c_unified_resources(const struct agxw_unified_resource *memory,
    size_t count, size_t interrupt_count, agxw_unified_ram_overlap overlap,
    void *context, struct agxw_unified_inventory *out)
{
    const uint64_t bases[2] = {AGXW_G15C_SGX_BASE, AGXW_G15C_ASC_BASE};
    const uint64_t sizes[2] = {AGXW_G15C_SGX_SIZE, AGXW_G15C_ASC_SIZE};
    /* Indices 2..8: handoff, ttbs, pagetables, shared_l2, text, data, shared_ro. */
    const uint64_t minimum[7] = {
        AGXW_G15C_HANDOFF_MIN,    AGXW_G15C_TTBS_MIN,
        AGXW_G15C_PAGETABLES_MIN, AGXW_G15C_SHARED_L2_MIN,
        AGXW_G15C_TEXT_SIZE,      AGXW_G15C_DATA_SIZE,
        AGXW_G15C_SHARED_RO_SIZE};
    struct agxw_unified_inventory result;
    struct asi_direct_range display[ASI_DIRECT_RESOURCE_COUNT];

    if (out == NULL) return -1;
    memset(out, 0, sizeof(*out));
    if (memory == NULL || overlap == NULL ||
        count != AGXW_UNIFIED_RESOURCES || interrupt_count > 2u)
        return -1;
    memset(&result, 0, sizeof(result));
    for (size_t i = 0; i < count; i++) {
        uint32_t flags = (i >= 2u && i < 9u) ? AGXW_UNIFIED_MEMORY_CACHEABLE : 0u;
        if (memory[i].length == 0u || memory[i].start > UINT64_MAX - memory[i].length ||
            ((memory[i].start | memory[i].length) & 0x3fffu) != 0u ||
            memory[i].flags != flags)
            return -2;
        for (size_t j = 0; j < i; j++)
            if (memory[i].start < memory[j].start + memory[j].length &&
                memory[j].start < memory[i].start + memory[i].length)
                return -2;
        if (i < 2u && (memory[i].start != bases[i] || memory[i].length != sizes[i]))
            return -2;
        if (i >= 2u && i < 9u) {
            size_t r = i - 2u;
            if (memory[i].start < UINT64_C(0x10000000000) ||
                memory[i].start >= (UINT64_C(1) << 42) ||
                memory[i].length > (UINT64_C(1) << 42) - memory[i].start ||
                memory[i].length < minimum[r] ||
                (r >= 4u && memory[i].length != minimum[r]) ||
                (r < 4u && memory[i].length > (16u << 20)) ||
                overlap(context, memory[i].start, memory[i].length) != 0)
                return -3;
        }
        if (i < AGXW_UNIFIED_GPU_RESOURCES) {
            result.gpu[i] = memory[i];
        } else {
            display[i - AGXW_UNIFIED_GPU_RESOURCES].start = memory[i].start;
            display[i - AGXW_UNIFIED_GPU_RESOURCES].length = memory[i].length;
        }
    }
    if (asi_direct_resources_validate_ex(&asi_dcp_board_j516c, display,
                                       ASI_DIRECT_RESOURCE_COUNT, 0,
                                       result.display) != ASI_DIRECT_OK)
        return -4;
    if (memcmp(display, result.display, sizeof(display)) != 0)
        return -4;
    *out = result;
    return 0;
}
