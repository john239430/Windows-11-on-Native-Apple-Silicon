/* SPDX-License-Identifier: MIT */
#include "AppleDisplayIsrCore.h"

#include <string.h>

void asi_disp_isr_ring_init(struct asi_disp_isr_ring *ring)
{
    if (ring != NULL)
        memset(ring, 0, sizeof(*ring));
}

uint32_t asi_disp_isr_ring_used(const struct asi_disp_isr_ring *ring)
{
    uint32_t head;
    uint32_t tail;

    if (ring == NULL)
        return 0;
    /* Unsigned wrap is well defined and head - tail stays correct across it,
     * which is why head/tail are free-running counters rather than indices. */
    head = __atomic_load_n(&ring->head, __ATOMIC_ACQUIRE);
    tail = __atomic_load_n(&ring->tail, __ATOMIC_ACQUIRE);
    return head - tail;
}

bool asi_disp_isr_ring_empty(const struct asi_disp_isr_ring *ring)
{
    return asi_disp_isr_ring_used(ring) == 0;
}

bool asi_disp_isr_ring_full(const struct asi_disp_isr_ring *ring)
{
    if (ring == NULL)
        return true;
    return asi_disp_isr_ring_used(ring) >= ASI_DISP_ISR_RING_CAPACITY;
}

bool asi_disp_isr_ring_push(struct asi_disp_isr_ring *ring, uint64_t payload,
                            uint32_t endpoint)
{
    uint32_t head;
    uint32_t index;
    uint32_t tail;

    if (ring == NULL)
        return false;
    head = __atomic_load_n(&ring->head, __ATOMIC_RELAXED);
    tail = __atomic_load_n(&ring->tail, __ATOMIC_ACQUIRE);
    if (head - tail >= ASI_DISP_ISR_RING_CAPACITY) {
        /* Drop the NEWEST rather than overwrite the oldest: the consumer may
         * be mid-read of the oldest slot, and corrupting a message the DPC is
         * already parsing is worse than losing one it never saw. */
        (void)__atomic_fetch_add(&ring->dropped, 1u, __ATOMIC_RELAXED);
        return false;
    }
    index = head & (ASI_DISP_ISR_RING_CAPACITY - 1u);
    ring->entries[index].payload = payload;
    ring->entries[index].endpoint = endpoint;
    (void)__atomic_fetch_add(&ring->pushed, 1u, __ATOMIC_RELAXED);
    /* Publish the initialized slot. The consumer's acquire load of head makes
     * both fields visible before it reads this entry. */
    __atomic_store_n(&ring->head, head + 1u, __ATOMIC_RELEASE);
    return true;
}

bool asi_disp_isr_ring_pop(struct asi_disp_isr_ring *ring,
                           struct asi_disp_isr_message *out)
{
    uint32_t head;
    uint32_t index;
    uint32_t tail;

    if (ring == NULL || out == NULL)
        return false;
    tail = __atomic_load_n(&ring->tail, __ATOMIC_RELAXED);
    head = __atomic_load_n(&ring->head, __ATOMIC_ACQUIRE);
    if (head == tail)
        return false;
    index = tail & (ASI_DISP_ISR_RING_CAPACITY - 1u);
    *out = ring->entries[index];
    (void)__atomic_fetch_add(&ring->popped, 1u, __ATOMIC_RELAXED);
    /* Release the consumed slot only after the payload copy is complete. */
    __atomic_store_n(&ring->tail, tail + 1u, __ATOMIC_RELEASE);
    return true;
}

void asi_disp_isr_large_ring_init(struct asi_disp_isr_large_ring *ring)
{
    if (ring != NULL)
        memset(ring, 0, sizeof(*ring));
}

uint32_t asi_disp_isr_large_ring_used(
    const struct asi_disp_isr_large_ring *ring)
{
    uint32_t head;
    uint32_t tail;

    if (ring == NULL)
        return 0;
    head = __atomic_load_n(&ring->head, __ATOMIC_ACQUIRE);
    tail = __atomic_load_n(&ring->tail, __ATOMIC_ACQUIRE);
    return head - tail;
}

bool asi_disp_isr_large_ring_empty(const struct asi_disp_isr_large_ring *ring)
{
    return asi_disp_isr_large_ring_used(ring) == 0;
}

bool asi_disp_isr_large_ring_full(const struct asi_disp_isr_large_ring *ring)
{
    if (ring == NULL)
        return true;
    return asi_disp_isr_large_ring_used(ring) >=
           ASI_DISP_ISR_LARGE_RING_CAPACITY;
}

bool asi_disp_isr_large_ring_push(struct asi_disp_isr_large_ring *ring,
                                  uint64_t payload, uint32_t endpoint)
{
    uint32_t head;
    uint32_t index;
    uint32_t tail;

    if (ring == NULL)
        return false;
    head = __atomic_load_n(&ring->head, __ATOMIC_RELAXED);
    tail = __atomic_load_n(&ring->tail, __ATOMIC_ACQUIRE);
    if (head - tail >= ASI_DISP_ISR_LARGE_RING_CAPACITY) {
        (void)__atomic_fetch_add(&ring->dropped, 1u, __ATOMIC_RELAXED);
        return false;
    }
    index = head & (ASI_DISP_ISR_LARGE_RING_CAPACITY - 1u);
    ring->entries[index].payload = payload;
    ring->entries[index].endpoint = endpoint;
    (void)__atomic_fetch_add(&ring->pushed, 1u, __ATOMIC_RELAXED);
    __atomic_store_n(&ring->head, head + 1u, __ATOMIC_RELEASE);
    return true;
}

bool asi_disp_isr_large_ring_pop(struct asi_disp_isr_large_ring *ring,
                                 struct asi_disp_isr_message *out)
{
    uint32_t head;
    uint32_t index;
    uint32_t tail;

    if (ring == NULL || out == NULL)
        return false;
    tail = __atomic_load_n(&ring->tail, __ATOMIC_RELAXED);
    head = __atomic_load_n(&ring->head, __ATOMIC_ACQUIRE);
    if (head == tail)
        return false;
    index = tail & (ASI_DISP_ISR_LARGE_RING_CAPACITY - 1u);
    *out = ring->entries[index];
    (void)__atomic_fetch_add(&ring->popped, 1u, __ATOMIC_RELAXED);
    __atomic_store_n(&ring->tail, tail + 1u, __ATOMIC_RELEASE);
    return true;
}

enum asi_disp_isr_action asi_disp_isr_classify(uint32_t drained,
                                               bool more_pending)
{
    /*
     * Draining nothing means the FIFO was empty on entry, so the interrupt
     * was not ours. Claiming it anyway would hide the real owner; and on a
     * level-triggered line, claiming without draining is precisely the storm.
     */
    if (drained == 0)
        return ASI_DISP_ISR_NOT_OURS;
    if (more_pending)
        return ASI_DISP_ISR_BUDGET_EXHAUSTED;
    return ASI_DISP_ISR_DRAINED;
}
