/* SPDX-License-Identifier: MIT */
#ifndef NTASI_AGX_BUFFER_GROWTH_H
#define NTASI_AGX_BUFFER_GROWTH_H

/*
 * Transactional half of Linux Asahi Buffer::ensure_blocks(). New TVB backing
 * is allocated and mapped by the platform before lists are appended. The
 * list and counter writers are deliberately split so cached list storage can
 * be flushed before firmware-visible counters advertise the new blocks.
 */

#include "agx_buffer_backing.h"

#include <stdbool.h>
#include <stdint.h>

enum ntasi_agx_buffer_growth_status {
    NTASI_AGX_BUFFER_GROWTH_OK = 0,
    NTASI_AGX_BUFFER_GROWTH_UNCHANGED = 1,
    NTASI_AGX_BUFFER_GROWTH_ERR_ARGUMENT = -1,
    NTASI_AGX_BUFFER_GROWTH_ERR_RANGE = -2,
    NTASI_AGX_BUFFER_GROWTH_ERR_STATE = -3,
    NTASI_AGX_BUFFER_GROWTH_ERR_DIRTY = -4,
};

struct ntasi_agx_buffer_growth_state {
    uint32_t current_blocks;
    uint32_t prepared_current_blocks;
    uint32_t prepared_target_blocks;
    uint8_t stage;
    bool prepared;
    bool faulted;
};

struct ntasi_agx_buffer_growth_plan {
    uint32_t current_blocks;
    uint32_t target_blocks;
    uint32_t add_blocks;
    uint32_t reserved;
    uint64_t allocation_size;
};

struct ntasi_agx_buffer_growth_buffers {
    struct ntasi_agx_g14x_blob page_list;
    struct ntasi_agx_g14x_blob block_list;
    struct ntasi_agx_g14x_blob block_control;
    struct ntasi_agx_g14x_blob info;
    uint32_t info_shift;
};

int ntasi_agx_buffer_growth_init(
    struct ntasi_agx_buffer_growth_state *state, uint32_t initial_blocks);
int ntasi_agx_buffer_growth_prepare(
    struct ntasi_agx_buffer_growth_state *state, uint32_t minimum_blocks,
    struct ntasi_agx_buffer_growth_plan *out);

/* Preflights the entire appended list range before changing any byte. */
int ntasi_agx_buffer_growth_write_lists(
    struct ntasi_agx_buffer_growth_state *state,
    const struct ntasi_agx_buffer_growth_plan *plan, uint64_t allocation_dva,
    const struct ntasi_agx_buffer_growth_buffers *buffers);

/* Call only after list writes are coherent to the GPU/firmware. If idle is
 * false, Linux leaves BufferInfo's live counts for InitBuffer to reconcile. */
int ntasi_agx_buffer_growth_write_counters(
    struct ntasi_agx_buffer_growth_state *state,
    const struct ntasi_agx_buffer_growth_plan *plan,
    const struct ntasi_agx_buffer_growth_buffers *buffers, bool idle);

int ntasi_agx_buffer_growth_publish(
    struct ntasi_agx_buffer_growth_state *state,
    const struct ntasi_agx_buffer_growth_plan *plan);
int ntasi_agx_buffer_growth_abort(
    struct ntasi_agx_buffer_growth_state *state,
    const struct ntasi_agx_buffer_growth_plan *plan);
/* Once list bytes were appended, rollback is no longer safe. A later
 * coherency/publication failure permanently faults this Buffer owner. */
int ntasi_agx_buffer_growth_fail(
    struct ntasi_agx_buffer_growth_state *state,
    const struct ntasi_agx_buffer_growth_plan *plan);

#endif /* NTASI_AGX_BUFFER_GROWTH_H */
