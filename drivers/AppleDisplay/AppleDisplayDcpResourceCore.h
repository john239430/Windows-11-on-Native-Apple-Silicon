/* SPDX-License-Identifier: MIT */
#ifndef ASI_APPLE_DISPLAY_DCP_RESOURCE_CORE_H
#define ASI_APPLE_DISPLAY_DCP_RESOURCE_CORE_H

#include <stddef.h>
#include <stdint.h>

#define ASI_DISP_DCP_RESOURCE_COUNT 6u
#define ASI_DISP_DCP_MEMORY_RESOURCE_COUNT \
    (ASI_DISP_DCP_RESOURCE_COUNT + 1u)
#define ASI_DISP_DCP_INTERRUPT_COUNT 5u

#define ASI_DISP_DCP_REG0_BASE UINT64_C(0x388000000)
#define ASI_DISP_DCP_REG0_LENGTH UINT64_C(0x0061c000)
#define ASI_DISP_DCP_DART_BASE UINT64_C(0x38930c000)
#define ASI_DISP_DCP_DART_LENGTH UINT64_C(0x00004000)
#define ASI_DISP_DISP0_DART_BASE UINT64_C(0x389304000)
#define ASI_DISP_DISP0_DART_LENGTH UINT64_C(0x00004000)
#define ASI_DISP_DCP_REG1_BASE UINT64_C(0x389320000)
#define ASI_DISP_DCP_REG1_LENGTH UINT64_C(0x00004000)
#define ASI_DISP_DCP_REG2_BASE UINT64_C(0x389344000)
#define ASI_DISP_DCP_REG2_LENGTH UINT64_C(0x00004000)
#define ASI_DISP_DCP_REG3_BASE UINT64_C(0x389800000)
#define ASI_DISP_DCP_REG3_LENGTH UINT64_C(0x00800000)

#define ASI_DISP_T6000_DCP_REG0_BASE UINT64_C(0x38a000000)
#define ASI_DISP_T6000_DCP_REG0_LENGTH UINT64_C(0x03000000)
#define ASI_DISP_T6000_DCP_DART_BASE UINT64_C(0x38b30c000)
#define ASI_DISP_T6000_DISP0_DART_BASE UINT64_C(0x38b304000)
#define ASI_DISP_T6000_DCP_REG1_BASE UINT64_C(0x38b320000)
#define ASI_DISP_T6000_DCP_REG2_BASE UINT64_C(0x38b344000)
#define ASI_DISP_T6000_DCP_REG3_BASE UINT64_C(0x38b800000)

#define ASI_DISP_DCP_ASC_CPU_BASE UINT64_C(0x389c00000)
#define ASI_DISP_DCP_ASC_CPU_LENGTH UINT64_C(0x00004000)
#define ASI_DISP_DCP_MAILBOX_BASE UINT64_C(0x389c08000)
#define ASI_DISP_DCP_MAILBOX_LENGTH UINT64_C(0x00004000)
#define ASI_DISP_DCP_ASC_CPU_OFFSET \
    (ASI_DISP_DCP_ASC_CPU_BASE - ASI_DISP_DCP_REG3_BASE)
#define ASI_DISP_DCP_MAILBOX_OFFSET \
    (ASI_DISP_DCP_MAILBOX_BASE - ASI_DISP_DCP_REG3_BASE)

#define ASI_DISP_DCP_DART_IRQ 911u
#define ASI_DISP_DCP_MAILBOX_IRQ0 932u
#define ASI_DISP_DCP_MAILBOX_IRQ1 933u
#define ASI_DISP_DCP_MAILBOX_IRQ2 934u
#define ASI_DISP_DCP_MAILBOX_IRQ3 935u

enum asi_disp_dcp_resource_status {
    ASI_DISP_DCP_RESOURCE_OK = 0,
    ASI_DISP_DCP_RESOURCE_ERR_ARGUMENT = -100,
    ASI_DISP_DCP_RESOURCE_ERR_COUNT = -101,
    ASI_DISP_DCP_RESOURCE_ERR_MEMORY = -102,
    ASI_DISP_DCP_RESOURCE_ERR_INTERRUPT = -103,
};

