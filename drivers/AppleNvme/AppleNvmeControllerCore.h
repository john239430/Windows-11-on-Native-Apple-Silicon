/* SPDX-License-Identifier: MIT */
#ifndef NTASI_APPLE_NVME_CONTROLLER_CORE_H
#define NTASI_APPLE_NVME_CONTROLLER_CORE_H

#include "AppleNvmeCore.h"

enum ntasi_ans_controller_result {
    NTASI_ANS_CONTROLLER_OK = 0,
    NTASI_ANS_CONTROLLER_ERR_ARGUMENT = -1,
    NTASI_ANS_CONTROLLER_ERR_ALIGNMENT = -2,
    NTASI_ANS_CONTROLLER_ERR_BOOT_TIMEOUT = -3,
    NTASI_ANS_CONTROLLER_ERR_DISABLE_TIMEOUT = -4,
    NTASI_ANS_CONTROLLER_ERR_ENABLE_TIMEOUT = -5,
    NTASI_ANS_CONTROLLER_ERR_COMMAND_TIMEOUT = -6,
    NTASI_ANS_CONTROLLER_ERR_COMPLETION_TAG = -7,
    NTASI_ANS_CONTROLLER_ERR_COMPLETION_STATUS = -8,
    NTASI_ANS_CONTROLLER_ERR_TCB_INVALIDATE = -9,
    NTASI_ANS_CONTROLLER_ERR_SHUTDOWN_TIMEOUT = -10,
    NTASI_ANS_CONTROLLER_ERR_NOT_STARTED = -11,
    NTASI_ANS_CONTROLLER_ERR_FAULT_INJECTED = -12,
};

enum ntasi_ans_controller_operation {
    NTASI_ANS_OPERATION_NONE = 0,
    NTASI_ANS_OPERATION_MMIO_READ,
    NTASI_ANS_OPERATION_MMIO_WRITE,
    NTASI_ANS_OPERATION_MMIO_POLL,
    NTASI_ANS_OPERATION_COMMAND_DOORBELL,
    NTASI_ANS_OPERATION_CQE_WAIT,
    NTASI_ANS_OPERATION_CQE_VALIDATE,
    NTASI_ANS_OPERATION_TCB_INVALIDATE,
};

enum ntasi_ans_controller_substage {
    NTASI_ANS_SUBSTAGE_NONE = 0,
    NTASI_ANS_SUBSTAGE_BOOT_STATUS_WAIT,
    NTASI_ANS_SUBSTAGE_LINEAR_CONFIG,
    NTASI_ANS_SUBSTAGE_DISABLE_REQUEST,
    NTASI_ANS_SUBSTAGE_DISABLE_WAIT,
    NTASI_ANS_SUBSTAGE_ADMIN_QUEUE_PROGRAM,
    NTASI_ANS_SUBSTAGE_NVMMU_TCB_PROGRAM,
    NTASI_ANS_SUBSTAGE_CAP_INITIAL_READ,
    NTASI_ANS_SUBSTAGE_CC_CONFIG_WRITE,
    NTASI_ANS_SUBSTAGE_CAP_REREAD,
    NTASI_ANS_SUBSTAGE_CC_ENABLE_WRITE,
    NTASI_ANS_SUBSTAGE_CC_READY_WAIT,
    NTASI_ANS_SUBSTAGE_CREATE_IOCQ_WAIT,
    NTASI_ANS_SUBSTAGE_CREATE_IOSQ_WAIT,
    NTASI_ANS_SUBSTAGE_IDENTIFY_WAIT,
    NTASI_ANS_SUBSTAGE_ADMIN_COMMAND_WAIT,
    NTASI_ANS_SUBSTAGE_IO_COMMAND_WAIT,
    /* Append only: offline telemetry decoders use these ordinals. */
    NTASI_ANS_SUBSTAGE_SECURE_IO_QUEUE_PROGRAM,
};

typedef bool (*ntasi_ans_synchronized_routine)(void *context);

struct ntasi_ans_controller_ops {
    uint32_t (*read32)(void *opaque, uint32_t offset);
    void (*write32)(void *opaque, uint32_t offset, uint32_t value);
    void (*dma_read_barrier)(void *opaque);
    void (*dma_write_barrier)(void *opaque);
    /* Services ASC/RTKit traffic while the controller is polled. */
    void (*service)(void *opaque);
    /*
     * Optionally executes a short queue-state callback synchronized with the
     * platform ISR. Windows supplies StorPortSynchronizeAccess here; firmware
     * and host tests may leave it NULL for direct execution.
     */
    bool (*synchronize)(void *opaque,
                        ntasi_ans_synchronized_routine routine,
                        void *context);
    /*
     * Host-only deterministic fault hook. Production leaves this NULL.
     * A positive return value is retained as the injected fault identifier.
     */
    int (*fault)(void *opaque, uint32_t substage, uint32_t operation,
                 uint32_t offset);
};

struct ntasi_ans_queue_memory {
    void *commands;
    struct ntasi_ans_cqe *completions;
    struct ntasi_ans_tcb *tcbs;
    uint64_t commands_dma;
    uint64_t completions_dma;
    uint64_t tcbs_dma;
};

struct ntasi_ans_controller_queue {
    struct ntasi_ans_queue_memory memory;
    struct ntasi_ans_cq_state completion;
    bool admin;
    uint32_t depth;
    uint32_t command_stride;
    uint32_t submission_tail;
    struct {
        struct ntasi_ans_cqe completion;
        uint32_t tcb_status;
        bool valid;
    } deferred;
};

