/* SPDX-License-Identifier: MIT */
/* WDK-free C11 port of public Linux drivers/gpu/drm/asahi/m5/command.rs
 * (render translation) and the render half of m5/drm.rs M5Queue::submit at
 * e50ba38b24140fc0751b811ea093c8f843bcec76, MIT option. Every check keeps the
 * Rust order; see integration/agx-wddm-g17-translate/FAILURE-MODEL.md. The
 * render payload is parsed in the asahi_drm.h layout, as e50ba38's
 * g18/uapi/command.rs parses it, not at m5's offsets (FAILURE-MODEL 30-34). */
#include "agxw_agx3_translate.h"
#include "agxw_agx3_uapi.h"
#include <string.h>

/* command.rs private constants */
#define RENDER_VERTEX_SCRATCH (1u << 0)
#define RENDER_PROCESS_EMPTY_TILES (1u << 1)
#define RENDER_NO_VERTEX_CLUSTERING (1u << 2)
#define RENDER_RSRC_SPEC_HI (1u << 4)
#define RENDER_DBIAS_IS_INT (1u << 18)
#define RENDER_FRAGMENT_BARRIERS (1u << 20)
#define RENDER_FLAGS (RENDER_VERTEX_SCRATCH | RENDER_PROCESS_EMPTY_TILES | \
                      RENDER_NO_VERTEX_CLUSTERING | RENDER_RSRC_SPEC_HI | \
                      RENDER_DBIAS_IS_INT | RENDER_FRAGMENT_BARRIERS)
#define SAMPLER_SIZE UINT64_C(8)
#define MAX_SAMPLERS 1024u
#define PAGE_SIZE UINT64_C(0x4000)
#define RENDER_SIZE AGXW_G17_UAPI_RENDER_SIZE
#define G18_RENDER_SIZE AGXW_G17_UAPI_G18_RENDER_SIZE
#define TIMESTAMP_COPIES AGXW_G17_UAPI_RENDER_TIMESTAMP_COPIES
#define PRIOR_VDM AGXW_G17_UAPI_RENDER_PRIOR_VDM
#define PRIOR_CDM AGXW_G17_UAPI_RENDER_PRIOR_CDM
#define RAY_QUERY AGXW_G17_UAPI_RENDER_RAY_QUERY
#define WINDOW AGXW_G17_USC_WINDOW_SIZE

_Static_assert(RENDER_FLAGS == AGXW_G17_TRANSLATE_RENDER_FLAGS, "RENDER_FLAGS");
_Static_assert(RENDER_PROCESS_EMPTY_TILES == AGXW_G17_RENDER_PROCESS_EMPTY_TILES, "flag");
_Static_assert(RENDER_RSRC_SPEC_HI == AGXW_G17_RENDER_RSRC_SPEC_HI, "flag");
_Static_assert(RENDER_FRAGMENT_BARRIERS == AGXW_G17_RENDER_FRAGMENT_BARRIERS, "flag");
/* The offsets UapiRenderCommand::parse reads, against the shared header
 * (asahi_drm.h). Linux m5 reads prior_vdm/prior_cdm at 0x100/0x108, inside
 * ts_frag_end_copies; this parser follows the header, as e50ba38's
 * g18/uapi/command.rs does. */
_Static_assert(offsetof(struct ntasi_kmd_uapi_cmd_render, isp_zls_pixels) == 0x04, "dims");
_Static_assert(offsetof(struct ntasi_kmd_uapi_cmd_render, vdm_ctrl_stream_base) == 0x08, "vdm");
_Static_assert(offsetof(struct ntasi_kmd_uapi_cmd_render, vertex_helper) == 0x10, "vhelper");
_Static_assert(offsetof(struct ntasi_kmd_uapi_cmd_render, fragment_helper) == 0x20, "fhelper");
_Static_assert(offsetof(struct ntasi_kmd_uapi_cmd_render, isp_scissor_base) == 0x30, "scissor");
_Static_assert(offsetof(struct ntasi_kmd_uapi_cmd_render, isp_dbias_base) == 0x38, "dbias");
_Static_assert(offsetof(struct ntasi_kmd_uapi_cmd_render, isp_oclqry_base) == 0x40, "oq");
_Static_assert(offsetof(struct ntasi_kmd_uapi_cmd_render, depth) == 0x48, "depth");
_Static_assert(offsetof(struct ntasi_kmd_uapi_cmd_render, stencil) == 0x60, "stencil");
_Static_assert(offsetof(struct ntasi_kmd_uapi_cmd_render, zls_ctrl) == 0x78, "zls");
_Static_assert(offsetof(struct ntasi_kmd_uapi_cmd_render, ppp_multisamplectl) == 0x80, "msctl");
_Static_assert(offsetof(struct ntasi_kmd_uapi_cmd_render, sampler_heap) == 0x88, "heap");
_Static_assert(offsetof(struct ntasi_kmd_uapi_cmd_render, ppp_ctrl) == 0x90, "ppp");
_Static_assert(offsetof(struct ntasi_kmd_uapi_cmd_render, width_px) == 0x94, "width");
_Static_assert(offsetof(struct ntasi_kmd_uapi_cmd_render, sampler_count) == 0x9a, "samplers");
_Static_assert(offsetof(struct ntasi_kmd_uapi_cmd_render, utile_width_px) == 0x9c, "utile");
_Static_assert(offsetof(struct ntasi_kmd_uapi_cmd_render, sample_size_B) == 0x9f, "sample");
_Static_assert(offsetof(struct ntasi_kmd_uapi_cmd_render, isp_merge_upper_x) == 0xa0, "merge");
_Static_assert(offsetof(struct ntasi_kmd_uapi_cmd_render, bg) == 0xa8, "bg");
_Static_assert(offsetof(struct ntasi_kmd_uapi_cmd_render, eot) == 0xb0, "eot");
_Static_assert(offsetof(struct ntasi_kmd_uapi_cmd_render, partial_bg) == 0xb8, "pbg");
_Static_assert(offsetof(struct ntasi_kmd_uapi_cmd_render, partial_eot) == 0xc0, "peot");
_Static_assert(offsetof(struct ntasi_kmd_uapi_cmd_render, isp_bgobjdepth) == 0xc8, "clear");
_Static_assert(offsetof(struct ntasi_kmd_uapi_cmd_render, ts_vtx) == 0xd0, "ts vtx");
_Static_assert(offsetof(struct ntasi_kmd_uapi_cmd_render, ts_frag) == 0xe0, "ts frag");
_Static_assert(offsetof(struct agxw_g17_uapi_cmd_render, bg_eot_rsrc_spec_hi) == 0xf0, "eot hi");
_Static_assert(offsetof(struct agxw_g17_uapi_cmd_render, bg_eot_partial_rsrc_spec_hi) == 0xf4,
               "peot hi");
_Static_assert(offsetof(struct agxw_g17_uapi_cmd_render, bg_rsrc_spec_hi) == 0xf8, "bg hi");
_Static_assert(offsetof(struct agxw_g17_uapi_cmd_render, bg_partial_rsrc_spec_hi) == 0xfc, "pbg hi");
_Static_assert(offsetof(struct agxw_g17_uapi_cmd_render, ts_frag_end_copies) == TIMESTAMP_COPIES,
               "timestamp copies");
_Static_assert(offsetof(struct agxw_g17_uapi_cmd_render, prior_vdm) == PRIOR_VDM, "prior vdm");
_Static_assert(offsetof(struct agxw_g17_uapi_cmd_render, prior_cdm) == PRIOR_CDM, "prior cdm");
_Static_assert(offsetof(struct agxw_g17_uapi_cmd_render, ray_query) == RAY_QUERY, "ray query");
_Static_assert(sizeof(struct agxw_g17_uapi_cmd_render) == RENDER_SIZE, "render size");

static uint16_t get16(const uint8_t *p, size_t o)
{
    return (uint16_t)((uint32_t)p[o] | ((uint32_t)p[o + 1u] << 8));
}

static uint32_t get32(const uint8_t *p, size_t o)
{
    return (uint32_t)p[o] | ((uint32_t)p[o + 1u] << 8) | ((uint32_t)p[o + 2u] << 16) |
           ((uint32_t)p[o + 3u] << 24);
}

static uint64_t get64(const uint8_t *p, size_t o)
{
    return (uint64_t)get32(p, o) | ((uint64_t)get32(p, o + 4u) << 32);
}

