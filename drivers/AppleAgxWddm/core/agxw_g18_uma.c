/* SPDX-License-Identifier: MIT */
#include "agxw_g18_uma.h"
#include <string.h>

#define G18_USCS UINT64_C(12)
#define G18_CHUNKS_PER_USC ((AGXW_G18_POOL_MAX_BYTES / UINT64_C(0x10000) / G18_USCS) * UINT64_C(64))
#define G18_MAX_TILE_BYTES 8192u

static void put32(uint8_t *p, size_t off, uint32_t v)
{
    memcpy(p + off, &v, sizeof(v));
}

static void put64(uint8_t *p, size_t off, uint64_t v)
{
    memcpy(p + off, &v, sizeof(v));
}

static uint32_t rd32(const uint8_t *p, size_t off)
{
    uint32_t v;
    memcpy(&v, p + off, sizeof(v));
    return v;
}

static uint64_t rd64(const uint8_t *p, size_t off)
{
    uint64_t v;
    memcpy(&v, p + off, sizeof(v));
    return v;
}

static uint64_t align_up64(uint64_t v, uint64_t a)
{
    return (v + a - 1u) & ~(a - 1u);
}

static uint32_t u32_max(uint32_t a, uint32_t b)
{
    return a > b ? a : b;
}

static uint64_t u64_max(uint64_t a, uint64_t b)
{
    return a > b ? a : b;
}

static uint64_t u64_min(uint64_t a, uint64_t b)
{
    return a < b ? a : b;
}

int agxw_g18_encode_pool_state(const struct agxw_g18_uma_pool_state *state,
                               uint8_t out[AGXW_G18_POOL_STATE_BYTES])
{
    if (state == NULL || out == NULL || state->preempt_counter_gpu == 0u ||
        (state->preempt_counter_gpu & 7u) != 0u)
        return -1;
    memset(out, 0, AGXW_G18_POOL_STATE_BYTES);
    put64(out, 0x00, state->statistics_id);
    put32(out, 0x08, UINT32_MAX);
    put32(out, 0x0c, state->grow_engine);
    put32(out, 0x10, state->priority);
    put64(out, 0x14, state->directory_gpu);
    put64(out, 0x1c, state->directory_stride);
    put32(out, 0x44, state->chunk_counters[1]);
    put32(out, 0x48, state->chunk_counters[0]);
    put64(out, 0x4c, state->block_list_gpu);
    put32(out, 0x54, state->populated_blocks);
    put32(out, 0x58, state->block_units_64k);
    put32(out, 0x7c, state->sma_mode);
    put64(out, 0x88, state->preempt_counter_gpu);
    put64(out, 0x90, state->preempt_counter);
    put32(out, 0x98, state->compute ? 1u : 0u);
    put32(out, 0x9c, state->policy_value);
    return 0;
}

int agxw_g18_uma_geometry(uint64_t max_bytes, uint64_t block_bytes, uint32_t uscs,
                          int chunks64k, int page_aligned, uint32_t page_shift,
                          struct agxw_g18_uma_geometry *out)
{
    uint64_t pool_bytes, units64, per_usc, raw_dir, align, dir_per_usc, dir_bytes;
    uint64_t block_count64, total_1k, per_usc_floor;

    if (out == NULL || uscs == 0u || uscs > 128u || block_bytes < UINT64_C(0x10000) ||
        (block_bytes & (block_bytes - 1u)) != 0u || page_shift < 12u || page_shift > 16u)
        return -1;
    pool_bytes = max_bytes & ~(block_bytes - 1u);
    if (pool_bytes == 0u)
        return -1;
    units64 = pool_bytes >> 16;
    if (units64 > UINT32_MAX)
        return -1;
    if (units64 > (uint64_t)UINT32_MAX - (uint64_t)(uscs - 1u))
        return -1;
    per_usc = (units64 + (uint64_t)(uscs - 1u)) / (uint64_t)uscs;
    raw_dir = per_usc * (chunks64k ? UINT64_C(4) : UINT64_C(512));
    if (raw_dir > UINT32_MAX)
        return -1;
    align = page_aligned ? (UINT64_C(1) << page_shift) : UINT64_C(1024);
    dir_per_usc = align_up64(raw_dir, align);
    if (dir_per_usc > UINT64_MAX / (uint64_t)uscs)
        return -1;
    dir_bytes = dir_per_usc * (uint64_t)uscs;
    block_count64 = pool_bytes / block_bytes;
    if (block_count64 > UINT32_MAX || units64 > UINT32_MAX / 64u)
        return -1;
    total_1k = units64 * UINT64_C(64);
    per_usc_floor = (units64 / (uint64_t)uscs) * UINT64_C(64);
    if (per_usc_floor > UINT32_MAX)
        return -1;

    out->pool_bytes = pool_bytes;
    out->block_bytes = block_bytes;
    out->block_count = (uint32_t)block_count64;
    out->directory_bytes = dir_bytes;
    out->initial_committed_bytes = 0u;
    out->total_1k_chunks = total_1k;
    out->directory_bytes_per_usc = dir_per_usc;
    out->chunks_per_usc = (uint32_t)per_usc_floor;
    return 0;
}

