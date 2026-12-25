/* SPDX-License-Identifier: MIT */
#ifndef NTASI_AGX_QUEUE_BACKING_H
#define NTASI_AGX_QUEUE_BACKING_H

/*
 * Exact T6020/G14X firmware-13.5 queue backing initializer.
 *
 * The layouts and defaults mirror Linux Asahi's dual MIT/GPL
 * fw/{workqueue,event}.rs and queue/mod.rs.  This module only materializes
 * bytes into caller-owned buffers; allocation, UAT mapping, cache policy,
 * and firmware publication remain the KMD's responsibility.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define NTASI_AGX_G14X_PIPE_COUNT 3u
#define NTASI_AGX_G14X_PIPE_VERTEX 0u
#define NTASI_AGX_G14X_PIPE_FRAGMENT 1u
#define NTASI_AGX_G14X_PIPE_COMPUTE 2u

#define NTASI_AGX_G14X_WQ_ENTRY_COUNT 0x500u
#define NTASI_AGX_G14X_QUEUE_INFO_SIZE 0xb0u
/* G13 (non-G14X) QueueInfo carries unk_84_0 before unk_84_state and unk_b0
 * after unk_a8 (drm/asahi fw/workqueue.rs, V >= V13_2 && G < G14X), shifting
 * gpu_context from 0xa0 to 0xa4 and growing the object by 8 bytes. */
#define NTASI_AGX_G13_QUEUE_INFO_SIZE 0xb8u
#define NTASI_AGX_G13_QI_GPU_CONTEXT 0xa4u
#define NTASI_AGX_G14X_RING_STATE_FW_SIZE 0x60u
#define NTASI_AGX_G14X_RING_STATE_ALLOC_SIZE 0x70u
#define NTASI_AGX_G14X_RING_BYTES \
    (NTASI_AGX_G14X_WQ_ENTRY_COUNT * (uint32_t)sizeof(uint64_t))
#define NTASI_AGX_G14X_GPU_BUF_SIZE 0x2c18u
#define NTASI_AGX_G14X_NOTIFIER_LIST_SIZE 0x18u
#define NTASI_AGX_G14X_NOTIFIER_SIZE 0xb0u
#define NTASI_AGX_G14X_THRESHOLD_SIZE 0x8u
#define NTASI_AGX_G14X_GPU_CONTEXT_SIZE 0x40u

/* QueueInfo offsets, including the packed/unaligned priority tuple. */
#define NTASI_AGX_G14X_QI_STATE 0x00u
#define NTASI_AGX_G14X_QI_RING 0x08u
#define NTASI_AGX_G14X_QI_NOTIFIER_LIST 0x10u
#define NTASI_AGX_G14X_QI_GPU_BUF 0x18u
#define NTASI_AGX_G14X_QI_EVENT_ID 0x2cu
#define NTASI_AGX_G14X_QI_PRIORITY 0x30u
#define NTASI_AGX_G14X_QI_UUID 0x50u
#define NTASI_AGX_G14X_QI_GPU_CONTEXT 0xa0u

#define NTASI_AGX_G14X_RING_GPU_DONEPTR 0x00u
#define NTASI_AGX_G14X_RING_GPU_RPTR 0x30u
#define NTASI_AGX_G14X_RING_CPU_WPTR 0x40u
#define NTASI_AGX_G14X_RING_RB_SIZE 0x50u
#define NTASI_AGX_G14X_RING_CPU_FREEPTR 0x60u

enum ntasi_agx_queue_backing_status {
    NTASI_AGX_QUEUE_BACKING_OK = 0,
    NTASI_AGX_QUEUE_BACKING_ERR_ARGUMENT = -1,
    NTASI_AGX_QUEUE_BACKING_ERR_RANGE = -2,
    NTASI_AGX_QUEUE_BACKING_ERR_OVERLAP = -3,
};

struct ntasi_agx_g14x_pipe_dvas {
    uint64_t queue_info;
    uint64_t ring_state;
    uint64_t ring;
    uint64_t gpu_buf;
};

enum ntasi_agx_queue_backing_generation {
    NTASI_AGX_QUEUE_BACKING_G14X = 0,
    NTASI_AGX_QUEUE_BACKING_G13 = 1,
};

struct ntasi_agx_g14x_queue_backing_config {
    uint32_t queue_id;
    uint32_t priority;
    uint32_t ring_entry_count;
    bool disable_compute_preemption;
    /* Zero (G14X) preserves every existing caller. */
    enum ntasi_agx_queue_backing_generation generation;
    struct ntasi_agx_g14x_pipe_dvas pipes[NTASI_AGX_G14X_PIPE_COUNT];
    uint64_t notifier_list;
    uint64_t notifier;
    uint64_t threshold;
    uint64_t gpu_context;
};

struct ntasi_agx_g14x_blob {
    uint8_t *data;
    size_t size;
};

struct ntasi_agx_g14x_queue_backing_buffers {
    struct ntasi_agx_g14x_blob queue_info[NTASI_AGX_G14X_PIPE_COUNT];
    struct ntasi_agx_g14x_blob ring_state[NTASI_AGX_G14X_PIPE_COUNT];
    struct ntasi_agx_g14x_blob ring[NTASI_AGX_G14X_PIPE_COUNT];
    struct ntasi_agx_g14x_blob gpu_buf[NTASI_AGX_G14X_PIPE_COUNT];
    struct ntasi_agx_g14x_blob notifier_list;
    struct ntasi_agx_g14x_blob notifier;
    struct ntasi_agx_g14x_blob threshold;
    struct ntasi_agx_g14x_blob gpu_context;
};

/*
 * Validates the complete logical-queue allocation map before mutating any
 * output.  All 16 firmware-visible DVA ranges must be nonzero, 8-byte
 * aligned, non-wrapping, and pairwise disjoint.  Buffers may be larger than
 * the source-pinned object size; only the exact object extent is initialized.
 */
int ntasi_agx_g14x_queue_backing_init(
    const struct ntasi_agx_g14x_queue_backing_config *config,
    const struct ntasi_agx_g14x_queue_backing_buffers *buffers);

#endif /* NTASI_AGX_QUEUE_BACKING_H */
