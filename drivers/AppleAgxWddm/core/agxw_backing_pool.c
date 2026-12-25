/* SPDX-License-Identifier: MIT */

#include "agxw_backing_pool.h"

static void agxw_backing_pool_copy(void *destination, const void *source,
                                   size_t size)
{
    uint8_t *out = (uint8_t *)destination;
    const uint8_t *in = (const uint8_t *)source;
    size_t index;

    for (index = 0u; index < size; index++)
        out[index] = in[index];
}

static int agxw_backing_pool_add(uint64_t base, uint64_t size,
                                 uint64_t *end)
{
    if (size == 0u || base > UINT64_MAX - size)
        return 0;
    *end = base + size;
    return 1;
}

static int agxw_backing_pool_optional_range_valid(
    uint64_t base, uint64_t size, uint64_t minimum, uint64_t maximum)
{
    uint64_t end;

    if (size == 0u)
        return base == 0u;
    return (base & (AGXW_BACKING_POOL_V1_PAGE_SIZE - 1u)) == 0u &&
           (size & (AGXW_BACKING_POOL_V1_PAGE_SIZE - 1u)) == 0u &&
           agxw_backing_pool_add(base, size, &end) &&
           base >= minimum && end <= maximum;
}

static int agxw_backing_pool_ranges_overlap(
    uint64_t first_base, uint64_t first_size,
    uint64_t second_base, uint64_t second_size)
{
    uint64_t first_end;
    uint64_t second_end;

    if (first_size == 0u || second_size == 0u ||
        !agxw_backing_pool_add(first_base, first_size, &first_end) ||
        !agxw_backing_pool_add(second_base, second_size, &second_end))
        return 0;
    return first_base < second_end && second_base < first_end;
}

uint32_t agxw_backing_pool_crc32(const void *data, size_t length)
{
    const uint8_t *bytes = (const uint8_t *)data;
    uint32_t crc = UINT32_MAX;
    size_t index;

    if (data == NULL && length != 0u)
        return 0u;
    for (index = 0u; index < length; index++) {
        uint32_t bit;

        crc ^= bytes[index];
        for (bit = 0u; bit < 8u; bit++)
            crc = (crc >> 1) ^
                  (UINT32_C(0xedb88320) & (0u - (crc & 1u)));
    }
    return ~crc;
}

int agxw_backing_pool_v1_validate_for_identity(
    const void *header_page,
    size_t header_page_size,
    uint64_t resource_base,
    uint64_t resource_size,
    uint32_t expected_chip_id,
    uint16_t expected_gpu_generation,
    uint8_t expected_gpu_variant,
    struct agxw_backing_pool_v1 *out_header)
{
    const uint8_t *bytes = (const uint8_t *)header_page;
    struct agxw_backing_pool_v1 header;
    struct agxw_backing_pool_v1 crc_header;
    uint64_t resource_end;
    uint32_t crc;
    size_t index;

    if (header_page == NULL || out_header == NULL)
        return AGXW_BACKING_POOL_ERR_ARGUMENT;
    if (header_page_size != (size_t)AGXW_BACKING_POOL_V1_HEADER_SIZE ||
        resource_size < AGXW_BACKING_POOL_V1_RESERVATION_SIZE ||
        resource_size > AGXW_BACKING_POOL_V1_HEADER_SIZE + AGXW_BACKING_POOL_V1_MAX_DATA_SIZE ||
        ((resource_size - AGXW_BACKING_POOL_V1_HEADER_SIZE) &
         (AGXW_BACKING_POOL_V1_PAGE_SIZE - 1u)) != 0u ||
        (resource_base & (AGXW_BACKING_POOL_V1_PAGE_SIZE - 1u)) != 0u ||
        !agxw_backing_pool_add(resource_base, resource_size, &resource_end))
        return AGXW_BACKING_POOL_ERR_RESOURCE;