int agxw_g18_uma_sparse_directory(const struct agxw_g18_uma_geometry *geometry,
                                  uint32_t uscs, uint32_t page_shift,
                                  struct agxw_g18_uma_sparse_directory *out)
{
    uint64_t page_bytes, stride;

    if (geometry == NULL || out == NULL || uscs == 0u || uscs > 128u ||
        page_shift < 12u || page_shift > 16u)
        return -1;
    page_bytes = UINT64_C(1) << page_shift;
    stride = geometry->directory_bytes_per_usc;
    if (stride < page_bytes || (stride & (page_bytes - 1u)) != 0u ||
        stride > UINT64_MAX / (uint64_t)uscs ||
        stride * (uint64_t)uscs != geometry->directory_bytes ||
        geometry->directory_bytes > UINT64_MAX - page_bytes)
        return -1;

    out->reservation_bytes = geometry->directory_bytes + page_bytes;
    out->page_bytes = page_bytes;
    out->initial_page_count = uscs + 1u;
    out->gpu_base_offset = page_bytes - UINT64_C(0x400);
    out->directory_bytes_per_usc = stride;
    return 0;
}

int agxw_g18_uma_sparse_page_offset(const struct agxw_g18_uma_sparse_directory *dir,
                                    uint32_t index, uint64_t *offset_out)
{
    uint64_t off;

    if (dir == NULL || offset_out == NULL || index >= dir->initial_page_count)
        return -1;
    if (index != 0u && dir->directory_bytes_per_usc > UINT64_MAX / (uint64_t)index)
        return -1;
    off = dir->directory_bytes_per_usc * (uint64_t)index;
    if (off > dir->reservation_bytes || dir->page_bytes > dir->reservation_bytes - off)
        return -1;
    *offset_out = off;
    return 0;
}

int agxw_g18_pack_sma_masks(const uint64_t primary[2], const uint64_t fallback[2],
                            uint32_t group_width, uint64_t out[4])
{
    uint64_t lo, hi, mask;
    uint32_t group;

    if (primary == NULL || fallback == NULL || out == NULL ||
        group_width == 0u || group_width > 16u)
        return -1;
    if (primary[0] == 0u && primary[1] == 0u)
    {
        lo = fallback[0];
        hi = fallback[1];
    }
    else
    {
        lo = primary[0];
        hi = primary[1];
    }
    mask = (UINT64_C(1) << group_width) - 1u;
    memset(out, 0, sizeof(uint64_t) * 4u);
    for (group = 0u; group < 16u; group++)
    {
        uint64_t lane = lo & mask;
        out[group / 4u] |= lane << ((group % 4u) * 16u);
        lo = (lo >> group_width) | (hi << (64u - group_width));
        hi >>= group_width;
    }
    return 0;
}

void agxw_g18_pack_uma_descriptor(const uint8_t state[AGXW_G18_UMA_STATE_BYTES],
                                  const uint64_t device_config[4],
                                  uint64_t out[AGXW_G18_UMA_DESCRIPTOR_BYTES / 8])
{
    out[0] = ((rd64(state, 0x1c) << 40) & UINT64_C(0xfffc000000000000)) |
             (rd64(state, 0x14) >> 10);
    out[1] = rd64(state, 0x24);
    out[2] = rd64(state, 0x2c);
    out[3] = device_config[0];
    out[4] = device_config[1];
    out[5] = device_config[2];
    out[6] = device_config[3];
    out[7] = rd64(state, 0x34) << 7;
    out[8] = rd64(state, 0x3c) << 7;
    out[9] = rd64(state, 0x44);
    out[10] = ((uint64_t)rd32(state, 0x58) << 44) | (rd64(state, 0x4c) >> 6);
    out[11] = (uint64_t)rd32(state, 0x54);
    out[12] = rd64(state, 0x5c);
    out[13] = rd64(state, 0x64);
    out[14] = rd64(state, 0x6c);
    out[15] = rd64(state, 0x74);
}

int agxw_g18_uma_block_entry(uint64_t gpu_address, uint32_t previous, uint32_t *out)
{
    if (out == NULL || gpu_address == 0u || gpu_address >= (UINT64_C(1) << 48) ||
        (gpu_address & UINT64_C(0xfffff)) != 0u)
        return -1;
    *out = (previous & UINT32_C(0xf0000000)) | (uint32_t)(gpu_address >> 20);
    return 0;
}

int agxw_g18_compute_directory_for_blocks(uint32_t blocks,
                                          struct agxw_g18_compute_directory *out)
{
    uint64_t units, per_usc, initial, excess, needed, stride_pages, pages;

