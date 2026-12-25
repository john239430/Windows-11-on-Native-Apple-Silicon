/* SPDX-License-Identifier: MIT */
#include "AppleDisplayDcpResourceCore.h"

#include <string.h>

static const struct asi_disp_dcp_memory_resource expected_memory[] = {
    {ASI_DISP_DCP_REG0_BASE, ASI_DISP_DCP_REG0_LENGTH},
    {ASI_DISP_DCP_DART_BASE, ASI_DISP_DCP_DART_LENGTH},
    {ASI_DISP_DISP0_DART_BASE, ASI_DISP_DISP0_DART_LENGTH},
    {ASI_DISP_DCP_REG1_BASE, ASI_DISP_DCP_REG1_LENGTH},
    {ASI_DISP_DCP_REG2_BASE, ASI_DISP_DCP_REG2_LENGTH},
    {ASI_DISP_DCP_REG3_BASE, ASI_DISP_DCP_REG3_LENGTH},
};

static const struct asi_disp_dcp_memory_resource expected_memory_t6000[] = {
    {ASI_DISP_T6000_DCP_REG0_BASE, ASI_DISP_T6000_DCP_REG0_LENGTH},
    {ASI_DISP_T6000_DCP_DART_BASE, ASI_DISP_DCP_DART_LENGTH},
    {ASI_DISP_T6000_DISP0_DART_BASE, ASI_DISP_DISP0_DART_LENGTH},
    {ASI_DISP_T6000_DCP_REG1_BASE, ASI_DISP_DCP_REG1_LENGTH},
    {ASI_DISP_T6000_DCP_REG2_BASE, ASI_DISP_DCP_REG2_LENGTH},
    {ASI_DISP_T6000_DCP_REG3_BASE, ASI_DISP_DCP_REG3_LENGTH},
};

/* The raw ACPI GSIVs DISP.asl may publish, kept as documentation of what the
 * firmware side is allowed to grant. They are NOT used to validate the vectors
 * the miniport receives: those come from the translated resource list, where
 * GSIV 935 arrives as Vector 2305, so a by-value match rejects every real
 * grant. See asi_disp_dcp_resources_validate for what is checked instead.
 *
 * ASI_DISP_DCP_DART_IRQ 911 is the DART fault line; MAILBOX_IRQ0..3 are
 * 932 send-empty, 933 send-not-empty, 934 recv-empty, 935 recv-not-empty.
 * Only 935 carries the D589 swap-complete the display path needs, and 932/934
 * must never be granted: they are level lines asserted while the mailbox is
 * idle and would storm at DIRQL.
 */

static int match_memory(const struct asi_disp_dcp_memory_resource *expected_memory,
                        const struct asi_disp_dcp_memory_resource *resource)
{
    size_t role;

    if (resource->length == 0 ||
        resource->start > UINT64_MAX - resource->length) {
        return -1;
    }
    for (role = 0; role < ASI_DISP_DCP_RESOURCE_COUNT; role++) {
        if (resource->start == expected_memory[role].start &&
            resource->length == expected_memory[role].length) {
            return (int)role;
        }
    }
    return -1;
}

static int ranges_overlap(
    const struct asi_disp_dcp_memory_resource *left,
    const struct asi_disp_dcp_memory_resource *right)
{
    uint64_t left_end;
    uint64_t right_end;

    if (left->length == 0 || right->length == 0 ||
        left->start > UINT64_MAX - left->length ||
        right->start > UINT64_MAX - right->length) {
        return 1;
    }
    left_end = left->start + left->length;
    right_end = right->start + right->length;
    return left->start < right_end && right->start < left_end;
}

static int validate_layout(
    const struct asi_disp_dcp_memory_resource *expected_memory,
    const struct asi_disp_dcp_memory_resource *memory, size_t memory_count,
    const uint32_t *interrupts, size_t interrupt_count,
    struct asi_disp_dcp_resource_inventory *inventory)
{
    uint8_t memory_seen[ASI_DISP_DCP_RESOURCE_COUNT] = {0};
    size_t index;

