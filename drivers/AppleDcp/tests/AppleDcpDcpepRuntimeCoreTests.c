/* SPDX-License-Identifier: MIT */
/*
 * Bounded synchronous dcpep runtime, exercised against a fake ASC mailbox.
 *
 * The property under test is the one that decides whether the J414s DCP
 * takeover can work at all: DCP interleaves its OWN callbacks with the AP's
 * outstanding calls on endpoint 0x37. Asahi dispatches both from the same
 * RTKit thread (drivers/gpu/drm/apple/iomfb.c:330-344). A runtime that
 * treated an inbound callback as a protocol error would fail every A407/A408
 * that provokes one -- and D589 swap_complete, the only present-completion
 * signal this hardware has, IS one of those callbacks.
 *
 * The mailbox fixture is modelled on
 * drivers/AppleRtkit/tests/AppleRtkitRuntimeCoreTests.c.
 */
#include "../AppleDcpDcpepRuntimeCore.h"
#include "../AppleDcpIomfbCore.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MESSAGE_CAPACITY 64u
#define SHARED_BYTES 4096u

static void check(int condition, const char *what)
{
    if (!condition) {
        printf("apple-dcp-dcpep-runtime: FAIL: %s\n", what);
        exit(1);
    }
}

/* ---- Fake ASC mailbox ---- */

struct fake_mailbox {
    uint32_t cpu_control;
    struct ntasi_asc_message incoming[MESSAGE_CAPACITY];
    unsigned int incoming_count;
    unsigned int incoming_head;
    struct ntasi_asc_message outgoing[MESSAGE_CAPACITY];
    unsigned int outgoing_count;
    uint64_t pending_payload;
    uint8_t shared[4][SHARED_BYTES];
};

static void enqueue(struct fake_mailbox *fake, uint8_t endpoint,
                    uint64_t payload)
{
    /* The queue is an append log; recycle it once fully drained so a
     * long-running chatty-peer test cannot exhaust the fixed capacity. */
    if (fake->incoming_head == fake->incoming_count) {
        fake->incoming_head = 0;
        fake->incoming_count = 0;
    }
    check(fake->incoming_count < MESSAGE_CAPACITY, "incoming queue capacity");
    fake->incoming[fake->incoming_count++] = (struct ntasi_asc_message){
        .payload = payload,
        .endpoint = endpoint,
    };
}

static uint32_t fake_cpu_read32(void *opaque, uint32_t offset)
{
    struct fake_mailbox *fake = opaque;

    if (offset == NTASI_ASC_CPU_STATUS)
        return (fake->cpu_control & NTASI_ASC_CPU_CONTROL_START) != 0
                   ? NTASI_ASC_CPU_STATUS_RUNNING
                   : NTASI_ASC_CPU_STATUS_STOPPED;
    check(offset == NTASI_ASC_CPU_CONTROL, "CPU read offset");
    return fake->cpu_control;
}

static void fake_cpu_write32(void *opaque, uint32_t offset, uint32_t value)
{
    struct fake_mailbox *fake = opaque;

    check(offset == NTASI_ASC_CPU_CONTROL, "CPU-control write");
    fake->cpu_control = value;
}

static uint32_t fake_mailbox_read32(void *opaque, uint32_t offset)
{
    struct fake_mailbox *fake = opaque;

    if (offset == NTASI_ASC_MBOX_A2I_CONTROL)
        return 0;
    if (offset == NTASI_ASC_MBOX_I2A_CONTROL)
        return fake->incoming_head == fake->incoming_count
                   ? NTASI_ASC_MBOX_CONTROL_EMPTY
                   : 0;
    check(0, "32-bit MMIO offset");
    return 0;
}

static uint64_t fake_mailbox_read64(void *opaque, uint32_t offset)
{
    struct fake_mailbox *fake = opaque;
    struct ntasi_asc_message *message;

    check(fake->incoming_head < fake->incoming_count, "incoming message exists");
    message = &fake->incoming[fake->incoming_head];
    if (offset == NTASI_ASC_MBOX_I2A_RECV0)
        return message->payload;
    check(offset == NTASI_ASC_MBOX_I2A_RECV1, "receive endpoint offset");
    fake->incoming_head++;
    return message->endpoint;
}

static void fake_mailbox_write64(void *opaque, uint32_t offset, uint64_t value)
{
    struct fake_mailbox *fake = opaque;

    if (offset == NTASI_ASC_MBOX_A2I_SEND0) {
        fake->pending_payload = value;
        return;
    }
    check(offset == NTASI_ASC_MBOX_A2I_SEND1, "send endpoint offset");
    check(fake->outgoing_count < MESSAGE_CAPACITY, "outgoing queue capacity");
    fake->outgoing[fake->outgoing_count++] = (struct ntasi_asc_message){
        .payload = fake->pending_payload,
        .endpoint = (uint32_t)value,
    };
}

static void fake_barrier(void *opaque) { (void)opaque; }
static void fake_service(void *opaque) { (void)opaque; }

static const struct ntasi_asc_ops g_asc_ops = {
    .cpu_read32 = fake_cpu_read32,
    .cpu_write32 = fake_cpu_write32,
    .mailbox_read32 = fake_mailbox_read32,
    .mailbox_read64 = fake_mailbox_read64,
    .mailbox_write64 = fake_mailbox_write64,
    .dma_read_barrier = fake_barrier,
    .dma_write_barrier = fake_barrier,
    .service = fake_service,
};

static int fake_allocate(void *opaque, uint8_t endpoint, size_t size,
                         struct ntasi_rtkit_shared_buffer *buffer)
{
    struct fake_mailbox *fake = opaque;
    unsigned int index;

    check(size == SHARED_BYTES, "one-page RTKit system buffer requested");
    if (endpoint == NTASI_RTKIT_EP_CRASHLOG)
        index = 0;
    else if (endpoint == NTASI_RTKIT_EP_SYSLOG)
        index = 1;
    else if (endpoint == NTASI_RTKIT_EP_IOREPORT)
        index = 2;
    else
        index = 3;
    *buffer = (struct ntasi_rtkit_shared_buffer){
        .cpu_address = fake->shared[index],
        .device_address = UINT64_C(0x4000) + index * SHARED_BYTES,
        .size = sizeof(fake->shared[index]),
    };
    return 0;
}

static void fake_release(void *opaque, uint8_t endpoint,
                         struct ntasi_rtkit_shared_buffer *buffer)
{
    (void)opaque;
    (void)endpoint;
    (void)buffer;
}

static void fake_crashed(void *opaque,
                         const struct ntasi_rtkit_shared_buffer *crashlog)
{
    (void)opaque;
    (void)crashlog;
}

static const struct ntasi_rtkit_runtime_ops g_runtime_ops = {
    .allocate_shared = fake_allocate,
    .release_shared = fake_release,
    .crashed = fake_crashed,
};

static uint64_t typed(uint8_t type)
{
    return ntasi_rtkit_with_mgmt_type(0, type);
}

static void prepare_boot(struct fake_mailbox *fake)
{
    uint64_t hello = typed(NTASI_RTKIT_MGMT_HELLO) | NTASI_RTKIT_MIN_VERSION |
                     (uint64_t)NTASI_RTKIT_MAX_VERSION << 16;
    uint32_t endpoints = UINT32_C(1) << NTASI_RTKIT_EP_MGMT |
                         UINT32_C(1) << NTASI_RTKIT_EP_CRASHLOG |
                         UINT32_C(1) << NTASI_RTKIT_EP_SYSLOG |
                         UINT32_C(1) << NTASI_RTKIT_EP_OSLOG;

    enqueue(fake, NTASI_RTKIT_EP_MGMT, hello);
    /* Base 0 advertises the system endpoints; dcpep lives at 0x37, which is
     * bit 23 of the base-1 word (0x37 - 0x20). Without that second EPMAP the
     * runtime refuses to send to endpoint 0x37 at all. */
    enqueue(fake, NTASI_RTKIT_EP_MGMT, typed(NTASI_RTKIT_MGMT_EPMAP) | endpoints);
    enqueue(fake, NTASI_RTKIT_EP_MGMT,
            typed(NTASI_RTKIT_MGMT_EPMAP) |
                (UINT64_C(1) << (ASI_DCPEP_ENDPOINT - 0x20u)) |
                ((uint64_t)1 << NTASI_RTKIT_EPMAP_BASE_SHIFT) |
                NTASI_RTKIT_EPMAP_DONE);
    enqueue(fake, NTASI_RTKIT_EP_CRASHLOG, typed(1) | (UINT64_C(1) << 44));
    enqueue(fake, NTASI_RTKIT_EP_MGMT,
            typed(7) | (uint64_t)NTASI_RTKIT_POWER_ON);
    enqueue(fake, NTASI_RTKIT_EP_MGMT,
            typed(0x0b) | (uint64_t)NTASI_RTKIT_POWER_ON);
}

/* ---- Callback observer ---- */

struct observer {
    unsigned int calls;
    char tag[4];
    uint32_t swap_id;
    uint32_t in_len;
    int decline;
    uint8_t saw_zeroed_reply;
    struct fake_mailbox *fake;
    uint64_t now_us;
    uint32_t pump_count;
    uint32_t init_after_pumps;
    /* Chatty-peer simulation: every Nth pump enqueues an ignorable
     * endpoint-0x37 word (unmodelled context, non-ack), the traffic shape
     * that resets a progress-watchdog quiet counter forever. */
    uint32_t chatter_every_pumps;
    /* Nested-call exercise: when set, a D120 callback issues this runtime a
     * synchronous call from inside the handler (the boot_1 shape). */
    struct asi_dcp_dcpep_runtime *nested_runtime;
    uint32_t nested_calls;
    int nested_status;
    uint8_t nested_reply[4];
    /* When set, the nested call is issued in the true A373 wire shape --
     * in_len 0, out_len 0, output NULL (Asahi DCP_THUNK_VOID / m1n1
     * Call(void, ...)) -- the shape that hung the J414s bring-up when the
     * runtime rejected it as an argument error. */
    int nested_void;
    /* When set, every callback is forwarded to this REAL IOMFB client
     * instead of being observed -- the integration path the fake-ops client
     * tests cannot cover. */
    struct asi_dcp_iomfb_client *client;
};

