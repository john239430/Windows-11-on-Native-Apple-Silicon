/* SPDX-License-Identifier: MIT */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "agxw_backing_pool.h"

static int g_checks;

static void check(int condition, const char *what)
{
    g_checks++;
    if (!condition) {
        printf("agxw-backing-pool: FAIL: %s\n", what);
        exit(1);
    }
}

static void seal(struct agxw_backing_pool_v1 *header)
{
    header->header_crc32 = 0u;
    header->header_crc32 = agxw_backing_pool_crc32(header, sizeof(*header));
}

static void make_valid_identity(uint8_t page[0x4000], uint32_t chip_id,
                                uint16_t gpu_generation,
                                uint8_t gpu_variant)
{
    struct agxw_backing_pool_v1 *header =
        (struct agxw_backing_pool_v1 *)page;

    memset(page, 0, 0x4000);
    header->signature = AGXW_BACKING_POOL_V1_SIGNATURE;
    header->version = AGXW_BACKING_POOL_V1_VERSION;
    header->structure_size = AGXW_BACKING_POOL_V1_STRUCT_SIZE;
    header->flags = AGXW_BACKING_POOL_V1_REQUIRED_FLAGS |
                    AGXW_BACKING_POOL_V1_FLAG_GPU_INITDATA_PRESENT |
                    AGXW_BACKING_POOL_V1_FLAG_WIRELESS_PRESENT;
    header->reservation_base = UINT64_C(0x1039f794000);
    header->reservation_size = AGXW_BACKING_POOL_V1_RESERVATION_SIZE;
    header->data_base = header->reservation_base +
                        AGXW_BACKING_POOL_V1_HEADER_SIZE;
    header->data_size = AGXW_BACKING_POOL_V1_DATA_SIZE;
    header->guest_memory_base = UINT64_C(0x10000000000);
    header->original_guest_top = header->reservation_base +
                                 header->reservation_size;
    header->physical_memory_top = UINT64_C(0x10400000000);
    header->page_shift = AGXW_BACKING_POOL_V1_PAGE_SHIFT;
    header->page_count = AGXW_BACKING_POOL_V1_PAGE_COUNT;
    header->chip_id = chip_id;
    header->gpu_generation = gpu_generation;
    header->gpu_variant = gpu_variant;
    header->gpu_initdata_base = UINT64_C(0x103df800000);
    header->gpu_initdata_size = UINT64_C(0x800000);
    header->wireless_base = UINT64_C(0x103e0000000);
    header->wireless_size = UINT64_C(0x40000);
    seal(header);
}

static void make_valid(uint8_t page[0x4000])
{
    make_valid_identity(page, UINT32_C(0x6020), 14u, (uint8_t)'S');
}

