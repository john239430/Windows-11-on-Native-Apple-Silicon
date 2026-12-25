/* SPDX-License-Identifier: MIT */
#ifndef APPLE_PMP_DART_H_
#define APPLE_PMP_DART_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ApplePmpHandoff.h"

#define APPLE_PMP_DART_PAGE_SHIFT 14u
#define APPLE_PMP_DART_PAGE_SIZE  (UINT64_C(1) << APPLE_PMP_DART_PAGE_SHIFT)
#define APPLE_PMP_DART_MAX_TABLES 64u
#define APPLE_PMP_DART_MAX_ALLOCS 96u

#define APPLE_PMP_DART_OK           0
#define APPLE_PMP_DART_ERR_ARG     -1
#define APPLE_PMP_DART_ERR_LOCKED  -2
#define APPLE_PMP_DART_ERR_NOMEM   -3
#define APPLE_PMP_DART_ERR_RANGE   -4
#define APPLE_PMP_DART_ERR_TIMEOUT -5
#define APPLE_PMP_DART_ERR_PARAMS  -6

struct apple_pmp_dart_ops {
    void *ctx;
    uint32_t (*read32)(void *ctx, uint32_t offset);
    void (*write32)(void *ctx, uint32_t offset, uint32_t value);
    void (*barrier)(void *ctx);
    void (*delay_us)(void *ctx, uint32_t us);
    /* Allocate zeroed non-cached/coherent 16 KiB-aligned contiguous memory. */
    int (*alloc_dma)(void *ctx, size_t size, void **va_out, uint64_t *pa_out);
    void (*free_dma)(void *ctx, void *va, size_t size);
    /* Map/unmap pre-existing physical DART page tables (for iBoot-locked DARTs). */
    void *(*map_phys)(void *ctx, uint64_t pa, size_t size);
    void (*unmap_phys)(void *ctx, void *va, size_t size);
};

struct apple_pmp_dart_table {
    uint64_t *va;
    uint64_t  pa;
    uint32_t  level; /* 0 = L0 root (4-level), 1 = L1, 2 = L2 leaf table */
    uint32_t  index; /* parent slot index */
    uint32_t  parent_slot; /* slot in tables[] for L2 -> L1 */
    bool      inherited;
};

struct apple_pmp_dart_alloc {
    bool      in_use;
    bool      reusable; /* freed by PMP, kept mapped for reuse or unmapped */
    void     *va;
    uint64_t  pa;
    uint64_t  dva;
    size_t    alloc_size; /* rounded up to 16 KiB */
    size_t    req_size;
};

struct apple_pmp_dart {
    struct apple_pmp_dart_ops ops;
    uint32_t dart_type; /* AURA_PMP_DART_* */
    uint32_t sid;
    bool     locked;
    bool     four_level;
    bool     initialized;
    bool     failed;
    uint32_t hw_params3;
    uint32_t hw_protect;
    uint32_t hw_tcr;
    uint32_t hw_ttbr;
    uint64_t dva_base;
    uint64_t dva_cursor;
    uint64_t dva_limit;

    /* Root page table (L0 for 4-level T8110, or L1[0..3] for 3-level/T8020/T6000) */
    uint64_t *root_va[4];
    uint64_t  root_pa[4];

    struct apple_pmp_dart_table tables[APPLE_PMP_DART_MAX_TABLES];
    uint32_t table_count;

    struct apple_pmp_dart_alloc allocs[APPLE_PMP_DART_MAX_ALLOCS];
    uint32_t live_allocs;
    uint64_t live_bytes;
};

int apple_pmp_dart_init(struct apple_pmp_dart *dart,
                        const struct apple_pmp_dart_ops *ops,
                        uint32_t dart_type,
                        uint32_t sid,
                        uint32_t dma_bits,
                        uint64_t hint_vm_base,
                        uint64_t hint_vm_size);

int apple_pmp_dart_map_pages(struct apple_pmp_dart *dart,
                             uint64_t dva,
                             uint64_t pa,
                             size_t size,
                             bool mmio);

int apple_pmp_dart_unmap_pages(struct apple_pmp_dart *dart,
                               uint64_t dva,
                               size_t size);

int apple_pmp_dart_tlb_flush(struct apple_pmp_dart *dart);

/* Allocate coherent DMA buffer and map into DART; returns VA and DVA. */
int apple_pmp_dart_alloc_buffer(struct apple_pmp_dart *dart,
                                size_t size,
                                void **va_out,
                                uint64_t *dva_out);

/* Free a previously allocated DVA buffer (marks slot reusable for fast PMP MALLOC/FREE). */
int apple_pmp_dart_free_buffer(struct apple_pmp_dart *dart, uint64_t dva);

/* Lookup live allocation by DVA (returns VA and mapped size). */
void *apple_pmp_dart_lookup(struct apple_pmp_dart *dart, uint64_t dva, size_t *size_out);

/* Read DART hardware fault registers (returns true if fault flag is latched). */
bool apple_pmp_dart_read_fault(struct apple_pmp_dart *dart,
                               uint32_t *error_reg_out,
                               uint64_t *fault_addr_out);

#endif /* APPLE_PMP_DART_H_ */
