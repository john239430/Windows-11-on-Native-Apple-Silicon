/* SPDX-License-Identifier: MIT */
#ifndef ASI_APPLE_DISPLAY_ISR_CORE_H
#define ASI_APPLE_DISPLAY_ISR_CORE_H

/*
 * Bounded ISR-to-DPC handoff for inbound DCP mailbox traffic. Portable and
 * host-tested: no WDK, no MMIO.
 *
 * ---- WHY THIS EXISTS: A LEVEL-TRIGGERED LINE MUST BE SILENCED BY DRAINING ----
 *
 * The DCP ASC mailbox's `recv-not-empty` line (AIC 935) is LEVEL triggered,
 * and the only thing that deasserts it is emptying the I2A FIFO -- one
 * 64-bit payload and one endpoint word per message
 * (drivers/AppleRtkit/AppleAscCore.c, ntasi_asc_receive). There is no
 * write-one-to-clear status bit to acknowledge instead.
 *
 * That makes the naive ISR catastrophic rather than merely useless. Before
 * this module, AppleDisplayInterruptRoutine returned FALSE unconditionally.
 * If the interrupts were ever published and DCP sent a single message, the
 * line would assert, the ISR would claim nothing and drain nothing, the line
 * would stay asserted, and the HAL would re-enter the ISR forever: an
 * interrupt storm at DIRQL that no lower-IRQL code can interrupt, ending in a
 * hard power cycle.
 *
 * THE COUNTERINTUITIVE PART, worth stating because it inverts the obvious
 * risk assessment: with the interrupt experiment, FAILING to route the line is
 * safe and SUCCEEDING is dangerous. If PnP cannot satisfy the descriptors the
 * device simply does not start and BasicDisplay keeps the desktop -- which is
 * exactly what the measured 0.3.8 run showed when the driver failed for an
 * unrelated reason. It is the successful routing, into an ISR that does not
 * drain, that livelocks the machine.
 *
 * ---- THE CONTRACT ----
 *
 * The ISR runs at DIRQL and must therefore be bounded, so it drains at most
 * ASI_DISP_ISR_DRAIN_BUDGET messages per invocation. If the FIFO still has
 * more, that is not a problem: the line remains asserted and the HAL calls the
 * ISR again, which is the correct behaviour for a level-triggered source and
 * is why the budget is safe. What must never happen is draining ZERO messages
 * while claiming the interrupt.
 *
 * The ring is strictly single-producer (ISR) / single-consumer (PASSIVE
 * worker). Head is written only by the producer and tail only by the consumer.
 * The portable primitive supplies the ARM64 acquire and release operations;
 * callers do not add a barrier after publication.
 *
 * A full ring DROPS the newest message and counts it. Dropping is the correct
 * failure: the alternative is either blocking at DIRQL, or overwriting a
 * message the DPC has not read, and a lost D589 costs one present's
 * completion accounting while a livelock costs the machine. Every drop is
 * counted, so "we lost messages" is visible rather than silent -- and a
 * non-zero drop count is itself the signal that the DPC is not keeping up.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Power of two: the mask arithmetic below depends on it. */
#define ASI_DISP_ISR_RING_CAPACITY 32u
/* Expanded SPSC ring used at file scope by the runtime ISR/worker path so
 * 120 Hz ProMotion login bursts and A401/A412 storms never drop A407/A408 ACKs
 * without growing APPLE_DISPLAY_DEVICE ahead of AGXW_ADAPTER anchors. */
#define ASI_DISP_ISR_LARGE_RING_CAPACITY 512u
/* Messages one ISR invocation may take before returning. Chosen to bound
 * DIRQL residency, not to empty the FIFO -- see the contract above. */
#define ASI_DISP_ISR_DRAIN_BUDGET 8u

struct asi_disp_isr_message {
    uint64_t payload;
    uint32_t endpoint;
};

struct asi_disp_isr_ring {
    struct asi_disp_isr_message entries[ASI_DISP_ISR_RING_CAPACITY];
    /* Written only by the producer. */
    uint32_t head;
    /* Written only by the consumer. */
    uint32_t tail;
    /* Diagnostics. dropped != 0 means the DPC fell behind the ISR. */
    uint32_t pushed;
    uint32_t popped;
    uint32_t dropped;
};

struct asi_disp_isr_large_ring {
    struct asi_disp_isr_message entries[ASI_DISP_ISR_LARGE_RING_CAPACITY];
    uint32_t head;
    uint32_t tail;
    uint32_t pushed;
    uint32_t popped;
    uint32_t dropped;
};

/* What the ISR decided, and what the platform layer must do about it. */
enum asi_disp_isr_action {
    /* FIFO was empty on entry: not our interrupt. Return FALSE and claim
     * nothing -- claiming an interrupt we did not cause would break sharing
     * and hide the real owner. */
    ASI_DISP_ISR_NOT_OURS = 0,
    /* Messages were taken and the FIFO is now empty. Queue the DPC, return
     * TRUE. */
    ASI_DISP_ISR_DRAINED = 1,
    /* The per-invocation budget was reached with messages still queued. Queue
     * the DPC and return TRUE; the line stays asserted and the HAL will call
     * again, which is correct for a level-triggered source. */
    ASI_DISP_ISR_BUDGET_EXHAUSTED = 2,
};

void asi_disp_isr_ring_init(struct asi_disp_isr_ring *ring);

/* Producer side. Returns false and counts a drop when the ring is full. */
bool asi_disp_isr_ring_push(struct asi_disp_isr_ring *ring, uint64_t payload,
                            uint32_t endpoint);

/* Consumer side. Returns false when empty. */
bool asi_disp_isr_ring_pop(struct asi_disp_isr_ring *ring,
                           struct asi_disp_isr_message *out);

uint32_t asi_disp_isr_ring_used(const struct asi_disp_isr_ring *ring);
bool asi_disp_isr_ring_empty(const struct asi_disp_isr_ring *ring);

/* True when a further push would be dropped. The production ISR must still
 * take the mailbox word first because leaving a level-triggered FIFO asserted
 * can starve the PASSIVE consumer. A full ring therefore records a drop and
 * the transaction deadline forces a fail-closed physical quiesce. */
bool asi_disp_isr_ring_full(const struct asi_disp_isr_ring *ring);

void asi_disp_isr_large_ring_init(struct asi_disp_isr_large_ring *ring);
bool asi_disp_isr_large_ring_push(struct asi_disp_isr_large_ring *ring,
                                  uint64_t payload, uint32_t endpoint);
bool asi_disp_isr_large_ring_pop(struct asi_disp_isr_large_ring *ring,
                                 struct asi_disp_isr_message *out);
uint32_t asi_disp_isr_large_ring_used(
    const struct asi_disp_isr_large_ring *ring);
bool asi_disp_isr_large_ring_empty(const struct asi_disp_isr_large_ring *ring);
bool asi_disp_isr_large_ring_full(const struct asi_disp_isr_large_ring *ring);

/*
 * Classify one ISR invocation from what it observed. `drained` is how many
 * messages the caller actually took this invocation; `more_pending` is
 * whether the FIFO still reports data after that.
 *
 * Kept separate from the MMIO so the decision -- the part that is easy to get
 * catastrophically wrong -- is host-testable on its own.
 */
enum asi_disp_isr_action asi_disp_isr_classify(uint32_t drained,
                                               bool more_pending);

#endif