int main(void)
{
    uint8_t page[0x4000];
    uint32_t bitmap[4] = {0};
    struct agxw_backing_pool_v1 output;
    struct agxw_backing_pool_v1 *header;
    struct agxw_backing_pool_v1_partition partition;
    struct agxw_backing_pool_v1_partition valid_partition;
    struct agxw_backing_pool_v1_partition unchanged_partition;
    struct agxw_backing_pool_zone_stats stats;
    uint64_t physical = 0u;
    uint32_t alignment_index;
    int result;

    make_valid(page);
    header = (struct agxw_backing_pool_v1 *)page;
    result = agxw_backing_pool_v1_validate(
        page, sizeof(page), header->reservation_base,
        header->reservation_size, &output);
    check(result == AGXW_BACKING_POOL_OK,
          "exact sealed v1 handoff accepted");
    check(output.data_base == header->data_base &&
              output.page_count == 65536u,
          "validated output preserves native geometry");
    check(agxw_backing_pool_v1_validate_supported(
              page, sizeof(page), header->reservation_base,
              header->reservation_size, &output) == AGXW_BACKING_POOL_OK,
          "supported-identity entry point accepts J414s");

    make_valid_identity(page, UINT32_C(0x6000), 13u, (uint8_t)'S');
    header = (struct agxw_backing_pool_v1 *)page;
    check(agxw_backing_pool_v1_validate_for_identity(
              page, sizeof(page), header->reservation_base,
              header->reservation_size, UINT32_C(0x6000), 13u,
              (uint8_t)'S', &output) == AGXW_BACKING_POOL_OK,
          "T6000/G13 sealed v1 handoff accepted for its own identity");
    check(agxw_backing_pool_v1_validate_supported(
              page, sizeof(page), header->reservation_base,
              header->reservation_size, &output) == AGXW_BACKING_POOL_OK,
          "supported-identity entry point accepts T6000");

    /* Exact Aura/Mu J316s producer geometry (aura ea1b169, mu c423e52). */
    make_valid_identity(page, UINT32_C(0x6000), 13u, (uint8_t)'S');
    header = (struct agxw_backing_pool_v1 *)page;
    header->flags = UINT32_C(0x3f);
    header->reservation_base = UINT64_C(0x1038fffc000);
    header->data_base = header->reservation_base +
                        AGXW_BACKING_POOL_V1_HEADER_SIZE;
    header->original_guest_top = header->reservation_base +
                                 header->reservation_size;
    header->physical_memory_top = UINT64_C(0x10400000000);
    header->gpu_initdata_base = UINT64_C(0x103ffbe0000);
    header->gpu_initdata_size = UINT64_C(0x20000);
    header->wireless_base = 0u;
    header->wireless_size = 0u;
    seal(header);
    check(agxw_backing_pool_v1_validate_supported(
              page, sizeof(page), header->reservation_base,
              header->reservation_size, &output) == AGXW_BACKING_POOL_OK &&
              output.chip_id == UINT32_C(0x6000) &&
              output.gpu_generation == 13u &&
              output.gpu_variant == (uint8_t)'S' &&
              output.gpu_initdata_base == UINT64_C(0x103ffbe0000) &&
              output.gpu_initdata_size == UINT64_C(0x20000),
          "exact J316s Aura/Mu AGBP header accepted");
    header->chip_id = UINT32_C(0x6001);
    seal(header);
    check(agxw_backing_pool_v1_validate_supported(
              page, sizeof(page), header->reservation_base,
              header->reservation_size, &output) ==
              AGXW_BACKING_POOL_ERR_IDENTITY,
          "supported-identity entry point rejects an unlisted SoC");
    make_valid_identity(page, UINT32_C(0x6000), 13u, (uint8_t)'S');
    header = (struct agxw_backing_pool_v1 *)page;
    check(agxw_backing_pool_v1_validate_for_identity(
              page, sizeof(page), header->reservation_base,
              header->reservation_size, UINT32_C(0x6020), 14u,
              (uint8_t)'S', &output) ==
              AGXW_BACKING_POOL_ERR_IDENTITY,
          "T6000 handoff rejected for the J414s identity");
    check(agxw_backing_pool_v1_validate(
              page, sizeof(page), header->reservation_base,
              header->reservation_size, &output) ==
              AGXW_BACKING_POOL_ERR_IDENTITY,
          "compatibility entry point keeps the J414s identity");
    make_valid(page);
    header = (struct agxw_backing_pool_v1 *)page;
    check(agxw_backing_pool_v1_validate_for_identity(
              page, sizeof(page), header->reservation_base,
              header->reservation_size, UINT32_C(0x6000), 13u,
              (uint8_t)'S', &output) ==
              AGXW_BACKING_POOL_ERR_IDENTITY,
          "J414s handoff rejected for the T6000 identity");

    page[sizeof(*header)] = 1u;
    check(agxw_backing_pool_v1_validate(
              page, sizeof(page), header->reservation_base,
              header->reservation_size, &output) ==
              AGXW_BACKING_POOL_ERR_TRAILING,
          "non-zero trailing header page fails closed");
    make_valid(page);
    header->header_crc32 ^= 1u;
    check(agxw_backing_pool_v1_validate(
              page, sizeof(page), header->reservation_base,
              header->reservation_size, &output) ==
              AGXW_BACKING_POOL_ERR_CRC,
          "CRC corruption rejected");
    make_valid(page);
    header->chip_id++;
    seal(header);
    check(agxw_backing_pool_v1_validate(
              page, sizeof(page), header->reservation_base,
              header->reservation_size, &output) ==
              AGXW_BACKING_POOL_ERR_IDENTITY,
          "wrong SoC identity rejected");
    make_valid(page);
    check(agxw_backing_pool_v1_validate(
              page, sizeof(page), header->reservation_base,
              header->reservation_size - 0x4000u, &output) ==
              AGXW_BACKING_POOL_ERR_RESOURCE,
          "wrong resource size rejected");
    make_valid(page);
    header->flags &= ~AGXW_BACKING_POOL_V1_FLAG_ZERO_ON_LEASE;
    seal(header);
    check(agxw_backing_pool_v1_validate(
              page, sizeof(page), header->reservation_base,
              header->reservation_size, &output) ==
              AGXW_BACKING_POOL_ERR_FLAGS,
          "missing zero-on-lease contract rejected");
    make_valid(page);
    header->wireless_base = header->gpu_initdata_base;
    seal(header);
    check(agxw_backing_pool_v1_validate(
              page, sizeof(page), header->reservation_base,
              header->reservation_size, &output) ==
              AGXW_BACKING_POOL_ERR_HANDOFF_RANGE,
          "overlapping fixed handoffs rejected");
    check(agxw_backing_pool_v1_validate(
              NULL, sizeof(page), 0u, 0u, &output) ==
              AGXW_BACKING_POOL_ERR_ARGUMENT,
          "NULL header rejected");

    bitmap[0] = UINT32_C(0x0000ff0f);
    bitmap[1] = UINT32_C(0x80000001);
    check(agxw_backing_pool_zone_stats(
              bitmap, 128u, 0u, 64u, &stats) == AGXW_BACKING_POOL_OK &&
              stats.used_pages == 14u && stats.free_pages == 50u &&
              stats.largest_free_run == 30u,
          "fragmented zone reports exact used/free/largest-run counts");
    check(agxw_backing_pool_zone_stats(
              bitmap, 128u, 64u, 64u, &stats) == AGXW_BACKING_POOL_OK &&
              stats.used_pages == 0u && stats.free_pages == 64u &&
              stats.largest_free_run == 64u,
          "disjoint empty zone reports its complete free run");
    check(agxw_backing_pool_zone_stats(
              bitmap, 128u, 96u, 33u, &stats) ==
              AGXW_BACKING_POOL_ERR_ARGUMENT,
          "zone past bitmap end rejected");
    check(agxw_backing_pool_zone_stats(
              NULL, 128u, 0u, 64u, &stats) ==
              AGXW_BACKING_POOL_ERR_ARGUMENT,
          "NULL bitmap rejected");

    make_valid(page);
    header = (struct agxw_backing_pool_v1 *)page;
    for (alignment_index = 0u; alignment_index < 4u; alignment_index++) {
        uint32_t expected_gap_pages = (4u - alignment_index) & 3u;

        header->data_base = UINT64_C(0x10000000000) +
                            ((uint64_t)alignment_index <<
                             AGXW_BACKING_POOL_V1_PAGE_SHIFT);
        check(agxw_backing_pool_v1_partition_local(
                  header, AGXW_BACKING_POOL_LOCAL_SEGMENT_SIZE,
                  5808u, &partition) == AGXW_BACKING_POOL_OK,
              "native-aligned AGBP creates the private local segment");
        check((partition.vidmm_local_base & UINT64_C(0xffff)) == 0u &&
                  partition.vidmm_local_size == UINT64_C(0x10000000) &&
                  partition.alignment_gap_page_count == expected_gap_pages,
              "VidMm range starts on a 64 KiB placement boundary");
        check(partition.kmd_cached_page_count == 32768u &&
                  partition.vidmm_local_page_count == 16384u &&
                  partition.kmd_noncached_page_count ==
                      16384u - expected_gap_pages &&
                  partition.kmd_noncached_page_count >= 5808u,
              "partition retains cached backing and four DCP donors");
        check(partition.kmd_cached_base + partition.kmd_cached_size ==
                      partition.alignment_gap_base &&
                  partition.alignment_gap_base +
                          partition.alignment_gap_size ==
                      partition.vidmm_local_base &&
                  partition.vidmm_local_base +
                          partition.vidmm_local_size ==
                      partition.kmd_noncached_base &&
                  partition.kmd_cached_page_count +
                          partition.alignment_gap_page_count +
                          partition.vidmm_local_page_count +
                          partition.kmd_noncached_page_count ==
                      AGXW_BACKING_POOL_V1_PAGE_COUNT,
              "physical owners cover AGBP once without overlap");
        physical = 0u;
        check(agxw_backing_pool_local_physical(
                  &partition, UINT64_C(0x10000), UINT64_C(0x10000),
                  UINT64_C(0x10000), &physical) == AGXW_BACKING_POOL_OK &&
                  physical == partition.vidmm_local_base +
                                  UINT64_C(0x10000),
              "local segment offset resolves to the exact physical run");
        physical = 0u;
        check(agxw_backing_pool_local_transfer_physical(
                  &partition,
                  partition.vidmm_local_base + UINT64_C(0x20000),
                  UINT64_C(0x3000), UINT64_C(0x5000), &physical) ==
                      AGXW_BACKING_POOL_OK &&
                  physical == partition.vidmm_local_base +
                                  UINT64_C(0x23000),
              "absolute paging address resolves with allocation offset");
        valid_partition = partition;
    }

    memset(&partition, 0xa5, sizeof(partition));
    unchanged_partition = partition;
    check(agxw_backing_pool_v1_partition_local(
              header, AGXW_BACKING_POOL_LOCAL_SEGMENT_SIZE + UINT64_C(0x4000),
              5808u, &partition) == AGXW_BACKING_POOL_ERR_ARGUMENT &&
              memcmp(&partition, &unchanged_partition, sizeof(partition)) == 0,
          "misaligned local size publishes no partial partition");
    check(agxw_backing_pool_v1_partition_local(
              header, UINT64_C(0x2c000000), 5808u, &partition) ==
                  AGXW_BACKING_POOL_ERR_RESOURCE &&
              memcmp(&partition, &unchanged_partition, sizeof(partition)) == 0,
          "local range cannot consume the DCP reserve");
    physical = UINT64_MAX;
    check(agxw_backing_pool_local_physical(
              &unchanged_partition, 0u, UINT64_C(0x10000),
              UINT64_C(0x10000), &physical) != AGXW_BACKING_POOL_OK &&
              physical == UINT64_MAX,
          "invalid partition publishes no physical address");
    check(agxw_backing_pool_local_physical(
              &valid_partition, AGXW_BACKING_POOL_LOCAL_SEGMENT_SIZE,
              UINT64_C(0x10000), UINT64_C(0x10000), &physical) !=
                  AGXW_BACKING_POOL_OK,
          "local translation rejects a range past segment end");
    physical = UINT64_MAX;
    check(agxw_backing_pool_local_transfer_physical(
              &valid_partition,
              valid_partition.vidmm_local_base - UINT64_C(0x1000),
              0u, UINT64_C(0x1000), &physical) != AGXW_BACKING_POOL_OK &&
              physical == UINT64_MAX,
          "paging address below local base publishes no physical address");
    check(agxw_backing_pool_local_transfer_physical(
              &valid_partition,
              valid_partition.vidmm_local_base +
                  AGXW_BACKING_POOL_LOCAL_SEGMENT_SIZE - UINT64_C(0x1000),
              UINT64_C(0x1000), UINT64_C(0x1000), &physical) !=
                  AGXW_BACKING_POOL_OK &&
              physical == UINT64_MAX,
          "paging offset cannot cross the local segment end");

    /* Option A: J813 1 GiB local-only pool (no AGBP KMD cached/noncached zones). */
    memset(&partition, 0, sizeof(partition));
    partition.vidmm_local_base = UINT64_C(0x10394000000);
    partition.vidmm_local_size = UINT64_C(0x40000000);
    partition.vidmm_local_page_count =
        (uint32_t)(partition.vidmm_local_size >> AGXW_BACKING_POOL_V1_PAGE_SHIFT);
    physical = 0u;
    check(agxw_backing_pool_local_physical(
              &partition, 0u, UINT64_C(0x10000), UINT64_C(0x10000),
              &physical) == AGXW_BACKING_POOL_OK &&
              physical == UINT64_C(0x10394000000),
          "J813 1 GiB pool resolves offset 0 cleanly");
    physical = 0u;
    check(agxw_backing_pool_local_physical(
              &partition, UINT64_C(0x3fff0000), UINT64_C(0x10000),
              UINT64_C(0x10000), &physical) == AGXW_BACKING_POOL_OK &&
              physical == UINT64_C(0x103d3ff0000),
          "J813 1 GiB pool resolves last 64 KiB cleanly");
    physical = UINT64_MAX;
    check(agxw_backing_pool_local_physical(
              &partition, UINT64_C(0x3fff0000), UINT64_C(0x20000),
              UINT64_C(0x10000), &physical) != AGXW_BACKING_POOL_OK &&
              physical == UINT64_MAX,
          "J813 1 GiB pool rejects range crossing 1 GiB end");
    physical = 0u;
    check(agxw_backing_pool_local_transfer_physical(
              &partition, UINT64_C(0x103a4000000), UINT64_C(0x4000),
              UINT64_C(0x10000), &physical) == AGXW_BACKING_POOL_OK &&
              physical == UINT64_C(0x103a4004000),
          "J813 1 GiB pool transfer address resolves past 256 MiB");

    printf("agxw-backing-pool: PASS (%d checks)\n", g_checks);
    return 0;
}
