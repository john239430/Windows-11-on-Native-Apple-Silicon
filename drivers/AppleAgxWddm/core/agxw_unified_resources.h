/* SPDX-License-Identifier: MIT */
#ifndef AGXW_UNIFIED_RESOURCES_H
#define AGXW_UNIFIED_RESOURCES_H
#include <stddef.h>
#include <stdint.h>
#include "AppleDisplayDirectCore.h"
#define AGXW_UNIFIED_GPU_RESOURCES 9u
#define AGXW_UNIFIED_RESOURCES (AGXW_UNIFIED_GPU_RESOURCES + ASI_DIRECT_RESOURCE_COUNT)
#define AGXW_UNIFIED_POOL_RESOURCES (AGXW_UNIFIED_RESOURCES + 1u)
#define AGXW_J804_EXTRA_RESOURCES 6u
#define AGXW_J804_UNIFIED_RESOURCES (AGXW_UNIFIED_RESOURCES + AGXW_J804_EXTRA_RESOURCES)
#define AGXW_UNIFIED_MAX_RESOURCES AGXW_J804_UNIFIED_RESOURCES
#define AGXW_UNIFIED_MEMORY_COMBINEDWRITE 0x08u
#define AGXW_UNIFIED_MEMORY_CACHEABLE 0x20u
/* Option A (j813-mu-gpu-pool): 17th AURA8171 QWordMemory resource is the
 * firmware-reserved contiguous GPU local pool (WriteCombining, ReadWrite,
 * 32 MiB aligned, 32 MiB..1 GiB, 42-bit DRAM, disjoint from OS RAM). */
#define AGXW_UNIFIED_LOCAL_POOL_ALIGN (UINT64_C(32) << 20)
#define AGXW_UNIFIED_LOCAL_POOL_MIN_SIZE (UINT64_C(32) << 20)
#define AGXW_UNIFIED_LOCAL_POOL_MAX_SIZE (UINT64_C(1) << 30)
struct agxw_unified_resource {
    uint64_t start, length;
    uint32_t flags;
};
struct agxw_unified_inventory {
    struct agxw_unified_resource gpu[AGXW_UNIFIED_GPU_RESOURCES];
    struct asi_direct_range display[ASI_DIRECT_RESOURCE_COUNT];
};
/* J804 (T8152, M6 G18G) disjoint subpage MMIOs appended to _CRS indices 16..21:
 * [0]=mbox_gfx (0x316020100+0x80), [1]=mbox_gfx1 (0x316020200+0x80),
 * [2]=psd_sgx (0x303a10300+0x100), [3]=psd_gfx (0x303a15100+0x100),
 * [4]=psd_gfx1 (0x303a15200+0x100), [5]=mbox_dcp (0x316020500+0x80).
 * Kept out of struct agxw_unified_inventory so frozen AGXW_ADAPTER offsets
 * never move. */
struct agxw_j804_extra_resources {
    struct agxw_unified_resource windows[AGXW_J804_EXTRA_RESOURCES];
};
/* Return 0 only when the complete range is known not to overlap OS RAM.
 * Unknown/error is negative and refuses admission. No MMIO is touched. */
typedef int (*agxw_unified_ram_overlap)(void *, uint64_t, uint64_t);
/* The translated CM_RESOURCE_LIST as Windows keeps it (WDK layout, 4-byte
 * packing): ULONG Count; INTERFACE_TYPE; ULONG BusNumber; USHORT Version,
 * Revision; ULONG partial Count (20 bytes), then 20-byte partial descriptors
 * (UCHAR Type, UCHAR ShareDisposition, USHORT Flags, a 16-byte union whose
 * Memory form is LARGE_INTEGER Start at +4 and ULONG Length at +12). The km
 * asserts this layout at compile time (AppleAgxWddmUnified.c). */
#define AGXW_UNIFIED_CM_LIST_HEADER_BYTES 20u
#define AGXW_UNIFIED_CM_DESCRIPTOR_BYTES 20u
#define AGXW_UNIFIED_CM_TYPE_INTERRUPT 2u
#define AGXW_UNIFIED_CM_TYPE_MEMORY 3u
#define AGXW_UNIFIED_CM_TYPE_DEVICE_PRIVATE 129u
#define AGXW_UNIFIED_MAX_INTERRUPTS 3u
/* RESOURCE-WALK-FAILURES.md: exactly one full list; device-private entries
 * skipped wherever they are (Windows' ACPI driver follows each memory entry
 * with one); 0..3 CmResourceTypeInterrupt entries (GFX 998, GFX1 999 ASCWrap
 * v6 mailbox IRQs, optional DCP 779 ASC v4 mailbox IRQ); 16 (legacy) or 17
 * (GPUP local pool) memory entries, recorded in their own order (memory[i] is
 * the i-th MEMORY entry, never descriptor i); any other type or >3 interrupts
 * refuses. Reads only the `bytes` given. */
