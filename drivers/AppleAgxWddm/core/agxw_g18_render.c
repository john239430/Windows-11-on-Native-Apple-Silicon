/* SPDX-License-Identifier: MIT */
/* WDK-free C11 port of public Linux drivers/gpu/drm/asahi/g18/fw/
 * (render.rs, render_command.rs, parameter_buffer.rs, scheduler.rs,
 * compute_memory.rs) and g18/uapi/{application,application_runtime}.rs
 * (GPL-2.0-only OR MIT, MIT option). */
#include "agxw_g18_render.h"

#include <string.h>

#define COMPACT_BIAS UINT64_C(0x1000000000)
#define VDM_COMPACT_WINDOW (UINT64_C(1) << 39)
#define MULTISAMPLE_1X_MASK UINT64_C(0xff)
#define MULTISAMPLE_2X_MASK UINT64_C(0xffff)
#define MULTISAMPLE_4X_MASK UINT64_C(0xffffffff)

#define RENDER_PROCESS_EMPTY_TILES (1u << 1)
#define RENDER_RSRC_SPEC_HI (1u << 4)
#define RENDER_DBIAS_IS_INT (1u << 18)
#define RENDER_FRAGMENT_BARRIERS (1u << 20)
#define G18_ALLOWED_RENDER_FLAGS                                                                   \
    (RENDER_PROCESS_EMPTY_TILES | RENDER_RSRC_SPEC_HI | RENDER_DBIAS_IS_INT |                      \
     RENDER_FRAGMENT_BARRIERS | AGXW_G17_TRANSLATE_RENDER_G18_RESOURCES)

#define ZLS_STENCIL_TRANSFER ((UINT64_C(1) << 14) | (UINT64_C(1) << 18))
#define ZLS_STENCIL_COMPRESSION ((UINT64_C(1) << 4) | (UINT64_C(1) << 8))
#define ZLS_DEPTH_TRANSFER ((UINT64_C(1) << 15) | (UINT64_C(1) << 19))
#define ZLS_DEPTH_FORMAT (UINT64_C(3) << 25)
#define ISP_BGOBJVALS_BASE UINT32_C(0x300)

static void put8(uint8_t *out, size_t off, uint8_t v)
{
    out[off] = v;
}

static void put16(uint8_t *out, size_t off, uint16_t v)
{
    out[off] = (uint8_t)v;
    out[off + 1] = (uint8_t)(v >> 8);
}

static void put32(uint8_t *out, size_t off, uint32_t v)
{
    out[off] = (uint8_t)v;
    out[off + 1] = (uint8_t)(v >> 8);
    out[off + 2] = (uint8_t)(v >> 16);
    out[off + 3] = (uint8_t)(v >> 24);
}

static void put64(uint8_t *out, size_t off, uint64_t v)
{
    put32(out, off, (uint32_t)v);
    put32(out, off + 4, (uint32_t)(v >> 32));
}

static void put128(uint8_t *out, size_t off, uint64_t lo, uint64_t hi)
{
    put64(out, off, lo);
    put64(out, off + 8, hi);
}

static uint32_t get32(const uint8_t *in, size_t off)
{
    return (uint32_t)in[off] | ((uint32_t)in[off + 1] << 8) | ((uint32_t)in[off + 2] << 16) |
           ((uint32_t)in[off + 3] << 24);
}

static uint32_t clz32_portable(uint32_t v)
{
    uint32_t n = 0;
    if (v == 0)
        return 32;
    if ((v & 0xffff0000u) == 0) {
        n += 16;
        v <<= 16;
    }
    if ((v & 0xff000000u) == 0) {
        n += 8;
        v <<= 8;
    }
    if ((v & 0xf0000000u) == 0) {
        n += 4;
        v <<= 4;
    }
    if ((v & 0xc0000000u) == 0) {
        n += 2;
        v <<= 2;
    }
    if ((v & 0x80000000u) == 0) {
        n += 1;
    }
    return n;
}

static uint64_t next_pow2_u64(uint64_t v)
{
    if (v <= 1)
        return 1;
    v--;
    v |= v >> 1;
    v |= v >> 2;
    v |= v >> 4;
    v |= v >> 8;
    v |= v >> 16;
    v |= v >> 32;
    return v + 1;
}

/* ---- Render geometry & lowering (g18/fw/render.rs) ---- */

int agxw_g18_msaa2(const struct agxw_g17_render_parameters *p)
{
    return p != NULL && p->utile_width == 32 && p->utile_height == 32 &&
           p->utile_config == AGXW_G18_MSAA2_UTILE_CONFIG &&
           (p->multisample_control & ~MULTISAMPLE_2X_MASK) == 0 &&
           p->layers >= 1 && p->layers <= 2048;
}

int agxw_g18_msaa4(const struct agxw_g17_render_parameters *p)
{
    return p != NULL && p->utile_width == 32 && p->utile_height == 16 &&
           p->utile_config == AGXW_G18_MSAA4_UTILE_CONFIG &&
           (p->multisample_control & ~MULTISAMPLE_4X_MASK) == 0 &&
           p->layers >= 1 && p->layers <= 2048;
}

int agxw_g18_multisample(const struct agxw_g17_render_parameters *p)
{
    return agxw_g18_msaa2(p) || agxw_g18_msaa4(p);
}

uint32_t agxw_g18_sample_count(const struct agxw_g17_render_parameters *p)
{
    if (agxw_g18_msaa4(p))
        return 4u;
    if (agxw_g18_msaa2(p))
        return 2u;
    return 1u;
}

uint32_t agxw_g18_macro_size(const struct agxw_g17_render_parameters *p)
{
    uint32_t tiles_x = (p->width + 31u) / 32u;
    uint32_t tiles_y = (p->height + 31u) / 32u;
    uint32_t macro_x = (((tiles_x + 3u) / 4u) + 3u) & ~3u;
    uint32_t macro_y = (((tiles_y + 3u) / 4u) + 3u) & ~3u;
    if (agxw_g18_msaa4(p))
        return (macro_x << 16) | (macro_y * 2u);
    return (macro_x << 16) | macro_y;
}

int agxw_g18_merge_coefficient(uint32_t dimension, uint32_t *out_bits)
{
    uint32_t b, shift;
    uint64_t numerator, denominator, mantissa, remainder;
    if (out_bits == NULL || dimension < 1u || dimension > 16384u)
        return AGXW_G18_RENDER_ERR_GEOMETRY;
    b = 31u - clz32_portable(dimension);
    shift = b + (UINT64_C(0xddb3d9) < ((uint64_t)dimension << (23u - b)) ? 1u : 0u);
    numerator = UINT64_C(0xddb3d9) << shift;
    denominator = (uint64_t)dimension;
    mantissa = numerator / denominator;
    remainder = numerator % denominator;
    if (remainder * 2u > denominator || (remainder * 2u == denominator && (mantissa & 1u) != 0))
        mantissa += 1u;
    *out_bits = ((127u - shift) << 23) + (uint32_t)mantissa - (1u << 23);
    return AGXW_G18_RENDER_OK;
}

void agxw_g18_default_controls(const struct agxw_g17_render_parameters *p,
                               struct agxw_g18_render_controls *out)
{
    memset(out, 0, sizeof(*out));
    out->ta.address_windows[0] = UINT64_C(0xffff00000000);
    out->ta.address_windows[1] = UINT64_C(0x7000000000);
    out->ta.address_windows[2] = UINT64_C(0x7100000000);
    out->fragment.address_windows[0] = UINT64_C(0xffff00000000);
    out->fragment.address_windows[1] = UINT64_C(0x7000000000);
    out->fragment.address_windows[2] = UINT64_C(0x7100000000);
    out->ta_tile_control = UINT64_C(0x10c08860);
    out->ta_dispatch_control = UINT64_C(0x700);
    out->fragment_raster_control = UINT64_C(0x200000ff03ef);
    out->fragment_tile_flags = UINT64_C(0x2000036011);
    out->fragment_tile_control = UINT64_C(0x8860);
    out->fragment_control = UINT64_C(0x1c);
    out->fragment_sample_control = p ? p->tib_blocks : 0u;
    out->fragment_dispatch_control = 0u;
    out->store_pipeline_2_bind = p ? p->store_pipeline_bind : 0u;
    out->store_pipeline_2 = p ? p->store_pipeline : 0u;
    out->partial_tile_flags = UINT64_C(0x200000);
}

static int validate_render_params(const struct agxw_g17_render_parameters *p)
{
    if (p == NULL || p->width < 1u || p->width > 16384u || p->height < 1u || p->height > 16384u ||
        p->layers < 1u || p->layers > 2048u ||
        (!agxw_g18_multisample(p) &&
         (p->utile_width != 32u || p->utile_height != 32u || p->utile_config != 0xa000u ||
          (p->multisample_control & ~MULTISAMPLE_1X_MASK) != 0)))
        return AGXW_G18_RENDER_ERR_GEOMETRY;
    if (p->sampler_count != 0 || p->sampler_array != 0 || (p->occlusion_query_base & 0xfu) != 0 ||
        p->ta_timestamp_start != 0 || p->ta_timestamp_end != 0 ||
        p->fragment_timestamp_start != 0 || p->fragment_timestamp_end != 0 ||
        p->absolute_pointers != 0 || p->native_ta_registers != 0 || p->bg_resource_prefix != 0 ||
        (p->layers == 1u &&
         (p->stencil_aux_buffer != 0 || p->stencil_stride != 0 || p->stencil_aux_stride != 0)) ||
        p->stencil_clear_value > 0xffu)
        return AGXW_G18_RENDER_ERR_FEATURE;
    return AGXW_G18_RENDER_OK;
}

static void fill_m5_controls(const struct agxw_g18_render_controls *c,
                             struct agxw_g17_render_controls *mc)
{
    memset(mc, 0, sizeof(*mc));
    mc->ta.work_key = c->ta.work_key;
    mc->fragment.work_key = c->fragment.work_key;
    mc->ta_tile_control = c->ta_tile_control;
    mc->ta_dispatch_control = c->ta_dispatch_control;
    mc->fragment_raster_control = c->fragment_raster_control;
    mc->fragment_tile_flags = c->fragment_tile_flags;
    mc->store_pipeline_2_bind = c->store_pipeline_2_bind;
    mc->store_pipeline_2 = c->store_pipeline_2;
    mc->partial_tile_flags = c->partial_tile_flags;
}