static int all_zero(const uint8_t *p, size_t n)
{
    for (size_t i = 0; i < n; i++)
        if (p[i] != 0u)
            return 0;
    return 1;
}

static void helper(const uint8_t *raw, size_t o, struct agxw_g17_uapi_helper *h)
{
    h->binary = get32(raw, o);
    h->config = get32(raw, o + 4u);
    h->data = get64(raw, o + 8u);
}

static void program(const uint8_t *raw, size_t o, size_t high, struct agxw_g17_uapi_program *p)
{
    p->usc = get32(raw, o);
    p->resource_spec = (uint64_t)get32(raw, o + 4u) | ((uint64_t)get32(raw, high) << 32);
}

static void zls(const uint8_t *raw, size_t o, struct agxw_g17_uapi_zls *z)
{
    z->base = get64(raw, o);
    z->compression_base = get64(raw, o + 8u);
    z->stride = get32(raw, o + 0x10u);
    z->compression_stride = get32(raw, o + 0x14u);
}

static void stamps(const uint8_t *raw, size_t o, struct agxw_g17_uapi_stamps *t)
{
    t->start.handle = get32(raw, o);
    t->start.offset = get32(raw, o + 4u);
    t->end.handle = get32(raw, o + 8u);
    t->end.offset = get32(raw, o + 12u);
}

/* UapiRenderCommand::parse of e50ba38 g18/uapi/command.rs (with
 * padded_payload::<UAPI_G18_RENDER_SIZE>): a flagged G18 suffix must be
 * complete; timestamp copies, ray-query words and anything after the
 * structure (or, when flagged, its suffix) must be zero. */
int agxw_g17_parse_render_command(const uint8_t *payload, size_t bytes,
                                  struct agxw_g17_render_command *out)
{
    uint8_t raw[G18_RENDER_SIZE];
    size_t count, unused_tail;
    int has_resources;

    if (payload == NULL && bytes != 0u)
        return AGXW_G17_TRANSLATE_PAYLOAD_TRUNCATED;
    has_resources = bytes >= 4u && (get32(payload, 0) & AGXW_G17_TRANSLATE_RENDER_G18_RESOURCES) != 0u;
    if (has_resources && bytes < G18_RENDER_SIZE)
        return AGXW_G17_TRANSLATE_PAYLOAD_TRUNCATED;
    if (bytes > G18_RENDER_SIZE && !all_zero(payload + G18_RENDER_SIZE, bytes - G18_RENDER_SIZE))
        return AGXW_G17_TRANSLATE_PAYLOAD_TAIL;
    memset(raw, 0, sizeof(raw));
    count = bytes < G18_RENDER_SIZE ? bytes : G18_RENDER_SIZE;
    if (count != 0u)
        memcpy(raw, payload, count);
    unused_tail = has_resources ? G18_RENDER_SIZE : RENDER_SIZE;
    if (!all_zero(raw + TIMESTAMP_COPIES, PRIOR_VDM - TIMESTAMP_COPIES) ||
        !all_zero(raw + RAY_QUERY, RENDER_SIZE - RAY_QUERY) ||
        !all_zero(raw + unused_tail, G18_RENDER_SIZE - unused_tail))
        return AGXW_G17_TRANSLATE_PAYLOAD_TAIL;

    memset(out, 0, sizeof(*out));
    if (has_resources)
        for (size_t i = 0; i < 20u; i++)
            out->g18_resources[i] = get32(raw, RENDER_SIZE + i * 4u);
    out->flags = get32(raw, 0x00);
    out->depth_dimensions = get32(raw, 0x04);
    out->vdm_base = get64(raw, 0x08);
    helper(raw, 0x10, &out->vertex_helper);
    helper(raw, 0x20, &out->fragment_helper);
    out->scissor_base = get64(raw, 0x30);
    out->depth_bias_base = get64(raw, 0x38);
    out->occlusion_query_base = get64(raw, 0x40);
    zls(raw, 0x48, &out->depth);
    zls(raw, 0x60, &out->stencil);
    out->zls_control = get64(raw, 0x78);
    out->multisample_control = get64(raw, 0x80);
    out->sampler_heap = get64(raw, 0x88);
    out->ppp_control = get32(raw, 0x90);
    out->width = get16(raw, 0x94);
    out->height = get16(raw, 0x96);
    out->layers = get16(raw, 0x98);
    out->sampler_count = get16(raw, 0x9a);
    out->utile_width = raw[0x9c];
    out->utile_height = raw[0x9d];
    out->samples = raw[0x9e];
    out->sample_size = raw[0x9f];
    out->merge_upper_x = get32(raw, 0xa0);
    out->merge_upper_y = get32(raw, 0xa4);
    program(raw, 0xa8, 0xf8, &out->background);
    program(raw, 0xb0, 0xf0, &out->end_of_tile);
    program(raw, 0xb8, 0xfc, &out->partial_background);
    program(raw, 0xc0, 0xf4, &out->partial_end_of_tile);
    out->depth_clear = get32(raw, 0xc8);
    out->stencil_clear = get32(raw, 0xcc);
    stamps(raw, 0xd0, &out->vertex_timestamps);
    stamps(raw, 0xe0, &out->fragment_timestamps);
    out->prior_vdm = get64(raw, PRIOR_VDM);
    out->prior_cdm = get64(raw, PRIOR_CDM);
    return 0;
}

/* UapiCommandParser::next_hardware for the first hardware command: a barrier
 * is NONE or at most the commands of its kind before it, of which there are
 * none. */
int agxw_g17_single_command_barriers(uint16_t vdm_barrier, uint16_t cdm_barrier)
{
    return agxw_g17_command_barriers(vdm_barrier, cdm_barrier, 0u, 0u);
}

int agxw_g17_command_barriers(uint16_t vdm_barrier, uint16_t cdm_barrier,
                              uint32_t vdm_count, uint32_t cdm_count)
{
    if ((vdm_barrier != AGXW_G17_UAPI_BARRIER_NONE && vdm_barrier > vdm_count) ||
        (cdm_barrier != AGXW_G17_UAPI_BARRIER_NONE && cdm_barrier > cdm_count))
        return AGXW_G17_TRANSLATE_BARRIER_FUTURE;
    return 0;
}

/* UapiAttachmentList::parse */
int agxw_g17_parse_attachments(const uint8_t *raw, size_t bytes,
                               struct agxw_g17_attachment_list *out)
{
    size_t count;

    if (raw == NULL && bytes != 0u)
        return AGXW_G17_TRANSLATE_ATTACHMENT_PAYLOAD_SIZE;
    if (bytes % AGXW_G17_UAPI_ATTACHMENT_SIZE != 0u)
        return AGXW_G17_TRANSLATE_ATTACHMENT_PAYLOAD_SIZE;
    count = bytes / AGXW_G17_UAPI_ATTACHMENT_SIZE;
    if (count > AGXW_G17_UAPI_MAX_ATTACHMENTS)
        return AGXW_G17_TRANSLATE_ATTACHMENT_COUNT;
    for (size_t i = 0; i < count; i++)
    {
        size_t o = i * AGXW_G17_UAPI_ATTACHMENT_SIZE;
        if (get32(raw, o + 0x10u) != 0u || get32(raw, o + 0x14u) != 0u)
            return AGXW_G17_TRANSLATE_ATTACHMENT_FIELDS;
    }
    memset(out, 0, sizeof(*out));
    for (size_t i = 0; i < count; i++)
    {
        size_t o = i * AGXW_G17_UAPI_ATTACHMENT_SIZE;
        out->entries[i].address = get64(raw, o);
        out->entries[i].size = get64(raw, o + 8u);
    }
    out->count = (uint8_t)count;
    return 0;
}

static int checked_mul(uint64_t a, uint64_t b, uint64_t *out)
{
    if (b != 0u && a > UINT64_MAX / b)
        return 0;
    *out = a * b;
    return 1;
}

/* require_range: covers() is consulted only for a nonempty, non-wrapping range. */
static int require_range(const struct agxw_g17_translate_space *space, uint64_t address,
                         uint64_t size, enum agxw_g17_gpu_access access)
{
    uint64_t end;

    if (size > UINT64_MAX - address)
        return AGXW_G17_TRANSLATE_ADDRESS_RANGE;
    end = address + size;
    if (size == 0u || end <= address || space->covers == NULL ||
        !space->covers(space->context, address, size, access))
        return AGXW_G17_TRANSLATE_ADDRESS_RANGE;
    return 0;
}