    if (out == NULL || blocks == 0u ||
        (uint64_t)blocks > AGXW_G18_POOL_MAX_BYTES / AGXW_G18_COMPUTE_BLOCK_BYTES)
        return -1;
    units = (uint64_t)blocks * (AGXW_G18_COMPUTE_BLOCK_BYTES >> 16);
    per_usc = (units + G18_USCS - 1u) / G18_USCS;
    initial = ((AGXW_G18_DIRECTORY_PAGE - UINT64_C(0x400)) >> 9) + UINT64_C(8);
    excess = per_usc > initial ? (per_usc - initial) : 0u;
    needed = (excess * UINT64_C(512) + AGXW_G18_DIRECTORY_PAGE - 1u) /
             AGXW_G18_DIRECTORY_PAGE;
    stride_pages = AGXW_G18_DIRECTORY_STRIDE / AGXW_G18_DIRECTORY_PAGE;
    if (needed == 0u)
        pages = 0u;
    else if (needed <= stride_pages / 4u)
        pages = stride_pages / 4u;
    else if (needed <= stride_pages / 2u)
        pages = stride_pages / 2u;
    else
        pages = stride_pages - 1u;
    if (needed > pages)
        return -1;
    out->tail_pages_per_usc = (uint32_t)pages;
    return 0;
}

uint32_t agxw_g18_compute_directory_committed_pages(const struct agxw_g18_compute_directory *dir)
{
    if (dir == NULL)
        return 0u;
    return (uint32_t)G18_USCS + 1u + (uint32_t)G18_USCS * dir->tail_pages_per_usc;
}

int agxw_g18_compute_directory_page_offset(const struct agxw_g18_compute_directory *dir,
                                           uint32_t index, uint64_t *offset_out)
{
    uint64_t reservation, tail, idx, usc, page, off;

    if (dir == NULL || offset_out == NULL ||
        index >= agxw_g18_compute_directory_committed_pages(dir))
        return -1;
    if (index <= (uint32_t)G18_USCS)
    {
        *offset_out = (uint64_t)index * AGXW_G18_DIRECTORY_STRIDE;
        return 0;
    }
    reservation = G18_USCS * AGXW_G18_DIRECTORY_STRIDE + AGXW_G18_DIRECTORY_PAGE;
    tail = (uint64_t)dir->tail_pages_per_usc;
    if (tail == 0u)
        return -1;
    idx = (uint64_t)index - G18_USCS - 1u;
    usc = idx / tail;
    page = idx % tail;
    off = (usc + 1u) * AGXW_G18_DIRECTORY_STRIDE - (tail - page) * AGXW_G18_DIRECTORY_PAGE;
    if (off + AGXW_G18_DIRECTORY_PAGE > reservation)
        return -1;
    *offset_out = off;
    return 0;
}

/* ---- compute_inputs.rs ---- */

void agxw_g18_compute_inputs_init(struct agxw_g18_compute_inputs *in)
{
    memset(in, 0, sizeof(*in));
    in->words[0xc4 / 4u] = 4u;
    in->words[0xc8 / 4u] = 1u;
    in->words[0xcc / 4u] = 128u;
}

static int inputs_max(struct agxw_g18_compute_inputs *in, size_t off, uint64_t val)
{
    if (val > UINT32_MAX)
        return -1;
    if ((uint32_t)val > in->words[off / 4u])
        in->words[off / 4u] = (uint32_t)val;
    return 0;
}