static int push_reg(struct agxw_g17_register_write *dst, size_t cap, size_t *len, uint32_t n,
                    uint64_t v)
{
    if (*len >= cap)
        return AGXW_G18_RENDER_ERR_LAYOUT;
    dst[*len].number = n;
    dst[*len].value = v;
    *len += 1u;
    return AGXW_G18_RENDER_OK;
}

int agxw_g18_build_ta_program(struct agxw_g18_render_workspace *ws,
                              const struct agxw_g17_render_parameters *p,
                              const struct agxw_g18_render_controls *c)
{
    struct agxw_g17_render_parameters m;
    struct agxw_g17_render_controls mc;
    size_t i, out_len = 0;
    int rc;

    if (ws == NULL || p == NULL || c == NULL)
        return AGXW_G18_RENDER_ERR_LAYOUT;
    rc = validate_render_params(p);
    if (rc != 0)
        return rc;
    if (p->encoder >= VDM_COMPACT_WINDOW || (p->encoder & 3u) != 0 ||
        p->deflake_1 > UINT32_MAX || (p->deflake_1 & 3u) != 0 ||
        p->deflake_2 > UINT32_MAX || (p->deflake_2 & 3u) != 0 ||
        p->deflake_3 > UINT32_MAX || (p->deflake_3 & 3u) != 0)
        return AGXW_G18_RENDER_ERR_COMPACT;

    m = *p;
    m.encoder += COMPACT_BIAS;
    m.deflake_1 += COMPACT_BIAS;
    m.deflake_2 += COMPACT_BIAS;
    m.deflake_3 += COMPACT_BIAS;
    fill_m5_controls(c, &mc);
    if (agxw_g17_build_ta_registers(&m, &mc, ws->common_ta) != 0)
        return AGXW_G18_RENDER_ERR_M5;

    for (i = 0; i < AGXW_G17_TA_REGISTER_COUNT; i++) {
        uint32_t n = ws->common_ta[i].number;
        uint64_t v = ws->common_ta[i].value;
        switch (n) {
        case 0x1748u:
        case 0xd499u:
        case 0xd419u:
        case 0xa5a1u:
        case 0xd471u:
        case 0x14320u:
        case 0x1740u:
            continue;
        case 0x1c8f8u:
            rc = push_reg(ws->ta, AGXW_G18_TA_PROGRAM_COUNT, &out_len, 0xa5e9u,
                          c->ta.resource_word);
            if (rc != 0)
                return rc;
            break;
        case 0x10121u:
            v |= 0x200u;
            break;
        case 0x1c079u:
        case 0x1c9d8u:
            if (p->layermeta < p->context_base)
                return AGXW_G18_RENDER_ERR_COMPACT;
            v = p->layermeta - p->context_base;
            break;
        case 0x1a099u:
        case 0x1a0a1u:
        case 0x1a069u:
        case 0x1a071u:
        case 0x1a0c9u:
        case 0x1a0d1u:
            n -= 0x10u;
            break;
        case 0x1a0f1u:
            n = 0x1a0e1u;
            break;
        case 0x1a149u:
            n = 0x1a111u;
            v = 1u;
            break;
        case 0x1ca30u:
        case 0x16c39u:
            v &= ~UINT64_C(63);
            break;
        case 0x14a1u:
            n = 0x11201u;
            break;
        case 0x14308u:
            n = 0x10249u;
            break;
        case 0x14318u:
            n = 0xa619u;
            v = c->ta.usc_statistics;
            break;
        default:
            break;
        }
        rc = push_reg(ws->ta, AGXW_G18_TA_PROGRAM_COUNT, &out_len, n, v);
        if (rc != 0)
            return rc;

        if (n == 0x1c9c8u) {
            if ((rc = push_reg(ws->ta, AGXW_G18_TA_PROGRAM_COUNT, &out_len, 0x1c041u,
                               c->ta_cluster_tilemap)) != 0 ||
                (rc = push_reg(ws->ta, AGXW_G18_TA_PROGRAM_COUNT, &out_len, 0x1c9d0u,
                               c->ta_cluster_tilemap)) != 0)
                return rc;
        } else if (n == 0x1c880u && out_len < 30u) {
            if ((rc = push_reg(ws->ta, AGXW_G18_TA_PROGRAM_COUNT, &out_len, 0x1c948u,
                               c->ta_cluster_meta[0])) != 0 ||
                (rc = push_reg(ws->ta, AGXW_G18_TA_PROGRAM_COUNT, &out_len, 0x1c888u,
                               c->ta_cluster_meta[1])) != 0 ||
                (rc = push_reg(ws->ta, AGXW_G18_TA_PROGRAM_COUNT, &out_len, 0x1c890u,
                               c->ta_cluster_control[0])) != 0 ||
                (rc = push_reg(ws->ta, AGXW_G18_TA_PROGRAM_COUNT, &out_len, 0x1c918u,
                               c->ta_cluster_control[1])) != 0)
                return rc;
        } else if (n == 0x1c9d8u) {
            if ((rc = push_reg(ws->ta, AGXW_G18_TA_PROGRAM_COUNT, &out_len, 0x1c089u,
                               c->ta_cluster_layermeta)) != 0 ||
                (rc = push_reg(ws->ta, AGXW_G18_TA_PROGRAM_COUNT, &out_len, 0x1c9e0u,
                               c->ta_cluster_layermeta)) != 0 ||
                (rc = push_reg(ws->ta, AGXW_G18_TA_PROGRAM_COUNT, &out_len, 0x16c41u,
                               c->ta_cluster_meta[2])) != 0 ||
                (rc = push_reg(ws->ta, AGXW_G18_TA_PROGRAM_COUNT, &out_len, 0x1ca40u,
                               c->ta_cluster_meta[2])) != 0 ||
                (rc = push_reg(ws->ta, AGXW_G18_TA_PROGRAM_COUNT, &out_len, 0x1c9a8u,
                               c->ta_cluster_control[2])) != 0 ||
                (rc = push_reg(ws->ta, AGXW_G18_TA_PROGRAM_COUNT, &out_len, 0x1c920u,
                               c->ta_cluster_meta[3])) != 0)
                return rc;
        } else if (n == 0x10169u) {
            static const uint32_t wins[3] = {0xa109u, 0xa129u, 0xa149u};
            for (size_t w = 0; w < 3u; w++) {
                rc = push_reg(ws->ta, AGXW_G18_TA_PROGRAM_COUNT, &out_len, wins[w],
                              c->ta.address_windows[w]);
                if (rc != 0)
                    return rc;
            }
        }
    }
    if (out_len != AGXW_G18_TA_PROGRAM_COUNT)
        return AGXW_G18_RENDER_ERR_LAYOUT;
    ws->ta_rce_count = 88u;
    ws->ta_offset = AGXW_G18_TA_PROGRAM_OFFSET;
    return AGXW_G18_RENDER_OK;
}

static int filter_partial(const struct agxw_g17_register_write *src, size_t src_count,
                          struct agxw_g17_register_write *dst, size_t dst_count,
                          uint16_t *out_rce, uint32_t *out_offset, uint32_t offset)
{
    size_t i, len = 0;
    for (i = 0; i < src_count; i++) {
        if (src[i].number == 0x15359u)
            continue;
        if (push_reg(dst, dst_count, &len, src[i].number, src[i].value) != 0)
            return AGXW_G18_RENDER_ERR_LAYOUT;
    }
    if (len != dst_count)
        return AGXW_G18_RENDER_ERR_LAYOUT;
    *out_rce = (uint16_t)dst_count;
    *out_offset = offset;
    return AGXW_G18_RENDER_OK;
}

static void apply_partial_stencil_flags(struct agxw_g17_register_write *regs, size_t count,
                                        const struct agxw_g17_render_parameters *p,
                                        uint64_t transfer, int is_store)
{
    const uint64_t mask = (UINT64_C(1) << 4) | (UINT64_C(1) << 8) | (UINT64_C(1) << 14) |
                          (UINT64_C(1) << 18);
    uint64_t flags = (p->depth_flags & mask) | (p->stencil_buffer != 0 ? transfer : 0u) |
                     ((is_store && p->stencil_aux_buffer != 0) ? (UINT64_C(1) << 8) : 0u);
    for (size_t i = 0; i < count; i++) {
        if (regs[i].number == 0x15319u)
            regs[i].value = (regs[i].value & ~mask) | flags;
    }
}

