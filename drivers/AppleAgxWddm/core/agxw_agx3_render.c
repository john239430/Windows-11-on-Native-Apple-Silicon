/* SPDX-License-Identifier: MIT */
/* WDK-free C11 port of public Linux drivers/gpu/drm/asahi/m5/render_desc.rs,
 * render.rs and render_target.rs at e50ba38b24140fc0751b811ea093c8f843bcec76,
 * using the MIT option of their GPL-2.0-only OR MIT license (render.rs is
 * MIT). Register order, values and record offsets are the public Linux ones;
 * comments name the Rust function each block ports. */
#include "agxw_agx3_render.h"
#include <string.h>

#define TILE_WIDTH UINT64_C(32)
#define TILE_HEIGHT UINT64_C(32)
#define MACRO_TILES_X UINT64_C(4)
#define MACRO_TILES_Y UINT64_C(4)
#define REGION_ENTRY_SIZE UINT64_C(5)
#define G17P_USER_BASE UINT64_C(0x1000000000)
#define G17P_VDM_USER_WINDOW_SIZE (UINT64_C(1) << 39)
#define G17P_FRAGMENT_TAIL_SETUP_WORD UINT32_C(0xffffffff)
#define G17P_NEO_FRAGMENT_SHARED_RUNTIME_FLAG_0 UINT32_C(1)
#define G17P_NEO_FRAGMENT_SHARED_RUNTIME_FLAG_1 UINT32_C(1)
#define G17P_FRG_HWDSID_MODE UINT8_C(1)
#define FIRMWARE_BASE UINT64_C(0xfffffc0000000000)

_Static_assert(AGXW_G17_DESC_TA_REGISTER_COUNT == 73, "render_desc TA count");
_Static_assert(AGXW_G17_DESC_FRAGMENT_REGISTER_COUNT == 89, "render_desc 3D count");

/* ---- little-endian stores (records contain unaligned fields) ---- */

static void put_u8(uint8_t *raw, size_t offset, uint8_t value)
{
    raw[offset] = value;
}

static void put_u16(uint8_t *raw, size_t offset, uint16_t value)
{
    raw[offset] = (uint8_t)value;
    raw[offset + 1] = (uint8_t)(value >> 8);
}

static void put_u32(uint8_t *raw, size_t offset, uint32_t value)
{
    for (size_t i = 0; i < 4; i++)
        raw[offset + i] = (uint8_t)(value >> (8 * i));
}

static void put_u64(uint8_t *raw, size_t offset, uint64_t value)
{
    for (size_t i = 0; i < 8; i++)
        raw[offset + i] = (uint8_t)(value >> (8 * i));
}

static void reg(struct agxw_g17_register_write *out, size_t *index, uint32_t number,
                uint64_t value)
{
    out[*index].number = number;
    out[*index].value = value;
    *index += 1;
}

/* ---- render_desc.rs ---- */

void agxw_g17_source_rsrc8(struct agxw_g17_render_parameters *p)
{
    memset(p, 0, sizeof(*p));
    p->width = 64;
    p->height = 64;
    p->context_base = UINT64_C(0x0000001000000000);
    p->context_generation = 1;
    p->tilemap = UINT64_C(0x00000010001b0000);
    p->layermeta = UINT64_C(0x00000010001b5000);
    p->heapmeta = UINT64_C(0x00000010001b5000);
    p->tpc = UINT64_C(0x0000001000240000);
    p->tpc_size = 0x800;
    p->deflake_1 = UINT64_C(0x00000010000682a0);
    p->deflake_2 = UINT64_C(0x0000001000068020);
    p->deflake_3 = UINT64_C(0x0000001000068000);
    p->encoder = UINT64_C(0x0000001000018000);
    p->ta_status = UINT64_C(0x0000001000078000);
    p->fragment_status = UINT64_C(0x00000010001a8000);
    p->store_pipeline_bind = AGXW_G17_P_EOT_RESOURCE_SPEC;
    p->store_pipeline = AGXW_G17_P_SOURCE_EOT_PIPELINE;
    p->load_pipeline_bind = AGXW_G17_P_LOAD_RESOURCE_SPEC;
    p->load_pipeline = AGXW_G17_P_SOURCE_BG_PIPELINE;
    p->partial_store_pipeline_bind = 0;
    p->partial_store_pipeline = 0;
    p->partial_load_pipeline_bind = 0;
    p->partial_load_pipeline = 0;
    p->scissor_array = UINT64_C(0x00000100019a0000);
    p->depth_bias_array = UINT64_C(0x0000010001af8000);
    p->aux_fb = UINT64_C(0x0000010001aa8000);
    p->depth_clear_value_bits = UINT32_C(0x3f800000);
    p->merge_upper_x_bits = UINT32_C(0x3cddb3d9);
    p->merge_upper_y_bits = UINT32_C(0x3cddb3d9);
    p->layers = 1;
    p->utile_width = 32;
    p->utile_height = 32;
    p->utile_config = 0xa000;
    p->multisample_control = 0x88;
    p->ppp_control = 0x202;
    p->tib_blocks = 8;
    p->tile_config = 0x10280;
    p->aux_fb_flags = 0xc001;
    p->aux_fb_page_count = 0x100000;
    p->cycle = 0x178020;
    p->record_index = 0x80005;
    p->process_empty_tiles = 1;
    p->ta_timestamp_start = UINT64_C(0xfffffc2000024c68);
    p->ta_timestamp_end = 0;
    p->fragment_timestamp_start = UINT64_C(0xfffffc2000024c68);
    p->fragment_timestamp_end = UINT64_C(0xfffffc2000024c70);
    /* Every remaining field is zero / false in source_rsrc8(). */
}

struct geometry
{
    uint64_t tiles_x;
    uint64_t tiles_y;
    uint64_t size1;
    uint64_t size2;
    uint64_t size3;
    uint64_t x_blocks;
    uint64_t y_blocks;
    uint64_t screen;
    uint64_t pixels;
    uint64_t macro_size;
};

static uint64_t align_u64(uint64_t value, uint64_t alignment)
{
    return (value + alignment - 1) & ~(alignment - 1);
}

static int geometry(const struct agxw_g17_render_parameters *p, struct geometry *g)
{
    uint64_t width, height, tiles_x, tiles_y, utiles_per_tile_x, utiles_per_tile_y;
    uint64_t utiles_per_tile, mtile_x1, mtile_y1, mtile_x2, mtile_x3, mtile_y2, mtile_y3;
    uint64_t mtile_stride;
    uint8_t uw = p->utile_width, uh = p->utile_height;

    if (p->width == 0 || p->height == 0)
        return AGXW_G17_RENDER_ZERO_DIMENSIONS;
    if (p->layers == 0 || p->layers > 2048)
        return AGXW_G17_RENDER_LAYER_COUNT_OUT_OF_RANGE;
    width = p->width;
    height = p->height;
    tiles_x = (width + TILE_WIDTH - 1) / TILE_WIDTH;
    tiles_y = (height + TILE_HEIGHT - 1) / TILE_HEIGHT;
    if (!((uw == 32 && uh == 32) || (uw == 32 && uh == 16) || (uw == 16 && uh == 16)))
        return AGXW_G17_RENDER_UTILE_DIMENSIONS;
    utiles_per_tile_x = TILE_WIDTH / uw;
    utiles_per_tile_y = TILE_HEIGHT / uh;
    utiles_per_tile = utiles_per_tile_x * utiles_per_tile_y;
    mtile_x1 = align_u64((tiles_x + MACRO_TILES_X - 1) / MACRO_TILES_X, 4);
    mtile_y1 = align_u64((tiles_y + MACRO_TILES_Y - 1) / MACRO_TILES_Y, 4);
    mtile_x2 = 2 * mtile_x1;
    mtile_x3 = 3 * mtile_x1;
    mtile_y2 = 2 * mtile_y1;
    mtile_y3 = 3 * mtile_y1;
    mtile_stride = mtile_x1 * mtile_y1;
    g->tiles_x = tiles_x;
    g->tiles_y = tiles_y;
    g->size1 = (REGION_ENTRY_SIZE * mtile_stride * utiles_per_tile + 3) / 4;
    g->size2 = mtile_stride;
    g->size3 = 2 * mtile_stride * utiles_per_tile;
    g->x_blocks = mtile_x3 | (mtile_x2 << 9) | (mtile_x1 << 18);
    g->y_blocks = mtile_y3 | (mtile_y2 << 9) | (mtile_y1 << 18);
    g->screen = ((tiles_y - 1) << 12) | (tiles_x - 1);
    g->pixels = (width - 1) | ((height - 1) << 16);
    g->macro_size = (mtile_y1 * utiles_per_tile_y) | ((mtile_x1 * utiles_per_tile_x) << 16);
    return AGXW_G17_RENDER_OK;
}

