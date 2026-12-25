/* SPDX-License-Identifier: MIT */
#include "../AppleRtkitRuntimeCore.h"

#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MESSAGE_CAPACITY 32u
#define SHARED_BYTES 4096u

struct fake_runtime {
    uint32_t cpu_control;
    /* Every CPU_CONTROL write, counted.  apple_rtkit_wake() performs ZERO of
     * them (rtkit.c:920-942) and "the value happens to be unchanged" is not
     * the same claim as "the register was never written". */
    unsigned int cpu_writes;
    /*
     * A COPROCESSOR ONLY TALKS ONCE IT IS RUNNING.
     *
     * The cold path drains I2A BEFORE releasing the core, which is safe on
     * hardware precisely because a halted core cannot have queued anything.
     * A fixture that pre-queues the handshake models a core that was already
     * talking, so the cold tests arm the sequence from the run-bit write
     * instead -- otherwise the drain would eat the very HELLO it exists to
     * protect, and the test would be measuring the fixture.
     */
    bool boot_on_release;
    bool boot_armed;
    /*
     * Warm restart runs the COLD boot shape, which drains I2A before it
     * releases the core.  A pre-queued fixture would be eaten by that drain,
     * so the warm sequence is armed from the release write like the cold
     * tests do.
     */
    bool warm_epmap_boot;
    struct ntasi_asc_message incoming[MESSAGE_CAPACITY];
    unsigned int incoming_count;
    unsigned int incoming_head;
    struct ntasi_asc_message outgoing[MESSAGE_CAPACITY];
    unsigned int outgoing_count;
    uint64_t pending_payload;
    uint64_t next_device_address;
    uint8_t shared[4][SHARED_BYTES];
    unsigned int allocations;
    unsigned int releases;
    bool crash_called;
};

static void check(int condition, const char *what)
{
    if (!condition) {
        printf("apple-rtkit-runtime: FAIL: %s\n", what);
        exit(1);
    }
}

static uint64_t typed(uint8_t type)
{
    return ntasi_rtkit_with_mgmt_type(0, type);
}

static void enqueue(struct fake_runtime *fake, uint8_t endpoint,
                    uint64_t payload)
{
    check(fake->incoming_count < MESSAGE_CAPACITY, "incoming queue capacity");
    fake->incoming[fake->incoming_count++] = (struct ntasi_asc_message){
        .payload = payload,
        .endpoint = endpoint,
    };
}

static uint32_t fake_cpu_read32(void *opaque, uint32_t offset)
{
    struct fake_runtime *fake = opaque;

    /*
     * CPU_STATUS is modelled after CPU_CONTROL: a core only reports RUNNING
     * once software has released it. That relationship is the whole point of
     * having both registers -- CPU_CONTROL is the request, CPU_STATUS is the
     * answer -- so the fake must not let them be independent.
     */
    if (offset == NTASI_ASC_CPU_STATUS)
        return (fake->cpu_control & NTASI_ASC_CPU_CONTROL_START) != 0
                   ? NTASI_ASC_CPU_STATUS_RUNNING
                   : NTASI_ASC_CPU_STATUS_STOPPED;
    check(offset == NTASI_ASC_CPU_CONTROL, "runtime CPU read offset");
    return fake->cpu_control;
}

static uint32_t fake_mailbox_read32(void *opaque, uint32_t offset)
{
    struct fake_runtime *fake = opaque;

    if (offset == NTASI_ASC_MBOX_A2I_CONTROL)
        return 0;
    if (offset == NTASI_ASC_MBOX_I2A_CONTROL)
        return fake->incoming_head == fake->incoming_count
                   ? NTASI_ASC_MBOX_CONTROL_EMPTY
                   : 0;
    check(0, "runtime 32-bit MMIO offset");
    return 0;
}

static uint64_t fake_mailbox_read64(void *opaque, uint32_t offset)
{
    struct fake_runtime *fake = opaque;
    struct ntasi_asc_message *message;

    check(fake->incoming_head < fake->incoming_count, "incoming message exists");
    message = &fake->incoming[fake->incoming_head];
    if (offset == NTASI_ASC_MBOX_I2A_RECV0)
        return message->payload;
    check(offset == NTASI_ASC_MBOX_I2A_RECV1, "runtime receive endpoint offset");
    fake->incoming_head++;
    return message->endpoint;
}

static void prepare_successful_boot(struct fake_runtime *fake);
static void prepare_successful_boot_without_crashlog(struct fake_runtime *fake);
static void prepare_warm_epmap_boot(struct fake_runtime *fake);

static void fake_cpu_write32(void *opaque, uint32_t offset, uint32_t value)
{
    struct fake_runtime *fake = opaque;

    check(offset == NTASI_ASC_CPU_CONTROL, "runtime CPU-control write");
    fake->cpu_writes++;
    fake->cpu_control = value;
    if (fake->boot_on_release && !fake->boot_armed &&
        (value & NTASI_ASC_CPU_CONTROL_START) != 0) {
        fake->boot_armed = true;
        if (fake->warm_epmap_boot)
            prepare_warm_epmap_boot(fake);
        else
            prepare_successful_boot(fake);
    }
}

static void fake_mailbox_write64(void *opaque, uint32_t offset, uint64_t value)
{
    struct fake_runtime *fake = opaque;

    if (offset == NTASI_ASC_MBOX_A2I_SEND0) {
        fake->pending_payload = value;
        return;
    }
    check(offset == NTASI_ASC_MBOX_A2I_SEND1, "runtime send endpoint offset");
    check(fake->outgoing_count < MESSAGE_CAPACITY, "outgoing queue capacity");
    fake->outgoing[fake->outgoing_count++] = (struct ntasi_asc_message){
        .payload = fake->pending_payload,
        .endpoint = (uint32_t)value,
    };
}

static void fake_barrier(void *opaque)
{
    (void)opaque;
}

static void fake_service(void *opaque)
{
    (void)opaque;
}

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
    struct fake_runtime *fake = opaque;
    unsigned int index;

    check(size == SHARED_BYTES, "one-page RTKit system buffer requested");
    if (endpoint == NTASI_RTKIT_EP_CRASHLOG)
        index = 0;
    else if (endpoint == NTASI_RTKIT_EP_SYSLOG)
        index = 1;
    else if (endpoint == NTASI_RTKIT_EP_IOREPORT)
        index = 2;
    else {
        check(endpoint == NTASI_RTKIT_EP_OSLOG,
              "fourth shared buffer belongs to OSLog");
        index = 3;
    }
    *buffer = (struct ntasi_rtkit_shared_buffer){
        .cpu_address = fake->shared[index],
        .device_address = fake->next_device_address != 0 ?
                              fake->next_device_address :
                              UINT64_C(0x4000) + index * SHARED_BYTES,
        .size = sizeof(fake->shared[index]),
    };
    fake->allocations++;
    return 0;
}

static void fake_release(void *opaque, uint8_t endpoint,
                         struct ntasi_rtkit_shared_buffer *buffer)
{
    struct fake_runtime *fake = opaque;

    (void)endpoint;
    check(buffer->cpu_address != NULL, "release receives allocated buffer");
    fake->releases++;
}

static void fake_crashed(void *opaque,
                         const struct ntasi_rtkit_shared_buffer *crashlog)
{
    struct fake_runtime *fake = opaque;

    check(crashlog->cpu_address == fake->shared[0], "crash callback gets crashlog");
    fake->crash_called = true;
}

static const struct ntasi_rtkit_runtime_ops g_runtime_ops = {
    .allocate_shared = fake_allocate,
    .release_shared = fake_release,
    .crashed = fake_crashed,
};

static uint64_t epmap(uint32_t bitmap, bool done)
{
    uint64_t message = typed(NTASI_RTKIT_MGMT_EPMAP) | bitmap;

    if (done)
        message |= NTASI_RTKIT_EPMAP_DONE;
    return message;
}

static uint64_t epmap_at(uint8_t base, uint32_t bitmap, bool done)
{
    uint64_t message = epmap(bitmap, done);

    message |= (uint64_t)base << NTASI_RTKIT_EPMAP_BASE_SHIFT;
    return message;
}

static uint64_t power(uint8_t type, enum ntasi_rtkit_power_state state)
{
    return typed(type) | (uint64_t)state;
}