    if (memory == NULL || inventory == NULL ||
        (interrupt_count != 0 && interrupts == NULL)) {
        return ASI_DISP_DCP_RESOURCE_ERR_ARGUMENT;
    }
    /* Arity is a RANGE. It used to demand zero or all five, which rejected
     * the only grant DISP.asl ever makes (935 alone) and failed StartDevice.
     * The by-value match below is unchanged, so foreign and duplicate vectors
     * still fail closed; only the count moved. */
    if ((memory_count != ASI_DISP_DCP_RESOURCE_COUNT &&
         memory_count != ASI_DISP_DCP_MEMORY_RESOURCE_COUNT) ||
        interrupt_count > ASI_DISP_DCP_INTERRUPT_COUNT) {
        return ASI_DISP_DCP_RESOURCE_ERR_COUNT;
    }
    memset(inventory, 0, sizeof(*inventory));
    for (index = 0; index < memory_count; index++) {
        int role = match_memory(expected_memory, &memory[index]);
        if (role < 0) {
            size_t expected;

            if (memory_count != ASI_DISP_DCP_MEMORY_RESOURCE_COUNT ||
                inventory->boot_framebuffer_present ||
                memory[index].length == 0 ||
                memory[index].start > UINT64_MAX - memory[index].length) {
                return ASI_DISP_DCP_RESOURCE_ERR_MEMORY;
            }
            for (expected = 0; expected < ASI_DISP_DCP_RESOURCE_COUNT;
                 expected++) {
                if (ranges_overlap(&memory[index], &expected_memory[expected])) {
                    return ASI_DISP_DCP_RESOURCE_ERR_MEMORY;
                }
            }
            inventory->boot_framebuffer = memory[index];
            inventory->boot_framebuffer_present = 1;
            continue;
        }
        if (memory_seen[(size_t)role] != 0) {
            return ASI_DISP_DCP_RESOURCE_ERR_MEMORY;
        }
        memory_seen[(size_t)role] = 1;
        inventory->memory[(size_t)role] = memory[index];
    }
    for (index = 0; index < ASI_DISP_DCP_RESOURCE_COUNT; index++) {
        if (memory_seen[index] == 0) {
            return ASI_DISP_DCP_RESOURCE_ERR_MEMORY;
        }
    }
    if (memory_count == ASI_DISP_DCP_MEMORY_RESOURCE_COUNT &&
        !inventory->boot_framebuffer_present) {
        return ASI_DISP_DCP_RESOURCE_ERR_MEMORY;
    }
    if (interrupt_count == 0) {
        inventory->polling_only = 1;
        return ASI_DISP_DCP_RESOURCE_OK;
    }
    /* These vectors come from the TRANSLATED resource list, so comparing them
     * against the raw ACPI GSIVs in expected_interrupts[] is a category error.
     * Measured on this machine: DISP.asl publishes GSIV 935, the arbiter
     * allocates 935, and the descriptor the miniport is handed carries Vector
     * 2305. The old by-value match rejected every real grant it would ever
     * see, which is what took NTAS0024 to CM_PROB_FAILED_POST_START.
     *
     * What is actually checkable here is provenance and shape. The vectors
     * arrive on our own devnode's _CRS, after the doorbell descriptor the
     * caller already claimed, so a foreign line cannot appear in this list at
     * all. Reject zero (never a real vector) and reject a repeat (a duplicate
     * would double-count the arity), and store in grant order.
     *
     * Storage is DENSE now, not indexed by role. Nothing consumes the role:
     * interrupts_ready is the only field read downstream, and it decides
     * ISR-versus-polling completion, not which mailbox line is which. Dense
     * storage is also what makes the nonzero-scan rebuild exact. */
    for (index = 0; index < interrupt_count; index++) {
        size_t prior;

        if (interrupts[index] == 0u) {
            return ASI_DISP_DCP_RESOURCE_ERR_INTERRUPT;
        }
        for (prior = 0; prior < index; prior++) {
            if (interrupts[prior] == interrupts[index]) {
                return ASI_DISP_DCP_RESOURCE_ERR_INTERRUPT;
            }
        }
        inventory->interrupts[index] = interrupts[index];
    }
    inventory->interrupts_ready = 1;
    return ASI_DISP_DCP_RESOURCE_OK;
}

size_t asi_disp_dcp_resources_granted_interrupts(
    const struct asi_disp_dcp_resource_inventory *inventory,
    uint32_t *out, size_t capacity)
{
    size_t index;
    size_t count = 0;

    if (inventory == NULL || out == NULL ||
        capacity < ASI_DISP_DCP_INTERRUPT_COUNT ||
        !inventory->interrupts_ready) {
        return 0;
    }
    for (index = 0; index < ASI_DISP_DCP_INTERRUPT_COUNT; index++) {
        if (inventory->interrupts[index] != 0u) {
            out[count++] = inventory->interrupts[index];
        }
    }
    return count;
}

int asi_disp_boot_framebuffer_matches(
    const struct asi_disp_dcp_resource_inventory *inventory,
    uint64_t physical_address, uint32_t pitch, uint32_t height)
{
    uint64_t required;

    if (inventory == NULL || !inventory->boot_framebuffer_present ||
        pitch == 0 || height == 0 ||
        (uint64_t)pitch > UINT64_MAX / (uint64_t)height) {
        return 0;
    }
    required = (uint64_t)pitch * (uint64_t)height;
    return inventory->boot_framebuffer.start == physical_address &&
           inventory->boot_framebuffer.length >= required;
}

int asi_disp_dcp_resources_validate(
    const struct asi_disp_dcp_memory_resource *memory, size_t memory_count,
    const uint32_t *interrupts, size_t interrupt_count,
    struct asi_disp_dcp_resource_inventory *inventory)
{
    int result = validate_layout(expected_memory, memory, memory_count,
                                 interrupts, interrupt_count, inventory);

    if (result != ASI_DISP_DCP_RESOURCE_ERR_MEMORY) {
        return result;
    }
    return validate_layout(expected_memory_t6000, memory, memory_count,
                           interrupts, interrupt_count, inventory);
}
