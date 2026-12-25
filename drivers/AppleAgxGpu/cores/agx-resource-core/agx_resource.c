/* SPDX-License-Identifier: MIT */
#include "agx_resource.h"

#include <stdbool.h>

static int range_end(const struct ntasi_agx_resource_range *range,
                     uint64_t *end)
{
    if (range->length == 0)
        return NTASI_AGX_RESOURCE_ERR_SIZE;
    if (range->start > UINT64_MAX - range->length)
        return NTASI_AGX_RESOURCE_ERR_OVERFLOW;
    *end = range->start + range->length;
    return NTASI_AGX_RESOURCE_OK;
}

static bool overlaps(uint64_t a_start, uint64_t a_end,
                     uint64_t b_start, uint64_t b_end)
{
    return a_start < b_end && b_start < a_end;
}

int ntasi_agx_t6020_resources_validate(
    const struct ntasi_agx_resource_range *ranges, size_t count)
{
    uint64_t ends[NTASI_AGX_RESOURCE_COUNT];

    if (ranges == NULL)
        return NTASI_AGX_RESOURCE_ERR_ARGUMENT;
    if (count != NTASI_AGX_RESOURCE_COUNT)
        return NTASI_AGX_RESOURCE_ERR_COUNT;
    if (ranges[NTASI_AGX_RESOURCE_ASC].start !=
            NTASI_AGX_T6020_ASC_BASE ||
        ranges[NTASI_AGX_RESOURCE_ASC].length !=
            NTASI_AGX_T6020_ASC_SIZE ||
        ranges[NTASI_AGX_RESOURCE_SGX].start !=
            NTASI_AGX_T6020_SGX_BASE ||
        ranges[NTASI_AGX_RESOURCE_SGX].length !=
            NTASI_AGX_T6020_SGX_SIZE)
        return NTASI_AGX_RESOURCE_ERR_FIXED;

    for (size_t i = 0; i < NTASI_AGX_RESOURCE_COUNT; i++) {
        int rc = range_end(&ranges[i], &ends[i]);
        if (rc != NTASI_AGX_RESOURCE_OK)
            return rc;
    }
    for (size_t i = NTASI_AGX_RESOURCE_TTBS;
         i < NTASI_AGX_RESOURCE_COUNT; i++) {
        if ((ranges[i].start & (NTASI_AGX_RESOURCE_PAGE_SIZE - 1u)) != 0)
            return NTASI_AGX_RESOURCE_ERR_ALIGN;
        if (ranges[i].length < NTASI_AGX_RESOURCE_PAGE_SIZE ||
            (ranges[i].length & (NTASI_AGX_RESOURCE_PAGE_SIZE - 1u)) != 0)
            return NTASI_AGX_RESOURCE_ERR_SIZE;
    }
    if (ranges[NTASI_AGX_RESOURCE_HWDATA_A].length !=
            NTASI_AGX_T6020_HWDATA_A_RESERVATION_SIZE ||
        ranges[NTASI_AGX_RESOURCE_HWDATA_B].length !=
            NTASI_AGX_T6020_HWDATA_B_RESERVATION_SIZE ||
        (ranges[NTASI_AGX_RESOURCE_GLOBALS].length !=
             NTASI_AGX_T6020_GLOBALS_RESERVATION_SIZE &&
         ranges[NTASI_AGX_RESOURCE_GLOBALS].length !=
             NTASI_AGX_T6000_GLOBALS_RESERVATION_SIZE))
        return NTASI_AGX_RESOURCE_ERR_SIZE;

    for (size_t i = 0; i < NTASI_AGX_RESOURCE_COUNT; i++) {
        for (size_t j = i + 1; j < NTASI_AGX_RESOURCE_COUNT; j++) {
            if (overlaps(ranges[i].start, ends[i],
                         ranges[j].start, ends[j]))
                return NTASI_AGX_RESOURCE_ERR_OVERLAP;
        }
    }
    return NTASI_AGX_RESOURCE_OK;
}
