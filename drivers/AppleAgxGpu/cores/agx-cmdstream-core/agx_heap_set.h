/* SPDX-License-Identifier: MIT */
#ifndef NTASI_AGX_HEAP_SET_H
#define NTASI_AGX_HEAP_SET_H

#include "agx_heap.h"

#include <stdbool.h>
#include <stdint.h>

#define NTASI_AGX_HEAP_SET_MAX_ALLOCATIONS 2048u
#define NTASI_AGX_HEAP_PAGE_SIZE UINT64_C(0x4000)
#define NTASI_AGX_HEAP_PRIVATE_BASE UINT64_C(0xffffffa000000000)
#define NTASI_AGX_HEAP_PRIVATE_END UINT64_C(0xffffffa600000000)
#define NTASI_AGX_HEAP_GPU_RO_BASE UINT64_C(0xffffffa600000000)
#define NTASI_AGX_HEAP_GPU_RO_END UINT64_C(0xffffffa800000000)
#define NTASI_AGX_HEAP_SHARED_BASE UINT64_C(0xffffffa800000000)
#define NTASI_AGX_HEAP_SHARED_END UINT64_C(0xffffffaa00000000)
#define NTASI_AGX_HEAP_SHARED_RO_BASE UINT64_C(0xffffffaa00000000)
#define NTASI_AGX_HEAP_SHARED_RO_END UINT64_C(0xffffffac00000000)
#define NTASI_AGX_HEAP_GPU_SHARED_BASE UINT64_C(0xffffffac00000000)
#define NTASI_AGX_HEAP_GPU_SHARED_END UINT64_C(0xffffffae00000000)

enum ntasi_agx_heap_class {
    NTASI_AGX_HEAP_PRIVATE = 0,
    NTASI_AGX_HEAP_GPU_RO = 1,
    NTASI_AGX_HEAP_SHARED = 2,
    NTASI_AGX_HEAP_SHARED_RO = 3,
    NTASI_AGX_HEAP_GPU_SHARED = 4,
    NTASI_AGX_HEAP_CLASS_COUNT = 5,
};

enum ntasi_agx_heap_access {
    NTASI_AGX_HEAP_ACCESS_FW_PRIVATE_RW = 0,
    NTASI_AGX_HEAP_ACCESS_GPU_RO_FW_PRIVATE_RW = 1,
    NTASI_AGX_HEAP_ACCESS_FW_SHARED_RW = 2,
    NTASI_AGX_HEAP_ACCESS_FW_SHARED_RO = 3,
    NTASI_AGX_HEAP_ACCESS_GPU_FW_SHARED_RW = 4,
};

enum ntasi_agx_heap_transaction_state {
    NTASI_AGX_HEAP_TX_IDLE = 0,
    NTASI_AGX_HEAP_TX_OPEN = 1,
    NTASI_AGX_HEAP_TX_PUBLISHED = 2,
    NTASI_AGX_HEAP_TX_RETIRED = 3,
    NTASI_AGX_HEAP_TX_ROLLED_BACK = 4,
};

enum ntasi_agx_heap_set_status {
    NTASI_AGX_HEAP_SET_OK = 0,
    NTASI_AGX_HEAP_SET_ERR_ARGUMENT = -1,
    NTASI_AGX_HEAP_SET_ERR_HEAP = -2,
    NTASI_AGX_HEAP_SET_ERR_CAPACITY = -3,
    NTASI_AGX_HEAP_SET_ERR_STATE = -4,
};

struct ntasi_agx_heap_class_info {
    uint64_t range_base;
    uint64_t range_end;
    uint64_t block_size;
    enum ntasi_agx_heap_access access;
    bool cached;
    bool keep_garbage;
};

/* Optional runtime starts reserve a prefix already occupied by initdata.
 * A zero entry selects the canonical Asahi class base. */
struct ntasi_agx_heap_runtime_starts {
    uint64_t dva[NTASI_AGX_HEAP_CLASS_COUNT];
};

struct ntasi_agx_heap_set {
    struct ntasi_agx_heap heaps[NTASI_AGX_HEAP_CLASS_COUNT];
};

/*
 * Exact firmware-cache garbage licensed by one cache-flushing DeviceControl
 * command.  Counts are sampled before command publication and collection
 * removes only those oldest objects after firmware acknowledges it.  Objects
 * retired while the command is in flight therefore remain quarantined for a
 * later flush, matching Linux Asahi's allocator-lock ordering without making
 * the platform hold a blocking lock across a firmware wait.
 */
struct ntasi_agx_heap_garbage_snapshot {
    uint32_t private_count;
    uint32_t gpu_ro_count;
    uint64_t private_bytes;
    uint64_t gpu_ro_bytes;
};

