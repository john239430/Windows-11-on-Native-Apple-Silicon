/* SPDX-License-Identifier: MIT
 *
 * G16 25G83 render encoders. Port of aurora-silicon/linux g16/encode.rs (Geometry, barrier,
 * prog_addr/prog_rsrc), encode/render.rs (encode_ta_rt/encode_fs_rt with StageRt::DISABLED,
 * fill_scene, scene_render, initbm, render_attachments_for, append_fs_timestamp_copies) and
 * fw/work.rs (V25G83, G16G); GPL-2.0-only OR MIT, used under MIT. Every store below is the
 * Rust one in the same order; checked against aurora's fixtures by tests/agx16_render_check.c.
 */
#include "agx16_render.h"

/* Packed 16-bit tiler hardware configuration fields written to TA 0x1c051. */
#define TA_TILER_CONFIG (0x0003ull | (0x006bull << 16) | (0x0012ull << 32) | (0x003aull << 48))
/* Default render cache configuration written to TA 0x1c8f8 and FS 0x100b8. */
#define RENDER_CACHE_CONFIG 0x8860ull
/* Default ISP control word (FS 0x15049, work +0x9d0). */
#define FS_ISP_CTRL_DEFAULT 0x100000ull
/* Default ZLS per-lane sample mask (FS 0x15349, work +0x940). */
#define FS_ZLS_SAMPLE_MASK_DEFAULT 0x04040404ull
/* UMA page-table cache policy word for G16G render: min 0x20, mid 0x40, max 0x60. */
#define G16G_RENDER_UMA_PTC (0x20ull | (0x40ull << 16) | (0x60ull << 32))
/* DUPM resource control: lower 1, upper 2. */
#define DEFAULT_DUPM_CONTROL (1ull | (2ull << 32))
#define STAGE_CTRL_DEFAULT 0x1cull
#define TILE_STATE_BASE_G15 0x36011ull
#define TILE_STATE_BASE_G16 0x3717full
#define TILE_STATE_ENABLE_BIT (1ull << 37)
/* StageRt::DISABLED */
#define RT_STACK  8ull
#define RT_WINDOW 0xff0000ull
#define OP_END    0x40000002u
#define REG_RECORD 12u

static const uint32_t ta_sel[66] = {
   0x1748,  0x10141, 0x1c039, 0x1c9c8, 0x1c0a1, 0x1c031, 0x1c9c0, 0x1c051, 0x1c061, 0x10149,
   0x10139, 0x10111, 0x1c9b0, 0x10119, 0x1c9b8, 0x1c958, 0x1c950, 0x1c930, 0x1c880, 0x1c079,
   0x1c9d8, 0x10151, 0x1c199, 0x1c1a1, 0x1c1a9, 0x1c1b1, 0x1c1b9, 0x1c8f8, 0x1c0b1, 0x1c850,
   0x10131, 0x10121, 0x10129, 0x101b9, 0x1c069, 0x1c071, 0x1c081, 0x1c0a9, 0x10171, 0x10169,
   0xa309,  0x1c8e0, 0x1c8e8, 0x1c898, 0x101e1, 0x1c9e8, 0x1a099, 0x1a0a1, 0x1a069, 0x1a071,
   0x1a0c9, 0x1a0d1, 0x101c9, 0xd471,  0x1a0f1, 0x10799, 0x1c830, 0x1ca30, 0x16c39, 0x1c910,
   0xa5a1,  0xd419,  0x1ca10, 0x14a1,  0xa349,  0x10061,
};

static const uint32_t fs_sel[82] = {
   0x1739,  0x10009, 0x15379, 0x15381, 0x15369, 0x15371, 0x15131, 0x15139, 0x100a1, 0x15069,
   0x15071, 0x16058, 0x10019, 0x100b1, 0x16030, 0x100d9, 0xa301,  0x10791, 0x16098, 0x15109,
   0x15101, 0x15021, 0x15211, 0x15049, 0x10051, 0x15321, 0x15301, 0x15309, 0x15311, 0x15319,
   0x15349, 0x15351, 0x15329, 0x15331, 0x15339, 0x15341, 0x15231, 0x15221, 0x15239, 0x15229,
   0x15401, 0x15421, 0x15409, 0x15429, 0x153c1, 0x15411, 0x153c9, 0x15431, 0x153d1, 0x15419,
   0x153d9, 0x15439, 0x16429, 0x16060, 0x16431, 0x10039, 0x16020, 0x16451, 0x15359, 0x100b8,
   0x16461, 0x16090, 0x101e9, 0x160a8, 0x16068, 0x1a0a9, 0x1a0b1, 0x1a079, 0x1a081, 0x1a0d9,
   0x1a0e1, 0x101c1, 0xd469,  0x1a0f9, 0xa5a9,  0xd429,  0x160e0, 0x1499,  0xa341,  0x1c838,
   0x1ca28, 0x10069,
};