int agxw_g18_build_fragment_programs(struct agxw_g18_render_workspace *ws,
                                     const struct agxw_g17_render_parameters *p,
                                     const struct agxw_g18_render_controls *c)
{
    struct agxw_g17_render_controls mc, load_mc;
    struct agxw_g17_render_parameters partial_p, load_p;
    size_t i, out_len = 0;
    uint32_t tiles = 0;
    int rc;

    if (ws == NULL || p == NULL || c == NULL)
        return AGXW_G18_RENDER_ERR_LAYOUT;
    rc = validate_render_params(p);
    if (rc != 0)
        return rc;

    fill_m5_controls(c, &mc);
    if (agxw_g17_build_fragment_registers(p, &mc, ws->common_frag) != 0)
        return AGXW_G18_RENDER_ERR_M5;

    for (i = 0; i < AGXW_G17_FRAGMENT_REGISTER_COUNT; i++) {
        uint32_t n = ws->common_frag[i].number;
        uint64_t v = ws->common_frag[i].value;
        switch (n) {
        case 0xd491u:
        case 0xd429u:
        case 0xa5a9u:
        case 0xd469u:
            continue;
        case 0x1739u:
            n = 0x8139u;
            break;
        case 0x1731u:
            n = 0x8131u;
            break;
        case 0x10791u: {
            static const uint32_t wins[3] = {0xa101u, 0xa121u, 0xa141u};
            for (size_t w = 0; w < 3u; w++) {
                rc = push_reg(ws->frag_main, AGXW_G18_3D_MAIN_COUNT, &out_len, wins[w],
                              c->fragment.address_windows[w]);
                if (rc != 0)
                    return rc;
            }
            break;
        }
        case 0x15321u:
            rc = push_reg(ws->frag_main, AGXW_G18_3D_MAIN_COUNT, &out_len, 0xa5f1u,
                          c->fragment.resource_word);
            if (rc != 0)
                return rc;
            break;
        case 0x16060u:
            v = p->layermeta;
            break;
        case 0x16138u:
            v = c->fragment_tile_control;
            break;
        case 0x101e9u:
            v = c->fragment_control & 0x7fu;
            break;
        case 0x10051u:
            v = c->fragment_sample_control;
            break;
        case 0x1ca28u:
            v &= ~UINT64_C(15);
            break;
        case 0x16068u:
            tiles += 1u;
            rc = push_reg(ws->frag_main, AGXW_G18_3D_MAIN_COUNT, &out_len, 0x160a8u,
                          c->fragment_dispatch_control | (tiles == 2u ? 0x20u : 0u));
            if (rc != 0)
                return rc;
            break;
        case 0x1a0a9u:
        case 0x1a0b1u:
        case 0x1a079u:
        case 0x1a081u:
        case 0x1a0d9u:
        case 0x1a0e1u:
            n -= 0x10u;
            break;
        case 0x1a0f9u:
            n = 0x1a0e9u;
            break;
        case 0x1a151u:
            n = 0x1a119u;
            v = 1u;
            break;
        case 0x1499u:
            n = 0x111f9u;
            break;
        case 0x14048u:
            n = 0x10251u;
            break;
        case 0x14080u:
            n = 0xa621u;
            v = c->fragment.usc_statistics;
            break;
        default:
            break;
        }
        rc = push_reg(ws->frag_main, AGXW_G18_3D_MAIN_COUNT, &out_len, n, v);
        if (rc != 0)
            return rc;
    }
    if (out_len != AGXW_G18_3D_MAIN_COUNT)
        return AGXW_G18_RENDER_ERR_LAYOUT;
    ws->frag_main_rce_count = 88u;
    ws->frag_main_offset = AGXW_G18_3D_MAIN_OFFSET;

    /* Partials: store, resume, load */
    mc.partial_store_pipeline_2_bind = p->partial_store_pipeline_bind;
    mc.partial_store_pipeline_2 = p->partial_store_pipeline;

    partial_p = *p;
    partial_p.tile_config &= UINT64_C(0x1ffff);
    partial_p.partial_depth_flags =
        p->depth_flags | (p->depth_buffer != 0 ? (UINT64_C(1) << 19) : 0u) |
        ((p->depth_buffer != 0 && p->depth_aux_buffer != 0) ? (UINT64_C(1) << 6) : 0u);

    load_p = *p;
    load_p.partial_depth_flags =
        p->depth_flags | (p->depth_buffer != 0 ? (UINT64_C(1) << 15) : 0u) |
        ((p->depth_buffer != 0 && p->depth_aux_buffer != 0) ? (UINT64_C(1) << 2) : 0u);

    load_mc = mc;
    load_mc.partial_store_pipeline_2_bind = p->store_pipeline_bind;
    load_mc.partial_store_pipeline_2 = p->store_pipeline;

    if (agxw_g17_build_partial_store_registers(&partial_p, &mc, ws->common_store) != 0 ||
        agxw_g17_build_partial_resume_registers(p, &mc, ws->common_resume) != 0 ||
        agxw_g17_build_partial_load_registers(&load_p, &load_mc, ws->common_load) != 0)
        return AGXW_G18_RENDER_ERR_M5;

    if ((rc = filter_partial(ws->common_store, AGXW_G17_PARTIAL_STORE_REGISTER_COUNT,
                             ws->frag_store, AGXW_G18_3D_STORE_COUNT, &ws->frag_store_rce_count,
                             &ws->frag_store_offset, AGXW_G18_3D_STORE_OFFSET)) != 0 ||
        (rc = filter_partial(ws->common_resume, AGXW_G17_PARTIAL_RESUME_REGISTER_COUNT,
                             ws->frag_resume, AGXW_G18_3D_RESUME_COUNT, &ws->frag_resume_rce_count,
                             &ws->frag_resume_offset, AGXW_G18_3D_RESUME_OFFSET)) != 0 ||
        (rc = filter_partial(ws->common_load, AGXW_G17_PARTIAL_LOAD_REGISTER_COUNT,
                             ws->frag_load, AGXW_G18_3D_LOAD_COUNT, &ws->frag_load_rce_count,
                             &ws->frag_load_offset, AGXW_G18_3D_LOAD_OFFSET)) != 0)
        return rc;

    if (agxw_g18_multisample(p)) {
        for (i = 0; i < AGXW_G18_3D_LOAD_COUNT; i++) {
            if (ws->frag_load[i].number == 0x10039u)
                ws->frag_load[i].value |= AGXW_G18_MSAA4_LOAD_TILE_FLAG;
        }
    }

    apply_partial_stencil_flags(ws->frag_store, AGXW_G18_3D_STORE_COUNT, p, UINT64_C(1) << 18, 1);
    apply_partial_stencil_flags(ws->frag_resume, AGXW_G18_3D_RESUME_COUNT, p,
                                (UINT64_C(1) << 14) | (UINT64_C(1) << 18), 1);
    apply_partial_stencil_flags(ws->frag_load, AGXW_G18_3D_LOAD_COUNT, p, UINT64_C(1) << 14, 0);
    return AGXW_G18_RENDER_OK;
}

int agxw_g18_native_target_layout_layers(uint32_t width, uint32_t height, uint16_t layers,
                                         uint32_t kind, uint8_t utile_w, uint8_t utile_h,
                                         struct agxw_g18_native_target_layout *out)
{
    static const uint64_t align_k1[8] = {0x40, 0, 0, 0, 0, 0, 0, 0};
    static const uint64_t align_k2[8] = {0x40, 0x40, 0x100, 0, 0x40, 0x40, 0x80, 0x40};
    const uint64_t *aligns;
    uint64_t utiles, mx, my, lay, tilemap, layermeta_bytes, bytes = 0;

    if (out == NULL || width < 1u || width > 16384u || height < 1u || height > 16384u ||
        layers < 1u || layers > 2048u || (kind != 1u && kind != 2u))
        return AGXW_G18_RENDER_ERR_GEOMETRY;
    if (utile_w == 32u && utile_h == 32u)
        utiles = 1u;
    else if (utile_w == 32u && utile_h == 16u && kind == 1u)
        utiles = 2u;
    else
        return AGXW_G18_RENDER_ERR_GEOMETRY;

    memset(out, 0, sizeof(*out));
    mx = (((((uint64_t)width + 31u) / 32u) + 3u) / 4u + 3u) & ~UINT64_C(3);
    my = (((((uint64_t)height + 31u) / 32u) + 3u) / 4u + 3u) & ~UINT64_C(3);
    lay = layers;
    tilemap = 5u * 16u * mx * my * utiles * lay;
    layermeta_bytes = lay > 1u ? 0x100u : 0u;

    out->slice_sizes[0] = 2u * 128u * mx * my * utiles * lay;
    if (kind == 2u) {
        out->slice_sizes[1] = tilemap * 64u;
        out->slice_sizes[2] = layermeta_bytes * 64u;
        out->slice_sizes[4] = 0x680u + 2u * 0x300u;
        out->slice_sizes[5] = 2u * 0x5c0u;
        out->slice_sizes[6] = (((0x400000u / 0x8000u + 0x17ffu) / 0x1800u) + 1u) * 8u * 64u;
        out->slice_sizes[7] = 0x80u;
    }
    aligns = (kind == 2u) ? align_k2 : align_k1;
    for (size_t n = 0; n < 8u; n++) {
        if (aligns[n] != 0)
            bytes = (bytes + aligns[n] - 1u) & ~(aligns[n] - 1u);
        out->slice_offsets[n] = bytes;
        bytes += out->slice_sizes[n];
    }
    out->tilemap_bytes = (tilemap + 0xfffu) & ~UINT64_C(0xfff);
    out->heapmeta_offset = out->tilemap_bytes + layermeta_bytes;
    out->heapmeta_bytes = 0x200u;
    out->target_bytes = (out->heapmeta_offset + 0x200u + 0x3fffu) & ~UINT64_C(0x3fff);
    out->tpc_bytes = (bytes + 0x3fffu) & ~UINT64_C(0x3fff);
    out->deflake_bytes = AGXW_G18_DEFLAKE_BYTES;
    out->aux_bytes = AGXW_G18_AUX_BYTES;
    if (kind == 1u) {
        out->cluster_control[0] = 1u;
        out->cluster_control[1] = 0u;
        out->cluster_control[2] = 0x80u;
    } else {
        out->cluster_control[0] = 0x40u;
        out->cluster_control[1] = 4u;
        out->cluster_control[2] = 0x80u;
    }
    return AGXW_G18_RENDER_OK;
}

static uint32_t float32_half_u32(uint32_t v)
{
    uint32_t b = 31u - clz32_portable(v);
    return ((b + 126u) << 23) | ((v << (23u - b)) & 0x7fffffu);
}

int agxw_g18_initialize_deflake(uint8_t *page, size_t page_len, uint32_t width, uint32_t height)
{
    if (page == NULL || page_len != AGXW_G18_DEFLAKE_BYTES || width < 1u || width > 16384u ||
        height < 1u || height > 16384u)
        return AGXW_G18_RENDER_ERR_GEOMETRY;
    memset(page, 0, page_len);
    put32(page, 0x2c00u, 0x3000u);
    put32(page, 0x2c04u, UINT32_C(0x80000000) | ((width + 31u) / 32u - 1u));
    put32(page, 0x2c08u, (height + 31u) / 32u - 1u);
    put32(page, 0x2c10u, float32_half_u32(width));
    put32(page, 0x2c14u, float32_half_u32(width));
    put32(page, 0x2c18u, float32_half_u32(height));
    put32(page, 0x2c1cu, float32_half_u32(height) | UINT32_C(0x80000000));
    put32(page, 0x2c24u, UINT32_C(0x3f800000));
    return AGXW_G18_RENDER_OK;
}

/* ---- Render command serialization (g18/fw/render_command.rs) ---- */

int agxw_g18_hardware_stamp(uint32_t stamp, uint32_t entries, uint64_t generation, uint64_t base,
                            uint64_t *out)
{
    uint64_t value;
    uint32_t quotient, remainder, slot, carry, index, phase;
    if (out == NULL || entries == 0)
        return AGXW_G18_RENDER_ERR_COMMAND;
    value = ((uint64_t)(stamp >> 8) | (generation << 24)) - 1u;
    quotient = (uint32_t)(value / (uint64_t)entries);
    remainder = (uint32_t)value - quotient * entries;
    slot = ((uint32_t)base & 0xffu) + (remainder & 0xffu);
    carry = slot / entries;
    index = (slot - carry * entries) & 0xffu;
    phase = (uint32_t)(base >> 8) + quotient + carry;
    *out = (uint64_t)index | ((uint64_t)phase << 8);
    return AGXW_G18_RENDER_OK;
}