static int observe(void *opaque, const char tag[4], const uint8_t *input,
                   uint32_t input_len, uint8_t *output, uint32_t output_len)
{
    struct observer *o = opaque;

    o->calls++;
    memcpy(o->tag, tag, 4);
    o->in_len = input_len;
    if (o->client != NULL) {
        return asi_dcp_iomfb_client_callback(o->client, tag, input,
                                             input_len, output,
                                             output_len) == ASI_DCP_IOMFB_OK
                   ? 0
                   : -1;
    }
    if (o->nested_runtime != NULL && memcmp(tag, "D120", 4) == 0) {
        /* boot_1: issue a nested AP call before this callback is
         * acknowledged, exactly as Asahi's dcpep_cb_boot_1 does
         * (iomfb_template.c:651-656) and m1n1's start_hardware_boot
         * (manager.py). */
        o->nested_calls++;
        if (o->nested_void) {
            /* A373 set_create_DFB as both references really send it:
             * void in, void out, no reply buffer. */
            o->nested_status = asi_dcp_dcpep_runtime_call(
                o->nested_runtime, "A373", NULL, 0, 0, NULL, 0);
        } else {
            o->nested_status = asi_dcp_dcpep_runtime_call(
                o->nested_runtime, "A373", NULL, 0, sizeof(o->nested_reply),
                o->nested_reply, sizeof(o->nested_reply));
        }
        if (output != NULL && output_len != 0 &&
            o->nested_status == ASI_DCP_DCPEP_RUNTIME_OK) {
            output[0] = 1; /* boot_1 replies true after the chain */
        }
        return o->nested_status == ASI_DCP_DCPEP_RUNTIME_OK ? 0 : -1;
    }
    if (memcmp(tag, ASI_DCPEP_CB_SWAP_COMPLETE_TAG, 4) == 0) {
        struct asi_dcpep_swap_complete sc;

        check(asi_dcpep_swap_complete_parse(input, input_len, &sc) ==
                  ASI_DCPEP_OK,
              "observer parses D589");
        o->swap_id = sc.swap_id;
    }
    if (output != NULL && output_len != 0) {
        uint32_t i;

        o->saw_zeroed_reply = 1;
        for (i = 0; i < output_len; i++) {
            if (output[i] != 0)
                o->saw_zeroed_reply = 0;
        }
    }
    return o->decline;
}

/* ---- Fixture ---- */

struct fixture {
    struct fake_mailbox fake;
    struct ntasi_asc_transport asc;
    struct ntasi_rtkit_runtime rtkit;
    struct asi_dcp_dcpep_runtime dcpep;
    struct observer observer;
    uint8_t *shmem;
    unsigned int outgoing_after_boot;
};

static int fixture_pump(void *opaque)
{
    struct observer *observer = opaque;

    observer->now_us += ASI_DCP_DCPEP_WAIT_INTERVAL_US;
    observer->pump_count++;
    if (observer->init_after_pumps != 0 &&
        observer->pump_count == observer->init_after_pumps) {
        enqueue(observer->fake, ASI_DCPEP_ENDPOINT,
                asi_dcpep_msg_init_complete());
    }
    if (observer->chatter_every_pumps != 0 &&
        observer->pump_count % observer->chatter_every_pumps == 0) {
        enqueue(observer->fake, ASI_DCPEP_ENDPOINT,
                asi_dcpep_msg(ASI_DCPEP_CTX_CMD, false, 0, 0));
    }
    return 0;
}

static uint64_t fixture_now_us(void *opaque)
{
    struct observer *observer = opaque;

    return observer->now_us;
}

static void fixture_prepare(struct fixture *f, int install_callback)
{
    struct asi_dcp_dcpep_runtime_ops ops;

    memset(f, 0, sizeof(*f));
    f->shmem = calloc(1, ASI_DCPEP_SHMEM_SIZE);
    check(f->shmem != NULL, "shmem allocated");

    memset(&ops, 0, sizeof(ops));
    ops.pump = fixture_pump;
    ops.callback = install_callback ? observe : NULL;
    ops.now_us = fixture_now_us;
    f->observer.fake = &f->fake;

    prepare_boot(&f->fake);
    check(ntasi_asc_init(&f->asc, &g_asc_ops, &f->fake, 64) == 0, "ASC init");
    check(ntasi_rtkit_runtime_init(&f->rtkit, &f->asc, &g_runtime_ops, &f->fake,
                                   256) == 0,
          "RTKit runtime init");
    check(ntasi_rtkit_runtime_boot(&f->rtkit) == 0, "RTKit boot");
    f->outgoing_after_boot = f->fake.outgoing_count;

    check(asi_dcp_dcpep_runtime_init(&f->dcpep, &f->rtkit, f->shmem,
                                     ASI_DCPEP_SHMEM_SIZE, UINT64_C(0x8000000),
                                     &ops, &f->observer) ==
              ASI_DCP_DCPEP_RUNTIME_OK,
          "dcpep runtime init");
}

static void fixture_start(struct fixture *f, int install_callback)
{
    uint64_t sent;
    uint64_t dva;
    uint8_t flag;

    fixture_prepare(f, install_callback);

    enqueue(&f->fake, ASI_DCPEP_ENDPOINT, asi_dcpep_msg_init_complete());
    check(asi_dcp_dcpep_runtime_initialize(&f->dcpep) ==
              ASI_DCP_DCPEP_RUNTIME_OK,
          "dcpep SetShmem/InitComplete handshake");
    check(f->dcpep.initialized == 1, "dcpep initialized");
    sent = f->fake.outgoing[f->outgoing_after_boot].payload;
    check(asi_dcpep_msg_set_shmem_parse(sent, &dva, &flag) == ASI_DCPEP_OK &&
              dva == UINT64_C(0x8000000) &&
              flag == ASI_DCPEP_SETSHMEM_FLAG_SET,
          "runtime installs the shared-memory DVA instead of querying it");
}

static void fixture_stop(struct fixture *f)
{
    asi_dcp_dcpep_runtime_stop(&f->dcpep);
    free(f->shmem);
    f->shmem = NULL;
}

struct input_builder_fixture {
    uint32_t calls;
    uint32_t observed_length;
};

static int build_pattern(void *opaque, uint8_t *input, uint32_t input_len)
{
    struct input_builder_fixture *builder = opaque;
    uint32_t index;

    builder->calls++;
    builder->observed_length = input_len;
    for (index = 0; index < input_len; index++)
        input[index] = (uint8_t)(index ^ 0x5Au);
    return 0;
}

static void test_inplace_input_builder(void)
{
    struct fixture f;
    struct input_builder_fixture builder = {0};
    uint8_t response[4];
    char tag[4];
    uint32_t in_len;
    uint32_t out_len;
    uint32_t index;
    uint8_t *channel;

    fixture_start(&f, 1);
    enqueue(&f.fake, ASI_DCPEP_ENDPOINT,
            asi_dcpep_msg(ASI_DCPEP_CTX_CMD, true, 0, 0));
    check(asi_dcp_dcpep_runtime_call_build(
              &f.dcpep, "A408", 0x1884u, sizeof(response), response,
              sizeof(response), build_pattern, &builder) ==
              ASI_DCP_DCPEP_RUNTIME_OK,
          "large input is built directly in the command channel");
    channel = f.shmem + ASI_DCPEP_CH_CMD_BASE;
    asi_dcpep_call_hdr_parse(channel, tag, &in_len, &out_len);
    check(memcmp(tag, "A408", 4) == 0 && in_len == 0x1884u &&
              out_len == sizeof(response),
          "in-place call publishes the exact header lengths");
    check(builder.calls == 1u && builder.observed_length == 0x1884u,
          "input builder runs exactly once with the full V13.5 size");
    for (index = 0; index < in_len; index++) {
        if (channel[ASI_DCPEP_CALL_HDR_SIZE + index] !=
            (uint8_t)(index ^ 0x5Au)) {
            check(0, "in-place builder bytes survive until command publish");
        }
    }
    fixture_stop(&f);
}

/*
 * Nested synchronous call from inside a callback handler: the D120 boot_1
 * shape.  While A401 is outstanding, DCP raises D120; the handler issues
 * A373 as a NESTED call, which must go out on the CB context, stacked in the
 * CMD buffer directly behind A401's packet (m1n1 manager.py:55-59 +
 * dcpep.py:62-75; Asahi iomfb.c:96-107, 159-197).  The nested ACK completes
 * the inner call first, then D120 is acknowledged, then A401's own ACK
 * completes the outer call, and the stacking cursor returns to zero.
 */
static void test_nested_call_from_callback(void);

/* Write a DCP->AP callback into a channel and return the Msg word that
 * announces it. */
static uint64_t place_callback(struct fixture *f, uint8_t ctx,
                               uint32_t channel_base, uint32_t off,
                               const char tag[4], const uint8_t *payload,
                               uint32_t in_len, uint32_t out_len)
{
    uint8_t hdr[ASI_DCPEP_CALL_HDR_SIZE];

    check(asi_dcpep_call_hdr_pack(tag, in_len, out_len, hdr) == ASI_DCPEP_OK,
          "place_callback: header");
    memcpy(f->shmem + channel_base + off, hdr, sizeof(hdr));
    if (in_len != 0 && payload != NULL) {
        memcpy(f->shmem + channel_base + off + ASI_DCPEP_CALL_HDR_SIZE, payload,
               in_len);
    }
    /* Dirty the reply region so the runtime's zero-fill is observable. */
    memset(f->shmem + channel_base + off + ASI_DCPEP_CALL_HDR_SIZE + in_len,
           0xA5, out_len);
    return asi_dcpep_msg(ctx, false, (uint16_t)off,
                         asi_dcpep_call_data_size(in_len, out_len));
}

/* ---- Tests ---- */

static void test_nested_call_from_callback(void)
{
    struct fixture f;
    uint8_t response[4];
    uint64_t cb_message;
    unsigned int base;
    char tag[4];
    uint32_t in_len;
    uint32_t out_len;
    uint8_t ctx;
    bool ack;
    uint16_t msg_off;
    uint32_t msg_len;

    fixture_start(&f, 1);
    f.observer.nested_runtime = &f.dcpep;

    /* D120 boot_1: no input, a 4-byte (padded bool) reply region.  The
     * nested A373's ACK arrives before the outer A401's ACK -- the strict
     * LIFO order DCP produces because A401's processing blocks on D120. */
    cb_message = place_callback(&f, ASI_DCPEP_CTX_CB, ASI_DCPEP_CH_CB_BASE,
                                0x40, "D120", NULL, 0, 4);
    enqueue(&f.fake, ASI_DCPEP_ENDPOINT, cb_message);
    enqueue(&f.fake, ASI_DCPEP_ENDPOINT,
            asi_dcpep_msg(ASI_DCPEP_CTX_CB, true, 0, 0));
    enqueue(&f.fake, ASI_DCPEP_ENDPOINT,
            asi_dcpep_msg(ASI_DCPEP_CTX_CMD, true, 0, 0));

    base = f.fake.outgoing_count;
    check(asi_dcp_dcpep_runtime_call(&f.dcpep, "A401", NULL, 0,
                                     sizeof(response), response,
                                     sizeof(response)) ==
              ASI_DCP_DCPEP_RUNTIME_OK,
          "outer call completes across a nested-call callback");
    check(f.observer.nested_calls == 1 &&
              f.observer.nested_status == ASI_DCP_DCPEP_RUNTIME_OK,
          "nested call ran once and succeeded");
    check(f.dcpep.call_pending == 0 && f.dcpep.in_callback == 0,
          "depth counters return to zero");
    check(f.dcpep.command_offset == 0,
          "stacking cursor restored after the outer call retires");

    /* Outgoing order: A401 Msg, nested A373 Msg, D120 ACK. */
    check(f.fake.outgoing_count == base + 3,
          "three mailbox messages: outer call, nested call, callback ack");
    check(asi_dcpep_msg_parse(f.fake.outgoing[base].payload, &ctx, &ack,
                              &msg_off, &msg_len) == ASI_DCPEP_OK &&
              ctx == ASI_DCPEP_CTX_CMD && !ack && msg_off == 0,
          "outer call uses CTX_CMD at offset 0");
    check(asi_dcpep_msg_parse(f.fake.outgoing[base + 1].payload, &ctx, &ack,
                              &msg_off, &msg_len) == ASI_DCPEP_OK &&
              ctx == ASI_DCPEP_CTX_CB && !ack && msg_off == 0x40,
          "nested call uses CTX_CB, stacked one stride behind the outer");
    check(f.fake.outgoing[base + 2].payload ==
              asi_dcpep_msg(ASI_DCPEP_CTX_CB, true, 0, 0),
          "D120 acknowledged only after the nested call completed");

    /* The nested packet really is in the CMD buffer at the stacked offset. */
    check(asi_dcpep_call_hdr_parse(f.shmem + ASI_DCPEP_CH_CMD_BASE + 0x40,
                                   tag, &in_len, &out_len) == ASI_DCPEP_OK &&
              memcmp(tag, "A373", 4) == 0 && in_len == 0 && out_len == 4,
          "nested A373 header written behind A401's packet");
    /* boot_1's reply region carries the true the handler wrote. */
    check(f.shmem[ASI_DCPEP_CH_CB_BASE + 0x40 + ASI_DCPEP_CALL_HDR_SIZE] ==
              1,
          "D120 reply is true after the nested chain");
    fixture_stop(&f);
}

