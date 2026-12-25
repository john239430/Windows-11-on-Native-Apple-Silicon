/* SPDX-License-Identifier: MIT */
#include "../AppleNvmeControllerCore.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define FAKE_MMIO_SIZE UINT32_C(0x2a000)
#define FAKE_MMIO_WORDS (FAKE_MMIO_SIZE / sizeof(uint32_t))
#define FAKE_LOG_CAPACITY 32u
#define ENABLE_TRACE_CAPACITY 16u

struct mmio_trace_entry {
    char operation;
    uint32_t offset;
    uint32_t value;
};

struct fixture {
    uint32_t mmio[FAKE_MMIO_WORDS];
    struct ntasi_ans_sqe admin_commands[NTASI_ANS_QUEUE_SLOTS];
    struct ntasi_ans_cqe admin_completions[NTASI_ANS_QUEUE_SLOTS];
    struct ntasi_ans_tcb admin_tcbs[NTASI_ANS_QUEUE_SLOTS];
    struct ntasi_ans_sqe io_commands[NTASI_ANS_QUEUE_SLOTS];
    struct ntasi_ans_cqe io_completions[NTASI_ANS_QUEUE_SLOTS];
    struct ntasi_ans_tcb io_tcbs[NTASI_ANS_QUEUE_SLOTS];
    uint8_t legacy_admin_commands[16u * NTASI_ANS_SQE_SIZE];
    struct ntasi_ans_cqe legacy_admin_completions[16];
    uint8_t legacy_io_commands[16u * 128u];
    struct ntasi_ans_cqe legacy_io_completions[16];
    struct ntasi_ans_controller controller;
    struct ntasi_ans_queue_memory admin;
    struct ntasi_ans_queue_memory io;
    uint8_t submitted_opcodes[FAKE_LOG_CAPACITY];
    uint32_t submitted_count;
    uint32_t service_count;
    uint32_t read_barriers;
    uint32_t write_barriers;
    uint32_t synchronizations;
    uint32_t admin_cq_doorbells;
    uint32_t io_cq_doorbells;
    uint32_t interrupt_count;
    bool forbid_legacy_controls;
    uint16_t completion_code;
    uint16_t completion_tag;
    uint32_t tcb_status;
    uint32_t tcb_invalidation_count;
    uint64_t completion_result;
    bool complete_commands;
    bool interrupt_on_completion;
    bool mutate_on_read_barrier;
    struct ntasi_ans_cqe *barrier_entry;
    uint64_t barrier_result;
    uint16_t barrier_status;
    struct mmio_trace_entry enable_trace[ENABLE_TRACE_CAPACITY];
    uint32_t enable_trace_count;
    uint32_t fault_substage;
    uint32_t fault_operation;
    uint32_t fault_id;
};

static struct fixture g_fixture;

static void check(int condition, const char *what)
{
    if (!condition) {
        printf("apple-nvme-controller: FAIL: %s\n", what);
        exit(1);
    }
}

static uint32_t fake_read32(void *opaque, uint32_t offset)
{
    struct fixture *fixture = opaque;

    check((offset & 3u) == 0 && offset < FAKE_MMIO_SIZE,
          "aligned in-range MMIO read");
    check(!fixture->forbid_legacy_controls ||
              (offset != NTASI_ANS_REG_LINEAR_SQ_CTRL &&
               offset != NTASI_ANS_REG_UNKNOWN_CTRL),
          "secure-BAR start never reads a deleted ANS2 control");
    if ((offset == NTASI_ANS_REG_CAP ||
         offset == NTASI_ANS_REG_CAP + 4u) &&
        fixture->enable_trace_count < ENABLE_TRACE_CAPACITY) {
        struct mmio_trace_entry *entry =
            &fixture->enable_trace[fixture->enable_trace_count++];
        entry->operation = 'R';
        entry->offset = offset;
        entry->value = fixture->mmio[offset / sizeof(uint32_t)];
    }
    if (offset == NTASI_ANS_REG_NVMMU_TCB_STAT)
        return fixture->tcb_status;
    return fixture->mmio[offset / sizeof(uint32_t)];
}

static void complete_queue(struct fixture *fixture,
                           struct ntasi_ans_controller_queue *queue,
                           uint32_t submitted_slot)
{
    struct ntasi_ans_sqe *command = (struct ntasi_ans_sqe *)(
        (uint8_t *)queue->memory.commands +
        (size_t)submitted_slot * queue->command_stride);
    struct ntasi_ans_cqe *completion =
        &queue->memory.completions[queue->completion.head];

    if (fixture->submitted_count < FAKE_LOG_CAPACITY)
        fixture->submitted_opcodes[fixture->submitted_count] = command->opcode;
    fixture->submitted_count++;
    if (!fixture->complete_commands)
        return;
    memset(completion, 0, sizeof(*completion));
    completion->result = fixture->completion_result;
    completion->tag = fixture->completion_tag;
    completion->status = (uint16_t)((fixture->completion_code << 1) |
                                    queue->completion.phase);
}