static int ta_resource_offset(const struct agxw_g17_render_parameters *p, uint64_t address,
                              uint64_t *offset)
{
    if (address < p->context_base)
        return AGXW_G17_RENDER_ADDRESS_BEFORE_CONTEXT;
    *offset = address - p->context_base;
    return AGXW_G17_RENDER_OK;
}

static int ta_user_offset(uint64_t address, uint64_t *offset)
{
    if (address < G17P_USER_BASE || address - G17P_USER_BASE > UINT32_MAX)
        return AGXW_G17_RENDER_USER_ADDRESS_OUT_OF_RANGE;
    *offset = address - G17P_USER_BASE;
    return AGXW_G17_RENDER_OK;
}

static int vdm_user_offset(uint64_t address, uint64_t *offset)
{
    if (address < G17P_USER_BASE || address - G17P_USER_BASE >= G17P_VDM_USER_WINDOW_SIZE)
        return AGXW_G17_RENDER_VDM_ADDRESS_OUT_OF_RANGE;
    *offset = address - G17P_USER_BASE;
    return AGXW_G17_RENDER_OK;
}

static uint64_t render_work_key(uint32_t context_id, uint32_t command_buffer_state_word)
{
    return ((uint64_t)context_id << 8) | (uint64_t)(command_buffer_state_word & 0x3f);
}

static uint32_t descriptor_work_ordinal(uint64_t ordinal)
{
    return (uint32_t)ordinal + (uint32_t)(ordinal / 2);
}

static int desc_ta_registers_for_work_key(
    const struct agxw_g17_render_parameters *p, uint64_t work_key,
    struct agxw_g17_register_write out[AGXW_G17_DESC_TA_REGISTER_COUNT])
{
    struct geometry g;
    uint64_t tilemap, layermeta, heapmeta, tpc, deflake_1, deflake_2, deflake_3, encoder;
    uint64_t layer_mode;
    size_t i = 0;
    int e;

    if ((e = geometry(p, &g)) != 0 || (e = ta_resource_offset(p, p->tilemap, &tilemap)) != 0 ||
        (e = ta_resource_offset(p, p->layermeta, &layermeta)) != 0 ||
        (e = ta_resource_offset(p, p->heapmeta, &heapmeta)) != 0 ||
        (e = ta_resource_offset(p, p->tpc, &tpc)) != 0 ||
        (e = ta_user_offset(p->deflake_1, &deflake_1)) != 0 ||
        (e = ta_user_offset(p->deflake_2, &deflake_2)) != 0 ||
        (e = ta_user_offset(p->deflake_3, &deflake_3)) != 0)
        return e;
    if (p->absolute_pointers)
        encoder = p->encoder;
    else if ((e = vdm_user_offset(p->encoder, &encoder)) != 0)
        return e;
    layer_mode = 0x8000 | ((uint64_t)p->layers - 1);
    if (p->layers > 1)
        layer_mode |= 0x4000 | (p->process_empty_tiles ? 0x2000u : 0x1000u);

    reg(out, &i, 0x01748, 1);
    reg(out, &i, 0x10141, 0x200);
    reg(out, &i, 0x1c039, tilemap);
    reg(out, &i, 0x1c9c8, tilemap);
    reg(out, &i, 0x1c0a1, tpc);
    reg(out, &i, 0x1c031, heapmeta | UINT64_C(0x8000000000000000));
    reg(out, &i, 0x1c9c0, heapmeta | UINT64_C(0x8000000000000000));
    reg(out, &i, 0x1c051, UINT64_C(0x003a0012006b0003));
    reg(out, &i, 0x1c061, 1);
    reg(out, &i, 0x10149, p->utile_config);
    reg(out, &i, 0x10139, p->multisample_control);
    reg(out, &i, 0x10111, deflake_1);
    reg(out, &i, 0x1c9b0, deflake_1);
    reg(out, &i, 0x10119, deflake_2);
    reg(out, &i, 0x1c9b8, deflake_2);
    reg(out, &i, 0x1c958, 1);
    reg(out, &i, 0x1c950, deflake_3 | UINT64_C(0x0004000000000000));
    reg(out, &i, 0x1c930, 0);
    reg(out, &i, 0x1c880, encoder);
    reg(out, &i, 0x1c079, layermeta);
    reg(out, &i, 0x1c9d8, layermeta);
    reg(out, &i, 0x10151, 0);
    reg(out, &i, 0x1c199, 0);
    reg(out, &i, 0x1c1a1, 0);
    reg(out, &i, 0x1c1a9, 0);
    reg(out, &i, 0x1c1b1, 0);
    reg(out, &i, 0x1c1b9, 0);
    reg(out, &i, 0x1c8f8, 0x8860);
    reg(out, &i, 0x1c0b1, g.size1);
    reg(out, &i, 0x1c850, g.size1);
    reg(out, &i, 0x10131, 0x88);
    reg(out, &i, 0x10121, p->ppp_control);
    reg(out, &i, 0x10129, g.pixels);
    reg(out, &i, 0x101b9, g.screen);
    reg(out, &i, 0x1c069, g.x_blocks);
    reg(out, &i, 0x1c071, g.y_blocks);
    reg(out, &i, 0x1c081, g.size2);
    reg(out, &i, 0x1c0a9, g.size3);
    reg(out, &i, 0x10171, 0x100);
    reg(out, &i, 0x10169, layer_mode);
    reg(out, &i, 0x0a309, 0);
    reg(out, &i, 0x1c8e0, UINT64_MAX);
    reg(out, &i, 0x1c8e8, UINT64_MAX);
    reg(out, &i, 0x1c898, 0);
    reg(out, &i, 0x101e1, 0x1c);
    reg(out, &i, 0x1c9e8, layer_mode & 0x47ff);
    reg(out, &i, 0x1a099, 0);
    reg(out, &i, 0x1a0a1, 0);
    reg(out, &i, 0x1a069, 0);
    reg(out, &i, 0x1a071, 0);
    reg(out, &i, 0x1a0c9, 0);
    reg(out, &i, 0x1a0d1, 0);
    reg(out, &i, 0x101c9, 0);
    reg(out, &i, 0x0d471, 0);
    reg(out, &i, 0x1a0f1, 8);
    reg(out, &i, 0x10799, 0xff0000);
    reg(out, &i, 0x1c830, p->ta_hardware_buffer_id);
    reg(out, &i, 0x1ca30, p->cycle);
    reg(out, &i, 0x16c39, p->cycle);
    reg(out, &i, 0x1c910, p->record_index);
    reg(out, &i, 0x0a5a1,
        (p->native_ta_registers & 2) != 0 ? UINT64_C(0x000000fe00400020)
                                          : UINT64_C(0x0000006000400020));
    reg(out, &i, 0x0d419, UINT64_C(0x0000000200000001));
    reg(out, &i, 0x1ca10, p->lifecycle);
    reg(out, &i, 0x014a1, p->lifecycle);
    reg(out, &i, 0x0a349, p->lifecycle);
    reg(out, &i, 0x10209, work_key);
    reg(out, &i, 0x1c9f0, work_key);
    reg(out, &i, 0x14320, work_key);
    reg(out, &i, 0x14308, p->usc_flist_hardware_buffer_id);
    reg(out, &i, 0x14318, p->ta_status | 1);
    reg(out, &i, 0x01740, 1);
    reg(out, &i, 0x1c880, deflake_1);
    reg(out, &i, 0x1c898, 1);
    return i == AGXW_G17_DESC_TA_REGISTER_COUNT ? AGXW_G17_RENDER_OK
                                                : AGXW_G17_RENDER_SHARED_REGISTER_LAYOUT;
}

int agxw_g17_desc_build_ta_registers(
    const struct agxw_g17_render_parameters *p,
    struct agxw_g17_register_write out[AGXW_G17_DESC_TA_REGISTER_COUNT])
{
    return desc_ta_registers_for_work_key(p, render_work_key(1, 0), out);
}

static int desc_fragment_registers_for_work_key(
    const struct agxw_g17_render_parameters *p, uint64_t work_key,
    struct agxw_g17_register_write out[AGXW_G17_DESC_FRAGMENT_REGISTER_COUNT])
{
    struct geometry g;
    uint64_t tile_state;
    size_t i = 0;
    int e;

    if ((e = geometry(p, &g)) != 0)
        return e;
    tile_state = UINT64_C(0x3717f) | ((g.tiles_x - 1) << 44) | ((g.tiles_y - 1) << 53) |
                 UINT64_C(0x2000000000) | (p->layers > 1 ? UINT64_C(0x100000000) : 0) |
                 ((p->utile_config & 0xf000) << 28);

