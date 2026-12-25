/* SPDX-License-Identifier: MIT */
#include "../AppleDcpIomfbV26Core.h"
#include "../AppleDcpIomfbV27Core.h"
#include "V27LinuxReference.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

_Static_assert(sizeof(struct reference_dcp_swap) == 0x6e0, "swap");
_Static_assert(sizeof(struct reference_dcp_surface) == 0x22c, "surface");
_Static_assert(sizeof(struct reference_dcp_swap_submit_req) == 0xff4, "submit");
_Static_assert(sizeof(struct reference_dc_swap_complete_resp) == 0x730, "complete");
_Static_assert(offsetof(struct reference_dcp_swap, brightness_nits) == 0x35e, "nits");
_Static_assert(offsetof(struct reference_dcp_swap_submit_req, swap_null) == 0xfea, "nulls");
_Static_assert(offsetof(struct reference_dc_swap_complete_resp, swap_info_count) == 0x727, "count");

static struct asi_dcp_v27_swap sample(void)
{
    struct asi_dcp_v27_swap s = {0};
    s.swap_id = 0x12345678;
    s.enabled = ASI_DCP_V27_BACKGROUND | 7;
    s.background = 0xff000000;
    s.timestamp = UINT64_C(0x123456789abcdef0);
    s.previous_submit_timestamp = s.timestamp - 24000;
    s.brightness_update = true;
    s.brightness_nits = 500;
    s.planes[1].present = true;
    s.planes[1].surface = (struct asi_dcp_v27_surface){
        .width = 3024, .height = 1964, .stride = 12288,
        .mapped_size = UINT64_C(12288) * 1964,
        .iova = UINT64_C(0x10010000000), .premultiplied = true
    };
    s.planes[1].src = (struct asi_dcp_v27_rect){0, 0, 3024, 1964};
    s.planes[1].dst = (struct asi_dcp_v27_rect){0, 74, 3024, 1964};
    return s;
}

/* The expected buffer is compiled from the Linux field declarations, not
 * produced using the byte offsets or endian helpers of the implementation. */
static void reference(struct reference_dcp_swap_submit_req *r,
                      const struct asi_dcp_v27_swap *s)
{
    memset(r, 0, sizeof(*r));
    r->swap.swap_id = s->swap_id;
    r->swap.swap_enabled = r->swap.swap_completed = s->enabled;
    r->swap.bg_color = s->background;
    r->swap.timestamp[0] = r->swap.timestamp[6] = s->timestamp;
    r->swap.timestamp[1] = s->timestamp ?
        (s->previous_submit_timestamp ? s->previous_submit_timestamp : s->timestamp) : 0;
    r->swap.brightness_update = (u8)s->brightness_update;
    if (s->brightness_update) {
        double nits = (double)s->brightness_nits; /* host test only */
        memcpy(&r->swap.brightness_nits, &nits, sizeof(nits));
    }
    for (unsigned int i = 0; i < 4; ++i) {
        const struct asi_dcp_v27_plane *p = &s->planes[i];
        const struct asi_dcp_v27_surface *f = &p->surface;
        struct dcp_surface *d = &r->surf[i].base;
        r->surf_null[i] = (u8)!p->present;
        if (!p->present)
            continue;
        r->swap.src_rect[i] = (struct dcp_rect){p->src.x, p->src.y, p->src.width, p->src.height};
        r->swap.dst_rect[i] = (struct dcp_rect){p->dst.x, p->dst.y, p->dst.width, p->dst.height};
        r->surf_iova[i] = f->iova;
        d->is_premultiplied = (u8)f->premultiplied;
        d->plane_cnt = d->plane_cnt2 = 1;
        d->format = UINT32_C(0x42475241);
        d->xfer_func = 13;
        d->colorspace = 12;
        d->stride = f->stride;
        d->pix_size = d->pel_w = d->pel_h = 1;
        d->width = f->width;
        d->height = f->height;
        d->buf_size = f->stride * f->height;
        d->has_comp = d->has_planes = 1;
        d->planes[0] = (struct dcp_plane_info){
            .width = f->width, .height = f->height,
            .stride = f->stride, .size = d->buf_size,
            .tile_size = 1, .tile_w = 1, .tile_h = 1
        };
    }
    r->clear = (u32)s->clear;
    r->unkU32Ptr_null = r->unkU32out_null = 1;
}

