/* SPDX-License-Identifier: MIT */
/*
 * vkg6_scene.h -- vkg6's scenes and their expected pictures, plain C (no Vulkan, no Windows): included by vkg6.c
 * and by vkg6_scene_check.c, which runs on the build host.
 *
 * A scene is a list of axis-aligned rectangles (struct vkg6_rect: integer pixel edges in a w x h layer, a layer,
 * a distinct depth, an RGBA8 colour). vkg6_scene() makes one from a test, a seed and sizes; vkg6_expect() paints
 * the expected picture: per pixel the colour and depth of the nearest rectangle covering its centre (LESS against
 * a depth cleared to 1.0), else the clear colour (front to back, each pixel written once). Depths are k / 2^23 for a shuffled k in 1..n (exact floats in
 * (0, 0.5]), so no two rectangles tie and the picture does not depend on the order they are drawn in.
 */
#ifndef VKG6_SCENE_H
#define VKG6_SCENE_H

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define VKG6_CLEAR_RGBA 0xff180c06u /* R 6, G 12, B 24, A 255: R in the low byte, as an R8G8B8A8 target stores it */

struct vkg6_rect { uint32_t x0, y0, x1, y1, zbits, color, layer, pad; };

enum vkg6_kind { VKG6_LAYERS, VKG6_SCENE, VKG6_HEAVY };

static uint64_t vkg6_rng;
static uint32_t vkg6_rnd(void)
{
    vkg6_rng ^= vkg6_rng >> 12;
    vkg6_rng ^= vkg6_rng << 25;
    vkg6_rng ^= vkg6_rng >> 27;
    return (uint32_t)((vkg6_rng * 0x2545F4914F6CDD1Dull) >> 32);
}
static uint32_t vkg6_rnd_in(uint32_t lo, uint32_t hi) { return lo + vkg6_rnd() % (hi - lo + 1u); } /* lo..hi */
static float vkg6_f(uint32_t u) { float f; memcpy(&f, &u, 4); return f; }
static uint32_t vkg6_u(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }

/* A rectangle of at least min_w x min_h (at least 1 x 1) inside w x h. */
static void vkg6_rect_in(struct vkg6_rect *r, uint32_t w, uint32_t h, uint32_t min_w, uint32_t min_h)
{
    const uint32_t rw = vkg6_rnd_in(min_w ? min_w : 1u, w), rh = vkg6_rnd_in(min_h ? min_h : 1u, h);
    r->x0 = vkg6_rnd_in(0, w - rw);
    r->y0 = vkg6_rnd_in(0, h - rh);
    r->x1 = r->x0 + rw;
    r->y1 = r->y0 + rh;
}

/* n = per * layers rectangles (per for one layer): in each layer, the first at least 3/5 of it, the others at
 * least 1/32 of it on each side (VKG6_LAYERS, VKG6_SCENE), or every one at least 3/4 of it (VKG6_HEAVY: a scene
 * that fills the parameter buffer). Then the distinct depths and the colours, none the clear colour.
 * Returns NULL without memory. */