static void write_completion_tail(uint8_t *out, size_t base,
                                  const struct agxw_g18_stage_completion *c)
{
    put64(out, base, c->stamp_addresses[0]);
    put64(out, base + 8u, c->stamp_addresses[1]);
    put32(out, base + 0x10u, c->stamp);
    put32(out, base + 0x14u, c->queue_index);
    put32(out, base + 0x18u, c->ordinal);
    put32(out, base + 0x1cu, c->has_wait ? 1u : 0u);
}

static void write_extra_tail(uint8_t *out, size_t flags_off, size_t addr_off,
                             const struct agxw_g18_extra_addresses *e)
{
    int any = (e->count != 0);
    for (size_t i = 0; i < 4u; i++) {
        if (e->addresses[i] != 0)
            any = 1;
    }
    out[flags_off] &= 0xf2u;
    if (any) {
        out[flags_off] |= (uint8_t)(1u | ((e->policy & 3u) << 2));
        for (size_t i = 0; i < 4u; i++)
            put64(out, addr_off + i * 8u, e->addresses[i]);
    }
}

static int check_program(const struct agxw_g17_register_write *regs, size_t count,
                         uint16_t rce_count, uint32_t cmd_off, uint32_t expected_off)
{
    if (regs == NULL || cmd_off != expected_off || count > AGXW_G18_PROGRAM_CAPACITY ||
        (size_t)rce_count > count || rce_count > 0x7fu)
        return AGXW_G18_RENDER_ERR_COMMAND;
    return AGXW_G18_RENDER_OK;
}

static int place_program(uint8_t *out, uint64_t low_alias,
                         const struct agxw_g17_register_write *regs, size_t count,
                         uint32_t cmd_off, uint64_t *out_addr)
{
    size_t i;
    if (low_alias > UINT64_MAX - cmd_off)
        return AGXW_G18_RENDER_ERR_COMMAND;
    *out_addr = low_alias + cmd_off;
    put16(out, (size_t)cmd_off + AGXW_G18_PROGRAM_AREA + 8u, 0u);
    put64(out, (size_t)cmd_off + AGXW_G18_PROGRAM_AREA, *out_addr);
    for (i = 0; i < count; i++) {
        size_t entry = (size_t)cmd_off + i * 12u;
        uint32_t hdr = (get32(out, entry) & UINT32_C(0xfffc0006)) | (regs[i].number & 0x3fff9u);
        put32(out, entry, hdr);
        put64(out, entry + 4u, regs[i].value);
    }
    put16(out, (size_t)cmd_off + AGXW_G18_PROGRAM_AREA + 8u, (uint16_t)count);
    return AGXW_G18_RENDER_OK;
}

static uint32_t g18_ta_policy_bit(const struct agxw_g18_ta_policy *p, uint8_t d11a7)
{
    if (p->a6c0 == 0 || p->d1658 < 1u || p->d1658 > 2u || p->d1198 == 3u)
        return 0u;
    if (p->a6c0 == 1u || p->a6c0 == 4u)
        return (d11a7 & 1u) == 0 ? 1u : 0u;
    if (p->a6c0 == 3u)
        return 1u;
    return 0u;
}

int agxw_g18_encode_ta_command(uint8_t out[AGXW_G18_TA_COMMAND_BYTES], uint64_t low_alias,
                               const struct agxw_g18_render_command_inputs *inputs,
                               const struct agxw_g18_render_workspace *ws,
                               struct agxw_g17_sksm_rce out_rce[4])
{
    const struct agxw_g18_ta_command_fields *t;
    uint64_t dispatch = 0, addr = 0;
    int found = 0;
    size_t i;
    int rc;

    if (out == NULL || inputs == NULL || ws == NULL || out_rce == NULL)
        return AGXW_G18_RENDER_ERR_COMMAND;
    rc = check_program(ws->ta, AGXW_G18_TA_PROGRAM_COUNT, ws->ta_rce_count, ws->ta_offset,
                       AGXW_G18_TA_PROGRAM_OFFSET);
    if (rc != 0)
        return rc;
    for (i = 0; i < AGXW_G18_TA_PROGRAM_COUNT; i++) {
        if ((ws->ta[i].number & ~1u) == 0x1c898u) {
            dispatch = ws->ta[i].value;
            found = 1;
            break;
        }
    }
    if (!found)
        return AGXW_G18_RENDER_ERR_COMMAND;

    t = &inputs->ta;
    put32(out, 0x0u, AGXW_G18_TA_SELECTOR);
    put64(out, 0x4u, t->sequence);
    put32(out, 0xcu, inputs->context_id);
    put64(out, 0x937u, t->d12c8);
    put32(out, 0x8d6u, t->d12c0);
    put32(out, 0x48u, t->d12d0);
    put32(out, 0x18u, t->pb_slot);
    put32(out, 0x1cu, t->pm_1d4);
    put64(out, 0x20u, t->pb_state);
    put64(out, 0x28u, t->pm_scene);
    put64(out, 0x30u, t->pm_b8);
    put64(out, 0x10u, inputs->scheduler_record);
    put64(out, 0x780u, t->d11b8);
    put64(out, 0x788u, t->d11d8);
    put32(out, 0x79cu, t->linked_3d.queue_index);
    put32(out, 0x7a0u, t->linked_3d.stamp);
    put32(out, 0x7a4u, (uint32_t)(t->linked_3d.flag & 1u));
    put64(out, 0x7a8u, t->linked_3d.completion & UINT64_C(0xffffffffff));
    {
        uint8_t pass = (uint8_t)(t->linked_3d.completion >> 40);
        put8(out, 0x7b1u, pass);
        put8(out, 0x7b0u, pass);
    }
    put64(out, 0x7b6u, t->d1068);
    put64(out, 0x7beu, t->d1070);
    put64(out, 0x7d6u, t->d10f8);
    put128(out, 0x7deu, 0u, 0u);
    put64(out, 0x7eeu, 0u);
    put32(out, 0x7b2u, 0u);
    put32(out, 0x86au, (uint32_t)(t->d08a0 & 1u));
    put32(out, 0x86eu, t->d08a4);
    put32(out, 0x872u, t->d08a8);
    put32(out, 0x876u, t->d08ac);
    put128(out, 0x87au, 0u, 0u);
    put128(out, 0x90eu, t->d1418[0], t->d1418[1]);
    put64(out, 0x91eu, t->d1428);
    put64(out, 0x926u, t->d1430);
    put64(out, 0x92eu, t->uma_state);
    put8(out, 0x936u, t->d1474 & 1u);
    put64(out, 0x8feu, t->d08b0);
    put64(out, 0x906u, t->ta_timestamp_end);
    put32(out, 0x892u, (uint32_t)(t->d11a4 & 1u));
    put32(out, 0x89au, (uint32_t)(t->d11a7 & 1u));
    put32(out, 0x89eu, g18_ta_policy_bit(&t->policy, t->d11a7));
    put32(out, 0x8a2u, 0u);
    put64(out, 0x8f6u, 0u);
    write_completion_tail(out, 0x8a6u, &t->completion);
    put64(out, 0x8c6u, t->completion.completion);
    put64(out, 0x8ceu, t->completion.key);

    put32(out, 0x38u, 0u);
    put16(out, 0x3cu, 0u);
    put32(out, 0x40u, 0u);
    rc = place_program(out, low_alias, ws->ta, AGXW_G18_TA_PROGRAM_COUNT, ws->ta_offset, &addr);
    if (rc != 0)
        return rc;
    put16(out, 0x38u, ws->ta_rce_count);
    put16(out, 0x3au, (uint16_t)AGXW_G18_TA_PROGRAM_COUNT);
    put16(out, 0x3cu, (uint16_t)AGXW_G18_TA_PROGRAM_COUNT);
    put64(out, 0x85eu, dispatch);
    write_extra_tail(out, 0x97fu, 0x95fu, &t->extra);

    memset(out_rce, 0, sizeof(*out_rce) * 4u);
    out_rce[0].address = addr;
    out_rce[0].tag = (uint8_t)ws->ta_rce_count;
    return AGXW_G18_RENDER_OK;
}

int agxw_g18_encode_3d_command(uint8_t out[AGXW_G18_3D_COMMAND_BYTES], uint64_t low_alias,
                               const struct agxw_g18_render_command_inputs *inputs,
                               const struct agxw_g18_render_workspace *ws,
                               struct agxw_g17_sksm_rce out_rce[4])
{
    const struct agxw_g18_3d_command_fields *f;
    uint64_t tile = 0;
    int found = 0;
    size_t i;
    int rc;

    if (out == NULL || inputs == NULL || ws == NULL || out_rce == NULL)
        return AGXW_G18_RENDER_ERR_COMMAND;
    if (check_program(ws->frag_main, AGXW_G18_3D_MAIN_COUNT, ws->frag_main_rce_count,
                      ws->frag_main_offset, AGXW_G18_3D_MAIN_OFFSET) != 0 ||
        check_program(ws->frag_store, AGXW_G18_3D_STORE_COUNT, ws->frag_store_rce_count,
                      ws->frag_store_offset, AGXW_G18_3D_STORE_OFFSET) != 0 ||
        check_program(ws->frag_resume, AGXW_G18_3D_RESUME_COUNT, ws->frag_resume_rce_count,
                      ws->frag_resume_offset, AGXW_G18_3D_RESUME_OFFSET) != 0 ||
        check_program(ws->frag_load, AGXW_G18_3D_LOAD_COUNT, ws->frag_load_rce_count,
                      ws->frag_load_offset, AGXW_G18_3D_LOAD_OFFSET) != 0)
        return AGXW_G18_RENDER_ERR_COMMAND;
    if (ws->frag_store_rce_count != AGXW_G18_3D_STORE_COUNT ||
        ws->frag_resume_rce_count != AGXW_G18_3D_RESUME_COUNT ||
        ws->frag_load_rce_count != AGXW_G18_3D_LOAD_COUNT)
        return AGXW_G18_RENDER_ERR_COMMAND;

    for (i = 0; i < AGXW_G18_3D_MAIN_COUNT; i++) {
        if ((ws->frag_main[i].number & ~1u) == 0x10038u) {
            tile = ws->frag_main[i].value;
            found = 1;
            break;
        }
    }
    if (!found)
        return AGXW_G18_RENDER_ERR_COMMAND;