/*
 * THE A373 REGRESSION.  set_create_DFB -- the FIRST call of the D120 boot
 * chain -- is a VOID-return call: both references send it with in_len 0,
 * out_len 0 and no buffer (Asahi DCP_THUNK_VOID pushes 0/0/NULL,
 * iomfb_internal.h:14-19; m1n1's `Call(void, "set_create_DFB")` builds an
 * empty out struct).  The runtime used to reject output == NULL outright,
 * so the nested A373 failed ERR_ARGUMENT before touching the mailbox; on
 * J414s hardware (2026-08-15) that read as "DCP never answers A373":
 * OpenStep=1, Boot1Step=1, OpenStatus=-222, and DeadlineHits=1 -- exactly
 * ONE abandoned call, the OUTER A401, because the nested call never entered
 * a wait at all (a genuine wire hang would have abandoned two).  This test
 * pins the fixed shape end to end: admission, the 12-byte header-only
 * packet, CTX_CB stacking, and completion by a bare ACK.
 */
static void test_nested_void_call_from_callback(void)
{
    struct fixture f;
    uint8_t response[4];
    uint64_t cb_message;
    unsigned int base;
    char tag[4];
    uint32_t in_len;
    uint32_t out_len;
    uint8_t ctx;
    bool ack;
    uint16_t msg_off;
    uint32_t msg_len;

    fixture_start(&f, 1);
    f.observer.nested_runtime = &f.dcpep;
    f.observer.nested_void = 1;

    cb_message = place_callback(&f, ASI_DCPEP_CTX_CB, ASI_DCPEP_CH_CB_BASE,
                                0x40, "D120", NULL, 0, 4);
    enqueue(&f.fake, ASI_DCPEP_ENDPOINT, cb_message);
    enqueue(&f.fake, ASI_DCPEP_ENDPOINT,
            asi_dcpep_msg(ASI_DCPEP_CTX_CB, true, 0, 0));
    enqueue(&f.fake, ASI_DCPEP_ENDPOINT,
            asi_dcpep_msg(ASI_DCPEP_CTX_CMD, true, 0, 0));

    base = f.fake.outgoing_count;
    check(asi_dcp_dcpep_runtime_call(&f.dcpep, "A401", NULL, 0,
                                     sizeof(response), response,
                                     sizeof(response)) ==
              ASI_DCP_DCPEP_RUNTIME_OK,
          "outer call completes across a nested VOID call");
    check(f.observer.nested_calls == 1 &&
              f.observer.nested_status == ASI_DCP_DCPEP_RUNTIME_OK,
          "void nested call is admitted and completes");
    check(f.dcpep.deadline_abandoned_calls == 0,
          "nothing was abandoned: the void call really reached the wire");
    check(f.fake.outgoing_count == base + 3,
          "outer call, nested void call, callback ack");
    check(asi_dcpep_msg_parse(f.fake.outgoing[base + 1].payload, &ctx, &ack,
                              &msg_off, &msg_len) == ASI_DCPEP_OK &&
              ctx == ASI_DCPEP_CTX_CB && !ack && msg_off == 0x40 &&
              msg_len == ASI_DCPEP_CALL_HDR_SIZE,
          "void call is a header-only packet on CTX_CB");
    check(asi_dcpep_call_hdr_parse(f.shmem + ASI_DCPEP_CH_CMD_BASE + 0x40,
                                   tag, &in_len, &out_len) == ASI_DCPEP_OK &&
              memcmp(tag, "A373", 4) == 0 && in_len == 0 && out_len == 0,
          "A373 header carries in_len 0 / out_len 0 like both references");
    check(f.dcpep.call_pending == 0 && f.dcpep.command_offset == 0,
          "void call retires cleanly");
    check(f.dcpep.callbacks_seen == 1 &&
              memcmp(f.dcpep.cb_tag_ring[0], "D120", 4) == 0,
          "callback tag ring records D120 in its arrival slot");
    fixture_stop(&f);
}

/* first_client_open (A456) is a top-level void/void call: the same contract
 * must hold at depth zero, and a missing buffer for a NONZERO reply length
 * must stay a caller error. */
static void test_top_level_void_call(void)
{
    struct fixture f;
    char tag[4];
    uint32_t in_len;
    uint32_t out_len;
    unsigned int base;

    fixture_start(&f, 1);
    enqueue(&f.fake, ASI_DCPEP_ENDPOINT,
            asi_dcpep_msg(ASI_DCPEP_CTX_CMD, true, 0, 0));
    base = f.fake.outgoing_count;
    check(asi_dcp_dcpep_runtime_call(&f.dcpep, "A456", NULL, 0, 0, NULL,
                                     0) == ASI_DCP_DCPEP_RUNTIME_OK,
          "top-level void call completes");
    check(f.fake.outgoing_count == base + 1, "void call sent one message");
    check(asi_dcpep_call_hdr_parse(f.shmem + ASI_DCPEP_CH_CMD_BASE, tag,
                                   &in_len, &out_len) == ASI_DCPEP_OK &&
              memcmp(tag, "A456", 4) == 0 && in_len == 0 && out_len == 0,
          "void header at channel origin");
    check(asi_dcp_dcpep_runtime_call(&f.dcpep, "A411", NULL, 0, 4, NULL,
                                     0) == ASI_DCP_DCPEP_RUNTIME_ERR_ARGUMENT,
          "NULL output with nonzero output_len stays rejected");
    fixture_stop(&f);
}

/* ---- Real-client integration: the entire IOMFB open chain ----
 *
 * The client's own host tests drive it against a FAKE ops.call that accepts
 * whatever argument shape it is given, which is exactly how the void-call
 * rejection slipped through: the client and the runtime were only ever
 * tested apart.  This test binds the REAL asi_dcp_iomfb_client to the REAL
 * dcpep runtime over the fake mailbox and walks the whole A401..A411 open,
 * including the nested D120 boot chain, so any future disagreement between
 * the two cores' calling conventions fails here instead of on hardware.
 */
static int integration_call(void *opaque, const char tag[4],
                            const void *input, uint32_t input_len,
                            uint32_t output_len, uint8_t *output,
                            size_t output_capacity)
{
    struct asi_dcp_dcpep_runtime *runtime = opaque;

    return asi_dcp_dcpep_runtime_call(runtime, tag, input, input_len,
                                      output_len, output,
                                      output_capacity) ==
                   ASI_DCP_DCPEP_RUNTIME_OK
               ? 0
               : -1;
}

static void test_iomfb_open_chain_against_real_runtime(void)
{
    struct fixture f;
    struct asi_dcp_iomfb_client client;
    struct asi_dcp_iomfb_ops ops;
    unsigned int base;
    unsigned int i;
    uint8_t ctx;
    bool ack;
    uint16_t msg_off;
    uint32_t msg_len;
    /* Expected outbound wire order (m1n1 manager.py start_hardware_boot +
     * experiments/dcp.py; Asahi iomfb_template.c boot_1..boot_done and
     * dcp_started..init_3). */
    static const struct {
        uint8_t ctx;
        uint8_t is_ack;
    } expect[12] = {
        {ASI_DCPEP_CTX_CMD, 0}, /* A401 start_signal */
        {ASI_DCPEP_CTX_CB, 0},  /* A373 set_create_DFB (void) */
        {ASI_DCPEP_CTX_CB, 0},  /* A445 create_default_fb */
        {ASI_DCPEP_CTX_CB, 0},  /* A029 setup_video_limits (void) */
        {ASI_DCPEP_CTX_CB, 0},  /* A466 flush_supportsPower (void out) */
        {ASI_DCPEP_CTX_CB, 0},  /* A000 late_init_signal */
        {ASI_DCPEP_CTX_CB, 0},  /* A463 setDisplayRefreshProperties */
        {ASI_DCPEP_CTX_CB, 1},  /* D120 ack, only after the chain */
        {ASI_DCPEP_CTX_CMD, 0}, /* A426 get_color_remap_mode */
        {ASI_DCPEP_CTX_CMD, 0}, /* A449 video_power_savings */
        {ASI_DCPEP_CTX_CMD, 0}, /* A456 first_client_open (void) */
        {ASI_DCPEP_CTX_CMD, 0}, /* A411 is_main_display */
    };

    fixture_start(&f, 1);
    memset(&ops, 0, sizeof(ops));
    ops.call = integration_call;
    check(asi_dcp_iomfb_client_init(&client, ASI_DCP_IOMFB_FW_V13_5, &ops,
                                    &f.dcpep, NULL, 0, 0, 0, false) ==
              ASI_DCP_IOMFB_OK,
          "real client initialises against the real runtime");
    f.observer.client = &client;

    /* Scripted DCP: A401 provokes D120 boot_1; each of the six nested boot
     * calls is acknowledged on CTX_CB; after the D120 ack the outer A401
     * completes, then the four remaining open-chain calls are acknowledged
     * on CTX_CMD.  Every reply region reads zero, which every step
     * accepts. */
    enqueue(&f.fake, ASI_DCPEP_ENDPOINT,
            place_callback(&f, ASI_DCPEP_CTX_CB, ASI_DCPEP_CH_CB_BASE, 0,
                           "D120", NULL, 0, 4));
    for (i = 0; i < 6; i++)
        enqueue(&f.fake, ASI_DCPEP_ENDPOINT,
                asi_dcpep_msg(ASI_DCPEP_CTX_CB, true, 0, 0));
    for (i = 0; i < 5; i++)
        enqueue(&f.fake, ASI_DCPEP_ENDPOINT,
                asi_dcpep_msg(ASI_DCPEP_CTX_CMD, true, 0, 0));

    base = f.fake.outgoing_count;
    check(asi_dcp_iomfb_client_open(&client) == ASI_DCP_IOMFB_OK,
          "the full A401..A411 open chain completes");
    check(client.open_complete == 1 &&
              client.open_step == ASI_DCP_IOMFB_STEP_DONE &&
              client.boot1_seen == 1 && client.boot1_step == 0 &&
              client.boot1_status == ASI_DCP_IOMFB_OK,
          "client records a clean open and a clean boot chain");
    check(f.dcpep.callbacks_seen == 1 && f.dcpep.callbacks_declined == 0,
          "exactly D120 was dispatched and it was not declined");
    check(f.dcpep.call_pending == 0 && f.dcpep.command_offset == 0 &&
              f.dcpep.deadline_abandoned_calls == 0,
          "runtime retires the whole chain cleanly");
    check(f.fake.outgoing_count == base + 12,
          "twelve mailbox words: eleven calls plus the D120 ack");
    for (i = 0; i < 12; i++) {
        check(asi_dcpep_msg_parse(f.fake.outgoing[base + i].payload, &ctx,
                                  &ack, &msg_off, &msg_len) ==
                      ASI_DCPEP_OK &&
                  ctx == expect[i].ctx && ack == (expect[i].is_ack != 0),
              "open-chain wire order matches the reference");
    }
    fixture_stop(&f);
}

