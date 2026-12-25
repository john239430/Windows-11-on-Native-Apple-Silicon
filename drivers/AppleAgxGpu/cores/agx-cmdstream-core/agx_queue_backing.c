/* SPDX-License-Identifier: MIT */
#include "agx_queue_backing.h"

#include <string.h>

struct ntasi_agx_range {
    uint64_t start;
    uint64_t end;
};

static void put_u32le(uint8_t *p, uint32_t value)
{
    p[0] = (uint8_t)value;
    p[1] = (uint8_t)(value >> 8);
    p[2] = (uint8_t)(value >> 16);
    p[3] = (uint8_t)(value >> 24);
}

static void put_u64le(uint8_t *p, uint64_t value)
{
    volatile uint8_t *bytes = p;

    bytes[0] = (uint8_t)value;
    bytes[1] = (uint8_t)(value >> 8);
    bytes[2] = (uint8_t)(value >> 16);
    bytes[3] = (uint8_t)(value >> 24);
    bytes[4] = (uint8_t)(value >> 32);
    bytes[5] = (uint8_t)(value >> 40);
    bytes[6] = (uint8_t)(value >> 48);
    bytes[7] = (uint8_t)(value >> 56);
}

static bool blob_valid(const struct ntasi_agx_g14x_blob *blob, size_t required)
{
    return blob != NULL && blob->data != NULL && blob->size >= required;
}

static bool range_init(struct ntasi_agx_range *range, uint64_t start, uint64_t size)
{
    if (start == 0 || (start & 7u) != 0 || size == 0 || start > UINT64_MAX - size)
        return false;
    range->start = start;
    range->end = start + size;
    return true;
}

static bool ranges_overlap(const struct ntasi_agx_range *a,
                           const struct ntasi_agx_range *b)
{
    return a->start < b->end && b->start < a->end;
}

static bool cpu_range_init(struct ntasi_agx_range *range, const uint8_t *start,
                           size_t size)
{
    uintptr_t address = (uintptr_t)start;

    if (start == NULL || size == 0 || address > UINTPTR_MAX - size)
        return false;
    range->start = (uint64_t)address;
    range->end = (uint64_t)(address + size);
    return true;
}

static void pack_priority(uint8_t *info, uint32_t priority, bool compute_no_preempt)
{
    static const uint32_t first[4] = {0, 1, 2, 3};
    static const uint32_t second[4] = {0, 1, 2, 3};
    static const uint64_t mask[4] = {
        UINT64_C(0xffffffffffff0000),
        UINT64_C(0xffffffff00000000),
        UINT64_C(0xffff000000000000),
        UINT64_C(0x0000000000000000),
    };
    static const uint32_t fourth[4] = {1, 0, 0, 0};
    static const uint32_t fifth[4] = {0, 0, 0, 0};
    static const uint32_t sixth[4] = {1, 0, 2, 3};
    uint32_t p0 = first[priority];
    uint32_t p5 = sixth[priority];

    /* Current Linux Asahi deliberately disables compute preemption until
     * its firmware interaction is fixed, while retaining the other tuple
     * fields for the requested userspace priority. */
    if (compute_no_preempt) {
        p0 = 0;
        p5 = 1;
    }
    put_u32le(info + NTASI_AGX_G14X_QI_PRIORITY + 0x00, p0);
    put_u32le(info + NTASI_AGX_G14X_QI_PRIORITY + 0x04, second[priority]);
    put_u64le(info + NTASI_AGX_G14X_QI_PRIORITY + 0x08, mask[priority]);
    put_u32le(info + NTASI_AGX_G14X_QI_PRIORITY + 0x10, fourth[priority]);
    put_u32le(info + NTASI_AGX_G14X_QI_PRIORITY + 0x14, fifth[priority]);
    put_u32le(info + NTASI_AGX_G14X_QI_PRIORITY + 0x18, p5);
}