int agxw_g18_compute_inputs_merge(struct agxw_g18_compute_inputs *in,
                                  const struct agxw_g18_compute_demand *d,
                                  uint32_t tgmem_policy)
{
    struct agxw_g18_compute_inputs next;
    uint64_t warps, groups, ideal_warps, min_page_warps, ideal_page_warps;
    uint64_t scratch_warp, reg_warp, ipr_warp, const_scratch, const_ipr;
    uint64_t const_floor, warp_kib, local_kib, image_kib;
    uint64_t scratch_p, reg_p, ipr_p, const_scratch_p, const_ipr_p, local_p, image_p;

    if (in == NULL || d == NULL ||
        d->scratch_bytes > 0xffffu * 4u || d->constant_scratch_bytes > 0xffffu * 4u ||
        d->registers_32 > 128u || d->ipr_bytes > 0xffffu * 2u ||
        d->constant_ipr_bytes > 0xffffu * 2u || d->threadgroup_bytes > 32768u ||
        d->imageblock_bytes > 32768u || d->threads > 1024u || tgmem_policy > 63u)
        return -1;

    warps = (d->threads == 0u) ? 32u : (((uint64_t)d->threads + 31u) / 32u);
    groups = 96u / ((d->threads == 0u) ? 1u : warps);
    if (d->threadgroup_bytes != 0u && tgmem_policy < 63u)
    {
        uint64_t cap = UINT64_C(65536) + (uint64_t)tgmem_policy * UINT64_C(4096);
        uint64_t tg_aligned = align_up64((uint64_t)d->threadgroup_bytes, 64u);
        groups = u64_min(groups, cap / tg_aligned);
    }
    ideal_warps = u64_min(groups * warps, 96u);
    min_page_warps = u64_min(warps, 8u);
    ideal_page_warps = u64_min(groups * warps, 8u);

    scratch_warp = align_up64((uint64_t)d->scratch_bytes * 32u + 896u, 1024u);
    reg_warp = align_up64((uint64_t)d->registers_32 * 128u, 1024u);
    ipr_warp = align_up64((uint64_t)d->ipr_bytes * 32u, 1024u);
    const_scratch = align_up64((uint64_t)d->constant_scratch_bytes * 32u + 896u, 1024u);
    const_ipr = align_up64((uint64_t)d->constant_ipr_bytes * 32u, 1024u);
    const_floor = (const_scratch + const_ipr) / 1024u + 16u;
    warp_kib = (scratch_warp + reg_warp + ipr_warp) / 1024u;
    local_kib = align_up64((uint64_t)d->threadgroup_bytes, 1024u) / 1024u;
    image_kib = align_up64((uint64_t)d->imageblock_bytes, 1024u) / 1024u;

    scratch_p = (scratch_warp + 8191u) / 8192u;
    reg_p = (reg_warp + 8191u) / 8192u;
    ipr_p = (ipr_warp + 8191u) / 8192u;
    const_scratch_p = (const_scratch + 8191u) / 8192u;
    const_ipr_p = (const_ipr + 8191u) / 8192u;
    local_p = ((uint64_t)d->threadgroup_bytes + 8191u) / 8192u;
    image_p = ((uint64_t)d->imageblock_bytes + 8191u) / 8192u;

    next = *in;
    next.words[0x08 / 4u] = 3u;
    if (inputs_max(&next, 0x44, u64_max(warps * warp_kib, const_floor) + local_kib + image_kib) != 0 ||
        inputs_max(&next, 0x84, u64_max(ideal_warps * warp_kib, const_floor) + groups * (local_kib + image_kib)) != 0 ||
        inputs_max(&next, 0x0c, u64_max(min_page_warps * reg_p, 2u)) != 0 ||
        inputs_max(&next, 0x10, u64_max(min_page_warps * scratch_p, const_scratch_p)) != 0 ||
        inputs_max(&next, 0x14, u64_max(min_page_warps * ipr_p, const_ipr_p)) != 0 ||
        inputs_max(&next, 0x18, u64_max(reg_p, 2u)) != 0 ||
        inputs_max(&next, 0x1c, u64_max(scratch_p, const_scratch_p)) != 0 ||
        inputs_max(&next, 0x20, u64_max(ipr_p, const_ipr_p)) != 0 ||
        inputs_max(&next, 0x24, local_p) != 0 ||
        inputs_max(&next, 0x28, image_p) != 0 ||
        inputs_max(&next, 0x30, local_p) != 0 ||
        inputs_max(&next, 0x34, image_p) != 0 ||
        inputs_max(&next, 0x4c, u64_max(ideal_page_warps * reg_p, 2u)) != 0 ||
        inputs_max(&next, 0x50, u64_max(ideal_page_warps * scratch_p, const_scratch_p)) != 0 ||
        inputs_max(&next, 0x54, u64_max(ideal_page_warps * ipr_p, const_ipr_p)) != 0 ||
        inputs_max(&next, 0x58, u64_max(reg_p, 2u)) != 0 ||
        inputs_max(&next, 0x5c, u64_max(scratch_p, const_scratch_p)) != 0 ||
        inputs_max(&next, 0x60, u64_max(ipr_p, const_ipr_p)) != 0 ||
        inputs_max(&next, 0x64, local_p * u64_min(groups, 6u)) != 0 ||
        inputs_max(&next, 0x68, image_p * u64_min(groups, 6u)) != 0 ||
        inputs_max(&next, 0x70, local_p) != 0 ||
        inputs_max(&next, 0x74, image_p) != 0)
        return -1;
    *in = next;
    return 0;
}

int agxw_g18_compute_inputs_finish(struct agxw_g18_compute_inputs *in)
{
    struct agxw_g18_compute_demand zero;
    memset(&zero, 0, sizeof(zero));
    return agxw_g18_compute_inputs_merge(in, &zero, AGXW_G18_TGMEM_POLICY);
}

static void serialize_sma_desc(const uint32_t w[58], uint32_t out[23])
{
    memset(out, 0, sizeof(uint32_t) * 23u);
    out[0] = w[0x44 / 4u];
    out[1] = w[0x0c / 4u] + w[0x10 / 4u] + w[0x14 / 4u] + w[0x24 / 4u] + w[0x28 / 4u];
    out[4] = w[0x84 / 4u];
    out[5] = w[0x4c / 4u] + w[0x50 / 4u] + w[0x54 / 4u] + w[0x64 / 4u] + w[0x68 / 4u];
    out[8] = w[0x58 / 4u];
    out[9] = w[0x5c / 4u];
    out[10] = w[0x60 / 4u];
    out[11] = w[0x70 / 4u];
    out[12] = w[0x74 / 4u];
    out[16] = w[0xc8 / 4u];
    out[19] = w[0xcc / 4u];
    out[20] = w[0xc4 / 4u];
}

void agxw_g18_compute_inputs_descriptor(const struct agxw_g18_compute_inputs *in,
                                        uint32_t out[23])
{
    serialize_sma_desc(in->words, out);
}

/* ---- compute_plan.rs ---- */