static void prepare_successful_boot_with_options(struct fake_runtime *fake,
                                                 bool include_crashlog)
{
    uint64_t hello = typed(NTASI_RTKIT_MGMT_HELLO) |
                     NTASI_RTKIT_MIN_VERSION |
                     (uint64_t)NTASI_RTKIT_MAX_VERSION << 16;
    uint32_t endpoints = UINT32_C(1) << NTASI_RTKIT_EP_MGMT |
                         UINT32_C(1) << NTASI_RTKIT_EP_CRASHLOG |
                         UINT32_C(1) << NTASI_RTKIT_EP_SYSLOG |
                         UINT32_C(1) << NTASI_RTKIT_EP_OSLOG |
                         UINT32_C(1) << 0x0a;

    enqueue(fake, NTASI_RTKIT_EP_MGMT, hello);
    enqueue(fake, NTASI_RTKIT_EP_MGMT, epmap(endpoints, true));
    if (include_crashlog)
        enqueue(fake, NTASI_RTKIT_EP_CRASHLOG,
                typed(1) | (UINT64_C(1) << 44));
    enqueue(fake, NTASI_RTKIT_EP_MGMT,
            power(7, NTASI_RTKIT_POWER_ON));
    /*
     * The AP power-state ACK. Linux waits for it and verifies it
     * (drivers/soc/apple/rtkit.c:785-791, reached from apple_rtkit_boot at
     * rtkit.c:838); without it in the fixture, runtime.ap_power would stay at
     * the POWER_OFF assigned on entry even on a perfect boot -- which is
     * exactly the reporting hole the wait was added to close.
     */
    enqueue(fake, NTASI_RTKIT_EP_MGMT,
            power(0x0b, NTASI_RTKIT_POWER_ON));
}

static void prepare_successful_boot(struct fake_runtime *fake)
{
    prepare_successful_boot_with_options(fake, true);
}

/*
 * WARM RESTART EPMAP, the contract that broke every S2R resume.
 *
 * base == 0 arrives with DONE clear: the reply must echo the advertised map
 * with the MORE flag (bit 0) set AND force CRASHLOG (bit 1) on.  J813
 * firmware does not advertise endpoint 1 in EPMAP, so a reply built from
 * started_endpoints[0] drops it and the coprocessor stalls waiting for the
 * crashlog it was told to expect.  0x51d -> 0x51f is the hardware-verified
 * shape.
 *
 * base == 1 arrives WITH DONE set.  Bit 0 there is endpoint 0x20 -- the
 * first application endpoint -- not a MORE flag, so a client that started it
 * must not fail the boot.
 */
static void prepare_warm_epmap_boot(struct fake_runtime *fake)
{
    uint64_t hello = typed(NTASI_RTKIT_MGMT_HELLO) |
                     NTASI_RTKIT_MIN_VERSION |
                     (uint64_t)NTASI_RTKIT_MAX_VERSION << 16;

    enqueue(fake, NTASI_RTKIT_EP_MGMT, hello);
    enqueue(fake, NTASI_RTKIT_EP_MGMT, epmap_at(0, 0x51du, false));
    enqueue(fake, NTASI_RTKIT_EP_MGMT,
            epmap_at(1, UINT32_C(1) << 0, true));
    enqueue(fake, NTASI_RTKIT_EP_MGMT, power(7, NTASI_RTKIT_POWER_ON));
    enqueue(fake, NTASI_RTKIT_EP_MGMT,
            power(0x0b, NTASI_RTKIT_POWER_ON));
}

static void prepare_successful_boot_without_crashlog(struct fake_runtime *fake)
{
    prepare_successful_boot_with_options(fake, false);
}

static void test_boot_service_and_sleep(void)
{
    struct fake_runtime fake;
    struct ntasi_asc_transport asc;
    struct ntasi_rtkit_runtime runtime;
    unsigned int before_sleep;

    memset(&fake, 0, sizeof(fake));
    prepare_successful_boot(&fake);
    check(ntasi_asc_init(&asc, &g_asc_ops, &fake, 8) == 0, "ASC init");
    check(ntasi_rtkit_runtime_init(&runtime, &asc, &g_runtime_ops, &fake, 16) == 0,
          "RTKit runtime init");
    check(ntasi_rtkit_runtime_boot(&runtime) == 0, "complete RTKit boot succeeds");
    check(runtime.booted && ntasi_asc_cpu_running(&asc),
          "boot leaves runtime and coprocessor running");
    check(runtime.iop_power == NTASI_RTKIT_POWER_ON,
          "IOP power acknowledgement observed");
    check(fake.allocations == 1 && runtime.crashlog.cpu_address == fake.shared[0],
          "crashlog buffer allocated during system endpoint service");
    check(fake.outgoing_count == 9, "boot emits expected nine messages");
    check(ntasi_rtkit_mgmt_type(fake.outgoing[0].payload) == 6 &&
              (fake.outgoing[0].payload & 0xffffu) == NTASI_RTKIT_POWER_INIT,
          "boot begins with IOP INIT");
    check(ntasi_rtkit_mgmt_type(fake.outgoing[1].payload) ==
              NTASI_RTKIT_MGMT_HELLO_ACK,
          "HELLO acknowledgement sent");
    check(ntasi_rtkit_mgmt_type(fake.outgoing[2].payload) ==
              NTASI_RTKIT_MGMT_EPMAP &&
              (fake.outgoing[2].payload & NTASI_RTKIT_EPMAP_DONE) != 0,
          "final endpoint map acknowledged");
    check(ntasi_rtkit_mgmt_type(fake.outgoing[3].payload) == 5 &&
              ((fake.outgoing[3].payload >> 32) & 0xffu) ==
                  NTASI_RTKIT_EP_CRASHLOG,
          "crashlog endpoint started");
    check(ntasi_rtkit_mgmt_type(fake.outgoing[4].payload) == 5 &&
              ((fake.outgoing[4].payload >> 32) & 0xffu) ==
                  NTASI_RTKIT_EP_SYSLOG,
          "syslog endpoint started");
    check(ntasi_rtkit_mgmt_type(fake.outgoing[5].payload) == 5 &&
              ((fake.outgoing[5].payload >> 32) & 0xffu) ==
                  NTASI_RTKIT_EP_OSLOG,
          "OSLog endpoint started");
    check(ntasi_rtkit_mgmt_type(fake.outgoing[6].payload) == 5 &&
              ((fake.outgoing[6].payload >> 32) & 0xffu) == 0x0a,
          "TraceKit endpoint started");
    check(fake.outgoing[7].endpoint == NTASI_RTKIT_EP_CRASHLOG &&
              (fake.outgoing[7].payload & ((UINT64_C(1) << 42) - 1u)) ==
                  UINT64_C(0x4000),
          "crashlog buffer request answered with mapped address");
    check(ntasi_rtkit_mgmt_type(fake.outgoing[8].payload) == 0x0b &&
              (fake.outgoing[8].payload & 0xffffu) == NTASI_RTKIT_POWER_ON,
          "boot finishes by powering AP side on");
    check(runtime.ap_power == NTASI_RTKIT_POWER_ON && runtime.ap_power_acked,
          "the AP power-state ACK is waited for and observed, so ap_power is "
          "a measurement rather than the entry value");
    check(runtime.boot_step == NTASI_RTKIT_BOOT_STEP_DONE,
          "the AP wait is not the reported step of a successful boot");
    check(ntasi_asc_cpu_status(&asc) == NTASI_ASC_CPU_STATUS_RUNNING,
          "CPU_STATUS reports the released core as RUNNING");
    check(runtime.cpu_control_readback == runtime.cpu_control_written,
          "the CPU_CONTROL write is read back and the readback recorded");
    check((runtime.cpu_control_written & NTASI_ASC_CPU_CONTROL_START) != 0,
          "the value written releases the core");
    check(runtime.cpu_status_before_start != runtime.cpu_status_after_start,
          "the release moved CPU_STATUS, and both sides are recorded");

    enqueue(&fake, NTASI_RTKIT_EP_OSLOG,
            (UINT64_C(1) << 56) | ((uint64_t)SHARED_BYTES << 36));
    check(ntasi_rtkit_runtime_service(&runtime, NULL) == 0,
          "OSLog special-format buffer request succeeds");
    check(fake.allocations == 2 && runtime.oslog.cpu_address == fake.shared[3],
          "OSLog receives its own shared buffer");
    check(fake.outgoing[9].endpoint == NTASI_RTKIT_EP_OSLOG &&
              (fake.outgoing[9].payload >> 56) == 1 &&
              ((fake.outgoing[9].payload >> 36) & 0xfffffu) == SHARED_BYTES &&
              (fake.outgoing[9].payload & ((UINT64_C(1) << 36) - 1u)) == 7,
          "OSLog reply carries byte size and page-shifted IOVA");

    fake.next_device_address = UINT64_C(0x40000004000);
    enqueue(&fake, NTASI_RTKIT_EP_IOREPORT,
            typed(1) | (UINT64_C(1) << 44));
    check(ntasi_rtkit_runtime_service(&runtime, NULL) == 0,
          "44-bit standard RTKit shared-buffer address succeeds");
    check(runtime.ioreport.device_address == fake.next_device_address &&
              (fake.outgoing[10].payload &
               ((UINT64_C(1) << 44) - 1u)) == fake.next_device_address,
          "standard buffer reply preserves current 44-bit IOVA field");

    enqueue(&fake, NTASI_RTKIT_EP_MGMT,
            power(0x0b, NTASI_RTKIT_POWER_QUIESCED));
    enqueue(&fake, NTASI_RTKIT_EP_MGMT,
            power(7, NTASI_RTKIT_POWER_SLEEP));
    before_sleep = fake.outgoing_count;
    check(ntasi_rtkit_runtime_sleep(&runtime) == 0, "bounded RTKit sleep succeeds");
    check(!runtime.booted && !ntasi_asc_cpu_running(&asc),
          "sleep stops coprocessor only after both acknowledgements");
    check(fake.outgoing_count == before_sleep + 2,
          "sleep emits AP quiesce then IOP sleep");

    ntasi_rtkit_runtime_release_buffers(&runtime);
    check(fake.releases == 3 && runtime.crashlog.cpu_address == NULL &&
              runtime.ioreport.cpu_address == NULL &&
              runtime.oslog.cpu_address == NULL,
          "shared system buffers released and cleared");
}