    agxw_backing_pool_copy(&header, header_page, sizeof(header));
    for (index = sizeof(header); index < header_page_size; index++) {
        if (bytes[index] != 0u)
            return AGXW_BACKING_POOL_ERR_TRAILING;
    }
    if (header.signature != AGXW_BACKING_POOL_V1_SIGNATURE ||
        header.version != AGXW_BACKING_POOL_V1_VERSION ||
        header.structure_size != sizeof(header) ||
        header.reserved0 != 0u || header.reserved1 != 0u)
        return AGXW_BACKING_POOL_ERR_HEADER;
    if ((header.flags & AGXW_BACKING_POOL_V1_REQUIRED_FLAGS) !=
            AGXW_BACKING_POOL_V1_REQUIRED_FLAGS ||
        (header.flags & ~AGXW_BACKING_POOL_V1_KNOWN_FLAGS) != 0u ||
        ((header.gpu_initdata_size != 0u) !=
         ((header.flags & AGXW_BACKING_POOL_V1_FLAG_GPU_INITDATA_PRESENT) != 0u)) ||
        ((header.wireless_size != 0u) !=
         ((header.flags & AGXW_BACKING_POOL_V1_FLAG_WIRELESS_PRESENT) != 0u)))
        return AGXW_BACKING_POOL_ERR_FLAGS;
    if (header.chip_id != expected_chip_id ||
        header.gpu_generation != expected_gpu_generation ||
        header.gpu_variant != expected_gpu_variant)
        return AGXW_BACKING_POOL_ERR_IDENTITY;
    if (header.reservation_base != resource_base ||
        header.reservation_size != resource_size ||
        header.data_base != resource_base + AGXW_BACKING_POOL_V1_HEADER_SIZE ||
        header.data_size != resource_size - AGXW_BACKING_POOL_V1_HEADER_SIZE ||
        header.original_guest_top != resource_end ||
        header.guest_memory_base >= resource_base ||
        (header.guest_memory_base & (AGXW_BACKING_POOL_V1_PAGE_SIZE - 1u)) != 0u ||
        header.physical_memory_top < header.original_guest_top ||
        header.page_shift != AGXW_BACKING_POOL_V1_PAGE_SHIFT ||
        header.page_count !=
            (uint32_t)(header.data_size >> AGXW_BACKING_POOL_V1_PAGE_SHIFT))
        return AGXW_BACKING_POOL_ERR_GEOMETRY;
    if (!agxw_backing_pool_optional_range_valid(
            header.gpu_initdata_base, header.gpu_initdata_size,
            header.original_guest_top, header.physical_memory_top) ||
        !agxw_backing_pool_optional_range_valid(
            header.wireless_base, header.wireless_size,
            header.original_guest_top, header.physical_memory_top) ||
        agxw_backing_pool_ranges_overlap(
            header.gpu_initdata_base, header.gpu_initdata_size,
            header.wireless_base, header.wireless_size))
        return AGXW_BACKING_POOL_ERR_HANDOFF_RANGE;

    crc_header = header;
    crc = crc_header.header_crc32;
    crc_header.header_crc32 = 0u;
    if (crc == 0u ||
        agxw_backing_pool_crc32(&crc_header, sizeof(crc_header)) != crc)
        return AGXW_BACKING_POOL_ERR_CRC;

    *out_header = header;
    return AGXW_BACKING_POOL_OK;
}

int agxw_backing_pool_v1_validate_supported(
    const void *header_page,
    size_t header_page_size,
    uint64_t resource_base,
    uint64_t resource_size,
    struct agxw_backing_pool_v1 *out_header)
{
    int result = agxw_backing_pool_v1_validate_for_identity(
        header_page, header_page_size, resource_base, resource_size,
        UINT32_C(0x6020), 14u, (uint8_t)'S', out_header);

    if (result != AGXW_BACKING_POOL_ERR_IDENTITY)
        return result;
    return agxw_backing_pool_v1_validate_for_identity(
        header_page, header_page_size, resource_base, resource_size,
        UINT32_C(0x6000), 13u, (uint8_t)'S', out_header);
}

int agxw_backing_pool_v1_validate(
    const void *header_page,
    size_t header_page_size,
    uint64_t resource_base,
    uint64_t resource_size,
    struct agxw_backing_pool_v1 *out_header)
{
    return agxw_backing_pool_v1_validate_for_identity(
        header_page, header_page_size, resource_base, resource_size,
        UINT32_C(0x6020), 14u, (uint8_t)'S', out_header);
}