static void test_swap(void)
{
    struct asi_dcp_v27_swap s = sample();
    struct reference_dcp_swap_submit_req r;
    uint8_t storage[ASI_DCP_V27_SWAP_SIZE + 2];
    uint8_t *wire = storage + 1; /* deliberately unaligned */
    for (unsigned int i = 0; i < 1000; ++i) {
        s.brightness_nits = UINT32_MAX / (i + 1);
        s.planes[1].surface.premultiplied = (i & 1) != 0;
        s.planes[1].surface.width = s.planes[1].src.width = i + 1;
        s.planes[1].surface.height = s.planes[1].src.height = (i % 117) + 1;
        s.timestamp = i % 3 ? i * UINT64_C(24000) : 0;
        s.previous_submit_timestamp = i % 2 ? 0 : s.timestamp;
        s.brightness_update = i % 3 != 0;
        memset(storage, 0xa5, sizeof(storage));
        reference(&r, &s);
        assert(asi_dcp_v27_swap_pack(wire, sizeof(r), &s) == 0);
        assert(memcmp(wire, &r, sizeof(r)) == 0);
        assert(storage[0] == 0xa5 && storage[sizeof(storage) - 1] == 0xa5);
    }
    s = sample();
    s.brightness_nits = 0;
    s.planes[1].present = false;
    s.clear = true;
    reference(&r, &s);
    assert(asi_dcp_v27_swap_pack(wire, sizeof(r), &s) == 0);
    assert(memcmp(wire, &r, sizeof(r)) == 0);
    assert(asi_dcp_v27_surface_pack(wire, ASI_DCP_V27_SURFACE_SIZE,
        &s.planes[1].surface) == 0);
    /* An absent slot still has valid geometry in this test's input. */
    s.planes[1].present = true;
    reference(&r, &s);
    assert(memcmp(wire, &r.surf[1], ASI_DCP_V27_SURFACE_SIZE) == 0);
    s = sample();
    /* Scanout can exceed the separate firmware CPU's 41-bit aperture. */
    s.planes[1].surface.iova = UINT64_C(1) << 41;
    reference(&r, &s);
    assert(asi_dcp_v27_swap_pack(wire, sizeof(r), &s) == 0);
    assert(memcmp(wire, &r, sizeof(r)) == 0);
    s.enabled |= 15;
    for (unsigned int i = 0; i < 4; ++i) {
        s.planes[i] = s.planes[1];
        s.planes[i].surface.iova += i * UINT64_C(0x2000000);
        s.planes[i].dst.x = i * 17;
    }
    reference(&r, &s);
    assert(asi_dcp_v27_swap_pack(wire, sizeof(r), &s) == 0);
    assert(memcmp(wire, &r, sizeof(r)) == 0);
}

static void invalid_unchanged(struct asi_dcp_v27_swap s)
{
    uint8_t out[ASI_DCP_V27_SWAP_SIZE];
    memset(out, 0xa5, sizeof(out));
    assert(asi_dcp_v27_swap_pack(out, sizeof(out), &s) == ASI_DCP_V27_ERR_RANGE);
    for (size_t i = 0; i < sizeof(out); ++i)
        assert(out[i] == 0xa5);
}

static void test_invalid(void)
{
    struct asi_dcp_v27_swap s = sample();
    uint8_t out[ASI_DCP_V27_SWAP_SIZE];
    memset(out, 0xa5, sizeof(out));
    for (size_t n = 0; n < sizeof(out); ++n)
        assert(asi_dcp_v27_swap_pack(out, n, &s) == ASI_DCP_V27_ERR_SIZE);
    for (size_t i = 0; i < sizeof(out); ++i)
        assert(out[i] == 0xa5);
    s.enabled |= 16; invalid_unchanged(s);
    s = sample(); s.enabled &= ~2u; invalid_unchanged(s);
    s = sample(); s.planes[1].surface.width = UINT32_MAX; invalid_unchanged(s);
    s = sample(); s.planes[1].surface.height = UINT32_MAX; invalid_unchanged(s);
    s = sample(); --s.planes[1].surface.mapped_size; invalid_unchanged(s);
    s = sample(); s.planes[1].surface.iova = UINT64_C(1) << 42; invalid_unchanged(s);
    s = sample(); s.planes[1].surface.iova = (UINT64_C(1) << 42) - 1; invalid_unchanged(s);
    s = sample(); s.planes[1].src.x = 1; invalid_unchanged(s);
    s = sample(); s.planes[1].dst.x = UINT32_MAX; invalid_unchanged(s);
    s = sample(); s.planes[1].src.width = 0; invalid_unchanged(s);
    assert(asi_dcp_v27_swap_pack(NULL, sizeof(out), &s) == ASI_DCP_V27_ERR_ARGUMENT);
    assert(asi_dcp_v27_swap_pack(out, sizeof(out), NULL) == ASI_DCP_V27_ERR_ARGUMENT);
}