/* QueueUscWindow::validate */
int agxw_g17_queue_usc_window_validate(const struct agxw_g17_translate_space *space)
{
    uint64_t end;

    if ((space->usc_base & (WINDOW - 1u)) != 0u)
        return AGXW_G17_TRANSLATE_QUEUE_USC_ALIGNMENT;
    if (space->usc_base > UINT64_MAX - WINDOW)
        return AGXW_G17_TRANSLATE_QUEUE_USC_RANGE;
    end = space->usc_base + WINDOW;
    if (space->usc_base < space->user_start || end > space->user_end || end <= space->usc_base)
        return AGXW_G17_TRANSLATE_QUEUE_USC_RANGE;
    return 0;
}

/* QueueUscWindow::full_program: the low three tag bits are stripped. */
static int full_program(const struct agxw_g17_translate_space *space, uint32_t tagged_offset,
                        uint64_t *out)
{
    uint64_t offset, allocation;
    int e;

    if ((e = agxw_g17_queue_usc_window_validate(space)) != 0)
        return e;
    if (tagged_offset == 0u)
        return AGXW_G17_TRANSLATE_PROGRAM_OFFSET;
    offset = (uint64_t)(tagged_offset & ~UINT32_C(7));
    if (offset > UINT64_MAX - space->usc_base)
        return AGXW_G17_TRANSLATE_PROGRAM_OFFSET;
    allocation = space->usc_base + offset;
    if ((e = require_range(space, allocation, 4u, AGXW_G17_GPU_READ)) != 0)
        return e;
    *out = allocation;
    return 0;
}

static int validate_sampler(const struct agxw_g17_translate_space *space, uint64_t heap,
                            uint32_t count)
{
    if (count > MAX_SAMPLERS)
        return AGXW_G17_TRANSLATE_SAMPLER_COUNT;
    if ((heap == 0u) != (count == 0u))
        return AGXW_G17_TRANSLATE_SAMPLER_PAIR;
    if (count != 0u)
    {
        if ((heap & (SAMPLER_SIZE - 1u)) != 0u)
            return AGXW_G17_TRANSLATE_ADDRESS_ALIGNMENT;
        return require_range(space, heap, (uint64_t)count * SAMPLER_SIZE, AGXW_G17_GPU_READ);
    }
    return 0;
}

/* Rust slices the list at count; a count above 16 cannot come from the parser
 * (Rust would panic on it), so the C refuses it. */
static int validate_attachments(const struct agxw_g17_translate_space *space,
                                const struct agxw_g17_attachment_list *list)
{
    int e;

    if (list == NULL)
        return 0;
    if (list->count > AGXW_G17_UAPI_MAX_ATTACHMENTS)
        return AGXW_G17_TRANSLATE_ATTACHMENT_COUNT;
    for (uint32_t i = 0; i < list->count; i++)
        if ((e = require_range(space, list->entries[i].address, list->entries[i].size,
                               AGXW_G17_GPU_WRITE)) != 0)
            return e;
    return 0;
}

/* validate_zls with optional g18_subpage (128B sub-page layered ZLS stride). */
static int validate_zls(const struct agxw_g17_translate_space *space,
                        const struct agxw_g17_uapi_zls *value, uint16_t layers, int g18_subpage)
{
    const uint64_t extra_layers = layers > 1u ? (uint64_t)layers - 1u : 0u; /* saturating_sub */
    uint64_t layer_stride, size;
    int e;

    if (value->base == 0u &&
        (value->compression_base != 0u || value->stride != 0u || value->compression_stride != 0u))
        return AGXW_G17_TRANSLATE_ZLS_FIELDS;
    if (value->compression_base == 0u && value->compression_stride != 0u)
        return AGXW_G17_TRANSLATE_ZLS_FIELDS;
    if (!g18_subpage && layers > 1u && value->base != 0u && value->stride == 0u)
        return AGXW_G17_TRANSLATE_ZLS_FIELDS;
    if (value->stride != 0u && (value->stride & 0x3fffu) != 1u &&
        !(g18_subpage && (value->stride & 0x3fffu) == 0u))
        return AGXW_G17_TRANSLATE_ZLS_FIELDS;
    if ((value->compression_stride & 0x3fffu) != 0u)
        return AGXW_G17_TRANSLATE_ZLS_FIELDS;
    if (value->base != 0u)
    {
        if (g18_subpage && layers > 1u)
        {
            uint64_t unit = (value->stride & 1u) != 0u ? PAGE_SIZE : UINT64_C(0x80);
            layer_stride = (((uint64_t)value->stride >> 14) + 1u) * unit;
        }
        else
        {
            layer_stride =
                value->stride == 0u ? 0u : (((uint64_t)value->stride >> 14) + 1u) * PAGE_SIZE;
        }
        if (!checked_mul(layer_stride, extra_layers, &size) || size == UINT64_MAX)
            return AGXW_G17_TRANSLATE_ADDRESS_RANGE;
        if ((e = require_range(space, value->base, size + 1u, AGXW_G17_GPU_READ_WRITE)) != 0)
            return e;
    }
    if (value->compression_base != 0u)
    {
        layer_stride = (((uint64_t)value->compression_stride >> 14) + 1u) * 0x80u;
        if (!checked_mul(layer_stride, extra_layers, &size) || size == UINT64_MAX)
            return AGXW_G17_TRANSLATE_ADDRESS_RANGE;
        if ((e = require_range(space, value->compression_base, size + 1u,
                               AGXW_G17_GPU_READ_WRITE)) != 0)
            return e;
    }
    return 0;
}

static uint32_t next_power_of_two(uint32_t v)
{
    uint32_t r = 1u;
    while (r < v)
        r <<= 1;
    return r;
}

static uint64_t div_ceil(uint64_t a, uint64_t b)
{
    return a / b + (a % b != 0u ? 1u : 0u);
}

/* command.rs validate_m5_reference_depth (M5 Z/S admission, 1..=2048 layers,
 * independent ZLS dimensions, and compressed D16/D32/S8). */
