/* SPDX-License-Identifier: MIT */
/*
 * vkg6_scene_check -- runs on the build host (no GPU): vkg6's scenes and expected pictures checked before they
 * judge a GPU.
 *   - every scene session 191 runs (vkg6_scene, the same arguments): rectangles inside their layer, non-empty,
 *     distinct depths, no colour equal to the clear colour; how much each covers;
 *   - the expected picture (vkg6_expect) against a rasteriser that draws what vkg6's vertex shader emits: the six
 *     vertices of each rectangle in its order, through the shader's float arithmetic and the viewport transform
 *     (fp32), two triangles under the top-left fill rule, depth LESS against 1.0 -- for the full target and for the
 *     split passes (S/T x S/T viewports offset by -tx*T, -ty*T) the agx16kmd reference uses. Equal pictures mean
 *     no pixel centre lies on an outer edge, which is why the picture is exact on any conformant rasteriser;
 *   - optional previews (PPM) of the pictures.
 *
 *   cc -std=c99 -O2 -o vkg6_scene_check vkg6_scene_check.c && ./vkg6_scene_check [PREVIEW_DIR]
 */
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "vksha256.h"
#include "vkg6_scene.h"

static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAIL "); } else printf("ok   "); printf(__VA_ARGS__); printf("\n"); } while (0)

/* Twice the signed area of (a, b, p); the triangle's edges with top-left ties (y down, as Vulkan's framebuffer). */
static double edge(const float *a, const float *b, double px, double py)
{
    return ((double)b[0] - a[0]) * (py - a[1]) - ((double)b[1] - a[1]) * (px - a[0]);
}
static int top_left(const float *a, const float *b, double area_sign)
{
    /* with the triangle oriented so that inside is positive: a top edge is horizontal going "right" in that
     * orientation, a left edge goes "down" */
    const double dx = ((double)b[0] - a[0]) * area_sign, dy = ((double)b[1] - a[1]) * area_sign;
    return (dy == 0 && dx < 0) || dy > 0;
}

/* Draw rectangle r as vkg6_rect.vert emits it into a tw x th tile whose viewport is (vx, vy, W, H). */
static void raster_rect(const struct vkg6_rect *r, uint32_t W, uint32_t H, float vx, float vy, uint32_t tw,
                        uint32_t th, uint32_t layer_h, uint32_t *col, float *dep)
{
    float v[6][2];
    const float sx = 2.0f / (float)W, sy = 2.0f / (float)H;
    for (uint32_t i = 0; i < 6; i++) {
        const int right = i == 1 || i == 4 || i == 5, down = i == 2 || i == 3 || i == 5;
        const float x = (float)(right ? r->x1 : r->x0), y = (float)(down ? r->y1 : r->y0);
        const float nx = x * sx - 1.0f, ny = y * sy - 1.0f;                 /* the shader's arithmetic, fp32 */
        v[i][0] = nx * (0.5f * (float)W) + (vx + 0.5f * (float)W);          /* the viewport transform, fp32 */
        v[i][1] = ny * (0.5f * (float)H) + (vy + 0.5f * (float)H);
    }
    const float z = vkg6_f(r->zbits);
    for (int t = 0; t < 2; t++) {
        const float *a = v[3 * t], *b = v[3 * t + 1], *c = v[3 * t + 2];
        const double area = edge(a, b, c[0], c[1]);
        if (area == 0) continue;
        const double sgn = area > 0 ? 1 : -1;
        const int tl0 = top_left(a, b, sgn), tl1 = top_left(b, c, sgn), tl2 = top_left(c, a, sgn);
        float minx = a[0], maxx = a[0], miny = a[1], maxy = a[1];
        const float *pts[3] = {a, b, c};
        for (int k = 1; k < 3; k++) {
            if (pts[k][0] < minx) minx = pts[k][0];
            if (pts[k][0] > maxx) maxx = pts[k][0];
            if (pts[k][1] < miny) miny = pts[k][1];
            if (pts[k][1] > maxy) maxy = pts[k][1];
        }
        int x0 = (int)minx - 1, x1 = (int)maxx + 1, y0 = (int)miny - 1, y1 = (int)maxy + 1;
        if (x0 < 0) x0 = 0;
        if (y0 < 0) y0 = 0;
        if (x1 > (int)tw) x1 = (int)tw;
        if (y1 > (int)th) y1 = (int)th;
        for (int y = y0; y < y1; y++)
            for (int x = x0; x < x1; x++) {
                const double px = x + 0.5, py = y + 0.5;
                const double e0 = edge(a, b, px, py) * sgn, e1 = edge(b, c, px, py) * sgn, e2 = edge(c, a, px, py) * sgn;
                if (!((e0 > 0 || (e0 == 0 && tl0)) && (e1 > 0 || (e1 == 0 && tl1)) && (e2 > 0 || (e2 == 0 && tl2))))
                    continue;
                const size_t i = ((size_t)r->layer * layer_h + (size_t)y) * tw + (size_t)x;
                if (z < dep[i]) { dep[i] = z; col[i] = r->color; }
            }
    }
}