/*
 * The headline case: a D589 swap-complete lands on the CB channel while an
 * A408 call is still waiting for its ACK. The call must still complete, the
 * callback must be delivered with its swap_id intact, and DCP must be
 * acknowledged on the context the callback arrived on.
 */
static void test_swap_complete_interleaved_with_call(void)
{
    struct fixture f;
    uint8_t payload[ASI_DCPEP_SWAP_COMPLETE_ASAHI_V13_3_INPUT_SIZE];
    uint8_t response[ASI_DCPEP_SWAP_SUBMIT_V13_5_OUTPUT_SIZE];
    uint8_t request[ASI_DCPEP_SWAP_SUBMIT_V13_5_INPUT_SIZE];
    uint64_t cb_message;
    unsigned int base;

    fixture_start(&f, 1);
    memset(request, 0, sizeof(request));
    memset(payload, 0, sizeof(payload));
    payload[0] = 0x2A; /* swap_id = 42, LE u32 at offset 0 */

    cb_message = place_callback(&f, ASI_DCPEP_CTX_CB, ASI_DCPEP_CH_CB_BASE,
                                0x80, ASI_DCPEP_CB_SWAP_COMPLETE_TAG, payload,
                                sizeof(payload), 0);
    enqueue(&f.fake, ASI_DCPEP_ENDPOINT, cb_message);
    enqueue(&f.fake, ASI_DCPEP_ENDPOINT,
            asi_dcpep_msg(ASI_DCPEP_CTX_CMD, true, 0, 0));

    base = f.fake.outgoing_count;
    check(asi_dcp_dcpep_runtime_call(&f.dcpep, "A408", request, sizeof(request),
                                     sizeof(response), response,
                                     sizeof(response)) ==
              ASI_DCP_DCPEP_RUNTIME_OK,
          "A408 completes despite an interleaved DCP callback");

    check(f.observer.calls == 1, "callback delivered exactly once");
    check(memcmp(f.observer.tag, ASI_DCPEP_CB_SWAP_COMPLETE_TAG, 4) == 0,
          "callback tag is D589");
    check(f.observer.swap_id == 42u, "D589 swap_id decoded from shared memory");
    check(f.observer.in_len == ASI_DCPEP_SWAP_COMPLETE_ASAHI_V13_3_INPUT_SIZE,
          "callback input length is the header's in_len");
    check(f.dcpep.callbacks_seen == 1 && f.dcpep.callbacks_declined == 0,
          "handled callback is counted, not declined");

    /* Outgoing during the call: the A408 Msg, then the callback ACK. */
    check(f.fake.outgoing_count == base + 2, "call emits two mailbox messages");
    check(f.fake.outgoing[base].endpoint == ASI_DCPEP_ENDPOINT,
          "A408 goes to endpoint 0x37");
    check(f.fake.outgoing[base + 1].payload ==
              asi_dcpep_msg(ASI_DCPEP_CTX_CB, true, 0, 0),
          "callback acknowledged with dcpep_msg(CB,0,0)|ACK");
    fixture_stop(&f);
}

/*
 * J414s currently exposes dcpep without a usable interrupt resource.  The
 * hardware trace that motivated the polling entry had A408's ACK arrive
 * first and D589 only later, after the synchronous call stopped servicing
 * endpoint 0x37.  Reproduce that ordering exactly: completing the AP call
 * must not be mistaken for completing the swap, and a later single-message
 * poll must dispatch and acknowledge the terminal callback.
 */
static void test_swap_complete_after_call_is_polled(void)
{
    struct fixture f;
    uint8_t payload[ASI_DCPEP_SWAP_COMPLETE_ASAHI_V13_3_INPUT_SIZE];
    uint8_t response[ASI_DCPEP_SWAP_SUBMIT_V13_5_OUTPUT_SIZE];
    uint8_t request[ASI_DCPEP_SWAP_SUBMIT_V13_5_INPUT_SIZE];
    unsigned int base;

    fixture_start(&f, 1);
    memset(request, 0, sizeof(request));
    memset(payload, 0, sizeof(payload));
    payload[0] = 0x0D; /* swap_id = 13, matching the held .296 trace. */

    enqueue(&f.fake, ASI_DCPEP_ENDPOINT,
            asi_dcpep_msg(ASI_DCPEP_CTX_CMD, true, 0, 0));
    check(asi_dcp_dcpep_runtime_call(&f.dcpep, "A408", request,
                                     sizeof(request), sizeof(response),
                                     response, sizeof(response)) ==
              ASI_DCP_DCPEP_RUNTIME_OK,
          "A408 ACK can precede its asynchronous D589");
    check(f.observer.calls == 0 && f.dcpep.callbacks_seen == 0,
          "A408 ACK alone does not fabricate swap completion");

    enqueue(&f.fake, ASI_DCPEP_ENDPOINT,
            place_callback(&f, ASI_DCPEP_CTX_CB, ASI_DCPEP_CH_CB_BASE,
                           0x100, ASI_DCPEP_CB_SWAP_COMPLETE_TAG, payload,
                           sizeof(payload), 0));
    base = f.fake.outgoing_count;
    check(asi_dcp_dcpep_runtime_poll(&f.dcpep) ==
              ASI_DCP_DCPEP_RUNTIME_OK,
          "poll dispatches D589 that arrived after A408 returned");
    check(f.observer.calls == 1 && f.observer.swap_id == 13u,
          "late D589 retains its exact swap id");
    check(f.dcpep.callbacks_seen == 1 && f.dcpep.callbacks_declined == 0,
          "late D589 is counted as one handled callback");
    check(f.fake.outgoing_count == base + 1 &&
              f.fake.outgoing[base].payload ==
                  asi_dcpep_msg(ASI_DCPEP_CTX_CB, true, 0, 0),
          "late D589 is acknowledged on its exact callback context");
    check(asi_dcp_dcpep_runtime_poll(&f.dcpep) ==
              ASI_DCP_DCPEP_RUNTIME_NO_MESSAGE,
          "empty polling pass is nonblocking");
    fixture_stop(&f);
}

/*
 * A callback whose tag this driver does not model is still acknowledged, with
 * its reply region zeroed. Asahi drops such a callback without acknowledging
 * (iomfb.c:271-274), which a bounded synchronous caller cannot survive: the
 * outstanding call would simply time out. The decline is counted so the
 * divergence stays visible.
 */
static void test_unmodelled_callback_is_still_acknowledged(void)
{
    struct fixture f;
    uint8_t response[4];
    uint8_t request[4] = {0};
    unsigned int base;

    fixture_start(&f, 1);
    f.observer.decline = -1;

    enqueue(&f.fake, ASI_DCPEP_ENDPOINT,
            place_callback(&f, ASI_DCPEP_CTX_CB, ASI_DCPEP_CH_CB_BASE, 0,
                           "D111", NULL, 0, 8));
    enqueue(&f.fake, ASI_DCPEP_ENDPOINT,
            asi_dcpep_msg(ASI_DCPEP_CTX_CMD, true, 0, 0));

    base = f.fake.outgoing_count;
    check(asi_dcp_dcpep_runtime_call(&f.dcpep, "A000", request, sizeof(request),
                                     sizeof(response), response,
                                     sizeof(response)) ==
              ASI_DCP_DCPEP_RUNTIME_OK,
          "call survives an unmodelled callback");
    check(f.dcpep.callbacks_declined == 1, "declined callback counted");
    check(memcmp(f.dcpep.last_declined_tag, "D111", 4) == 0,
          "first declined tag recorded");
    check(f.observer.saw_zeroed_reply == 1,
          "reply region is zeroed before the handler runs (Asahi iomfb.c:281-283)");
    check(f.fake.outgoing[base + 1].payload ==
              asi_dcpep_msg(ASI_DCPEP_CTX_CB, true, 0, 0),
          "unmodelled callback is acknowledged anyway");
    fixture_stop(&f);
}

/* With no handler installed at all, the runtime must still keep DCP moving. */
static void test_no_handler_still_acknowledges(void)
{
    struct fixture f;
    uint8_t response[4];
    uint8_t request[4] = {0};

    fixture_start(&f, 0);
    enqueue(&f.fake, ASI_DCPEP_ENDPOINT,
            place_callback(&f, ASI_DCPEP_CTX_CB, ASI_DCPEP_CH_CB_BASE, 0,
                           ASI_DCPEP_CB_SWAP_ABORT_TAG, NULL, 0, 0));
    enqueue(&f.fake, ASI_DCPEP_ENDPOINT,
            asi_dcpep_msg(ASI_DCPEP_CTX_CMD, true, 0, 0));
    check(asi_dcp_dcpep_runtime_call(&f.dcpep, "A000", request, sizeof(request),
                                     sizeof(response), response,
                                     sizeof(response)) ==
              ASI_DCP_DCPEP_RUNTIME_OK,
          "call survives a callback with no handler installed");
    check(f.dcpep.callbacks_seen == 1 && f.dcpep.callbacks_declined == 1,
          "callback counted as seen and declined");
    fixture_stop(&f);
}

/*
 * The OOBCMD/OOBCB wrinkle end to end: a callback announced with CTX==OOBCMD
 * is read from the OOBCB buffer and acknowledged back on OOBCMD.
 */