static void test_sleep_drains_interleaved_application_messages(void)
{
    struct fake_runtime fake;
    struct ntasi_asc_transport asc;
    struct ntasi_rtkit_runtime runtime;

    memset(&fake, 0, sizeof(fake));
    prepare_successful_boot(&fake);
    check(ntasi_asc_init(&asc, &g_asc_ops, &fake, 8) == 0,
          "sleep-app ASC init");
    check(ntasi_rtkit_runtime_init(
              &runtime, &asc, &g_runtime_ops, &fake, 16) == 0,
          "sleep-app runtime init");
    check(ntasi_rtkit_runtime_boot(&runtime) == 0,
          "sleep-app boot succeeds");

    /* m1n1's shutdown loop consumes non-system traffic while it waits for
     * each power acknowledgement. A final AGX RX doorbell is therefore not a
     * protocol error and cannot prevent the no-DMA boundary. */
    enqueue(&fake, NTASI_RTKIT_SYSTEM_ENDPOINT_LIMIT,
            UINT64_C(0x4200000000000001));
    enqueue(&fake, NTASI_RTKIT_EP_MGMT,
            power(0x0b, NTASI_RTKIT_POWER_QUIESCED));
    enqueue(&fake, NTASI_RTKIT_SYSTEM_ENDPOINT_LIMIT + 1u,
            UINT64_C(0x4200000000000002));
    enqueue(&fake, NTASI_RTKIT_EP_MGMT,
            power(7, NTASI_RTKIT_POWER_SLEEP));
    check(ntasi_rtkit_runtime_sleep_drain_application(&runtime) == 0,
          "sleep consumes APP traffic interleaved with both power ACKs");
    check(fake.incoming_head == fake.incoming_count,
          "sleep consumes every interleaved application message and ACK");
    check(!runtime.booted && !ntasi_asc_cpu_running(&asc),
          "interleaved APP traffic cannot prevent the verified ASC stop");
}

static void test_fail_closed_paths(void)
{
    struct fake_runtime fake;
    struct ntasi_asc_transport asc;
    struct ntasi_rtkit_runtime runtime;
    uint64_t incompatible_hello;

    memset(&fake, 0, sizeof(fake));
    incompatible_hello = typed(NTASI_RTKIT_MGMT_HELLO) |
                         UINT64_C(20) | (UINT64_C(21) << 16);
    enqueue(&fake, NTASI_RTKIT_EP_MGMT, incompatible_hello);
    check(ntasi_asc_init(&asc, &g_asc_ops, &fake, 2) == 0, "bad-version ASC init");
    check(ntasi_rtkit_runtime_init(&runtime, &asc, &g_runtime_ops, &fake, 2) == 0,
          "bad-version runtime init");
    check(ntasi_rtkit_runtime_boot(&runtime) == NTASI_RTKIT_RUNTIME_ERR_VERSION,
          "non-overlapping RTKit version rejected");

    memset(&fake, 0, sizeof(fake));
    check(ntasi_asc_init(&asc, &g_asc_ops, &fake, 2) == 0, "timeout ASC init");
    check(ntasi_rtkit_runtime_init(&runtime, &asc, &g_runtime_ops, &fake, 2) == 0,
          "timeout runtime init");
    check(ntasi_rtkit_runtime_boot(&runtime) == NTASI_RTKIT_RUNTIME_ERR_TIMEOUT,
          "missing HELLO times out");
}

/*
 * ntasi_rtkit_runtime_boot() returns NTASI_RTKIT_RUNTIME_ERR_TIMEOUT (-22)
 * from THREE waits -- HELLO, endpoint map, IOP power -- and every one of them
 * leaves iop_power and ap_power at the POWER_OFF assigned on entry. On
 * J414s/T6020 that made "stage 12, status -22, iop 0, ap 0" consistent with a
 * coprocessor that never spoke, one that spoke and stopped, and one that
 * finished the whole handshake and refused to power on. The boot trace exists
 * to separate them, so it is pinned here rather than assumed.
 */
static void test_boot_step_trace_separates_the_timeout_sites(void)
{
    struct fake_runtime fake;
    struct ntasi_asc_transport asc;
    struct ntasi_rtkit_runtime runtime;
    uint64_t hello = typed(NTASI_RTKIT_MGMT_HELLO) |
                     NTASI_RTKIT_MIN_VERSION |
                     (uint64_t)NTASI_RTKIT_MAX_VERSION << 16;

    /* 1. Nothing at all: dies waiting for HELLO having sent exactly one. */
    memset(&fake, 0, sizeof(fake));
    check(ntasi_asc_init(&asc, &g_asc_ops, &fake, 4) == 0, "silent ASC init");
    check(ntasi_rtkit_runtime_init(&runtime, &asc, &g_runtime_ops, &fake, 4) == 0,
          "silent runtime init");
    check(runtime.boot_step == NTASI_RTKIT_BOOT_STEP_IDLE,
          "a runtime that has not booted reports the idle step");
    check(ntasi_rtkit_runtime_boot(&runtime) == NTASI_RTKIT_RUNTIME_ERR_TIMEOUT,
          "silent coprocessor times out");
    check(runtime.boot_step == NTASI_RTKIT_BOOT_STEP_WAIT_HELLO,
          "the HELLO wait is named");
    check(runtime.poll_attempts == runtime.poll_limit,
          "the whole poll budget was spent, so this really is the timeout");
    check(runtime.messages_received == 0 && runtime.messages_sent == 1,
          "one INIT sent, nothing ever received");
    check(runtime.hello_version == 0 && runtime.system_endpoints == 0,
          "no HELLO was parsed and no endpoint map was seen");
    check(runtime.iop_power == NTASI_RTKIT_POWER_OFF &&
              runtime.ap_power == NTASI_RTKIT_POWER_OFF,
          "both power fields stay at the entry value -- the ambiguity that "
          "made the trace necessary");

    /* 2. HELLO then silence: dies waiting for the endpoint map. */
    memset(&fake, 0, sizeof(fake));
    enqueue(&fake, NTASI_RTKIT_EP_MGMT, hello);
    check(ntasi_asc_init(&asc, &g_asc_ops, &fake, 4) == 0, "half ASC init");
    check(ntasi_rtkit_runtime_init(&runtime, &asc, &g_runtime_ops, &fake, 4) == 0,
          "half runtime init");
    check(ntasi_rtkit_runtime_boot(&runtime) == NTASI_RTKIT_RUNTIME_ERR_TIMEOUT,
          "a coprocessor that stops after HELLO also times out");
    check(runtime.boot_step == NTASI_RTKIT_BOOT_STEP_WAIT_EPMAP,
          "the endpoint-map wait is named, not the HELLO wait");
    check(runtime.epmap_rounds == 1, "one endpoint-map round was attempted");
    check(runtime.messages_received == 1 && runtime.messages_sent == 2,
          "HELLO received and acknowledged before the silence");
    check(runtime.hello_version ==
              ((uint32_t)NTASI_RTKIT_MIN_VERSION |
               ((uint32_t)NTASI_RTKIT_MAX_VERSION << 16)),
          "the advertised version range proves the firmware executed");
    check(runtime.last_rx_payload == hello &&
              runtime.last_rx_endpoint == NTASI_RTKIT_EP_MGMT,
          "the last inbound message is recorded");
    check(runtime.iop_power == NTASI_RTKIT_POWER_OFF,
          "and it is STILL indistinguishable by power state alone");

    /* 3. Full handshake, no IOP power ACK: dies in the power wait. */
    memset(&fake, 0, sizeof(fake));
    enqueue(&fake, NTASI_RTKIT_EP_MGMT, hello);
    enqueue(&fake, NTASI_RTKIT_EP_MGMT,
            epmap(UINT32_C(1) << NTASI_RTKIT_EP_MGMT, true));
    check(ntasi_asc_init(&asc, &g_asc_ops, &fake, 4) == 0, "no-ack ASC init");
    check(ntasi_rtkit_runtime_init(&runtime, &asc, &g_runtime_ops, &fake, 4) == 0,
          "no-ack runtime init");
    check(ntasi_rtkit_runtime_boot(&runtime) == NTASI_RTKIT_RUNTIME_ERR_TIMEOUT,
          "a live coprocessor that never acknowledges power also times out");
    check(runtime.boot_step == NTASI_RTKIT_BOOT_STEP_WAIT_IOP_POWER,
          "the IOP power wait is named");
    check(runtime.system_endpoints != 0,
          "a non-zero endpoint map is what proves the handshake completed");

    /* 4. The success path must walk all the way to DONE. */
    memset(&fake, 0, sizeof(fake));
    prepare_successful_boot(&fake);
    check(ntasi_asc_init(&asc, &g_asc_ops, &fake, 8) == 0, "good ASC init");
    check(ntasi_rtkit_runtime_init(&runtime, &asc, &g_runtime_ops, &fake, 16) == 0,
          "good runtime init");
    check(ntasi_rtkit_runtime_boot(&runtime) == 0, "the good boot still boots");
    check(runtime.boot_step == NTASI_RTKIT_BOOT_STEP_DONE,
          "a completed boot reports DONE, so DONE cannot be a failure code");
    check(runtime.messages_received == 5 && runtime.messages_sent == 9,
          "the trace counts every message the boot exchanged");
}