    reg(out, &i, 0x01739, 1);
    reg(out, &i, 0x10009, p->utile_config);
    reg(out, &i, 0x15379, p->store_pipeline_bind);
    reg(out, &i, 0x15381, p->store_pipeline);
    reg(out, &i, 0x15369, p->load_pipeline_bind);
    reg(out, &i, 0x15371, p->load_pipeline);
    reg(out, &i, 0x15131, p->merge_upper_x_bits);
    reg(out, &i, 0x15139, p->merge_upper_y_bits);
    reg(out, &i, 0x100a1, 0);
    reg(out, &i, 0x15069, 0);
    reg(out, &i, 0x15071, 0);
    reg(out, &i, 0x16058, 0);
    reg(out, &i, 0x10019, p->multisample_control);
    reg(out, &i, 0x100b1, g.macro_size);
    reg(out, &i, 0x16030, g.macro_size);
    reg(out, &i, 0x100d9, g.screen);
    reg(out, &i, 0x0a301, 0);
    reg(out, &i, 0x10791, 0xff0200);
    reg(out, &i, 0x16098, p->heapmeta);
    reg(out, &i, 0x15109, p->scissor_array);
    reg(out, &i, 0x15101, p->depth_bias_array);
    reg(out, &i, 0x15021, p->aux_fb_flags);
    reg(out, &i, 0x15211, ((uint64_t)p->height << 32) | (uint64_t)p->width);
    reg(out, &i, 0x15049, p->aux_fb_page_count);
    reg(out, &i, 0x10051, p->tib_blocks);
    reg(out, &i, 0x15321, p->depth_dimensions);
    reg(out, &i, 0x15301, p->depth_clear_value_bits);
    reg(out, &i, 0x15309, (uint64_t)(p->stencil_clear_value | 0x300u));
    reg(out, &i, 0x15311, p->occlusion_query_base);
    reg(out, &i, 0x15319, p->depth_flags);
    reg(out, &i, 0x15349, 0x04040404);
    reg(out, &i, 0x15351, 0);
    reg(out, &i, 0x15329, p->depth_buffer);
    reg(out, &i, 0x15331, p->depth_buffer);
    reg(out, &i, 0x15339, p->stencil_buffer);
    reg(out, &i, 0x15341, p->stencil_buffer);
    reg(out, &i, 0x15231, 0);
    reg(out, &i, 0x15221, 0);
    reg(out, &i, 0x15239, 0);
    reg(out, &i, 0x15229, 0);
    reg(out, &i, 0x15401, p->depth_stride);
    reg(out, &i, 0x15421, p->depth_stride);
    reg(out, &i, 0x15409, p->stencil_stride);
    reg(out, &i, 0x15429, p->stencil_stride);
    reg(out, &i, 0x153c1, p->depth_aux_buffer);
    reg(out, &i, 0x15411, p->depth_aux_stride);
    reg(out, &i, 0x153c9, p->depth_aux_buffer);
    reg(out, &i, 0x15431, p->depth_aux_stride);
    reg(out, &i, 0x153d1, p->stencil_aux_buffer);
    reg(out, &i, 0x15419, p->stencil_aux_stride);
    reg(out, &i, 0x153d9, p->stencil_aux_buffer);
    reg(out, &i, 0x15439, p->stencil_aux_stride);
    reg(out, &i, 0x16429, p->tilemap);
    reg(out, &i, 0x16060, p->layermeta);
    reg(out, &i, 0x16431, (4 * g.size1) << 24);
    reg(out, &i, 0x10039, p->tile_config);
    reg(out, &i, 0x16020, 0);
    reg(out, &i, 0x16451, 0);
    reg(out, &i, 0x15359, 0);
    reg(out, &i, 0x100b8, 0x8860);
    reg(out, &i, 0x16461, p->aux_fb);
    reg(out, &i, 0x16090, p->aux_fb);
    reg(out, &i, 0x101e9, 0x1c);
    reg(out, &i, 0x160a8, 0);
    reg(out, &i, 0x16068, tile_state);
    reg(out, &i, 0x1a0a9, 0);
    reg(out, &i, 0x1a0b1, 0);
    reg(out, &i, 0x1a079, 0);
    reg(out, &i, 0x1a081, 0);
    reg(out, &i, 0x1a0d9, 0);
    reg(out, &i, 0x1a0e1, 0);
    reg(out, &i, 0x101c1, 0);
    reg(out, &i, 0x0d469, 0);
    reg(out, &i, 0x1a0f9, 8);
    reg(out, &i, 0x0a5a9,
        (p->native_ta_registers & 8) != 0 ? UINT64_C(0x000000d500400020)
                                          : UINT64_C(0x0000006000400020));
    reg(out, &i, 0x0d429, UINT64_C(0x0000000200000001));
    reg(out, &i, 0x160e0, p->fragment_lifecycle);
    reg(out, &i, 0x01499, p->fragment_lifecycle);
    reg(out, &i, 0x0a341, p->fragment_lifecycle);
    reg(out, &i, 0x1c838, p->ta_hardware_buffer_id);
    reg(out, &i, 0x1ca28, p->cycle);
    reg(out, &i, 0x10211, work_key);
    reg(out, &i, 0x10420, work_key);
    reg(out, &i, 0x14048, p->usc_flist_hardware_buffer_id);
    reg(out, &i, 0x14080, p->fragment_status | 1);
    reg(out, &i, 0x01731, 1);
    reg(out, &i, 0x16020, 1);
    reg(out, &i, 0x16020, 0);
    reg(out, &i, 0x16068, 0x40000);
    return i == AGXW_G17_DESC_FRAGMENT_REGISTER_COUNT ? AGXW_G17_RENDER_OK
                                                      : AGXW_G17_RENDER_SHARED_REGISTER_LAYOUT;
}

int agxw_g17_desc_build_fragment_registers(
    const struct agxw_g17_render_parameters *p,
    struct agxw_g17_register_write out[AGXW_G17_DESC_FRAGMENT_REGISTER_COUNT])
{
    return desc_fragment_registers_for_work_key(p, render_work_key(1, 1), out);
}

void agxw_g17_desc_partial_store_registers(
    const struct agxw_g17_render_parameters *p,
    struct agxw_g17_register_write out[AGXW_G17_DESC_PARTIAL_STORE_REGISTER_COUNT])
{
    size_t i = 0;
    reg(out, &i, 0x15379, p->partial_store_pipeline_bind);
    reg(out, &i, 0x15381, p->partial_store_pipeline);
    reg(out, &i, 0x10039, p->tile_config);
    reg(out, &i, 0x15359, 0x20);
    reg(out, &i, 0x15331, p->depth_buffer);
    reg(out, &i, 0x153c9, p->depth_aux_buffer);
    reg(out, &i, 0x15341, p->stencil_buffer);
    reg(out, &i, 0x153d9, p->stencil_aux_buffer);
    reg(out, &i, 0x15421, p->depth_stride);
    reg(out, &i, 0x15431, p->depth_aux_stride);
    reg(out, &i, 0x15429, p->stencil_stride);
    reg(out, &i, 0x15439, p->stencil_aux_stride);
    reg(out, &i, 0x15221, 0);
    reg(out, &i, 0x15229, 0);
    reg(out, &i, 0x15319, p->partial_depth_flags);
    reg(out, &i, 0x15349, 0x04040404);
}

void agxw_g17_desc_partial_resume_registers(
    const struct agxw_g17_render_parameters *p,
    struct agxw_g17_register_write out[AGXW_G17_DESC_PARTIAL_RESUME_REGISTER_COUNT])
{
    size_t i = 0;
    reg(out, &i, 0x15379, p->partial_store_pipeline_bind);
    reg(out, &i, 0x15381, p->partial_store_pipeline);
    reg(out, &i, 0x15369, p->partial_load_pipeline_bind);
    reg(out, &i, 0x15371, p->partial_load_pipeline);
    reg(out, &i, 0x10039, p->tile_config & 0xffff);
    reg(out, &i, 0x15359, 0x20);
    reg(out, &i, 0x15331, p->depth_buffer);
    reg(out, &i, 0x153c9, p->depth_aux_buffer);
    reg(out, &i, 0x15341, p->stencil_buffer);
    reg(out, &i, 0x153d9, p->stencil_aux_buffer);
    reg(out, &i, 0x15421, p->depth_stride);
    reg(out, &i, 0x15431, p->depth_aux_stride);
    reg(out, &i, 0x15429, p->stencil_stride);
    reg(out, &i, 0x15439, p->stencil_aux_stride);
    reg(out, &i, 0x15221, 0);
    reg(out, &i, 0x15229, 0);
    reg(out, &i, 0x15309, (uint64_t)(p->stencil_clear_value | 0x300u));
    reg(out, &i, 0x15329, p->depth_buffer);
    reg(out, &i, 0x153c1, p->depth_aux_buffer);
    reg(out, &i, 0x15339, p->stencil_buffer);
    reg(out, &i, 0x153d1, p->stencil_aux_buffer);
    reg(out, &i, 0x15319, p->partial_depth_flags);
    reg(out, &i, 0x15349, 0x04040404);
}

