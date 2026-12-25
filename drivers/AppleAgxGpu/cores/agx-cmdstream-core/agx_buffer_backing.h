/* SPDX-License-Identifier: MIT */
#ifndef NTASI_AGX_BUFFER_BACKING_H
#define NTASI_AGX_BUFFER_BACKING_H

/* Exact T6020/G14X firmware-13.5 persistent TVB Buffer initializer. */

#include "agx_queue_backing.h"
#include "agx_queue_memory.h"

#include <stdint.h>

#define NTASI_AGX_G14X_BUFFER_INFO_PAGE_LIST 0x20u
#define NTASI_AGX_G14X_BUFFER_INFO_PAGE_LIST_SIZE 0x28u
#define NTASI_AGX_G14X_BUFFER_INFO_PAGE_COUNT 0x2cu
#define NTASI_AGX_G14X_BUFFER_INFO_MAX_BLOCKS 0x30u
#define NTASI_AGX_G14X_BUFFER_INFO_BLOCK_COUNT 0x34u
#define NTASI_AGX_G14X_BUFFER_INFO_BLOCK_LIST 0x3cu
#define NTASI_AGX_G14X_BUFFER_INFO_BLOCK_CONTROL 0x44u
#define NTASI_AGX_G14X_BUFFER_INFO_LAST_PAGE 0x4cu
#define NTASI_AGX_G14X_BUFFER_INFO_BLOCK_SIZE 0x5cu
#define NTASI_AGX_G14X_BUFFER_INFO_COUNTER 0x68u
#define NTASI_AGX_G14X_BUFFER_INFO_UNK_80 0x80u
#define NTASI_AGX_G14X_BUFFER_INFO_MAX_PAGES 0x84u
#define NTASI_AGX_G14X_BUFFER_INFO_MAX_PAGES_NOMEMLESS 0x88u
#define NTASI_AGX_G13_BUFFER_INFO_SHIFT 4u

static inline uint32_t ntasi_agx_buffer_info_offset(uint32_t g14x_offset,
                                                    uint32_t info_shift)
{
    return g14x_offset >= NTASI_AGX_G14X_BUFFER_INFO_PAGE_LIST
               ? g14x_offset - info_shift
               : g14x_offset;
}

enum ntasi_agx_buffer_backing_status {
    NTASI_AGX_BUFFER_BACKING_OK = 0,
    NTASI_AGX_BUFFER_BACKING_ERR_ARGUMENT = -1,
    NTASI_AGX_BUFFER_BACKING_ERR_RANGE = -2,
    NTASI_AGX_BUFFER_BACKING_ERR_OVERLAP = -3,
    NTASI_AGX_BUFFER_BACKING_ERR_STATE = -4,
};

/* Transactional form of Linux Asahi's once-per-render Buffer::increment(). */
enum ntasi_agx_buffer_counter_txn_state {
    NTASI_AGX_BUFFER_COUNTER_EMPTY = 0,
    NTASI_AGX_BUFFER_COUNTER_STAGED = 1,
    NTASI_AGX_BUFFER_COUNTER_COMMITTED = 2,
};

struct ntasi_agx_buffer_counter_txn {
    uint32_t state;
    uint32_t amount;
};

void ntasi_agx_buffer_counter_txn_init(
    struct ntasi_agx_buffer_counter_txn *txn);
uint32_t ntasi_agx_buffer_counter_read(const uint8_t *counter);
int ntasi_agx_buffer_counter_stage(
    uint8_t *counter, size_t size, uint32_t render_count,
    struct ntasi_agx_buffer_counter_txn *txn);
int ntasi_agx_buffer_counter_rollback(
    uint8_t *counter, size_t size,
    struct ntasi_agx_buffer_counter_txn *txn);
int ntasi_agx_buffer_counter_commit(
    struct ntasi_agx_buffer_counter_txn *txn);

struct ntasi_agx_g14x_buffer_backing_config {
    uint64_t page_list;
    uint64_t block_list;
    uint64_t block_control;
    uint64_t counter;
    uint64_t tvb_blocks[NTASI_AGX_QUEUE_MEMORY_INITIAL_TVB_BLOCKS];
    uint32_t info_shift;
};

struct ntasi_agx_g14x_buffer_backing_buffers {
    struct ntasi_agx_g14x_blob info;
    struct ntasi_agx_g14x_blob page_list;
    struct ntasi_agx_g14x_blob block_list;
    struct ntasi_agx_g14x_blob block_control;
    struct ntasi_agx_g14x_blob counter;
    struct ntasi_agx_g14x_blob kernel_buffer;
    struct ntasi_agx_g14x_blob stats;
};

int ntasi_agx_g14x_buffer_backing_init(
    const struct ntasi_agx_g14x_buffer_backing_config *config,
    const struct ntasi_agx_g14x_buffer_backing_buffers *buffers);

#endif /* NTASI_AGX_BUFFER_BACKING_H */