static void write_ppm(const char *dir, const char *name, const uint32_t *col, uint32_t w, uint32_t h, uint32_t step)
{
    if (!dir) return;
    char path[1024];
    snprintf(path, sizeof path, "%s/%s.ppm", dir, name);
    FILE *f = fopen(path, "wb");
    if (!f) return;
    fprintf(f, "P6\n%u %u\n255\n", w / step, h / step);
    for (uint32_t y = 0; y < h; y += step)
        for (uint32_t x = 0; x < w; x += step) {
            const uint32_t c = col[(size_t)y * w + x];
            unsigned char rgb[3] = {(unsigned char)c, (unsigned char)(c >> 8), (unsigned char)(c >> 16)};
            fwrite(rgb, 1, 3, f);
        }
    fclose(f);
}

/* The painter's algorithm, the obvious way (every rectangle's every pixel): vkg6_expect must give the same. */
static void expect_naive(const struct vkg6_rect *rs, uint32_t n, uint32_t w, uint32_t h, uint32_t layers, uint32_t *col,
                         float *dep)
{
    const size_t px = (size_t)w * h * layers;
    for (size_t i = 0; i < px; i++) { col[i] = VKG6_CLEAR_RGBA; dep[i] = 1.0f; }
    for (uint32_t k = 0; k < n; k++) {
        const struct vkg6_rect *r = &rs[k];
        const float z = vkg6_f(r->zbits);
        for (uint32_t y = r->y0; y < r->y1; y++) {
            const size_t row = ((size_t)r->layer * h + y) * w;
            for (uint32_t x = r->x0; x < r->x1; x++)
                if (z < dep[row + x]) { dep[row + x] = z; col[row + x] = r->color; }
        }
    }
}

struct cfg { const char *name; enum vkg6_kind kind; uint32_t tag, size, layers, per, split; int raster; };