int agxw_g17_validate_m5_reference_depth(const struct agxw_g17_render_command *command,
                                         const struct agxw_g17_translate_space *space)
{
    const uint32_t width = command->width, height = command->height;
    const int has_zls = command->depth.base != 0u || command->stencil.base != 0u;
    uint32_t zls_width, zls_height, sample_width, sample_height;
    uint64_t expected_control = 0;
    int z16, e;

    if (width < 1u || width > AGXW_G17_M5_MAX_RENDER_DIMENSION || height < 1u ||
        height > AGXW_G17_M5_MAX_RENDER_DIMENSION || command->layers < 1u ||
        command->layers > 2048u ||
        !(command->samples == 1u || command->samples == 2u || command->samples == 4u))
        return AGXW_G17_TRANSLATE_ZLS_FIELDS;
    if (has_zls)
    {
        zls_width = (command->depth_dimensions & 0xffffu) + 1u;
        zls_height = (command->depth_dimensions >> 16) + 1u;
        if (zls_width < 1u || zls_width > AGXW_G17_M5_MAX_RENDER_DIMENSION ||
            zls_height < 1u || zls_height > AGXW_G17_M5_MAX_RENDER_DIMENSION)
            return AGXW_G17_TRANSLATE_ZLS_FIELDS;
    }
    else
    {
        if (command->depth_dimensions != 0u)
            return AGXW_G17_TRANSLATE_ZLS_FIELDS;
        zls_width = width;
        zls_height = height;
    }
    sample_width = zls_width * (command->samples == 4u ? 2u : 1u);
    sample_height = zls_height * (command->samples > 1u ? 2u : 1u);
    z16 = (command->zls_control & (UINT64_C(3) << 25)) == (UINT64_C(2) << 25);
    for (uint32_t plane_index = 0; plane_index < 2u; plane_index++)
    {
        const struct agxw_g17_uapi_zls *plane = plane_index == 0u ? &command->depth : &command->stencil;
        const uint64_t bytes_per_sample = plane_index == 0u ? (z16 ? 2u : 4u) : 1u;
        const uint64_t transfers = plane_index == 0u ? UINT64_C(0x88000) : UINT64_C(0x44000);
        const uint64_t compression = plane_index == 0u ? UINT64_C(0x44) : UINT64_C(0x110);
        uint32_t tile_width, tile_height;
        uint64_t data_bytes;
        int compressed;

        if (plane->base == 0u)
        {
            if (plane->compression_base != 0u || plane->stride != 0u || plane->compression_stride != 0u)
                return AGXW_G17_TRANSLATE_ZLS_FIELDS;
            continue;
        }
        compressed = plane->compression_base != 0u;
        if ((plane->base & 0x7fu) != 0u || (plane->compression_base & 0x7fu) != 0u ||
            (!compressed && plane->compression_stride != 0u) ||
            (compressed && (sample_width < 16u || sample_height < 16u)))
            return AGXW_G17_TRANSLATE_ZLS_FIELDS;
        expected_control |= command->zls_control & transfers;
        if (compressed)
            expected_control |= compression;
        if (bytes_per_sample == 4u)
        {
            tile_width = 64u;
            tile_height = 64u;
        }
        else if (bytes_per_sample == 2u)
        {
            tile_width = 128u;
            tile_height = 64u;
        }
        else
        {
            tile_width = 128u;
            tile_height = 128u;
        }
        if (sample_width >= tile_width && sample_height >= tile_height)
            data_bytes = div_ceil(sample_width, tile_width) * div_ceil(sample_height, tile_height) *
                         UINT64_C(0x4000);
        else
            data_bytes = div_ceil((uint64_t)next_power_of_two(sample_width) *
                                      next_power_of_two(sample_height) * bytes_per_sample,
                                  128u) *
                         128u;
        if (command->layers > 1u)
        {
            uint64_t unit, layer_stride, span;
            if ((plane->stride & 0x3fffu) > 1u)
                return AGXW_G17_TRANSLATE_ZLS_FIELDS;
            unit = (plane->stride & 1u) != 0u ? PAGE_SIZE : UINT64_C(0x80);
            layer_stride = (((uint64_t)plane->stride >> 14) + 1u) * unit;
            if (layer_stride < data_bytes)
                return AGXW_G17_TRANSLATE_ZLS_FIELDS;
            if (!checked_mul(layer_stride, (uint64_t)(command->layers - 1u), &span) ||
                data_bytes > UINT64_MAX - span)
                return AGXW_G17_TRANSLATE_ADDRESS_RANGE;
            if ((e = require_range(space, plane->base, span + data_bytes,
                                   AGXW_G17_GPU_READ_WRITE)) != 0)
                return e;
        }
        else if ((e = require_range(space, plane->base, data_bytes,
                                    AGXW_G17_GPU_READ_WRITE)) != 0)
        {
            return e;
        }
        if (compressed)
        {
            const uint64_t metadata_bytes =
                div_ceil(div_ceil(next_power_of_two(sample_width), 16u) *
                             div_ceil(next_power_of_two(sample_height), 16u) * 8u,
                         128u) *
                128u;
            if (command->layers > 1u)
            {
                uint64_t meta_stride, span;
                if ((plane->compression_stride & 0x3fffu) != 0u)
                    return AGXW_G17_TRANSLATE_ZLS_FIELDS;
                meta_stride = (((uint64_t)plane->compression_stride >> 14) + 1u) * UINT64_C(0x80);
                if (meta_stride < metadata_bytes)
                    return AGXW_G17_TRANSLATE_ZLS_FIELDS;
                if (!checked_mul(meta_stride, (uint64_t)(command->layers - 1u), &span) ||
                    metadata_bytes > UINT64_MAX - span)
                    return AGXW_G17_TRANSLATE_ADDRESS_RANGE;
                if ((e = require_range(space, plane->compression_base, span + metadata_bytes,
                                       AGXW_G17_GPU_READ_WRITE)) != 0)
                    return e;
            }
            else if ((e = require_range(space, plane->compression_base, metadata_bytes,
                                        AGXW_G17_GPU_READ_WRITE)) != 0)
            {
                return e;
            }
        }
    }
    if (command->depth.base != 0u)
    {
        if (z16)
            expected_control |= UINT64_C(2) << 25;
        if ((command->depth_clear & 0x7fffffffu) > 0x7f800000u)
            return AGXW_G17_TRANSLATE_ZLS_FIELDS;
        /* Metal sets ZLS_CONTROL bit 0 (0x1, unknown_0 in Mesa) on single-sample
         * depth-only passes (e.g. shadow maps) without stencil. */
        if ((command->zls_control & UINT64_C(1)) != 0u && command->samples == 1u &&
            command->stencil.base == 0u && (command->zls_control & UINT64_C(0x88000)) != 0u)
            expected_control |= UINT64_C(1);
    }
    if (command->zls_control != expected_control)
        return AGXW_G17_TRANSLATE_ZLS_FIELDS;
    return 0;
}

/* drm.rs admit_reference_render */
int agxw_g17_admit_reference_render(const struct agxw_g17_render_command *command)
{
    const struct agxw_g17_uapi_stamps *v = &command->vertex_timestamps;
    const struct agxw_g17_uapi_stamps *f = &command->fragment_timestamps;
    int sample_layout;

    switch (command->samples)
    {
    case 1:
        sample_layout = (command->utile_width == 32u && command->utile_height == 32u) ||
                        (command->utile_width == 32u && command->utile_height == 16u) ||
                        (command->utile_width == 16u && command->utile_height == 16u);
        break;
    case 2:
        sample_layout = ((command->utile_width == 32u && command->utile_height == 32u) ||
                         (command->utile_width == 32u && command->utile_height == 16u) ||
                         (command->utile_width == 16u && command->utile_height == 16u)) &&
                        command->sample_size >= 8u && command->sample_size <= 64u &&
                        (command->sample_size & 7u) == 0u &&
                        command->multisample_control == 0x44ccu;
        break;
    case 4:
        sample_layout = ((command->utile_width == 32u && command->utile_height == 16u) ||
                         (command->utile_width == 16u && command->utile_height == 16u)) &&
                        command->sample_size >= 8u && command->sample_size <= 32u &&
                        (command->sample_size & 7u) == 0u &&
                        command->multisample_control == UINT64_C(0xeaa26e26);
        break;
    default:
        sample_layout = 0;
        break;
    }
    if (command->width < 1u || command->width > AGXW_G17_M5_MAX_RENDER_DIMENSION ||
        command->height < 1u || command->height > AGXW_G17_M5_MAX_RENDER_DIMENSION ||
        command->layers < 1u || command->layers > 2048u || !sample_layout ||
        command->sampler_heap != 0u || command->sampler_count != 0u ||
        v->start.handle != 0u || v->start.offset != 0u || v->end.handle != 0u ||
        v->end.offset != 0u || f->start.handle != 0u || f->start.offset != 0u ||
        f->end.handle != 0u || f->end.offset != 0u)
        return AGXW_G17_TRANSLATE_REFERENCE_REFUSED;
    return 0;
}

static int helper_is_zero(const struct agxw_g17_uapi_helper *h)
{
    return h->binary == 0u && h->config == 0u && h->data == 0u;
}

static void copy_attachments(struct agxw_g17_attachment_list *out,
                             const struct agxw_g17_attachment_list *in)
{
    if (in == NULL)
        memset(out, 0, sizeof(*out));
    else
        memmove(out, in, sizeof(*out));
}

static int translate_render_command_with_capacity(
    const struct agxw_g17_render_command *command,
    const struct agxw_g17_attachment_list *vertex_attachments,
    const struct agxw_g17_attachment_list *fragment_attachments,
    const struct agxw_g17_translate_space *space,
    const struct agxw_g17_render_parameters *internal,
    uint64_t tile_capacity, int g18_subpage,
    struct agxw_g17_translated_render *out)
{
    const struct agxw_g17_render_command *c = command;
    struct agxw_g17_render_parameters *p;
    uint64_t resource_spec_mask, samples_log2, utile_bytes, blocks_per_utile, utile_config;
    uint64_t tile_config, prefix;
    uint64_t background, end_of_tile, partial_background, partial_end_of_tile;
    int e;