void agxw_g17_desc_partial_load_registers(
    const struct agxw_g17_render_parameters *p,
    struct agxw_g17_register_write out[AGXW_G17_DESC_PARTIAL_LOAD_REGISTER_COUNT])
{
    size_t i = 0;
    reg(out, &i, 0x15369, p->partial_load_pipeline_bind);
    reg(out, &i, 0x15371, p->partial_load_pipeline);
    reg(out, &i, 0x10039, p->tile_config & 0xffff);
    reg(out, &i, 0x15309, (uint64_t)(p->stencil_clear_value | 0x300u));
    reg(out, &i, 0x15329, p->depth_buffer);
    reg(out, &i, 0x153c1, p->depth_aux_buffer);
    reg(out, &i, 0x15339, p->stencil_buffer);
    reg(out, &i, 0x153d1, p->stencil_aux_buffer);
    reg(out, &i, 0x15319, p->partial_depth_flags);
    reg(out, &i, 0x15349, 0x04040404);
}

static void encode_registers(uint8_t *raw, size_t offset,
                             const struct agxw_g17_register_write *registers, size_t count)
{
    for (size_t index = 0; index < count; index++)
    {
        size_t entry = offset + index * AGXW_G17_REGISTER_BYTES;
        put_u32(raw, entry, registers[index].number);
        put_u64(raw, entry + 4, registers[index].value);
    }
}

enum descriptor_kind
{
    DESCRIPTOR_TILING,
    DESCRIPTOR_FRAGMENT
};

static void write_common_descriptor(enum descriptor_kind kind,
                                    const struct agxw_g17_descriptor_objects *objects,
                                    const struct agxw_g17_descriptor_metadata *metadata,
                                    const struct agxw_g17_register_write *registers,
                                    size_t register_count, uint8_t *raw)
{
    uint32_t selector = kind == DESCRIPTOR_TILING ? 0u : 1u;
    size_t offset = kind == DESCRIPTOR_TILING ? 0x10u : 0x20u;
    size_t register_offset = kind == DESCRIPTOR_TILING ? 0x60u : 0xa0u;
    size_t pointer_gap = kind == DESCRIPTOR_TILING ? 8u : 0u;
    uint64_t addresses[4];

    addresses[0] = objects->record_a;
    addresses[1] = objects->shared;
    addresses[2] = objects->record_b;
    addresses[3] = objects->zero;
    put_u32(raw, 0, selector);
    put_u64(raw, 4, metadata->submit_sequence);
    put_u32(raw, 0x0c, metadata->context_id);
    for (size_t index = 0; index < 4; index++)
    {
        put_u64(raw, offset, addresses[index]);
        offset += 8;
        if (index == 0)
            offset += pointer_gap;
    }
    encode_registers(raw, register_offset, registers, register_count);
    if (kind == DESCRIPTOR_TILING)
    {
        put_u32(raw, 0x18, metadata->ta_hardware_buffer_id);
        put_u32(raw, 0x48, descriptor_work_ordinal(metadata->submission_ordinal));
    }
}

int agxw_g17_desc_build_ta_descriptor_base(
    const struct agxw_g17_render_parameters *p,
    const struct agxw_g17_descriptor_objects *objects,
    const struct agxw_g17_descriptor_metadata *metadata,
    const struct agxw_g17_register_write *registers, size_t register_count,
    uint8_t *raw, size_t raw_len)
{
    uint64_t deflake;
    uint32_t sampler_max;
    int e;

    if (raw_len < AGXW_G17_TA_DESCRIPTOR_SIZE)
        return AGXW_G17_RENDER_BUFFER_TOO_SMALL;
    if (register_count == 0 || register_count > (0x660 - 0x60) / AGXW_G17_REGISTER_BYTES)
        return AGXW_G17_RENDER_BUFFER_TOO_SMALL;
    memset(raw, 0, AGXW_G17_TA_DESCRIPTOR_SIZE);
    write_common_descriptor(DESCRIPTOR_TILING, objects, metadata, registers, register_count, raw);
    put_u16(raw, 0x38, (uint16_t)(AGXW_G17_DESC_TA_REGISTER_COUNT - 2));
    put_u16(raw, 0x3a, (uint16_t)AGXW_G17_DESC_TA_REGISTER_COUNT);
    put_u16(raw, 0x3c, (uint16_t)AGXW_G17_DESC_TA_REGISTER_COUNT);
    if ((e = ta_user_offset(p->deflake_1, &deflake)) != 0)
        return e;
    /* Rust `sampler_count + 1` panics at u32::MAX with overflow checks. */
    sampler_max = p->sampler_count == 0 ? 0u : p->sampler_count + 1u;
    put_u32(raw, 0x0768,
            ((uint32_t)(register_count * AGXW_G17_REGISTER_BYTES) << 16) |
                (uint32_t)register_count);
    put_u64(raw, 0x0780, p->tpc);
    put_u64(raw, 0x0788, p->tpc_size);
    put_u32(raw, 0x07d6, (uint32_t)deflake);
    put_u32(raw, 0x0876, UINT32_MAX);
    put_u64(raw, 0x087a, p->sampler_array);
    put_u32(raw, 0x0882, p->sampler_count);
    put_u32(raw, 0x0886, sampler_max);
    put_u32(raw, 0x0892, 1);
    put_u8(raw, 0x0932, 0x44);
    put_u8(raw, 0x093c, 1);
    put_u8(raw, 0x094d, p->context_generation);
    put_u64(raw, 0x08fe, p->ta_timestamp_start);
    put_u64(raw, 0x0906, p->ta_timestamp_end);
    put_u32(raw, 0x086e, (uint32_t)(p->lifecycle >> 32));
    put_u64(raw, 0x08ce, (uint64_t)(uint32_t)p->lifecycle);
    return AGXW_G17_RENDER_OK;
}

static void put_embedded_registers(uint8_t *raw, size_t header_offset, size_t program_offset,
                                   const struct agxw_g17_register_write *registers, size_t count)
{
    size_t bytes = count * AGXW_G17_REGISTER_BYTES;
    put_u32(raw, header_offset, ((uint32_t)bytes << 16) | (uint32_t)count);
    encode_registers(raw, program_offset, registers, count);
}