static void fake_write32(void *opaque, uint32_t offset, uint32_t value)
{
    struct fixture *fixture = opaque;
    bool command_doorbell = false;

    check((offset & 3u) == 0 && offset < FAKE_MMIO_SIZE,
          "aligned in-range MMIO write");
    check(!fixture->forbid_legacy_controls ||
              (offset != NTASI_ANS_REG_LINEAR_SQ_CTRL &&
               offset != NTASI_ANS_REG_UNKNOWN_CTRL),
          "secure-BAR start never writes a deleted ANS2 control");
    fixture->mmio[offset / sizeof(uint32_t)] = value;

    if (offset == NTASI_ANS_REG_CC) {
        if (fixture->enable_trace_count < ENABLE_TRACE_CAPACITY) {
            struct mmio_trace_entry *entry =
                &fixture->enable_trace[fixture->enable_trace_count++];
            entry->operation = 'W';
            entry->offset = offset;
            entry->value = value;
        }
        uint32_t *csts =
            &fixture->mmio[NTASI_ANS_REG_CSTS / sizeof(uint32_t)];

        if ((value & NTASI_ANS_CC_EN) != 0)
            *csts |= NTASI_ANS_CSTS_RDY;
        else
            *csts &= ~NTASI_ANS_CSTS_RDY;
        if ((value & NTASI_ANS_CC_SHN_MASK) ==
            (NTASI_ANS_CC_SHN_NORMAL << NTASI_ANS_CC_SHN_SHIFT)) {
            *csts &= ~NTASI_ANS_CSTS_SHST_MASK;
            *csts |= NTASI_ANS_CSTS_SHST_DONE <<
                     NTASI_ANS_CSTS_SHST_SHIFT;
        }
    } else if (offset == NTASI_ANS_REG_NVMMU_TCB_INVAL) {
        fixture->tcb_invalidation_count++;
    } else if (offset == NTASI_ANS_REG_DB_LINEAR_ASQ) {
        complete_queue(fixture, &fixture->controller.admin, value);
        command_doorbell = true;
    } else if (offset == NTASI_ANS_REG_DB_LINEAR_IOSQ) {
        complete_queue(fixture, &fixture->controller.io, value);
        command_doorbell = true;
    } else if (offset == NTASI_ANS_REG_DB_ASQ) {
        uint32_t slot = value == 0 ? fixture->controller.admin.depth - 1u
                                   : value - 1u;
        complete_queue(fixture, &fixture->controller.admin, slot);
        command_doorbell = true;
    } else if (offset == NTASI_ANS_REG_DB_IOSQ) {
        uint32_t slot = value == 0 ? fixture->controller.io.depth - 1u
                                   : value - 1u;
        complete_queue(fixture, &fixture->controller.io, slot);
        command_doorbell = true;
    } else if (offset == NTASI_ANS_REG_DB_ACQ) {
        fixture->admin_cq_doorbells++;
    } else if (offset == NTASI_ANS_REG_DB_IOCQ) {
        fixture->io_cq_doorbells++;
    }

    if (command_doorbell && fixture->interrupt_on_completion) {
        fixture->interrupt_on_completion = false;
        fixture->interrupt_count++;
        check(ntasi_ans_controller_handle_interrupt(&fixture->controller),
              "interrupt consumes and acknowledges ready completion");
    }
}

static void fake_read_barrier(void *opaque)
{
    struct fixture *fixture = opaque;

    fixture->read_barriers++;
    if (fixture->mutate_on_read_barrier) {
        check(fixture->barrier_entry != NULL,
              "barrier mutation names a completion entry");
        fixture->barrier_entry->result = fixture->barrier_result;
        fixture->barrier_entry->status = fixture->barrier_status;
        fixture->mutate_on_read_barrier = false;
    }
}

static void fake_write_barrier(void *opaque)
{
    ((struct fixture *)opaque)->write_barriers++;
}

static void fake_service(void *opaque)
{
    ((struct fixture *)opaque)->service_count++;
}

static bool fake_synchronize(
    void *opaque,
    ntasi_ans_synchronized_routine routine,
    void *context)
{
    struct fixture *fixture = opaque;

    fixture->synchronizations++;
    return routine(context);
}

static bool fake_synchronize_fail(
    void *opaque,
    ntasi_ans_synchronized_routine routine,
    void *context)
{
    struct fixture *fixture = opaque;

    (void)routine;
    (void)context;
    fixture->synchronizations++;
    return false;
}

static int fake_fault(void *opaque, uint32_t substage, uint32_t operation,
                      uint32_t offset)
{
    struct fixture *fixture = opaque;

    (void)offset;
    if (substage == fixture->fault_substage &&
        operation == fixture->fault_operation)
        return (int)fixture->fault_id;
    return 0;
}

static const struct ntasi_ans_controller_ops g_ops = {
    .read32 = fake_read32,
    .write32 = fake_write32,
    .dma_read_barrier = fake_read_barrier,
    .dma_write_barrier = fake_write_barrier,
    .service = fake_service,
    .synchronize = fake_synchronize,
    .fault = fake_fault,
};

static void fixture_reset(struct fixture *fixture)
{
    memset(fixture, 0, sizeof(*fixture));
    fixture->mmio[NTASI_ANS_REG_BOOT_STATUS / sizeof(uint32_t)] =
        NTASI_ANS_BOOT_STATUS_OK;
    fixture->mmio[NTASI_ANS_REG_UNKNOWN_CTRL / sizeof(uint32_t)] =
        NTASI_ANS_UNKCTRL_PRP_NULL_CHECK | UINT32_C(0x55);
    fixture->complete_commands = true;
    fixture->completion_result = UINT64_C(0x1122334455667788);
    fixture->admin = (struct ntasi_ans_queue_memory){
        .commands = fixture->admin_commands,
        .completions = fixture->admin_completions,
        .tcbs = fixture->admin_tcbs,
        .commands_dma = UINT64_C(0x100000),
        .completions_dma = UINT64_C(0x104000),
        .tcbs_dma = UINT64_C(0x108000),
    };
    fixture->io = (struct ntasi_ans_queue_memory){
        .commands = fixture->io_commands,
        .completions = fixture->io_completions,
        .tcbs = fixture->io_tcbs,
        .commands_dma = UINT64_C(0x10c000),
        .completions_dma = UINT64_C(0x110000),
        .tcbs_dma = UINT64_C(0x114000),
    };
}

static int start_fixture(struct fixture *fixture)
{
    return ntasi_ans_controller_start(
        &fixture->controller, &g_ops, fixture, NTASI_ANS_QUEUE_SLOTS, 16,
        &fixture->admin, &fixture->io);
}

static int start_legacy_fixture(struct fixture *fixture)
{
    fixture->admin.commands = fixture->legacy_admin_commands;
    fixture->admin.completions = fixture->legacy_admin_completions;
    fixture->admin.tcbs = NULL;
    fixture->admin.tcbs_dma = 0;
    fixture->io.commands = fixture->legacy_io_commands;
    fixture->io.completions = fixture->legacy_io_completions;
    fixture->io.tcbs = NULL;
    fixture->io.tcbs_dma = 0;
    return ntasi_ans_controller_start_variant(
        &fixture->controller, &g_ops, &ntasi_ans_hw_t8015, fixture, 16, 16,
        &fixture->admin, &fixture->io);
}