    if ((c->flags & ~RENDER_FLAGS) != 0u)
        return AGXW_G17_TRANSLATE_FLAGS_UNKNOWN_BITS;
    if ((c->flags & (RENDER_VERTEX_SCRATCH | RENDER_NO_VERTEX_CLUSTERING)) != 0u)
        return AGXW_G17_TRANSLATE_FLAGS_UNSUPPORTED;
    resource_spec_mask = (c->flags & RENDER_RSRC_SPEC_HI) != 0u ? UINT64_MAX : UINT64_C(0xffffffff);
    if (c->width < 1u || c->width > 16384u || c->height < 1u || c->height > 16384u)
        return AGXW_G17_TRANSLATE_DIMENSIONS;
    if (c->layers < 1u || c->layers > 2048u)
        return AGXW_G17_TRANSLATE_LAYERS;
    if (!((c->utile_width == 32u && c->utile_height == 32u) ||
          (c->utile_width == 32u && c->utile_height == 16u) ||
          (c->utile_width == 16u && c->utile_height == 16u)))
        return AGXW_G17_TRANSLATE_UTILE_DIMENSIONS;
    switch (c->samples)
    {
    case 1:
        samples_log2 = 0;
        break;
    case 2:
        samples_log2 = 1;
        break;
    case 4:
        samples_log2 = 2;
        break;
    default:
        return AGXW_G17_TRANSLATE_SAMPLES;
    }
    utile_bytes = (uint64_t)c->sample_size * c->utile_width * c->utile_height * c->samples;
    if (utile_bytes > tile_capacity)
        return AGXW_G17_TRANSLATE_TILEBUFFER_SIZE;
    blocks_per_utile = div_ceil(utile_bytes, 2048u);

    if (c->vdm_base == 0u || (c->vdm_base & 3u) != 0u)
        return AGXW_G17_TRANSLATE_ADDRESS_ALIGNMENT;
    if ((e = require_range(space, c->vdm_base, 4u, AGXW_G17_GPU_READ)) != 0)
        return e;
    if (c->scissor_base == 0u || (c->scissor_base & 7u) != 0u)
        return AGXW_G17_TRANSLATE_ADDRESS_ALIGNMENT;
    if ((e = require_range(space, c->scissor_base, 8u, AGXW_G17_GPU_READ)) != 0)
        return e;
    if (c->depth_bias_base != 0u)
    {
        if ((c->depth_bias_base & 7u) != 0u)
            return AGXW_G17_TRANSLATE_ADDRESS_ALIGNMENT;
        if ((e = require_range(space, c->depth_bias_base, 8u, AGXW_G17_GPU_READ)) != 0)
            return e;
    }
    if (c->occlusion_query_base != 0u)
    {
        if ((c->occlusion_query_base & 7u) != 0u)
            return AGXW_G17_TRANSLATE_ADDRESS_ALIGNMENT;
        if ((e = require_range(space, c->occlusion_query_base, 8u, AGXW_G17_GPU_WRITE)) != 0)
            return e;
    }
    if ((e = validate_zls(space, &c->depth, c->layers, g18_subpage)) != 0 ||
        (e = validate_zls(space, &c->stencil, c->layers, g18_subpage)) != 0)
        return e;
    if ((e = validate_sampler(space, c->sampler_heap, c->sampler_count)) != 0)
        return e;
    if (!helper_is_zero(&c->vertex_helper) || !helper_is_zero(&c->fragment_helper))
        return AGXW_G17_TRANSLATE_HELPER_PROGRAM;
    /* isp_bgobjvals is the whole register value; it is accepted as is. */
    if ((e = full_program(space, c->background.usc, &background)) != 0 ||
        (e = full_program(space, c->end_of_tile.usc, &end_of_tile)) != 0 ||
        (e = full_program(space, c->partial_background.usc, &partial_background)) != 0 ||
        (e = full_program(space, c->partial_end_of_tile.usc, &partial_end_of_tile)) != 0)
        return e;
    if ((e = validate_attachments(space, vertex_attachments)) != 0 ||
        (e = validate_attachments(space, fragment_attachments)) != 0)
        return e;

    utile_config = ((uint64_t)(c->utile_width / 16u) << 12) |
                   ((uint64_t)(c->utile_height / 16u) << 14) | samples_log2;
    tile_config = 0x280u;
    if (c->layers > 1u)
        tile_config |= 1u;
    if ((c->flags & RENDER_PROCESS_EMPTY_TILES) != 0u)
        tile_config |= 0x10000u;

    /* `internal` may be out->parameters itself; read the prefix first. */
    prefix = internal->bg_resource_prefix;
    p = &out->parameters;
    if (p != internal)
        memcpy(p, internal, sizeof(*p));
    p->width = c->width;
    p->height = c->height;
    p->encoder = c->vdm_base;
    p->layers = c->layers;
    p->utile_width = c->utile_width;
    p->utile_height = c->utile_height;
    p->utile_config = utile_config;
    p->multisample_control = c->multisample_control;
    p->ppp_control = c->ppp_control;
    p->tib_blocks = blocks_per_utile;
    p->tile_config = tile_config;
    p->depth_dimensions = c->depth_dimensions;
    p->depth_buffer = c->depth.base;
    p->depth_aux_buffer = c->depth.compression_base;
    p->depth_stride = c->depth.stride;
    p->depth_aux_stride = c->depth.compression_stride;
    p->stencil_buffer = c->stencil.base;
    p->stencil_aux_buffer = c->stencil.compression_base;
    p->stencil_stride = c->stencil.stride;
    p->stencil_aux_stride = c->stencil.compression_stride;
    p->depth_flags = c->zls_control;
    p->partial_depth_flags = c->zls_control |
                             (c->depth.base != 0u ? (UINT64_C(1) << 15) | (UINT64_C(1) << 19) : 0u) |
                             (c->stencil.base != 0u ? (UINT64_C(1) << 14) | (UINT64_C(1) << 18) : 0u);
    p->occlusion_query_base = c->occlusion_query_base;
    p->scissor_array = c->scissor_base;
    p->depth_bias_array = c->depth_bias_base;
    p->sampler_array = c->sampler_heap;
    p->sampler_count = c->sampler_count;
    p->process_empty_tiles = (c->flags & RENDER_PROCESS_EMPTY_TILES) != 0u ? 1u : 0u;
    p->merge_upper_x_bits = c->merge_upper_x;
    p->merge_upper_y_bits = c->merge_upper_y;
    p->depth_clear_value_bits = c->depth_clear;
    p->stencil_clear_value = c->stencil_clear;
    /* g17p_bg_resource_spec: prefix | (resource_spec & present_mask) */
    p->load_pipeline_bind = prefix | (c->background.resource_spec & resource_spec_mask);
    p->load_pipeline = background;
    p->store_pipeline_bind = c->end_of_tile.resource_spec & resource_spec_mask;
    p->store_pipeline = end_of_tile;
    p->partial_load_pipeline_bind = prefix | (c->partial_background.resource_spec & resource_spec_mask);
    p->partial_load_pipeline = partial_background;
    p->partial_store_pipeline_bind = c->partial_end_of_tile.resource_spec & resource_spec_mask;
    p->partial_store_pipeline = partial_end_of_tile;

    out->render_order_sequence = 0;
    out->render_order_has_wait_through = 0;
    out->render_order_wait_through = 0;
    out->render_barrier = AGXW_G17_UAPI_BARRIER_NONE;
    out->compute_barrier = AGXW_G17_UAPI_BARRIER_NONE;
    out->has_compute_wait_through = 0;
    out->compute_wait_through = 0;
    out->flags = c->flags;
    out->vdm_base = c->vdm_base;
    copy_attachments(&out->vertex_attachments, vertex_attachments);
    copy_attachments(&out->fragment_attachments, fragment_attachments);
    out->vertex_timestamps = c->vertex_timestamps;
    out->fragment_timestamps = c->fragment_timestamps;
    return 0;
}

int agxw_g17_translate_render_command(const struct agxw_g17_render_command *command,
                                      const struct agxw_g17_attachment_list *vertex_attachments,
                                      const struct agxw_g17_attachment_list *fragment_attachments,
                                      const struct agxw_g17_translate_space *space,
                                      const struct agxw_g17_render_parameters *internal,
                                      struct agxw_g17_translated_render *out)
{
    return translate_render_command_with_capacity(command, vertex_attachments, fragment_attachments,
                                                  space, internal,
                                                  AGXW_G17_TRANSLATE_TILE_CAPACITY, 0, out);
}