    f = &inputs->fragment;
    put32(out, 0x0u, AGXW_G18_3D_SELECTOR);
    put64(out, 0x4u, f->sequence);
    put32(out, 0xcu, inputs->context_id);
    put64(out, 0x21d1u, f->d158);
    put32(out, 0x2170u, f->d150);
    put32(out, 0x2174u, f->d980_is_2 ? 1u : 0u);
    put32(out, 0x2100u, (uint32_t)(f->d08cf & 1u));
    put32(out, 0x20f8u, 0u);
    put128(out, 0x2178u, 0u, 0u);
    put64(out, 0x2188u, 0u);
    put8(out, 0x21d0u, f->dbbc & 1u);
    put64(out, 0x20u, inputs->scheduler_record);
    put64(out, 0x28u, f->pm_state);
    put64(out, 0x30u, f->pm_scene);
    put64(out, 0x38u, f->pm_b8);
    put32(out, 0x58u, f->d08f8);
    put64(out, 0x40u, f->d08d8);
    put64(out, 0x48u, f->d08f0);
    put32(out, 0x50u, f->d0900);
    put32(out, 0x54u, f->d0908);
    put128(out, 0x60u, f->d0910[0], f->d0910[1]);
    put64(out, 0x70u, f->d0920);
    put32(out, 0x78u, f->d0930);
    put64(out, 0x1d30u, f->d04e8);
    put64(out, 0x1d20u, f->d04e0);
    put64(out, 0x1d40u, f->d04f0);
    for (i = 0; i < 23u; i++)
        put128(out, 0x1d58u + i * 16u, f->d0518[i][0], f->d0518[i][1]);
    put64(out, 0x1ec8u, f->d0698);
    put64(out, 0x1ed0u, f->d06f8);
    put64(out, 0x1ed8u, f->d0730);
    put64(out, 0x1f28u, f->d06d8);
    put128(out, 0x1ee0u, f->d06a0[0], f->d06a0[1]);
    put64(out, 0x1ef0u, f->d0728);
    put64(out, 0x1ef8u, f->d06b0);
    put64(out, 0x1f00u, f->d0708);
    put64(out, 0x1f08u, f->d0758);
    put64(out, 0x1f30u, f->d06f0);
    put128(out, 0x1f10u, f->d06b8[0], f->d06b8[1]);
    put64(out, 0x1f20u, f->d0750);
    put64(out, 0x1f68u, f->d07c0);
    put32(out, 0x1f70u, f->d07c8);
    put128(out, 0x1f48u, f->d0780[0], f->d0780[1]);
    put128(out, 0x1f74u, f->d0790[0], f->d0790[1]);
    put64(out, 0x1f88u, f->d07cc);
    put32(out, 0x1f90u, f->d07d4);
    put128(out, 0x1f94u, f->d07b0[0], f->d07b0[1]);
    put64(out, 0x1fa8u, f->d07d8);
    put32(out, 0x1fb0u, f->d04d0);
    put128(out, 0x1f38u, f->d0770[0], f->d0770[1]);
    put64(out, 0x1d50u, f->d0510);
    put64(out, 0x1fc0u, f->d07e8);
    put32(out, 0x1fc8u, f->d07f8);
    put64(out, 0x1fd0u, f->d0690);
    memset(out + 0x1fdcu, 0, 0x100u);
    put32(out, 0x20dcu, 0u);
    put128(out, 0x20e0u, 0u, 0u);
    put32(out, 0x1fd8u, 0u);
    put32(out, 0x20f0u, 0u);
    put8(out, 0x90u, f->pass);
    put32(out, 0x20fcu, (uint32_t)(f->d08c4 & 1u));
    put32(out, 0x21f9u, f->dc98);
    put8(out, 0x21fdu, f->dc9c);
    put32(out, 0x2104u, (uint32_t)(f->d08a0 & 1u));
    put32(out, 0x2108u, f->d08a4);
    put32(out, 0x210cu, f->d08a8);
    put32(out, 0x2110u, f->d08ac);
    put128(out, 0x2114u, 0u, 0u);
    put128(out, 0x21a8u, f->dad0[0], f->dad0[1]);
    put64(out, 0x21b8u, f->dae0);
    put64(out, 0x21c0u, f->dae8);
    put64(out, 0x21c8u, f->uma_state);
    put128(out, 0x2198u, f->d08b0[0], f->d08b0[1]);
    write_completion_tail(out, 0x2140u, &f->completion);
    put64(out, 0x2160u, f->completion.completion);
    put64(out, 0x2190u, 0u);
    for (i = 0; i < 4u; i++)
        put32(out, 0x2124u + i * 4u, (uint32_t)(f->d08c5_flags[i] & 1u));
    put32(out, 0x2138u, (uint32_t)(f->d08cd & 1u));
    put64(out, 0x2168u, f->completion.key);
    write_extra_tail(out, 0x221eu, 0x21feu, &f->extra);
    put32(out, 0x221fu, 0u);

    put32(out, 0x80u, 0u);
    put16(out, 0x84u, 0u);
    put32(out, 0x88u, 0u);

    {
        struct agxw_g18_program_ref progs[4] = {
            {ws->frag_main, AGXW_G18_3D_MAIN_COUNT, ws->frag_main_rce_count, ws->frag_main_offset},
            {ws->frag_store, AGXW_G18_3D_STORE_COUNT, ws->frag_store_rce_count,
             ws->frag_store_offset},
            {ws->frag_resume, AGXW_G18_3D_RESUME_COUNT, ws->frag_resume_rce_count,
             ws->frag_resume_offset},
            {ws->frag_load, AGXW_G18_3D_LOAD_COUNT, ws->frag_load_rce_count, ws->frag_load_offset},
        };
        for (i = 0; i < 4u; i++) {
            uint64_t addr = 0;
            rc = place_program(out, low_alias, progs[i].registers, progs[i].count,
                               progs[i].command_offset, &addr);
            if (rc != 0)
                return rc;
            out_rce[i].address = addr;
            out_rce[i].tag = (uint8_t)progs[i].rce_count;
        }
    }
    put64(out, 0x1f58u, tile);
    put64(out, 0x1f60u, 0u);
    put16(out, 0x80u, ws->frag_main_rce_count);
    put16(out, 0x82u, 90u);
    put16(out, 0x84u, 90u);
    put16(out, 0x88u, (uint16_t)AGXW_G18_3D_MAIN_COUNT);
    return AGXW_G18_RENDER_OK;
}

/* ---- Parameter buffer encoders (g18/fw/parameter_buffer.rs) ---- */

uint32_t agxw_g18_pb_page_count(const struct agxw_g18_pm_config *c)
{
    return (uint32_t)(c->pm_138 >> 19) * c->pm_1d8;
}

void agxw_g18_encode_pb_state(uint8_t out[AGXW_G18_PB_STATE_BYTES],
                              const struct agxw_g18_pb_state_inputs *p, int load)
{
    const struct agxw_g18_pm_config *c = &p->config;
    uint32_t pages = agxw_g18_pb_page_count(c);
    put32(out, 0x38u, c->pm_148);
    put64(out, 0x3cu, 0u);
    put64(out, 0x44u, c->pm_c0);
    put64(out, 0x4cu, c->pm_c8);
    put64(out, 0x20u, p->page_list_firmware);
    put64(out, 0x28u, p->page_list_gpu);
    put32(out, 0x30u, p->page_list_bytes);
    put32(out, 0x34u, 0u);
    put64(out, 0x5cu, 0u);
    put32(out, 0x54u, UINT32_MAX);
    put32(out, 0x58u, (uint32_t)c->pm_70);
    put64(out, 0x64u, p->counter_gpu);
    put64(out, 0x0u, 0u);
    memset(out + 0x6cu, 0, 0x10u);
    put32(out, 0x8cu, 0u);
    put64(out, 0x14u, 0u);
    put32(out, 0x80u, c->pm_154 << 4);
    put32(out, 0x7cu, c->pm_15c << 4);
    put64(out, 0x84u, p->discard_gpu);
    put32(out, 0x10u, c->pm_1d4);

    put32(out, 0x34u, pages);
    put32(out, 0x54u, pages - 1u);
    put32(out, 0x3cu, p->end_block);
    put32(out, 0x40u, p->start_block);
    if (load)
        put32(out, 0x0cu, p->slot);
}

int agxw_g18_pb_page_list(uint8_t *out, size_t out_len, const struct agxw_g18_pm_config *c,
                          const uint32_t *page_bases, size_t bases_len,
                          uint32_t start, uint32_t end, size_t *out_entries)
{
    uint32_t slot;
    size_t offset = 0;
    if (out == NULL || c == NULL || page_bases == NULL || c->pm_70 != AGXW_G18_PB_BLOCK_BYTES ||
        c->pm_148 == 0 || start >= c->pm_148 || end >= c->pm_148 || bases_len < c->pm_148)
        return AGXW_G18_RENDER_ERR_PB;
    slot = start;
    while (slot != end) {
        uint32_t base = page_bases[slot];
        for (uint32_t page = 0; page < AGXW_G18_PB_PAGES_PER_BLOCK; page++) {
            if (offset + 4u > out_len)
                return AGXW_G18_RENDER_ERR_PB;
            put32(out, offset, base + page);
            offset += 4u;
        }
        slot = (slot + 1u) % c->pm_148;
    }
    if (out_entries != NULL)
        *out_entries = offset / 4u;
    return AGXW_G18_RENDER_OK;
}

void agxw_g18_pb_row(uint64_t page_list_gpu, uint32_t page_count, const uint32_t ring_words[4],
                     const uint8_t old_row[AGXW_G18_PB_ROW_BYTES],
                     uint8_t out_row[AGXW_G18_PB_ROW_BYTES])
{
    uint64_t rebase = (page_list_gpu & (UINT64_C(1) << 42)) == 0 ? UINT64_C(0x7000000000) : 0u;
    uint64_t segment =
        ((rebase + page_list_gpu) & UINT64_C(0x7000000000)) |
        ((page_list_gpu >> 3) & UINT64_C(0x8000000000));
    uint32_t o0 = old_row ? get32(old_row, 0) : 0u;
    uint32_t o1 = old_row ? get32(old_row, 4) : 0u;
    uint32_t o2 = old_row ? get32(old_row, 8) : 0u;
    uint32_t o3 = old_row ? get32(old_row, 12) : 0u;
    uint32_t r0 = ring_words ? ring_words[0] : 0u;
    uint32_t r1 = ring_words ? ring_words[1] : 0u;
    uint32_t r2 = ring_words ? ring_words[2] : 0u;
    uint32_t r3 = ring_words ? ring_words[3] : 0u;

    uint32_t w0 = (((uint32_t)(page_list_gpu >> 4) & ~7u) | (o0 & 7u));
    w0 = (w0 & ~1u) | (r3 != 0 ? 1u : 0u);
    uint32_t w1 = (((uint32_t)(segment >> 8) & ~UINT32_C(0x0fffffff)) | (o1 & UINT32_C(0x0fffffff)));
    w1 = (w1 & ~UINT32_C(0x3fffff)) | (page_count & UINT32_C(0x3fffff));
    uint32_t w2 = (o2 & ~UINT32_C(0x3fffff)) | (r0 & UINT32_C(0x3fffff));
    uint32_t w3 = (o3 & ~UINT32_C(0x3fffff)) | (r1 & UINT32_C(0x3fffff));
    w3 = (w3 & ~(UINT32_C(1) << 31)) | ((r2 & 1u) << 31);

    put32(out_row, 0, w0);
    put32(out_row, 4, w1);
    put32(out_row, 8, w2);
    put32(out_row, 12, w3);
}