static uint64_t read_mmio64(const struct fixture *fixture, uint32_t offset)
{
    return fixture->mmio[offset / sizeof(uint32_t)] |
           (uint64_t)fixture->mmio[(offset + 4u) / sizeof(uint32_t)] << 32;
}

static void test_start_sequence(void)
{
    struct fixture *fixture = &g_fixture;

    fixture_reset(fixture);
    check(start_fixture(fixture) == NTASI_ANS_CONTROLLER_OK,
          "controller start succeeds");
    check(fixture->controller.enabled, "controller marked enabled");
    check(fixture->controller.io_queues_created, "I/O queues marked created");
    check(fixture->mmio[NTASI_ANS_REG_CC / 4u] == UINT32_C(0x00460001),
          "controller CC has explicit SQE/CQE sizes and enable");
    check((fixture->mmio[NTASI_ANS_REG_LINEAR_SQ_CTRL / 4u] &
           NTASI_ANS_LINEAR_SQ_EN) != 0, "linear SQ enabled");
    check((fixture->mmio[NTASI_ANS_REG_UNKNOWN_CTRL / 4u] &
           NTASI_ANS_UNKCTRL_PRP_NULL_CHECK) == 0,
          "PRP null check cleared");
    check(fixture->mmio[NTASI_ANS_REG_MAX_PEND_CMDS / 4u] ==
              UINT32_C(0x00400040), "max pending commands programmed");
    check(fixture->mmio[NTASI_ANS_REG_NVMMU_NUM / 4u] == UINT32_C(0x3f),
          "NVMMU slot count programmed");
    check(read_mmio64(fixture, NTASI_ANS_REG_NVMMU_ASQ_BASE) ==
              fixture->admin.tcbs_dma, "admin TCB base programmed low/high");
    check(read_mmio64(fixture, NTASI_ANS_REG_NVMMU_IOSQ_BASE) ==
              fixture->io.tcbs_dma, "I/O TCB base programmed low/high");
    check(read_mmio64(fixture, NTASI_ANS_REG_ASQ) ==
              fixture->admin.commands_dma, "admin SQ base programmed");
    check(read_mmio64(fixture, NTASI_ANS_REG_ACQ) ==
              fixture->admin.completions_dma, "admin CQ base programmed");
    check(fixture->mmio[NTASI_ANS_REG_AQA / 4u] == UINT32_C(0x00010001),
          "admin queue attributes programmed");
    check(fixture->submitted_count == 2,
          "create CQ and SQ commands submitted");
    check(fixture->submitted_opcodes[0] == NTASI_ANS_ADMIN_CMD_CREATE_CQ &&
              fixture->submitted_opcodes[1] == NTASI_ANS_ADMIN_CMD_CREATE_SQ,
          "I/O queues created in CQ then SQ order");
    check(fixture->write_barriers == 2 && fixture->read_barriers >= 2,
          "DMA barriers surround both commands");
    check(fixture->service_count != 0, "ASC/RTKit service hook called");
    check(fixture->enable_trace_count == 7,
          "disable plus Linux two-step CAP/CC enable trace captured");
    check(fixture->enable_trace[0].operation == 'W' &&
              fixture->enable_trace[0].value == 0,
          "controller disable precedes enable sequence");
    check(fixture->enable_trace[1].operation == 'R' &&
              fixture->enable_trace[1].offset == NTASI_ANS_REG_CAP &&
              fixture->enable_trace[2].operation == 'R' &&
              fixture->enable_trace[2].offset == NTASI_ANS_REG_CAP + 4u,
          "CAP is sampled before CC configuration");
    check(fixture->enable_trace[3].operation == 'W' &&
              fixture->enable_trace[3].value == ntasi_ans_cc_config(),
          "first enable-step writes configured CC with EN clear");
    check(fixture->enable_trace[4].operation == 'R' &&
              fixture->enable_trace[4].offset == NTASI_ANS_REG_CAP &&
              fixture->enable_trace[5].operation == 'R' &&
              fixture->enable_trace[5].offset == NTASI_ANS_REG_CAP + 4u,
          "CAP is reread after configured CC write");
    check(fixture->enable_trace[6].operation == 'W' &&
              fixture->enable_trace[6].value ==
                  (ntasi_ans_cc_config() | NTASI_ANS_CC_EN),
          "second enable-step sets CC.EN");
}

static void test_passive_start_defers_interrupt_synchronization(void)
{
    struct fixture *fixture = &g_fixture;
    struct ntasi_ans_controller_ops ops = g_ops;
    struct ntasi_ans_sqe command;
    uint32_t synchronizations;

    fixture_reset(fixture);
    ops.synchronize = fake_synchronize_fail;
    check(ntasi_ans_controller_start(
              &fixture->controller, &ops, fixture, NTASI_ANS_QUEUE_SLOTS, 16,
              &fixture->admin, &fixture->io) ==
              NTASI_ANS_CONTROLLER_ERR_COMMAND_TIMEOUT,
          "failed interrupt synchronization suppresses a ready startup CQE");
    check(fixture->synchronizations != 0,
          "failed startup synchronization hook was exercised");

    fixture_reset(fixture);
    ops.synchronize = NULL;
    check(ntasi_ans_controller_start(
              &fixture->controller, &ops, fixture, NTASI_ANS_QUEUE_SLOTS, 16,
              &fixture->admin, &fixture->io) == NTASI_ANS_CONTROLLER_OK,
          "passive startup consumes ready CQEs without ISR synchronization");
    check(fixture->synchronizations == 0,
          "passive startup did not enter interrupt synchronization");

    fixture->controller.ops.synchronize = fake_synchronize;
    synchronizations = fixture->synchronizations;
    ntasi_ans_cmd_rw(&command, NTASI_ANS_CMD_READ, 1, 0, 0,
                     UINT64_C(0x200000), 0);
    check(ntasi_ans_controller_execute(
              &fixture->controller, &fixture->controller.io, &command,
              NTASI_ANS_DMA_FROM_DEVICE, NULL) == NTASI_ANS_CONTROLLER_OK,
          "normal command succeeds after synchronization is enabled");
    check(fixture->synchronizations > synchronizations,
          "normal polling resumes through interrupt synchronization");
}