int agxw_g18_translate_render_command(const struct agxw_g17_render_command *command,
                                      const struct agxw_g17_attachment_list *vertex_attachments,
                                      const struct agxw_g17_attachment_list *fragment_attachments,
                                      const struct agxw_g17_translate_space *space,
                                      const struct agxw_g17_render_parameters *internal,
                                      struct agxw_g17_translated_render *out)
{
    int wide_single = command->samples == 1u && command->layers == 1u &&
                      command->utile_width == 32u && command->utile_height == 32u &&
                      (((command->sample_size >= 48u && command->sample_size <= 128u &&
                         (command->sample_size & 15u) == 0u) ||
                        command->sample_size == 40u || command->sample_size == 56u ||
                        command->sample_size == 72u));
    uint64_t capacity = wide_single ? UINT64_C(131072)
                        : (command->samples == 2u || command->samples == 4u) ? UINT64_C(98304)
                                                                             : UINT64_C(32768);
    return translate_render_command_with_capacity(command, vertex_attachments, fragment_attachments,
                                                  space, internal, capacity, 1, out);
}

/* drm.rs M5Queue::submit, render command (lines 304-362). */
int agxw_g17_translate_render(const uint8_t *payload, size_t bytes,
                              const struct agxw_g17_attachment_list *vertex_attachments,
                              const struct agxw_g17_attachment_list *fragment_attachments,
                              const struct agxw_g17_translate_space *space,
                              const struct agxw_g17_render_parameters *profile,
                              const struct agxw_g17_render_controls *profile_controls,
                              struct agxw_g17_render_parameters *out_parameters,
                              struct agxw_g17_render_controls *out_controls,
                              uint64_t usc_required[2])
{
    struct agxw_g17_render_command command;
    struct agxw_g17_translated_render translated;
    struct agxw_g17_render_controls controls;
    struct agxw_g17_render_parameters *p = &translated.parameters;
    int e, z16;

    if ((e = agxw_g17_parse_render_command(payload, bytes, &command)) != 0)
        return e;
    /* G17 advertises no EXACT_PRIOR_BARRIERS (agxw_agx3_params.c): an exact
     * prior ordinal could only name a dependency this queue does not track. */
    if (command.prior_vdm != 0u || command.prior_cdm != 0u)
        return AGXW_G17_TRANSLATE_PRIOR_REFUSED;
    if ((e = agxw_g17_admit_reference_render(&command)) != 0)
        return e;
    if ((e = agxw_g17_validate_m5_reference_depth(&command, space)) != 0)
        return AGXW_G17_TRANSLATE_DEPTH_REFUSED | e;
    controls = *profile_controls; /* M5FirmwareMemory::reference_render_profile() */
    if ((e = agxw_g17_translate_render_command(&command, vertex_attachments, fragment_attachments,
                                               space, profile, &translated)) != 0)
        return e;
    /* Native single-layer M5 ZLS does not encode an array stride. */
    if (command.layers == 1u)
    {
        p->depth_stride = 0;
        p->depth_aux_stride = 0;
        p->stencil_stride = 0;
        p->stencil_aux_stride = 0;
    }
    if (command.samples > 1u)
    {
        p->tib_blocks = (uint64_t)command.samples << 16;
        controls.fragment.resource_flags |= UINT64_C(1) << 32;
        controls.fragment.ptc_max = 0xd6u;
    }
    z16 = (command.zls_control & (UINT64_C(3) << 25)) == (UINT64_C(2) << 25);
    p->aux_fb_flags = UINT64_C(0x10c000) |
                      (uint64_t)(command.flags & RENDER_DBIAS_IS_INT) |
                      (z16 ? UINT64_C(0x40000) : 0u);
    controls.store_pipeline_2 = p->store_pipeline;
    controls.store_pipeline_2_bind = p->store_pipeline_bind;
    controls.partial_store_pipeline_2 = p->partial_store_pipeline;
    controls.partial_store_pipeline_2_bind = p->partial_store_pipeline_bind;
    *out_parameters = *p;
    *out_controls = controls;
    usc_required[0] = AGXW_G17_TRANSLATE_USC_TA_BYTES;
    usc_required[1] = AGXW_G17_TRANSLATE_USC_FRAGMENT_BYTES;
    return 0;
}

/* ---- 0.19.18.0 detail (FAILURE-MODES-refusal-evidence.md): plumbing only ---- */

/* Forwards every covers() query unchanged and notes it. */
struct detail_space
{
    const struct agxw_g17_translate_space *space;
    struct agxw_g17_translate_detail *detail;
};

static int detail_covers(void *context, uint64_t address, uint64_t size,
                         enum agxw_g17_gpu_access access)
{
    struct detail_space *d = (struct detail_space *)context;
    int ok = d->space->covers(d->space->context, address, size, access);

    d->detail->covers_calls++;
    if (!ok)
    {
        d->detail->range_refused = 1;
        d->detail->range_access = (uint32_t)access;
        d->detail->range_address = address;
        d->detail->range_size = size;
    }
    return ok;
}

/* The step agxw_g17_translate_render's status comes from: the steps'
 * statuses are disjoint (parse: PAYLOAD_TRUNCATED, PAYLOAD_TAIL; PRIOR_REFUSED;
 * REFERENCE_REFUSED; DEPTH_REFUSED | variant; everything else is
 * agxw_g17_translate_render_command's). */
static uint32_t step_of(int e)
{
    if (e == 0)
        return AGXW_G17_TRANSLATE_STEP_DONE;
    if (e == AGXW_G17_TRANSLATE_PAYLOAD_TRUNCATED || e == AGXW_G17_TRANSLATE_PAYLOAD_TAIL)
        return AGXW_G17_TRANSLATE_STEP_PARSE;
    if (e == AGXW_G17_TRANSLATE_PRIOR_REFUSED)
        return AGXW_G17_TRANSLATE_STEP_PRIOR;
    if (e == AGXW_G17_TRANSLATE_REFERENCE_REFUSED)
        return AGXW_G17_TRANSLATE_STEP_ADMIT;
    if ((e & AGXW_G17_TRANSLATE_DEPTH_REFUSED) != 0)
        return AGXW_G17_TRANSLATE_STEP_DEPTH;
    return AGXW_G17_TRANSLATE_STEP_COMMAND;
}

int agxw_g17_translate_render_detail(const uint8_t *payload, size_t bytes,
                                     const struct agxw_g17_attachment_list *vertex_attachments,
                                     const struct agxw_g17_attachment_list *fragment_attachments,
                                     const struct agxw_g17_translate_space *space,
                                     const struct agxw_g17_render_parameters *profile,
                                     const struct agxw_g17_render_controls *profile_controls,
                                     struct agxw_g17_render_parameters *out_parameters,
                                     struct agxw_g17_render_controls *out_controls,
                                     uint64_t usc_required[2],
                                     struct agxw_g17_translate_detail *detail)
{
    struct agxw_g17_translate_space noted;
    struct detail_space ds;
    int e;

    if (detail == NULL)
        return agxw_g17_translate_render(payload, bytes, vertex_attachments, fragment_attachments,
                                         space, profile, profile_controls, out_parameters,
                                         out_controls, usc_required);
    memset(detail, 0, sizeof(*detail));
    if (space->covers != NULL)
    {
        ds.space = space;
        ds.detail = detail;
        noted = *space;
        noted.context = &ds;
        noted.covers = detail_covers;
        space = &noted;
    }
    e = agxw_g17_translate_render(payload, bytes, vertex_attachments, fragment_attachments, space,
                                  profile, profile_controls, out_parameters, out_controls,
                                  usc_required);
    detail->step = step_of(e);
    return e;
}

/* ---- DRM_ASAHI_SET_RENDER_RESOURCES planning (Linux g17/fw/m5/render_demand.rs
 * + g17/render_resources.rs::M5Policy::plan for J813 M5) ---------------------- */

static int rp_add_u64(uint64_t a, uint64_t b, uint64_t *out)
{
    if (a > UINT64_MAX - b)
        return AGXW_G17_RENDER_PLAN_EINVAL;
    *out = a + b;
    return 0;
}

static int rp_mul_u64(uint64_t a, uint64_t b, uint64_t *out)
{
    if (a != 0u && b > UINT64_MAX / a)
        return AGXW_G17_RENDER_PLAN_EINVAL;
    *out = a * b;
    return 0;
}

static int rp_pages_u64(uint64_t value, uint64_t size, uint64_t *out)
{
    uint64_t sum = 0u;
    if (size == 0u || rp_add_u64(value, size - 1u, &sum) != 0)
        return AGXW_G17_RENDER_PLAN_EINVAL;
    *out = sum / size;
    return 0;
}

struct rp_fragment_params
{
    uint32_t pressure;
    uint32_t page_units;
    uint32_t large_units;
    uint32_t auxiliary_units;
    uint32_t primary_large;
    uint32_t secondary_large;
};