static void test_oob_callback_routing(void)
{
    struct fixture f;
    uint8_t response[4];
    uint8_t request[4] = {0};
    uint8_t payload[ASI_DCPEP_SWAP_ABORT_INPUT_SIZE] = {0x07, 0, 0, 0};
    unsigned int base;

    fixture_start(&f, 1);
    /* Deliberately poison the OOBCMD buffer at the same offset: if the
     * runtime read from OOBCMD instead of OOBCB it would see this tag. */
    check(asi_dcpep_call_hdr_pack("DBAD", 0, 0,
                                  f.shmem + ASI_DCPEP_CH_OOBCMD_BASE) ==
              ASI_DCPEP_OK,
          "poison OOBCMD buffer");

    enqueue(&f.fake, ASI_DCPEP_ENDPOINT,
            place_callback(&f, ASI_DCPEP_CTX_OOBCMD, ASI_DCPEP_CH_OOBCB_BASE, 0,
                           ASI_DCPEP_CB_SWAP_ABORT_TAG, payload,
                           sizeof(payload), 0));
    enqueue(&f.fake, ASI_DCPEP_ENDPOINT,
            asi_dcpep_msg(ASI_DCPEP_CTX_CMD, true, 0, 0));

    base = f.fake.outgoing_count;
    check(asi_dcp_dcpep_runtime_call(&f.dcpep, "A000", request, sizeof(request),
                                     sizeof(response), response,
                                     sizeof(response)) ==
              ASI_DCP_DCPEP_RUNTIME_OK,
          "call survives an OOB callback");
    check(memcmp(f.observer.tag, ASI_DCPEP_CB_SWAP_ABORT_TAG, 4) == 0,
          "OOBCMD callback was read from the OOBCB buffer");
    check(f.fake.outgoing[base + 1].payload ==
              asi_dcpep_msg(ASI_DCPEP_CTX_OOBCMD, true, 0, 0),
          "OOB callback acknowledged on OOBCMD, the context it arrived on");
    fixture_stop(&f);
}

/* A callback arriving before InitComplete must not abort the handshake. */
static void test_callback_before_init_complete(void)
{
    struct fake_mailbox fake;
    struct ntasi_asc_transport asc;
    struct ntasi_rtkit_runtime rtkit;
    struct asi_dcp_dcpep_runtime dcpep;
    struct observer observer;
    struct asi_dcp_dcpep_runtime_ops ops;
    uint8_t *shmem = calloc(1, ASI_DCPEP_SHMEM_SIZE);
    uint8_t hdr[ASI_DCPEP_CALL_HDR_SIZE];

    check(shmem != NULL, "shmem allocated");
    memset(&fake, 0, sizeof(fake));
    memset(&observer, 0, sizeof(observer));
    memset(&ops, 0, sizeof(ops));
    ops.pump = fixture_pump;
    ops.callback = observe;
    ops.now_us = fixture_now_us;
    observer.fake = &fake;

    prepare_boot(&fake);
    check(ntasi_asc_init(&asc, &g_asc_ops, &fake, 64) == 0, "ASC init");
    check(ntasi_rtkit_runtime_init(&rtkit, &asc, &g_runtime_ops, &fake, 256) == 0,
          "RTKit runtime init");
    check(ntasi_rtkit_runtime_boot(&rtkit) == 0, "RTKit boot");
    check(asi_dcp_dcpep_runtime_init(&dcpep, &rtkit, shmem, ASI_DCPEP_SHMEM_SIZE,
                                     UINT64_C(0x8000000), &ops, &observer) ==
              ASI_DCP_DCPEP_RUNTIME_OK,
          "dcpep runtime init");

    /* initialize() zeroes the shared region before sending SetShmem, so the
     * callback bytes have to be staged by the enqueue order, not written
     * ahead of time: place a header that survives the zero-fill by writing it
     * after init but before the handshake messages are drained. Simplest
     * faithful arrangement: an all-zero header is tag "\0\0\0\0" with
     * in_len/out_len 0, which is a legal frame the observer will decline. */
    memset(hdr, 0, sizeof(hdr));
    enqueue(&fake, ASI_DCPEP_ENDPOINT,
            asi_dcpep_msg(ASI_DCPEP_CTX_CB, false, 0, ASI_DCPEP_CALL_HDR_SIZE));
    enqueue(&fake, ASI_DCPEP_ENDPOINT, asi_dcpep_msg_init_complete());
    observer.decline = -1;

    check(asi_dcp_dcpep_runtime_initialize(&dcpep) ==
              ASI_DCP_DCPEP_RUNTIME_OK,
          "InitComplete still observed after an early callback");
    check(dcpep.initialized == 1, "runtime initialized");
    check(dcpep.callbacks_seen == 1, "early callback serviced");

    asi_dcp_dcpep_runtime_stop(&dcpep);
    free(shmem);
}

/* START_ENDPOINT is fire-and-forget.  A healthy DCP that publishes
 * InitComplete after 410 ms and 4100 empty polls must survive.  This is both
 * later than the former ~4 ms Windows budget and beyond its hard 4096-poll
 * cap, so restoring either old condition makes the test fail. */
static void test_delayed_init_complete_uses_elapsed_deadline(void)
{
    struct fixture f;

    fixture_prepare(&f, 0);
    f.observer.init_after_pumps = 4100u;

    check(asi_dcp_dcpep_runtime_initialize(&f.dcpep) ==
              ASI_DCP_DCPEP_RUNTIME_OK,
          "InitComplete later than the old four-millisecond budget succeeds");
    check(f.dcpep.initialized == 1, "delayed InitComplete initializes runtime");
    check(f.dcpep.init_elapsed_us == 410000u &&
              f.dcpep.init_elapsed_us > 4096u,
          "initialization is governed by measured elapsed time");
    check(f.observer.pump_count == 4100u,
          "fake endpoint became ready after 4100 bounded waits");
    fixture_stop(&f);
}

/* The larger readiness window must remain a hard bound.  Fake monotonic time
 * makes this deterministic and fast under both native and sanitizers. */
static void test_init_complete_timeout_is_bounded(void)
{
    struct fixture f;

    fixture_prepare(&f, 0);
    check(asi_dcp_dcpep_runtime_initialize(&f.dcpep) ==
              ASI_DCP_DCPEP_RUNTIME_ERR_TIMEOUT,
          "missing InitComplete reaches the elapsed-time deadline");
    check(f.dcpep.initialized == 0, "timeout does not publish initialized");
    check(f.dcpep.init_elapsed_us == ASI_DCP_DCPEP_INIT_TIMEOUT_US,
          "timeout records the exact 500-ms budget");
    check(f.observer.pump_count ==
              ASI_DCP_DCPEP_INIT_TIMEOUT_US /
                  ASI_DCP_DCPEP_WAIT_INTERVAL_US,
          "timeout performs only the bounded number of waits");
    fixture_stop(&f);
}

/* START_ENDPOINT is asynchronous.  A non-Msg word before the fresh
 * InitComplete belongs to no callback channel and must exercise the governing
 * ignore-and-log rule rather than being misparsed as a callback. */
static void test_unrecognised_init_word_is_ignored_and_recorded(void)
{
    struct fixture f;
    uint64_t stale_set_shmem = asi_dcpep_msg_set_shmem(UINT64_C(0x12340000));

    fixture_prepare(&f, 0);
    enqueue(&f.fake, ASI_DCPEP_ENDPOINT, stale_set_shmem);
    enqueue(&f.fake, ASI_DCPEP_ENDPOINT, asi_dcpep_msg_init_complete());

    check(asi_dcp_dcpep_runtime_initialize(&f.dcpep) ==
              ASI_DCP_DCPEP_RUNTIME_OK,
          "unrecognised pre-init word does not abort InitComplete");
    check(f.dcpep.init_core_status == ASI_DCP_DCPEP_RUNTIME_OK,
          "successful init records exact core status");
    check(f.dcpep.init_message_count == 2 &&
              f.dcpep.init_ignored_messages == 1,
          "pre-init transcript counts one ignored word and InitComplete");
    check(f.dcpep.init_first_payload == stale_set_shmem &&
              f.dcpep.init_last_payload == asi_dcpep_msg_init_complete(),
          "pre-init transcript retains exact first and last payloads");
    check(f.dcpep.init_shmem_dva == UINT64_C(0x8000000) &&
              f.dcpep.init_set_shmem_payload ==
                  asi_dcpep_msg_set_shmem(UINT64_C(0x8000000)),
          "transcript retains the exact DVA and outgoing SetShmem word");
    fixture_stop(&f);
}

/* A stale ACK cannot answer any AP call before initialization because no call
 * exists yet.  Ignore it visibly and keep waiting for the fresh epoch. */
static void test_stale_ack_before_init_is_ignored(void)
{
    struct fixture f;
    uint64_t stale_ack = asi_dcpep_msg(ASI_DCPEP_CTX_CMD, true, 0, 0);

    fixture_prepare(&f, 0);
    enqueue(&f.fake, ASI_DCPEP_ENDPOINT, stale_ack);
    enqueue(&f.fake, ASI_DCPEP_ENDPOINT, asi_dcpep_msg_init_complete());

    check(asi_dcp_dcpep_runtime_initialize(&f.dcpep) ==
              ASI_DCP_DCPEP_RUNTIME_OK,
          "stale pre-init ACK does not abort InitComplete");
    check(f.dcpep.init_ignored_messages == 1 &&
              f.dcpep.init_first_payload == stale_ack,
          "stale ACK is counted and captured exactly");
    fixture_stop(&f);
}

/* An unmodelled non-ACK context names no callback channel.  Match dcpep.py's
 * warn-and-ignore behavior instead of converting it into a protocol failure. */
static void test_unmodelled_context_before_init_is_ignored(void)
{
    struct fixture f;
    uint64_t unknown = asi_dcpep_msg(ASI_DCPEP_CTX_CMD, false, 0, 0);

    fixture_prepare(&f, 0);
    enqueue(&f.fake, ASI_DCPEP_ENDPOINT, unknown);
    enqueue(&f.fake, ASI_DCPEP_ENDPOINT, asi_dcpep_msg_init_complete());

    check(asi_dcp_dcpep_runtime_initialize(&f.dcpep) ==
              ASI_DCP_DCPEP_RUNTIME_OK,
          "unmodelled pre-init context does not abort InitComplete");
    check(f.dcpep.init_ignored_messages == 1 &&
              f.dcpep.init_first_payload == unknown,
          "unmodelled context is counted and captured exactly");
    fixture_stop(&f);
}

/* A recognised Msg that contradicts its callback frame remains fatal.  Its
 * exact wire word and core failure survive stop for durable telemetry. */
static void test_malformed_callback_before_init_is_fatal_and_recorded(void)
{
    struct fixture f;
    uint64_t malformed =
        asi_dcpep_msg(ASI_DCPEP_CTX_CB, false, 0, 4);

    fixture_prepare(&f, 1);
    enqueue(&f.fake, ASI_DCPEP_ENDPOINT, malformed);

    check(asi_dcp_dcpep_runtime_initialize(&f.dcpep) ==
              ASI_DCP_DCPEP_RUNTIME_ERR_RANGE,
          "recognised malformed pre-init callback remains fatal");
    check(f.dcpep.init_core_status == ASI_DCP_DCPEP_RUNTIME_ERR_RANGE &&
              f.dcpep.init_message_count == 1 &&
              f.dcpep.init_ignored_messages == 0,
          "malformed callback records its exact failure class");
    check(f.dcpep.init_first_payload == malformed &&
              f.dcpep.init_last_payload == malformed,
          "malformed callback wire word is retained");
    asi_dcp_dcpep_runtime_stop(&f.dcpep);
    check(f.dcpep.init_first_payload == malformed &&
              f.dcpep.init_core_status == ASI_DCP_DCPEP_RUNTIME_ERR_RANGE,
          "failed transcript survives runtime stop");
    free(f.shmem);
    f.shmem = NULL;
}