static uint64_t sma_header_chunks(const uint64_t d[23])
{
    const uint64_t *h = &d[8];
    uint64_t sum = 0u;
    for (size_t i = 0; i < 8u; i++)
        sum += h[i];
    return sum + d[16] +
           ((h[1] + 131u) >> 7) +
           ((h[2] + h[3] + 127u) >> 7) +
           ((h[4] + h[5] + 127u) >> 7) +
           ((h[6] + h[2] + h[7] + d[16] + 127u) >> 7);
}

static int compute_size_one(const uint64_t d[23], uint64_t header, uint64_t reserved,
                            int ideal, struct agxw_g18_compute_allocation *out)
{
    uint64_t regs = ideal ? d[5] : d[1];
    uint64_t scratch = ideal ? d[4] : d[0];
    uint64_t min2 = d[0] * 2u;
    uint64_t demand = (scratch > min2 ? (scratch - min2) : 0u) +
                      (regs - d[1]) + (ideal ? d[1] * 2u : 0u);
    uint64_t chunks = (demand + reserved + header + 3u + 63u) & ~UINT64_C(63);
    uint64_t bytes;

    if (chunks > G18_CHUNKS_PER_USC || regs > 0xffffu || header > 0xffffu || demand > UINT32_MAX)
        return -1;
    bytes = align_up64(chunks * G18_USCS * UINT64_C(1024), AGXW_G18_COMPUTE_BLOCK_BYTES);
    if (bytes == 0u || bytes > AGXW_G18_POOL_MAX_BYTES)
        return -1;
    out->bytes = bytes;
    out->block_count = (uint32_t)(bytes / AGXW_G18_COMPUTE_BLOCK_BYTES);
    out->register_pair[0] = (uint32_t)regs;
    out->register_pair[1] = (uint32_t)header;
    out->chunk_counters[0] = 0u;
    out->chunk_counters[1] = (uint32_t)demand;
    out->chunks_per_usc = (uint32_t)chunks;
    return 0;
}

int agxw_g18_compute_plan_from_descriptor(const uint32_t words[23],
                                          struct agxw_g18_compute_plan *out)
{
    static const size_t zero_idx[] = {2, 3, 6, 7, 13, 14, 15, 17, 18, 21, 22};
    uint64_t d[23], header, reserved;

    if (words == NULL || out == NULL)
        return -1;
    for (size_t i = 0; i < sizeof(zero_idx) / sizeof(zero_idx[0]); i++)
    {
        if (words[zero_idx[i]] != 0u)
            return -1;
    }
    if (words[16] != 1u || words[19] != 128u || words[20] != 4u ||
        words[0] < 32u || words[1] < 10u || words[0] > words[4] || words[1] > words[5])
        return -1;
    for (size_t i = 0; i < 23u; i++)
        d[i] = (uint64_t)words[i];
    header = sma_header_chunks(d);
    reserved = d[0] + d[1] + d[19] + d[20];
    if (reserved > UINT32_MAX)
        return -1;
    if (compute_size_one(d, header, reserved, 1, &out->ideal) != 0 ||
        compute_size_one(d, header, reserved, 0, &out->minimum) != 0)
        return -1;
    out->sma_units = (uint32_t)reserved;
    return 0;
}

/* Decode 16-word drm_asahi_g18_compute_resources suffix (at +200 of compute UAPI):
 * [0]=version(1|2), [1]=flags (bit0:staging_known, bit1:const_present,
 * bit2:const_staging_known, bit3:local_known), [2]=regs16, [3]=scratch,
 * [4]=spectpr_scratch, [5]=staging16, [6]=const_regs16, [7]=const_scratch,
 * [8]=const_staging16, [9]=local_bytes, [10]=imageblock_stride,
 * [11]=variable_shared_bytes, [12..14]=local[0..2], [15]=reserved(0). */
int agxw_g18_compute_plan_from_uapi(const uint32_t w[AGXW_G18_COMPUTE_RESOURCE_WORDS],
                                    struct agxw_g18_compute_plan *out)
{
    uint32_t version, flags, shared_scale, scratch, shared_raw, shared, threads = 0u;
    struct agxw_g18_compute_demand demand;
    struct agxw_g18_compute_inputs inputs;
    uint32_t desc[23];

    if (w == NULL || out == NULL)
        return -1;
    version = w[0];
    flags = w[1];
    if ((version != 1u && version != 2u) || (flags & ~0xfu) != 0u || w[15] != 0u)
        return -1;
    shared_scale = (version == 2u) ? 1u : 4u;
    if (w[2] == 0u || w[2] > 256u || (flags & 1u) == 0u || w[5] > 0xffffu || w[10] != 0u)
        return -1;
    if ((flags & 2u) != 0u)
    {
        if (w[6] == 0u || w[6] > 256u || (flags & 4u) == 0u || w[8] > 0xffffu)
            return -1;
    }
    else if (w[6] != 0u || w[7] != 0u || w[8] != 0u || (flags & 4u) != 0u)
    {
        return -1;
    }
    if ((flags & 8u) != 0u)
    {
        uint64_t prod;
        if (w[12] == 0u || w[13] == 0u || w[14] == 0u)
            return -1;
        prod = (uint64_t)w[12] * (uint64_t)w[13];
        if (prod > 1024u)
            return -1;
        prod *= (uint64_t)w[14];
        if (prod > 1024u)
            return -1;
        threads = (uint32_t)prod;
    }
    else if (w[12] != 0u || w[13] != 0u || w[14] != 0u)
    {
        return -1;
    }