static int validate(const struct ntasi_agx_g14x_queue_backing_config *config,
                    const struct ntasi_agx_g14x_queue_backing_buffers *buffers)
{
    struct ntasi_agx_range ranges[16];
    struct ntasi_agx_range cpu_ranges[16];
    size_t range_count = 0;
    size_t queue_info_size;
    uint32_t pipe;
    size_t i;
    size_t j;

    if (config == NULL || buffers == NULL || config->queue_id == 0 ||
        config->priority > 3 ||
        config->ring_entry_count != NTASI_AGX_G14X_WQ_ENTRY_COUNT)
        return NTASI_AGX_QUEUE_BACKING_ERR_ARGUMENT;
    if (config->generation != NTASI_AGX_QUEUE_BACKING_G14X &&
        config->generation != NTASI_AGX_QUEUE_BACKING_G13)
        return NTASI_AGX_QUEUE_BACKING_ERR_ARGUMENT;
    queue_info_size = config->generation == NTASI_AGX_QUEUE_BACKING_G13
                          ? NTASI_AGX_G13_QUEUE_INFO_SIZE
                          : NTASI_AGX_G14X_QUEUE_INFO_SIZE;

    for (pipe = 0; pipe < NTASI_AGX_G14X_PIPE_COUNT; pipe++) {
        if (!blob_valid(&buffers->queue_info[pipe], queue_info_size) ||
            !blob_valid(&buffers->ring_state[pipe], NTASI_AGX_G14X_RING_STATE_ALLOC_SIZE) ||
            !blob_valid(&buffers->ring[pipe], NTASI_AGX_G14X_RING_BYTES) ||
            !blob_valid(&buffers->gpu_buf[pipe], NTASI_AGX_G14X_GPU_BUF_SIZE))
            return NTASI_AGX_QUEUE_BACKING_ERR_ARGUMENT;
        if (!cpu_range_init(&cpu_ranges[range_count], buffers->queue_info[pipe].data,
                            queue_info_size) ||
            !cpu_range_init(&cpu_ranges[range_count + 1], buffers->ring_state[pipe].data,
                            NTASI_AGX_G14X_RING_STATE_ALLOC_SIZE) ||
            !cpu_range_init(&cpu_ranges[range_count + 2], buffers->ring[pipe].data,
                            NTASI_AGX_G14X_RING_BYTES) ||
            !cpu_range_init(&cpu_ranges[range_count + 3], buffers->gpu_buf[pipe].data,
                            NTASI_AGX_G14X_GPU_BUF_SIZE))
            return NTASI_AGX_QUEUE_BACKING_ERR_RANGE;
        if (!range_init(&ranges[range_count++], config->pipes[pipe].queue_info,
                        queue_info_size) ||
            !range_init(&ranges[range_count++], config->pipes[pipe].ring_state,
                        NTASI_AGX_G14X_RING_STATE_ALLOC_SIZE) ||
            !range_init(&ranges[range_count++], config->pipes[pipe].ring,
                        NTASI_AGX_G14X_RING_BYTES) ||
            !range_init(&ranges[range_count++], config->pipes[pipe].gpu_buf,
                        NTASI_AGX_G14X_GPU_BUF_SIZE))
            return NTASI_AGX_QUEUE_BACKING_ERR_RANGE;
    }

    if (!blob_valid(&buffers->notifier_list, NTASI_AGX_G14X_NOTIFIER_LIST_SIZE) ||
        !blob_valid(&buffers->notifier, NTASI_AGX_G14X_NOTIFIER_SIZE) ||
        !blob_valid(&buffers->threshold, NTASI_AGX_G14X_THRESHOLD_SIZE) ||
        !blob_valid(&buffers->gpu_context, NTASI_AGX_G14X_GPU_CONTEXT_SIZE))
        return NTASI_AGX_QUEUE_BACKING_ERR_ARGUMENT;
    if (!cpu_range_init(&cpu_ranges[range_count], buffers->notifier_list.data,
                        NTASI_AGX_G14X_NOTIFIER_LIST_SIZE) ||
        !cpu_range_init(&cpu_ranges[range_count + 1], buffers->notifier.data,
                        NTASI_AGX_G14X_NOTIFIER_SIZE) ||
        !cpu_range_init(&cpu_ranges[range_count + 2], buffers->threshold.data,
                        NTASI_AGX_G14X_THRESHOLD_SIZE) ||
        !cpu_range_init(&cpu_ranges[range_count + 3], buffers->gpu_context.data,
                        NTASI_AGX_G14X_GPU_CONTEXT_SIZE))
        return NTASI_AGX_QUEUE_BACKING_ERR_RANGE;
    if (!range_init(&ranges[range_count++], config->notifier_list,
                    NTASI_AGX_G14X_NOTIFIER_LIST_SIZE) ||
        !range_init(&ranges[range_count++], config->notifier,
                    NTASI_AGX_G14X_NOTIFIER_SIZE) ||
        !range_init(&ranges[range_count++], config->threshold,
                    NTASI_AGX_G14X_THRESHOLD_SIZE) ||
        !range_init(&ranges[range_count++], config->gpu_context,
                    NTASI_AGX_G14X_GPU_CONTEXT_SIZE))
        return NTASI_AGX_QUEUE_BACKING_ERR_RANGE;

    for (i = 0; i < range_count; i++) {
        for (j = i + 1; j < range_count; j++) {
            if (ranges_overlap(&ranges[i], &ranges[j]) ||
                ranges_overlap(&cpu_ranges[i], &cpu_ranges[j]))
                return NTASI_AGX_QUEUE_BACKING_ERR_OVERLAP;
        }
    }
    return NTASI_AGX_QUEUE_BACKING_OK;
}