struct rp_tile_params
{
    uint32_t pressure;
    uint32_t page_units;
    uint32_t large_units;
    uint32_t threadgroup_large;
    uint32_t imageblock_large;
    uint32_t multisample_large;
};

struct rp_stage_demand
{
    uint32_t counts[5];
    uint32_t minimum_pages;
    uint32_t ideal_pages;
    uint32_t pressure;
};

static int rp_fragment_storage_params(uint32_t primary_bytes, uint32_t secondary_bytes,
                                      uint32_t linked_bytes, uint32_t min_primary_bytes,
                                      uint32_t auxiliary_count, struct rp_fragment_params *out)
{
    uint64_t sum_p = 0u, primary = 0u, secondary = 0u;
    uint64_t primary_large = 0u, secondary_large = 0u;
    uint64_t p_small = 0u, s_small = 0u, small = 0u, large = 0u;
    uint64_t aux_raw = 0u, aux_val = 0u, reserved = 0u;
    uint64_t aux_small = 0u, aux_large = 0u, res_small = 0u, res_large = 0u;
    uint64_t t1 = 0u, t2 = 0u, t3 = 0u, t4 = 0u, pressure = 0u, page_units = 0u, aux_units = 0u;

    if (rp_add_u64(primary_bytes, linked_bytes, &sum_p) != 0)
        return AGXW_G17_RENDER_PLAN_EINVAL;
    if (min_primary_bytes > sum_p)
        sum_p = min_primary_bytes;
    if (rp_mul_u64(sum_p, 32u, &primary) != 0 ||
        rp_add_u64(primary, 0x4380u, &primary) != 0 ||
        rp_mul_u64(secondary_bytes, 32u, &secondary) != 0 ||
        rp_pages_u64(primary, 0x10000u, &primary_large) != 0 ||
        rp_pages_u64(secondary, 0x10000u, &secondary_large) != 0 ||
        rp_pages_u64(primary, 0x1000u, &p_small) != 0 ||
        rp_pages_u64(secondary, 0x1000u, &s_small) != 0 ||
        rp_add_u64(p_small, s_small, &small) != 0 ||
        rp_add_u64(primary_large, secondary_large, &large) != 0 ||
        rp_mul_u64(auxiliary_count, 128u, &aux_raw) != 0)
        return AGXW_G17_RENDER_PLAN_EINVAL;
    if (aux_raw != 0u)
    {
        aux_val = aux_raw | UINT64_C(64);
        reserved = (aux_raw > 0x4000u ? aux_raw : 0x4000u) | UINT64_C(64);
    }
    if (rp_pages_u64(aux_val, 0x1000u, &aux_small) != 0 ||
        rp_pages_u64(aux_val, 0x10000u, &aux_large) != 0 ||
        rp_pages_u64(reserved, 0x1000u, &res_small) != 0 ||
        rp_pages_u64(reserved, 0x10000u, &res_large) != 0 ||
        rp_mul_u64(small, 96u, &t1) != 0 ||
        rp_mul_u64(large, 10u, &t2) != 0 ||
        rp_mul_u64(aux_small, 64u, &t3) != 0 ||
        rp_mul_u64(aux_large, 5u, &t4) != 0 ||
        rp_add_u64(t1, t2, &t1) != 0 ||
        rp_add_u64(t3, t4, &t3) != 0 ||
        rp_add_u64(t1, t3, &pressure) != 0 ||
        rp_add_u64(small, large, &page_units) != 0 ||
        rp_add_u64(res_small, res_large, &aux_units) != 0)
        return AGXW_G17_RENDER_PLAN_EINVAL;
    if (pressure > UINT32_MAX || page_units > UINT32_MAX || large > UINT32_MAX ||
        aux_units > UINT32_MAX || primary_large > UINT32_MAX || secondary_large > UINT32_MAX)
        return AGXW_G17_RENDER_PLAN_EINVAL;
    out->pressure = (uint32_t)pressure;
    out->page_units = (uint32_t)page_units;
    out->large_units = (uint32_t)large;
    out->auxiliary_units = (uint32_t)aux_units;
    out->primary_large = (uint32_t)primary_large;
    out->secondary_large = (uint32_t)secondary_large;
    return 0;
}

static int rp_tile_storage_params(uint32_t threadgroup_bytes, uint32_t imageblock_bytes,
                                  uint32_t multisample_bytes, struct rp_tile_params *out)
{
    uint64_t s0 = threadgroup_bytes, s1 = 0u, s2 = multisample_bytes;
    uint64_t l0 = 0u, l1 = 0u, l2 = 0u;
    uint64_t sm0 = 0u, sm1 = 0u, sm2 = 0u, small = 0u, total_large = 0u;
    uint64_t t1 = 0u, t2 = 0u, pressure = 0u, page_units = 0u;

    if (imageblock_bytes != 0u && rp_add_u64(imageblock_bytes, 64u, &s1) != 0)
        return AGXW_G17_RENDER_PLAN_EINVAL;
    if (rp_pages_u64(s0, 0x10000u, &l0) != 0 ||
        rp_pages_u64(s1, 0x10000u, &l1) != 0 ||
        rp_pages_u64(s2, 0x10000u, &l2) != 0 ||
        rp_pages_u64(s0, 0x1000u, &sm0) != 0 ||
        rp_pages_u64(s1, 0x1000u, &sm1) != 0 ||
        rp_pages_u64(s2, 0x1000u, &sm2) != 0 ||
        rp_add_u64(sm0, sm1, &small) != 0 ||
        rp_add_u64(small, sm2, &small) != 0 ||
        rp_add_u64(l0, l1, &total_large) != 0 ||
        rp_add_u64(total_large, l2, &total_large) != 0 ||
        rp_mul_u64(small, 6u, &t1) != 0 ||
        rp_mul_u64(total_large, 6u, &t2) != 0 ||
        rp_add_u64(t1, t2, &pressure) != 0 ||
        rp_add_u64(small, total_large, &page_units) != 0)
        return AGXW_G17_RENDER_PLAN_EINVAL;
    if (pressure > UINT32_MAX || page_units > UINT32_MAX || total_large > UINT32_MAX ||
        l0 > UINT32_MAX || l1 > UINT32_MAX || l2 > UINT32_MAX)
        return AGXW_G17_RENDER_PLAN_EINVAL;
    out->pressure = (uint32_t)pressure;
    out->page_units = (uint32_t)page_units;
    out->large_units = (uint32_t)total_large;
    out->threadgroup_large = (uint32_t)l0;
    out->imageblock_large = (uint32_t)l1;
    out->multisample_large = (uint32_t)l2;
    return 0;
}

static int rp_stage_merge(struct rp_stage_demand *d, const uint32_t parts[5],
                          uint64_t minimum, uint64_t ideal, uint64_t pressure)
{
    uint64_t min_r = 0u, ideal_r = 0u;

    if (rp_add_u64(minimum, 7u, &min_r) != 0 || rp_add_u64(ideal, 7u, &ideal_r) != 0)
        return AGXW_G17_RENDER_PLAN_EINVAL;
    min_r &= ~UINT64_C(7);
    ideal_r &= ~UINT64_C(7);
    if (min_r > (uint64_t)INT32_MAX || ideal_r > (uint64_t)INT32_MAX || pressure > UINT32_MAX ||
        parts[0] > 0xffu || parts[1] > 0xfu || parts[2] > 3u || parts[3] > 0xffu ||
        parts[4] > 0xffu)
        return AGXW_G17_RENDER_PLAN_EINVAL;
    if ((uint32_t)min_r > d->minimum_pages)
        d->minimum_pages = (uint32_t)min_r;
    if ((uint32_t)ideal_r > d->ideal_pages)
        d->ideal_pages = (uint32_t)ideal_r;
    if ((uint32_t)pressure > d->pressure)
        d->pressure = (uint32_t)pressure;
    for (unsigned i = 0; i < 5u; i++)
        if (parts[i] > d->counts[i])
            d->counts[i] = parts[i];
    return 0;
}