/*
 * The AP power-state ACK is BOUNDED AND NON-FATAL.
 *
 * Linux fails the boot without it (apple_rtkit_set_ap_power_state returns
 * -ETIME, drivers/soc/apple/rtkit.c:785-787); m1n1's plain rtkit_boot() never
 * waits at all (src/rtkit.c:820-826) and boots this exact silicon. Taking
 * Linux's fatality would let a firmware m1n1 boots fine lose the controller,
 * so the wait measures and continues -- and that has to be pinned, because
 * "it never waits" and "it waits and gives up" produce the same ap_power.
 */
static void test_missing_ap_power_ack_is_reported_not_fatal(void)
{
    struct fake_runtime fake;
    struct ntasi_asc_transport asc;
    struct ntasi_rtkit_runtime runtime;
    uint64_t hello = typed(NTASI_RTKIT_MGMT_HELLO) |
                     NTASI_RTKIT_MIN_VERSION |
                     (uint64_t)NTASI_RTKIT_MAX_VERSION << 16;

    memset(&fake, 0, sizeof(fake));
    enqueue(&fake, NTASI_RTKIT_EP_MGMT, hello);
    enqueue(&fake, NTASI_RTKIT_EP_MGMT,
            epmap(UINT32_C(1) << NTASI_RTKIT_EP_MGMT, true));
    enqueue(&fake, NTASI_RTKIT_EP_MGMT, power(7, NTASI_RTKIT_POWER_ON));
    check(ntasi_asc_init(&asc, &g_asc_ops, &fake, 8) == 0, "no-ap-ack ASC init");
    check(ntasi_rtkit_runtime_init(&runtime, &asc, &g_runtime_ops, &fake, 8) == 0,
          "no-ap-ack runtime init");
    check(ntasi_rtkit_runtime_boot(&runtime) == NTASI_RTKIT_RUNTIME_OK,
          "a missing AP power ACK does not fail the boot");
    check(runtime.booted, "the runtime is still usable");
    check(!runtime.ap_power_acked &&
              runtime.ap_power == NTASI_RTKIT_POWER_OFF,
          "and the absence is recorded rather than hidden");
    check(runtime.ap_ack_poll_attempts == runtime.poll_limit,
          "the whole AP-ack budget was spent, which is what proves it waited");
    check(runtime.poll_attempts == 1 &&
              runtime.poll_attempts != runtime.poll_limit,
          "the AP wait must not overwrite poll_attempts: that field belongs "
          "to whichever bounded wait FAILED, and a boot that timed out at "
          "wait-HELLO must not have its budget evidence rewritten by a later "
              "wait that merely gave up");
}

static void test_application_message_is_not_discarded_during_ap_power_wait(void)
{
    struct fake_runtime fake;
    struct ntasi_asc_transport asc;
    struct ntasi_rtkit_runtime runtime;
    uint64_t hello = typed(NTASI_RTKIT_MGMT_HELLO) |
                     NTASI_RTKIT_MIN_VERSION |
                     (uint64_t)NTASI_RTKIT_MAX_VERSION << 16;

    memset(&fake, 0, sizeof(fake));
    enqueue(&fake, NTASI_RTKIT_EP_MGMT, hello);
    enqueue(&fake, NTASI_RTKIT_EP_MGMT,
            epmap(UINT32_C(1) << NTASI_RTKIT_EP_MGMT, true));
    enqueue(&fake, NTASI_RTKIT_EP_MGMT,
            power(7, NTASI_RTKIT_POWER_ON));
    enqueue(&fake, 0x20, UINT64_C(0xdeadbeef));
    check(ntasi_asc_init(&asc, &g_asc_ops, &fake, 8) == 0,
          "AP-wait application-message ASC init");
    check(ntasi_rtkit_runtime_init(&runtime, &asc, &g_runtime_ops, &fake, 8) == 0,
          "AP-wait application-message runtime init");
    check(ntasi_rtkit_runtime_boot(&runtime) ==
              NTASI_RTKIT_RUNTIME_ERR_PROTOCOL,
          "application traffic during AP wait fails closed instead of being dropped");
    check(!runtime.booted && fake.incoming_head == 4,
          "the unowned application message is consumed only by the failing decision");
}

static void test_application_endpoints_require_advertisement_and_power(void)
{
    struct fake_runtime fake;
    struct ntasi_asc_transport asc;
    struct ntasi_rtkit_runtime runtime;
    uint64_t hello = typed(NTASI_RTKIT_MGMT_HELLO) |
                     NTASI_RTKIT_MIN_VERSION |
                     (uint64_t)NTASI_RTKIT_MAX_VERSION << 16;

    memset(&fake, 0, sizeof(fake));
    enqueue(&fake, NTASI_RTKIT_EP_MGMT, hello);
    enqueue(&fake, NTASI_RTKIT_EP_MGMT,
            epmap_at(0, UINT32_C(1) << NTASI_RTKIT_EP_MGMT, false));
    enqueue(&fake, NTASI_RTKIT_EP_MGMT,
            epmap_at(1, UINT32_C(1) << 0, true)); /* endpoint 0x20 */
    enqueue(&fake, NTASI_RTKIT_EP_MGMT,
            power(7, NTASI_RTKIT_POWER_ON));
    enqueue(&fake, NTASI_RTKIT_EP_MGMT,
            power(0x0b, NTASI_RTKIT_POWER_ON));
    check(ntasi_asc_init(&asc, &g_asc_ops, &fake, 8) == 0,
          "application endpoint ASC init");
    check(ntasi_rtkit_runtime_init(&runtime, &asc, &g_runtime_ops, &fake, 16) == 0,
          "application endpoint runtime init");
    check(ntasi_rtkit_runtime_boot(&runtime) == NTASI_RTKIT_RUNTIME_OK,
          "application endpoint boot succeeds");
    check((runtime.advertised_endpoints[1] & 1u) != 0,
          "the complete endpoint map retains endpoint 0x20");
    check(ntasi_rtkit_runtime_start_endpoint(&runtime, 0x20) ==
              NTASI_RTKIT_RUNTIME_OK,
          "advertised application endpoint can start while powered");
    check(ntasi_rtkit_runtime_send_application(&runtime, 0x20, UINT64_C(0x55)) ==
              NTASI_RTKIT_RUNTIME_OK,
          "advertised application endpoint can send while powered");
    check(ntasi_rtkit_runtime_start_endpoint(&runtime, 0x21) ==
              NTASI_RTKIT_RUNTIME_ERR_STATE,
          "unadvertised application endpoint cannot start");
    check(ntasi_rtkit_runtime_send_application(&runtime, 0x21, UINT64_C(0x66)) ==
              NTASI_RTKIT_RUNTIME_ERR_STATE,
          "unadvertised application endpoint cannot send");
    runtime.ap_power = NTASI_RTKIT_POWER_OFF;
    check(ntasi_rtkit_runtime_send_application(&runtime, 0x20, UINT64_C(0x77)) ==
              NTASI_RTKIT_RUNTIME_ERR_STATE,
          "application traffic is gated until AP power is ON");
    runtime.iop_power = (enum ntasi_rtkit_power_state)
        (NTASI_RTKIT_POWER_ON | 0x100u);
    runtime.ap_power = (enum ntasi_rtkit_power_state)
        (NTASI_RTKIT_POWER_ON | 0x100u);
    check(ntasi_rtkit_runtime_send_application(&runtime, 0x20, UINT64_C(0x88)) ==
              NTASI_RTKIT_RUNTIME_OK,
          "power flags above the Asahi state byte do not block application traffic");
}

/*
 * An unmodelled management message must not abort a completed handshake.
 * Linux's apple_rtkit_management_rx() default case only dev_warn()s
 * (drivers/soc/apple/rtkit.c:253-258). Returning ERR_PROTOCOL made every
 * bounded power wait fail on the first such message.
 */