static void test_t8015_conventional_queues(void)
{
    struct fixture *fixture = &g_fixture;
    struct ntasi_ans_sqe command;
    struct ntasi_ans_sqe *first;
    struct ntasi_ans_sqe *second;

    fixture_reset(fixture);
    check(start_legacy_fixture(fixture) == NTASI_ANS_CONTROLLER_OK,
          "T8015 controller start succeeds");
    check(fixture->controller.admin.depth == 16 &&
              fixture->controller.io.depth == 16,
          "T8015 uses 16-entry admin and I/O queues");
    check(fixture->mmio[NTASI_ANS_REG_CC / 4u] == UINT32_C(0x00460001),
          "T8015 controller CC matches Linux enable contract");
    check(fixture->controller.admin.command_stride == 64 &&
              fixture->controller.io.command_stride == 128,
          "T8015 uses 64-byte admin and 128-byte I/O strides");
    check(fixture->mmio[NTASI_ANS_REG_AQA / 4u] == UINT32_C(0x000f000f),
          "T8015 AQA encodes depth 16");
    check(fixture->mmio[NTASI_ANS_REG_LINEAR_SQ_CTRL / 4u] == 0 &&
              fixture->mmio[NTASI_ANS_REG_MAX_PEND_CMDS / 4u] == 0 &&
              fixture->mmio[NTASI_ANS_REG_NVMMU_NUM / 4u] == 0,
          "T8015 does not program linear SQ or NVMMU registers");
    check((fixture->mmio[NTASI_ANS_REG_UNKNOWN_CTRL / 4u] &
           NTASI_ANS_UNKCTRL_PRP_NULL_CHECK) != 0,
          "T8015 leaves ANS2 PRP-null control untouched");
    check(fixture->mmio[NTASI_ANS_REG_DB_ASQ / 4u] == 2,
          "T8015 admin commands advance standard SQ tail");

    ntasi_ans_cmd_rw(&command, NTASI_ANS_CMD_READ, 1, 7, 0,
                     UINT64_C(0x200000), 0);
    check(ntasi_ans_controller_execute(&fixture->controller,
                                       &fixture->controller.io, &command,
                                       NTASI_ANS_DMA_FROM_DEVICE,
                                       NULL) == NTASI_ANS_CONTROLLER_OK,
          "first T8015 I/O command succeeds");
    ntasi_ans_cmd_rw(&command, NTASI_ANS_CMD_WRITE, 1, 8, 0,
                     UINT64_C(0x204000), 0);
    check(ntasi_ans_controller_execute(&fixture->controller,
                                       &fixture->controller.io, &command,
                                       NTASI_ANS_DMA_TO_DEVICE,
                                       NULL) == NTASI_ANS_CONTROLLER_OK,
          "second T8015 I/O command succeeds");
    first = (struct ntasi_ans_sqe *)&fixture->legacy_io_commands[0];
    second = (struct ntasi_ans_sqe *)&fixture->legacy_io_commands[128];
    check(first->opcode == NTASI_ANS_CMD_READ &&
              second->opcode == NTASI_ANS_CMD_WRITE,
          "T8015 commands occupy successive 128-byte SQ entries");
    check(fixture->mmio[NTASI_ANS_REG_DB_IOSQ / 4u] == 2,
          "T8015 I/O standard tail doorbell advances");
    check(fixture->tcb_invalidation_count == 0,
          "T8015 completion path never touches NVMMU invalidation");
}

static void test_read_command(void)
{
    struct fixture *fixture = &g_fixture;
    struct ntasi_ans_sqe command;
    uint64_t result = 0;

    fixture_reset(fixture);
    check(start_fixture(fixture) == NTASI_ANS_CONTROLLER_OK, "start for read");
    fixture->completion_result = UINT64_C(0xaabbccddeeff0011);
    ntasi_ans_cmd_rw(&command, NTASI_ANS_CMD_READ, 1,
                     UINT64_C(0x123456789), 1, UINT64_C(0x200000), 0);
    check(ntasi_ans_controller_execute(&fixture->controller,
                                       &fixture->controller.io, &command,
                                       NTASI_ANS_DMA_FROM_DEVICE,
                                       &result) == NTASI_ANS_CONTROLLER_OK,
          "serialized read command succeeds");
    check(result == fixture->completion_result, "completion result returned");
    check(fixture->io_commands[0].tag == 0 &&
              fixture->io_commands[0].opcode == NTASI_ANS_CMD_READ,
          "tag-0 read copied to I/O SQ");
    check(fixture->io_tcbs[0].command_id == 0 &&
              fixture->io_tcbs[0].opcode == NTASI_ANS_CMD_READ &&
              fixture->io_tcbs[0].dma_flags == NTASI_ANS_TCB_DMA_FROM_DEVICE &&
              fixture->io_tcbs[0].prp1 == UINT64_C(0x200000),
          "tag-0 NVMMU TCB mirrors read command");
    check(fixture->controller.io.completion.head == 1,
          "I/O CQ consumer advanced");
    check(fixture->mmio[NTASI_ANS_REG_DB_IOCQ / 4u] == 1,
          "I/O CQ head acknowledged");
}