static int rp_include_vertex(struct rp_stage_demand *d, uint32_t primary_bytes,
                             uint32_t secondary_bytes, uint32_t linked_bytes,
                             uint32_t min_primary_bytes)
{
    const uint64_t maximum = 10u, total = 10u, floor = 96u;
    const uint64_t base = maximum * (floor + 11u) + 58u;
    struct rp_fragment_params fp;
    uint32_t parts[5];
    uint64_t large, sat_min, sat_ideal, t1 = 0u, t2 = 0u, minimum = 0u, ideal = 0u;
    int e;

    if ((e = rp_fragment_storage_params(primary_bytes, secondary_bytes, linked_bytes,
                                        min_primary_bytes, 0u, &fp)) != 0)
        return e;
    large = fp.large_units;
    sat_min = (uint64_t)fp.page_units > floor ? (uint64_t)fp.page_units - floor : 0u;
    sat_ideal = (uint64_t)fp.pressure > floor ? (uint64_t)fp.pressure - floor : 0u;
    if (rp_mul_u64(sat_min, maximum, &t1) != 0 ||
        rp_mul_u64(large, total, &t2) != 0 ||
        rp_add_u64(base, large, &minimum) != 0 ||
        rp_add_u64(minimum, 64u, &minimum) != 0 ||
        rp_add_u64(minimum, t1, &minimum) != 0 ||
        rp_add_u64(minimum, t2, &minimum) != 0 ||
        rp_mul_u64(sat_ideal, maximum, &t1) != 0 ||
        rp_add_u64(base, large, &ideal) != 0 ||
        rp_add_u64(ideal, 64u, &ideal) != 0 ||
        rp_add_u64(ideal, t1, &ideal) != 0)
        return AGXW_G17_RENDER_PLAN_EINVAL;
    parts[0] = fp.primary_large;
    parts[1] = fp.secondary_large;
    parts[2] = 0u;
    parts[3] = 0u;
    parts[4] = 0u;
    return rp_stage_merge(d, parts, minimum, ideal, fp.pressure);
}

static int rp_include_fragment(struct rp_stage_demand *d, const struct rp_fragment_params *fp,
                               const struct rp_tile_params *tp)
{
    const uint64_t maximum = 10u, total = 10u, floor = 96u;
    const uint64_t base = maximum * (floor + 11u) + 58u;
    uint32_t parts[5];
    uint64_t pressure = 0u, large = 0u, tails = 0u, head = 0u;
    uint64_t frag_tile = 0u, transient = 0u, t1 = 0u, t2 = 0u, minimum = 0u, ideal = 0u;

    parts[0] = fp->primary_large;
    parts[1] = fp->secondary_large;
    parts[2] = tp->threadgroup_large;
    parts[3] = tp->imageblock_large;
    parts[4] = tp->multisample_large;
    if (rp_add_u64(fp->pressure, tp->pressure, &pressure) != 0 ||
        rp_add_u64(fp->large_units, fp->auxiliary_units, &large) != 0 ||
        rp_add_u64(large, tp->large_units, &large) != 0 ||
        rp_add_u64(parts[0], parts[1], &tails) != 0 ||
        rp_add_u64(tails, parts[2], &tails) != 0 ||
        rp_add_u64(tails, parts[3], &tails) != 0 ||
        rp_add_u64(base, parts[4], &head) != 0 ||
        rp_add_u64(head, tails, &head) != 0 ||
        rp_mul_u64(pressure > floor ? pressure - floor : 0u, maximum, &t1) != 0 ||
        rp_add_u64(head, t1, &ideal) != 0 ||
        rp_add_u64(ideal, 64u, &ideal) != 0 ||
        rp_add_u64(fp->page_units, tp->page_units, &frag_tile) != 0 ||
        rp_add_u64(frag_tile > floor ? frag_tile - floor : 0u, tp->page_units, &transient) != 0 ||
        rp_mul_u64(transient, maximum, &t1) != 0 ||
        rp_mul_u64(large, total, &t2) != 0 ||
        rp_add_u64(head, t1, &minimum) != 0 ||
        rp_add_u64(minimum, t2, &minimum) != 0 ||
        rp_add_u64(minimum, 64u, &minimum) != 0)
        return AGXW_G17_RENDER_PLAN_EINVAL;
    return rp_stage_merge(d, parts, minimum, ideal, pressure);
}

static uint64_t rp_resource_flags(const struct rp_stage_demand *d)
{
    return UINT64_C(0x14b) | ((uint64_t)d->counts[0] << 10) | ((uint64_t)d->counts[1] << 18) |
           ((uint64_t)d->counts[2] << 22) | ((uint64_t)d->counts[3] << 24) |
           ((uint64_t)d->counts[4] << 32);
}

static uint32_t rp_ptc_max(const struct rp_stage_demand *d)
{
    const uint32_t active_kicks = 4u;
    uint32_t ptc = d->pressure / active_kicks;
    if (ptc < 96u)
        ptc = 96u;
    if (ptc > 512u)
        ptc = 512u;
    return ptc;
}

int agxw_g17_render_plan_resources(const uint8_t *payload, size_t bytes,
                                   uint64_t usc_capacity_bytes,
                                   struct agxw_g17_render_resource_plan *out)
{
    const size_t stride = sizeof(struct agxw_g17_uapi_render_program);
    struct rp_stage_demand stages[2];
    struct rp_fragment_params empty_fp;
    struct rp_tile_params empty_tp;
    int e;

    if (out == NULL)
        return AGXW_G17_RENDER_PLAN_EINVAL;
    memset(out, 0, sizeof(*out));
    if (payload == NULL || bytes == 0u || (bytes % stride) != 0u)
        return AGXW_G17_RENDER_PLAN_EINVAL;
    memset(stages, 0, sizeof(stages));
    if ((e = rp_include_vertex(&stages[0], 0u, 0u, 0u, 0u)) != 0 ||
        (e = rp_fragment_storage_params(0u, 0u, 0u, 0u, 0u, &empty_fp)) != 0 ||
        (e = rp_tile_storage_params(0u, 0u, 0u, &empty_tp)) != 0 ||
        (e = rp_include_fragment(&stages[1], &empty_fp, &empty_tp)) != 0)
        return e;

    for (size_t off = 0u; off < bytes; off += stride)
    {
        const uint32_t stage = get32(payload, off + 0u);
        const uint32_t primary_bytes = get32(payload, off + 4u);
        const uint32_t secondary_bytes = get32(payload, off + 8u);
        const uint32_t linked_bytes = get32(payload, off + 12u);
        const uint32_t min_primary_bytes = get32(payload, off + 16u);
        const uint32_t auxiliary_count = get32(payload, off + 20u);
        const uint32_t threadgroup_bytes = get32(payload, off + 24u);
        const uint32_t imageblock_bytes = get32(payload, off + 28u);
        const uint32_t multisample_bytes = get32(payload, off + 32u);
        const uint32_t flags = get32(payload, off + 36u);

        if (stage > 1u || flags != 0u)
            return AGXW_G17_RENDER_PLAN_EINVAL;
        if (stage == 0u)
        {
            if (auxiliary_count != 0u || threadgroup_bytes != 0u || imageblock_bytes != 0u ||
                multisample_bytes != 0u)
                return AGXW_G17_RENDER_PLAN_EINVAL;
            if ((e = rp_include_vertex(&stages[0], primary_bytes, secondary_bytes, linked_bytes,
                                       min_primary_bytes)) != 0)
                return e;
        }
        else
        {
            struct rp_fragment_params fp;
            struct rp_tile_params tp;
            if ((e = rp_fragment_storage_params(primary_bytes, secondary_bytes, linked_bytes,
                                                min_primary_bytes, auxiliary_count, &fp)) != 0 ||
                (e = rp_tile_storage_params(threadgroup_bytes, imageblock_bytes, multisample_bytes,
                                            &tp)) != 0 ||
                (e = rp_include_fragment(&stages[1], &fp, &tp)) != 0)
                return e;
        }
    }

    {
        const uint64_t ta_min = (uint64_t)stages[0].minimum_pages << 12;
        const uint64_t frag_min = (uint64_t)stages[1].minimum_pages << 12;
        if (usc_capacity_bytes != 0u &&
            (ta_min > usc_capacity_bytes || frag_min > usc_capacity_bytes))
            return AGXW_G17_RENDER_PLAN_ENOTSUPP;
        out->valid = 1u;
        out->ta_resource_flags = rp_resource_flags(&stages[0]);
        out->ta_ptc_max = rp_ptc_max(&stages[0]);
        out->ta_minimum_bytes = ta_min;
        out->fragment_resource_flags = rp_resource_flags(&stages[1]);
        out->fragment_ptc_max = rp_ptc_max(&stages[1]);
        out->fragment_minimum_bytes = frag_min;
    }
    return 0;
}