struct ntasi_agx_heap_transaction_allocation {
    struct ntasi_agx_heap_allocation allocation;
    uint16_t role;
    uint8_t heap_class;
    uint8_t reserved;
};

struct ntasi_agx_heap_transaction {
    struct ntasi_agx_heap_checkpoint checkpoints[NTASI_AGX_HEAP_CLASS_COUNT];
    struct ntasi_agx_heap_token
        tokens[NTASI_AGX_HEAP_CLASS_COUNT][NTASI_AGX_HEAP_MAX_NODES];
    uint32_t token_count[NTASI_AGX_HEAP_CLASS_COUNT];
    struct ntasi_agx_heap_transaction_allocation
        allocations[NTASI_AGX_HEAP_SET_MAX_ALLOCATIONS];
    uint32_t allocation_count;
    uint8_t state;
};

struct ntasi_agx_heap_backing_request {
    uint64_t dva;
    uint64_t size;
    uint16_t block_index;
    uint8_t heap_class;
    uint8_t access;
    bool cached;
};

int ntasi_agx_heap_class_query(enum ntasi_agx_heap_class heap_class,
                               struct ntasi_agx_heap_class_info *out);
int ntasi_agx_heap_set_init(
    struct ntasi_agx_heap_set *set,
    const struct ntasi_agx_heap_runtime_starts *starts);
int ntasi_agx_heap_transaction_begin(
    const struct ntasi_agx_heap_set *set,
    struct ntasi_agx_heap_transaction *transaction);
int ntasi_agx_heap_transaction_reserve(
    struct ntasi_agx_heap_set *set,
    struct ntasi_agx_heap_transaction *transaction,
    enum ntasi_agx_heap_class heap_class,
    uint16_t role,
    uint64_t size,
    uint64_t alignment,
    struct ntasi_agx_heap_transaction_allocation *out);
uint32_t ntasi_agx_heap_transaction_new_backing_count(
    const struct ntasi_agx_heap_set *set,
    const struct ntasi_agx_heap_transaction *transaction);
int ntasi_agx_heap_transaction_new_backing(
    const struct ntasi_agx_heap_set *set,
    const struct ntasi_agx_heap_transaction *transaction,
    uint32_t index,
    struct ntasi_agx_heap_backing_request *out);
int ntasi_agx_heap_transaction_publish(
    struct ntasi_agx_heap_set *set,
    struct ntasi_agx_heap_transaction *transaction);
int ntasi_agx_heap_transaction_rollback(
    struct ntasi_agx_heap_set *set,
    struct ntasi_agx_heap_transaction *transaction);
/* Aborts reserved objects but deliberately keeps successfully provisioned
 * backing blocks. Unlike checkpoint rollback, this remains valid after other
 * heap lifecycle activity and is the normal post-prepare failure path. */
int ntasi_agx_heap_transaction_abort(
    struct ntasi_agx_heap_set *set,
    struct ntasi_agx_heap_transaction *transaction);
int ntasi_agx_heap_transaction_retire(
    struct ntasi_agx_heap_set *set,
    struct ntasi_agx_heap_transaction *transaction);
/* Drops a published transaction only when the platform proves none of its
 * addresses crossed a firmware visibility boundary. Unlike retire, this
 * bypasses private/GPU-RO quarantine and permits immediate exact DVA reuse. */
int ntasi_agx_heap_transaction_discard_unobserved(
    struct ntasi_agx_heap_set *set,
    struct ntasi_agx_heap_transaction *transaction);
/* Retires one published object from a compact copied allocation record.
 * This is the completion-ledger counterpart to whole-transaction retire. */
int ntasi_agx_heap_allocation_retire(
    struct ntasi_agx_heap_set *set,
    const struct ntasi_agx_heap_transaction_allocation *allocation);

int ntasi_agx_heap_garbage_snapshot(
    const struct ntasi_agx_heap_set *set,
    struct ntasi_agx_heap_garbage_snapshot *out);

/*
 * Reports whether a cache-flushing DeviceControl command can make enough
 * bookkeeping nodes available for the requested transaction. This is the
 * shared allocator-pressure rule used by both Windows KMD front ends;
 * platforms still own publication, acknowledgement, and collection.
 */
int ntasi_agx_heap_garbage_flush_required(
    const struct ntasi_agx_heap_set *set,
    const uint32_t required[NTASI_AGX_HEAP_CLASS_COUNT],
    bool *flush_required);

/* Collects exactly the pre-command prefix captured by snapshot.  Both class
 * counts are validated before either heap is mutated. */
int ntasi_agx_heap_garbage_collect(
    struct ntasi_agx_heap_set *set,
    const struct ntasi_agx_heap_garbage_snapshot *snapshot);

#endif /* NTASI_AGX_HEAP_SET_H */