static void test_unknown_management_message_is_counted_not_fatal(void)
{
    struct fake_runtime fake;
    struct ntasi_asc_transport asc;
    struct ntasi_rtkit_runtime runtime;
    uint64_t hello = typed(NTASI_RTKIT_MGMT_HELLO) |
                     NTASI_RTKIT_MIN_VERSION |
                     (uint64_t)NTASI_RTKIT_MAX_VERSION << 16;

    memset(&fake, 0, sizeof(fake));
    enqueue(&fake, NTASI_RTKIT_EP_MGMT, hello);
    enqueue(&fake, NTASI_RTKIT_EP_MGMT,
            epmap(UINT32_C(1) << NTASI_RTKIT_EP_MGMT, true));
    /* An unmodelled management type arrives before the IOP power ACK. */
    enqueue(&fake, NTASI_RTKIT_EP_MGMT, typed(0x3f));
    enqueue(&fake, NTASI_RTKIT_EP_MGMT, power(7, NTASI_RTKIT_POWER_ON));
    enqueue(&fake, NTASI_RTKIT_EP_MGMT, power(0x0b, NTASI_RTKIT_POWER_ON));
    check(ntasi_asc_init(&asc, &g_asc_ops, &fake, 8) == 0, "odd-mgmt ASC init");
    check(ntasi_rtkit_runtime_init(&runtime, &asc, &g_runtime_ops, &fake, 8) == 0,
          "odd-mgmt runtime init");
    check(ntasi_rtkit_runtime_boot(&runtime) == NTASI_RTKIT_RUNTIME_OK,
          "an unknown management type does not abort the boot");
    check(runtime.unexpected_mgmt_messages == 1 &&
              runtime.last_unexpected_mgmt_type == 0x3f,
          "it is counted and its type recorded");
    check(runtime.iop_power == NTASI_RTKIT_POWER_ON && runtime.ap_power_acked,
          "and the handshake still completes on both sides");
}

/*
 * The two release shapes, which differ only on a core whose CPU_CONTROL
 * carries an inherited bit.  m1n1's asc_cpu_start() is set32 (src/asc.c:70)
 * and preserves it forever; Linux's writel(RUN) (apple.c:1115) clears it.
 * On J414s the core accepts the run bit and never runs, so which of the two
 * was used has to be a recorded fact rather than a code-reading exercise.
 */
static void test_the_release_shape_is_selectable_and_recorded(void)
{
    struct fake_runtime fake;
    struct ntasi_asc_transport asc;
    struct ntasi_rtkit_runtime runtime;

    /* Read-modify-write: an inherited bit survives. */
    memset(&fake, 0, sizeof(fake));
    fake.cpu_control = 0x00000021u; /* some inherited bits, START clear */
    prepare_successful_boot(&fake);
    check(ntasi_asc_init(&asc, &g_asc_ops, &fake, 8) == 0, "rmw ASC init");
    check(ntasi_rtkit_runtime_init(&runtime, &asc, &g_runtime_ops, &fake, 16) == 0,
          "rmw runtime init");
    runtime.cpu_start_exclusive = false;
    check(ntasi_rtkit_runtime_boot(&runtime) == 0, "rmw boot succeeds");
    check(fake.cpu_control == 0x00000031u,
          "the read-modify-write preserves every inherited bit");
    check(runtime.cpu_control_before_start == 0x00000021u &&
              runtime.cpu_control_written == 0x00000031u &&
              runtime.cpu_control_readback == 0x00000031u,
          "and the before/written/readback triple is recorded");

    /* Plain write: the inherited bits are cleared, as Linux does. */
    memset(&fake, 0, sizeof(fake));
    fake.cpu_control = 0x00000021u;
    prepare_successful_boot(&fake);
    check(ntasi_asc_init(&asc, &g_asc_ops, &fake, 8) == 0, "plain ASC init");
    check(ntasi_rtkit_runtime_init(&runtime, &asc, &g_runtime_ops, &fake, 16) == 0,
          "plain runtime init");
    runtime.cpu_start_exclusive = true;
    check(ntasi_rtkit_runtime_boot(&runtime) == 0, "plain boot succeeds");
    check(fake.cpu_control == NTASI_ASC_CPU_CONTROL_START,
          "the plain write leaves ONLY the run bit, as apple.c:1115 does");
    check(runtime.cpu_control_before_start == 0x00000021u &&
              runtime.cpu_control_written == NTASI_ASC_CPU_CONTROL_START,
          "and the record shows what was displaced");
}

/*
 * THE EXACT BYTES OF THE FIRST MANAGEMENT MESSAGE.
 *
 * One message is sent before the coprocessor is expected to answer, and on
 * J414s zero replies have ever come back -- so whether that message is even
 * correctly formed has to be a pinned fact rather than an assumption.
 *
 * Linux drivers/soc/apple/rtkit.c: apple_rtkit_wake() builds
 * FIELD_PREP(APPLE_RTKIT_MGMT_PWR_STATE, APPLE_RTKIT_PWR_STATE_INIT) with
 * PWR_STATE = GENMASK_ULL(15,0) and INIT = 0x220 (rtkit.c:15, 54, 934), then
 * apple_rtkit_management_send() ORs in
 * FIELD_PREP(APPLE_RTKIT_MGMT_TYPE, APPLE_RTKIT_MGMT_SET_IOP_PWR_STATE) with
 * TYPE = GENMASK_ULL(59,52) and SET_IOP_PWR_STATE = 6 (rtkit.c:28, 34, 109),
 * and sends it on APPLE_RTKIT_EP_MGMT = 0 (rtkit.c:19).
 *
 * m1n1 src/rtkit.c:679-681 composes the identical value.
 *
 * The mailbox then places payload in A2I_SEND0 and the endpoint in the low 32
 * bits of A2I_SEND1 (Linux drivers/soc/apple/mailbox.c:156-158 with
 * APPLE_MBOX_MSG1_MSG = GENMASK(31,0); m1n1 src/asc.c:122-123).
 */
static void test_the_first_management_message_is_byte_exact(void)
{
    struct fake_runtime fake;
    struct ntasi_asc_transport asc;
    struct ntasi_rtkit_runtime runtime;

    memset(&fake, 0, sizeof(fake));
    check(ntasi_asc_init(&asc, &g_asc_ops, &fake, 2) == 0, "wire ASC init");
    check(ntasi_rtkit_runtime_init(&runtime, &asc, &g_runtime_ops, &fake, 2) == 0,
          "wire runtime init");
    /* No HELLO queued: the boot times out, but the message is still sent. */
    check(ntasi_rtkit_runtime_boot(&runtime) == NTASI_RTKIT_RUNTIME_ERR_TIMEOUT,
          "silent coprocessor still times out");
    check(fake.outgoing_count == 1, "exactly one message before any reply");
    check(fake.outgoing[0].payload == UINT64_C(0x0060000000000220),
          "SET_IOP_PWR_STATE(INIT) is (6 << 52) | 0x220, byte-for-byte what "
          "apple_rtkit_wake() puts on the wire");
    check(fake.outgoing[0].endpoint == 0,
          "and it goes to endpoint 0, APPLE_RTKIT_EP_MGMT");
    /* The field split, so a wrong shift cannot hide behind a right total. */
    check((fake.outgoing[0].payload >> 52) == 6,
          "management type occupies GENMASK(59,52) and reads 6");
    check((fake.outgoing[0].payload & 0xffffu) == 0x220,
          "power state occupies GENMASK(15,0) and reads INIT (0x220)");
    check((fake.outgoing[0].payload &
           ~((UINT64_C(0xff) << 52) | UINT64_C(0xffff))) == 0,
          "and no other bit is set: nothing stray rides along");
}

/*
 * THE FOUR BRING-UP SHAPES, AND THAT THEY ARE ACTUALLY DIFFERENT.
 *
 * Linux apple_nvme_reset_work() picks one of two shapes on the run bit
 * (drivers/nvme/host/apple.c:1100-1121):
 *
 *   halted  -> reset, writel(RUN), apple_rtkit_boot().  apple_rtkit_boot()
 *              TRANSMITS NOTHING before HELLO (drivers/soc/apple/rtkit.c:
 *              817-838): it waits on epmap_completion, then on
 *              iop_pwr_ack_completion, and only then sends SET_AP_PWR_STATE.
 *   running -> apple_rtkit_wake(), which sends SET_IOP_PWR_STATE(INIT) and
 *              NEVER WRITES CPU_CONTROL (rtkit.c:920-942).
 *
 * m1n1 blends both halves into one shape (src/rtkit.c:496-509) and boots this
 * silicon that way, which is why the blend stays available as mode 0 -- but it
 * made the two Linux shapes unrepresentable, and a bring-up whose record
 * cannot say which shape it attempted is a bring-up that cannot be reasoned
 * about.
 */