/* A malformed callback frame is a protocol error, not something to ack. */
static void test_malformed_callback_fails_the_call(void)
{
    struct fixture f;
    uint8_t response[4];
    uint8_t request[4] = {0};

    fixture_start(&f, 1);
    /* LEN shorter than the mandatory 12-byte header. */
    enqueue(&f.fake, ASI_DCPEP_ENDPOINT,
            asi_dcpep_msg(ASI_DCPEP_CTX_CB, false, 0, 4));
    check(asi_dcp_dcpep_runtime_call(&f.dcpep, "A000", request, sizeof(request),
                                     sizeof(response), response,
                                     sizeof(response)) ==
              ASI_DCP_DCPEP_RUNTIME_ERR_RANGE,
          "a truncated callback frame fails the call rather than being acked");
    check(f.dcpep.call_pending == 0, "failed call clears the pending flag");
    fixture_stop(&f);
}

/*
 * Governing rule, second instance: a message from an endpoint this runtime
 * does not model must not fail the outstanding call. Before the rule was
 * written down this was ERR_PROTOCOL -- the same allowlist-by-assumption
 * shape as the interleaved-callback bug, just on a different axis.
 */
static void test_foreign_endpoint_is_ignored_not_fatal(void)
{
    struct fixture f;
    uint8_t response[4];
    uint8_t request[4] = {0};

    fixture_start(&f, 1);
    /* Endpoint 0x2a (dptx-port) is a real DCP endpoint this runtime does not
     * consume; the fixture installs no other_application handler. */
    enqueue(&f.fake, 0x2a, UINT64_C(0xDEADBEEF));
    enqueue(&f.fake, ASI_DCPEP_ENDPOINT,
            asi_dcpep_msg(ASI_DCPEP_CTX_CMD, true, 0, 0));

    check(asi_dcp_dcpep_runtime_call(&f.dcpep, "A000", request, sizeof(request),
                                     sizeof(response), response,
                                     sizeof(response)) ==
              ASI_DCP_DCPEP_RUNTIME_OK,
          "a foreign endpoint's message does not fail the dcpep call");
    check(f.dcpep.foreign_messages == 1, "foreign message counted");
    check(f.dcpep.first_foreign_endpoint == 0x2a,
          "first foreign endpoint recorded");
    fixture_stop(&f);
}

/* Same governing rule on an established call: an unmodelled context is not a
 * channel we may read, but it also must not poison the outstanding command. */
static void test_unmodelled_context_during_call_is_ignored(void)
{
    struct fixture f;
    uint8_t response[4];
    uint8_t request[4] = {0};
    uint64_t unknown = asi_dcpep_msg(ASI_DCPEP_CTX_CMD, false, 0, 0);

    fixture_start(&f, 1);
    enqueue(&f.fake, ASI_DCPEP_ENDPOINT, unknown);
    enqueue(&f.fake, ASI_DCPEP_ENDPOINT,
            asi_dcpep_msg(ASI_DCPEP_CTX_CMD, true, 0, 0));

    check(asi_dcp_dcpep_runtime_call(&f.dcpep, "A000", request, sizeof(request),
                                     sizeof(response), response,
                                     sizeof(response)) ==
              ASI_DCP_DCPEP_RUNTIME_OK,
          "unmodelled context does not poison the outstanding call");
    check(f.dcpep.unrecognised_messages == 1 &&
              f.dcpep.first_unrecognised_payload == unknown,
          "unmodelled context is counted with its exact payload");
    fixture_stop(&f);
}

#if AGXW_ENABLE_IOMFB_CLIENT
/*
 * THE BOOT-HANG REGRESSION.  A peer that never quite goes silent resets the
 * IOMFB progress-watchdog quiet counter forever, and each poll's "100 us"
 * pump really lasts a full scheduler tick on Windows, so the poll-count
 * budgets compounded into hours of PnP-blocking sleep on hardware (driver
 * 0.1.321: knob=1 never finished booting, all CPUs idle).  The absolute
 * wall-clock deadline is the fix: armed once for the whole bring-up, checked
 * on every wait iteration, message or silence, so NOTHING the peer sends or
 * withholds can extend the chain past it.
 */
static void test_call_deadline_walls_off_chatty_peer(void)
{
    struct fixture f;
    uint8_t response[4];
    uint64_t armed_deadline;

    fixture_start(&f, 1);
    f.observer.chatter_every_pumps = 1; /* never a quiet stretch */
    f.dcpep.call_quiet_poll_limit = 100; /* IOMFB-style progress watchdog */
    armed_deadline = f.observer.now_us + 1500u;
    f.dcpep.call_deadline_us = armed_deadline;

    check(asi_dcp_dcpep_runtime_call(&f.dcpep, "A401", NULL, 0,
                                     sizeof(response), response,
                                     sizeof(response)) ==
              ASI_DCP_DCPEP_RUNTIME_ERR_TIMEOUT,
          "deadline expires a call the chatty peer would keep alive");
    check(f.observer.now_us <= armed_deadline + ASI_DCP_DCPEP_WAIT_INTERVAL_US,
          "the wall clock, not any poll count, ended the wait");
    check(f.dcpep.deadline_abandoned_calls == 1,
          "deadline abandonment is counted");
    check(f.dcpep.channel_dirty == 1 && f.dcpep.call_pending == 0,
          "abandoned un-ACKed packet marks the channel dirty");

    /* A late ACK of the abandoned packet must never complete a NEWER call
     * with the wrong output: the dirty channel refuses new calls... */
    f.dcpep.call_deadline_us = 0;
    check(asi_dcp_dcpep_runtime_call(&f.dcpep, "A407", NULL, 0,
                                     sizeof(response), response,
                                     sizeof(response)) ==
              ASI_DCP_DCPEP_RUNTIME_ERR_STATE,
          "dirty channel refuses new calls for the rest of the epoch");
    /* ...while inbound servicing continues, so DCP is never left waiting on
     * an un-ACKed callback (the fail-inert contract). */
    {
        unsigned int base = f.fake.outgoing_count;
        uint64_t cb_word = place_callback(&f, ASI_DCPEP_CTX_CB,
                                          ASI_DCPEP_CH_CB_BASE, 0, "D209",
                                          NULL, 0, 8);

        check(asi_dcp_dcpep_runtime_dispatch(&f.dcpep, cb_word) ==
                  ASI_DCP_DCPEP_RUNTIME_OK,
              "callbacks are still serviced after the deadline abandonment");
        check(f.fake.outgoing_count == base + 1 &&
                  f.fake.outgoing[base].payload ==
                      asi_dcpep_msg(ASI_DCPEP_CTX_CB, true, 0, 0),
              "the serviced callback is acknowledged");
    }
    fixture_stop(&f);
}

/*
 * Knob=0 (IBOOT) semantics pin: without the quiet-poll override, the wait
 * keeps its original ABSOLUTE budget -- rtkit->poll_limit loop iterations
 * total, messages included, no reset, no 50x ceiling.  The proven A407/A408
 * path must not get slower or flakier because IOMFB grew a progress
 * watchdog: before this pin, the chatty peer below stretched the 256-poll
 * budget to 12800 iterations.
 */
static void test_default_budget_is_not_extended_by_traffic(void)
{
    struct fixture f;
    uint8_t response[4];

    fixture_start(&f, 1);
    f.observer.chatter_every_pumps = 1;

    check(asi_dcp_dcpep_runtime_call(&f.dcpep, "A407", NULL, 0,
                                     sizeof(response), response,
                                     sizeof(response)) ==
              ASI_DCP_DCPEP_RUNTIME_ERR_TIMEOUT,
          "an unanswered default call still times out under traffic");
    check(f.observer.pump_count <= 256,
          "traffic does not extend the absolute default budget");
    check(f.dcpep.channel_dirty == 0 && f.dcpep.deadline_abandoned_calls == 0,
          "a plain poll-budget timeout does not poison the channel");
    check(f.dcpep.call_pending == 0, "failed call retires its slot");
    fixture_stop(&f);
}

/* With the override armed but no deadline, the 50x absolute ceiling is what
 * guarantees termination against a peer that never stops talking. */
static void test_override_ceiling_terminates_chatty_call(void)
{
    struct fixture f;
    uint8_t response[4];

    fixture_start(&f, 1);
    f.observer.chatter_every_pumps = 1;
    f.dcpep.call_quiet_poll_limit = 4; /* ceiling = 4 * 50 iterations */

    check(asi_dcp_dcpep_runtime_call(&f.dcpep, "A401", NULL, 0,
                                     sizeof(response), response,
                                     sizeof(response)) ==
              ASI_DCP_DCPEP_RUNTIME_ERR_TIMEOUT,
          "ceiling times out a call the quiet counter never would");
    check(f.observer.pump_count <= 101,
          "ceiling bounds total iterations at quiet_limit * 50");
    check(f.dcpep.channel_dirty == 0,
          "the ceiling is not a deadline abandonment");
    fixture_stop(&f);
}

/* The dispatch entry: one already-received word, serviced while no call is
 * outstanding -- what the platform's shared iboot pump feeds it. */
static void test_dispatch_services_word_without_call(void)
{
    struct fixture f;
    uint64_t cb_word;
    unsigned int base;

    fixture_start(&f, 1);
    cb_word = place_callback(&f, ASI_DCPEP_CTX_CB, ASI_DCPEP_CH_CB_BASE,
                             0x40, "D576", NULL, 0, 0);
    base = f.fake.outgoing_count;
    check(asi_dcp_dcpep_runtime_dispatch(&f.dcpep, cb_word) ==
              ASI_DCP_DCPEP_RUNTIME_OK,
          "dispatch services a hotplug-class callback");
    check(f.observer.calls == 1 && memcmp(f.observer.tag, "D576", 4) == 0,
          "dispatch delivered the callback to the handler");
    check(memcmp(f.dcpep.cb_tag_ring[0], "D576", 4) == 0,
          "the tag ring records the dispatched callback");
    check(f.fake.outgoing_count == base + 1 &&
              f.fake.outgoing[base].payload ==
                  asi_dcpep_msg(ASI_DCPEP_CTX_CB, true, 0, 0),
          "dispatch acknowledged on the arrival context");
    /* A stale ACK names no outstanding packet: ignore-and-log, never
     * complete anything with it. */
    check(asi_dcp_dcpep_runtime_dispatch(
              &f.dcpep, asi_dcpep_msg(ASI_DCPEP_CTX_CMD, true, 0, 0)) ==
              ASI_DCP_DCPEP_RUNTIME_OK,
          "a stale ACK through dispatch is ignorable");
    check(f.dcpep.unrecognised_messages == 1,
          "the ignored stale ACK is counted");
    fixture_stop(&f);
}
#endif /* AGXW_ENABLE_IOMFB_CLIENT */