/* Bounded little-endian stores: like aurora's put*, a store past `len` is dropped. Not inlined:
 * there are a few hundred call sites, and aura's stage-1 image has a hard size limit. */
#define NOINLINE __attribute__((noinline))
static NOINLINE void put(uint8_t *b, size_t len, size_t off, const uint8_t *v, size_t n)
{
   if (off <= len && n <= len - off)
      agx16_memcpy(b + off, v, n);
}
static NOINLINE void p8(uint8_t *b, size_t len, size_t off, uint8_t v) { put(b, len, off, &v, 1); }
static NOINLINE void p16(uint8_t *b, size_t len, size_t off, uint16_t v)
{
   uint8_t t[2] = {(uint8_t)v, (uint8_t)(v >> 8)};
   put(b, len, off, t, 2);
}
static NOINLINE void p32(uint8_t *b, size_t len, size_t off, uint32_t v)
{
   uint8_t t[4];
   for (int i = 0; i < 4; i++)
      t[i] = (uint8_t)(v >> (8 * i));
   put(b, len, off, t, 4);
}
static NOINLINE void p64(uint8_t *b, size_t len, size_t off, uint64_t v)
{
   uint8_t t[8];
   for (int i = 0; i < 8; i++)
      t[i] = (uint8_t)(v >> (8 * i));
   put(b, len, off, t, 8);
}

static uint64_t div_round_up(uint64_t n, uint64_t d) { return (n + d - 1) / d; }
static uint64_t align_up(uint64_t n, uint64_t a) { return (n + (a - 1)) & ~(a - 1); }
/* 32-bit compact pointer of a GVA in the compact window. */
static uint64_t compact(uint64_t gva) { return gva - 0x1000000000ull; }

static uint32_t ilog2_u32(uint32_t v)
{
   uint32_t r = 0;
   while (v >>= 1)
      r++;
   return r;
}

void agx16_render_geometry(struct agx16_geometry *g, const struct agx16_cmd_render *u,
                           uint64_t heap, uint32_t num_clusters, uint32_t gpu_generation)
{
   const uint32_t w = u->width_px, h = u->height_px, l = u->layers;
   const bool empty = (u->flags & AGX16_RENDER_PROCESS_EMPTY_TILES) != 0;
   const uint32_t log2s = ilog2_u32(u->samples ? u->samples : 1);

   agx16_memset(g, 0, sizeof(*g));
   g->tx = (uint32_t)div_round_up(w, 32);
   g->ty = (uint32_t)div_round_up(h, 32);
   g->bx = (uint32_t)align_up(div_round_up(g->tx, 4), 4);
   g->by = (uint32_t)align_up(div_round_up(g->ty, 4), 4);
   g->sx = g->bx * (u->utile_width_px == 16 ? 2 : 1);
   g->sy = g->by * (u->utile_height_px == 16 ? 2 : 1);
   g->e = (4ull * g->sx) * (4ull * g->sy);
   g->pixels = (w - 1) | (h - 1) << 16;
   g->screen = (g->tx - 1) | (g->ty - 1) << 12;
   g->x_blocks = (uint64_t)g->bx << 10 | (uint64_t)g->bx << 18 | (3ull * g->bx);
   g->y_blocks = (uint64_t)g->by << 18 | (uint64_t)g->by << 10 | (3ull * g->by);
   g->blocks = g->bx * g->by;
   g->tiles = g->tx * g->ty;
   g->region_stride = (uint32_t)(5 * g->e / 64);
   g->tpc_stride = (uint32_t)(g->e / 8);
   g->isp_blocks = ((g->sx & 0x3fd) << 16) | (g->sy & 0x3fd);
   const uint32_t utile_w = u->utile_width_px == 32 ? 0x2000 : 0x1000;
   const uint32_t utile_h = u->utile_height_px == 32 ? 0x8000 : 0x4000;
   g->utile_config = utile_w | utile_h | log2s;
   g->tilemap_bytes = align_up(5 * g->e * l, 0x1000);
   g->tpc_bytes = (uint64_t)(num_clusters ? num_clusters : 1) * g->e * 8 * l;
   g->layer_metadata = heap + (l > 1 ? 0x200 : 0);
   g->layer_mode = l == 1 ? 0x8000 : 0xc000 | (empty ? 0x2000 : 0x1000) | (l - 1);
   g->tilebuffer_control =
      (uint32_t)div_round_up((uint64_t)u->sample_size_B * u->utile_width_px * u->utile_height_px *
                                u->samples,
                             2048) |
      log2s << 17;
   g->tile_mode = 0x280 | (l > 1 ? 1 : 0) | (empty ? 1u << 16 : 0);
   const bool few = (u->flags & AGX16_RENDER_FEW_PRIMITIVES) != 0;
   g->isp_control = 0xc000 | (u->flags & AGX16_RENDER_DBIAS_IS_INT) | (few ? 1 : 0);
   g->native_tiles = (gpu_generation < 16 ? TILE_STATE_BASE_G15 : TILE_STATE_BASE_G16) |
                     (uint64_t)(l > 1) << 32 | (uint64_t)(uint32_t)(g->tx - 1) << 44 |
                     (uint64_t)(uint32_t)(g->ty - 1) << 53 | TILE_STATE_ENABLE_BIT |
                     (uint64_t)(g->utile_config & 0xf000) << 28;
}