int agxw_backing_pool_zone_stats(
    const uint32_t *bitmap_words,
    uint32_t bitmap_page_count,
    uint32_t first_page,
    uint32_t page_count,
    struct agxw_backing_pool_zone_stats *out_stats)
{
    struct agxw_backing_pool_zone_stats stats = {0};
    uint32_t current_free_run = 0u;
    uint32_t index;

    if (bitmap_words == NULL || out_stats == NULL || page_count == 0u ||
        first_page > bitmap_page_count ||
        page_count > bitmap_page_count - first_page)
        return AGXW_BACKING_POOL_ERR_ARGUMENT;

    for (index = first_page; index < first_page + page_count; index++) {
        uint32_t mask = UINT32_C(1) << (index & 31u);

        if ((bitmap_words[index >> 5] & mask) != 0u) {
            stats.used_pages++;
            current_free_run = 0u;
        } else {
            stats.free_pages++;
            current_free_run++;
            if (current_free_run > stats.largest_free_run)
                stats.largest_free_run = current_free_run;
        }
    }
    *out_stats = stats;
    return AGXW_BACKING_POOL_OK;
}

int agxw_backing_pool_v1_partition_local(
    const struct agxw_backing_pool_v1 *validated_header,
    uint64_t requested_local_size,
    uint32_t minimum_kmd_noncached_pages,
    struct agxw_backing_pool_v1_partition *out_partition)
{
    struct agxw_backing_pool_v1_partition partition = {0};
    const uint64_t native_mask = AGXW_BACKING_POOL_V1_PAGE_SIZE - 1u;
    const uint64_t local_mask =
        AGXW_BACKING_POOL_LOCAL_SEGMENT_ALIGNMENT - 1u;
    const uint32_t cached_pages =
        (requested_local_size > AGXW_BACKING_POOL_LOCAL_SEGMENT_SIZE &&
         (validated_header == NULL ||
          validated_header->data_size <= requested_local_size ||
          (validated_header->data_size - requested_local_size) <
              UINT64_C(0x30000000)))
            ? (AGXW_BACKING_POOL_V1_PAGE_COUNT / 4u)
            : (AGXW_BACKING_POOL_V1_PAGE_COUNT / 2u);
    uint64_t data_end;
    uint64_t upper_base;
    uint64_t local_base;
    uint64_t local_end;
    uint64_t minimum_tail_size;
    uint64_t gap_size;

    if (validated_header == NULL || out_partition == NULL ||
        requested_local_size == 0u || minimum_kmd_noncached_pages == 0u ||
        (requested_local_size & local_mask) != 0u)
        return AGXW_BACKING_POOL_ERR_ARGUMENT;
    if (validated_header->signature != AGXW_BACKING_POOL_V1_SIGNATURE ||
        validated_header->version != AGXW_BACKING_POOL_V1_VERSION ||
        validated_header->structure_size != AGXW_BACKING_POOL_V1_STRUCT_SIZE ||
        validated_header->data_size < AGXW_BACKING_POOL_V1_DATA_SIZE ||
        validated_header->data_size > AGXW_BACKING_POOL_V1_MAX_DATA_SIZE ||
        validated_header->page_shift != AGXW_BACKING_POOL_V1_PAGE_SHIFT ||
        validated_header->page_count !=
            (uint32_t)(validated_header->data_size >> AGXW_BACKING_POOL_V1_PAGE_SHIFT) ||
        (validated_header->data_base & native_mask) != 0u ||
        !agxw_backing_pool_add(validated_header->data_base,
                               validated_header->data_size, &data_end))
        return AGXW_BACKING_POOL_ERR_GEOMETRY;