int agxw_g17_desc_build_fragment_descriptor_base(
    const struct agxw_g17_render_parameters *p,
    const struct agxw_g17_descriptor_objects *objects,
    const struct agxw_g17_descriptor_metadata *metadata,
    const struct agxw_g17_fragment_programs *programs,
    uint8_t *raw, size_t raw_len)
{
    struct geometry g;
    size_t register_count;
    int e;

    if (raw_len < AGXW_G17_FRAGMENT_DESCRIPTOR_SIZE)
        return AGXW_G17_RENDER_BUFFER_TOO_SMALL;
    if (programs->main_count == 0 ||
        programs->main_count > (0x6a0 - 0xa0) / AGXW_G17_REGISTER_BYTES ||
        programs->store_count > (0xec0 - 0x7c0) / AGXW_G17_REGISTER_BYTES ||
        programs->resume_count > (0x15e0 - 0xee0) / AGXW_G17_REGISTER_BYTES ||
        programs->load_count > (0x1d00 - 0x1600) / AGXW_G17_REGISTER_BYTES)
        return AGXW_G17_RENDER_BUFFER_TOO_SMALL;
    memset(raw, 0, AGXW_G17_FRAGMENT_DESCRIPTOR_SIZE);
    if ((e = geometry(p, &g)) != 0)
        return e;
    register_count = programs->main_count;
    write_common_descriptor(DESCRIPTOR_FRAGMENT, objects, metadata, programs->main,
                            register_count, raw);

    put_u64(raw, 0x40, p->tilemap);
    put_u64(raw, 0x48, p->multisample_control);
    put_u32(raw, 0x50, UINT32_C(1) << (p->utile_config & 3));
    put_u32(raw, 0x54, (uint32_t)g.macro_size);
    put_u32(raw, 0x68, p->merge_upper_x_bits);
    put_u32(raw, 0x6c, p->merge_upper_y_bits);
    put_u64(raw, 0x78, g.tiles_x * g.tiles_y);
    /* Rust `register_count - 3` panics below 3 with overflow checks. */
    put_u16(raw, 0x80, (uint16_t)(register_count - 3));
    put_u16(raw, 0x82, (uint16_t)(register_count - 2));
    put_u16(raw, 0x84, (uint16_t)(register_count - 2));
    put_u16(raw, 0x88, (uint16_t)register_count);
    put_u32(raw, 0x07a8,
            ((uint32_t)(register_count * AGXW_G17_REGISTER_BYTES) << 16) |
                (uint32_t)register_count);
    put_embedded_registers(raw, 0x0ec8, 0x07c0, programs->store, programs->store_count);
    put_embedded_registers(raw, 0x15e8, 0x0ee0, programs->resume, programs->resume_count);
    put_embedded_registers(raw, 0x1d08, 0x1600, programs->load, programs->load_count);

    put_u64(raw, 0x1d20, p->depth_bias_array);
    put_u64(raw, 0x1d30, p->scissor_array);
    put_u64(raw, 0x1d40, p->occlusion_query_base);
    put_u64(raw, 0x1e78, p->load_pipeline_bind);
    put_u64(raw, 0x1e80, p->load_pipeline);
    put_u64(raw, 0x1ea8, p->partial_load_pipeline_bind);
    put_u64(raw, 0x1eb0, p->partial_load_pipeline);
    put_u32(raw, 0x1ec0, 0x04040404);
    put_u64(raw, 0x1f38, p->tib_blocks);
    put_u64(raw, 0x1f40, p->aux_fb_flags);
    put_u32(raw, 0x1f48, p->width);
    put_u32(raw, 0x1f4c, p->height);
    put_u64(raw, 0x1f50, p->aux_fb_page_count);
    put_u64(raw, 0x1f58, p->tile_config);
    put_u32(raw, 0x1f78, (uint32_t)p->store_pipeline_bind);
    put_u64(raw, 0x1f7c, p->store_pipeline);
    put_u32(raw, 0x1f98, (uint32_t)p->partial_store_pipeline_bind);
    put_u64(raw, 0x1f9c, p->partial_store_pipeline);
    put_u32(raw, 0x1fa8, p->depth_clear_value_bits);
    put_u64(raw, 0x1fac, (p->tib_blocks << 33) | 0x300);
    put_u8(raw, 0x2100, 0);
    put_u32(raw, 0x2104, p->gpc_perf_state_control);
    put_u32(raw, 0x2108, (uint32_t)(p->fragment_lifecycle >> 32));
    put_u32(raw, 0x210c, p->gpc_perf_state_map_low);
    put_u32(raw, 0x2110, G17P_FRAGMENT_TAIL_SETUP_WORD);
    put_u32(raw, 0x2124, G17P_NEO_FRAGMENT_SHARED_RUNTIME_FLAG_0);
    put_u32(raw, 0x2128, G17P_NEO_FRAGMENT_SHARED_RUNTIME_FLAG_1);
    put_u64(raw, 0x2168, (uint64_t)(uint32_t)p->fragment_lifecycle);
    put_u64(raw, 0x2198, p->fragment_timestamp_start);
    put_u64(raw, 0x21a0, p->fragment_timestamp_end);
    put_u8(raw, 0x21cc, 0x53);
    put_u8(raw, 0x21d6, 1);
    put_u8(raw, 0x21e7, p->context_generation);
    put_u8(raw, 0x2208, 1);
    put_u8(raw, 0x220c, 1);
    put_u8(raw, 0x222d, G17P_FRG_HWDSID_MODE);
    return AGXW_G17_RENDER_OK;
}

/* ---- render.rs (M5) ---- */

int agxw_g17_parameter_buffer_metrics_record(uint64_t scene_metrics, uint64_t *record)
{
    uint64_t offset;
    if (scene_metrics < G17P_USER_BASE)
        return AGXW_G17_RENDER_OWNERSHIP_MISMATCH;
    offset = scene_metrics - G17P_USER_BASE;
    if (offset >= (UINT64_C(1) << 32) || (offset & 0x3f) != 0)
        return AGXW_G17_RENDER_OWNERSHIP_MISMATCH;
    *record = offset | 1;
    return AGXW_G17_RENDER_OK;
}

int agxw_g17_initial_parameter_buffer_descriptor(uint64_t page_list, uint32_t page_count,
                                                 uint32_t descriptor[4])
{
    uint64_t segment;
    if (page_list == 0 || page_list >= (UINT64_C(1) << 42) || (page_list & 0x7f) != 0 ||
        page_count == 0 || page_count >= (UINT32_C(1) << 22))
        return AGXW_G17_RENDER_OWNERSHIP_MISMATCH;
    segment = ((page_list + UINT64_C(0x7000000000)) & UINT64_C(0x7000000000)) >> 8;
    descriptor[0] = (uint32_t)(page_list >> 4) & ~UINT32_C(7);
    descriptor[1] = ((uint32_t)segment & UINT32_C(0xf0000000)) | page_count;
    descriptor[2] = 0;
    descriptor[3] = 0;
    return AGXW_G17_RENDER_OK;
}

static int firmware_range(uint64_t address, uint64_t size)
{
    return address >= FIRMWARE_BASE && (address & 0x3f) == 0 && address <= UINT64_MAX - size;
}

static int usc_state_valid(const struct agxw_g17_usc_state *state)
{
    return firmware_range(state->control, 0x80) && firmware_range(state->statistics, 0x40) &&
           state->required_bytes != 0 && state->required_bytes <= state->allocated_bytes &&
           (state->allocated_bytes & 0xfff) == 0;
}

int agxw_g17_apply_usc_submission_state(uint8_t *ta, size_t ta_len, uint8_t *fragment,
                                        size_t fragment_len,
                                        const struct agxw_g17_usc_state *ta_state,
                                        const struct agxw_g17_usc_state *fragment_state)
{
    if (ta_len < AGXW_G17_TA_DESCRIPTOR_SIZE || fragment_len < AGXW_G17_FRAGMENT_DESCRIPTOR_SIZE)
        return AGXW_G17_RENDER_BUFFER_TOO_SMALL;
    if (!usc_state_valid(ta_state) || !usc_state_valid(fragment_state))
        return AGXW_G17_RENDER_INVALID_USC_STATE;
    put_u64(ta, 0x934, ta_state->control);
    put_u64(ta, 0x93d, ta_state->required_bytes);
    put_u64(ta, 0x945, ta_state->statistics);
    put_u64(fragment, 0x21ce, fragment_state->control);
    put_u64(fragment, 0x21d7, fragment_state->required_bytes);
    put_u64(fragment, 0x21df, fragment_state->statistics);
    return AGXW_G17_RENDER_OK;
}

/* RegisterList<N> */
struct register_list
{
    struct agxw_g17_register_write *values;
    size_t count;
    size_t capacity;
};

static int list_push(struct register_list *list, uint32_t number, uint64_t value)
{
    if (list->count == list->capacity)
        return AGXW_G17_RENDER_SHARED_REGISTER_LAYOUT;
    list->values[list->count].number = number;
    list->values[list->count].value = value;
    list->count++;
    return AGXW_G17_RENDER_OK;
}

static int list_finish(const struct register_list *list)
{
    return list->count == list->capacity ? AGXW_G17_RENDER_OK
                                         : AGXW_G17_RENDER_SHARED_REGISTER_LAYOUT;
}

static int register_value(const struct agxw_g17_register_write *registers, size_t count,
                          uint32_t number, uint64_t *value)
{
    for (size_t i = 0; i < count; i++)
    {
        if (registers[i].number == number)
        {
            *value = registers[i].value;
            return AGXW_G17_RENDER_OK;
        }
    }
    return AGXW_G17_RENDER_SHARED_REGISTER_LAYOUT;
}

static uint64_t ptc_control(uint32_t maximum)
{
    uint32_t m = maximum == 0 ? 0x60u : maximum;
    return ((uint64_t)m << 32) | 0x400020;
}

static int m5_tile_state(const struct agxw_g17_render_parameters *p, uint64_t flags,
                         uint64_t *state)
{
    uint64_t tiles_x = ((uint64_t)p->width + 31) / 32;
    uint64_t tiles_y = ((uint64_t)p->height + 31) / 32;
    uint64_t geometry_mask =
        (UINT64_C(0xfffff) << 42) | (UINT64_C(0xf) << 38) | (UINT64_C(1) << 32);
    if (tiles_x < 1 || tiles_x > 1024 || tiles_y < 1 || tiles_y > 1024)
        return AGXW_G17_RENDER_TILE_COUNT_OUT_OF_RANGE;
    if ((flags & geometry_mask) != 0)
        return AGXW_G17_RENDER_OVERLAPPING_TILE_FLAGS;
    *state = flags | ((tiles_x - 1) << 42) | ((tiles_y - 1) << 52) |
             ((p->utile_config & 0xf000) << 26) | (p->layers > 1 ? (UINT64_C(1) << 32) : 0);
    return AGXW_G17_RENDER_OK;
}