    scratch = u32_max(w[3], w[4]);
    if (scratch > UINT32_MAX - 15u)
        return -1;
    scratch = (scratch + 15u) & ~15u;
    if (scratch > 0xffffu * 4u || w[7] > 0xffffu * 4u)
        return -1;
    if ((uint64_t)w[9] + (uint64_t)w[11] > UINT32_MAX / shared_scale)
        return -1;
    shared_raw = (w[9] + w[11]) * shared_scale;
    if (shared_raw == 0u)
    {
        shared = 0u;
    }
    else
    {
        if (shared_raw > UINT32_MAX - 63u)
            return -1;
        shared = u32_max((shared_raw + 63u) & ~63u, 256u);
    }
    if (shared > 32768u)
        return -1;

    memset(&demand, 0, sizeof(demand));
    demand.scratch_bytes = scratch;
    demand.constant_scratch_bytes = w[7];
    demand.registers_32 = (w[2] + 1u) / 2u;
    demand.ipr_bytes = w[5] * 2u;
    demand.constant_ipr_bytes = w[8] * 2u;
    demand.threadgroup_bytes = shared;
    demand.threads = threads;

    agxw_g18_compute_inputs_init(&inputs);
    if (agxw_g18_compute_inputs_merge(&inputs, &demand, AGXW_G18_TGMEM_POLICY) != 0 ||
        agxw_g18_compute_inputs_finish(&inputs) != 0)
        return -1;
    agxw_g18_compute_inputs_descriptor(&inputs, desc);
    return agxw_g18_compute_plan_from_descriptor(desc, out);
}

int agxw_g18_compute_plan_covers(const struct agxw_g18_compute_plan *pool,
                                 const struct agxw_g18_compute_plan *req)
{
    if (pool == NULL || req == NULL)
        return 0;
    return pool->ideal.block_count >= req->ideal.block_count &&
           pool->ideal.bytes >= req->ideal.bytes &&
           pool->ideal.register_pair[0] >= req->ideal.register_pair[0] &&
           pool->ideal.register_pair[1] >= req->ideal.register_pair[1] &&
           pool->ideal.chunk_counters[0] >= req->ideal.chunk_counters[0] &&
           pool->ideal.chunk_counters[1] >= req->ideal.chunk_counters[1] &&
           pool->ideal.chunks_per_usc >= req->ideal.chunks_per_usc &&
           pool->sma_units >= req->sma_units;
}

static int union_alloc(const struct agxw_g18_compute_allocation *a,
                       const struct agxw_g18_compute_allocation *b, uint32_t sma_units,
                       struct agxw_g18_compute_allocation *out)
{
    uint32_t rp0 = u32_max(a->register_pair[0], b->register_pair[0]);
    uint32_t rp1 = u32_max(a->register_pair[1], b->register_pair[1]);
    uint32_t cc0 = u32_max(a->chunk_counters[0], b->chunk_counters[0]);
    uint32_t cc1 = u32_max(a->chunk_counters[1], b->chunk_counters[1]);
    uint64_t combined = ((uint64_t)cc1 + (uint64_t)sma_units + (uint64_t)rp1 + 66u) & ~UINT64_C(63);
    uint64_t chunks = u64_max((uint64_t)u32_max(a->chunks_per_usc, b->chunks_per_usc), combined);
    uint64_t min_bytes, bytes;
    uint32_t max_blocks, block_count;
    struct agxw_g18_compute_directory dir;

    if (chunks > G18_CHUNKS_PER_USC)
        return -1;
    min_bytes = align_up64(chunks * G18_USCS * UINT64_C(1024), AGXW_G18_COMPUTE_BLOCK_BYTES);
    max_blocks = u32_max(a->block_count, b->block_count);
    bytes = u64_max(min_bytes, u64_max(a->bytes, b->bytes));
    bytes = u64_max(bytes, (uint64_t)max_blocks * AGXW_G18_COMPUTE_BLOCK_BYTES);
    if (bytes == 0u || bytes > AGXW_G18_POOL_MAX_BYTES ||
        (bytes % AGXW_G18_COMPUTE_BLOCK_BYTES) != 0u)
        return -1;
    block_count = (uint32_t)(bytes / AGXW_G18_COMPUTE_BLOCK_BYTES);
    if (agxw_g18_compute_directory_for_blocks(block_count, &dir) != 0)
        return -1;
    out->bytes = bytes;
    out->block_count = block_count;
    out->register_pair[0] = rp0;
    out->register_pair[1] = rp1;
    out->chunk_counters[0] = cc0;
    out->chunk_counters[1] = cc1;
    out->chunks_per_usc = (uint32_t)chunks;
    return 0;
}