int ntasi_agx_g14x_queue_backing_init(
    const struct ntasi_agx_g14x_queue_backing_config *config,
    const struct ntasi_agx_g14x_queue_backing_buffers *buffers)
{
    size_t queue_info_size;
    uint32_t pipe;
    int rc = validate(config, buffers);

    if (rc != NTASI_AGX_QUEUE_BACKING_OK)
        return rc;

    queue_info_size = config->generation == NTASI_AGX_QUEUE_BACKING_G13
                          ? NTASI_AGX_G13_QUEUE_INFO_SIZE
                          : NTASI_AGX_G14X_QUEUE_INFO_SIZE;
    for (pipe = 0; pipe < NTASI_AGX_G14X_PIPE_COUNT; pipe++) {
        uint8_t *info = buffers->queue_info[pipe].data;
        uint8_t *state = buffers->ring_state[pipe].data;

        memset(info, 0, queue_info_size);
        memset(state, 0, NTASI_AGX_G14X_RING_STATE_ALLOC_SIZE);
        memset(buffers->ring[pipe].data, 0, NTASI_AGX_G14X_RING_BYTES);
        memset(buffers->gpu_buf[pipe].data, 0, NTASI_AGX_G14X_GPU_BUF_SIZE);

        put_u64le(info + NTASI_AGX_G14X_QI_STATE, config->pipes[pipe].ring_state);
        put_u64le(info + NTASI_AGX_G14X_QI_RING, config->pipes[pipe].ring);
        put_u64le(info + NTASI_AGX_G14X_QI_NOTIFIER_LIST, config->notifier_list);
        put_u64le(info + NTASI_AGX_G14X_QI_GPU_BUF, config->pipes[pipe].gpu_buf);
        put_u32le(info + NTASI_AGX_G14X_QI_EVENT_ID, UINT32_MAX);
        pack_priority(info, config->priority,
                      pipe == NTASI_AGX_G14X_PIPE_COMPUTE &&
                          config->disable_compute_preemption);
        put_u32le(info + 0x4c, UINT32_MAX);
        put_u32le(info + NTASI_AGX_G14X_QI_UUID, config->queue_id);
        put_u32le(info + 0x54, UINT32_MAX);
        put_u64le(info + (config->generation == NTASI_AGX_QUEUE_BACKING_G13
                              ? NTASI_AGX_G13_QI_GPU_CONTEXT
                              : NTASI_AGX_G14X_QI_GPU_CONTEXT),
                  config->gpu_context);

        put_u32le(state + NTASI_AGX_G14X_RING_RB_SIZE,
                  config->ring_entry_count);
    }

    memset(buffers->notifier_list.data, 0, NTASI_AGX_G14X_NOTIFIER_LIST_SIZE);
    /* Linux Asahi initializes list_head.next to the list head itself while
     * leaving prev NULL until firmware links an active notifier. */
    put_u64le(buffers->notifier_list.data + 0x08, config->notifier_list);

    memset(buffers->threshold.data, 0, NTASI_AGX_G14X_THRESHOLD_SIZE);

    memset(buffers->notifier.data, 0, NTASI_AGX_G14X_NOTIFIER_SIZE);
    put_u64le(buffers->notifier.data + 0x00, config->threshold);
    put_u32le(buffers->notifier.data + 0x08, config->queue_id);
    put_u32le(buffers->notifier.data + 0x10, 0x50);
    memset(buffers->notifier.data + 0xa8, 0xff, 8);

    memset(buffers->gpu_context.data, 0, NTASI_AGX_G14X_GPU_CONTEXT_SIZE);
    buffers->gpu_context.data[0x00] = 0xff;
    buffers->gpu_context.data[0x01] = 0xff;
    buffers->gpu_context.data[0x05] = 1;
    buffers->gpu_context.data[0x1e] = 0xff;
    buffers->gpu_context.data[0x23] = 2;

    return NTASI_AGX_QUEUE_BACKING_OK;
}
