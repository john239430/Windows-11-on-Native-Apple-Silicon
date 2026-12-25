/* SPDX-License-Identifier: MIT */
#ifndef NTASI_APPLE_DART_H
#define NTASI_APPLE_DART_H

/*
 * Apple DART (IOMMU) page-table-entry contract, host-testable seam.
 *
 * Ported from the MIT-licensed m1n1 driver (repos/m1n1/src/dart.c). DART is the
 * DMA gate for every coprocessor/peripheral device (NVMe/ANS, display, USB,
 * SIO). This seam models the leaf-PTE encode/decode and its per-generation
 * parameterization; no MMIO/UEFI/WDK deps.
 *
 * The subtlety this pins: m1n1 builds a PTE as
 *   pte = FIELD_PREP(offset_mask, paddr >> DART_PTE_OFFSET_SHIFT)
 *         | pte_flags | extra_flags;
 * and reads it back as
 *   paddr = FIELD_GET(offset_mask, pte) << DART_PTE_OFFSET_SHIFT;
 * with DART_PTE_OFFSET_SHIFT == 14 (16 KiB pages). The `offset_mask` differs by
 * DART generation, so the SAME physical address lands in DIFFERENT PTE bits:
 *   - T8020: offset_mask = bits[39:14] (field shift 14)
 *   - T6000/T8110: offset_mask = bits[39:10] (field shift 10)
 * Which generation T6050 uses is an ADT fact, not decided here — callers pass
 * the params in.
 */

#include <stdbool.h>
#include <stdint.h>

#define NTASI_DART_PTE_OFFSET_SHIFT 14u
#define NTASI_DART_PAGE_SIZE        (1u << NTASI_DART_PTE_OFFSET_SHIFT) /* 16 KiB */
#define NTASI_DART_PTE_VALID        (1ull << 0)
#define NTASI_DART_PTE_DISABLE_SP   (1ull << 1) /* T8020 */

/* GENMASK(h,l): contiguous bit field, bits l..h inclusive. */
#define NTASI_DART_GENMASK(h, l) \
    ((((uint64_t)~0ull) - (((uint64_t)1 << (l)) - 1)) & \
     (((uint64_t)~0ull) >> (63 - (h))))

enum ntasi_dart_status {
    NTASI_DART_OK = 0,
    NTASI_DART_ERR_ARGUMENT = -1,
    NTASI_DART_ERR_ALIGN = -2,   /* physical address not 16 KiB aligned */
    NTASI_DART_ERR_RANGE = -3,   /* address does not fit the offset field */
    NTASI_DART_ERR_INVALID = -4, /* PTE valid bit clear on decode */
};

struct ntasi_dart_params {
    uint64_t offset_mask; /* GENMASK for the physical-offset field */
    uint64_t pte_flags;   /* flags OR'd into every leaf PTE (incl. VALID) */
};

/* Canonical parameter sets from m1n1 (dart_t8020 / dart_t6000 / dart_t8110 / dart_gen3). */
extern const struct ntasi_dart_params ntasi_dart_params_t8020;
extern const struct ntasi_dart_params ntasi_dart_params_t6000;
extern const struct ntasi_dart_params ntasi_dart_params_t8110;
extern const struct ntasi_dart_params ntasi_dart_params_gen3;

/* Lowest set bit of a contiguous mask = the FIELD_PREP/FIELD_GET shift. */
uint32_t ntasi_dart_field_shift(uint64_t mask);

/*
 * Build the leaf PTE for `paddr` (must be 16 KiB aligned and fit the field),
 * OR-ing in `extra_flags`. Returns NTASI_DART_OK and writes *pte, else an error
 * without writing *pte. Rejects, rather than silently truncating, a paddr too
 * large for the generation's offset field.
 */
int ntasi_dart_pte_encode(const struct ntasi_dart_params *params, uint64_t paddr,
                          uint64_t extra_flags, uint64_t *pte);

/* Recover the physical address from a valid leaf PTE. */
int ntasi_dart_pte_decode(const struct ntasi_dart_params *params, uint64_t pte,
                          uint64_t *paddr);

bool ntasi_dart_pte_is_valid(uint64_t pte);

#endif