static uint64_t tile_blocks(uint32_t pixels)
{
    uint64_t tiles = ((uint64_t)pixels + 31) / 32;
    uint64_t first = (((tiles + 3) / 4) + 3) & ~UINT64_C(3);
    return (3 * first) | ((2 * first) << 10) | (first << 20);
}

/* `id as i32 as i64 as u64`: sign-extend bit 31 without implementation-
 * defined signed conversion. */
static uint64_t sign_extend_u32(uint32_t value)
{
    return (uint64_t)value | ((value & UINT32_C(0x80000000)) != 0 ? UINT64_C(0xffffffff00000000)
                                                                   : 0);
}

int agxw_g17_build_ta_registers(const struct agxw_g17_render_parameters *p,
                                const struct agxw_g17_render_controls *controls,
                                struct agxw_g17_register_write out[AGXW_G17_TA_REGISTER_COUNT])
{
    struct agxw_g17_render_parameters common_parameters = *p;
    struct agxw_g17_register_write common[AGXW_G17_DESC_TA_REGISTER_COUNT];
    struct register_list list;
    uint64_t unused, source;
    int e;

    const int g17p = controls->g17p_regs != 0u;
    const uint64_t topo_term = controls->num_clusters > 4u ? UINT64_C(0x9c) : 0u;

    common_parameters.layermeta = p->layermeta != 0u ? p->layermeta : p->heapmeta;
    if ((e = agxw_g17_desc_build_ta_registers(&common_parameters, common)) != 0)
        return e;
    if ((controls->ta_dispatch_control & 1) != 0)
        return AGXW_G17_RENDER_DISPATCH_BIT_ALREADY_SET;
    if ((e = m5_tile_state(p, controls->fragment_tile_flags, &unused)) != 0)
        return e;
    list.values = out;
    list.count = 0;
    list.capacity = g17p ? AGXW_G17_G17P_TA_REGISTER_COUNT : AGXW_G17_TA_REGISTER_COUNT;
    for (size_t index = 0; index < AGXW_G17_DESC_TA_REGISTER_COUNT; index++)
    {
        struct agxw_g17_register_write r = common[index];
        switch (r.number)
        {
        case 0x0a309:
        case 0x0a5a1:
        case 0x0d419:
            continue;
        case 0x1c8f8:
            if ((e = list_push(&list, 0x0d499, controls->ta.resource_flags)) != 0 ||
                (e = list_push(&list, 0x0d419, controls->ta.resource_control)) != 0 ||
                (e = list_push(&list, 0x0a5a1, ptc_control(controls->ta.ptc_max))) != 0)
                return e;
            r.value = controls->ta_tile_control | topo_term;
            break;
        case 0x10171:
            if (!g17p)
            {
                static const uint32_t pairs[3][2] = {
                    {0x1ca50, 0x101b9}, {0x1ca58, 0x10149}, {0x1ca60, 0x10141}};
                for (size_t k = 0; k < 3; k++)
                {
                    if ((e = register_value(common, AGXW_G17_DESC_TA_REGISTER_COUNT, pairs[k][1],
                                            &source)) != 0 ||
                        (e = list_push(&list, pairs[k][0], source)) != 0)
                        return e;
                }
                if ((e = list_push(&list, 0x1ca70, tile_blocks(p->width))) != 0 ||
                    (e = list_push(&list, 0x1ca78, tile_blocks(p->height))) != 0 ||
                    (e = register_value(common, AGXW_G17_DESC_TA_REGISTER_COUNT, 0x1c081,
                                        &source)) != 0 ||
                    (e = list_push(&list, 0x1ca68, source)) != 0)
                    return e;
            }
            break;
        case 0x1c069:
            if (!g17p)
                r.value = tile_blocks(p->width);
            break;
        case 0x1c071:
            if (!g17p)
                r.value = tile_blocks(p->height);
            break;
        case 0x1c898:
            if (r.value > 1)
                return AGXW_G17_RENDER_SHARED_REGISTER_LAYOUT;
            if (!g17p)
                r.value |= controls->ta_dispatch_control;
            break;
        case 0x10799:
            if ((e = list_push(&list, 0x1a149, 0)) != 0)
                return e;
            break;
        case 0x10209:
            if ((e = list_push(&list, 0x0a739, 0)) != 0)
                return e;
            r.value = controls->ta.work_key;
            break;
        case 0x1c9f0:
        case 0x14320:
            r.value = controls->ta.work_key;
            break;
        case 0x14308:
            r.value = sign_extend_u32(p->usc_flist_hardware_buffer_id);
            break;
        default:
            break;
        }
        if ((e = list_push(&list, r.number, r.value)) != 0)
            return e;
        if (r.number == 0x01740 && (e = list_push(&list, 0x0a739, 0)) != 0)
            return e;
    }
    return list_finish(&list);
}

int agxw_g17_build_fragment_registers(
    const struct agxw_g17_render_parameters *p, const struct agxw_g17_render_controls *controls,
    struct agxw_g17_register_write out[AGXW_G17_FRAGMENT_REGISTER_COUNT])
{
    struct agxw_g17_render_parameters common_parameters = *p;
    struct agxw_g17_register_write common[AGXW_G17_DESC_FRAGMENT_REGISTER_COUNT];
    struct register_list list;
    uint64_t geometry_bits;
    unsigned dispatch_writes = 0, tile_writes = 0;
    const int g17p = controls->g17p_regs != 0u;
    const uint64_t topo_term = controls->num_clusters > 4u ? UINT64_C(0x9c) : 0u;
    int e;

    common_parameters.layermeta = p->layermeta != 0u ? p->layermeta : p->heapmeta;
    if ((e = agxw_g17_desc_build_fragment_registers(&common_parameters, common)) != 0)
        return e;
    if ((e = m5_tile_state(p, controls->fragment_tile_flags, &geometry_bits)) != 0)
        return e;
    list.values = out;
    list.count = 0;
    list.capacity = AGXW_G17_FRAGMENT_REGISTER_COUNT;
    for (size_t index = 0; index < AGXW_G17_DESC_FRAGMENT_REGISTER_COUNT; index++)
    {
        struct agxw_g17_register_write r = common[index];
        int skip = 0;
        switch (r.number)
        {
        case 0x0a301:
        case 0x160a8:
        case 0x0a5a9:
        case 0x0d429:
            skip = 1;
            break;
        case 0x15109:
        case 0x15101:
            if (!g17p)
                skip = 1;
            break;
        case 0x100b1:
            if (!g17p)
                r.number = 0x16469;
            break;
        case 0x100d9:
            if (!g17p)
                r.number = 0x16471;
            break;
        case 0x100b8:
            if (!g17p)
                r.number = 0x16138;
            r.value |= topo_term;
            break;
        case 0x10791:
            if (!g17p)
                r.value = controls->fragment_raster_control;
            break;
        case 0x15321:
            if ((e = list_push(&list, 0x0d491, controls->fragment.resource_flags)) != 0 ||
                (e = list_push(&list, 0x0d429, controls->fragment.resource_control)) != 0 ||
                (e = list_push(&list, 0x0a5a9, ptc_control(controls->fragment.ptc_max))) != 0)
                return e;
            break;
        case 0x16068:
            tile_writes++;
            if (tile_writes == 1 && !g17p)
                r.value = geometry_bits;
            break;
        case 0x16020:
            dispatch_writes++;
            if (dispatch_writes == 3)
            {
                if (r.value != 0)
                    return AGXW_G17_RENDER_SHARED_REGISTER_LAYOUT;
                skip = 1;
            }
            break;
        case 0x160e0:
            if ((e = list_push(&list, 0x1a151, 0)) != 0)
                return e;
            break;
        case 0x10211:
            if ((e = list_push(&list, 0x0a741, 0)) != 0)
                return e;
            r.value = controls->fragment.work_key;
            break;
        case 0x10420:
            r.value = controls->fragment.work_key;
            break;
        case 0x14048:
            r.value = sign_extend_u32(p->usc_flist_hardware_buffer_id);
            break;
        default:
            break;
        }
        if (skip)
            continue;
        if ((e = list_push(&list, r.number, r.value)) != 0)
            return e;
        if (!g17p && r.number == 0x15381 &&
            ((e = list_push(&list, 0x153b1, controls->store_pipeline_2_bind)) != 0 ||
             (e = list_push(&list, 0x153b9, controls->store_pipeline_2)) != 0))
            return e;
        if (r.number == 0x01731 && (e = list_push(&list, 0x0a741, 0)) != 0)
            return e;
    }
    if (dispatch_writes != 3 || tile_writes != 2)
        return AGXW_G17_RENDER_SHARED_REGISTER_LAYOUT;
    return list_finish(&list);
}