static void test_the_boot_mode_selects_the_reference_shape(void)
{
    struct fake_runtime fake;
    struct ntasi_asc_transport asc;
    struct ntasi_rtkit_runtime runtime;

    /* COLD: the core is released, and NOTHING is transmitted before HELLO. */
    memset(&fake, 0, sizeof(fake));
    fake.boot_on_release = true;
    check(ntasi_asc_init(&asc, &g_asc_ops, &fake, 8) == 0, "cold ASC init");
    check(ntasi_rtkit_runtime_init(&runtime, &asc, &g_runtime_ops, &fake, 16) ==
              0, "cold runtime init");
    runtime.boot_mode = NTASI_RTKIT_BOOT_MODE_COLD;
    runtime.cpu_start_exclusive = true;
    check(ntasi_rtkit_runtime_boot(&runtime) == 0, "cold boot succeeds");
    check(fake.cpu_control == NTASI_ASC_CPU_CONTROL_START && fake.cpu_writes == 1,
          "the cold path releases the core exactly once, as apple.c:1115 does");
    check(ntasi_rtkit_mgmt_type(fake.outgoing[0].payload) ==
              NTASI_RTKIT_MGMT_HELLO_ACK,
          "THE FIRST THING THE COLD PATH TRANSMITS IS THE HELLO ACK: no "
          "SET_IOP_PWR_STATE precedes the coprocessor's own HELLO");
    check(fake.outgoing_count == 8 && runtime.messages_sent == 8,
          "and the whole cold boot is one message shorter than the blend");
    check(runtime.stale_messages_drained == 0,
          "an empty mailbox drains to nothing");

    /* COLD with junk already queued: apple_rtkit_reinit()'s mailbox teardown. */
    memset(&fake, 0, sizeof(fake));
    fake.boot_on_release = true;
    enqueue(&fake, NTASI_RTKIT_EP_MGMT, typed(0x3f) | UINT64_C(0xdead));
    enqueue(&fake, NTASI_RTKIT_EP_MGMT, typed(0x3f) | UINT64_C(0xbeef));
    check(ntasi_asc_init(&asc, &g_asc_ops, &fake, 8) == 0, "drain ASC init");
    check(ntasi_rtkit_runtime_init(&runtime, &asc, &g_runtime_ops, &fake, 16) ==
              0, "drain runtime init");
    runtime.boot_mode = NTASI_RTKIT_BOOT_MODE_COLD;
    check(ntasi_rtkit_runtime_boot(&runtime) == 0,
          "stale traffic ahead of HELLO does not derail a cold boot");
    check(runtime.stale_messages_drained == 2 &&
              runtime.stale_first_payload == (typed(0x3f) | UINT64_C(0xdead)) &&
              runtime.stale_first_endpoint == NTASI_RTKIT_EP_MGMT,
          "the drain reports what it discarded, which is the only evidence "
          "that the coprocessor was alive before we released it");
    check(runtime.messages_received == 5,
          "and drained messages are NOT counted as handshake traffic");

    /* WAKE: CPU_CONTROL is never written, and INIT is what wakes the core. */
    memset(&fake, 0, sizeof(fake));
    fake.cpu_control = NTASI_ASC_CPU_CONTROL_START; /* already executing */
    prepare_successful_boot(&fake);
    check(ntasi_asc_init(&asc, &g_asc_ops, &fake, 8) == 0, "wake ASC init");
    check(ntasi_rtkit_runtime_init(&runtime, &asc, &g_runtime_ops, &fake, 16) ==
              0, "wake runtime init");
    runtime.boot_mode = NTASI_RTKIT_BOOT_MODE_WAKE;
    check(ntasi_rtkit_runtime_boot(&runtime) == 0, "wake boot succeeds");
    check(fake.cpu_writes == 0,
          "THE WAKE PATH NEVER TOUCHES CPU_CONTROL, as rtkit.c:920-942 does not");
    check(runtime.cpu_control_written == 0 &&
              runtime.cpu_control_before_start == NTASI_ASC_CPU_CONTROL_START,
          "and the record distinguishes 'not written' from 'wrote zero'");
    check(fake.outgoing[0].payload == UINT64_C(0x0060000000000220),
          "the wake path opens with SET_IOP_PWR_STATE(INIT)");
    check(runtime.stale_messages_drained == 0,
          "the wake path does not drain: a live core's queued HELLO is the "
          "handshake, not leftovers");

    /* ALREADY_RELEASED: AppleAgxGpu has already released ASC before it creates
     * the RTKit transport, so the runtime must only observe the live core and
     * wait for the firmware to open with HELLO. */
    memset(&fake, 0, sizeof(fake));
    fake.cpu_control = NTASI_ASC_CPU_CONTROL_START; /* already executing */
    prepare_successful_boot(&fake);
    check(ntasi_asc_init(&asc, &g_asc_ops, &fake, 8) == 0,
          "already-released ASC init");
    check(ntasi_rtkit_runtime_init(&runtime, &asc, &g_runtime_ops, &fake, 16) ==
              0, "already-released runtime init");
    runtime.boot_mode = NTASI_RTKIT_BOOT_MODE_ALREADY_RELEASED;
    check(ntasi_rtkit_runtime_boot(&runtime) == 0,
          "already-released boot succeeds");
    check(fake.cpu_writes == 0,
          "the already-released path never writes CPU_CONTROL");
    check(runtime.cpu_control_written == 0 &&
              runtime.cpu_control_before_start == NTASI_ASC_CPU_CONTROL_START &&
              runtime.cpu_control_readback == NTASI_ASC_CPU_CONTROL_START,
          "the already-released record proves the live CPU was only sampled");
    check(fake.outgoing_count == 8 &&
              ntasi_rtkit_mgmt_type(fake.outgoing[0].payload) ==
                  NTASI_RTKIT_MGMT_HELLO_ACK,
          "the already-released path sends no IOP INIT before HELLO");

    /* Mode 0 stays the historical blend, so callers that never set it remain
     * unaffected. */
    memset(&fake, 0, sizeof(fake));
    prepare_successful_boot(&fake);
    check(ntasi_asc_init(&asc, &g_asc_ops, &fake, 8) == 0, "blend ASC init");
    check(ntasi_rtkit_runtime_init(&runtime, &asc, &g_runtime_ops, &fake, 16) ==
              0, "blend runtime init");
    check(runtime.boot_mode == NTASI_RTKIT_BOOT_MODE_M1N1,
          "init leaves the historical shape selected");
    check(ntasi_rtkit_runtime_boot(&runtime) == 0, "blend boot succeeds");
    check(fake.cpu_writes == 1 && fake.outgoing_count == 9 &&
              fake.outgoing[0].payload == UINT64_C(0x0060000000000220),
          "the blend still releases the core AND transmits INIT");
}

/*
 * MEASURED ON HARDWARE, 2026-08-03, J414s / M2 Pro, telemetry record v14.
 *
 * The cold RTKit boot's very first message was endpoint 1 (EP_CRASHLOG) with
 * payload 0x00104103d9870000 -- a crashlog buffer request naming an IOVA the
 * coprocessor already held from the previous owner. The boot rejected it and
 * returned ERR_PROTOCOL at WAIT_HELLO, so AppleNvme's whole StartHardware died
 * on the first message rather than on the absence of HELLO. Neither Linux nor
 * m1n1 requires HELLO to arrive first; both dispatch on the endpoint.
 */
static void test_traffic_before_hello_does_not_fail_the_boot(void)
{
    struct fake_runtime fake;
    struct ntasi_asc_transport asc;
    struct ntasi_rtkit_runtime runtime;

    memset(&fake, 0, sizeof(fake));
    /* The exact shape seen on hardware, ahead of everything else. */
    enqueue(&fake, NTASI_RTKIT_EP_CRASHLOG, UINT64_C(0x00104103d9870000));
    prepare_successful_boot_without_crashlog(&fake);
    check(ntasi_asc_init(&asc, &g_asc_ops, &fake, 8) == 0, "ASC init");
    check(ntasi_rtkit_runtime_init(&runtime, &asc, &g_runtime_ops, &fake, 32) == 0,
          "runtime init");
    check(ntasi_rtkit_runtime_boot(&runtime) == NTASI_RTKIT_RUNTIME_OK,
          "a pre-HELLO crashlog message must not fail the boot");
    check(runtime.booted, "runtime booted");
    check(runtime.unexpected_mgmt_messages == 1,
          "the serviced message is counted, not silently dropped");
    check(runtime.inherited_buffers ==
              (UINT32_C(1) << NTASI_RTKIT_EP_CRASHLOG) &&
              runtime.crashlog.device_address == UINT64_C(0x103d9870000) &&
              runtime.crashlog.cpu_address == NULL && fake.allocations == 0,
          "the pre-HELLO inherited buffer is acknowledged without allocation");
    check(fake.outgoing_count == 9 &&
              fake.outgoing[1].endpoint == NTASI_RTKIT_EP_CRASHLOG &&
              fake.outgoing[1].payload == UINT64_C(0x00104103d9870000),
          "the pre-HELLO inherited buffer request is answered in place");
    check(runtime.boot_step == NTASI_RTKIT_BOOT_STEP_DONE, "boot completed");
}

/*
 * ...and the budget is real: absorbing must not become hanging. A coprocessor
 * that talks forever without ever saying HELLO still fails, and it fails as
 * ERR_PROTOCOL rather than as a timeout, so the record keeps saying "it talked
 * but never introduced itself".
 */
