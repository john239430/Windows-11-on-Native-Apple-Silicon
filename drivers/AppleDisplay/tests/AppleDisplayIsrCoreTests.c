/* SPDX-License-Identifier: MIT */
#include "../AppleDisplayIsrCore.h"

#include <stdio.h>
#include <stdlib.h>

static void check(int condition, const char *what)
{
    if (!condition) {
        printf("apple-display-isr: FAIL: %s\n", what);
        exit(1);
    }
}

/*
 * The decision that, got wrong, livelocks the machine. A level-triggered line
 * is silenced only by draining, so "claimed but drained nothing" must be
 * unreachable.
 */
static void test_classify(void)
{
    check(asi_disp_isr_classify(0, false) == ASI_DISP_ISR_NOT_OURS,
          "empty FIFO is not our interrupt");
    check(asi_disp_isr_classify(0, true) == ASI_DISP_ISR_NOT_OURS,
          "draining nothing never claims the interrupt, even if data appears pending");
    check(asi_disp_isr_classify(1, false) == ASI_DISP_ISR_DRAINED,
          "drained and now empty");
    check(asi_disp_isr_classify(ASI_DISP_ISR_DRAIN_BUDGET, true) ==
              ASI_DISP_ISR_BUDGET_EXHAUSTED,
          "budget reached with more pending");
    check(asi_disp_isr_classify(ASI_DISP_ISR_DRAIN_BUDGET, false) ==
              ASI_DISP_ISR_DRAINED,
          "budget reached and FIFO emptied");

    /* The safety invariant, stated as a property over the whole input space:
     * an action that claims the interrupt implies at least one message was
     * taken off the FIFO. */
    for (uint32_t drained = 0; drained <= ASI_DISP_ISR_DRAIN_BUDGET; drained++) {
        for (int pending = 0; pending <= 1; pending++) {
            enum asi_disp_isr_action action =
                asi_disp_isr_classify(drained, pending != 0);
            if (action != ASI_DISP_ISR_NOT_OURS) {
                check(drained > 0,
                      "claiming the interrupt implies the FIFO was drained");
            }
        }
    }
}

static void test_ring_basic(void)
{
    struct asi_disp_isr_ring ring;
    struct asi_disp_isr_message message;

    asi_disp_isr_ring_init(&ring);
    check(asi_disp_isr_ring_empty(&ring), "starts empty");
    check(!asi_disp_isr_ring_pop(&ring, &message), "pop on empty fails");

    check(asi_disp_isr_ring_push(&ring, 0xAABBCCDDEEFF0011ull, 0x37),
          "push");
    check(asi_disp_isr_ring_used(&ring) == 1, "one used");
    check(asi_disp_isr_ring_pop(&ring, &message), "pop");
    check(message.payload == 0xAABBCCDDEEFF0011ull && message.endpoint == 0x37,
          "payload and endpoint survive the ring");
    check(asi_disp_isr_ring_empty(&ring), "empty again");
    check(ring.pushed == 1 && ring.popped == 1 && ring.dropped == 0,
          "counters");
}

/* A full ring must drop the newest and say so, never overwrite an entry the
 * consumer may be mid-read of. */
static void test_ring_overflow_drops_newest(void)
{
    struct asi_disp_isr_ring ring;
    struct asi_disp_isr_message message;
    uint32_t i;

    asi_disp_isr_ring_init(&ring);
    for (i = 0; i < ASI_DISP_ISR_RING_CAPACITY; i++)
        check(asi_disp_isr_ring_push(&ring, i, 0x37), "fill");
    check(asi_disp_isr_ring_used(&ring) == ASI_DISP_ISR_RING_CAPACITY, "full");

    check(!asi_disp_isr_ring_push(&ring, 0xDEAD, 0x37),
          "push on a full ring fails");
    check(ring.dropped == 1, "the drop is counted");

    /* The OLDEST entry must still be intact -- that is the whole point of
     * dropping the newest. */
    check(asi_disp_isr_ring_pop(&ring, &message) && message.payload == 0,
          "the oldest entry survived the overflow");
}

/* head/tail are free-running counters, so the ring must stay correct across
 * unsigned wrap. A ring that breaks after 4 billion messages breaks after
 * about four days at 120 Hz of chatty firmware. */
