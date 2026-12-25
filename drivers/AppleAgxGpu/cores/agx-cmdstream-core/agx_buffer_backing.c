/* SPDX-License-Identifier: MIT */
#include "agx_buffer_backing.h"

#include <stdbool.h>
#include <stddef.h>
#include <string.h>

struct ntasi_agx_buffer_range {
    uint64_t start;
    uint64_t end;
};

static uint32_t get_u32le(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void put_u32le(uint8_t *p, uint32_t value)
{
    p[0] = (uint8_t)value;
    p[1] = (uint8_t)(value >> 8);
    p[2] = (uint8_t)(value >> 16);
    p[3] = (uint8_t)(value >> 24);
}

void ntasi_agx_buffer_counter_txn_init(
    struct ntasi_agx_buffer_counter_txn *txn)
{
    if (txn != NULL)
        memset(txn, 0, sizeof(*txn));
}

uint32_t ntasi_agx_buffer_counter_read(const uint8_t *counter)
{
    return counter == NULL ? 0u : get_u32le(counter);
}

int ntasi_agx_buffer_counter_stage(
    uint8_t *counter, size_t size, uint32_t render_count,
    struct ntasi_agx_buffer_counter_txn *txn)
{
    uint32_t current;

    if (counter == NULL || txn == NULL ||
        size < NTASI_AGX_G14X_BUFFER_COUNTER_SIZE)
        return NTASI_AGX_BUFFER_BACKING_ERR_ARGUMENT;
    if (txn->state == NTASI_AGX_BUFFER_COUNTER_STAGED)
        return txn->amount == render_count ?
            NTASI_AGX_BUFFER_BACKING_OK :
            NTASI_AGX_BUFFER_BACKING_ERR_STATE;
    if (txn->state != NTASI_AGX_BUFFER_COUNTER_EMPTY)
        return NTASI_AGX_BUFFER_BACKING_ERR_STATE;

    current = get_u32le(counter);
    if (current > UINT32_MAX - render_count)
        return NTASI_AGX_BUFFER_BACKING_ERR_STATE;
    put_u32le(counter, current + render_count);
    txn->state = NTASI_AGX_BUFFER_COUNTER_STAGED;
    txn->amount = render_count;
    return NTASI_AGX_BUFFER_BACKING_OK;
}

int ntasi_agx_buffer_counter_rollback(
    uint8_t *counter, size_t size,
    struct ntasi_agx_buffer_counter_txn *txn)
{
    uint32_t current;

    if (txn == NULL)
        return NTASI_AGX_BUFFER_BACKING_ERR_ARGUMENT;
    if (txn->state == NTASI_AGX_BUFFER_COUNTER_EMPTY)
        return NTASI_AGX_BUFFER_BACKING_OK;
    if (txn->state != NTASI_AGX_BUFFER_COUNTER_STAGED)
        return NTASI_AGX_BUFFER_BACKING_ERR_STATE;
    if (counter == NULL || size < NTASI_AGX_G14X_BUFFER_COUNTER_SIZE)
        return NTASI_AGX_BUFFER_BACKING_ERR_ARGUMENT;

    current = get_u32le(counter);
    if (current < txn->amount)
        return NTASI_AGX_BUFFER_BACKING_ERR_STATE;
    put_u32le(counter, current - txn->amount);
    ntasi_agx_buffer_counter_txn_init(txn);
    return NTASI_AGX_BUFFER_BACKING_OK;
}

int ntasi_agx_buffer_counter_commit(
    struct ntasi_agx_buffer_counter_txn *txn)
{
    if (txn == NULL)
        return NTASI_AGX_BUFFER_BACKING_ERR_ARGUMENT;
    if (txn->state == NTASI_AGX_BUFFER_COUNTER_COMMITTED)
        return NTASI_AGX_BUFFER_BACKING_OK;
    if (txn->state != NTASI_AGX_BUFFER_COUNTER_STAGED)
        return NTASI_AGX_BUFFER_BACKING_ERR_STATE;
    txn->state = NTASI_AGX_BUFFER_COUNTER_COMMITTED;
    return NTASI_AGX_BUFFER_BACKING_OK;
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

static bool range_init(struct ntasi_agx_buffer_range *range,
                       uint64_t start,
                       uint64_t size,
                       uint64_t alignment)
{
    if (start == 0 || (start & (alignment - 1u)) != 0 || size == 0 ||
        start > UINT64_MAX - size)
        return false;
    range->start = start;
    range->end = start + size;
    return true;
}

static bool cpu_range_init(struct ntasi_agx_buffer_range *range,
                           const struct ntasi_agx_g14x_blob *blob,
                           size_t size)
{
    uintptr_t start;

    if (!blob_valid(blob, size))
        return false;
    start = (uintptr_t)blob->data;
    if (start > UINTPTR_MAX - size)
        return false;
    range->start = (uint64_t)start;
    range->end = (uint64_t)(start + size);
    return true;
}

static bool overlap(const struct ntasi_agx_buffer_range *a,
                    const struct ntasi_agx_buffer_range *b)
{
    return a->start < b->end && b->start < a->end;
}

static int validate(
    const struct ntasi_agx_g14x_buffer_backing_config *config,
    const struct ntasi_agx_g14x_buffer_backing_buffers *buffers)
{
    struct ntasi_agx_buffer_range gpu[12];
    struct ntasi_agx_buffer_range cpu[7];
    uint32_t gpu_count = 0;
    uint32_t i;
    uint32_t j;

    if (config == NULL || buffers == NULL)
        return NTASI_AGX_BUFFER_BACKING_ERR_ARGUMENT;
    if (!range_init(&gpu[gpu_count++], config->page_list,
                    NTASI_AGX_QUEUE_MEMORY_PAGE_LIST_SIZE, 8) ||
        !range_init(&gpu[gpu_count++], config->block_list,
                    NTASI_AGX_QUEUE_MEMORY_BLOCK_LIST_SIZE, 8) ||
        !range_init(&gpu[gpu_count++], config->block_control,
                    NTASI_AGX_G14X_BUFFER_BLOCK_CONTROL_SIZE, 8) ||
        !range_init(&gpu[gpu_count++], config->counter,
                    NTASI_AGX_G14X_BUFFER_COUNTER_SIZE, 8))
        return NTASI_AGX_BUFFER_BACKING_ERR_RANGE;
    for (i = 0; i < NTASI_AGX_QUEUE_MEMORY_INITIAL_TVB_BLOCKS; i++) {
        if (!range_init(&gpu[gpu_count++], config->tvb_blocks[i],
                        NTASI_AGX_QUEUE_MEMORY_TVB_BLOCK_SIZE,
                        NTASI_AGX_VM_HEAP_MIN_ALIGNMENT) ||
            (config->tvb_blocks[i] >> 15) > UINT32_MAX - 3u)
            return NTASI_AGX_BUFFER_BACKING_ERR_RANGE;
    }
    if (!cpu_range_init(&cpu[0], &buffers->info,
                        NTASI_AGX_G14X_BUFFER_INFO_SIZE) ||
        !cpu_range_init(&cpu[1], &buffers->page_list,
                        NTASI_AGX_QUEUE_MEMORY_PAGE_LIST_SIZE) ||
        !cpu_range_init(&cpu[2], &buffers->block_list,
                        NTASI_AGX_QUEUE_MEMORY_BLOCK_LIST_SIZE) ||
        !cpu_range_init(&cpu[3], &buffers->block_control,
                        NTASI_AGX_G14X_BUFFER_BLOCK_CONTROL_SIZE) ||
        !cpu_range_init(&cpu[4], &buffers->counter,
                        NTASI_AGX_G14X_BUFFER_COUNTER_SIZE) ||
        !cpu_range_init(&cpu[5], &buffers->kernel_buffer,
                        NTASI_AGX_G14X_BUFFER_KERNEL_SIZE) ||
        !cpu_range_init(&cpu[6], &buffers->stats,
                        NTASI_AGX_G14X_BUFFER_STATS_SIZE))
        return NTASI_AGX_BUFFER_BACKING_ERR_ARGUMENT;
    for (i = 0; i < gpu_count; i++) {
        for (j = i + 1; j < gpu_count; j++) {
            if (overlap(&gpu[i], &gpu[j]))
                return NTASI_AGX_BUFFER_BACKING_ERR_OVERLAP;
        }
    }
    for (i = 0; i < 7; i++) {
        for (j = i + 1; j < 7; j++) {
            if (overlap(&cpu[i], &cpu[j]))
                return NTASI_AGX_BUFFER_BACKING_ERR_OVERLAP;
        }
    }
    return NTASI_AGX_BUFFER_BACKING_OK;
}

int ntasi_agx_g14x_buffer_backing_init(
    const struct ntasi_agx_g14x_buffer_backing_config *config,
    const struct ntasi_agx_g14x_buffer_backing_buffers *buffers)
{
    uint8_t *info;
    uint32_t block;
    int rc = validate(config, buffers);

    if (rc != NTASI_AGX_BUFFER_BACKING_OK)
        return rc;

    memset(buffers->page_list.data, 0,
           NTASI_AGX_QUEUE_MEMORY_PAGE_LIST_SIZE);
    memset(buffers->block_list.data, 0,
           NTASI_AGX_QUEUE_MEMORY_BLOCK_LIST_SIZE);
    for (block = 0; block < NTASI_AGX_QUEUE_MEMORY_INITIAL_TVB_BLOCKS;
         block++) {
        uint32_t page = (uint32_t)(config->tvb_blocks[block] >> 15);

        put_u32le(buffers->block_list.data + block * 8u, page);
        for (uint32_t j = 0; j < 4; j++)
            put_u32le(buffers->page_list.data + (block * 4u + j) * 4u,
                      page + j);
    }

    memset(buffers->block_control.data, 0,
           NTASI_AGX_G14X_BUFFER_BLOCK_CONTROL_SIZE);
    put_u32le(buffers->block_control.data + 0x00,
              NTASI_AGX_QUEUE_MEMORY_INITIAL_TVB_BLOCKS);
    put_u32le(buffers->block_control.data + 0x04,
              NTASI_AGX_QUEUE_MEMORY_INITIAL_TVB_BLOCKS);
    memset(buffers->counter.data, 0, NTASI_AGX_G14X_BUFFER_COUNTER_SIZE);

    info = buffers->info.data;
    memset(info, 0, NTASI_AGX_G14X_BUFFER_INFO_SIZE);
    put_u32le(info + 0x0c, UINT32_MAX);
    put_u64le(info + ntasi_agx_buffer_info_offset(NTASI_AGX_G14X_BUFFER_INFO_PAGE_LIST, config->info_shift),
              config->page_list);
    put_u32le(info + ntasi_agx_buffer_info_offset(NTASI_AGX_G14X_BUFFER_INFO_PAGE_LIST_SIZE, config->info_shift),
              (uint32_t)NTASI_AGX_QUEUE_MEMORY_PAGE_LIST_SIZE);
    put_u32le(info + ntasi_agx_buffer_info_offset(NTASI_AGX_G14X_BUFFER_INFO_PAGE_COUNT, config->info_shift),
              NTASI_AGX_QUEUE_MEMORY_INITIAL_TVB_BLOCKS * 4u);
    put_u32le(info + ntasi_agx_buffer_info_offset(NTASI_AGX_G14X_BUFFER_INFO_MAX_BLOCKS, config->info_shift),
              (uint32_t)NTASI_AGX_QUEUE_MEMORY_TVB_MAX_BLOCKS);
    put_u32le(info + ntasi_agx_buffer_info_offset(NTASI_AGX_G14X_BUFFER_INFO_BLOCK_COUNT, config->info_shift),
              NTASI_AGX_QUEUE_MEMORY_INITIAL_TVB_BLOCKS);
    put_u64le(info + ntasi_agx_buffer_info_offset(NTASI_AGX_G14X_BUFFER_INFO_BLOCK_LIST, config->info_shift),
              config->block_list);
    put_u64le(info + ntasi_agx_buffer_info_offset(NTASI_AGX_G14X_BUFFER_INFO_BLOCK_CONTROL, config->info_shift),
              config->block_control);
    put_u32le(info + ntasi_agx_buffer_info_offset(NTASI_AGX_G14X_BUFFER_INFO_LAST_PAGE, config->info_shift),
              NTASI_AGX_QUEUE_MEMORY_INITIAL_TVB_BLOCKS * 4u - 1u);
    put_u32le(info + ntasi_agx_buffer_info_offset(NTASI_AGX_G14X_BUFFER_INFO_BLOCK_SIZE, config->info_shift),
              (uint32_t)NTASI_AGX_QUEUE_MEMORY_TVB_BLOCK_SIZE);
    put_u64le(info + ntasi_agx_buffer_info_offset(NTASI_AGX_G14X_BUFFER_INFO_COUNTER, config->info_shift), config->counter);
    put_u32le(info + ntasi_agx_buffer_info_offset(NTASI_AGX_G14X_BUFFER_INFO_UNK_80, config->info_shift), 1);
    put_u32le(info + ntasi_agx_buffer_info_offset(NTASI_AGX_G14X_BUFFER_INFO_MAX_PAGES, config->info_shift),
              (uint32_t)NTASI_AGX_QUEUE_MEMORY_TVB_MAX_PAGES);
    put_u32le(info + ntasi_agx_buffer_info_offset(NTASI_AGX_G14X_BUFFER_INFO_MAX_PAGES_NOMEMLESS, config->info_shift),
              UINT32_C(8772));

    memset(buffers->kernel_buffer.data, 0,
           NTASI_AGX_G14X_BUFFER_KERNEL_SIZE);
    memset(buffers->stats.data, 0, NTASI_AGX_G14X_BUFFER_STATS_SIZE);
    put_u32le(buffers->stats.data + 0x20, 1);
    return NTASI_AGX_BUFFER_BACKING_OK;
}