    upper_base = validated_header->data_base +
                 ((uint64_t)cached_pages << AGXW_BACKING_POOL_V1_PAGE_SHIFT);
    if (upper_base > UINT64_MAX - local_mask)
        return AGXW_BACKING_POOL_ERR_GEOMETRY;
    local_base = (upper_base + local_mask) & ~local_mask;
    gap_size = local_base - upper_base;
    if ((gap_size & native_mask) != 0u ||
        !agxw_backing_pool_add(local_base, requested_local_size, &local_end))
        return AGXW_BACKING_POOL_ERR_GEOMETRY;
    minimum_tail_size = (uint64_t)minimum_kmd_noncached_pages *
                        AGXW_BACKING_POOL_V1_PAGE_SIZE;
    if (local_end > data_end || minimum_tail_size > data_end - local_end)
        return AGXW_BACKING_POOL_ERR_RESOURCE;

    partition.kmd_cached_base = validated_header->data_base;
    partition.kmd_cached_size =
        (uint64_t)cached_pages * AGXW_BACKING_POOL_V1_PAGE_SIZE;
    partition.alignment_gap_base = upper_base;
    partition.alignment_gap_size = gap_size;
    partition.vidmm_local_base = local_base;
    partition.vidmm_local_size = requested_local_size;
    partition.kmd_noncached_base = local_end;
    partition.kmd_noncached_size = data_end - local_end;
    partition.kmd_cached_first_page = 0u;
    partition.kmd_cached_page_count = cached_pages;
    partition.alignment_gap_first_page = cached_pages;
    partition.alignment_gap_page_count =
        (uint32_t)(gap_size >> AGXW_BACKING_POOL_V1_PAGE_SHIFT);
    partition.vidmm_local_first_page =
        cached_pages + partition.alignment_gap_page_count;
    partition.vidmm_local_page_count =
        (uint32_t)(requested_local_size >> AGXW_BACKING_POOL_V1_PAGE_SHIFT);
    partition.kmd_noncached_first_page =
        partition.vidmm_local_first_page + partition.vidmm_local_page_count;
    partition.kmd_noncached_page_count =
        validated_header->page_count -
        partition.kmd_noncached_first_page;
    *out_partition = partition;
    return AGXW_BACKING_POOL_OK;
}

int agxw_backing_pool_local_physical(
    const struct agxw_backing_pool_v1_partition *partition,
    uint64_t segment_offset,
    uint64_t length,
    uint64_t alignment,
    uint64_t *physical_address)
{
    uint64_t physical;

    if (partition == NULL || physical_address == NULL || length == 0u ||
        alignment == 0u || (alignment & (alignment - 1u)) != 0u ||
        (segment_offset & (alignment - 1u)) != 0u ||
        (length & (alignment - 1u)) != 0u ||
        partition->vidmm_local_size == 0u ||
        segment_offset > partition->vidmm_local_size ||
        length > partition->vidmm_local_size - segment_offset ||
        partition->vidmm_local_base > UINT64_MAX - segment_offset)
        return AGXW_BACKING_POOL_ERR_ARGUMENT;
    physical = partition->vidmm_local_base + segment_offset;
    if ((physical & (alignment - 1u)) != 0u)
        return AGXW_BACKING_POOL_ERR_GEOMETRY;
    *physical_address = physical;
    return AGXW_BACKING_POOL_OK;
}

int agxw_backing_pool_local_transfer_physical(
    const struct agxw_backing_pool_v1_partition *partition,
    uint64_t segment_address,
    uint64_t allocation_offset,
    uint64_t length,
    uint64_t *physical_address)
{
    uint64_t segment_offset;
    uint64_t physical;

    if (partition == NULL || physical_address == NULL || length == 0u ||
        partition->vidmm_local_size == 0u ||
        segment_address < partition->vidmm_local_base)
        return AGXW_BACKING_POOL_ERR_ARGUMENT;
    segment_offset = segment_address - partition->vidmm_local_base;
    if (segment_offset > partition->vidmm_local_size ||
        allocation_offset > partition->vidmm_local_size - segment_offset)
        return AGXW_BACKING_POOL_ERR_ARGUMENT;
    segment_offset += allocation_offset;
    if (length > partition->vidmm_local_size - segment_offset ||
        partition->vidmm_local_base > UINT64_MAX - segment_offset)
        return AGXW_BACKING_POOL_ERR_ARGUMENT;
    physical = partition->vidmm_local_base + segment_offset;
    *physical_address = physical;
    return AGXW_BACKING_POOL_OK;
}