static void test_completion_acquire_ordering(void)
{
    struct fixture *fixture = &g_fixture;
    struct ntasi_ans_cqe completion;
    struct ntasi_ans_cqe *entry;
    uint32_t tcb_status;
    uint32_t barriers;
    uint32_t doorbells;
    uint8_t head;

    fixture_reset(fixture);
    check(start_fixture(fixture) == NTASI_ANS_CONTROLLER_OK,
          "start for completion acquire ordering");
    head = fixture->controller.io.completion.head;
    entry = &fixture->controller.io.memory.completions[head];

    /* A phase-empty entry is rejected before executing the DMA barrier. */
    entry->status = (uint16_t)(fixture->controller.io.completion.phase ^ 1u);
    fixture->barrier_entry = entry;
    fixture->barrier_status = fixture->controller.io.completion.phase;
    fixture->mutate_on_read_barrier = true;
    barriers = fixture->read_barriers;
    check(!ntasi_ans_controller_take_completion(
              &fixture->controller, &fixture->controller.io, &completion,
              &tcb_status),
          "phase-empty CQE is rejected before DMA acquire barrier");
    check(fixture->read_barriers == barriers &&
              fixture->mutate_on_read_barrier,
          "empty CQ probe does not execute payload acquire barrier");

    /* Once phase-valid is observed, payload is copied after the barrier. */
    fixture->mutate_on_read_barrier = true;
    fixture->barrier_result = UINT64_C(0xfeedfacecafebeef);
    fixture->barrier_status = fixture->controller.io.completion.phase;
    entry->result = UINT64_C(0x1111111111111111);
    entry->tag = 0;
    entry->status = fixture->controller.io.completion.phase;
    check(ntasi_ans_controller_take_completion(
              &fixture->controller, &fixture->controller.io, &completion,
              &tcb_status),
          "phase-valid CQE is consumed");
    check(completion.result == fixture->barrier_result,
          "CQE payload is loaded after DMA acquire barrier");

    /* A status change across the barrier fails revalidation without ACK. */
    head = fixture->controller.io.completion.head;
    entry = &fixture->controller.io.memory.completions[head];
    entry->result = UINT64_C(0x2222222222222222);
    entry->tag = 0;
    entry->status = fixture->controller.io.completion.phase;
    fixture->barrier_entry = entry;
    fixture->barrier_result = UINT64_C(0x3333333333333333);
    fixture->barrier_status =
        (uint16_t)(fixture->controller.io.completion.phase ^ 1u);
    fixture->mutate_on_read_barrier = true;
    doorbells = fixture->io_cq_doorbells;
    check(!ntasi_ans_controller_take_completion(
              &fixture->controller, &fixture->controller.io, &completion,
              &tcb_status),
          "CQE status is revalidated after acquire barrier");
    check(fixture->controller.io.completion.head == head &&
              fixture->io_cq_doorbells == doorbells,
          "failed CQE revalidation does not advance or acknowledge");
}

static void test_interrupt_delayed_claim(void)
{
    struct fixture *fixture = &g_fixture;
    uint8_t admin_head;
    uint8_t io_head;

    fixture_reset(fixture);
    check(!ntasi_ans_controller_handle_interrupt(&fixture->controller),
          "unstarted controller interrupt is not claimed");
    check(start_fixture(fixture) == NTASI_ANS_CONTROLLER_OK,
          "start for delayed interrupt claim");

    admin_head = fixture->controller.admin.completion.head;
    io_head = fixture->controller.io.completion.head;
    check(ntasi_ans_controller_handle_interrupt(&fixture->controller),
          "drained polling queues permit delayed interrupt claim");
    check(fixture->controller.admin.completion.head == admin_head &&
              fixture->controller.io.completion.head == io_head,
          "delayed interrupt claim does not advance an empty queue");
}

static void test_interrupt_handoff_exactly_once(void)
{
    struct fixture *fixture = &g_fixture;
    struct ntasi_ans_sqe command;
    uint64_t result = 0;
    uint32_t doorbells;
    uint32_t invalidations;
    uint32_t synchronizations;
    uint8_t head;

    fixture_reset(fixture);
    check(start_fixture(fixture) == NTASI_ANS_CONTROLLER_OK,
          "start for ISR-to-poller handoff");
    head = fixture->controller.io.completion.head;
    doorbells = fixture->io_cq_doorbells;
    invalidations = fixture->tcb_invalidation_count;
    synchronizations = fixture->synchronizations;
    fixture->completion_result = UINT64_C(0xabcdef0123456789);
    fixture->interrupt_on_completion = true;
    ntasi_ans_cmd_rw(&command, NTASI_ANS_CMD_READ, 1, 9, 0,
                     UINT64_C(0x200000), 0);

    check(ntasi_ans_controller_execute(
              &fixture->controller, &fixture->controller.io, &command,
              NTASI_ANS_DMA_FROM_DEVICE, &result) ==
              NTASI_ANS_CONTROLLER_OK,
          "poller receives ISR-stashed completion");
    check(result == fixture->completion_result,
          "deferred handoff preserves completion payload");
    check(fixture->interrupt_count == 1,
          "completion races through exactly one simulated ISR");
    check(fixture->controller.io.completion.head == (uint8_t)(head + 1u) &&
              fixture->io_cq_doorbells == doorbells + 1u,
          "ISR advances and acknowledges CQ exactly once");
    check(fixture->tcb_invalidation_count == invalidations + 1u,
          "ISR invalidates completion TCB exactly once");
    check(!fixture->controller.io.deferred.valid,
          "poller drains per-queue deferred completion slot");
    check(fixture->synchronizations == synchronizations + 2u,
          "SQ doorbell and deferred completion handoff use synchronization hook");
}