int agxw_g18_compute_plan_union(const struct agxw_g18_compute_plan *a,
                                const struct agxw_g18_compute_plan *b,
                                struct agxw_g18_compute_plan *out)
{
    uint32_t sma_units;
    if (a == NULL || b == NULL || out == NULL)
        return -1;
    sma_units = u32_max(a->sma_units, b->sma_units);
    if (union_alloc(&a->ideal, &b->ideal, sma_units, &out->ideal) != 0 ||
        union_alloc(&a->minimum, &b->minimum, sma_units, &out->minimum) != 0)
        return -1;
    out->sma_units = sma_units;
    return 0;
}

int agxw_g18_compute_plan_pool_state(const struct agxw_g18_compute_plan *plan,
                                     uint64_t statistics_id, uint64_t directory_base,
                                     uint64_t block_list_gpu, uint64_t counter_gpu,
                                     uint64_t counter,
                                     uint8_t out[AGXW_G18_POOL_STATE_BYTES])
{
    struct agxw_g18_compute_directory dir;
    struct agxw_g18_uma_pool_state st;
    uint64_t res_bytes;

    if (plan == NULL || out == NULL)
        return -1;
    if (agxw_g18_compute_directory_for_blocks(plan->ideal.block_count, &dir) != 0)
        return -1;
    res_bytes = G18_USCS * AGXW_G18_DIRECTORY_STRIDE + AGXW_G18_DIRECTORY_PAGE;
    if (directory_base == 0u || (directory_base & 0x3fffu) != 0u ||
        block_list_gpu == 0u || (block_list_gpu & 0x3fffu) != 0u ||
        counter_gpu == 0u || (counter_gpu & 7u) != 0u ||
        directory_base > (UINT64_C(1) << 48) - res_bytes ||
        block_list_gpu > (UINT64_C(1) << 48) - UINT64_C(0x4000))
        return -1;

    memset(&st, 0, sizeof(st));
    st.statistics_id = statistics_id;
    st.grow_engine = 2u;
    st.priority = 2u;
    st.directory_gpu = directory_base + AGXW_G18_DIRECTORY_PAGE - UINT64_C(0x400);
    st.directory_stride = AGXW_G18_DIRECTORY_STRIDE;
    st.chunk_counters[0] = plan->ideal.chunk_counters[0];
    st.chunk_counters[1] = plan->ideal.chunk_counters[1];
    st.block_list_gpu = block_list_gpu;
    st.populated_blocks = plan->ideal.block_count;
    st.block_units_64k = (uint32_t)(AGXW_G18_COMPUTE_BLOCK_BYTES >> 16);
    st.sma_mode = 0u;
    st.preempt_counter_gpu = counter_gpu;
    st.preempt_counter = counter;
    st.compute = 1u;
    st.policy_value = 2u;
    return agxw_g18_encode_pool_state(&st, out);
}

/* ---- graphics_scratch.rs ---- */

static int graphics_program_valid(uint32_t regs16, uint32_t scratch, uint32_t staging16)
{
    return regs16 >= 1u && regs16 <= 256u && (scratch & 15u) == 0u &&
           scratch <= 0xffffu * 4u && staging16 <= 0xffffu;
}

static int graphics_program_components(uint32_t regs16, uint32_t scratch, uint32_t staging16,
                                       uint32_t out_words[58])
{
    struct agxw_g18_compute_inputs inputs;
    struct agxw_g18_compute_demand d;
    memset(&d, 0, sizeof(d));
    d.scratch_bytes = scratch;
    d.registers_32 = (regs16 + 1u) / 2u;
    d.ipr_bytes = staging16 * 2u;
    d.threads = 32u;
    agxw_g18_compute_inputs_init(&inputs);
    if (agxw_g18_compute_inputs_merge(&inputs, &d, AGXW_G18_TGMEM_POLICY) != 0)
        return -1;
    memcpy(out_words, inputs.words, sizeof(inputs.words));
    return 0;
}

static int render_stage_size(const uint32_t desc[23], int minimum, uint64_t block_bytes,
                             struct agxw_g18_render_stage_plan *out)
{
    uint64_t d[23], header, first, counter, chunks, bytes;
    for (size_t i = 0; i < 23u; i++)
        d[i] = (uint64_t)desc[i];
    header = sma_header_chunks(d);
    if (minimum)
    {
        first = d[1];
        counter = d[0] + d[19];
    }
    else
    {
        first = d[5];
        counter = d[4] + d[1] + d[19];
    }
    chunks = (counter + header + 3u + 63u) & ~UINT64_C(63);
    if (chunks > G18_CHUNKS_PER_USC || first > 0xffffu || header > 0xffffu ||
        counter > UINT32_MAX || chunks > UINT32_MAX)
        return -1;
    bytes = align_up64(chunks * G18_USCS * UINT64_C(1024), block_bytes);
    if (bytes == 0u || bytes > AGXW_G18_POOL_MAX_BYTES)
        return -1;
    out->register_pair[0] = (uint32_t)first;
    out->register_pair[1] = (uint32_t)header;
    out->chunk_counter = (uint32_t)counter;
    out->chunks_per_usc = (uint32_t)chunks;
    out->bytes = bytes;
    return 0;
}