static void test_endless_traffic_without_hello_still_fails(void)
{
    struct fake_runtime fake;
    struct ntasi_asc_transport asc;
    struct ntasi_rtkit_runtime runtime;
    unsigned int index;

    memset(&fake, 0, sizeof(fake));
    for (index = 0; index < NTASI_RTKIT_PRE_HELLO_MESSAGE_BUDGET + 2u; ++index)
        enqueue(&fake, NTASI_RTKIT_EP_CRASHLOG, UINT64_C(0x00104103d9870000));
    check(ntasi_asc_init(&asc, &g_asc_ops, &fake, 8) == 0, "ASC init");
    check(ntasi_rtkit_runtime_init(&runtime, &asc, &g_runtime_ops, &fake, 32) == 0,
          "runtime init");
    check(ntasi_rtkit_runtime_boot(&runtime) == NTASI_RTKIT_RUNTIME_ERR_PROTOCOL,
          "endless non-HELLO traffic must still fail closed");
    check(runtime.unexpected_mgmt_messages >
              NTASI_RTKIT_PRE_HELLO_MESSAGE_BUDGET,
          "the budget must be what stopped it");
}

/*
 * A buffer request that NAMES an IOVA means the coprocessor already owns that
 * region -- which is exactly what an inherited, still-running coprocessor says
 * when a new owner re-initialises the mailbox under it. Measured on J414s
 * 2026-08-03: EP_CRASHLOG payload 0x00104103d9870000 = 4 pages at IOVA
 * 0x103d9870000, held over from Mu's session.
 *
 * This used to return ERR_BUFFER, and AppleNvme's NvmeService() turns any
 * negative service status except CRASHED into adapter->Fatal -- so a logging
 * endpoint's buffer negotiation could kill a healthy NVMe bring-up. Linux's
 * apple_rtkit_common_rx_get_buffer() uses a supplied address instead of
 * allocating; so do we now, and we never dereference it.
 */
static void test_inherited_buffer_request_is_acknowledged(void)
{
    struct fake_runtime fake;
    struct ntasi_asc_transport asc;
    struct ntasi_rtkit_runtime runtime;
    int status;

    memset(&fake, 0, sizeof(fake));
    enqueue(&fake, NTASI_RTKIT_EP_CRASHLOG, UINT64_C(0x00104103d9870000));
    check(ntasi_asc_init(&asc, &g_asc_ops, &fake, 8) == 0, "ASC init");
    check(ntasi_rtkit_runtime_init(&runtime, &asc, &g_runtime_ops, &fake, 16) == 0,
          "runtime init");
    status = ntasi_rtkit_runtime_service(&runtime, NULL);
    check(status == NTASI_RTKIT_RUNTIME_OK,
          "an inherited-buffer request must be acknowledged, not ERR_BUFFER");
    check(runtime.inherited_buffers ==
              (UINT32_C(1) << NTASI_RTKIT_EP_CRASHLOG),
          "the inherited endpoint is recorded");
    check(runtime.crashlog.device_address == UINT64_C(0x103d9870000),
          "the coprocessor's own IOVA is what gets recorded");
    check(runtime.crashlog.cpu_address == NULL,
          "an inherited buffer must never be allocated or mapped by us");
    check(!runtime.crashed, "a buffer request is negotiation, not a crash");
}


/* J813 DCP: Linux's t8142 rtkit_ops behaviour, behind compat_flags
 * (AppleDisplay/tests/DIRECT-SESSION-FAILURE-MODEL.md items 1-8). */
_Static_assert(offsetof(struct ntasi_rtkit_runtime, compat_flags) ==
                   offsetof(struct ntasi_rtkit_runtime, cpu_start_exclusive) + 1,
               "compat_flags lives in the padding after cpu_start_exclusive");
_Static_assert(offsetof(struct ntasi_rtkit_runtime, boot_mode) ==
                   offsetof(struct ntasi_rtkit_runtime, cpu_start_exclusive) + 4,
               "boot_mode did not move");

/* A firmware-placed crashlog was never mapped by us: the crash hook gets
 * its device address and a NULL CPU address, and must not dereference it. */
static void compat_crashed(void *opaque,
                           const struct ntasi_rtkit_shared_buffer *crashlog)
{
    struct fake_runtime *fake = opaque;

    check(crashlog->cpu_address == NULL &&
              crashlog->device_address == UINT64_C(0x103d9870000),
          "placed crashlog reaches the crash hook unmapped");
    fake->crash_called = true;
}

static void compat_runtime(struct fake_runtime *fake,
                           struct ntasi_asc_transport *asc,
                           struct ntasi_rtkit_runtime *runtime, uint8_t flags)
{
    struct ntasi_rtkit_runtime_ops ops = g_runtime_ops;

    ops.crashed = compat_crashed;
    memset(fake, 0, sizeof(*fake));
    check(ntasi_asc_init(asc, &g_asc_ops, fake, 8) == 0, "compat ASC init");
    check(ntasi_rtkit_runtime_init(runtime, asc, &ops, fake, 16) == 0,
          "compat runtime init");
    runtime->compat_flags = flags;
}

static int compat_service_one(struct fake_runtime *fake,
                              struct ntasi_rtkit_runtime *runtime,
                              uint8_t endpoint, uint64_t payload)
{
    enqueue(fake, endpoint, payload);
    return ntasi_rtkit_runtime_service(runtime, NULL);
}

static void test_linux_dcp_t8142_compat(void)
{
    const uint8_t on = NTASI_RTKIT_COMPAT_LINUX_DCP_T8142;
    struct fake_runtime fake;
    struct ntasi_asc_transport asc;
    struct ntasi_rtkit_runtime runtime;
    const uint64_t placed_crashlog = UINT64_C(0x00104103d9870000);
    const uint64_t oslog_placed = (UINT64_C(1) << 56) | (UINT64_C(0x2000) << 36) |
                                  (UINT64_C(0x10007000000) >> 12);
    const uint64_t oslog_log = UINT64_C(2) << 56;

    /* 1. Placed buffer: recorded, NOT answered; the next crashlog request is
     * a crash. Without the flag the historical reply is still sent. */
    compat_runtime(&fake, &asc, &runtime, on);
    check(compat_service_one(&fake, &runtime, NTASI_RTKIT_EP_CRASHLOG,
                             placed_crashlog) == NTASI_RTKIT_RUNTIME_OK,
          "placed crashlog accepted");
    check(fake.outgoing_count == 0, "placed buffer gets no reply on t8142");
    check(runtime.crashlog.device_address == UINT64_C(0x103d9870000) &&
              runtime.crashlog.cpu_address == NULL && fake.allocations == 0,
          "placed buffer recorded, never allocated");
    check(compat_service_one(&fake, &runtime, NTASI_RTKIT_EP_CRASHLOG,
                             placed_crashlog) == NTASI_RTKIT_RUNTIME_ERR_CRASHED &&
              runtime.crashed && fake.crash_called,
          "a later crashlog request after a placed buffer is a crash");
    compat_runtime(&fake, &asc, &runtime, 0);
    check(compat_service_one(&fake, &runtime, NTASI_RTKIT_EP_CRASHLOG,
                             placed_crashlog) == NTASI_RTKIT_RUNTIME_OK &&
              fake.outgoing_count == 1,
          "flags off: the historical reply is unchanged");

    /* 2. Placed OSLog buffer and OSLog log traffic. */
    compat_runtime(&fake, &asc, &runtime, on);
    check(compat_service_one(&fake, &runtime, NTASI_RTKIT_EP_OSLOG,
                             oslog_placed) == NTASI_RTKIT_RUNTIME_OK &&
              fake.outgoing_count == 0 &&
              runtime.oslog.device_address == UINT64_C(0x10007000000) &&
              runtime.oslog.size == 0x2000,
          "placed OSLog buffer recorded, not answered");
    check(compat_service_one(&fake, &runtime, NTASI_RTKIT_EP_OSLOG, oslog_log) ==
                  NTASI_RTKIT_RUNTIME_OK &&
              fake.outgoing_count == 0,
          "OSLog log is not acked on t8142");
    compat_runtime(&fake, &asc, &runtime, 0);
    check(compat_service_one(&fake, &runtime, NTASI_RTKIT_EP_OSLOG,
                             oslog_placed) == NTASI_RTKIT_RUNTIME_ERR_BUFFER,
          "flags off: placed OSLog still refused");
    check(compat_service_one(&fake, &runtime, NTASI_RTKIT_EP_OSLOG, oslog_log) ==
              NTASI_RTKIT_RUNTIME_ERR_PROTOCOL,
          "flags off: OSLog log still a protocol error");

    /* 3. Unknown system types tolerated; known echoes unchanged. */
    compat_runtime(&fake, &asc, &runtime, on);
    check(compat_service_one(&fake, &runtime, NTASI_RTKIT_EP_SYSLOG, typed(3)) ==
                  NTASI_RTKIT_RUNTIME_OK &&
              fake.outgoing_count == 0,
          "unknown syslog type tolerated without reply");
    check(compat_service_one(&fake, &runtime, NTASI_RTKIT_EP_IOREPORT,
                             typed(0x8) | 0x1234) == NTASI_RTKIT_RUNTIME_OK &&
              fake.outgoing_count == 1 &&
              fake.outgoing[0].payload == (typed(0x8) | 0x1234),
          "ioreport 0x8 still echoed");
    check(compat_service_one(&fake, &runtime, NTASI_RTKIT_EP_SYSLOG,
                             typed(5) | 7) == NTASI_RTKIT_RUNTIME_OK &&
              fake.outgoing_count == 2 &&
              fake.outgoing[1].payload == (typed(5) | 7),
          "syslog log still echoed");
    compat_runtime(&fake, &asc, &runtime, 0);
    check(compat_service_one(&fake, &runtime, NTASI_RTKIT_EP_SYSLOG, typed(3)) ==
              NTASI_RTKIT_RUNTIME_ERR_PROTOCOL,
          "flags off: unknown syslog type still a protocol error");

    /* 4. A repeated, larger buffer request is refused without a reply. */
    compat_runtime(&fake, &asc, &runtime, on);
    check(compat_service_one(&fake, &runtime, NTASI_RTKIT_EP_SYSLOG,
                             typed(1) | (UINT64_C(1) << 44)) ==
                  NTASI_RTKIT_RUNTIME_OK &&
              fake.outgoing_count == 1 && fake.allocations == 1,
          "first syslog buffer allocated and answered");
    check(compat_service_one(&fake, &runtime, NTASI_RTKIT_EP_SYSLOG,
                             typed(1) | (UINT64_C(1) << 44)) ==
                  NTASI_RTKIT_RUNTIME_OK &&
              fake.outgoing_count == 2,
          "identical geometry answered again");
    check(compat_service_one(&fake, &runtime, NTASI_RTKIT_EP_SYSLOG,
                             typed(1) | (UINT64_C(2) << 44)) ==
                  NTASI_RTKIT_RUNTIME_OK &&
              fake.outgoing_count == 2 && fake.allocations == 1,
          "a larger repeat is refused, never answered with the small buffer");
}

