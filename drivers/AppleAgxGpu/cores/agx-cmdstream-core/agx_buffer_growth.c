/* SPDX-License-Identifier: MIT */
#include "agx_buffer_growth.h"

#include <stddef.h>
#include <string.h>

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

static bool blob_valid(const struct ntasi_agx_g14x_blob *blob,
                       size_t required)
{
    return blob != NULL && blob->data != NULL && blob->size >= required;
}

static bool plan_matches(const struct ntasi_agx_buffer_growth_state *state,
                         const struct ntasi_agx_buffer_growth_plan *plan)
{
    uint64_t expected_size;

    if (state == NULL || plan == NULL || !state->prepared ||
        plan->reserved != 0 || plan->current_blocks == 0 ||
        plan->target_blocks <= plan->current_blocks ||
        plan->target_blocks > NTASI_AGX_QUEUE_MEMORY_TVB_MAX_BLOCKS ||
        plan->add_blocks != plan->target_blocks - plan->current_blocks ||
        state->current_blocks != plan->current_blocks ||
        state->prepared_current_blocks != plan->current_blocks ||
        state->prepared_target_blocks != plan->target_blocks)
        return false;
    expected_size = (uint64_t)plan->add_blocks *
                    NTASI_AGX_QUEUE_MEMORY_TVB_BLOCK_SIZE;
    return plan->allocation_size == expected_size;
}

static bool list_buffers_valid(
    const struct ntasi_agx_buffer_growth_buffers *buffers)
{
    return buffers != NULL &&
           blob_valid(&buffers->page_list,
                      (size_t)NTASI_AGX_QUEUE_MEMORY_PAGE_LIST_SIZE) &&
           blob_valid(&buffers->block_list,
                      (size_t)NTASI_AGX_QUEUE_MEMORY_BLOCK_LIST_SIZE);
}

static bool counter_buffers_valid(
    const struct ntasi_agx_buffer_growth_buffers *buffers)
{
    return buffers != NULL &&
           blob_valid(&buffers->block_control,
                      (size_t)NTASI_AGX_G14X_BUFFER_BLOCK_CONTROL_SIZE) &&
           blob_valid(&buffers->info,
                      (size_t)NTASI_AGX_G14X_BUFFER_INFO_SIZE);
}

int ntasi_agx_buffer_growth_init(
    struct ntasi_agx_buffer_growth_state *state, uint32_t initial_blocks)
{
    if (state == NULL || initial_blocks == 0 ||
        initial_blocks > NTASI_AGX_QUEUE_MEMORY_TVB_MAX_BLOCKS)
        return NTASI_AGX_BUFFER_GROWTH_ERR_ARGUMENT;
    memset(state, 0, sizeof(*state));
    state->current_blocks = initial_blocks;
    return NTASI_AGX_BUFFER_GROWTH_OK;
}

int ntasi_agx_buffer_growth_prepare(
    struct ntasi_agx_buffer_growth_state *state, uint32_t minimum_blocks,
    struct ntasi_agx_buffer_growth_plan *out)
{
    struct ntasi_agx_buffer_growth_plan plan;

    if (state == NULL || out == NULL || state->current_blocks == 0 ||
        state->current_blocks > NTASI_AGX_QUEUE_MEMORY_TVB_MAX_BLOCKS ||
        state->prepared || state->faulted || state->stage != 0 ||
        minimum_blocks == 0 ||
        minimum_blocks > NTASI_AGX_QUEUE_MEMORY_TVB_MAX_BLOCKS)
        return NTASI_AGX_BUFFER_GROWTH_ERR_ARGUMENT;
    if (minimum_blocks <= state->current_blocks) {
        memset(out, 0, sizeof(*out));
        out->current_blocks = state->current_blocks;
        out->target_blocks = state->current_blocks;
        return NTASI_AGX_BUFFER_GROWTH_UNCHANGED;
    }
    memset(&plan, 0, sizeof(plan));
    plan.current_blocks = state->current_blocks;
    plan.target_blocks = minimum_blocks;
    plan.add_blocks = minimum_blocks - state->current_blocks;
    plan.allocation_size = (uint64_t)plan.add_blocks *
                           NTASI_AGX_QUEUE_MEMORY_TVB_BLOCK_SIZE;
    state->prepared = true;
    state->stage = 1;
    state->prepared_current_blocks = plan.current_blocks;
    state->prepared_target_blocks = plan.target_blocks;
    *out = plan;
    return NTASI_AGX_BUFFER_GROWTH_OK;
}

