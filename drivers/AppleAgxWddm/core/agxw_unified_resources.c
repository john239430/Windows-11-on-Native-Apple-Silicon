/* SPDX-License-Identifier: MIT */
#include "agxw_unified_resources.h"
#include "agxw_agx3_boot.h"
#include "agxw_g14_v27_2_abi.h"
#include "agxw_g18_boot.h"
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
     * (agxw_agx3_boot.c admit): 25G76, 26B123 (27.2), or 26C62 (27.3) when both
     * DATA windows match a known build's exact sizes. Any other pair is refused. */
    if (memory[7].length == AGXW_G17_DATA_SIZE_GFX_26C62 &&
        memory[8].length == AGXW_G17_DATA_SIZE_GFX1_26C62) {
        minimum[4] = AGXW_G17_DATA_SIZE_GFX_26C62;
        minimum[5] = AGXW_G17_DATA_SIZE_GFX1_26C62;
    } else if (memory[7].length == AGXW_G17_DATA_SIZE_GFX_26B123 &&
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

int agxw_j514s_unified_resources(const struct agxw_unified_resource *memory,
    size_t count, size_t interrupt_count, agxw_unified_ram_overlap overlap,
    void *context, struct agxw_unified_inventory *out)
{
    const uint64_t bases[2] = {AGXW_G15S_SGX_BASE, AGXW_G15S_ASC_BASE};
    const uint64_t sizes[2] = {AGXW_G15S_SGX_SIZE, AGXW_G15S_ASC_SIZE};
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
    if (asi_direct_resources_validate_ex(&asi_dcp_board_j514s, display,
                                       ASI_DIRECT_RESOURCE_COUNT, 0,
                                       result.display) != ASI_DIRECT_OK)
        return -4;
    if (memcmp(display, result.display, sizeof(display)) != 0)
        return -4;
    *out = result;
    return 0;
}

int agxw_j313_unified_resources(const struct agxw_unified_resource *memory,
    size_t count, size_t interrupt_count, agxw_unified_ram_overlap overlap,
    void *context, struct agxw_unified_inventory *out)
{
    const uint64_t bases[2] = {G14V27_SGX_BASE, G14V27_ASC_BASE};
    const uint64_t sizes[2] = {G14V27_SGX_SIZE, G14V27_ASC_SIZE};
    /* Indices 2..8: handoff, ttbs, pagetables, shared_l2, text, data, shared_ro. */
    const uint64_t minimum[7] = {
        G14V27_HANDOFF_MIN,    G14V27_TTBS_MIN,
        G14V27_PAGETABLES_MIN, G14V27_SHARED_L2_MIN,
        G14V27_TEXT_SIZE,      G14V27_DATA_SIZE,
        G14V27_SHARED_RO_SIZE};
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
            if (memory[i].start < UINT64_C(0x800000000) ||
                memory[i].start >= (UINT64_C(1) << 40) ||
                memory[i].length > (UINT64_C(1) << 40) - memory[i].start ||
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
    if (asi_direct_resources_validate_ex(&asi_dcp_board_j313, display,
                                       ASI_DIRECT_RESOURCE_COUNT, 0,
                                       result.display) != ASI_DIRECT_OK)
        return -4;
    if (memcmp(display, result.display, sizeof(display)) != 0)
        return -4;
    *out = result;
    return 0;
}

int agxw_unified_resource_walk_j804(const uint8_t *list, size_t bytes,
    struct agxw_unified_resource memory[AGXW_J804_UNIFIED_RESOURCES], size_t *count,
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
        return walk_refuse(r, AGXW_UNIFIED_WALK_LISTS, UINT32_MAX, 0);
    entries = rd32(list + 16);
    r->partials = entries;
    if (entries > AGXW_UNIFIED_CM_MAX_PARTIALS)
        return walk_refuse(r, AGXW_UNIFIED_WALK_CAP, UINT32_MAX, 0);
    if (entries > (bytes - AGXW_UNIFIED_CM_LIST_HEADER_BYTES) / AGXW_UNIFIED_CM_DESCRIPTOR_BYTES)
        return walk_refuse(r, AGXW_UNIFIED_WALK_TRUNCATED, UINT32_MAX, 0);
    memset(memory, 0, AGXW_J804_UNIFIED_RESOURCES * sizeof(*memory));
    for (uint32_t i = 0; i < entries; i++) {
        const uint8_t *d = list + AGXW_UNIFIED_CM_LIST_HEADER_BYTES +
                           (size_t)i * AGXW_UNIFIED_CM_DESCRIPTOR_BYTES;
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
        if (found >= AGXW_J804_UNIFIED_RESOURCES)
            return walk_refuse(r, AGXW_UNIFIED_WALK_TOO_MANY, i, d[0]);
        if (start == 0 || start > (uint64_t)INT64_MAX)
            return walk_refuse(r, AGXW_UNIFIED_WALK_BAD_START, i, d[0]);
        memory[found].start = start;
        memory[found].length = rd32(d + 12);
        memory[found].flags = (uint32_t)d[2] | (uint32_t)d[3] << 8;
        found++;
    }
    if (found != AGXW_J804_UNIFIED_RESOURCES)
        return walk_refuse(r, AGXW_UNIFIED_WALK_TOO_FEW, UINT32_MAX, 0);
    *count = found;
    if (interrupt_count != NULL) *interrupt_count = irqs;
    return 0;
}

int agxw_j804_unified_resources(const struct agxw_unified_resource *memory,
    size_t count, size_t interrupt_count, agxw_unified_ram_overlap overlap,
    void *context, struct agxw_unified_inventory *out,
    struct agxw_j804_extra_resources *extra_out)
{
    const uint64_t bases[3] = {
        AGXW_G18_SGX_BASE, AGXW_G18_GFX_WRAPPER_BASE, AGXW_G18_GFX1_WRAPPER_BASE};
    const uint64_t sizes[3] = {
        AGXW_G18_SGX_SIZE, AGXW_G18_WRAPPER_SIZE, AGXW_G18_WRAPPER_SIZE};
    const uint64_t minimum[4] = {
        AGXW_G17_HANDOFF_MIN, AGXW_G17_TTBS_MIN, AGXW_G17_PAGETABLES_MIN, 0x4000u};
    const uint64_t extra_bases[AGXW_J804_EXTRA_RESOURCES] = {
        AGXW_G18_MBOX_GFX_BASE, AGXW_G18_MBOX_GFX1_BASE,
        AGXW_G18_PSD_SGX_BASE,  AGXW_G18_PSD_GFX_BASE,
        AGXW_G18_PSD_GFX1_BASE, ASI_J804_POSTOFFICE_MBOX_BASE};
    const uint64_t extra_sizes[AGXW_J804_EXTRA_RESOURCES] = {
        AGXW_G18_MBOX_SIZE, AGXW_G18_MBOX_SIZE,
        AGXW_G18_PSD_SIZE,  AGXW_G18_PSD_SIZE,
        AGXW_G18_PSD_SIZE,  ASI_J804_POSTOFFICE_MBOX_LENGTH};
    struct agxw_unified_inventory result;
    struct agxw_j804_extra_resources extra;
    struct asi_direct_range display[ASI_DIRECT_RESOURCE_COUNT];

    if (out == NULL) return -1;
    memset(out, 0, sizeof(*out));
    if (extra_out != NULL) memset(extra_out, 0, sizeof(*extra_out));
    if (memory == NULL || overlap == NULL ||
        count != AGXW_J804_UNIFIED_RESOURCES ||
        interrupt_count > AGXW_UNIFIED_MAX_INTERRUPTS)
        return -1;
    memset(&result, 0, sizeof(result));
    memset(&extra, 0, sizeof(extra));
    for (size_t i = 0; i < count; i++) {
        uint32_t flags = (i >= 3u && i < 9u) ? AGXW_UNIFIED_MEMORY_CACHEABLE : 0u;
        if (memory[i].length == 0u || memory[i].start > UINT64_MAX - memory[i].length ||
            memory[i].flags != flags)
            return -2;
        if (i < AGXW_UNIFIED_RESOURCES &&
            ((memory[i].start | memory[i].length) & 0x3fffu) != 0u)
            return -2;
        for (size_t j = 0; j < i; j++)
            if (memory[i].start < memory[j].start + memory[j].length &&
                memory[j].start < memory[i].start + memory[i].length)
                return -2;
        if (i < 3u && (memory[i].start != bases[i] || memory[i].length != sizes[i]))
            return -2;
        if (i >= 3u && i < 9u) {
            size_t r = i - 3u;
            if (memory[i].start < UINT64_C(0x10000000000) ||
                memory[i].start >= (UINT64_C(1) << 42) ||
                memory[i].length > (UINT64_C(1) << 42) - memory[i].start ||
                overlap(context, memory[i].start, memory[i].length) != 0)
                return -3;
            if (r < 4u) {
                if (memory[i].length < minimum[r] || memory[i].length > (16u << 20))
                    return -3;
            } else {
                /* GFX/GFX1 __DATA vary slightly across 26A428 / 26B123 / 26B7124
                 * (0xb4000..0xbc000); require 16 KiB-aligned [0x4000, 0x400000]. */
                if (memory[i].length < 0x4000u || memory[i].length > 0x400000u)
                    return -3;
            }
        }
        if (i < AGXW_UNIFIED_GPU_RESOURCES) {
            result.gpu[i] = memory[i];
        } else if (i < AGXW_UNIFIED_RESOURCES) {
            display[i - AGXW_UNIFIED_GPU_RESOURCES].start = memory[i].start;
            display[i - AGXW_UNIFIED_GPU_RESOURCES].length = memory[i].length;
        } else {
            size_t e = i - AGXW_UNIFIED_RESOURCES;
            if (memory[i].start != extra_bases[e] || memory[i].length != extra_sizes[e])
                return -2;
            extra.windows[e] = memory[i];
        }
    }
    if (asi_direct_resources_validate_ex(&asi_dcp_board_j804, display,
                                       ASI_DIRECT_RESOURCE_COUNT, 0,
                                       result.display) != ASI_DIRECT_OK)
        return -4;
    if (memcmp(display, result.display, sizeof(display)) != 0)
        return -4;
    *out = result;
    if (extra_out != NULL) *extra_out = extra;
    return 0;
}

int agxw_multi_unified_resources(const struct agxw_unified_resource *memory,
    size_t count, size_t interrupt_count, int single_asc, uint32_t oas_bits,
    agxw_unified_ram_overlap overlap, void *context,
    struct agxw_unified_inventory *out, struct agxw_unified_resource *local_pool_out,
    uint32_t *has_local_pool_out)
{
    struct agxw_unified_inventory result;
    struct agxw_unified_resource local_pool;
    uint32_t has_local_pool = 0u;
    const size_t mmio_count = single_asc ? 2u : 3u;
    const uint64_t dram_min = (oas_bits <= 40u) ? UINT64_C(0x800000000) : UINT64_C(0x10000000000);
    const uint64_t dram_limit = (oas_bits >= 36u && oas_bits <= 48u)
                                    ? (UINT64_C(1) << oas_bits)
                                    : (UINT64_C(1) << 42);

    if (local_pool_out != NULL) memset(local_pool_out, 0, sizeof(*local_pool_out));
    if (has_local_pool_out != NULL) *has_local_pool_out = 0u;
    if (out == NULL) return -1;
    memset(out, 0, sizeof(*out));
    if (memory == NULL || overlap == NULL ||
        (count != AGXW_UNIFIED_RESOURCES &&
         (single_asc || count != AGXW_UNIFIED_POOL_RESOURCES)) ||
        interrupt_count > (single_asc ? 2u : AGXW_UNIFIED_MAX_INTERRUPTS))
        return -1;
    memset(&result, 0, sizeof(result));
    memset(&local_pool, 0, sizeof(local_pool));
    for (size_t i = 0; i < count; i++) {
        uint32_t expected_flags =
            (i == AGXW_UNIFIED_RESOURCES)
                ? AGXW_UNIFIED_MEMORY_COMBINEDWRITE
                : ((i >= mmio_count && i < AGXW_UNIFIED_GPU_RESOURCES)
                       ? AGXW_UNIFIED_MEMORY_CACHEABLE
                       : 0u);
        if (memory[i].length == 0u || memory[i].start > UINT64_MAX - memory[i].length ||
            ((memory[i].start | memory[i].length) & 0x3fffu) != 0u ||
            memory[i].flags != expected_flags)
            return -2;
        for (size_t j = 0; j < i; j++)
            if (memory[i].start < memory[j].start + memory[j].length &&
                memory[j].start < memory[i].start + memory[i].length)
                return -2;
        if (i < mmio_count) {
            if (memory[i].length > (64u << 20) ||
                overlap(context, memory[i].start, memory[i].length) != 0)
                return -2;
        } else if (i < AGXW_UNIFIED_GPU_RESOURCES) {
            size_t r = i - mmio_count;
            if (memory[i].start < dram_min || memory[i].start >= dram_limit ||
                memory[i].length > dram_limit - memory[i].start ||
                memory[i].length < 0x4000u ||
                (r < 4u && memory[i].length > (16u << 20)) ||
                (r >= 4u && memory[i].length > (32u << 20)) ||
                overlap(context, memory[i].start, memory[i].length) != 0)
                return -3;
        } else if (i == AGXW_UNIFIED_RESOURCES) {
            if (memory[i].start < dram_min || memory[i].start >= dram_limit ||
                memory[i].length > dram_limit - memory[i].start ||
                ((memory[i].start | memory[i].length) &
                 (AGXW_UNIFIED_LOCAL_POOL_ALIGN - 1u)) != 0u ||
                memory[i].length < AGXW_UNIFIED_LOCAL_POOL_MIN_SIZE ||
                memory[i].length > AGXW_UNIFIED_LOCAL_POOL_MAX_SIZE ||
                overlap(context, memory[i].start, memory[i].length) != 0)
                return -3;
            local_pool = memory[i];
            has_local_pool = 1u;
        } else {
            if (memory[i].length > (64u << 20) ||
                overlap(context, memory[i].start, memory[i].length) != 0)
                return -4;
        }
        if (i < AGXW_UNIFIED_GPU_RESOURCES) {
            result.gpu[i] = memory[i];
        } else if (i < AGXW_UNIFIED_RESOURCES) {
            result.display[i - AGXW_UNIFIED_GPU_RESOURCES].start = memory[i].start;
            result.display[i - AGXW_UNIFIED_GPU_RESOURCES].length = memory[i].length;
        }
    }
    *out = result;
    if (local_pool_out != NULL) *local_pool_out = local_pool;
    if (has_local_pool_out != NULL) *has_local_pool_out = has_local_pool;
    return 0;
}