static int partial_registers(const struct agxw_g17_register_write *common, size_t count,
                             uint32_t insert_after,
                             const struct agxw_g17_render_controls *controls,
                             struct agxw_g17_register_write *out, size_t capacity)
{
    const int g17p = controls->g17p_regs != 0u;
    struct register_list list;
    int e;

    list.values = out;
    list.count = 0;
    list.capacity = g17p ? (capacity - 2u) : capacity;
    for (size_t i = 0; i < count; i++)
    {
        uint64_t bits = common[i].number == 0x10039 ? controls->partial_tile_flags : 0;
        if ((e = list_push(&list, common[i].number, common[i].value | bits)) != 0)
            return e;
        if (!g17p && common[i].number == insert_after &&
            ((e = list_push(&list, 0x153b1, controls->partial_store_pipeline_2_bind)) != 0 ||
             (e = list_push(&list, 0x153b9, controls->partial_store_pipeline_2)) != 0))
            return e;
    }
    return list_finish(&list);
}

int agxw_g17_build_partial_store_registers(
    const struct agxw_g17_render_parameters *p, const struct agxw_g17_render_controls *controls,
    struct agxw_g17_register_write out[AGXW_G17_PARTIAL_STORE_REGISTER_COUNT])
{
    struct agxw_g17_register_write common[AGXW_G17_DESC_PARTIAL_STORE_REGISTER_COUNT];
    agxw_g17_desc_partial_store_registers(p, common);
    return partial_registers(common, AGXW_G17_DESC_PARTIAL_STORE_REGISTER_COUNT, 0x15381,
                             controls, out, AGXW_G17_PARTIAL_STORE_REGISTER_COUNT);
}

int agxw_g17_build_partial_resume_registers(
    const struct agxw_g17_render_parameters *p, const struct agxw_g17_render_controls *controls,
    struct agxw_g17_register_write out[AGXW_G17_PARTIAL_RESUME_REGISTER_COUNT])
{
    struct agxw_g17_register_write common[AGXW_G17_DESC_PARTIAL_RESUME_REGISTER_COUNT];
    agxw_g17_desc_partial_resume_registers(p, common);
    return partial_registers(common, AGXW_G17_DESC_PARTIAL_RESUME_REGISTER_COUNT, 0x15381,
                             controls, out, AGXW_G17_PARTIAL_RESUME_REGISTER_COUNT);
}

int agxw_g17_build_partial_load_registers(
    const struct agxw_g17_render_parameters *p, const struct agxw_g17_render_controls *controls,
    struct agxw_g17_register_write out[AGXW_G17_PARTIAL_LOAD_REGISTER_COUNT])
{
    struct agxw_g17_register_write common[AGXW_G17_DESC_PARTIAL_LOAD_REGISTER_COUNT];
    agxw_g17_desc_partial_load_registers(p, common);
    return partial_registers(common, AGXW_G17_DESC_PARTIAL_LOAD_REGISTER_COUNT, 0x15309,
                             controls, out, AGXW_G17_PARTIAL_LOAD_REGISTER_COUNT);
}

static int work_key(const struct agxw_g17_render_parameters *p,
                    const struct agxw_g17_descriptor_metadata *metadata, uint64_t *key)
{
    uint64_t ordinal = metadata->submission_ordinal;
    if (metadata->context_id == 0 || metadata->context_id > 255)
        return AGXW_G17_RENDER_INVALID_CONTEXT;
    if (metadata->ta_hardware_buffer_id != p->ta_hardware_buffer_id)
        return AGXW_G17_RENDER_OWNERSHIP_MISMATCH;
    if (ordinal / 2 > UINT64_MAX - ordinal)
        return AGXW_G17_RENDER_ARITHMETIC_OVERFLOW;
    *key = ((uint64_t)metadata->context_id << 8) |
           (uint64_t)(metadata->command_buffer_state_word & 0x3f);
    return AGXW_G17_RENDER_OK;
}

static int alias_offset(uint64_t alias, uint64_t offset, uint64_t *address)
{
    if (offset > UINT64_MAX - alias)
        return AGXW_G17_RENDER_ARITHMETIC_OVERFLOW;
    *address = alias + offset;
    return AGXW_G17_RENDER_OK;
}

int agxw_g17_build_ta_descriptor_base(const struct agxw_g17_render_parameters *p,
                                      const struct agxw_g17_render_controls *controls,
                                      const struct agxw_g17_descriptor_objects *objects,
                                      const struct agxw_g17_descriptor_metadata *metadata,
                                      uint64_t low_alias, uint8_t *raw, size_t raw_len)
{
    struct agxw_g17_render_controls c = *controls;
    struct agxw_g17_register_write registers[AGXW_G17_TA_REGISTER_COUNT];
    const size_t reg_count =
        c.g17p_regs != 0u ? AGXW_G17_G17P_TA_REGISTER_COUNT : AGXW_G17_TA_REGISTER_COUNT;
    uint64_t program, unused;
    int e;

    if ((e = work_key(p, metadata, &c.ta.work_key)) != 0 ||
        (e = alias_offset(low_alias, 0x60, &program)) != 0 ||
        (e = alias_offset(low_alias, AGXW_G17_TA_DESCRIPTOR_SIZE, &unused)) != 0 ||
        (e = agxw_g17_build_ta_registers(p, &c, registers)) != 0 ||
        (e = agxw_g17_desc_build_ta_descriptor_base(p, objects, metadata, registers,
                                                    reg_count, raw, raw_len)) != 0)
        return e;
    put_u16(raw, 0x38, (uint16_t)(reg_count - 3));
    put_u16(raw, 0x3a, (uint16_t)reg_count);
    put_u16(raw, 0x3c, (uint16_t)reg_count);
    put_u64(raw, 0x760, program);
    return AGXW_G17_RENDER_OK;
}