static void test_ring_survives_counter_wrap(void)
{
    struct asi_disp_isr_ring ring;
    struct asi_disp_isr_message message;
    uint32_t i;

    asi_disp_isr_ring_init(&ring);
    ring.head = 0xFFFFFFF0u;
    ring.tail = 0xFFFFFFF0u;
    check(asi_disp_isr_ring_empty(&ring), "empty at the wrap boundary");

    for (i = 0; i < 32u; i++) {
        check(asi_disp_isr_ring_push(&ring, 0x1000u + i, 0x37), "push across wrap");
        check(asi_disp_isr_ring_pop(&ring, &message), "pop across wrap");
        check(message.payload == 0x1000u + i, "value survives the wrap");
    }
    check(ring.head < 0x100u && ring.tail < 0x100u, "both counters wrapped");
    check(asi_disp_isr_ring_empty(&ring), "still consistent after wrapping");
}

/* Interleaved producer/consumer at capacity, the steady state a busy DCP
 * produces. */
static void test_ring_steady_state(void)
{
    struct asi_disp_isr_ring ring;
    struct asi_disp_isr_message message;
    uint32_t i;

    asi_disp_isr_ring_init(&ring);
    for (i = 0; i < 10u * ASI_DISP_ISR_RING_CAPACITY; i++) {
        check(asi_disp_isr_ring_push(&ring, i, 0x37), "steady push");
        check(asi_disp_isr_ring_pop(&ring, &message), "steady pop");
        check(message.payload == i, "FIFO order preserved");
    }
    check(ring.dropped == 0, "steady state never drops");
}

static void test_argument_guards(void)
{
    struct asi_disp_isr_message message;

    asi_disp_isr_ring_init(NULL);
    check(!asi_disp_isr_ring_push(NULL, 0, 0), "push null ring");
    check(!asi_disp_isr_ring_pop(NULL, &message), "pop null ring");
    check(asi_disp_isr_ring_used(NULL) == 0, "used null ring");
    check(asi_disp_isr_ring_empty(NULL), "null ring reads empty");
    {
        struct asi_disp_isr_ring ring;
        asi_disp_isr_ring_init(&ring);
        check(!asi_disp_isr_ring_pop(&ring, NULL), "pop null out");
    }
}

static void test_large_ring_burst_and_wrap(void)
{
    struct asi_disp_isr_large_ring ring;
    struct asi_disp_isr_message message;
    uint32_t i;

    asi_disp_isr_large_ring_init(&ring);
    check(asi_disp_isr_large_ring_empty(&ring), "large ring starts empty");
    check(!asi_disp_isr_large_ring_full(&ring), "large ring starts not full");
    /* Absorb a full 325+ message A401/A412/login burst without dropping. */
    for (i = 0; i < ASI_DISP_ISR_LARGE_RING_CAPACITY; i++) {
        check(asi_disp_isr_large_ring_push(&ring, 0x1000u + i, 0x37u),
              "large ring push within capacity");
    }
    check(asi_disp_isr_large_ring_full(&ring), "large ring full at 512");
    check(!asi_disp_isr_large_ring_push(&ring, 0xdeadbeefu, 0x37u),
          "large ring drops past 512");
    check(ring.dropped == 1u, "large ring drop counted");
    for (i = 0; i < ASI_DISP_ISR_LARGE_RING_CAPACITY; i++) {
        check(asi_disp_isr_large_ring_pop(&ring, &message), "large ring pop");
        check(message.payload == 0x1000u + i && message.endpoint == 0x37u,
              "large ring FIFO preserved");
    }
    check(asi_disp_isr_large_ring_empty(&ring), "large ring empty after drain");
    /* Wrap near UINT32_MAX. */
    ring.head = UINT32_MAX - 3u;
    ring.tail = UINT32_MAX - 3u;
    for (i = 0; i < 16u; i++) {
        check(asi_disp_isr_large_ring_push(&ring, 0x2000u + i, 0x20u),
              "large ring push across wrap");
    }
    for (i = 0; i < 16u; i++) {
        check(asi_disp_isr_large_ring_pop(&ring, &message) &&
                  message.payload == 0x2000u + i && message.endpoint == 0x20u,
              "large ring pop across wrap");
    }
    check(asi_disp_isr_large_ring_empty(&ring), "large ring empty after wrap");
}

int main(void)
{
    test_classify();
    test_ring_basic();
    test_ring_overflow_drops_newest();
    test_ring_survives_counter_wrap();
    test_ring_steady_state();
    test_argument_guards();
    test_large_ring_burst_and_wrap();

    printf("apple-display-isr: bounded ISR-to-DPC handoff passed\n");
    return 0;
}