static void test_failure_paths(void)
{
    struct fixture *fixture = &g_fixture;
    struct ntasi_ans_sqe command;

    fixture_reset(fixture);
    fixture->admin.commands_dma += 4;
    check(start_fixture(fixture) == NTASI_ANS_CONTROLLER_ERR_ALIGNMENT,
          "misaligned queue DMA is rejected");

    fixture_reset(fixture);
    fixture->mmio[NTASI_ANS_REG_BOOT_STATUS / 4u] = 0;
    check(start_fixture(fixture) == NTASI_ANS_CONTROLLER_ERR_BOOT_TIMEOUT,
          "missing ANS boot status times out");
    check(fixture->controller.failure_operation ==
              NTASI_ANS_OPERATION_MMIO_POLL &&
              fixture->controller.failure_register ==
                  NTASI_ANS_REG_BOOT_STATUS &&
              fixture->controller.failure_observed == 0 &&
              fixture->controller.failure_expected ==
                  NTASI_ANS_BOOT_STATUS_OK &&
              fixture->controller.failure_mask == UINT32_MAX &&
              fixture->controller.failure_attempts == 16,
          "boot timeout retains exact poll register/value/mask/count");

    fixture_reset(fixture);
    check(start_fixture(fixture) == NTASI_ANS_CONTROLLER_OK,
          "start for command failures");
    ntasi_ans_cmd_flush(&command, 1);
    fixture->complete_commands = false;
    check(ntasi_ans_controller_execute(&fixture->controller,
                                       &fixture->controller.io, &command,
                                       NTASI_ANS_DMA_FROM_DEVICE,
                                       NULL) == NTASI_ANS_CONTROLLER_ERR_COMMAND_TIMEOUT,
          "missing completion times out");
    check(fixture->controller.failure_operation ==
              NTASI_ANS_OPERATION_CQE_WAIT &&
              fixture->controller.failure_register == NTASI_ANS_REG_DB_IOCQ &&
              fixture->controller.failure_attempts == 16,
          "completion timeout retains exact queue/head phase wait");

    fixture_reset(fixture);
    check(start_fixture(fixture) == NTASI_ANS_CONTROLLER_OK,
          "start for status failure");
    ntasi_ans_cmd_flush(&command, 1);
    fixture->completion_code = 3;
    check(ntasi_ans_controller_execute(&fixture->controller,
                                       &fixture->controller.io, &command,
                                       NTASI_ANS_DMA_FROM_DEVICE,
                                       NULL) == NTASI_ANS_CONTROLLER_ERR_COMPLETION_STATUS,
          "nonzero completion status propagates");
    check(ntasi_ans_cqe_code(fixture->controller.last_completion_status) == 3,
          "raw failed completion retained");
    check(fixture->controller.failure_operation ==
              NTASI_ANS_OPERATION_CQE_VALIDATE &&
              fixture->controller.failure_completion_code == 3,
          "completion status failure retains decoded CQE code");

    fixture_reset(fixture);
    check(start_fixture(fixture) == NTASI_ANS_CONTROLLER_OK,
          "start for tag failure");
    ntasi_ans_cmd_flush(&command, 1);
    fixture->completion_tag = 7;
    check(ntasi_ans_controller_execute(&fixture->controller,
                                       &fixture->controller.io, &command,
                                       NTASI_ANS_DMA_FROM_DEVICE,
                                       NULL) == NTASI_ANS_CONTROLLER_ERR_COMPLETION_TAG,
          "unexpected completion tag propagates");

    fixture_reset(fixture);
    check(start_fixture(fixture) == NTASI_ANS_CONTROLLER_OK,
          "start for TCB invalidation failure");
    ntasi_ans_cmd_flush(&command, 1);
    fixture->tcb_status = 1;
    check(ntasi_ans_controller_execute(&fixture->controller,
                                       &fixture->controller.io, &command,
                                       NTASI_ANS_DMA_FROM_DEVICE,
                                       NULL) == NTASI_ANS_CONTROLLER_ERR_TCB_INVALIDATE,
          "NVMMU TCB invalidation failure propagates");
    check(fixture->controller.io.completion.head == 1,
          "failed TCB invalidation still consumes the completion");
    check(fixture->controller.failure_operation ==
              NTASI_ANS_OPERATION_TCB_INVALIDATE &&
              fixture->controller.failure_register ==
                  NTASI_ANS_REG_NVMMU_TCB_STAT &&
              fixture->controller.failure_observed == 1,
          "TCB failure retains exact NVMMU status register");
}

static void test_start_fault_injection(void)
{
    struct fixture *fixture = &g_fixture;
    static const struct {
        uint32_t substage;
        uint32_t operation;
        uint32_t offset;
    } cases[] = {
        {NTASI_ANS_SUBSTAGE_BOOT_STATUS_WAIT,
         NTASI_ANS_OPERATION_MMIO_POLL, NTASI_ANS_REG_BOOT_STATUS},
        {NTASI_ANS_SUBSTAGE_LINEAR_CONFIG,
         NTASI_ANS_OPERATION_MMIO_WRITE, NTASI_ANS_REG_LINEAR_SQ_CTRL},
        {NTASI_ANS_SUBSTAGE_DISABLE_REQUEST,
         NTASI_ANS_OPERATION_MMIO_WRITE, NTASI_ANS_REG_CC},
        {NTASI_ANS_SUBSTAGE_DISABLE_WAIT,
         NTASI_ANS_OPERATION_MMIO_POLL, NTASI_ANS_REG_CSTS},
        {NTASI_ANS_SUBSTAGE_ADMIN_QUEUE_PROGRAM,
         NTASI_ANS_OPERATION_MMIO_WRITE, NTASI_ANS_REG_ASQ},
        {NTASI_ANS_SUBSTAGE_NVMMU_TCB_PROGRAM,
         NTASI_ANS_OPERATION_MMIO_WRITE, NTASI_ANS_REG_NVMMU_ASQ_BASE},
        {NTASI_ANS_SUBSTAGE_CAP_INITIAL_READ,
         NTASI_ANS_OPERATION_MMIO_READ, NTASI_ANS_REG_CAP},
        {NTASI_ANS_SUBSTAGE_CC_CONFIG_WRITE,
         NTASI_ANS_OPERATION_MMIO_WRITE, NTASI_ANS_REG_CC},
        {NTASI_ANS_SUBSTAGE_CAP_REREAD,
         NTASI_ANS_OPERATION_MMIO_READ, NTASI_ANS_REG_CAP},
        {NTASI_ANS_SUBSTAGE_CC_ENABLE_WRITE,
         NTASI_ANS_OPERATION_MMIO_WRITE, NTASI_ANS_REG_CC},
        {NTASI_ANS_SUBSTAGE_CC_READY_WAIT,
         NTASI_ANS_OPERATION_MMIO_POLL, NTASI_ANS_REG_CSTS},
        {NTASI_ANS_SUBSTAGE_CREATE_IOCQ_WAIT,
         NTASI_ANS_OPERATION_COMMAND_DOORBELL, NTASI_ANS_REG_DB_LINEAR_ASQ},
        {NTASI_ANS_SUBSTAGE_CREATE_IOSQ_WAIT,
         NTASI_ANS_OPERATION_COMMAND_DOORBELL, NTASI_ANS_REG_DB_LINEAR_ASQ},
    };
    size_t index;

    for (index = 0; index < sizeof(cases) / sizeof(cases[0]); ++index) {
        fixture_reset(fixture);
        fixture->fault_substage = cases[index].substage;
        fixture->fault_operation = cases[index].operation;
        fixture->fault_id = (uint32_t)index + 1u;
        check(start_fixture(fixture) ==
                  NTASI_ANS_CONTROLLER_ERR_FAULT_INJECTED,
              "start phase accepts deterministic injected failure");
        check(fixture->controller.last_substage == cases[index].substage &&
                  fixture->controller.failure_operation ==
                      cases[index].operation &&
                  fixture->controller.failure_register == cases[index].offset &&
                  fixture->controller.failure_fault_id ==
                      (uint32_t)index + 1u,
              "injected failure retains exact phase/operation/register/id");
    }
}