static void test_linux_dcp_t8142_startep_order(void)
{
    static const uint8_t ascending[] = {1, 2, 3, 4, 8, 0x0a};
    static const uint8_t historical[] = {3, 1, 2, 4, 8, 0x0a};
    for (int pass = 0; pass < 2; ++pass) {
        struct fake_runtime fake;
        struct ntasi_asc_transport asc;
        struct ntasi_rtkit_runtime runtime;
        uint64_t hello = typed(NTASI_RTKIT_MGMT_HELLO) | NTASI_RTKIT_MIN_VERSION |
                         (uint64_t)NTASI_RTKIT_MAX_VERSION << 16;
        uint32_t endpoints = 1u | 1u << 1 | 1u << 2 | 1u << 3 | 1u << 4 |
                             1u << 8 | 1u << 0x0a;
        unsigned int starts = 0;

        compat_runtime(&fake, &asc, &runtime,
                       pass ? NTASI_RTKIT_COMPAT_LINUX_DCP_T8142 : 0);
        fake.cpu_control = NTASI_ASC_CPU_CONTROL_START; /* live DCP */
        enqueue(&fake, NTASI_RTKIT_EP_MGMT, hello);
        enqueue(&fake, NTASI_RTKIT_EP_MGMT, epmap(endpoints, true));
        enqueue(&fake, NTASI_RTKIT_EP_MGMT, power(7, NTASI_RTKIT_POWER_ON));
        enqueue(&fake, NTASI_RTKIT_EP_MGMT, power(0x0b, NTASI_RTKIT_POWER_ON));
        runtime.boot_mode = NTASI_RTKIT_BOOT_MODE_WAKE;
        check(ntasi_rtkit_runtime_boot(&runtime) == 0, "compat wake boot");
        check(fake.cpu_writes == 0, "the wake path never writes CPU_CONTROL");
        for (unsigned int i = 0; i < fake.outgoing_count; ++i) {
            const struct ntasi_asc_message *m = &fake.outgoing[i];
            if (m->endpoint != NTASI_RTKIT_EP_MGMT ||
                ntasi_rtkit_mgmt_type(m->payload) != 5)
                continue;
            check(starts < 6, "six system endpoints started");
            check((uint8_t)(m->payload >> 32) ==
                      (pass ? ascending : historical)[starts],
                  pass ? "t8142 starts system endpoints in ascending order"
                       : "flags off: the historical order is unchanged");
            starts++;
        }
        check(starts == 6, "every advertised system endpoint started");
    }
}

static void test_warm_restart_epmap_reply(void)
{
    struct fake_runtime fake;
    struct ntasi_asc_transport asc;
    struct ntasi_rtkit_runtime runtime;
    const uint32_t ep0_map = 0x51du;
    const uint32_t ep1_map = UINT32_C(1) << 0;
    unsigned int hello_ack = 0;
    unsigned int epmap_replies = 0;
    uint64_t first_epmap = 0;
    uint64_t second_epmap = 0;

    memset(&fake, 0, sizeof(fake));
    fake.boot_on_release = true;
    fake.warm_epmap_boot = true;
    check(ntasi_asc_init(&asc, &g_asc_ops, &fake, 8) == 0,
          "warm EPMAP ASC init");
    check(ntasi_rtkit_runtime_init(&runtime, &asc, &g_runtime_ops, &fake, 16) ==
              0, "warm EPMAP runtime init");
    /* Model a client that already started application endpoint 0x20. */
    runtime.started_endpoints[1] = ep1_map;

    check(ntasi_rtkit_runtime_warm_restart(&runtime) == 0,
          "warm restart succeeds with base=0 !done and base=1 endpoint 0x20");
    check(runtime.booted, "warm restart leaves the runtime booted");

    /*
     * Pick the two EPMAP replies out of the outgoing stream rather than
     * indexing blindly: the cold path's exact preamble is somebody else's
     * contract and this test is only about the EPMAP words.
     */
    for (unsigned int i = 0; i < fake.outgoing_count; ++i) {
        const struct ntasi_asc_message *m = &fake.outgoing[i];

        if (m->endpoint != NTASI_RTKIT_EP_MGMT)
            continue;
        if (ntasi_rtkit_mgmt_type(m->payload) ==
            NTASI_RTKIT_MGMT_HELLO_ACK && hello_ack == 0) {
            hello_ack = i + 1u;
        }
        if (ntasi_rtkit_mgmt_type(m->payload) == NTASI_RTKIT_MGMT_EPMAP) {
            if (epmap_replies == 0)
                first_epmap = m->payload;
            else if (epmap_replies == 1)
                second_epmap = m->payload;
            epmap_replies++;
        }
    }
    check(hello_ack != 0, "warm restart acked HELLO");
    check(epmap_replies == 2, "warm restart answered both EPMAP parts");

    /* base == 0, DONE clear: MORE set, and bit 1 forced on. */
    check(((first_epmap >> NTASI_RTKIT_EPMAP_BASE_SHIFT) & 0x7u) == 0u,
          "first EPMAP reply carries base 0");
    check((first_epmap & NTASI_RTKIT_EPMAP_DONE) == 0,
          "first EPMAP reply is not the final part");
    check((first_epmap & UINT64_C(0xffffffff)) ==
              (UINT64_C(1) | (uint64_t)ep0_map | (UINT64_C(1) << 1)),
          "base=0 !done echoes 0x51d | (1<<1) = 0x51f with MORE set");

    /* base == 1, DONE set: started mask, endpoint 0x20 does NOT fail it. */
    check(((second_epmap >> NTASI_RTKIT_EPMAP_BASE_SHIFT) & 0x7u) == 1u,
          "second EPMAP reply carries base 1");
    check((second_epmap & NTASI_RTKIT_EPMAP_DONE) != 0,
          "second EPMAP reply is the final part");
    check((second_epmap & UINT64_C(0xffffffff)) == (uint64_t)ep1_map,
          "base=1 done echoes started_endpoints[1] & bitmap (endpoint 0x20)");
}

int main(void)
{
    test_the_first_management_message_is_byte_exact();
    test_the_boot_mode_selects_the_reference_shape();
    test_boot_service_and_sleep();
    test_sleep_drains_interleaved_application_messages();
    test_the_release_shape_is_selectable_and_recorded();
    test_boot_step_trace_separates_the_timeout_sites();
    test_missing_ap_power_ack_is_reported_not_fatal();
    test_application_message_is_not_discarded_during_ap_power_wait();
    test_application_endpoints_require_advertisement_and_power();
    test_unknown_management_message_is_counted_not_fatal();
    test_fail_closed_paths();
    test_traffic_before_hello_does_not_fail_the_boot();
    test_endless_traffic_without_hello_still_fails();
    test_inherited_buffer_request_is_acknowledged();
    test_linux_dcp_t8142_compat();
    test_linux_dcp_t8142_startep_order();
    test_warm_restart_epmap_reply();
    puts("apple-rtkit-runtime: boot/system-buffer/service/sleep contract passed");
    return 0;
}