static uint64_t prog_addr(uint64_t usc_base, const struct agx16_bg_eot *p)
{
   return usc_base + (uint64_t)(p->usc & ~63u);
}

static uint64_t prog_rsrc(const struct agx16_cmd_render *u, const struct agx16_bg_eot *p, uint32_t hi)
{
   if (u->flags & AGX16_RENDER_RSRC_SPEC_HI)
      return (uint64_t)hi << 32 | p->rsrc_spec;
   return p->rsrc_spec;
}

/* Register records (selector u32, value u64) from dst+off; returns the count. */
static uint16_t regs(uint8_t *b, size_t len, size_t off, const uint32_t *sel, const uint64_t *val,
                     unsigned n)
{
   for (unsigned i = 0; i < n; i++) {
      p32(b, len, off + REG_RECORD * i, sel[i]);
      p64(b, len, off + REG_RECORD * i + 4, val[i]);
   }
   return (uint16_t)n;
}

static uint64_t scene_list_va(const struct agx16_render_refs *r, const struct agx16_pass_refs *p)
{
   return p->scene_list ? p->scene_list : r->scene_list;
}

static void metadata(uint8_t *w, size_t len, size_t off, const struct agx16_render_refs *r,
                     unsigned engine, uint32_t target)
{
   p64(w, len, off, r->user_stamp[engine]);
   p64(w, len, off + 8, r->fw_stamp[engine]);
   p32(w, len, off + 0x10, target);
   p32(w, len, off + 0x14, r->event[engine]);
   p32(w, len, off + 0x1c, 1);
   p32(w, len, off + 0x20, r->uuid);
}

static void inline_uma(uint8_t *q, size_t len, size_t off, const struct agx16_render_refs *r,
                       unsigned engine)
{
   p64(q, len, off, r->uma_mgr[0]);
   p64(q, len, off + 0x18, r->uma_gpu + (engine == 0 ? 0x100 : 0x200));
   p64(q, len, off + 0x28, r->counter[engine]);
   p32(q, len, off + 0x30, r->event[engine]);
   p8(q, len, off + 0x34, (uint8_t)engine); /* V25G83: inline_uma_engine_byte */
}

static void timestamps(uint8_t *q, size_t len, size_t off, uint64_t work, uint64_t queue, bool user,
                       uint32_t uuid, unsigned engine, size_t auxiliary)
{
   const size_t control = engine == 0 ? 0x8c0 : 0xc08, pair = engine == 0 ? 0x8c8 : 0xc10;
   const size_t context = engine == 0 ? 0x83c : 0xb84, user_pair = engine == 0 ? 0x8d8 : 0xc20;
   for (int end = 0; end < 2; end++) {
      const size_t base = off + (end ? 0x50 : 0);
      p32(q, len, base, end ? 3 : 0x80000003u);
      p64(q, len, base + 4, work + control);
      p64(q, len, base + 0xc, work + pair);
      p64(q, len, base + 0x14, work + pair + (end ? 8 : 0));
      p64(q, len, base + 0x1c, queue);
      p64(q, len, base + 0x24, user ? work + user_pair : 0);
      p64(q, len, base + 0x2c, work + auxiliary);
      p64(q, len, base + 0x34, work + context);
      p64(q, len, base + 0x44, uuid);
   }
   p32(q, len, off + 0x4c, 1);
}

static void internal_pair(uint8_t *w, size_t len, const struct agx16_pass_refs *p, unsigned engine,
                          const uint64_t ts[4])
{
   const size_t off = engine == 0 ? 0x8c8 : 0xc10;
   const uint64_t result = p->scene + AGX16_SCENE_ITS + 0x20ull * engine;
   p64(w, len, off, result);
   p64(w, len, off + 8, result + 8);
   p64(w, len, off + 0x10, ts[2 * engine]);
   p64(w, len, off + 0x18, ts[2 * engine + 1]);
}