int main(int argc, char **argv)
{
    const char *dir = argc > 1 ? argv[1] : NULL;
    /* session 191's runs (s191.ps1): tag = vkg6's enum test (cube 1, array 2, pb 3; ts 4 with tag 0x75) */
    const struct cfg cfgs[] = {
        {"cube", VKG6_LAYERS, 1, 256, 6, 8, 1, 1},
        {"array", VKG6_LAYERS, 2, 32, 2048, 2, 1, 1},
        {"pb-4096", VKG6_SCENE, 3, 4096, 1, 96, 1, 0},
        {"pb-8192", VKG6_SCENE, 3, 8192, 1, 96, 1, 0},
        {"pb-heavy-4096", VKG6_HEAVY, 3, 4096, 1, 1024, 1, 0},
        {"ts", VKG6_SCENE, 0x75, 256, 1, 2, 1, 1},
        /* the rasteriser on pb-sized scenes, scaled down, whole and split (as the agx16kmd reference draws) */
        {"pb-1024-split4", VKG6_SCENE, 3, 1024, 1, 96, 4, 1},
        {"heavy-1024-split8", VKG6_HEAVY, 3, 1024, 1, 192, 8, 1},
        {"pb-2048", VKG6_SCENE, 3, 2048, 1, 96, 1, 1},
    };
    for (size_t c = 0; c < sizeof cfgs / sizeof cfgs[0]; c++) {
        const struct cfg *g = &cfgs[c];
        const uint32_t w = g->size, h = g->size, L = g->layers, n = g->per * L;
        struct vkg6_rect *rs = vkg6_scene(g->kind, 1, g->tag, w, h, L, g->per);
        if (!rs) { printf("no memory\n"); return 2; }
        int inside = 1, colours = 1, distinct = 1;
        for (uint32_t i = 0; i < n; i++) {
            const struct vkg6_rect *r = &rs[i];
            inside &= r->x0 < r->x1 && r->y0 < r->y1 && r->x1 <= w && r->y1 <= h && r->layer < L;
            colours &= r->color != VKG6_CLEAR_RGBA;
            const float z = vkg6_f(r->zbits);
            distinct &= z > 0.0f && z <= 0.5f;
        }
        /* depths distinct: sort the bit patterns */
        uint32_t *zs = malloc(sizeof(uint32_t) * n);
        for (uint32_t i = 0; i < n; i++) zs[i] = rs[i].zbits;
        for (uint32_t i = 1; i < n; i++) { /* insertion sort is enough for n up to 4096 */
            uint32_t v = zs[i], j = i;
            while (j && zs[j - 1] > v) { zs[j] = zs[j - 1]; j--; }
            zs[j] = v;
        }
        for (uint32_t i = 1; i < n; i++) distinct &= zs[i] != zs[i - 1];
        free(zs);
        const size_t px = (size_t)w * h * L;
        uint32_t *col = malloc(4 * px), *rc = malloc(4 * px);
        float *dep = malloc(4 * px), *rd = malloc(4 * px);
        if (!col || !rc || !dep || !rd) { printf("no memory\n"); return 2; }
        if (vkg6_expect(rs, n, w, h, L, col, dep)) { printf("no memory\n"); return 2; }
        expect_naive(rs, n, w, h, L, rc, rd);
        {
            uint64_t dc = 0, dd = 0;
            for (size_t i = 0; i < px; i++) { dc += rc[i] != col[i]; dd += vkg6_u(rd[i]) != vkg6_u(dep[i]); }
            CHECK(dc == 0 && dd == 0, "%s: front to back (vkg6_expect) equals the painter's algorithm (%llu colour, "
                  "%llu depth words differ)", g->name, (unsigned long long)dc, (unsigned long long)dd);
        }
        uint64_t covered = 0;
        for (size_t i = 0; i < px; i++) covered += col[i] != VKG6_CLEAR_RGBA;
        char hc[65], hd[65];
        vksha256_hex(col, 4 * px, hc);
        vksha256_hex(dep, 4 * px, hd);
        CHECK(inside && colours && distinct && covered > 0 && covered < px,
              "%s: %u rectangles in %ux%u x%u, inside, distinct depths, no clear colour; %.1f%% covered; colour %.16s "
              "depth %.16s", g->name, n, w, h, L, inside && colours && distinct ? 100.0 * covered / px : 0.0, hc, hd);
        if (g->raster) {
            const uint32_t T = g->split, tw = w / T, th = h / T;
            uint32_t *tc = malloc(4 * (size_t)tw * th * L);
            float *td = malloc(4 * (size_t)tw * th * L);
            for (uint32_t ty = 0; ty < T; ty++)
                for (uint32_t tx = 0; tx < T; tx++) {
                    for (size_t i = 0; i < (size_t)tw * th * L; i++) { tc[i] = VKG6_CLEAR_RGBA; td[i] = 1.0f; }
                    for (uint32_t k = 0; k < n; k++)
                        raster_rect(&rs[k], w, h, -(float)(tx * tw), -(float)(ty * th), tw, th, th, tc, td);
                    for (uint32_t l = 0; l < L; l++)
                        for (uint32_t y = 0; y < th; y++) {
                            memcpy(rc + ((size_t)l * h + ty * th + y) * w + tx * tw, tc + ((size_t)l * th + y) * tw, 4 * (size_t)tw);
                            memcpy(rd + ((size_t)l * h + ty * th + y) * w + tx * tw, td + ((size_t)l * th + y) * tw, 4 * (size_t)tw);
                        }
                }
            free(tc);
            free(td);
            uint64_t wc = 0, wd = 0;
            for (size_t i = 0; i < px; i++) { wc += rc[i] != col[i]; wd += vkg6_u(rd[i]) != vkg6_u(dep[i]); }
            CHECK(wc == 0 && wd == 0, "%s: the rasteriser (top-left rule, fp32 viewport, %ux%u pass(es) of %ux%u) "
                  "draws exactly the expected picture (%llu colour, %llu depth words differ)", g->name, T, T, tw, th,
                  (unsigned long long)wc, (unsigned long long)wd);
        }
        if (dir) {
            const uint32_t step = w > 512 ? w / 512 : 1;
            char name[64];
            for (uint32_t l = 0; l < (L < 6 ? L : 6); l++) {
                snprintf(name, sizeof name, "%s-l%u", g->name, l);
                write_ppm(dir, name, col + (size_t)l * w * h, w, h, step);
            }
        }
        free(col); free(rc); free(dep); free(rd); free(rs);
    }
    printf("%s (%d failures)\n", fails ? "FAILED" : "PASSED", fails);
    return fails != 0;
}