static void test_replies(void)
{
    uint8_t start[17];
    static const uint8_t expected[16] = {
        0x78,0x56,0x34,0x12, 8,7,6,5,4,3,2,1, 1,0,0,0
    };
    uint32_t id = 0, status = 0;
    struct asi_dcp_v27_submit_reply reply;
    struct reference_dcp_swap_submit_resp r = {1, 0xabcdef01, 0x12345678, {0}};
    struct reference_dc_swap_complete_resp c;
    struct asi_dcp_v27_completion completion;
    assert(asi_dcp_v27_start_pack(start + 1, 16, 0x12345678,
        UINT64_C(0x0102030405060708), true) == 0);
    assert(memcmp(start + 1, expected, 16) == 0);
    assert(asi_dcp_v27_start_reply(expected, 8, &id, &status) == 0);
    assert(id == 0x12345678 && status == 0x05060708);
    assert(asi_dcp_v27_submit_reply_parse(&r, sizeof(r), &reply) == 0);
    assert(reply.out_value && reply.out_u32 == r.unkU32out && reply.firmware_status == r.ret);
    for (size_t n = 0; n < sizeof(r); ++n)
        assert(asi_dcp_v27_submit_reply_parse(&r, n, &reply) == ASI_DCP_V27_ERR_SIZE);
    r.unkoutbool = 2;
    assert(asi_dcp_v27_submit_reply_parse(&r, sizeof(r), &reply) == ASI_DCP_V27_ERR_WIRE);
    memset(&c, 0xa5, sizeof(c)); /* unused firmware blobs are not initialized */
    c.swap_id = 0x98765432;
    c.swap_info_count = 1;
    c.swap_data_null = 0;
    assert(asi_dcp_v27_completion_parse(594, &c, sizeof(c), &completion) == 0);
    assert(completion.swap_id == c.swap_id && completion.info_count == 1 && completion.data_present);
    for (size_t n = 0; n < sizeof(c); ++n)
        assert(asi_dcp_v27_completion_parse(594, &c, n, &completion) == ASI_DCP_V27_ERR_SIZE);
    assert(asi_dcp_v27_completion_parse(590, &c, sizeof(c), &completion) == ASI_DCP_V27_ERR_WIRE);
    c.swap_info_count = 9;
    assert(asi_dcp_v27_completion_parse(594, &c, sizeof(c), &completion) == ASI_DCP_V27_ERR_WIRE);
    c.swap_data_null = 1;
    assert(asi_dcp_v27_completion_parse(594, &c, sizeof(c), &completion) == 0);
    assert(!completion.data_present && completion.info_count == 0);
    c.swap_data_null = 2;
    assert(asi_dcp_v27_completion_parse(594, &c, sizeof(c), &completion) == ASI_DCP_V27_ERR_WIRE);
}

static void test_h17g_scaling(void)
{
    struct asi_dcp_h17g_swap s;
    uint8_t out[ASI_DCP_V27_SWAP_SIZE];

    memset(&s, 0, sizeof(s));
    s.swap_id = 7u;
    s.enabled = ASI_DCP_V27_BACKGROUND | (1u << 1);
    s.planes[1].present = true;
    s.planes[1].surface.width = 1920u;
    s.planes[1].surface.height = 1200u;
    s.planes[1].surface.stride = 1920u * 4u;
    s.planes[1].surface.mapped_size = 1920u * 1200u * 4u;
    s.planes[1].surface.iova = UINT64_C(0x10000000);
    s.planes[1].surface.format = ASI_DCP_H17G_FORMAT_BGRA8;
    s.planes[1].src.x = 0u;
    s.planes[1].src.y = 0u;
    s.planes[1].src.width = 1920u;
    s.planes[1].src.height = 1200u;
    s.planes[1].dst.x = 0u;
    s.planes[1].dst.y = 37u;
    s.planes[1].dst.width = 3024u;
    s.planes[1].dst.height = 1890u;
    assert(asi_dcp_v27_swap_pack_h17g(out, sizeof(out), &s) == 0);

    /* Reject >4x upscale (700 -> 3024). */
    s.planes[1].surface.width = 700u;
    s.planes[1].surface.stride = ((700u * 4u) + 63u) & ~63u;
    s.planes[1].src.width = 700u;
    assert(asi_dcp_v27_swap_pack_h17g(out, sizeof(out), &s) == ASI_DCP_V27_ERR_RANGE);

    /* Reject >2x downscale (1920 -> 900). */
    s.planes[1].surface.width = 1920u;
    s.planes[1].surface.stride = 1920u * 4u;
    s.planes[1].src.width = 1920u;
    s.planes[1].dst.width = 900u;
    assert(asi_dcp_v27_swap_pack_h17g(out, sizeof(out), &s) == ASI_DCP_V27_ERR_RANGE);
}

int main(void)
{
    uint16_t endian = 1;
    assert(*(uint8_t *)&endian == 1); /* Linux packed reference is LE */
    test_swap();
    test_invalid();
    test_replies();
    test_h17g_scaling();
    assert(strcmp(asi_dcp_v27_method_tag(ASI_DCP_V27_SWAP_START), "A406") == 0);
    assert(strcmp(asi_dcp_v27_method_tag(ASI_DCP_V27_FIRST_CLIENT_OPEN), "A466") == 0);
    assert(asi_dcp_v27_method_tag((enum asi_dcp_v27_method)-1) == NULL);
    assert(asi_dcp_v27_method_tag(ASI_DCP_V27_METHOD_COUNT) == NULL);
    puts("IOMFB v27: Linux-layout comparison, bounds and reply tests passed");
    return 0;
}