void agx16_encode_ta(const struct agx16_render_refs *r, const struct agx16_pass_refs *p,
                     const struct agx16_cmd_render *u, const uint64_t ts_va[4], uint32_t ctx,
                     uint32_t target, const struct agx16_geometry *geo,
                     uint8_t w[AGX16_TA_WORK_SIZE], uint8_t q[AGX16_TA_SEQ_SIZE])
{
   const size_t wl = AGX16_TA_WORK_SIZE, ql = AGX16_TA_SEQ_SIZE;
   agx16_memset(w, 0, wl);
   agx16_memset(q, 0, ql);
   const uint64_t scratch = p->scene_user_gva;
   const uint64_t scratch_word =
      1 | ((scratch + ((scratch & (1ull << 42)) ? 0 : 0x7000000000ull)) & 0x7ffffffffeull) |
      ((scratch & (1ull << 42)) >> 3);
   const uint64_t sl = compact(scene_list_va(r, p));
   const uint64_t val[66] = {
      1,
      0x200,
      compact(p->tilemap_gva),
      compact(p->tilemap_gva),
      compact(p->tpc_gva),
      compact(p->heap_gva) | 1ull << 63,
      compact(p->heap_gva) | 1ull << 63,
      TA_TILER_CONFIG,
      1,
      geo->utile_config,
      u->ppp_multisamplectl,
      compact(p->pre_gva[0]),
      compact(p->pre_gva[0]),
      compact(p->pre_gva[1]),
      compact(p->pre_gva[1]),
      1,
      compact(p->pre_gva[2]) | 1ull << 50,
      0,
      compact(u->vdm_ctrl_stream_base) & ~3ull,
      compact(geo->layer_metadata),
      compact(geo->layer_metadata),
      0, 0, 0, 0, 0, 0,
      RENDER_CACHE_CONFIG,
      geo->region_stride,
      geo->region_stride,
      0x88,
      2 | (u->ppp_ctrl & 0x201),
      geo->pixels,
      geo->screen,
      geo->x_blocks,
      geo->y_blocks,
      geo->blocks,
      geo->tpc_stride,
      0x100,
      geo->layer_mode,
      0,
      ~0ull,
      ~0ull,
      0,
      STAGE_CTRL_DEFAULT,
      0,
      0, 0, 0, 0, 0, 0, /* ray-query intersection words */
      0,                /* size */
      0,                /* tail */
      RT_STACK,
      RT_WINDOW,
      r->parameter_id,
      sl,
      sl,
      scratch_word,
      G16G_RENDER_UMA_PTC,
      DEFAULT_DUPM_CONTROL,
      r->uuid,
      r->uuid,
      r->uuid,
      r->usc_base,
   };
   const uint16_t count = regs(w, wl, AGX16_TA_REGS, ta_sel, val, 66);
   p64(w, wl, 4, r->counter[0]);
   p32(w, wl, 0xc, ctx);
   p64(w, wl, 0x10, r->notifier);
   p32(w, wl, 0x18, r->parameter_id);
   p64(w, wl, 0x20, r->pb_mgr);
   p64(w, wl, 0x28, p->scene);
   p64(w, wl, 0x30, p->scene + 0x100);
   p64(w, wl, 0x740, p->ta_work_gva + 0x40);
   p16(w, wl, 0x748, count);
   p16(w, wl, 0x74a, (uint16_t)(count * 12));
   p64(w, wl, 0x760, p->tpc_fw); /* V25G83: the firmware VA */
   p64(w, wl, AGX16_TA_TPC_BYTES, geo->tpc_bytes);
   p64(w, wl, 0x770, p->ta_seq);
   p32(w, wl, 0x778, AGX16_TA_SEQ_SIZE);
   p32(w, wl, 0x77c, r->event[1]);
   p32(w, wl, 0x780, target);
   p64(w, wl, 0x7a8, compact(p->pre_gva[0]));
   metadata(w, wl, 0x878, r, 0, target);
   internal_pair(w, wl, p, 0, ts_va);
   p64(w, wl, 0x8fe, r->uma_mgr[0]);
   p8(w, wl, 0x906, 1);
   p64(w, wl, 0x90f, r->uma_aux[0]);
   p8(w, wl, AGX16_TA_GENERATION, r->generation);

   const uint64_t work = p->ta_work;
   p32(q, ql, 0, 5);
   p64(q, ql, 0x14, work + 0x40);
   p64(q, ql, 0x1c, r->pb_mgr);
   p64(q, ql, 0x24, p->scene);
   p64(q, ql, 0x2c, r->activity[0]);
   p64(q, ql, 0x34, r->qinfo[0]);
   p64(q, ql, 0x3c, work + 0x85c);
   p32(q, ql, 0x44, ctx);
   p32(q, ql, 0x48, 1);
   p32(q, ql, 0x50, r->parameter_id);
   p64(q, ql, 0x64, work + 0x784);
   p64(q, ql, 0x6c, work + 0x8a8);
   p32(q, ql, 0x7c, r->uuid);
   p32(q, ql, AGX16_TA_START_SCS, 0);
   inline_uma(q, ql, 0x190, r, 0);
   timestamps(q, ql, 0x1cc, work, r->qinfo[0], ts_va[0] || ts_va[1], r->uuid, 0, AGX16_TA_AUXILIARY);
   const size_t f = AGX16_TA_FINALIZE;
   p32(q, ql, f, 6);
   p64(q, ql, f + 4, p->scene);
   p64(q, ql, f + 0xc, r->pb_mgr);
   p64(q, ql, f + 0x14, r->activity[0]);
   p64(q, ql, f + 0x1c, r->qinfo[0]);
   p64(q, ql, f + 0x24, work + 0x85c);
   p32(q, ql, f + 0x2c, ctx);
   p64(q, ql, f + 0x34, work + 0x784);
   p32(q, ql, f + 0x40, r->uuid);
   p64(q, ql, f + 0x48, r->fw_stamp[0]);
   p32(q, ql, f + 0x50, target);
   p64(q, ql, f + 0x78, p->ta_seq + 0x190);
   p32(q, ql, f + 0x80, 0u - (uint32_t)f);
   p64(q, ql, f + 0x85, work + AGX16_TA_COMPLETION);
   p8(q, ql, f + 0x8d, 1);
   p32(q, ql, f + 0x94, OP_END);
}

