/* SPDX-License-Identifier: MIT */
#include "AppleDartCore.h"

#include <stddef.h>

/*
 * pte_flags mirror m1n1's dart_params:
 *   FIELD_PREP(DART_PTE_SP_END=GENMASK(51,40), 0xfff) == (0xfffull << 40)
 *   FIELD_PREP(DART_PTE_SP_START=GENMASK(63,52), 0)   == 0
 * plus DART_T8020_PTE_DISABLE_SP (T8020 only) and DART_PTE_VALID.
 */
#define NTASI_DART_SP_END_MAX (0xfffull << 40)

const struct ntasi_dart_params ntasi_dart_params_t8020 = {
    .offset_mask = NTASI_DART_GENMASK(39, 14),
    .pte_flags = NTASI_DART_SP_END_MAX | NTASI_DART_PTE_DISABLE_SP | NTASI_DART_PTE_VALID,
};

const struct ntasi_dart_params ntasi_dart_params_t6000 = {
    .offset_mask = NTASI_DART_GENMASK(39, 10),
    .pte_flags = NTASI_DART_SP_END_MAX | NTASI_DART_PTE_VALID,
};

const struct ntasi_dart_params ntasi_dart_params_t8110 = {
    .offset_mask = NTASI_DART_GENMASK(39, 10),
    .pte_flags = NTASI_DART_SP_END_MAX | NTASI_DART_PTE_VALID,
};

/* T8152 (M6) Gen3 DART: 42-bit PA in bits [37:10], SP_END=0xfff, cacheable VALID. */
const struct ntasi_dart_params ntasi_dart_params_gen3 = {
    .offset_mask = NTASI_DART_GENMASK(37, 10),
    .pte_flags = NTASI_DART_SP_END_MAX | NTASI_DART_PTE_VALID,
};

uint32_t ntasi_dart_field_shift(uint64_t mask)
{
    uint32_t shift = 0;

    if (mask == 0)
        return 0;
    while ((mask & 1ull) == 0) {
        mask >>= 1;
        shift++;
    }
    return shift;
}

int ntasi_dart_pte_encode(const struct ntasi_dart_params *params, uint64_t paddr,
                          uint64_t extra_flags, uint64_t *pte)
{
    if (params == NULL || pte == NULL || params->offset_mask == 0)
        return NTASI_DART_ERR_ARGUMENT;
    if ((paddr & (NTASI_DART_PAGE_SIZE - 1)) != 0)
        return NTASI_DART_ERR_ALIGN;

    uint64_t page = paddr >> NTASI_DART_PTE_OFFSET_SHIFT;
    uint32_t shift = ntasi_dart_field_shift(params->offset_mask);
    uint64_t field = (page << shift) & params->offset_mask;

    /* Reject a physical address too large for this generation's offset field
     * instead of silently dropping high bits. */
    if ((field >> shift) != page)
        return NTASI_DART_ERR_RANGE;

    *pte = field | params->pte_flags | extra_flags;
    return NTASI_DART_OK;
}

int ntasi_dart_pte_decode(const struct ntasi_dart_params *params, uint64_t pte,
                          uint64_t *paddr)
{
    if (params == NULL || paddr == NULL || params->offset_mask == 0)
        return NTASI_DART_ERR_ARGUMENT;
    if (!ntasi_dart_pte_is_valid(pte))
        return NTASI_DART_ERR_INVALID;

    uint32_t shift = ntasi_dart_field_shift(params->offset_mask);
    *paddr = ((pte & params->offset_mask) >> shift) << NTASI_DART_PTE_OFFSET_SHIFT;
    return NTASI_DART_OK;
}

bool ntasi_dart_pte_is_valid(uint64_t pte)
{
    return (pte & NTASI_DART_PTE_VALID) != 0;
}