/* ---- Asynchronous push/service: Asahi's model ----
 *
 * The point of these is that push() returns BEFORE the ACK exists. A blocking
 * call cannot express that, and blocking is what costs a present 40 ms on
 * hardware (swap_start 9.4 ms + A408 15.2 ms + D589 15.4 ms, all serialised,
 * with the CPU idle throughout).
 */
struct async_probe {
    int calls;
    int status;
    uint32_t output_len;
    uint32_t first_word;
};

static void async_done(void *cookie, int status, const uint8_t *output,
                       uint32_t output_len)
{
    struct async_probe *probe = cookie;

    probe->calls++;
    probe->status = status;
    probe->output_len = output_len;
    probe->first_word = 0;
    if (output != NULL && output_len >= 4)
        memcpy(&probe->first_word, output, 4);
}

struct async_chain {
    struct asi_dcp_dcpep_runtime *runtime;
    struct async_probe a407;
    struct async_probe a408;
    uint8_t a408_output[4];
    int a408_push_status;
};

static void async_chain_a408_done(void *cookie, int status,
                                  const uint8_t *output,
                                  uint32_t output_len)
{
    struct async_chain *chain = cookie;

    async_done(&chain->a408, status, output, output_len);
}

static void async_chain_a407_done(void *cookie, int status,
                                  const uint8_t *output,
                                  uint32_t output_len)
{
    struct async_chain *chain = cookie;

    async_done(&chain->a407, status, output, output_len);
    chain->a408_push_status = asi_dcp_dcpep_runtime_push(
        chain->runtime, "A408", 0, 4, chain->a408_output,
        sizeof(chain->a408_output), NULL, NULL,
        async_chain_a408_done, chain);
}

static void test_async_push_returns_before_ack(void)
{
    struct fixture f;
    struct async_probe probe = {0};
    uint8_t out[4] = {0};
    unsigned int base;

    fixture_start(&f, 1);
    base = f.fake.outgoing_count;

    /* No ACK is enqueued yet: a blocking call would spin here. */
    check(asi_dcp_dcpep_runtime_push(&f.dcpep, "A408", 0, 4, out, sizeof(out),
                                     NULL, NULL, async_done, &probe) ==
              ASI_DCP_DCPEP_RUNTIME_OK,
          "push accepted with no ACK available");
    check(f.fake.outgoing_count == base + 1, "push sent exactly one message");
    check(probe.calls == 0, "push did not complete inline");
    check(asi_dcp_dcpep_runtime_outstanding(&f.dcpep) == 1u,
          "one call outstanding after push");

    /* Servicing an empty mailbox must not invent a completion. */
    check(asi_dcp_dcpep_runtime_service(&f.dcpep) ==
              ASI_DCP_DCPEP_RUNTIME_NO_MESSAGE,
          "service reports an empty mailbox");
    check(probe.calls == 0, "empty service did not complete the call");

    /* Now the reply lands. */
    memcpy(f.shmem + asi_dcpep_call_out_off(ASI_DCPEP_CH_CMD_BASE, 0),
           "\xef\xbe\xad\xde", 4);
    enqueue(&f.fake, ASI_DCPEP_ENDPOINT,
            asi_dcpep_msg(ASI_DCPEP_CTX_CMD, true, 0, 0));
    check(asi_dcp_dcpep_runtime_service(&f.dcpep) ==
              ASI_DCP_DCPEP_RUNTIME_OK,
          "service consumed the ACK");
    check(probe.calls == 1 && probe.status == ASI_DCP_DCPEP_RUNTIME_OK,
          "completion ran exactly once, successfully");
    check(probe.output_len == 4 && probe.first_word == 0xdeadbeefu,
          "completion received the reply bytes");
    check(asi_dcp_dcpep_runtime_outstanding(&f.dcpep) == 0u,
          "no calls outstanding after completion");
    fixture_stop(&f);
}

static void test_async_independent_top_level_overlap_is_refused(void)
{
    struct fixture f;
    struct async_probe outer = {0};
    struct async_probe inner = {0};
    uint8_t out_a[4] = {0};
    uint8_t out_b[4] = {0};

    fixture_start(&f, 1);
    check(asi_dcp_dcpep_runtime_push(&f.dcpep, "A401", 0, 4, out_a,
                                     sizeof(out_a), NULL, NULL, async_done,
                                     &outer) == ASI_DCP_DCPEP_RUNTIME_OK,
          "outer push accepted");
    check(asi_dcp_dcpep_runtime_push(&f.dcpep, "A402", 0, 4, out_b,
                                     sizeof(out_b), NULL, NULL, async_done,
                                     &inner) ==
              ASI_DCP_DCPEP_RUNTIME_ERR_STATE,
          "second independent CTX=CMD push is refused");
    check(asi_dcp_dcpep_runtime_outstanding(&f.dcpep) == 1u,
          "refused overlap does not alter command ownership");

    enqueue(&f.fake, ASI_DCPEP_ENDPOINT,
            asi_dcpep_msg(ASI_DCPEP_CTX_CMD, true, 0, 0));
    check(asi_dcp_dcpep_runtime_service(&f.dcpep) ==
              ASI_DCP_DCPEP_RUNTIME_OK, "owned ACK serviced");
    check(outer.calls == 1 && inner.calls == 0,
          "only the admitted owner completed");
    check(asi_dcp_dcpep_runtime_outstanding(&f.dcpep) == 0u,
          "command owner released");
    fixture_stop(&f);
}

static void test_a407_ack_continuation_may_push_a408(void)
{
    struct fixture f;
    struct async_chain chain;
    uint8_t a407_output[4] = {0};

    memset(&chain, 0, sizeof(chain));
    fixture_start(&f, 1);
    chain.runtime = &f.dcpep;
    check(asi_dcp_dcpep_runtime_push(
              &f.dcpep, "A407", 0, 4, a407_output,
              sizeof(a407_output), NULL, NULL,
              async_chain_a407_done, &chain) ==
              ASI_DCP_DCPEP_RUNTIME_OK,
          "A407 chain starts");
    enqueue(&f.fake, ASI_DCPEP_ENDPOINT,
            asi_dcpep_msg(ASI_DCPEP_CTX_CMD, true, 0, 0));
    check(asi_dcp_dcpep_runtime_service(&f.dcpep) ==
              ASI_DCP_DCPEP_RUNTIME_OK,
          "A407 ACK runs its continuation");
    check(chain.a407.calls == 1 &&
              chain.a408_push_status == ASI_DCP_DCPEP_RUNTIME_OK &&
              asi_dcp_dcpep_runtime_outstanding(&f.dcpep) == 1u,
          "A407 slot is popped before its A408 continuation pushes");
    enqueue(&f.fake, ASI_DCPEP_ENDPOINT,
            asi_dcpep_msg(ASI_DCPEP_CTX_CMD, true, 0, 0));
    check(asi_dcp_dcpep_runtime_service(&f.dcpep) ==
              ASI_DCP_DCPEP_RUNTIME_OK && chain.a408.calls == 1,
          "A408 continuation completes exactly once");
    check(asi_dcp_dcpep_runtime_outstanding(&f.dcpep) == 0u,
          "A407 to A408 chain releases command ownership");
    fixture_stop(&f);
}

static void test_async_stale_ack_completes_nothing(void)
{
    struct fixture f;

    fixture_start(&f, 1);
    /* An ACK with nothing pushed belongs to a prior epoch or to a blocking
     * call consuming its own ACKs. Completing it would run a stale callback. */
    enqueue(&f.fake, ASI_DCPEP_ENDPOINT,
            asi_dcpep_msg(ASI_DCPEP_CTX_CMD, true, 0, 0));
    check(asi_dcp_dcpep_runtime_service(&f.dcpep) ==
              ASI_DCP_DCPEP_RUNTIME_OK,
          "stale ACK is consumed without error");
    check(asi_dcp_dcpep_runtime_outstanding(&f.dcpep) == 0u,
          "stale ACK did not disturb the stack");
    fixture_stop(&f);
}

/* Boot A407/A408 must survive the steady-state timeout, stay bounded
 * even if the caller clears the override, and leave later pushes alone. */
static void test_boot_push_deadline(void)
{
    struct fixture f;
    struct async_probe probe = {0};
    uint8_t out[4] = {0};
    uint64_t deadline;

    fixture_start(&f, 1);
    deadline = f.observer.now_us + UINT64_C(2500000);
    f.dcpep.call_deadline_us = deadline;
    check(asi_dcp_dcpep_runtime_push(
              &f.dcpep, "A407", 0, 4, out, sizeof(out), NULL, NULL,
              async_done, &probe) == ASI_DCP_DCPEP_RUNTIME_OK,
          "boot push accepted");
    f.dcpep.call_deadline_us = 0;
    f.observer.now_us += ASI_DCP_DCPEP_ASYNC_TIMEOUT_US;
    check(asi_dcp_dcpep_runtime_service(&f.dcpep) ==
              ASI_DCP_DCPEP_RUNTIME_NO_MESSAGE &&
              asi_dcp_dcpep_runtime_async_deadline_us(&f.dcpep) == deadline,
          "boot command still pending after 500 ms");
    f.observer.now_us = deadline;
    check(asi_dcp_dcpep_runtime_service(&f.dcpep) ==
              ASI_DCP_DCPEP_RUNTIME_ERR_TIMEOUT,
          "boot command stops at its absolute deadline");
    (void)asi_dcp_dcpep_runtime_fail_pending(
        &f.dcpep, ASI_DCP_DCPEP_RUNTIME_ERR_TIMEOUT);
    fixture_stop(&f);
}

static void test_async_deadline_terminalizes_exact_owner(void)
{
    struct fixture f;
    struct async_probe probe = {0};
    uint8_t out[4] = {0};
    uint64_t deadline;

    fixture_start(&f, 1);
    check(asi_dcp_dcpep_runtime_push(
              &f.dcpep, "A408", 0, 4, out, sizeof(out), NULL, NULL,
              async_done, &probe) == ASI_DCP_DCPEP_RUNTIME_OK,
          "deadline test push accepted");
    deadline = asi_dcp_dcpep_runtime_async_deadline_us(&f.dcpep);
    check(deadline == f.observer.now_us + ASI_DCP_DCPEP_ASYNC_TIMEOUT_US,
          "push records one absolute 500 ms deadline");
    f.observer.now_us = deadline;
    check(asi_dcp_dcpep_runtime_service(&f.dcpep) ==
              ASI_DCP_DCPEP_RUNTIME_ERR_TIMEOUT,
          "service reports the expired pushed command");
    check(probe.calls == 0 &&
              asi_dcp_dcpep_runtime_outstanding(&f.dcpep) == 1u,
          "deadline does not discard its owner before terminalization");
    check(asi_dcp_dcpep_runtime_fail_pending(
              &f.dcpep, ASI_DCP_DCPEP_RUNTIME_ERR_TIMEOUT) ==
              ASI_DCP_DCPEP_RUNTIME_OK,
          "expired owner terminalized explicitly");
    check(probe.calls == 1 &&
              probe.status == ASI_DCP_DCPEP_RUNTIME_ERR_TIMEOUT &&
              asi_dcp_dcpep_runtime_outstanding(&f.dcpep) == 0u &&
              f.dcpep.call_pending == 0u,
          "timeout completes only the exact pushed owner");
#if AGXW_ENABLE_IOMFB_CLIENT
    check(f.dcpep.channel_dirty == 1u,
          "live timeout poisons the command channel");
    check(asi_dcp_dcpep_runtime_push(
              &f.dcpep, "A407", 0, 4, out, sizeof(out), NULL, NULL,
              async_done, &probe) == ASI_DCP_DCPEP_RUNTIME_ERR_STATE,
          "poisoned command channel refuses later pushes");
#endif
    fixture_stop(&f);
}