int agxw_g18_render_scratch_plan_from_uapi(
    const uint32_t w[AGXW_G18_RENDER_RESOURCE_WORDS], uint32_t tile_bytes,
    uint64_t block_bytes, struct agxw_g18_render_scratch_plan *out)
{
    uint32_t v_comp[58], f_comp[58], acc[58], passed[58], t_comp[58];
    uint32_t ta_desc[23], frag_desc[23], d3_desc[23];
    uint32_t kib, pages;

    if (w == NULL || out == NULL || w[0] != AGXW_G18_RENDER_RESOURCES_VERSION ||
        w[1] != 3u || tile_bytes == 0u || tile_bytes > G18_MAX_TILE_BYTES ||
        (block_bytes != AGXW_G18_RENDER_BLOCK_BYTES && block_bytes != AGXW_G18_COMPUTE_BLOCK_BYTES))
        return -1;
    for (size_t i = 16u; i < 20u; i++)
    {
        if (w[i] != 0u)
            return -1;
    }
    if (!graphics_program_valid(w[2], w[3], w[4]) ||
        !graphics_program_valid(w[5], w[6], w[7]) ||
        (w[3] == 0u && w[6] == 0u))
        return -1;
    if (graphics_program_components(w[2], w[3], w[4], v_comp) != 0 ||
        graphics_program_components(w[5], w[6], w[7], f_comp) != 0)
        return -1;
    memcpy(acc, f_comp, sizeof(acc));
    for (size_t i = 0; i < 4u; i++)
    {
        uint32_t tr = w[8u + i];
        uint32_t ts = w[12u + i];
        if (tr == 0u)
        {
            if (ts != 0u)
                return -1;
            continue;
        }
        if (!graphics_program_valid(tr, 0u, ts) ||
            graphics_program_components(tr, 0u, ts, t_comp) != 0)
            return -1;
        for (size_t j = 0; j < 58u; j++)
            acc[j] = u32_max(acc[j], t_comp[j]);
    }

    kib = (tile_bytes + 1023u) / 1024u;
    pages = (tile_bytes + 8191u) / 8192u;
    memcpy(passed, f_comp, sizeof(passed));
    if (passed[0x44 / 4u] > UINT32_MAX - kib || passed[0x84 / 4u] > UINT32_MAX - kib * 11u)
        return -1;
    passed[0x44 / 4u] += kib;
    passed[0x84 / 4u] += kib * 11u;
    passed[0x28 / 4u] = u32_max(passed[0x28 / 4u], pages);
    passed[0x68 / 4u] = u32_max(passed[0x68 / 4u], pages * 6u);
    passed[0x74 / 4u] = u32_max(passed[0x74 / 4u], pages);
    for (size_t j = 0; j < 58u; j++)
        acc[j] = u32_max(acc[j], passed[j]);

    serialize_sma_desc(v_comp, ta_desc);
    serialize_sma_desc(acc, frag_desc);
    memcpy(d3_desc, frag_desc, sizeof(d3_desc));
    for (size_t j = 0; j < 19u; j++)
        d3_desc[j] = u32_max(d3_desc[j], ta_desc[j]);

    if (render_stage_size(ta_desc, 0, block_bytes, &out->ideal[0]) != 0 ||
        render_stage_size(d3_desc, 0, block_bytes, &out->ideal[1]) != 0 ||
        render_stage_size(ta_desc, 1, block_bytes, &out->minimum[0]) != 0 ||
        render_stage_size(d3_desc, 1, block_bytes, &out->minimum[1]) != 0)
        return -1;
    return 0;
}

int agxw_g18_render_scratch_select(const struct agxw_g18_render_scratch_plan *plan,
                                   uint64_t owned_bytes, uint32_t owned_chunks_per_usc,
                                   struct agxw_g18_render_scratch_selection *out)
{
    if (plan == NULL || out == NULL)
        return -1;
    if (plan->ideal[0].bytes <= owned_bytes &&
        plan->ideal[0].chunks_per_usc <= owned_chunks_per_usc &&
        plan->ideal[1].bytes <= owned_bytes &&
        plan->ideal[1].chunks_per_usc <= owned_chunks_per_usc)
    {
        out->is_minimum = 0u;
        out->stages[0] = plan->ideal[0];
        out->stages[1] = plan->ideal[1];
        return 0;
    }
    if (plan->minimum[0].bytes <= owned_bytes &&
        plan->minimum[0].chunks_per_usc <= owned_chunks_per_usc &&
        plan->minimum[1].bytes <= owned_bytes &&
        plan->minimum[1].chunks_per_usc <= owned_chunks_per_usc)
    {
        out->is_minimum = 1u;
        out->stages[0] = plan->minimum[0];
        out->stages[1] = plan->minimum[1];
        return 0;
    }
    return -1;
}

uint64_t agxw_g18_render_stage_resource_word(const struct agxw_g18_render_stage_plan *stage)
{
    if (stage == NULL)
        return 0u;
    return (uint64_t)stage->register_pair[0] | ((uint64_t)stage->register_pair[1] << 16);
}
