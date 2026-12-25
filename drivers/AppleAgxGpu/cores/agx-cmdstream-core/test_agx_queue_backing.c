/* SPDX-License-Identifier: MIT */
#include "agx_queue_backing.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void check(int condition, const char *what)
{
    if (!condition) {
        printf("agx-queue-backing: FAIL: %s\n", what);
        exit(1);
    }
}

static uint32_t get_u32le(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t get_u64le(const uint8_t *p)
{
    return (uint64_t)get_u32le(p) | ((uint64_t)get_u32le(p + 4) << 32);
}

static void alloc_blob(struct ntasi_agx_g14x_blob *blob, size_t size)
{
    blob->data = malloc(size);
    blob->size = size;
    check(blob->data != NULL, "allocate test blob");
    memset(blob->data, 0xa5, size);
}

static void free_buffers(struct ntasi_agx_g14x_queue_backing_buffers *buffers)
{
    uint32_t pipe;

    for (pipe = 0; pipe < NTASI_AGX_G14X_PIPE_COUNT; pipe++) {
        free(buffers->queue_info[pipe].data);
        free(buffers->ring_state[pipe].data);
        free(buffers->ring[pipe].data);
        free(buffers->gpu_buf[pipe].data);
    }
    free(buffers->notifier_list.data);
    free(buffers->notifier.data);
    free(buffers->threshold.data);
    free(buffers->gpu_context.data);
}

static void setup(struct ntasi_agx_g14x_queue_backing_config *config,
                  struct ntasi_agx_g14x_queue_backing_buffers *buffers)
{
    uint64_t dva = UINT64_C(0xffffffae02000000);
    uint32_t pipe;

    memset(config, 0, sizeof(*config));
    memset(buffers, 0, sizeof(*buffers));
    config->queue_id = 0x1234;
    config->priority = 2;
    config->ring_entry_count = NTASI_AGX_G14X_WQ_ENTRY_COUNT;
    config->disable_compute_preemption = true;

    for (pipe = 0; pipe < NTASI_AGX_G14X_PIPE_COUNT; pipe++) {
        config->pipes[pipe].queue_info = dva;
        dva += 0x1000;
        config->pipes[pipe].ring_state = dva;
        dva += 0x1000;
        config->pipes[pipe].ring = dva;
        dva += 0x3000;
        config->pipes[pipe].gpu_buf = dva;
        dva += 0x3000;
        alloc_blob(&buffers->queue_info[pipe], NTASI_AGX_G14X_QUEUE_INFO_SIZE);
        alloc_blob(&buffers->ring_state[pipe], NTASI_AGX_G14X_RING_STATE_ALLOC_SIZE);
        alloc_blob(&buffers->ring[pipe], NTASI_AGX_G14X_RING_BYTES);
        alloc_blob(&buffers->gpu_buf[pipe], NTASI_AGX_G14X_GPU_BUF_SIZE);
    }
    config->notifier_list = dva;
    dva += 0x1000;
    config->notifier = dva;
    dva += 0x1000;
    config->threshold = dva;
    dva += 0x1000;
    config->gpu_context = dva;

    alloc_blob(&buffers->notifier_list, NTASI_AGX_G14X_NOTIFIER_LIST_SIZE);
    alloc_blob(&buffers->notifier, NTASI_AGX_G14X_NOTIFIER_SIZE);
    alloc_blob(&buffers->threshold, NTASI_AGX_G14X_THRESHOLD_SIZE);
    alloc_blob(&buffers->gpu_context, NTASI_AGX_G14X_GPU_CONTEXT_SIZE);
}

static void test_golden_layout(void)
{
    struct ntasi_agx_g14x_queue_backing_config config;
    struct ntasi_agx_g14x_queue_backing_buffers buffers;
    uint32_t pipe;

    setup(&config, &buffers);
    check(ntasi_agx_g14x_queue_backing_init(&config, &buffers) ==
              NTASI_AGX_QUEUE_BACKING_OK,
          "initialize full logical queue backing");

    for (pipe = 0; pipe < NTASI_AGX_G14X_PIPE_COUNT; pipe++) {
        const uint8_t *info = buffers.queue_info[pipe].data;
        const uint8_t *state = buffers.ring_state[pipe].data;
        size_t i;

        check(get_u64le(info + NTASI_AGX_G14X_QI_STATE) ==
                  config.pipes[pipe].ring_state &&
                  get_u64le(info + NTASI_AGX_G14X_QI_RING) ==
                      config.pipes[pipe].ring &&
                  get_u64le(info + NTASI_AGX_G14X_QI_NOTIFIER_LIST) ==
                      config.notifier_list &&
                  get_u64le(info + NTASI_AGX_G14X_QI_GPU_BUF) ==
                      config.pipes[pipe].gpu_buf,
              "QueueInfo pointer quartet");
        check(get_u32le(info + NTASI_AGX_G14X_QI_EVENT_ID) == UINT32_MAX &&
                  get_u32le(info + 0x4c) == UINT32_MAX &&
                  get_u32le(info + NTASI_AGX_G14X_QI_UUID) == config.queue_id &&
                  get_u32le(info + 0x54) == UINT32_MAX,
              "QueueInfo source defaults");
        check(get_u64le(info + NTASI_AGX_G14X_QI_GPU_CONTEXT) == config.gpu_context,
              "QueueInfo shared GPU context");
        check(get_u32le(state + NTASI_AGX_G14X_RING_GPU_DONEPTR) == 0 &&
                  get_u32le(state + NTASI_AGX_G14X_RING_GPU_RPTR) == 0 &&
                  get_u32le(state + NTASI_AGX_G14X_RING_CPU_WPTR) == 0 &&
                  get_u32le(state + NTASI_AGX_G14X_RING_RB_SIZE) ==
                      NTASI_AGX_G14X_WQ_ENTRY_COUNT &&
                  get_u32le(state + NTASI_AGX_G14X_RING_CPU_FREEPTR) == 0,
              "RingState empty geometry");
        for (i = 0; i < NTASI_AGX_G14X_RING_BYTES; i++)
            check(buffers.ring[pipe].data[i] == 0, "ring zero initialized");
        for (i = 0; i < NTASI_AGX_G14X_GPU_BUF_SIZE; i++)
            check(buffers.gpu_buf[pipe].data[i] == 0, "GPU scratch zero initialized");
    }

    check(get_u32le(buffers.queue_info[0].data + NTASI_AGX_G14X_QI_PRIORITY) == 2 &&
              get_u32le(buffers.queue_info[0].data + NTASI_AGX_G14X_QI_PRIORITY + 4) == 2 &&
              get_u64le(buffers.queue_info[0].data + NTASI_AGX_G14X_QI_PRIORITY + 8) ==
                  UINT64_C(0xffff000000000000) &&
              get_u32le(buffers.queue_info[0].data + NTASI_AGX_G14X_QI_PRIORITY + 0x18) == 2,
          "vertex priority tuple");
    check(get_u32le(buffers.queue_info[2].data + NTASI_AGX_G14X_QI_PRIORITY) == 0 &&
              get_u32le(buffers.queue_info[2].data + NTASI_AGX_G14X_QI_PRIORITY + 4) == 2 &&
              get_u32le(buffers.queue_info[2].data + NTASI_AGX_G14X_QI_PRIORITY + 0x18) == 1,
          "compute preemption-disable tuple");
    check(get_u64le(buffers.notifier_list.data + 0x00) == 0 &&
              get_u64le(buffers.notifier_list.data + 0x08) == config.notifier_list &&
              get_u64le(buffers.notifier_list.data + 0x10) == 0,
          "NotifierList self-linked next pointer");
    check(get_u64le(buffers.notifier.data) == config.threshold &&
              get_u32le(buffers.notifier.data + 0x08) == config.queue_id &&
              get_u32le(buffers.notifier.data + 0x10) == 0x50 &&
              get_u64le(buffers.notifier.data + 0xa8) == UINT64_MAX,
          "Notifier defaults and versioned ff tail");
    check(buffers.gpu_context.data[0] == 0xff &&
              buffers.gpu_context.data[1] == 0xff &&
              buffers.gpu_context.data[5] == 1 &&
              buffers.gpu_context.data[0x1e] == 0xff &&
              buffers.gpu_context.data[0x23] == 2,
          "GpuContextData exact defaults");
    free_buffers(&buffers);
}

static void test_preflight_is_atomic(void)
{
    struct ntasi_agx_g14x_queue_backing_config config;
    struct ntasi_agx_g14x_queue_backing_buffers buffers;
    uint8_t *saved_ring_state;
    uint64_t saved_ring_state_dva;

    setup(&config, &buffers);
    saved_ring_state_dva = config.pipes[1].ring_state;
    config.pipes[1].ring_state = config.pipes[0].ring_state;
    check(ntasi_agx_g14x_queue_backing_init(&config, &buffers) ==
              NTASI_AGX_QUEUE_BACKING_ERR_OVERLAP,
          "overlapping DVA ranges rejected");
    check(buffers.queue_info[0].data[0] == 0xa5 &&
              buffers.ring_state[2].data[0] == 0xa5 &&
              buffers.notifier.data[0] == 0xa5 &&
              buffers.gpu_context.data[0] == 0xa5,
          "failed preflight mutates no output");
    config.pipes[1].ring_state = saved_ring_state_dva;
    saved_ring_state = buffers.ring_state[1].data;
    buffers.ring_state[1].data = buffers.ring_state[0].data;
    check(ntasi_agx_g14x_queue_backing_init(&config, &buffers) ==
              NTASI_AGX_QUEUE_BACKING_ERR_OVERLAP,
          "overlapping CPU output ranges rejected");
    buffers.ring_state[1].data = saved_ring_state;
    free_buffers(&buffers);
}

static void test_argument_guards(void)
{
    struct ntasi_agx_g14x_queue_backing_config config;
    struct ntasi_agx_g14x_queue_backing_buffers buffers;
    uint64_t saved;

    setup(&config, &buffers);
    config.ring_entry_count--;
    check(ntasi_agx_g14x_queue_backing_init(&config, &buffers) ==
              NTASI_AGX_QUEUE_BACKING_ERR_ARGUMENT,
          "noncanonical ring geometry rejected");
    config.ring_entry_count = NTASI_AGX_G14X_WQ_ENTRY_COUNT;
    saved = config.pipes[0].queue_info;
    config.pipes[0].queue_info = UINT64_MAX - 3;
    check(ntasi_agx_g14x_queue_backing_init(&config, &buffers) ==
              NTASI_AGX_QUEUE_BACKING_ERR_RANGE,
          "unaligned wrapping DVA rejected");
    config.pipes[0].queue_info = saved;
    buffers.notifier.size--;
    check(ntasi_agx_g14x_queue_backing_init(&config, &buffers) ==
              NTASI_AGX_QUEUE_BACKING_ERR_ARGUMENT,
          "short backing buffer rejected");
    free_buffers(&buffers);
}

static void test_g13_queue_info_layout(void)
{
    struct ntasi_agx_g14x_queue_backing_config config;
    struct ntasi_agx_g14x_queue_backing_buffers buffers;
    uint32_t pipe;

    setup(&config, &buffers);
    config.generation = NTASI_AGX_QUEUE_BACKING_G13;
    for (pipe = 0; pipe < NTASI_AGX_G14X_PIPE_COUNT; pipe++) {
        free(buffers.queue_info[pipe].data);
        buffers.queue_info[pipe].data = NULL;
        buffers.queue_info[pipe].size = 0;
        alloc_blob(&buffers.queue_info[pipe], NTASI_AGX_G13_QUEUE_INFO_SIZE);
    }
    check(ntasi_agx_g14x_queue_backing_init(&config, &buffers) ==
              NTASI_AGX_QUEUE_BACKING_OK,
          "initialize G13 queue backing with the 0xb8 QueueInfo");
    for (pipe = 0; pipe < NTASI_AGX_G14X_PIPE_COUNT; pipe++) {
        const uint8_t *info = buffers.queue_info[pipe].data;

        check(get_u64le(info + NTASI_AGX_G14X_QI_STATE) ==
                  config.pipes[pipe].ring_state &&
                  get_u64le(info + NTASI_AGX_G14X_QI_GPU_BUF) ==
                      config.pipes[pipe].gpu_buf &&
                  get_u32le(info + NTASI_AGX_G14X_QI_UUID) == config.queue_id,
              "G13 QueueInfo keeps the shared front half");
        check(get_u64le(info + NTASI_AGX_G13_QI_GPU_CONTEXT) ==
                  config.gpu_context,
              "G13 QueueInfo publishes gpu_context at 0xa4");
        check(get_u32le(info + 0x84) == 0u &&
                  get_u32le(info + 0xb4) == 0u,
              "G13-only QueueInfo fields are zero");
    }
    free_buffers(&buffers);
}

int main(void)
{
    test_golden_layout();
    test_g13_queue_info_layout();
    test_preflight_is_atomic();
    test_argument_guards();
    printf("agx-queue-backing: exact G14X QueueInfo/RingState/notifier/context layout passed\n");
    return 0;
}