int ntasi_agx_buffer_growth_write_lists(
    struct ntasi_agx_buffer_growth_state *state,
    const struct ntasi_agx_buffer_growth_plan *plan, uint64_t allocation_dva,
    const struct ntasi_agx_buffer_growth_buffers *buffers)
{
    uint64_t last_byte;
    uint64_t last_page;

    if (!plan_matches(state, plan) || state->stage != 1 ||
        !list_buffers_valid(buffers))
        return NTASI_AGX_BUFFER_GROWTH_ERR_ARGUMENT;
    if (allocation_dva == 0 ||
        (allocation_dva & (NTASI_AGX_VM_HEAP_MIN_ALIGNMENT - 1u)) != 0 ||
        plan->allocation_size == 0 ||
        allocation_dva > UINT64_MAX - plan->allocation_size)
        return NTASI_AGX_BUFFER_GROWTH_ERR_RANGE;
    last_byte = allocation_dva + plan->allocation_size - 1u;
    last_page = last_byte >> 15;
    if (last_page > UINT32_MAX)
        return NTASI_AGX_BUFFER_GROWTH_ERR_RANGE;

    for (uint32_t block = plan->current_blocks;
         block < plan->target_blocks; block++) {
        size_t block_offset = (size_t)block * 8u;
        size_t page_offset = (size_t)block * 4u * sizeof(uint32_t);

        if (get_u32le(buffers->block_list.data + block_offset) != 0 ||
            get_u32le(buffers->block_list.data + block_offset + 4u) != 0)
            return NTASI_AGX_BUFFER_GROWTH_ERR_DIRTY;
        for (uint32_t page = 0; page < 4; page++) {
            if (get_u32le(buffers->page_list.data + page_offset +
                          page * sizeof(uint32_t)) != 0)
                return NTASI_AGX_BUFFER_GROWTH_ERR_DIRTY;
        }
    }

    for (uint32_t block = plan->current_blocks;
         block < plan->target_blocks; block++) {
        uint64_t block_dva = allocation_dva +
            (uint64_t)(block - plan->current_blocks) *
            NTASI_AGX_QUEUE_MEMORY_TVB_BLOCK_SIZE;
        uint32_t page_number = (uint32_t)(block_dva >> 15);
        size_t block_offset = (size_t)block * 8u;
        size_t page_offset = (size_t)block * 4u * sizeof(uint32_t);

        put_u32le(buffers->block_list.data + block_offset, page_number);
        for (uint32_t page = 0; page < 4; page++)
            put_u32le(buffers->page_list.data + page_offset +
                      page * sizeof(uint32_t), page_number + page);
    }
    state->stage = 2;
    return NTASI_AGX_BUFFER_GROWTH_OK;
}

int ntasi_agx_buffer_growth_write_counters(
    struct ntasi_agx_buffer_growth_state *state,
    const struct ntasi_agx_buffer_growth_plan *plan,
    const struct ntasi_agx_buffer_growth_buffers *buffers, bool idle)
{
    uint32_t page_count;

    if (!plan_matches(state, plan) || state->stage != 2 ||
        !counter_buffers_valid(buffers))
        return NTASI_AGX_BUFFER_GROWTH_ERR_ARGUMENT;
    page_count = plan->target_blocks * 4u;
    put_u32le(buffers->block_control.data + 0x00, plan->target_blocks);
    put_u32le(buffers->block_control.data + 0x04, plan->target_blocks);
    if (idle) {
        put_u32le(buffers->info.data +
                      ntasi_agx_buffer_info_offset(
                          NTASI_AGX_G14X_BUFFER_INFO_PAGE_COUNT,
                          buffers->info_shift),
                  page_count);
        put_u32le(buffers->info.data +
                      ntasi_agx_buffer_info_offset(
                          NTASI_AGX_G14X_BUFFER_INFO_BLOCK_COUNT,
                          buffers->info_shift),
                  plan->target_blocks);
        put_u32le(buffers->info.data +
                      ntasi_agx_buffer_info_offset(
                          NTASI_AGX_G14X_BUFFER_INFO_LAST_PAGE,
                          buffers->info_shift),
                  page_count - 1u);
    }
    state->stage = 3;
    return NTASI_AGX_BUFFER_GROWTH_OK;
}

int ntasi_agx_buffer_growth_publish(
    struct ntasi_agx_buffer_growth_state *state,
    const struct ntasi_agx_buffer_growth_plan *plan)
{
    if (!plan_matches(state, plan) || state->stage != 3)
        return NTASI_AGX_BUFFER_GROWTH_ERR_STATE;
    state->current_blocks = plan->target_blocks;
    state->prepared_current_blocks = 0;
    state->prepared_target_blocks = 0;
    state->stage = 0;
    state->prepared = false;
    return NTASI_AGX_BUFFER_GROWTH_OK;
}

int ntasi_agx_buffer_growth_abort(
    struct ntasi_agx_buffer_growth_state *state,
    const struct ntasi_agx_buffer_growth_plan *plan)
{
    if (!plan_matches(state, plan) || state->stage != 1)
        return NTASI_AGX_BUFFER_GROWTH_ERR_STATE;
    state->prepared_current_blocks = 0;
    state->prepared_target_blocks = 0;
    state->stage = 0;
    state->prepared = false;
    return NTASI_AGX_BUFFER_GROWTH_OK;
}

int ntasi_agx_buffer_growth_fail(
    struct ntasi_agx_buffer_growth_state *state,
    const struct ntasi_agx_buffer_growth_plan *plan)
{
    if (!plan_matches(state, plan) || state->stage < 2 || state->stage > 3)
        return NTASI_AGX_BUFFER_GROWTH_ERR_STATE;
    state->prepared_current_blocks = 0;
    state->prepared_target_blocks = 0;
    state->stage = 0;
    state->prepared = false;
    state->faulted = true;
    return NTASI_AGX_BUFFER_GROWTH_OK;
}