static void test_async_deadline_consumes_queued_ack_first(void)
{
    struct fixture f;
    struct async_probe probe = {0};
    uint8_t out[4] = {0};
    uint64_t deadline;

    fixture_start(&f, 1);
    check(asi_dcp_dcpep_runtime_push(
              &f.dcpep, "A408", 0, 4, out, sizeof(out), NULL, NULL,
              async_done, &probe) == ASI_DCP_DCPEP_RUNTIME_OK,
          "deadline ACK test push accepted");
    memcpy(f.shmem + asi_dcpep_call_out_off(ASI_DCPEP_CH_CMD_BASE, 0),
           "\x44\x33\x22\x11", 4);
    enqueue(&f.fake, ASI_DCPEP_ENDPOINT,
            asi_dcpep_msg(ASI_DCPEP_CTX_CMD, true, 0, 0));
    deadline = asi_dcp_dcpep_runtime_async_deadline_us(&f.dcpep);
    f.observer.now_us = deadline;

    check(asi_dcp_dcpep_runtime_service(&f.dcpep) ==
              ASI_DCP_DCPEP_RUNTIME_OK,
          "queued ACK wins at the deadline");
    check(probe.calls == 1 &&
              probe.status == ASI_DCP_DCPEP_RUNTIME_OK &&
              probe.first_word == 0x11223344u &&
              asi_dcp_dcpep_runtime_outstanding(&f.dcpep) == 0u,
          "deadline ACK completes its exact owner");
    fixture_stop(&f);
}

static void test_async_deadline_consumes_queued_d589_then_times_out(void)
{
    struct fixture f;
    struct async_probe probe = {0};
    uint8_t callback[ASI_DCPEP_SWAP_COMPLETE_ASAHI_V13_3_INPUT_SIZE] = {0};
    uint8_t out[4] = {0};
    uint64_t deadline;

    fixture_start(&f, 1);
    check(asi_dcp_dcpep_runtime_push(
              &f.dcpep, "A408", 0, 4, out, sizeof(out), NULL, NULL,
              async_done, &probe) == ASI_DCP_DCPEP_RUNTIME_OK,
          "deadline D589 test push accepted");
    callback[0] = 0x2au;
    enqueue(&f.fake, ASI_DCPEP_ENDPOINT,
            place_callback(&f, ASI_DCPEP_CTX_CB, ASI_DCPEP_CH_CB_BASE,
                           0x100, ASI_DCPEP_CB_SWAP_COMPLETE_TAG,
                           callback, sizeof(callback), 0));
    deadline = asi_dcp_dcpep_runtime_async_deadline_us(&f.dcpep);
    f.observer.now_us = deadline;

    check(asi_dcp_dcpep_runtime_service(&f.dcpep) ==
              ASI_DCP_DCPEP_RUNTIME_OK,
          "queued D589 wins at the deadline");
    check(f.observer.calls == 1 && f.observer.swap_id == 42u &&
              probe.calls == 0 &&
              asi_dcp_dcpep_runtime_outstanding(&f.dcpep) == 1u,
          "D589 is dispatched before its A408 owner times out");
    check(asi_dcp_dcpep_runtime_service(&f.dcpep) ==
              ASI_DCP_DCPEP_RUNTIME_ERR_TIMEOUT,
          "empty service after D589 times out the A408 owner");
    check(asi_dcp_dcpep_runtime_fail_pending(
              &f.dcpep, ASI_DCP_DCPEP_RUNTIME_ERR_TIMEOUT) ==
              ASI_DCP_DCPEP_RUNTIME_OK,
          "timed-out A408 owner is terminalized after D589");
    check(probe.calls == 1 &&
              probe.status == ASI_DCP_DCPEP_RUNTIME_ERR_TIMEOUT,
          "only the exact A408 owner receives the timeout");
    fixture_stop(&f);
}

static void test_async_service_rejects_blocking_owner_without_pop(void)
{
    struct fixture f;
    struct async_probe probe = {0};
    uint8_t out[4] = {0};
    unsigned int incoming_head;

    fixture_start(&f, 1);
    check(asi_dcp_dcpep_runtime_push(
              &f.dcpep, "A408", 0, 4, out, sizeof(out), NULL, NULL,
              async_done, &probe) == ASI_DCP_DCPEP_RUNTIME_OK,
          "blocking exclusion test push accepted");
    enqueue(&f.fake, ASI_DCPEP_ENDPOINT,
            asi_dcpep_msg(ASI_DCPEP_CTX_CMD, true, 0, 0));
    incoming_head = f.fake.incoming_head;
    f.dcpep.call_pending++;

    check(asi_dcp_dcpep_runtime_service(&f.dcpep) ==
              ASI_DCP_DCPEP_RUNTIME_ERR_STATE,
          "async service rejects a blocking command owner");
    check(f.fake.incoming_head == incoming_head && probe.calls == 0,
          "blocking exclusion leaves the queued ACK untouched");

    f.dcpep.call_pending--;
    check(asi_dcp_dcpep_runtime_service(&f.dcpep) ==
              ASI_DCP_DCPEP_RUNTIME_OK && probe.calls == 1,
          "the exact async owner later consumes its queued ACK");
    fixture_stop(&f);
}

#if AGXW_ENABLE_IOMFB_CLIENT
static void test_shared_pump_dispatch_completes_pushed_ack(void)
{
    struct fixture f;
    struct async_probe probe = {0};
    uint8_t out[4] = {0};

    fixture_start(&f, 1);
    check(asi_dcp_dcpep_runtime_push(
              &f.dcpep, "A408", 0, 4, out, sizeof(out), NULL, NULL,
              async_done, &probe) == ASI_DCP_DCPEP_RUNTIME_OK,
          "shared-pump push accepted");
    memcpy(f.shmem + asi_dcpep_call_out_off(ASI_DCPEP_CH_CMD_BASE, 0),
           "\x78\x56\x34\x12", 4);
    check(asi_dcp_dcpep_runtime_dispatch(
              &f.dcpep,
              asi_dcpep_msg(ASI_DCPEP_CTX_CMD, true, 0, 0)) ==
              ASI_DCP_DCPEP_RUNTIME_OK,
          "already-received ACK dispatch succeeds");
    check(probe.calls == 1 && probe.first_word == 0x12345678u &&
              asi_dcp_dcpep_runtime_outstanding(&f.dcpep) == 0u,
          "shared pump completes the pushed owner without stealing it");
    fixture_stop(&f);
}
#endif

static void test_stop_releases_file_scope_async_owner(void)
{
    struct fixture first;
    struct fixture second;
    struct async_probe abandoned = {0};
    struct async_probe admitted = {0};
    uint8_t first_out[4] = {0};
    uint8_t second_out[4] = {0};

    fixture_start(&first, 1);
    check(asi_dcp_dcpep_runtime_push(
              &first.dcpep, "A407", 0, 4, first_out, sizeof(first_out),
              NULL, NULL, async_done, &abandoned) ==
              ASI_DCP_DCPEP_RUNTIME_OK,
          "first epoch owns async stack");
    check(asi_dcp_dcpep_runtime_outstanding(&first.dcpep) == 1u,
          "first epoch has one outstanding push");
    asi_dcp_dcpep_runtime_abort_pending_after_quiesce(&first.dcpep);
    fixture_stop(&first);
    check(asi_dcp_dcpep_runtime_outstanding(&first.dcpep) == 0u,
          "post-quiesce abort releases external async ownership");
    check(abandoned.calls == 0,
          "physical stop does not invent a command acknowledgement");

    fixture_start(&second, 1);
    check(asi_dcp_dcpep_runtime_push(
              &second.dcpep, "A407", 0, 4, second_out, sizeof(second_out),
              NULL, NULL, async_done, &admitted) ==
              ASI_DCP_DCPEP_RUNTIME_OK,
          "next epoch can acquire async stack");
    enqueue(&second.fake, ASI_DCPEP_ENDPOINT,
            asi_dcpep_msg(ASI_DCPEP_CTX_CMD, true, 0, 0));
    check(asi_dcp_dcpep_runtime_service(&second.dcpep) ==
              ASI_DCP_DCPEP_RUNTIME_OK && admitted.calls == 1,
          "next epoch completes its own push");
    fixture_stop(&second);
}

int main(void)
{
    test_delayed_init_complete_uses_elapsed_deadline();
    test_init_complete_timeout_is_bounded();
    test_unrecognised_init_word_is_ignored_and_recorded();
    test_stale_ack_before_init_is_ignored();
    test_unmodelled_context_before_init_is_ignored();
    test_malformed_callback_before_init_is_fatal_and_recorded();
    test_swap_complete_interleaved_with_call();
    test_swap_complete_after_call_is_polled();
    test_inplace_input_builder();
    test_nested_call_from_callback();
    test_nested_void_call_from_callback();
    test_top_level_void_call();
    test_async_push_returns_before_ack();
    test_async_independent_top_level_overlap_is_refused();
    test_a407_ack_continuation_may_push_a408();
    test_async_stale_ack_completes_nothing();
    test_boot_push_deadline();
    test_async_deadline_terminalizes_exact_owner();
    test_async_deadline_consumes_queued_ack_first();
    test_async_deadline_consumes_queued_d589_then_times_out();
    test_async_service_rejects_blocking_owner_without_pop();
#if AGXW_ENABLE_IOMFB_CLIENT
    test_shared_pump_dispatch_completes_pushed_ack();
#endif
    test_stop_releases_file_scope_async_owner();
    test_iomfb_open_chain_against_real_runtime();
    test_foreign_endpoint_is_ignored_not_fatal();
    test_unmodelled_context_during_call_is_ignored();
    test_unmodelled_callback_is_still_acknowledged();
    test_no_handler_still_acknowledges();
    test_oob_callback_routing();
    test_callback_before_init_complete();
    test_malformed_callback_fails_the_call();
#if AGXW_ENABLE_IOMFB_CLIENT
    test_call_deadline_walls_off_chatty_peer();
    test_default_budget_is_not_extended_by_traffic();
    test_override_ceiling_terminates_chatty_call();
    test_dispatch_services_word_without_call();
#endif

    printf("apple-dcp-dcpep-runtime: interleaved callback dispatch passed\n");
    return 0;
}
