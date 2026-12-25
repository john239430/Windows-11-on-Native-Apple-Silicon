/* SPDX-License-Identifier: MIT */
#ifndef AGXW_G18_UMA_H
#define AGXW_G18_UMA_H
/*
 * T8152 / G18G (26A428 / 26B123) HAL400 UMA descriptor packing, sparse per-USC
 * directory geometry, SMA enable masks, compute SMA planner, and render
 * graphics-scratch planner.
 *
 * WDK-free C11 port of public Linux drivers/gpu/drm/asahi/g18/
 * {fw/uma.rs, uapi/compute_inputs.rs, uapi/compute_plan.rs,
 *  uapi/graphics_scratch.rs} (GPL-2.0-only OR MIT, MIT option used).
 */
#include <stddef.h>
#include <stdint.h>

#if defined(__cplusplus)
extern "C" {
#endif

#define AGXW_G18_UMA_STATE_BYTES 0x7cu
#define AGXW_G18_UMA_DESCRIPTOR_BYTES 0x80u
#define AGXW_G18_POOL_STATE_BYTES 0xa0u
#define AGXW_G18_UMA_TABLE_BYTES 0x8000u
#define AGXW_G18_UMA_SLOTS 256u

#define AGXW_G18_COMPUTE_BLOCK_BYTES UINT64_C(0x200000)
#define AGXW_G18_RENDER_BLOCK_BYTES UINT64_C(0x100000)
#define AGXW_G18_POOL_MAX_BYTES UINT64_C(0x80000000)
#define AGXW_G18_DIRECTORY_STRIDE UINT64_C(0x158000)
#define AGXW_G18_DIRECTORY_PAGE UINT64_C(0x4000)
#define AGXW_G18_TGMEM_POLICY 12u
#define AGXW_G18_RENDER_RESOURCES_VERSION 1u
#define AGXW_G18_RENDER_RESOURCE_WORDS 20u
#define AGXW_G18_COMPUTE_RESOURCE_WORDS 16u

struct agxw_g18_uma_pool_state {
    uint64_t statistics_id;
    uint32_t grow_engine;
    uint32_t priority;
    uint64_t directory_gpu;
    uint64_t directory_stride;
    uint32_t chunk_counters[2];
    uint64_t block_list_gpu;
    uint32_t populated_blocks;
    uint32_t block_units_64k;
    uint32_t sma_mode;
    uint64_t preempt_counter_gpu; /* mandatory non-null 8-byte FW alloc */
    uint64_t preempt_counter;
    uint8_t compute;
    uint32_t policy_value;
};

struct agxw_g18_uma_geometry {
    uint64_t pool_bytes;
    uint64_t block_bytes;
    uint32_t block_count;
    uint64_t directory_bytes;
    uint64_t initial_committed_bytes;
    uint64_t total_1k_chunks;
    uint64_t directory_bytes_per_usc;
    uint32_t chunks_per_usc;
};

struct agxw_g18_uma_sparse_directory {
    uint64_t reservation_bytes;
    uint64_t page_bytes;
    uint32_t initial_page_count;
    uint64_t gpu_base_offset;
    uint64_t directory_bytes_per_usc;
};

struct agxw_g18_compute_directory {
    uint32_t tail_pages_per_usc;
};

struct agxw_g18_compute_allocation {
    uint64_t bytes;
    uint32_t block_count;
    uint32_t register_pair[2];
    uint32_t chunk_counters[2];
    uint32_t chunks_per_usc;
};

struct agxw_g18_compute_plan {
    struct agxw_g18_compute_allocation ideal;
    struct agxw_g18_compute_allocation minimum;
    uint32_t sma_units;
};

struct agxw_g18_compute_demand {
    uint32_t scratch_bytes;
    uint32_t constant_scratch_bytes;
    uint32_t registers_32;
    uint32_t ipr_bytes;
    uint32_t constant_ipr_bytes;
    uint32_t threadgroup_bytes;
    uint32_t imageblock_bytes;
    uint32_t threads;
};

struct agxw_g18_compute_inputs {
    uint32_t words[58];
};

struct agxw_g18_render_stage_plan {
    uint32_t register_pair[2];
    uint32_t chunk_counter;
    uint32_t chunks_per_usc;
    uint64_t bytes;
};

struct agxw_g18_render_scratch_plan {
    struct agxw_g18_render_stage_plan ideal[2];   /* [0]=TA, [1]=3D */
    struct agxw_g18_render_stage_plan minimum[2]; /* [0]=TA, [1]=3D */
};

struct agxw_g18_render_scratch_selection {
    uint32_t is_minimum; /* 0 = Ideal, 1 = Minimum */
    struct agxw_g18_render_stage_plan stages[2];
};

/* Encode 0xa0-byte firmware FList UMA pool state. Returns 0 or -1 if
 * preempt_counter_gpu is null or misaligned. */
int agxw_g18_encode_pool_state(const struct agxw_g18_uma_pool_state *state,
                               uint8_t out[AGXW_G18_POOL_STATE_BYTES]);

int agxw_g18_uma_geometry(uint64_t max_bytes, uint64_t block_bytes, uint32_t uscs,
                          int chunks64k, int page_aligned, uint32_t page_shift,
                          struct agxw_g18_uma_geometry *out);

int agxw_g18_uma_sparse_directory(const struct agxw_g18_uma_geometry *geometry,
                                  uint32_t uscs, uint32_t page_shift,
                                  struct agxw_g18_uma_sparse_directory *out);

int agxw_g18_uma_sparse_page_offset(const struct agxw_g18_uma_sparse_directory *dir,
                                    uint32_t index, uint64_t *offset_out);

/* halInitSMAEnableMask: split 128-bit core-enable mask into 16-bit lanes by group_width. */
int agxw_g18_pack_sma_masks(const uint64_t primary[2], const uint64_t fallback[2],
                            uint32_t group_width, uint64_t out[4]);

/* halLoadUMADesc: pack 16 u64s (0x80 bytes) from the 0x7c prefix of pool state + SMA words. */
void agxw_g18_pack_uma_descriptor(const uint8_t state[AGXW_G18_UMA_STATE_BYTES],
                                  const uint64_t device_config[4],
                                  uint64_t out[AGXW_G18_UMA_DESCRIPTOR_BYTES / 8]);

int agxw_g18_uma_block_entry(uint64_t gpu_address, uint32_t previous, uint32_t *out);

int agxw_g18_compute_directory_for_blocks(uint32_t blocks,
                                          struct agxw_g18_compute_directory *out);
uint32_t agxw_g18_compute_directory_committed_pages(const struct agxw_g18_compute_directory *dir);
int agxw_g18_compute_directory_page_offset(const struct agxw_g18_compute_directory *dir,
                                           uint32_t index, uint64_t *offset_out);

void agxw_g18_compute_inputs_init(struct agxw_g18_compute_inputs *in);
int agxw_g18_compute_inputs_merge(struct agxw_g18_compute_inputs *in,
                                  const struct agxw_g18_compute_demand *d,
                                  uint32_t tgmem_policy);
int agxw_g18_compute_inputs_finish(struct agxw_g18_compute_inputs *in);
void agxw_g18_compute_inputs_descriptor(const struct agxw_g18_compute_inputs *in,
                                        uint32_t out[23]);

int agxw_g18_compute_plan_from_descriptor(const uint32_t words[23],
                                          struct agxw_g18_compute_plan *out);
int agxw_g18_compute_plan_from_uapi(const uint32_t uapi_words[AGXW_G18_COMPUTE_RESOURCE_WORDS],
                                    struct agxw_g18_compute_plan *out);
int agxw_g18_compute_plan_covers(const struct agxw_g18_compute_plan *pool,
                                 const struct agxw_g18_compute_plan *req);
int agxw_g18_compute_plan_union(const struct agxw_g18_compute_plan *a,
                                const struct agxw_g18_compute_plan *b,
                                struct agxw_g18_compute_plan *out);
int agxw_g18_compute_plan_pool_state(const struct agxw_g18_compute_plan *plan,
                                     uint64_t statistics_id, uint64_t directory_base,
                                     uint64_t block_list_gpu, uint64_t counter_gpu,
                                     uint64_t counter,
                                     uint8_t out[AGXW_G18_POOL_STATE_BYTES]);

int agxw_g18_render_scratch_plan_from_uapi(
    const uint32_t uapi_words[AGXW_G18_RENDER_RESOURCE_WORDS], uint32_t tile_bytes,
    uint64_t block_bytes, struct agxw_g18_render_scratch_plan *out);
int agxw_g18_render_scratch_select(const struct agxw_g18_render_scratch_plan *plan,
                                   uint64_t owned_bytes, uint32_t owned_chunks_per_usc,
                                   struct agxw_g18_render_scratch_selection *out);
uint64_t agxw_g18_render_stage_resource_word(const struct agxw_g18_render_stage_plan *stage);

#if defined(__cplusplus)
}
#endif
#endif /* AGXW_G18_UMA_H */