void agx16_encode_fs(const struct agx16_render_refs *r, const struct agx16_pass_refs *p,
                     const struct agx16_cmd_render *u, const uint64_t ts_va[4], uint32_t ctx,
                     uint64_t usc, uint32_t target, const struct agx16_geometry *geo,
                     uint8_t w[AGX16_FS_WORK_SIZE], uint8_t *q, size_t ql)
{
   const size_t wl = AGX16_FS_WORK_SIZE;
   agx16_memset(w, 0, wl);
   agx16_memset(q, 0, ql);
   const uint64_t val[82] = {
      1,
      geo->utile_config,
      prog_rsrc(u, &u->eot, u->bg_eot_rsrc_spec_hi),
      prog_addr(usc, &u->eot),
      prog_rsrc(u, &u->bg, u->bg_rsrc_spec_hi),
      prog_addr(usc, &u->bg),
      u->isp_merge_upper_x,
      u->isp_merge_upper_y,
      0, 0, 0, 0,
      u->ppp_multisamplectl,
      geo->isp_blocks,
      geo->isp_blocks,
      geo->screen,
      0,
      RT_WINDOW | 1u << 9,
      p->heap_gva & ~63ull,
      u->isp_scissor_base & ~3ull,
      u->isp_dbias_base & ~3ull,
      geo->isp_control,
      (uint64_t)u->height_px << 32 | u->width_px,
      FS_ISP_CTRL_DEFAULT,
      geo->tilebuffer_control,
      u->isp_zls_pixels,
      u->isp_bgobjdepth,
      u->isp_bgobjvals,
      u->isp_oclqry_base & ~15ull,
      u->zls_ctrl,
      FS_ZLS_SAMPLE_MASK_DEFAULT,
      0,
      u->depth.base,
      u->depth.base,
      u->stencil.base,
      u->stencil.base,
      0, 0, 0, 0,
      u->depth.stride,
      u->depth.stride,
      u->stencil.stride,
      u->stencil.stride,
      u->depth.comp_base,
      u->depth.comp_stride,
      u->depth.comp_base,
      u->depth.comp_stride,
      u->stencil.comp_base,
      u->stencil.comp_stride,
      u->stencil.comp_base,
      u->stencil.comp_stride,
      p->tilemap_gva,
      geo->layer_metadata,
      (uint64_t)geo->region_stride << 26,
      geo->tile_mode,
      0, 0, 0,
      RENDER_CACHE_CONFIG,
      p->aux_gva,
      p->aux_gva,
      STAGE_CTRL_DEFAULT,
      0,
      geo->native_tiles,
      0, 0, 0, 0, 0, 0, /* ray-query intersection words */
      0,                /* size */
      0,                /* tail */
      RT_STACK,
      G16G_RENDER_UMA_PTC,
      DEFAULT_DUPM_CONTROL,
      r->uuid,
      r->uuid,
      r->uuid,
      r->parameter_id,
      compact(scene_list_va(r, p)),
      usc,
   };
   const uint16_t count = regs(w, wl, AGX16_FS_REGS, fs_sel, val, 82);
   p32(w, wl, 0, 1);
   p64(w, wl, 4, r->counter[1]);
   p32(w, wl, 0xc, ctx);
   p64(w, wl, 0x14, p->fs_seq);
   p32(w, wl, 0x1c, AGX16_FS_SEQ_SIZE);
   p64(w, wl, 0x20, r->fs_notifier + 0x200);
   p64(w, wl, 0x28, r->pb_mgr);
   p64(w, wl, 0x30, p->scene);
   p64(w, wl, 0x38, p->scene + 0x100);
   p64(w, wl, 0x40, p->tilemap_gva);
   p32(w, wl, 0x50, 1);
   p32(w, wl, 0x54, geo->isp_blocks);
   p32(w, wl, 0x60, (uint32_t)geo->x_blocks);
   p32(w, wl, 0x64, (uint32_t)geo->y_blocks);
   p32(w, wl, 0x68, geo->blocks);
   p32(w, wl, 0x78, geo->tiles);
   p64(w, wl, 0x780, p->fs_work_gva + 0x80);
   p16(w, wl, 0x788, count);
   p16(w, wl, 0x78a, (uint16_t)(count * 12));
   p64(w, wl, 0x7a0, u->isp_dbias_base);
   p64(w, wl, 0x7b0, u->isp_scissor_base);
   p64(w, wl, 0x7c0, u->isp_oclqry_base);
   p64(w, wl, 0x8f8, prog_rsrc(u, &u->bg, u->bg_rsrc_spec_hi));
   p64(w, wl, 0x900, prog_addr(usc, &u->bg));
   p64(w, wl, 0x928, prog_rsrc(u, &u->partial_bg, u->bg_partial_rsrc_spec_hi));
   p64(w, wl, 0x930, prog_addr(usc, &u->partial_bg));
   p64(w, wl, 0x938, u->zls_ctrl);
   p64(w, wl, 0x940, FS_ZLS_SAMPLE_MASK_DEFAULT);
   p64(w, wl, 0x948, u->depth.base);
   p64(w, wl, 0x950, u->depth.stride);
   p64(w, wl, 0x958, u->depth.comp_stride);
   p64(w, wl, 0x960, u->depth.base);
   p64(w, wl, 0x968, u->depth.base);
   p64(w, wl, 0x970, u->depth.comp_base);
   p64(w, wl, 0x978, u->stencil.base);
   p64(w, wl, 0x980, u->stencil.stride);
   p64(w, wl, 0x988, u->stencil.comp_stride);
   p64(w, wl, 0x990, u->stencil.base);
   p64(w, wl, 0x998, u->stencil.base);
   p64(w, wl, 0x9a0, u->stencil.comp_base);
   p64(w, wl, 0x9b8, geo->tilebuffer_control);
   p64(w, wl, 0x9c0, geo->isp_control);
   p64(w, wl, 0x9c8, (uint64_t)u->height_px << 32 | u->width_px);
   p64(w, wl, 0x9d0, FS_ISP_CTRL_DEFAULT);
   p64(w, wl, 0x9d8, geo->tile_mode);
   p64(w, wl, 0x9f4, prog_rsrc(u, &u->eot, u->bg_eot_rsrc_spec_hi));
   p64(w, wl, 0x9fc, prog_addr(usc, &u->eot));
   p64(w, wl, 0xa14, prog_rsrc(u, &u->partial_eot, u->bg_eot_partial_rsrc_spec_hi));
   p64(w, wl, 0xa1c, prog_addr(usc, &u->partial_eot));
   p64(w, wl, 0xa28, (uint64_t)u->isp_bgobjvals << 32 | u->isp_bgobjdepth);
   p64(w, wl, 0xa50, u->isp_zls_pixels);
   metadata(w, wl, 0xbc0, r, 1, target);
   internal_pair(w, wl, p, 1, ts_va);
   p64(w, wl, 0xc46, r->uma_mgr[0]);
   p8(w, wl, 0xc4e, 1);
   p64(w, wl, 0xc57, r->uma_aux[1]);
   p8(w, wl, AGX16_FS_GENERATION, r->generation);
   p8(w, wl, AGX16_FS_FLAG, 1);

   const uint64_t work = p->fs_work;
   p32(q, ql, 0, 7);
   p64(q, ql, 0x14, work + 0x80);
   p64(q, ql, 0x1c, p->scene);
   p64(q, ql, 0x24, r->activity[1]);
   p64(q, ql, 0x2c, work + 0xb70);
   p64(q, ql, 0x34, p->scene + AGX16_FS_SCENE_FIELD);
   p64(q, ql, 0x3c, work + 0xbb0);
   p64(q, ql, 0x44, work + 0xbb4);
   p64(q, ql, 0x4c, r->qinfo[1]);
   p64(q, ql, 0x54, work);
   p32(q, ql, 0x5c, ctx);
   p32(q, ql, 0x60, 1);
   p32(q, ql, 0x68, r->parameter_id);
   p64(q, ql, 0x7c, work + 0xa58);
   p64(q, ql, 0x84, work + 0xbf0);
   p32(q, ql, 0xa0, r->uuid);
   p32(q, ql, AGX16_FS_START_SCS, 0);
   inline_uma(q, ql, 0x1b0, r, 1);
   timestamps(q, ql, AGX16_FS_TS_START, work, r->qinfo[1], ts_va[2] || ts_va[3], r->uuid, 1,
              AGX16_FS_AUXILIARY);
   const size_t f = AGX16_FS_FINALIZE;
   p32(q, ql, f, 8);
   p32(q, ql, f + 4, r->uuid);
   p64(q, ql, f + 0xc, r->fw_stamp[1]);
   p32(q, ql, f + 0x14, target);
   p64(q, ql, f + 0x1c, p->scene);
   p64(q, ql, f + 0x24, r->pb_mgr);
   p32(q, ql, f + 0x2c, 1);
   p64(q, ql, f + 0x30, r->activity[1]);
   p64(q, ql, f + 0x38, work + 0xbb0);
   p64(q, ql, f + 0x40, work + 0xbb4);
   p64(q, ql, f + 0x48, work + 0xb70);
   p64(q, ql, f + 0x50, r->qinfo[1]);
   p64(q, ql, f + 0x58, work);
   p32(q, ql, f + 0x60, ctx);
   p64(q, ql, f + 0x64, work + 0xa58);
   p64(q, ql, f + 0x98, p->fs_seq + 0x1b0);
   p32(q, ql, f + 0xa0, 0u - (uint32_t)f);
   p64(q, ql, f + 0xa5, work + AGX16_FS_COMPLETION);
   p32(q, ql, f + 0xad, 1);
   p8(q, ql, f + 0xb1, 1);
   p32(q, ql, f + 0xb2, r->event[1]);
   p32(q, ql, f + 0xbc, OP_END);
}