enum asi_disp_dcp_resource_role {
    ASI_DISP_DCP_RESOURCE_REG0 = 0,
    ASI_DISP_DCP_RESOURCE_DCP_DART,
    ASI_DISP_DCP_RESOURCE_DISP0_DART,
    ASI_DISP_DCP_RESOURCE_REG1,
    ASI_DISP_DCP_RESOURCE_REG2,
    ASI_DISP_DCP_RESOURCE_REG3,
};

struct asi_disp_dcp_memory_resource {
    uint64_t start;
    uint64_t length;
};

struct asi_disp_dcp_resource_inventory {
    struct asi_disp_dcp_memory_resource
        memory[ASI_DISP_DCP_RESOURCE_COUNT];
    struct asi_disp_dcp_memory_resource boot_framebuffer;
    /* Granted vectors in GRANT ORDER, densely packed, terminated by the
     * first zero. These are TRANSLATED vectors, not raw ACPI GSIVs; on this
     * machine GSIV 935 arrives as Vector 2305. */
    uint32_t interrupts[ASI_DISP_DCP_INTERRUPT_COUNT];
    int boot_framebuffer_present;
    int polling_only;
    int interrupts_ready;
};

/* Deliberately NOT a field here: a count of how many granted vectors happened
 * to equal a raw GSIV. This struct is embedded in AGXW_ADAPTER ahead of every
 * crash-decoder anchor, so growing it by one int moves all of them. The same
 * fact is derivable offline from the recorded vectors. */

/*
 * Validate the exact J414s DCP/DART resource set plus an optional seventh
 * boot-framebuffer window. The latter is a PnP ownership association for
 * dxgkrnl and is never mapped as DCP MMIO. Memory ordering is ignored and
 * Memory output is normalized by role. Zero interrupts means bounded polling
 * bring-up; one to five granted vectors enable the ISR path.
 *
 * The subset used to be rejected, and that was a real defect rather than
 * caution: DISP.asl grants 935 recv-not-empty ALONE on purpose, because 932
 * send-empty and 934 recv-empty are level lines asserted while the mailbox is
 * idle and would storm at DIRQL the moment routing worked, and 911 stays out
 * until a DART-fault handler exists. Demanding all five therefore rejected
 * the only grant the firmware ever intends to make, and NTAS0024 failed
 * StartDevice with CM_PROB_FAILED_POST_START.
 *
 * Interrupt vectors are NOT matched against the raw GSIV table. They arrive
 * from the translated resource list, where GSIV 935 shows up as Vector 2305,
 * so a by-value match against raw GSIVs rejects every real grant. Provenance
 * is guaranteed instead by the list itself: these descriptors are on our own
 * devnode's _CRS, after the doorbell the caller already claimed. Zero and
 * duplicate vectors still fail closed.
 */
int asi_disp_dcp_resources_validate(
    const struct asi_disp_dcp_memory_resource *memory, size_t memory_count,
    const uint32_t *interrupts, size_t interrupt_count,
    struct asi_disp_dcp_resource_inventory *inventory);

/*
 * Rebuild the dense list of granted vectors from a validated inventory.
 *
 * inventory->interrupts[] is indexed BY ROLE, not by grant order, so with a
 * partial grant its low slots are zero. Reading it as a dense prefix of length
 * ASI_DISP_DCP_INTERRUPT_COUNT is what made re-validation feed {0,0,0,0,935}
 * back into the validator and fail on the zeros. A granted vector is never 0,
 * so presence is exactly nonzero-ness. Returns the count written.
 */
size_t asi_disp_dcp_resources_granted_interrupts(
    const struct asi_disp_dcp_resource_inventory *inventory,
    uint32_t *out, size_t capacity);

/* Match the later DxgkCbAcquirePostDisplayOwnership result against the
 * firmware-published ownership resource without mapping that resource. */
int asi_disp_boot_framebuffer_matches(
    const struct asi_disp_dcp_resource_inventory *inventory,
    uint64_t physical_address, uint32_t pitch, uint32_t height);

#endif