struct ntasi_ans_controller {
    struct ntasi_ans_controller_ops ops;
    void *opaque;
    uint32_t slots;
    uint32_t poll_limit;
    const struct ntasi_ans_hw *hw;
    struct ntasi_ans_controller_queue admin;
    struct ntasi_ans_controller_queue io;
    uint64_t last_result;
    uint64_t last_cap;
    uint16_t last_completion_status;
    uint16_t last_completion_tag;
    uint32_t last_tcb_status;
    uint32_t last_substage;
    uint32_t last_opcode;
    uint32_t last_queue_admin;
    uint32_t last_cq_head;
    uint32_t last_cq_phase;
    uint32_t failure_operation;
    uint32_t failure_register;
    uint32_t failure_observed;
    uint32_t failure_expected;
    uint32_t failure_mask;
    uint32_t failure_attempts;
    uint32_t failure_fault_id;
    uint32_t failure_completion_code;
    struct ntasi_ans_sqe last_sqe;
    struct ntasi_ans_tcb last_tcb;
    struct ntasi_ans_cqe last_cqe;
    bool enabled;
    bool io_queues_created;
};

/*
 * Starts the ANS NVMe block after ASC/RTKit has been booted by the caller.
 * Waits for ANS boot status, configures the selected legacy or linear/NVMMU
 * contract, disables the controller, programs admin queues and CC entry
 * sizes, enables it, then creates the single I/O CQ/SQ.
 */
int ntasi_ans_controller_start(
    struct ntasi_ans_controller *controller,
    const struct ntasi_ans_controller_ops *ops,
    void *opaque,
    uint32_t slots,
    uint32_t poll_limit,
    const struct ntasi_ans_queue_memory *admin,
    const struct ntasi_ans_queue_memory *io);

int ntasi_ans_controller_start_variant(
    struct ntasi_ans_controller *controller,
    const struct ntasi_ans_controller_ops *ops,
    const struct ntasi_ans_hw *hw,
    void *opaque,
    uint32_t slots,
    uint32_t poll_limit,
    const struct ntasi_ans_queue_memory *admin,
    const struct ntasi_ans_queue_memory *io);

/* Serialized tag-0 command path used by m1n1 and the first firmware driver. */
int ntasi_ans_controller_execute(
    struct ntasi_ans_controller *controller,
    struct ntasi_ans_controller_queue *queue,
    const struct ntasi_ans_sqe *command,
    enum ntasi_ans_dma_direction direction,
    uint64_t *result);

struct ntasi_ans_io_completion {
    uint16_t tag;
    uint16_t status;
    uint32_t tcb_status;
    uint64_t result;
};

/*
 * Non-blocking multi-tag I/O queue submission for full-duplex interrupt-driven
 * operation. The caller owns tag allocation (0 <= tag < controller->slots) and
 * serializes submission-side accesses (StartIoLock).
 */
int ntasi_ans_controller_submit_io_async(
    struct ntasi_ans_controller *controller,
    uint8_t tag,
    const struct ntasi_ans_sqe *command,
    enum ntasi_ans_dma_direction direction);

/*
 * Drains up to max_count phase-valid I/O CQEs with status-first DMA ordering,
 * invalidates each NVMMU TCB, advances CQ head/phase, and rings the I/O CQ
 * head doorbell once at the end of the batch. Must run synchronized with the
 * ISR (InterruptLock). Returns the number of completions drained.
 */
uint32_t ntasi_ans_controller_drain_io_completions(
    struct ntasi_ans_controller *controller,
    struct ntasi_ans_io_completion *completions,
    uint32_t max_count);

/*
 * Stashes an admin-queue completion if ready (ISR context). Used alongside
 * ntasi_ans_controller_drain_io_completions when async I/O is active.
 */
bool ntasi_ans_controller_handle_admin_interrupt(
    struct ntasi_ans_controller *controller);

/* Returns true when neither I/O nor admin CQ head currently has a ready CQE. */
bool ntasi_ans_controller_queues_idle(
    const struct ntasi_ans_controller *controller);

/*
 * Takes exactly one completion for a polling waiter. A completion previously
 * consumed by the ISR is returned from the queue's deferred slot; otherwise
 * the hardware CQ is consumed with status-first DMA ordering, advanced, and
 * acknowledged. The optional platform synchronization hook serializes all
 * CQ head/phase/deferred accesses with the ISR.
 */
bool ntasi_ans_controller_take_completion(
    struct ntasi_ans_controller *controller,
    struct ntasi_ans_controller_queue *queue,
    struct ntasi_ans_cqe *completion,
    uint32_t *tcb_status);

/*
 * Handles the dedicated level-high ANS completion interrupt. Every
 * phase-valid CQE is consumed, acknowledged, and stashed for its serialized
 * polling waiter before returning. If both heads are already phase-empty,
 * the interrupt is claimed as a delayed delivery of an earlier acknowledgement.
 * The caller must already be running in the platform ISR's synchronized
 * context. This routine never services ASC/RTKit or performs a long poll.
 */
bool ntasi_ans_controller_handle_interrupt(
    struct ntasi_ans_controller *controller);

/*
 * Deletes I/O queues and resets the controller (CC.EN = 0, CC.SHN = 0) without
 * issuing a normal shutdown (CC.SHN = NORMAL). Used when quiescing the front
 * end for hibernate handoff so the polled dump copy can re-enable the same live
 * ANS session without an RTKit wake or PMGR reset.
 */
int ntasi_ans_controller_quiesce(struct ntasi_ans_controller *controller);

/* Deletes I/O queues, performs normal shutdown, and disables the controller. */
int ntasi_ans_controller_stop(struct ntasi_ans_controller *controller);

#endif