void agx16_render_attachments(uint8_t *q, unsigned engine, size_t finalize,
                              const struct agx16_attachment *att, unsigned n)
{
   const size_t len = engine == 0 ? AGX16_TA_SEQ_SIZE : AGX16_FS_SEQ_CAPACITY;
   const size_t base = engine == 0 ? 0x88 : 0xa8;
   const unsigned m = n < 16 ? n : 16;
   for (unsigned i = 0; i < m; i++) {
      const uint64_t start = att[i].pointer & ~127ull;
      const uint64_t end = align_up(att[i].pointer + att[i].size, 128);
      const size_t off = base + 16 * i;
      p64(q, len, off, start);
      p32(q, len, off + 8, (uint32_t)((end - start) / 128));
      p16(q, len, off + 0xc, 0x18);
      p16(q, len, off + 0xe, 1);
   }
   p32(q, len, base + 0x100, m);
   p8(q, len, finalize + (engine == 0 ? 0x84 : 0xa4), n != 0);
}

void agx16_fill_scene(const struct agx16_render_refs *r, const struct agx16_pass_refs *p,
                      uint8_t *out, size_t len)
{
   if (len < AGX16_SCENE_ACTIVE)
      return;
   if (len > AGX16_SCENE_SIZE)
      len = AGX16_SCENE_SIZE;
   agx16_memset(out, 0, len);
   p64(out, len, 0, p->scene_user_gva);
   p64(out, len, 8, p->scratch_fw);
   p64(out, len, 0x28, compact(scene_list_va(r, p)));
   p64(out, len, 0x40, p->scene + 0x200);
   p64(out, len, 0x500, r->uma_submitted);
}