int agxw_g17_build_fragment_descriptor_base(const struct agxw_g17_render_parameters *p,
                                            const struct agxw_g17_render_controls *controls,
                                            const struct agxw_g17_descriptor_objects *objects,
                                            const struct agxw_g17_descriptor_metadata *metadata,
                                            uint64_t low_alias, uint8_t *raw, size_t raw_len)
{
    static const uint32_t pointers[4][2] = {
        {0x7a0, 0xa0}, {0xec0, 0x7c0}, {0x15e0, 0xee0}, {0x1d00, 0x1600}};
    struct agxw_g17_render_controls c = *controls;
    struct agxw_g17_render_parameters store_p = *p;
    struct agxw_g17_render_parameters load_p = *p;
    struct agxw_g17_register_write main_program[AGXW_G17_FRAGMENT_REGISTER_COUNT];
    struct agxw_g17_register_write store[AGXW_G17_PARTIAL_STORE_REGISTER_COUNT];
    struct agxw_g17_register_write resume[AGXW_G17_PARTIAL_RESUME_REGISTER_COUNT];
    struct agxw_g17_register_write load[AGXW_G17_PARTIAL_LOAD_REGISTER_COUNT];
    struct agxw_g17_fragment_programs programs;
    uint64_t unused, address;
    int e;

    /* On the first partial render (PARTIAL_STORE), preserve loadOp from
     * depth_flags (never force z_load/s_load on an uninitialized buffer) and
     * only force z_store/s_store. PARTIAL_RESUME forces both load and store
     * (p->partial_depth_flags). The final PARTIAL_LOAD forces z_load/s_load
     * and preserves storeOp from depth_flags. When no Z/S plane is attached,
     * all three match p->partial_depth_flags (0). */
    if (p->depth_buffer != 0u || p->stencil_buffer != 0u)
    {
        store_p.partial_depth_flags =
            p->depth_flags | (p->depth_buffer != 0u ? (UINT64_C(1) << 19) : 0u) |
            (p->stencil_buffer != 0u ? (UINT64_C(1) << 18) : 0u);
        /* Linux g17/fw/render.rs:1085-1091: partial store forces empty tiles
         * when either stored ZLS address (depth or stencil) exists. */
        store_p.tile_config |= UINT64_C(0x10000);
        load_p.partial_depth_flags =
            p->depth_flags | (p->depth_buffer != 0u ? (UINT64_C(1) << 15) : 0u) |
            (p->stencil_buffer != 0u ? (UINT64_C(1) << 14) : 0u);
    }

    if ((e = work_key(p, metadata, &c.fragment.work_key)) != 0 ||
        (e = alias_offset(low_alias, AGXW_G17_FRAGMENT_DESCRIPTOR_SIZE, &unused)) != 0 ||
        (e = agxw_g17_build_fragment_registers(p, &c, main_program)) != 0 ||
        (e = agxw_g17_build_partial_store_registers(&store_p, &c, store)) != 0 ||
        (e = agxw_g17_build_partial_resume_registers(p, &c, resume)) != 0 ||
        (e = agxw_g17_build_partial_load_registers(&load_p, &c, load)) != 0)
        return e;
    const int g17p = c.g17p_regs != 0u;
    const size_t store_count = g17p ? AGXW_G17_G17P_PARTIAL_STORE_REGISTER_COUNT
                                    : AGXW_G17_PARTIAL_STORE_REGISTER_COUNT;
    const size_t resume_count = g17p ? AGXW_G17_G17P_PARTIAL_RESUME_REGISTER_COUNT
                                     : AGXW_G17_PARTIAL_RESUME_REGISTER_COUNT;
    const size_t load_count = g17p ? AGXW_G17_G17P_PARTIAL_LOAD_REGISTER_COUNT
                                   : AGXW_G17_PARTIAL_LOAD_REGISTER_COUNT;
    /* Linux g17/fw/render.rs:1012-1014: partial load must process empty tiles
     * so the main end-of-tile program resolves tiles drawn in earlier segments. */
    for (size_t i = 0; i < load_count; i++)
    {
        if (load[i].number == 0x10039u)
            load[i].value |= UINT64_C(0x10000);
    }
    programs.main = main_program;
    programs.main_count = AGXW_G17_FRAGMENT_REGISTER_COUNT;
    programs.store = store;
    programs.store_count = store_count;
    programs.resume = resume;
    programs.resume_count = resume_count;
    programs.load = load;
    programs.load_count = load_count;
    if ((e = agxw_g17_desc_build_fragment_descriptor_base(p, objects, metadata, &programs, raw,
                                                          raw_len)) != 0)
        return e;
    put_u32(raw, 0x50, 1);
    put_u32(raw, 0x90, 1);
    put_u16(raw, 0x80, (uint16_t)(AGXW_G17_FRAGMENT_REGISTER_COUNT - 3));
    put_u16(raw, 0x82, (uint16_t)(AGXW_G17_FRAGMENT_REGISTER_COUNT - 1));
    put_u16(raw, 0x84, (uint16_t)(AGXW_G17_FRAGMENT_REGISTER_COUNT - 1));
    put_u16(raw, 0x88, (uint16_t)AGXW_G17_FRAGMENT_REGISTER_COUNT);
    for (size_t i = 0; i < 4; i++)
    {
        if ((e = alias_offset(low_alias, pointers[i][1], &address)) != 0)
            return e;
        put_u64(raw, pointers[i][0], address);
    }
    return AGXW_G17_RENDER_OK;
}

/* ---- render_target.rs ---- */

static int checked_add(uint64_t a, uint64_t b, uint64_t *r)
{
    if (b > UINT64_MAX - a)
        return 0;
    *r = a + b;
    return 1;
}

static int checked_mul(uint64_t a, uint64_t b, uint64_t *r)
{
    if (a != 0 && b > UINT64_MAX / a)
        return 0;
    *r = a * b;
    return 1;
}

static int checked_align(uint64_t value, uint64_t alignment, uint64_t *r)
{
    if (!checked_add(value, alignment - 1, r))
        return 0;
    *r &= ~(alignment - 1);
    return 1;
}

int agxw_g17_render_target_layout(uint32_t width, uint32_t height, uint16_t layers,
                                  uint8_t utile_width, uint8_t utile_height, uint32_t clusters,
                                  struct agxw_g17_target_layout *layout)
{
    uint64_t tiles_x, tiles_y, ax, ay, per_mtile, utiles, t, tilemap_bytes;
    uint64_t layermeta_offset, layermeta_bytes, heapmeta_offset, heapmeta_bytes;
    uint64_t target_bytes, tpc_bytes;

    if (width < 1 || width > 16384 || height < 1 || height > 16384 || layers < 1 ||
        layers > 2048 || clusters == 0 ||
        !((utile_width == 32 && utile_height == 32) || (utile_width == 32 && utile_height == 16) ||
          (utile_width == 16 && utile_height == 16)))
        return AGXW_G17_RENDER_TARGET_REFUSED;
    tiles_x = ((uint64_t)width + 31) / 32;
    tiles_y = ((uint64_t)height + 31) / 32;
    if (!checked_align((tiles_x + 3) / 4, 4, &ax) || !checked_align((tiles_y + 3) / 4, 4, &ay) ||
        !checked_mul(ax, ay, &per_mtile))
        return AGXW_G17_RENDER_TARGET_REFUSED;
    utiles = (uint64_t)(32 / utile_width) * (uint64_t)(32 / utile_height);
    if (!checked_mul(5, per_mtile, &t) || !checked_mul(t, utiles, &t) ||
        !checked_align(t, 4, &t) || !checked_mul(t, 16, &t) ||
        !checked_mul(t, layers, &tilemap_bytes) ||
        !checked_align(tilemap_bytes, 0x1000, &layermeta_offset))
        return AGXW_G17_RENDER_TARGET_REFUSED;
    layermeta_bytes = layers > 1 ? 0x100u : 0u;
    heapmeta_bytes = 0x200u;
    if (!checked_add(layermeta_offset, layermeta_bytes, &heapmeta_offset) ||
        !checked_add(heapmeta_offset, heapmeta_bytes, &t) ||
        !checked_align(t, AGXW_G17_TARGET_PAGE_BYTES, &target_bytes))
        return AGXW_G17_RENDER_TARGET_REFUSED;
    if (!checked_mul(8, per_mtile, &t) || !checked_mul(t, utiles, &t) ||
        !checked_mul(t, 16, &t) || !checked_mul(t, layers, &t) || !checked_mul(t, clusters, &t) ||
        !checked_align(t, AGXW_G17_TARGET_PAGE_BYTES, &tpc_bytes))
        return AGXW_G17_RENDER_TARGET_REFUSED;
    layout->tilemap_bytes = tilemap_bytes;
    layout->layermeta_offset = layermeta_offset;
    layout->heapmeta_offset = heapmeta_offset;
    layout->heapmeta_bytes = heapmeta_bytes;
    layout->target_bytes = target_bytes;
    layout->tpc_bytes = tpc_bytes;
    return AGXW_G17_RENDER_OK;
}

/* render_target.rs names this half_float_bits; it returns binary32 bits of
 * an integer 1..=16384. */
static uint32_t half_float_bits(uint32_t value)
{
    uint32_t highest = 31;
    while ((value >> highest) == 0)
        highest--;
    return ((highest + 126) << 23) | ((value << (23 - highest)) & 0x7fffff);
}

void agxw_g17_context_store_offsets(uint32_t clusters, uint32_t *aux_off,
                                    uint32_t *stream_off, uint32_t *extent)
{
    const uint32_t n = clusters == 0u ? 1u : clusters;
    const uint32_t aux = (0x20u + 0x40u * n + 63u) & ~63u;
    const uint32_t stream = aux + ((0x2e0u * (n + 1u) + 63u) & ~63u);
    const uint32_t ext = stream + 0x680u * n + 0x800u;
    if (aux_off != NULL)
        *aux_off = aux;
    if (stream_off != NULL)
        *stream_off = stream;
    if (extent != NULL)
        *extent = ext;
}

int agxw_g17_initialize_deflake(uint8_t *page, size_t page_len, uint32_t width, uint32_t height)
{
    uint32_t x, y;
    if (page_len < AGXW_G17_TARGET_PAGE_BYTES ||
        (page_len & (AGXW_G17_TARGET_PAGE_BYTES - 1u)) != 0u ||
        width < 1 || width > 16384 || height < 1 || height > 16384)
        return AGXW_G17_RENDER_TARGET_REFUSED;
    memset(page, 0, page_len);
    x = half_float_bits(width);
    y = half_float_bits(height);
    put_u32(page, 0x9c0, 0x3000);
    put_u32(page, 0x9c4, UINT32_C(0x80000000) | ((width + 31) / 32 - 1));
    put_u32(page, 0x9c8, (height + 31) / 32 - 1);
    put_u32(page, 0x9d0, x);
    put_u32(page, 0x9d4, x);
    put_u32(page, 0x9d8, y);
    put_u32(page, 0x9dc, y | UINT32_C(0x80000000));
    put_u32(page, 0x9e4, UINT32_C(0x3f800000));
    return AGXW_G17_RENDER_OK;
}
