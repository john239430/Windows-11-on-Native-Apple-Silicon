/* SPDX-License-Identifier: MIT */
#ifndef AGXW_BACKING_POOL_H
#define AGXW_BACKING_POOL_H

#include <stddef.h>
#include <stdint.h>

#if defined(__cplusplus)
extern "C" {
#endif

/* Authenticated GPU backing-pool handoff ("AGBP"), ABI v1.  These values
 * intentionally match m1n1/src/gpu_backing_pool_abi.h and Project Mu's
 * IndustryStandard/GpuBackingPool.h. */
#define AGXW_BACKING_POOL_V1_SIGNATURE UINT32_C(0x50424741)
#define AGXW_BACKING_POOL_V1_VERSION 1u
#define AGXW_BACKING_POOL_V1_STRUCT_SIZE 128u
#define AGXW_BACKING_POOL_V1_PAGE_SHIFT 14u
#define AGXW_BACKING_POOL_V1_PAGE_SIZE UINT64_C(0x4000)
#define AGXW_BACKING_POOL_V1_HEADER_SIZE AGXW_BACKING_POOL_V1_PAGE_SIZE
/* 1 GiB (0x40000000). Must match m1n1 gpu_backing_pool_abi.h and Mu
 * GpuBackingPool.h.  The comment read "2 GiB" while the value was and is 1 GiB;
 * that mattered, because this pool is the whole GPU-visible budget and sizing
 * decisions were being reasoned about against the comment. */
#define AGXW_BACKING_POOL_V1_DATA_SIZE UINT64_C(0x40000000)
#define AGXW_BACKING_POOL_V1_MAX_DATA_SIZE UINT64_C(0x100000000)
#define AGXW_BACKING_POOL_V1_RESERVATION_SIZE \
    (AGXW_BACKING_POOL_V1_HEADER_SIZE + AGXW_BACKING_POOL_V1_DATA_SIZE)
#define AGXW_BACKING_POOL_V1_PAGE_COUNT 65536u
#define AGXW_BACKING_POOL_V1_MAX_PAGE_COUNT 262144u

/* VidMm places allocations from a Use64KBPages segment on 64-KiB boundaries.
 * AGX addresses that storage as four consecutive native 16-KiB leaves. */
#define AGXW_BACKING_POOL_LOCAL_SEGMENT_ALIGNMENT UINT64_C(0x10000)
#define AGXW_BACKING_POOL_LOCAL_SEGMENT_SIZE UINT64_C(0x10000000)
#define AGXW_BACKING_POOL_T6000_LOCAL_SEGMENT_SIZE UINT64_C(0x20000000)

#define AGXW_BACKING_POOL_V1_FLAG_RESERVED (UINT32_C(1) << 0)
#define AGXW_BACKING_POOL_V1_FLAG_INSTALLED (UINT32_C(1) << 1)
#define AGXW_BACKING_POOL_V1_FLAG_HEADER_SEALED (UINT32_C(1) << 2)
#define AGXW_BACKING_POOL_V1_FLAG_ZERO_ON_LEASE (UINT32_C(1) << 3)
#define AGXW_BACKING_POOL_V1_FLAG_TAIL_SHRUNK (UINT32_C(1) << 4)
#define AGXW_BACKING_POOL_V1_FLAG_GPU_INITDATA_PRESENT (UINT32_C(1) << 5)
#define AGXW_BACKING_POOL_V1_FLAG_WIRELESS_PRESENT (UINT32_C(1) << 6)
#define AGXW_BACKING_POOL_V1_KNOWN_FLAGS ((UINT32_C(1) << 7) - 1u)
#define AGXW_BACKING_POOL_V1_REQUIRED_FLAGS \
    (AGXW_BACKING_POOL_V1_FLAG_RESERVED | \
     AGXW_BACKING_POOL_V1_FLAG_INSTALLED | \
     AGXW_BACKING_POOL_V1_FLAG_HEADER_SEALED | \
     AGXW_BACKING_POOL_V1_FLAG_ZERO_ON_LEASE | \
     AGXW_BACKING_POOL_V1_FLAG_TAIL_SHRUNK)

#pragma pack(push, 1)
struct agxw_backing_pool_v1 {
    uint32_t signature;
    uint16_t version;
    uint16_t structure_size;
    uint32_t flags;
    uint32_t header_crc32;
    uint64_t reservation_base;
    uint64_t reservation_size;
    uint64_t data_base;
    uint64_t data_size;
    uint64_t guest_memory_base;
    uint64_t original_guest_top;
    uint64_t physical_memory_top;
    uint32_t page_shift;
    uint32_t page_count;
    uint32_t chip_id;
    uint16_t gpu_generation;
    uint8_t gpu_variant;
    uint8_t reserved0;
    uint64_t gpu_initdata_base;
    uint64_t gpu_initdata_size;
    uint64_t wireless_base;
    uint64_t wireless_size;
    uint64_t reserved1;
};
#pragma pack(pop)

_Static_assert(sizeof(struct agxw_backing_pool_v1) ==
                   AGXW_BACKING_POOL_V1_STRUCT_SIZE,
               "AGBP v1 ABI size");
_Static_assert(AGXW_BACKING_POOL_V1_DATA_SIZE ==
                   ((uint64_t)AGXW_BACKING_POOL_V1_PAGE_COUNT <<
                    AGXW_BACKING_POOL_V1_PAGE_SHIFT),
               "AGBP v1 native-page geometry");

enum agxw_backing_pool_status {
    AGXW_BACKING_POOL_OK = 0,
    AGXW_BACKING_POOL_ERR_ARGUMENT = -1,
    AGXW_BACKING_POOL_ERR_RESOURCE = -2,
    AGXW_BACKING_POOL_ERR_HEADER = -3,
    AGXW_BACKING_POOL_ERR_FLAGS = -4,
    AGXW_BACKING_POOL_ERR_IDENTITY = -5,
    AGXW_BACKING_POOL_ERR_GEOMETRY = -6,
    AGXW_BACKING_POOL_ERR_HANDOFF_RANGE = -7,
    AGXW_BACKING_POOL_ERR_CRC = -8,
    AGXW_BACKING_POOL_ERR_TRAILING = -9,
};

struct agxw_backing_pool_zone_stats {
    uint32_t used_pages;
    uint32_t free_pages;
    uint32_t largest_free_run;
};

/* One authenticated AGBP extent is split into disjoint physical owners before
 * the KMD creates any CPU alias. The local range belongs only to VidMm. */
struct agxw_backing_pool_v1_partition {
    uint64_t kmd_cached_base;
    uint64_t kmd_cached_size;
    uint64_t alignment_gap_base;
    uint64_t alignment_gap_size;
    uint64_t vidmm_local_base;
    uint64_t vidmm_local_size;
    uint64_t kmd_noncached_base;
    uint64_t kmd_noncached_size;
    uint32_t kmd_cached_first_page;
    uint32_t kmd_cached_page_count;
    uint32_t alignment_gap_first_page;
    uint32_t alignment_gap_page_count;
    uint32_t vidmm_local_first_page;
    uint32_t vidmm_local_page_count;
    uint32_t kmd_noncached_first_page;
    uint32_t kmd_noncached_page_count;
};

uint32_t agxw_backing_pool_crc32(const void *data, size_t length);

/* Validate the complete 16-KiB header page, not merely its first 128 bytes.
 * The output is written only on success. `expected_*` is the live adapter
 * identity, so a J414s handoff cannot be replayed on a T6000 (or the reverse). */
int agxw_backing_pool_v1_validate_for_identity(
    const void *header_page,
    size_t header_page_size,
    uint64_t resource_base,
    uint64_t resource_size,
    uint32_t expected_chip_id,
    uint16_t expected_gpu_generation,
    uint8_t expected_gpu_variant,
    struct agxw_backing_pool_v1 *out_header);

/* Accept either boot identity this driver supports: J414s/T6020
 * (0x6020, G14, 'S') or J316s/T6000 (0x6000, G13, 'S'). The KMD calls this
 * before PMGR power-up, when the live identity registers are still unread;
 * StartDevice rechecks the header against the measured identity afterwards. */
int agxw_backing_pool_v1_validate_supported(
    const void *header_page,
    size_t header_page_size,
    uint64_t resource_base,
    uint64_t resource_size,
    struct agxw_backing_pool_v1 *out_header);

/* Compatibility entry point: the J414s/T6020 identity 0x6020, G14, 'S'. */
int agxw_backing_pool_v1_validate(
    const void *header_page,
    size_t header_page_size,
    uint64_t resource_base,
    uint64_t resource_size,
    struct agxw_backing_pool_v1 *out_header);

/* Summarize one page range in the allocation bitmap. Bits set in bitmap_words
 * are leased pages. The output is written only on success. */
int agxw_backing_pool_zone_stats(
    const uint32_t *bitmap_words,
    uint32_t bitmap_page_count,
    uint32_t first_page,
    uint32_t page_count,
    struct agxw_backing_pool_zone_stats *out_stats);

/* Derive the local VidMm ownership range from a validated AGBP v1 header.
 * Output is unchanged on failure. */
int agxw_backing_pool_v1_partition_local(
    const struct agxw_backing_pool_v1 *validated_header,
    uint64_t requested_local_size,
    uint32_t minimum_kmd_noncached_pages,
    struct agxw_backing_pool_v1_partition *out_partition);

/* Translate a segment-relative VidMm range to its exact AGBP physical range.
 * Output is unchanged on failure. */
int agxw_backing_pool_local_physical(
    const struct agxw_backing_pool_v1_partition *partition,
    uint64_t segment_offset,
    uint64_t length,
    uint64_t alignment,
    uint64_t *physical_address);

/* BuildPagingBuffer supplies SegmentAddress as segment BaseAddress plus
 * placement offset. Add the allocation byte offset only after validating it. */
int agxw_backing_pool_local_transfer_physical(
    const struct agxw_backing_pool_v1_partition *partition,
    uint64_t segment_address,
    uint64_t allocation_offset,
    uint64_t length,
    uint64_t *physical_address);

#if defined(__cplusplus)
}
#endif

#endif /* AGXW_BACKING_POOL_H */