void agx16_initbm(uint8_t x[AGX16_INITBM_SIZE], uint32_t ctx, uint32_t parameter_id,
                  uint64_t pb_mgr, uint32_t target)
{
   agx16_memset(x, 0, AGX16_INITBM_SIZE);
   agx16_put32(x, 0, 6);
   agx16_put32(x, 4, ctx);
   agx16_put32(x, 8, parameter_id);
   agx16_put64(x, 0x14, pb_mgr);
   agx16_put32(x, 0x1c, target);
}

void agx16_render_barrier(uint8_t x[AGX16_RENDER_BARRIER_SIZE], uint64_t stamp_va, uint32_t wait,
                          uint32_t event, uint32_t own, uint32_t type)
{
   agx16_memset(x, 0, AGX16_RENDER_BARRIER_SIZE);
   agx16_put32(x, 0, 4);
   agx16_put64(x, 0x4, stamp_va);
   agx16_put64(x, 0xc, stamp_va);
   agx16_put32(x, 0x14, wait);
   agx16_put32(x, 0x20, event);
   agx16_put32(x, 0x24, own);
   agx16_put32(x, 0x3c, type);
}

void agx16_scene_render(const struct agx16_render_refs *r, const struct agx16_pass_refs *p,
                        const uint64_t ts[4], uint32_t ctx, uint32_t target, bool init,
                        uint8_t *out)
{
   (void)p;
   if (init)
      agx16_initbm(out + 0x300, ctx, r->parameter_id, r->pb_mgr, target);
   agx16_render_barrier(out + 0x340, r->fw_stamp[0], target, r->event[0], target,
                        AGX16_BARRIER_STAMP);
   for (unsigned i = 0; i < 4; i++)
      agx16_put64(out, AGX16_SCENE_ITS + 0x10 + i / 2 * 0x20 + i % 2 * 8, ts[i]);
}