int agxw_g18_pb_row_address_valid(uint64_t page_list_gpu)
{
    return (page_list_gpu & 0x7fu) == 0 && (page_list_gpu & (UINT64_C(1) << 42)) == 0 &&
           page_list_gpu >= UINT64_C(0x1000000000) && page_list_gpu < UINT64_C(0x8000000000);
}

int agxw_g18_pb_row_decoded_address(const uint8_t row[AGXW_G18_PB_ROW_BYTES], uint64_t *out_va)
{
    uint32_t w0, w1;
    if (row == NULL || out_va == NULL)
        return AGXW_G18_RENDER_ERR_PB;
    w0 = get32(row, 0);
    w1 = get32(row, 4);
    if ((w1 & (UINT32_C(1) << 31)) != 0)
        return AGXW_G18_RENDER_ERR_PB;
    *out_va = (((uint64_t)(w1 >> 28) & 7u) << 36) + ((uint64_t)(w0 & ~7u) << 4) +
              UINT64_C(0x1000000000);
    return AGXW_G18_RENDER_OK;
}

/* ---- Scheduler & compute channel layout ---- */

int agxw_g18_scheduler_init_records(uint8_t *out, size_t out_len, uint64_t counter_base)
{
    if (out == NULL || out_len < AGXW_G18_SCHED_RECORD_BYTES || counter_base == 0 ||
        (counter_base & 3u) != 0 || counter_base > UINT64_MAX - AGXW_G18_SCHED_COUNTER_BYTES)
        return AGXW_G18_RENDER_ERR_LAYOUT;
    memset(out, 0, AGXW_G18_SCHED_RECORD_BYTES);
    for (size_t i = 0; i < AGXW_G18_SCHED_RECORD_COUNT; i++)
        put64(out, i * AGXW_G18_SCHED_RECORD_STRIDE, counter_base + (uint64_t)i * 4u);
    return AGXW_G18_RENDER_OK;
}

int agxw_g18_scheduler_prepare_record(uint8_t out[AGXW_G18_SCHED_RECORD_STRIDE],
                                      uint64_t submitted_counter, uint32_t sequence,
                                      uint32_t fallback_threshold, uint32_t override_threshold,
                                      uint32_t cap)
{
    uint32_t threshold;
    if (out == NULL || submitted_counter == 0 || (submitted_counter & 3u) != 0 ||
        submitted_counter > UINT64_MAX - 4u)
        return AGXW_G18_RENDER_ERR_LAYOUT;
    threshold = (override_threshold == 0) ? fallback_threshold : override_threshold;
    if (cap != 0 && threshold > cap)
        threshold = cap;
    memset(out, 0, AGXW_G18_SCHED_RECORD_EXTENT);
    put64(out, 0x0u, submitted_counter);
    put32(out, 0x8u, sequence);
    put32(out, 0x10u, threshold);
    return AGXW_G18_RENDER_OK;
}

int agxw_g18_compute_channel_layout_new(uint32_t clusters, uint32_t width,
                                        struct agxw_g18_compute_channel_layout *out)
{
    uint64_t operand_bytes, control_bytes;
    if (out == NULL || clusters == 0 || clusters > 16u || width == 0 || width > 16u)
        return AGXW_G18_RENDER_ERR_LAYOUT;
    operand_bytes = (((uint64_t)(width + 10u * clusters - 10u) * 0x1800u +
                      (uint64_t)clusters * 64u + 0x3ffu) &
                     ~UINT64_C(0x3ff));
    control_bytes = (uint64_t)clusters * 0x800u;
    out->clusters = clusters;
    out->width = width;
    out->operand_bytes = operand_bytes;
    out->control_bytes = control_bytes;
    out->tail_bytes = 0x400u;
    out->allocation_bytes = (2u * operand_bytes + control_bytes) | 0x400u;
    return AGXW_G18_RENDER_OK;
}

int agxw_g18_compute_channel_bind(const struct agxw_g18_compute_channel_layout *layout,
                                  uint64_t base, struct agxw_g18_compute_channel_pointers *out)
{
    if (layout == NULL || out == NULL || base == 0 || (base & 0x3ffu) != 0 ||
        base > UINT64_MAX - layout->allocation_bytes ||
        base + layout->allocation_bytes > (UINT64_C(1) << 42))
        return AGXW_G18_RENDER_ERR_LAYOUT;
    out->operands[0] = base + layout->operand_bytes;
    out->operands[1] = base;
    out->control = base + 2u * layout->operand_bytes;
    out->tail = base + 2u * layout->operand_bytes + layout->control_bytes;
    return AGXW_G18_RENDER_OK;
}

/* ---- Application render translation (g18/uapi/application.rs) ---- */

static int is_multisample_uapi(const struct agxw_g17_render_command *cmd)
{
    uint8_t uw, uh;
    uint64_t pos_mask;
    if (cmd->samples == 2u) {
        uw = 32u;
        uh = 32u;
        pos_mask = MULTISAMPLE_2X_MASK;
    } else if (cmd->samples == 4u) {
        uw = 32u;
        uh = 16u;
        pos_mask = MULTISAMPLE_4X_MASK;
    } else {
        return 0;
    }
    return cmd->utile_width == uw && cmd->utile_height == uh &&
           (cmd->multisample_control & ~pos_mask) == 0 &&
           (cmd->sample_size == 8u || cmd->sample_size == 16u || cmd->sample_size == 48u) &&
           cmd->layers >= 1u && cmd->layers <= 2048u &&
           cmd->depth.compression_base == 0 && cmd->stencil.compression_base == 0;
}

static uint64_t uncompressed_plane_bytes(uint64_t width, uint64_t height,
                                         uint64_t bytes_per_sample, uint8_t samples)
{
    uint64_t block_bytes = bytes_per_sample * samples;
    uint64_t tw, th;
    switch (block_bytes) {
    case 1u:  tw = 128u; th = 128u; break;
    case 2u:  tw = 128u; th = 64u;  break;
    case 4u:  tw = 64u;  th = 64u;  break;
    case 8u:  tw = 64u;  th = 32u;  break;
    case 16u: tw = 32u;  th = 32u;  break;
    default: return 0u;
    }
    if (width >= tw && height >= th)
        return ((width + tw - 1u) / tw) * ((height + th - 1u) / th) * 0x4000u;
    return (((next_pow2_u64(width) * next_pow2_u64(height) * block_bytes) + 127u) / 128u) * 128u;
}

static int validate_layered_zls(const struct agxw_g17_uapi_zls *plane, uint64_t width,
                                uint64_t height, uint64_t bps, uint8_t samples, uint16_t layers,
                                const struct agxw_g17_translate_space *space)
{
    uint64_t unit, stride, data_bytes, extent;
    if (plane->base == 0) {
        return (plane->compression_base == 0 && plane->stride == 0 &&
                plane->compression_stride == 0)
                   ? 0
                   : AGXW_G17_TRANSLATE_ZLS_FIELDS;
    }
    if ((plane->stride & 0x3fffu) > 1u || (plane->base & 0x7fu) != 0)
        return AGXW_G17_TRANSLATE_ZLS_FIELDS;
    unit = (plane->stride & 1u) ? 0x4000u : 0x80u;
    stride = (((uint64_t)plane->stride >> 14) + 1u) * unit;
    data_bytes = uncompressed_plane_bytes(width, height, bps, samples);
    if (data_bytes == 0 || stride < data_bytes)
        return AGXW_G17_TRANSLATE_ZLS_FIELDS;
    if ((uint64_t)(layers - 1u) > UINT64_MAX / stride)
        return AGXW_G17_TRANSLATE_ADDRESS_RANGE;
    extent = stride * (uint64_t)(layers - 1u);
    if (extent > UINT64_MAX - data_bytes)
        return AGXW_G17_TRANSLATE_ADDRESS_RANGE;
    extent += data_bytes;
    if (plane->base > UINT64_MAX - extent ||
        !space->covers(space->context, plane->base, extent, AGXW_G17_GPU_READ_WRITE))
        return AGXW_G17_TRANSLATE_ADDRESS_RANGE;

    if (plane->compression_base != 0) {
        uint64_t mstride, mbytes, mext;
        if (samples != 1u || (plane->compression_base & 0x7fu) != 0 ||
            (plane->compression_stride & 0x3fffu) != 0)
            return AGXW_G17_TRANSLATE_ZLS_FIELDS;
        mstride = (((uint64_t)plane->compression_stride >> 14) + 1u) * 0x80u;
        mbytes = (((((next_pow2_u64(width) + 15u) / 16u) * ((next_pow2_u64(height) + 15u) / 16u) *
                    8u) +
                   127u) /
                  128u) *
                 128u;
        if (mstride < mbytes)
            return AGXW_G17_TRANSLATE_ZLS_FIELDS;
        if ((uint64_t)(layers - 1u) > UINT64_MAX / mstride)
            return AGXW_G17_TRANSLATE_ADDRESS_RANGE;
        mext = mstride * (uint64_t)(layers - 1u);
        if (mext > UINT64_MAX - mbytes)
            return AGXW_G17_TRANSLATE_ADDRESS_RANGE;
        mext += mbytes;
        if (plane->compression_base > UINT64_MAX - mext ||
            !space->covers(space->context, plane->compression_base, mext, AGXW_G17_GPU_READ_WRITE))
            return AGXW_G17_TRANSLATE_ADDRESS_RANGE;
    } else if (plane->compression_stride != 0) {
        return AGXW_G17_TRANSLATE_ZLS_FIELDS;
    }
    return 0;
}