static struct vkg6_rect *vkg6_scene(enum vkg6_kind kind, uint32_t seed, uint32_t tag, uint32_t w, uint32_t h,
                                    uint32_t layers, uint32_t per)
{
    const uint32_t n = per * layers;
    struct vkg6_rect *rs = (struct vkg6_rect *)calloc(n ? n : 1u, sizeof *rs);
    uint32_t *perm = (uint32_t *)malloc(sizeof(uint32_t) * (n ? n : 1u));
    if (!rs || !perm) { free(rs); free(perm); return NULL; }
    vkg6_rng = 0x9E3779B97F4A7C15ull ^ ((uint64_t)seed << 17) ^ (uint64_t)tag;
    for (uint32_t l = 0; l < layers; l++)
        for (uint32_t k = 0; k < per; k++) {
            struct vkg6_rect *r = &rs[l * per + k];
            if (kind == VKG6_HEAVY)
                vkg6_rect_in(r, w, h, w * 3u / 4u, h * 3u / 4u);
            else if (k == 0)
                vkg6_rect_in(r, w, h, w * 3u / 5u, h * 3u / 5u);
            else
                vkg6_rect_in(r, w, h, w / 32u, h / 32u);
            r->layer = l;
        }
    for (uint32_t i = 0; i < n; i++) perm[i] = i + 1u;
    for (uint32_t i = n; i > 1; i--) {
        const uint32_t j = vkg6_rnd() % i, t = perm[i - 1];
        perm[i - 1] = perm[j];
        perm[j] = t;
    }
    for (uint32_t i = 0; i < n; i++) {
        rs[i].zbits = vkg6_u((float)perm[i] * (1.0f / 8388608.0f));
        uint32_t c;
        do c = vkg6_rnd(); while (c == VKG6_CLEAR_RGBA);
        rs[i].color = c;
        rs[i].pad = 0;
    }
    free(perm);
    return rs;
}

/* The expected picture, layer by layer, rows top first: colour (RGBA8 words) and depth (float32). Front to back:
 * the rectangles of a layer in increasing depth, and per row a skip list of the pixels still clear (next[x]: the
 * first clear pixel at or after x), so every pixel is written once by the nearest rectangle covering it. Costs
 * about rows x (rectangles + width), not the sum of the areas. Returns 0, or -1 without memory. */
static const struct vkg6_rect *vkg6_sort_rs;
static int vkg6_by_layer_depth(const void *a, const void *b)
{
    const struct vkg6_rect *x = &vkg6_sort_rs[*(const uint32_t *)a], *y = &vkg6_sort_rs[*(const uint32_t *)b];
    if (x->layer != y->layer) return x->layer < y->layer ? -1 : 1;
    return x->zbits < y->zbits ? -1 : x->zbits > y->zbits; /* positive floats: bit order is value order */
}
static uint32_t vkg6_find(uint32_t *next, uint32_t x)
{
    while (next[x] != x) {
        next[x] = next[next[x]];
        x = next[x];
    }
    return x;
}
static int vkg6_expect(const struct vkg6_rect *rs, uint32_t n, uint32_t w, uint32_t h, uint32_t layers, uint32_t *col,
                       float *dep)
{
    const size_t px = (size_t)w * h * layers;
    for (size_t i = 0; i < px; i++) { col[i] = VKG6_CLEAR_RGBA; dep[i] = 1.0f; }
    uint32_t *order = (uint32_t *)malloc(sizeof(uint32_t) * (n ? n : 1u));
    uint32_t *next = (uint32_t *)malloc(sizeof(uint32_t) * ((size_t)w + 1u));
    if (!order || !next) { free(order); free(next); return -1; }
    for (uint32_t i = 0; i < n; i++) order[i] = i;
    vkg6_sort_rs = rs;
    qsort(order, n, sizeof *order, vkg6_by_layer_depth);
    for (uint32_t k0 = 0; k0 < n;) {
        const uint32_t l = rs[order[k0]].layer;
        uint32_t k1 = k0;
        while (k1 < n && rs[order[k1]].layer == l) k1++;
        for (uint32_t y = 0; y < h; y++) {
            for (uint32_t x = 0; x <= w; x++) next[x] = x;
            const size_t row = ((size_t)l * h + y) * w;
            for (uint32_t k = k0; k < k1; k++) {
                const struct vkg6_rect *r = &rs[order[k]];
                if (y < r->y0 || y >= r->y1) continue;
                for (uint32_t x = vkg6_find(next, r->x0); x < r->x1; x = vkg6_find(next, x)) {
                    col[row + x] = r->color;
                    dep[row + x] = vkg6_f(r->zbits);
                    next[x] = x + 1u;
                }
            }
        }
        k0 = k1;
    }
    free(order);
    free(next);
    return 0;
}

#endif /* VKG6_SCENE_H */