size_t agx16_append_fs_timestamp_copies(uint8_t w[AGX16_FS_WORK_SIZE], uint8_t *q, size_t q_len,
                                        const struct agx16_pass_refs *p, const uint64_t copies[8],
                                        uint8_t *scene, size_t scene_len)
{
   unsigned count = 0;
   for (unsigned i = 0; i < 8; i++)
      count += copies[i] != 0;
   const size_t length = AGX16_FS_SEQ_SIZE + count * AGX16_TS_RECORD;
   if (q_len < length || scene_len < 0x780)
      return 0;
   if (count == 0)
      return length;
   /* Move the finalize block down, then insert copies of the end timestamp record. */
   const size_t tail = AGX16_FS_SEQ_SIZE - 0x288;
   for (size_t i = tail; i-- > 0;)
      q[0x288 + count * AGX16_TS_RECORD + i] = q[0x288 + i];
   uint8_t record[AGX16_TS_RECORD];
   agx16_memcpy(record, q + 0x23c, AGX16_TS_RECORD);
   unsigned ordinal = 0;
   for (unsigned i = 0; i < 8; i++) {
      if (!copies[i])
         continue;
      agx16_put64(scene, 0x708 + i * 16, copies[i]);
      agx16_put64(record, 0x24, p->scene + 0x700 + i * 16ull);
      agx16_memcpy(q + 0x288 + ordinal * AGX16_TS_RECORD, record, AGX16_TS_RECORD);
      ordinal++;
   }
   agx16_put32(q, 0x328 + count * AGX16_TS_RECORD, 0u - (uint32_t)(0x288 + count * AGX16_TS_RECORD));
   agx16_put32(w, 0x1c, (uint32_t)length);
   return length;
}

void agx16_pb_manager_image(uint8_t m[AGX16_PB_MANAGER_SIZE], uint32_t id, uint64_t pages_fw,
                            uint64_t pages_gpu, uint64_t blocks_fw, uint64_t ring_fw,
                            uint64_t count_fw, uint32_t heap_blocks)
{
   const uint32_t blocks = heap_blocks < 1 ? 1 : heap_blocks > AGX16_PB_MAX_BLOCKS ? AGX16_PB_MAX_BLOCKS : heap_blocks;
   const uint32_t pages = blocks * AGX16_PB_PAGES_PER_BLOCK;
   agx16_memset(m, 0, AGX16_PB_MANAGER_SIZE);
   agx16_put32(m, 0xc, id);  /* ID_A */
   agx16_put32(m, 0x10, id); /* ID_B */
   agx16_put64(m, 0x20, pages_fw);
   agx16_put64(m, 0x28, pages_gpu);
   agx16_put32(m, 0x30, AGX16_PB_PAGE_LIST_SIZE);
   agx16_put32(m, 0x34, pages);
   agx16_put32(m, 0x38, AGX16_PB_BLOCK_LIST_RECORDS);
   agx16_put32(m, 0x3c, blocks);
   agx16_put64(m, 0x44, blocks_fw);
   agx16_put64(m, 0x4c, ring_fw);
   agx16_put32(m, 0x54, pages - 1);
   agx16_put32(m, 0x58, (uint32_t)AGX16_PB_BLOCK_BYTES);
   agx16_put64(m, 0x64, count_fw);
   agx16_put32(m, 0x7c, pages);
   agx16_put32(m, 0x80, pages);
}