static void init_g18_application_base(struct agxw_g17_render_parameters *p)
{
    agxw_g17_source_rsrc8(p);
    p->context_base = 0;
    p->tilemap = 0;
    p->layermeta = 0;
    p->heapmeta = 0;
    p->tpc = 0;
    p->deflake_1 = 0;
    p->deflake_2 = 0;
    p->deflake_3 = 0;
    p->ta_status = 0;
    p->fragment_status = 0;
    p->aux_fb = 0;
    p->cycle = 0;
    p->record_index = 0;
    p->lifecycle = 0;
    p->fragment_lifecycle = 0;
    p->ta_hardware_buffer_id = 0;
    p->usc_flist_hardware_buffer_id = 0;
    p->parameter_buffer = 0;
    p->gpc_perf_state_map = 0;
    p->gpc_perf_state_map_low = 0;
    p->gpc_perf_state_control = 0;
    p->ta_timestamp_start = 0;
    p->ta_timestamp_end = 0;
    p->fragment_timestamp_start = 0;
    p->fragment_timestamp_end = 0;
    p->aux_fb_flags = AGXW_G18_AUX_FB_FLAGS;
    p->absolute_pointers = 0;
    p->bg_resource_prefix = 0;
    p->native_pm_bytes = 0;
    p->native_ta_registers = 0;
}

int agxw_g18_translate_render(const uint8_t *payload, size_t bytes,
                              const struct agxw_g17_attachment_list *vertex_attachments,
                              const struct agxw_g17_attachment_list *fragment_attachments,
                              const struct agxw_g17_translate_space *space,
                              uint64_t scratch_capacity_bytes, uint32_t scratch_capacity_chunks,
                              struct agxw_g18_application_render *out)
{
    struct agxw_g17_render_command cmd;
    struct agxw_g17_render_command depth_cmd;
    struct agxw_g17_render_parameters base;
    struct agxw_g17_translated_render translated;
    struct agxw_g18_native_target_layout target_check;
    struct agxw_g18_render_scratch_selection scratch;
    int has_scratch = 0;
    int msaa_uapi, depth16, multisample_render;
    uint64_t vdm_off, partitions;
    int rc;

    if (space == NULL || space->covers == NULL || out == NULL)
        return AGXW_G17_TRANSLATE_HEADER_TRUNCATED;

    rc = agxw_g17_parse_render_command(payload, bytes, &cmd);
    if (rc != 0)
        return rc;
    if (cmd.prior_vdm != 0 || cmd.prior_cdm != 0)
        return AGXW_G17_TRANSLATE_PRIOR_REFUSED;
    if ((cmd.flags & ~G18_ALLOWED_RENDER_FLAGS) != 0)
        return AGXW_G17_TRANSLATE_FLAGS_UNSUPPORTED;
    if (cmd.vertex_helper.binary != 0 || cmd.vertex_helper.config != 0 ||
        cmd.vertex_helper.data != 0 || cmd.fragment_helper.binary != 0 ||
        cmd.fragment_helper.config != 0 || cmd.fragment_helper.data != 0)
        return AGXW_G17_TRANSLATE_HELPER_PROGRAM;
    if (cmd.width < 1u || cmd.width > 16384u || cmd.height < 1u || cmd.height > 16384u)
        return AGXW_G17_TRANSLATE_DIMENSIONS;

    msaa_uapi = is_multisample_uapi(&cmd);
    if (cmd.layers < 1u || cmd.layers > 2048u ||
        (cmd.layers > 1u &&
         ((cmd.samples != 1u && !msaa_uapi) ||
          ((cmd.depth.base != 0 || cmd.stencil.base != 0) &&
           (cmd.zls_control & ZLS_DEPTH_FORMAT) != 0 &&
           (cmd.zls_control & ZLS_DEPTH_FORMAT) != UINT64_C(0x04000000)))))
        return AGXW_G17_TRANSLATE_LAYERS;

    if (!msaa_uapi) {
        if (cmd.samples != 1u)
            return AGXW_G17_TRANSLATE_SAMPLES;
        if (cmd.utile_width != 32u || cmd.utile_height != 32u)
            return AGXW_G17_TRANSLATE_UTILE_DIMENSIONS;
        if ((cmd.multisample_control & ~MULTISAMPLE_1X_MASK) != 0)
            return AGXW_G17_TRANSLATE_SAMPLES;
    }
    if (cmd.sampler_heap != 0 || cmd.sampler_count != 0)
        return AGXW_G17_TRANSLATE_SAMPLER_COUNT;
    if ((cmd.occlusion_query_base & 0xfu) != 0)
        return AGXW_G17_TRANSLATE_ADDRESS_ALIGNMENT;
    if ((cmd.zls_control & ZLS_STENCIL_TRANSFER) != 0 &&
        (cmd.stencil.base == 0 || (cmd.stencil.compression_base != 0 && cmd.layers == 1u)))
        return AGXW_G17_TRANSLATE_ZLS_FIELDS;
    if ((cmd.stencil_clear & ~(ISP_BGOBJVALS_BASE | 0xffu)) != 0)
        return AGXW_G17_TRANSLATE_ZLS_FIELDS;

    if (cmd.occlusion_query_base != 0) {
        const uint64_t qbytes = UINT64_C(32768) * 8u;
        if (cmd.occlusion_query_base > UINT64_MAX - qbytes ||
            !space->covers(space->context, cmd.occlusion_query_base, qbytes,
                           AGXW_G17_GPU_READ_WRITE))
            return AGXW_G17_TRANSLATE_ADDRESS_RANGE;
    }

    depth16 = (cmd.zls_control & ZLS_DEPTH_FORMAT) == UINT64_C(0x04000000);
    if (cmd.depth.base != 0 && depth16 && cmd.depth_clear > 0xffffu)
        return AGXW_G17_TRANSLATE_DEPTH_REFUSED | AGXW_G17_TRANSLATE_ZLS_FIELDS;

    depth_cmd = cmd;
    depth_cmd.zls_control &= ~ZLS_STENCIL_TRANSFER;
    depth_cmd.layers = 1u;
    rc = agxw_g17_validate_m5_reference_depth(&depth_cmd, space);
    if (rc != 0)
        return AGXW_G17_TRANSLATE_DEPTH_REFUSED | rc;

    if (cmd.layers > 1u) {
        rc = validate_layered_zls(&cmd.depth, cmd.width, cmd.height, depth16 ? 2u : 4u, cmd.samples,
                                  cmd.layers, space);
        if (rc != 0)
            return AGXW_G17_TRANSLATE_DEPTH_REFUSED | rc;
        rc = validate_layered_zls(&cmd.stencil, cmd.width, cmd.height, 1u, cmd.samples, cmd.layers,
                                  space);
        if (rc != 0)
            return AGXW_G17_TRANSLATE_DEPTH_REFUSED | rc;
    }
    if (cmd.samples > 1u && cmd.depth.base != 0) {
        uint64_t dbytes =
            uncompressed_plane_bytes(cmd.width, cmd.height, depth16 ? 2u : 4u, cmd.samples);
        if (dbytes == 0 || cmd.depth.base > UINT64_MAX - dbytes ||
            !space->covers(space->context, cmd.depth.base, dbytes, AGXW_G17_GPU_READ_WRITE))
            return AGXW_G17_TRANSLATE_ADDRESS_RANGE;
    }
    if (cmd.stencil.base != 0 && cmd.stencil.compression_base == 0) {
        uint64_t sbytes = uncompressed_plane_bytes(cmd.width, cmd.height, 1u, cmd.samples);
        if (sbytes == 0 || (cmd.stencil.base & 0x7fu) != 0 ||
            cmd.stencil.base > UINT64_MAX - sbytes ||
            !space->covers(space->context, cmd.stencil.base, sbytes, AGXW_G17_GPU_READ_WRITE))
            return AGXW_G17_TRANSLATE_ADDRESS_RANGE;
    }
    if (cmd.depth.base != 0 && (cmd.zls_control & ZLS_DEPTH_FORMAT) != 0 && !depth16)
        return AGXW_G17_TRANSLATE_DEPTH_REFUSED | AGXW_G17_TRANSLATE_ZLS_FIELDS;

    /* Optional G18 80-byte render resource suffix (DRM_ASAHI_RENDER_G18_RESOURCES). */
    memset(&scratch, 0, sizeof(scratch));
    if ((cmd.flags & AGXW_G17_TRANSLATE_RENDER_G18_RESOURCES) != 0) {
        struct agxw_g18_render_scratch_plan scratch_plan;
        uint32_t tile_bytes;
        if (cmd.samples != 1u || cmd.layers != 1u || cmd.utile_width != 32u ||
            cmd.utile_height != 32u)
            return AGXW_G17_TRANSLATE_REFERENCE_REFUSED;
        tile_bytes = 32u * 32u * (uint32_t)cmd.sample_size;
        if (agxw_g18_render_scratch_plan_from_uapi(cmd.g18_resources, tile_bytes,
                                                   AGXW_G18_RENDER_BLOCK_BYTES,
                                                   &scratch_plan) != 0 ||
            agxw_g18_render_scratch_select(&scratch_plan, scratch_capacity_bytes,
                                           scratch_capacity_chunks, &scratch) != 0)
            return AGXW_G17_TRANSLATE_REFERENCE_REFUSED;
        has_scratch = 1;
    }

    /* Strip G18-specific resource flag before handing to G18-capacity translator. */
    {
        struct agxw_g17_render_command xcmd = cmd;
        xcmd.flags &= ~AGXW_G17_TRANSLATE_RENDER_G18_RESOURCES;
        init_g18_application_base(&base);
        rc = agxw_g18_translate_render_command(&xcmd, vertex_attachments, fragment_attachments,
                                               space, &base, &translated);
        if (rc != 0)
            return rc;
    }

    if (cmd.vdm_base < COMPACT_BIAS || (cmd.vdm_base & 3u) != 0)
        return AGXW_G17_TRANSLATE_ADDRESS_RANGE;
    vdm_off = cmd.vdm_base - COMPACT_BIAS;
    if (vdm_off >= VDM_COMPACT_WINDOW)
        return AGXW_G17_TRANSLATE_ADDRESS_RANGE;