static void test_hibernate_quiesce_and_restart(void)
{
    struct fixture *fixture = &g_fixture;

    fixture_reset(fixture);
    check(start_fixture(fixture) == NTASI_ANS_CONTROLLER_OK,
          "start before hibernate quiesce");
    check(ntasi_ans_controller_quiesce(&fixture->controller) ==
              NTASI_ANS_CONTROLLER_OK,
          "hibernate quiesce succeeds");
    check(!fixture->controller.enabled, "quiesce marks controller disabled");
    check(!fixture->controller.io_queues_created, "quiesce marks I/O queues deleted");
    check(fixture->submitted_count == 4, "quiesce deletes SQ and CQ");
    check(fixture->submitted_opcodes[2] == NTASI_ANS_ADMIN_CMD_DELETE_SQ &&
              fixture->submitted_opcodes[3] == NTASI_ANS_ADMIN_CMD_DELETE_CQ,
          "quiesce deletes I/O queues in SQ then CQ order");
    check((fixture->mmio[NTASI_ANS_REG_CC / 4u] &
           (NTASI_ANS_CC_EN | NTASI_ANS_CC_SHN_MASK)) == 0,
          "quiesce clears CC.EN and leaves CC.SHN clear");
    check((fixture->mmio[NTASI_ANS_REG_CSTS / 4u] &
           (NTASI_ANS_CSTS_RDY | NTASI_ANS_CSTS_SHST_MASK)) == 0,
          "quiesce leaves CSTS.RDY and CSTS.SHST clear");

    /* Immediate warm restart (as hiber_AppleNvme does) must succeed cleanly. */
    check(start_fixture(fixture) == NTASI_ANS_CONTROLLER_OK,
          "controller restarts cleanly right after hibernate quiesce");
    check(fixture->controller.enabled && fixture->controller.io_queues_created,
          "restarted controller has active I/O queues");
}

static void test_clean_stop(void)
{
    struct fixture *fixture = &g_fixture;

    fixture_reset(fixture);
    check(start_fixture(fixture) == NTASI_ANS_CONTROLLER_OK, "start for stop");
    check(ntasi_ans_controller_stop(&fixture->controller) ==
              NTASI_ANS_CONTROLLER_OK, "normal controller stop succeeds");
    check(!fixture->controller.enabled, "controller marked disabled");
    check(!fixture->controller.io_queues_created, "I/O queues marked deleted");
    check(fixture->submitted_count == 4, "four admin lifecycle commands");
    check(fixture->submitted_opcodes[2] == NTASI_ANS_ADMIN_CMD_DELETE_SQ &&
              fixture->submitted_opcodes[3] == NTASI_ANS_ADMIN_CMD_DELETE_CQ,
          "I/O queues deleted in SQ then CQ order");
    check((fixture->mmio[NTASI_ANS_REG_CC / 4u] & NTASI_ANS_CC_EN) == 0,
          "CC.EN cleared at handoff");
    check((fixture->mmio[NTASI_ANS_REG_CSTS / 4u] & NTASI_ANS_CSTS_RDY) == 0,
          "CSTS.RDY clear at handoff");
}

static void test_secure_bar_io_queue_registration(void)
{
    struct fixture *fixture = &g_fixture;
    int status;

    fixture_reset(fixture);
    fixture->forbid_legacy_controls = true;
    status = ntasi_ans_controller_start_variant(
        &fixture->controller, &g_ops, &ntasi_ans_hw_secure_bar, fixture,
        NTASI_ANS_QUEUE_SLOTS, 16, &fixture->admin, &fixture->io);
    check(status == NTASI_ANS_CONTROLLER_OK,
          "secure-BAR controller start succeeds");
    check(fixture->mmio[NTASI_ANS_REG_SECURE_IOQA / 4u] ==
              ntasi_ans_aqa(NTASI_ANS_QUEUE_SLOTS),
          "secure IOQA contains queue geometry");
    check(read_mmio64(fixture, NTASI_ANS_REG_SECURE_IOCQ_ADDR) ==
              fixture->io.completions_dma,
          "secure IOCQ address is programmed low/high");
    check(read_mmio64(fixture, NTASI_ANS_REG_SECURE_IOSQ_ADDR) ==
              fixture->io.commands_dma,
          "secure IOSQ address is programmed low/high");
    check(fixture->mmio[NTASI_ANS_REG_NVMMU_NUM / 4u] == UINT32_C(0x3f),
          "NVMMU slot count remains in the ANS aperture");

    fixture_reset(fixture);
    check(start_fixture(fixture) == NTASI_ANS_CONTROLLER_OK,
          "legacy ANS2 controller start still succeeds");
    check((fixture->mmio[NTASI_ANS_REG_LINEAR_SQ_CTRL / 4u] &
           NTASI_ANS_LINEAR_SQ_EN) != 0,
          "legacy ANS2 still enables linear SQ");
    check(fixture->mmio[NTASI_ANS_REG_MAX_PEND_CMDS / 4u] ==
              UINT32_C(0x00400040),
          "legacy ANS2 still programs MAX_PEND_CMDS");
}