#define AGXW_UNIFIED_CM_MAX_PARTIALS 64u /* RESOURCE-WALK-FAILURES.md DG2 */
/* What the walk saw, for AgxwResourceWalkV1 (DG1). Counts only. */
enum agxw_unified_walk_code {
    AGXW_UNIFIED_WALK_OK = 0,
    AGXW_UNIFIED_WALK_ARGUMENT = 1,     /* no list, or shorter than its header */
    AGXW_UNIFIED_WALK_LISTS = 2,        /* not exactly one full list */
    AGXW_UNIFIED_WALK_CAP = 3,          /* partial count above AGXW_UNIFIED_CM_MAX_PARTIALS */
    AGXW_UNIFIED_WALK_TRUNCATED = 4,    /* partial count beyond the list's bytes */
    AGXW_UNIFIED_WALK_OTHER_TYPE = 5,   /* neither memory nor device-private */
    AGXW_UNIFIED_WALK_TOO_MANY = 6,     /* an 18th memory entry (above 16 legacy / 17 pool) */
    AGXW_UNIFIED_WALK_BAD_START = 7,    /* a memory start of 0 or above INT64_MAX */
    AGXW_UNIFIED_WALK_TOO_FEW = 8       /* fewer than 16 memory entries */
};
struct agxw_unified_walk_report {
    uint32_t code;
    uint32_t full_lists;      /* the list's Count */
    uint32_t partials;        /* the full list's partial Count */
    uint32_t memory;          /* memory entries seen */
    uint32_t private_entries; /* device-private entries skipped */
    uint32_t other;           /* entries of any other type seen */
    uint32_t first_bad_index; /* the refusing entry, UINT32_MAX for none */
    uint32_t first_bad_type;
};
/* report and interrupt_count may be NULL. Accepts 16 (legacy 094f1e5) or 17
 * (GPUP local pool) memory entries and 0..3 hardware interrupt entries. */
int agxw_unified_resource_walk_ex(const uint8_t *list, size_t bytes,
    struct agxw_unified_resource memory[AGXW_UNIFIED_POOL_RESOURCES], size_t *count,
    size_t *interrupt_count, struct agxw_unified_walk_report *report);
int agxw_unified_resource_walk(const uint8_t *list, size_t bytes,
    struct agxw_unified_resource memory[AGXW_UNIFIED_POOL_RESOURCES], size_t *count,
    struct agxw_unified_walk_report *report);
int agxw_unified_resources(const struct agxw_unified_resource *memory,
    size_t count, size_t interrupt_count, agxw_unified_ram_overlap overlap,
    void *context, struct agxw_unified_inventory *out);
int agxw_unified_resources_with_pool(
    const struct agxw_unified_resource *memory, size_t count,
    size_t interrupt_count, agxw_unified_ram_overlap overlap, void *context,
    struct agxw_unified_inventory *out, struct agxw_unified_resource *local_pool_out,
    uint32_t *has_local_pool_out);
/* J516c (T6031, G15C) unified _CRS validation: 2 MMIO (SGX, GFX-ASC) +
 * 7 Cacheable iBoot carveouts (handoff, ttbs, pagetables, shared_l2, text,
 * data, shared_ro) + 7 J516c display windows (validated against
 * asi_dcp_board_j516c) + 0..1 interrupt (agx_mbox 992 -> AIC3 1246). */
int agxw_j516c_unified_resources(const struct agxw_unified_resource *memory,
    size_t count, size_t interrupt_count, agxw_unified_ram_overlap overlap,
    void *context, struct agxw_unified_inventory *out);
/* J514s (T6030, G15S) unified _CRS validation: 2 MMIO (SGX, GFX-ASC) +
 * 7 Cacheable iBoot carveouts + 7 J514s display windows + 0..2 interrupts
 * (agx_mbox 835, dcp_mbox 592). */
int agxw_j514s_unified_resources(const struct agxw_unified_resource *memory,
    size_t count, size_t interrupt_count, agxw_unified_ram_overlap overlap,
    void *context, struct agxw_unified_inventory *out);
/* J313 (T8103, M1 G13G, 26B131) unified _CRS validation: 2 MMIO (SGX, GFX-ASC) +
 * 7 Cacheable 40-bit DRAM iBoot carveouts (handoff, ttbs, pagetables, shared_l2,
 * text, data, shared_ro) + 7 J313 display windows (validated against
 * asi_dcp_board_j313) + 0..2 interrupts (IRQ 0 = 578 agx_mbox, IRQ 1 = 430 dcp_mbox). */
int agxw_j313_unified_resources(const struct agxw_unified_resource *memory,
    size_t count, size_t interrupt_count, agxw_unified_ram_overlap overlap,
    void *context, struct agxw_unified_inventory *out);
/* J804 (T8152, M6 G18G) unified _CRS walk (22 memory entries + 0..3 IRQs) and
 * resource validation (3 GPU MMIO + 6 Cacheable 42-bit carveouts + 7 J804
 * display windows + 6 disjoint subpage post-office/PSD MMIO windows). */
int agxw_unified_resource_walk_j804(const uint8_t *list, size_t bytes,
    struct agxw_unified_resource memory[AGXW_J804_UNIFIED_RESOURCES], size_t *count,
    size_t *interrupt_count, struct agxw_unified_walk_report *report);
int agxw_j804_unified_resources(const struct agxw_unified_resource *memory,
    size_t count, size_t interrupt_count, agxw_unified_ram_overlap overlap,
    void *context, struct agxw_unified_inventory *out,
    struct agxw_j804_extra_resources *extra_out);
/* Generic multi-SoC unified _CRS validation for non-pinned profiles (M1 Pro/Max/Ultra,
 * M2 family, M3/M3 Pro, M4 family, A18 Pro, M5 Pro/Max/Ultra): validates alignment,
 * non-overlap, OS-RAM disjointness, OAS bounds, and single-ASC (2 MMIO + 7 carveouts)
 * vs dual-ASC (3 MMIO + 6 carveouts + optional 17th WC local pool) shape. */
int agxw_multi_unified_resources(const struct agxw_unified_resource *memory,
    size_t count, size_t interrupt_count, int single_asc, uint32_t oas_bits,
    agxw_unified_ram_overlap overlap, void *context,
    struct agxw_unified_inventory *out, struct agxw_unified_resource *local_pool_out,
    uint32_t *has_local_pool_out);
#endif