    memset(out, 0, sizeof(*out));
    out->parameters = translated.parameters;
    out->parameters.encoder = vdm_off;
    if (cmd.layers == 1u) {
        out->parameters.depth_stride = 0;
        out->parameters.depth_aux_stride = 0;
        out->parameters.stencil_stride = 0;
        out->parameters.stencil_aux_stride = 0;
    }
    if (out->parameters.stencil_aux_buffer != 0 && cmd.layers == 1u) {
        out->stencil_stripped = 1u;
        out->parameters.stencil_buffer = 0;
        out->parameters.stencil_aux_buffer = 0;
        out->parameters.stencil_stride = 0;
        out->parameters.stencil_aux_stride = 0;
        out->parameters.depth_flags &= ~ZLS_STENCIL_COMPRESSION;
        out->parameters.partial_depth_flags =
            out->parameters.depth_flags | (out->parameters.depth_buffer != 0 ? ZLS_DEPTH_TRANSFER : 0u);
        if (out->parameters.depth_buffer == 0)
            out->parameters.depth_dimensions = 0;
    }
    out->parameters.stencil_clear_value = cmd.stencil_clear & 0xffu;
    out->parameters.aux_fb_flags = AGXW_G18_AUX_FB_FLAGS | (uint64_t)(cmd.flags & RENDER_DBIAS_IS_INT);
    out->parameters.tile_config |= AGXW_G18_MAIN_TILE_FLAGS;

    /* G18 native tile sample sizes (40/56/72B for 1x; 48B for 2x/4x MRT) adjust tib_blocks. */
    if (agxw_g18_native_target_layout_layers(out->parameters.width, out->parameters.height,
                                             out->parameters.layers, 1u,
                                             out->parameters.utile_width,
                                             out->parameters.utile_height, &target_check) != 0)
        return AGXW_G17_TRANSLATE_DIMENSIONS;

    agxw_g18_default_controls(&out->parameters, &out->controls);
    multisample_render = msaa_uapi && agxw_g18_multisample(&out->parameters);
    partitions = (cmd.sample_size == 48u) ? 2u : 1u;
    out->controls.fragment_sample_control =
        multisample_render ? (((uint64_t)cmd.samples * partitions) << 16) : 0u;
    if (multisample_render && has_scratch)
        return AGXW_G17_TRANSLATE_REFERENCE_REFUSED;

    out->vdm_base = cmd.vdm_base;
    out->flags = cmd.flags;
    out->samples = multisample_render ? cmd.samples : 1u;
    out->has_scratch = (uint8_t)has_scratch;
    if (has_scratch)
        out->scratch = scratch;
    return AGXW_G17_TRANSLATE_OK;
}

void agxw_g18_application_build_inputs(struct agxw_g17_render_parameters *p,
                                       struct agxw_g18_render_controls *c,
                                       const struct agxw_g18_native_target_layout *native_plan,
                                       uint32_t context_id, uint32_t generation,
                                       uint64_t signals_base, uint64_t scheduler_record,
                                       uint64_t pb_state, uint64_t pm_scene, uint64_t pm_b8,
                                       uint32_t pb_slot, uint64_t uma_state,
                                       struct agxw_g18_render_command_inputs *out)
{
    uint64_t g = generation;
    uint32_t stamp = generation << 8;
    uint32_t submitted = generation * 2u;
    uint32_t tiles_x = (p->width + 31u) / 32u;
    uint32_t tiles_y = (p->height + 31u) / 32u;
    uint64_t raster_samples;

    memset(out, 0, sizeof(*out));
    p->lifecycle = g << 32;
    p->fragment_lifecycle = p->lifecycle;
    c->ta.work_key = (uint64_t)context_id << 8;
    c->fragment.work_key = c->ta.work_key;
    if (c->ta.resource_word == 0)
        c->ta.resource_word = UINT64_C(16) | (UINT64_C(6) << 16);
    if (c->fragment.resource_word == 0)
        c->fragment.resource_word = UINT64_C(16) | (UINT64_C(6) << 16);
    if (c->fragment_sample_control != 0)
        c->fragment.resource_word = AGXW_G18_MSAA4_FRAGMENT_WORD;

    if (native_plan != NULL) {
        uint64_t tpc_low = p->tpc - p->context_base;
        c->ta_cluster_tilemap =
            native_plan->slice_sizes[1] ? tpc_low + native_plan->slice_offsets[1] : 0u;
        c->ta_cluster_layermeta =
            native_plan->slice_sizes[2] ? tpc_low + native_plan->slice_offsets[2] : 0u;
        c->ta_cluster_meta[0] =
            native_plan->slice_sizes[4] ? tpc_low + native_plan->slice_offsets[4] : 0u;
        c->ta_cluster_meta[1] =
            native_plan->slice_sizes[5] ? tpc_low + native_plan->slice_offsets[5] : 0u;
        c->ta_cluster_meta[2] =
            native_plan->slice_sizes[6] ? tpc_low + native_plan->slice_offsets[6] : 0u;
        c->ta_cluster_meta[3] =
            native_plan->slice_sizes[7] ? tpc_low + native_plan->slice_offsets[7] : 0u;
        c->ta_cluster_control[0] = native_plan->cluster_control[0];
        c->ta_cluster_control[1] = native_plan->cluster_control[1];
        c->ta_cluster_control[2] = native_plan->cluster_control[2];
        (void)agxw_g18_merge_coefficient(p->width, &p->merge_upper_x_bits);
        (void)agxw_g18_merge_coefficient(p->height, &p->merge_upper_y_bits);
    }

    out->context_id = context_id;
    out->scheduler_record = scheduler_record;
    out->fragment.sequence = (uint64_t)(submitted - 2u);
    out->ta.sequence = (uint64_t)(submitted - 1u);
    out->fragment.pass = (uint8_t)generation;

    /* TA (qid 9) completion */
    out->ta.completion.stamp_addresses[0] = signals_base + 0x4000u + 9u * 4u;
    out->ta.completion.stamp_addresses[1] = signals_base + 0x8000u + 9u * 4u;
    out->ta.completion.stamp = stamp;
    out->ta.completion.queue_index = 9u;
    out->ta.completion.ordinal = 0u;
    out->ta.completion.has_wait = 0u;
    out->ta.completion.completion = (UINT64_C(1) << 40) | g;
    out->ta.completion.key = (uint64_t)submitted;

    /* 3D (qid 10) completion */
    out->fragment.completion.stamp_addresses[0] = signals_base + 0x4000u + 10u * 4u;
    out->fragment.completion.stamp_addresses[1] = signals_base + 0x8000u + 10u * 4u;
    out->fragment.completion.stamp = stamp;
    out->fragment.completion.queue_index = 10u;
    out->fragment.completion.ordinal = 0u;
    out->fragment.completion.has_wait = 1u;
    out->fragment.completion.completion = (UINT64_C(1) << 40) | g;
    out->fragment.completion.key = (uint64_t)(submitted - 1u);

    out->ta.linked_3d.queue_index = 10u;
    out->ta.linked_3d.stamp = stamp;
    out->ta.linked_3d.flag = 0u;
    out->ta.linked_3d.completion = out->fragment.completion.completion;

    out->ta.pb_slot = pb_slot;
    out->ta.pm_1d4 = 0u;
    out->ta.pb_state = pb_state;
    out->fragment.pm_state = pb_state;
    out->ta.pm_scene = pm_scene;
    out->fragment.pm_scene = pm_scene;
    out->ta.pm_b8 = pm_b8;
    out->fragment.pm_b8 = pm_b8;
    out->ta.uma_state = uma_state;
    out->fragment.uma_state = uma_state;

    out->ta.d11b8 = p->tpc;
    out->ta.d11d8 = native_plan ? native_plan->slice_sizes[0] : p->tpc_size;
    out->ta.d10f8 = p->deflake_1;
    out->ta.d08a4 = generation;
    out->ta.d11a4 = 1u;
    out->ta.d08b0 = signals_base + 0xc000u;
    out->ta.ta_timestamp_end = signals_base + 0xc008u;
    out->ta.d1428 = UINT64_C(0x7d4000);

    out->fragment.d08d8 = p->tilemap;
    out->fragment.d08f0 = p->multisample_control;
    out->fragment.d08f8 = 0u;
    out->fragment.d0900 = agxw_g18_sample_count(p);
    out->fragment.d0908 = agxw_g18_macro_size(p);
    out->fragment.d0910[0] = 0u;
    out->fragment.d0910[1] =
        (uint64_t)p->merge_upper_x_bits | ((uint64_t)p->merge_upper_y_bits << 32);
    out->fragment.d0930 = tiles_x * tiles_y;
    out->fragment.d08a4 = generation;
    out->fragment.dc98 = 1u;
    out->fragment.dc9c = 1u;
    out->fragment.d08b0[0] = signals_base + 0xc010u;
    out->fragment.d08b0[1] = signals_base + 0xc018u;
    out->fragment.dae0 = UINT64_C(0x934000);

    out->fragment.d04e0 = p->depth_bias_array;
    out->fragment.d04e8 = p->scissor_array;
    out->fragment.d04f0 = p->occlusion_query_base;
    out->fragment.d0518[18][0] = p->load_pipeline_bind;
    out->fragment.d0518[18][1] = p->load_pipeline;
    out->fragment.d0518[21][0] = p->partial_load_pipeline_bind;
    out->fragment.d0518[21][1] = p->partial_load_pipeline;
    out->fragment.d0518[22][0] = p->depth_flags;
    out->fragment.d0518[22][1] = UINT64_C(0x04040404);
    out->fragment.d0690 = p->depth_dimensions;
    out->fragment.d0698 = p->depth_buffer;
    out->fragment.d06a0[0] = p->depth_buffer;
    out->fragment.d06a0[1] = p->depth_buffer;
    out->fragment.d0728 = p->depth_aux_buffer;
    out->fragment.d08c5_flags[0] = 1u;
    out->fragment.d08c5_flags[1] = 1u;
    out->fragment.d08c5_flags[2] = agxw_g18_msaa4(p) ? 1u : 0u;
    out->fragment.d08c5_flags[3] = 0u;
    out->fragment.d0770[0] = c->fragment_sample_control;
    out->fragment.d0770[1] = p->aux_fb_flags;
    out->fragment.d0780[0] = (uint64_t)p->width | ((uint64_t)p->height << 32);
    out->fragment.d0780[1] = p->aux_fb_page_count;
    out->fragment.d0790[0] = p->store_pipeline_bind << 32;
    out->fragment.d0790[1] = p->store_pipeline;
    out->fragment.d07b0[0] = p->partial_store_pipeline_bind << 32;
    out->fragment.d07b0[1] = p->partial_store_pipeline;
    out->fragment.d07d8 = (uint64_t)p->depth_clear_value_bits | (UINT64_C(0x300) << 32);

    raster_samples = (uint64_t)p->utile_width * (uint64_t)p->utile_height *
                     (uint64_t)agxw_g18_sample_count(p);
    out->fragment.d04d0 =
        (raster_samples != 0) ? (uint32_t)((p->tib_blocks * 2048u) / raster_samples) : 0u;
}