static void test_async_multi_tag_batch_drain(void)
{
    struct fixture *fixture = &g_fixture;
    struct ntasi_ans_sqe cmd;
    struct ntasi_ans_io_completion out[NTASI_ANS_QUEUE_SLOTS];
    uint32_t cq_tail = 0;
    bool cq_phase = true;
    uint32_t drained;

    fixture_reset(fixture);
    check(start_fixture(fixture) == NTASI_ANS_CONTROLLER_OK,
          "start for async multi-tag test");
    /* Disable auto-CQE on doorbell so we can simulate out-of-order batch completions. */
    fixture->complete_commands = false;

    /* Submit 4 commands on distinct tags (5, 0, 63, 12) without blocking. */
    const uint8_t tags[4] = {5, 0, 63, 12};
    for (size_t i = 0; i < 4; ++i) {
        ntasi_ans_cmd_rw(&cmd, NTASI_ANS_CMD_READ, 1, 100 + i, 7,
                         0x200000 + i * 0x1000, 0);
        check(ntasi_ans_controller_submit_io_async(
                  &fixture->controller, tags[i], &cmd,
                  NTASI_ANS_DMA_FROM_DEVICE) == NTASI_ANS_CONTROLLER_OK,
              "async submit accepts distinct tag");
        check(fixture->io_commands[tags[i]].tag == tags[i],
              "async submit writes SQE into linear tag slot");
        check(fixture->io_tcbs[tags[i]].opcode == NTASI_ANS_CMD_READ,
              "async submit fills matching NVMMU TCB slot");
    }

    /* Reject out-of-range tag. */
    check(ntasi_ans_controller_submit_io_async(
              &fixture->controller, 64, &cmd, NTASI_ANS_DMA_FROM_DEVICE) ==
              NTASI_ANS_CONTROLLER_ERR_ARGUMENT,
          "async submit rejects tag >= slots");

    check(ntasi_ans_controller_queues_idle(&fixture->controller),
          "queues report idle before CQEs arrive");

    /* Publish 4 completions out-of-order (63, 12, 5, 0) in one batch. */
    const uint8_t order[4] = {63, 12, 5, 0};
    for (size_t i = 0; i < 4; ++i) {
        fixture->io_completions[cq_tail].result = 0x1000 + order[i];
        fixture->io_completions[cq_tail].tag = order[i];
        fixture->io_completions[cq_tail].status =
            (uint16_t)((i == 2 ? (0x04u << 1) : 0u) | (cq_phase ? 1u : 0u));
        cq_tail = (cq_tail + 1u) % NTASI_ANS_QUEUE_SLOTS;
    }

    check(!ntasi_ans_controller_queues_idle(&fixture->controller),
          "queues report non-idle when CQEs are ready");

    drained = ntasi_ans_controller_drain_io_completions(
        &fixture->controller, out, NTASI_ANS_QUEUE_SLOTS);
    check(drained == 4, "batch drain consumes all 4 ready CQEs");
    for (size_t i = 0; i < 4; ++i) {
        check(out[i].tag == order[i], "drained CQE preserves tag order");
        check(out[i].result == UINT64_C(0x1000) + order[i], "drained CQE preserves result");
        if (i == 2)
            check(ntasi_ans_cqe_code(out[i].status) == 0x04u,
                  "drained CQE preserves non-zero status code");
        else
            check(ntasi_ans_cqe_code(out[i].status) == 0u,
                  "drained CQE preserves zero status code");
    }
    check(fixture->mmio[ntasi_ans_cq_db_off(false) / 4u] == 4u,
          "batch drain advances IOCQ head doorbell to 4");
    check(ntasi_ans_controller_queues_idle(&fixture->controller),
          "queues return to idle after batch drain");

    /* Verify phase wraparound across 2 full queue depths (128 completions). */
    for (uint32_t round = 0; round < 128; ++round) {
        uint8_t tag = (uint8_t)(round % NTASI_ANS_QUEUE_SLOTS);
        ntasi_ans_cmd_rw(&cmd, NTASI_ANS_CMD_WRITE, 1, round, 0, 0x300000, 0);
        check(ntasi_ans_controller_submit_io_async(
                  &fixture->controller, tag, &cmd, NTASI_ANS_DMA_TO_DEVICE) ==
                  NTASI_ANS_CONTROLLER_OK,
              "wraparound submit succeeds");
        fixture->io_completions[cq_tail].result = round;
        fixture->io_completions[cq_tail].tag = tag;
        fixture->io_completions[cq_tail].status = cq_phase ? 1u : 0u;
        cq_tail++;
        if (cq_tail == NTASI_ANS_QUEUE_SLOTS) {
            cq_tail = 0;
            cq_phase = !cq_phase;
        }
        drained = ntasi_ans_controller_drain_io_completions(
            &fixture->controller, out, 8);
        check(drained == 1 && out[0].tag == tag && out[0].result == round,
              "wraparound drain matches tag and flips phase cleanly");
    }
}

int main(void)
{
    test_start_sequence();
    test_passive_start_defers_interrupt_synchronization();
    test_t8015_conventional_queues();
    test_secure_bar_io_queue_registration();
    test_read_command();
    test_async_multi_tag_batch_drain();
    test_completion_acquire_ordering();
    test_interrupt_delayed_claim();
    test_interrupt_handoff_exactly_once();
    test_failure_paths();
    test_start_fault_injection();
    test_hibernate_quiesce_and_restart();
    test_clean_stop();
    puts("apple-nvme-controller: start/queue/read/error/stop contract passed");
    return 0;
}
