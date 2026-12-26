/* SPDX-License-Identifier: MIT
 *
 * agx16 session: the G16 25G83 bring-up sequence over agx16_platform_ops. Port of the
 * hardware-validated tools/gpu_initdata_probe.py (aurora-silicon/linux g16/boot.rs start()/run(),
 * uat.rs Window::bootstrap, channel.rs, engine.rs register_context()/prefix_compute(); GPL-2.0-only
 * OR MIT, used under MIT).
 */
#include "agx16_session.h"
#include "agx16_render.h"

#define PAGE AGX16_PAGE
#define ROUND_PAGE(x) (((x) + PAGE - 1) & ~(PAGE - 1))
#define LEAF_NC 0x00c0000000000c8bull

struct gdesc {
   uint32_t size;
   uint64_t pte;    /* 0: client-only, no firmware mapping */
   uint64_t client; /* client GVA in AGX16_CLIENT_CTX, or 0 */
   uint64_t lower;  /* context-0 lower GVA, or 0 */
};

#define CU_BASE 0x7001000000ull
#define RU_BASE 0x7010000000ull       /* aurora client::render_base(0) */
#define PASS_BASE 0x7020000000ull     /* aurora client::pass_base(0) */
#define RENDER_LOWER 0x7000140000ull  /* pass slot 0 FS/TA work lower aliases (bootstrap window) */
static const struct gdesc gdesc[G_COUNT] = {
   [G_C_NOTIFIER] = {0x1000, AGX16_PTE_FW_CACHED, 0, 0},
   [G_C_THRESHOLD] = {24, AGX16_PTE_FW, 0, 0},
   [G_C_JOB_LIST] = {0x18, AGX16_PTE_FW_CACHED, 0, 0},
   [G_C_QINFO] = {AGX16_QINFO_SIZE, AGX16_PTE_FW_CACHED, 0, 0},
   [G_C_QSTATE] = {AGX16_QSTATE_SIZE, AGX16_PTE_FW, 0, 0},
   [G_C_USER_STAMP] = {8, AGX16_PTE_SHARED, 0, 0},
   [G_TA_QINFO] = {AGX16_QINFO_SIZE, AGX16_PTE_FW_CACHED, 0, 0},
   [G_TA_QSTATE] = {AGX16_QSTATE_SIZE, AGX16_PTE_FW, 0, 0},
   [G_TA_USER_STAMP] = {8, AGX16_PTE_SHARED, 0, 0},
   [G_TA_FW_STAMP] = {8, AGX16_PTE_SHARED, 0, 0},
   [G_FS_QINFO] = {AGX16_QINFO_SIZE, AGX16_PTE_FW_CACHED, 0, 0},
   [G_FS_QSTATE] = {AGX16_QSTATE_SIZE, AGX16_PTE_FW, 0, 0},
   [G_FS_USER_STAMP] = {8, AGX16_PTE_SHARED, 0, 0},
   [G_R_NOTIFIER] = {0x1000, AGX16_PTE_FW, 0, 0},
   [G_R_FS_NOTIFIER] = {0x1000, AGX16_PTE_FW_CACHED, 0, 0},
   [G_R_THRESHOLD] = {24, AGX16_PTE_FW, 0, 0},
   [G_TA_JOB_LIST] = {0x18, AGX16_PTE_FW_CACHED, 0, 0},
   [G_FS_JOB_LIST] = {0x18, AGX16_PTE_FW_CACHED, 0, 0},
   [G_LEGACY_EMPTY] = {0x40, AGX16_PTE_SHARED, 0, 0},
   [G_REGISTRATION_BARRIER] = {AGX16_BARRIER_SIZE, AGX16_PTE_FW, 0, 0},
   [G_SCHED_CTX] = {AGX16_SCHED_CTX_SIZE, AGX16_PTE_FW_CACHED, 0, 0},
   [G_C_FW_STAMP] = {8, AGX16_PTE_FW_CACHED, 0, 0},
   [G_C_RING] = {AGX16_QUEUE_CAP * 8, AGX16_PTE_FW_CACHED, 0, 0},
   [G_TA_RING] = {AGX16_QUEUE_CAP * 8, AGX16_PTE_FW_CACHED, 0, 0},
   [G_FS_FW_STAMP] = {8, AGX16_PTE_FW_CACHED, 0, 0},
   [G_FS_RING] = {AGX16_QUEUE_CAP * 8, AGX16_PTE_FW_CACHED, 0, 0},
   [G_CU_UMA_PAGE] = {0x200, AGX16_PTE_FW, 0, 0},
   [G_CU_POOL] = {(uint32_t)AGX16_POOL_BYTES, AGX16_PTE_SHARED, CU_BASE, 0},
   [G_CU_POOL_STATE] = {AGX16_FREELIST_BYTES, AGX16_PTE_SHARED, CU_BASE + 0x2000000, 0},
   [G_CU_PAGE_LIST] = {0x4000, AGX16_PTE_SHARED, CU_BASE + 0x2020000, 0},
   [G_CU_ITS] = {16, AGX16_PTE_SHARED, 0, 0},
   [G_CU_PREEMPT] = {0x4000, AGX16_PTE_SHARED, CU_BASE + 0x2030000, 0},
   [G_CU_CONTEXT_STORE] = {0x40000, AGX16_PTE_SHARED, CU_BASE + 0x2080000, 0},
   [G_CU_AUX] = {0x4000, AGX16_PTE_SHARED, CU_BASE + 0x2040000, 0},
   [G_CU_WORK] = {AGX16_WORK_SIZE, AGX16_PTE_FW_CACHED, 0, AGX16_WORK_PAGE},
   [G_CU_SEQ] = {AGX16_SEQ_SIZE, AGX16_PTE_FW_CACHED, 0, 0},
   [G_CU_BARRIER] = {0x40 * 17, AGX16_PTE_FW_CACHED, 0, 0},
   [G_CDM_STREAM] = {0x4000, 0, AGX16_CDM_GVA, 0},
   [G_USC_BASE_PAGE] = {0x4000, 0, AGX16_USC_WINDOW, 0},
   [G_IOTO_PROGRAM] = {0x4000, 0, AGX16_USC_WINDOW + 0x20000, 0},
   [G_CODE_CONTAINER] = {0x4000, 0, AGX16_USC_WINDOW + 0x40000, 0},
   [G_OUT_BUFFER] = {0x4000, 0, AGX16_OUT_GVA, 0},
   /* render allocator unit 0 (aurora client::render_base(0) layout) */
   [G_RU_DESCRIPTOR] = {AGX16_UMA_DESCRIPTOR_SIZE, AGX16_PTE_FW_CACHED, 0, 0},
   [G_RU_SUBMITTED] = {8, AGX16_PTE_FW, 0, 0},
   [G_RU_AUX] = {0x4000, AGX16_PTE_SHARED, RU_BASE + 0x2030000, 0},
   [G_RU_POOL] = {(uint32_t)AGX16_POOL_BYTES, AGX16_PTE_SHARED, RU_BASE, 0},
   [G_RU_STATE] = {AGX16_FREELIST_BYTES, AGX16_PTE_SHARED, RU_BASE + 0x2000000, 0},
   [G_RU_LIST] = {0x4000, AGX16_PTE_SHARED, RU_BASE + 0x2020000, 0},
   /* PB record set and heap (resources.rs PbRecordSet, pools.rs PoolSet) */
   [G_PB_CACHED] = {AGX16_PB_CACHED_SIZE, AGX16_PTE_FW_CACHED, 0, 0},
   [G_PB_BLOCKS] = {AGX16_PB_BLOCK_LIST_SIZE, AGX16_PTE_FW_CACHED, 0, 0},
   [G_PB_PAGES] = {AGX16_PB_PAGE_LIST_SIZE, AGX16_PTE_SHARED, AGX16_PB_PAGES_GVA, 0},
   [G_PB_NC] = {AGX16_PB_NC_SIZE, AGX16_PTE_FW, 0, 0},
   [G_PB_HEAP] = {AGX16_PB_HEAP_BLOCKS * (uint32_t)AGX16_PB_BLOCK_BYTES, AGX16_PTE_SHARED, 0x70c0000000ull, 0},
   /* render pass slot 0 (slots.rs PassSlot/PassCmds; client::pass_base(0) layout, the work
    * images' lower aliases in the bootstrap window, TPC and tilemap 1 MiB each) */
   [G_PS_FS_WORK] = {AGX16_FS_WORK_SIZE, AGX16_PTE_FW_CACHED, 0, RENDER_LOWER},
   [G_PS_TA_WORK] = {AGX16_TA_WORK_SIZE, AGX16_PTE_FW_CACHED, 0, RENDER_LOWER + 0x4000},
   [G_PS_TA_SEQ] = {0x1000, AGX16_PTE_FW_CACHED, 0, 0},
   [G_PS_FS_SEQ] = {0x1000, AGX16_PTE_FW_CACHED, 0, 0},
   [G_PS_BARRIERS] = {AGX16_RENDER_BARRIER_SIZE * 36, AGX16_PTE_FW_CACHED, 0, 0},
   [G_PS_AUX] = {0x20000, AGX16_PTE_SHARED, PASS_BASE + 0x160000, 0},
   [G_PS_PRE0] = {0x4000, AGX16_PTE_SHARED, PASS_BASE + 0x80000, 0},
   [G_PS_PRE1] = {0x4000, AGX16_PTE_SHARED, PASS_BASE + 0xa0000, 0},
   [G_PS_PRE2] = {0x4000, AGX16_PTE_SHARED, PASS_BASE + 0xc0000, 0},
   [G_PS_TPC] = {0x100000, AGX16_PTE_SHARED, PASS_BASE + 0x400000, 0},
   [G_PS_TILEMAP] = {0x100000, AGX16_PTE_SHARED, PASS_BASE + 0x1400000, 0},
   [G_PS_HEAP] = {0x4000, AGX16_PTE_SHARED, PASS_BASE + 0x100000, 0},
   [G_PS_SCENE_USER] = {0x10000, AGX16_PTE_SHARED, PASS_BASE + 0x120000, 0},
   [G_PS_SCENE_LIST] = {AGX16_SCENE_LIST_SIZE, AGX16_PTE_SHARED, PASS_BASE + 0x180000, 0},
   [G_PS_FS_SCRATCH] = {0x10000, AGX16_PTE_SHARED, PASS_BASE + 0x140000, 0},
   [G_PS_TA_SCRATCH] = {0x10000, AGX16_PTE_SHARED, 0, 0},
   [G_PS_SCENE] = {AGX16_SCENE_SIZE, AGX16_PTE_SHARED, 0, 0},
   [G_PS_ITS] = {32, AGX16_PTE_SHARED, 0, 0},
   [G_PS_UTS] = {32, AGX16_PTE_FW, 0, 0},
};

static bool render_object(int i) { return i >= G_RU_DESCRIPTOR && i < G_COUNT; }
/* PB heap blocks of this session (aurora's 512 unless the platform asks for fewer). */
static uint32_t pb_blocks(const struct agx16_session *s)
{
   return s->pb_heap_blocks && s->pb_heap_blocks <= AGX16_PB_MAX_BLOCKS ? s->pb_heap_blocks
                                                                         : AGX16_PB_HEAP_BLOCKS;
}
static uint64_t gsize(const struct agx16_session *s, int i)
{
   return i == G_PB_HEAP ? pb_blocks(s) * AGX16_PB_BLOCK_BYTES : gdesc[i].size;
}
/* Objects too large to write back in full at prepare (zeroed by alloc; the GPU fills them). */
static bool bulk_object(int i) { return i == G_CU_POOL || i == G_RU_POOL || i == G_PB_HEAP; }

/* ---- render coverage (G6): the growable spans of pass slot 0 ------------------------------------ */

static const int span_object[AGX16_SPANS] = {G_PS_TPC, G_PS_TILEMAP, G_PB_HEAP};
#define PB_CHUNK_BLOCKS ((uint32_t)(AGX16_GROW_CHUNK / AGX16_PB_BLOCK_BYTES)) /* 32 */

/* The chunks a span may grow by, as prepare fixes them: the platform's grow[] within the span's own maximum, and for
 * the PB within the block lists' 2048 blocks. 0 without render objects. */
static uint8_t room_cap(const struct agx16_session *s, unsigned span)
{
   static const uint8_t hard[AGX16_SPANS] = {AGX16_GROW_TPC_MAX, AGX16_GROW_TILEMAP_MAX, AGX16_GROW_PB_MAX};
   if (!s->render || span >= AGX16_SPANS)
      return 0;
   uint32_t c = s->room.grow[span] < hard[span] ? s->room.grow[span] : hard[span];
   if (span == AGX16_SPAN_PB) {
      const uint32_t left = (AGX16_PB_MAX_BLOCKS - pb_blocks(s)) / PB_CHUNK_BLOCKS;
      c = c < left ? c : left;
   }
   return (uint8_t)c;
}

uint64_t agx16_span_bytes(const struct agx16_session *s, unsigned span)
{
   if (span >= AGX16_SPANS)
      return 0;
   return s->g[span_object[span]].bytes + (uint64_t)s->room.grown[span] * AGX16_GROW_CHUNK;
}

/* A TPC chunk's firmware leaves go into L3 tables publish has named already, made by map_host for the TPC itself or
 * for the tilemap after it: the TPC's growth range, reserved right after the TPC (prepare), is shorter than a 32 MiB
 * table's reach less a guard page, so every table it touches also maps the TPC's last page or the tilemap's first.
 * map_host_room never makes a table (it refuses, -121), as no table may appear after publish. */
_Static_assert(AGX16_GROW_TPC_MAX * AGX16_GROW_CHUNK + AGX16_PAGE < (1ull << 25),
               "the TPC's firmware growth range shares its L3 tables with the TPC and the tilemap");

/* PB blocks of this session: the heap prepare made and every chunk it grew by. */
static uint32_t pb_total(const struct agx16_session *s)
{
   return pb_blocks(s) + s->room.grown[AGX16_SPAN_PB] * PB_CHUNK_BLOCKS;
}

/* ---- small helpers ---------------------------------------------------------------------- */

static int fw_send(struct agx16_session *s, uint8_t ep, uint64_t msg)
{
   return s->ops->send ? s->ops->send(s->ctx, ep, msg) : agx16_rtkit_send(s, ep, msg);
}

static int fw_recv(struct agx16_session *s, uint8_t *ep, uint64_t *msg)
{
   return s->ops->recv ? s->ops->recv(s->ctx, ep, msg) : agx16_rtkit_recv(s, ep, msg);
}

static void say(struct agx16_session *s, const char *what)
{
   if (s->ops->log)
      s->ops->log(s->ctx, what);
}

static int fail(struct agx16_session *s, const char *why, int code)
{
   int i = 0;
   for (; why[i] && i < (int)sizeof(s->why) - 1; i++)
      s->why[i] = why[i];
   s->why[i] = 0;
   say(s, why);
   return code;
}

static uint32_t o32(struct agx16_session *s, const struct agx16_obj *o, uint64_t off)
{
   s->ops->invalidate(s->ctx, o->cpu + (off & ~63ull), 64);
   return agx16_get32(o->cpu, off);
}

static void w32(struct agx16_session *s, const struct agx16_obj *o, uint64_t off, uint32_t v)
{
   agx16_put32(o->cpu, off, v);
   s->ops->clean(s->ctx, o->cpu + (off & ~63ull), 64);
}

static void wbytes(struct agx16_session *s, const struct agx16_obj *o, uint64_t off, const void *src, uint64_t n)
{
   agx16_memcpy(o->cpu + off, src, n);
   s->ops->clean(s->ctx, o->cpu + off, n);
}

/* The three GLOBALS selectors the firmware takes its performance state from (aurora g16/power.rs). */
static const uint32_t pstate_word[3] = {AGX16_GLOBALS_PSTATE0, AGX16_GLOBALS_PSTATE1, AGX16_GLOBALS_PSTATE2};

/* A failure after which the firmware's state is unknown (it crashed, halted for recovery, or let a job or a
 * registration run out of time): nothing says the GPU is still on, so the session is no longer ready and
 * agx16_session_read_pstate reads no register from here on. S1 is published again in the three selectors, as
 * upstream aurora does after a fail-stop (a J773g left at a raised state idled at 98 C), in case the firmware still
 * reads them: host memory only, each word written and cleaned like every other host word the firmware reads. */
static int lost(struct agx16_session *s, const char *why, int code)
{
   const struct agx16_obj *g = &s->obj[AGX16_GLOBALS];
   s->ready = false;
   for (int k = 0; g->cpu && k < 3; k++)
      w32(s, g, pstate_word[k], 100 * AGX16_PSTATE_BOOT);
   return fail(s, why, code);
}

static int alloc_obj(struct agx16_session *s, struct agx16_obj *o, uint64_t size)
{
   o->size = size;
   o->bytes = ROUND_PAGE(size);
   return s->ops->alloc(s->ctx, o->bytes, &o->pa, &o->cpu);
}

static uint8_t *l3_table(struct agx16_session *s, uint64_t va)
{
   uint16_t index = (uint16_t)((va >> 25) & 2047);
   for (int i = 0; i < s->l3_count; i++)
      if (s->l3[i].index == index)
         return s->l3[i].cpu;
   if (s->l3_count == (int)(sizeof(s->l3) / sizeof(s->l3[0])))
      return 0;
   if (s->ops->alloc(s->ctx, PAGE, &s->l3[s->l3_count].pa, &s->l3[s->l3_count].cpu))
      return 0;
   s->l3[s->l3_count].index = index;
   return s->l3[s->l3_count++].cpu;
}

static int map_host(struct agx16_session *s, uint64_t va, uint64_t pa, uint64_t bytes, uint64_t pte)
{
   if (((va & ((1ull << 42) - 1)) >> 36) != 2)
      return -1;
   for (uint64_t off = 0; off < bytes; off += PAGE) {
      uint8_t *t = l3_table(s, va + off);
      if (!t)
         return -2;
      uint64_t i2 = ((va + off) >> 14) & 2047;
      if (agx16_get32(t, i2 * 8) || agx16_get32(t, i2 * 8 + 4))
         return -3;
      agx16_put64(t, i2 * 8, ((pa + off) & AGX16_PA_MASK) | pte);
   }
   return 0;
}

static uint8_t *client_table(struct agx16_session *s, uint32_t key, uint8_t *parent, uint64_t index)
{
   for (int i = 0; i < s->ctab_count; i++)
      if (s->ctab[i].key == key)
         return s->ctab[i].cpu;
   if (s->ctab_count == (int)(sizeof(s->ctab) / sizeof(s->ctab[0])))
      return 0;
   int n = s->ctab_count;
   if (s->ops->alloc(s->ctx, PAGE, &s->ctab[n].pa, &s->ctab[n].cpu))
      return 0;
   s->ctab[n].key = key;
   s->ctab_count++;
   agx16_put64(parent, index * 8, s->ctab[n].pa | 3);
   return s->ctab[n].cpu;
}

static int map_client(struct agx16_session *s, uint64_t gva, uint64_t pa, uint64_t bytes)
{
   for (uint64_t off = 0; off < bytes; off += PAGE) {
      uint64_t v = gva + off;
      uint64_t i0 = (v >> 36) & 63, i1 = (v >> 25) & 2047, i2 = (v >> 14) & 2047;
      uint8_t *l2 = client_table(s, 0x80000000u | (uint32_t)i0, s->client_root.cpu, i0);
      uint8_t *l3 = l2 ? client_table(s, (uint32_t)(i0 << 16 | i1), l2, i1) : 0;
      if (!l3)
         return -1;
      if (agx16_get32(l3, i2 * 8) || agx16_get32(l3, i2 * 8 + 4))
         return -2;
      agx16_put64(l3, i2 * 8, ((pa + off) & AGX16_PA_MASK) | LEAF_NC);
   }
   return 0;
}

static int lower_map(struct agx16_session *s, uint64_t gva, uint64_t pa, uint64_t bytes)
{
   for (uint64_t off = 0; off < bytes; off += PAGE) {
      uint64_t v = gva + off;
      if ((v >> 25) != (AGX16_BOOTSTRAP_START >> 25))
         return -1;
      agx16_put64(s->lower_l3.cpu, ((v >> 14) & 2047) * 8, ((pa + off) & AGX16_PA_MASK) | AGX16_PTE_LOWER);
   }
   return 0;
}

/* ---- prepare ------------------------------------------------------------------------------ */

int agx16_session_prepare(struct agx16_session *s, const struct agx16_job_blobs *job)
{
   struct agx16_layout *lay = &s->lay;
   agx16_layout_build(lay);
   /* G6: what the spans may grow by, fixed here; no chunk yet (a second prepare starts over) */
   struct agx16_room *rm = &s->room;
   rm->chunks = 0;
   rm->broken = false;
   agx16_memset(rm->chunk, 0, sizeof(rm->chunk));
   agx16_memset(rm->span, 0, sizeof(rm->span));
   agx16_memset(rm->grown, 0, sizeof(rm->grown));
   for (unsigned sp = 0; sp < AGX16_SPANS; sp++)
      rm->cap[sp] = room_cap(s, sp);
   for (int i = 0; i < G_COUNT; i++) {
      struct agx16_obj *o = &s->g[i];
      agx16_memset(o, 0, sizeof(*o));
      if (render_object(i) && !s->render)
         continue;
      o->pte = gdesc[i].pte;
      o->client = gdesc[i].client;
      o->lower = gdesc[i].lower;
      /* the TPC's firmware range takes its growth too (TA work +0x760 names it there): later objects move up */
      const uint64_t reserve = i == G_PS_TPC ? (uint64_t)rm->cap[AGX16_SPAN_TPC] * AGX16_GROW_CHUNK : 0;
      o->va = gdesc[i].pte ? agx16_layout_alloc(lay, gsize(s, i) + reserve) : 0;
   }
   /* backing */
   for (int i = 0; i < AGX16_OBJECT_COUNT; i++) {
      if (alloc_obj(s, &s->obj[i], agx16_object_size[i]))
         return fail(s, "agx16: object allocation failed", -10);
      s->obj[i].va = lay->object[i].va;
      s->obj[i].pte = lay->object[i].pte;
      s->obj[i].lower = lay->object[i].lower;
   }
   for (int c = 0; c < AGX16_CHANNELS; c++) {
      if (alloc_obj(s, &s->chan_state[c], AGX16_STATE_SIZE) ||
          alloc_obj(s, &s->chan_ring[c], AGX16_CHANNEL_RING_SIZE))
         return fail(s, "agx16: channel allocation failed", -11);
      s->chan_state[c].va = lay->channel[c].state_va;
      s->chan_ring[c].va = lay->channel[c].ring_va;
      s->chan_state[c].pte = AGX16_PTE_FW;
      s->chan_ring[c].pte = AGX16_PTE_FW_CACHED;
   }
   for (int i = 0; i < G_COUNT; i++)
      if (!(render_object(i) && !s->render) && alloc_obj(s, &s->g[i], gsize(s, i)))
         return fail(s, "agx16: graph allocation failed", -12);
   /* host window */
   int rc = 0;
   for (int i = 0; i < AGX16_OBJECT_COUNT && !rc; i++)
      rc = map_host(s, s->obj[i].va, s->obj[i].pa, s->obj[i].bytes, s->obj[i].pte);
   for (int c = 0; c < AGX16_CHANNELS && !rc; c++) {
      rc = map_host(s, s->chan_state[c].va, s->chan_state[c].pa, s->chan_state[c].bytes, AGX16_PTE_FW);
      if (!rc)
         rc = map_host(s, s->chan_ring[c].va, s->chan_ring[c].pa, s->chan_ring[c].bytes, AGX16_PTE_FW_CACHED);
   }
   for (int m = 0; m < lay->mmio_count && !rc; m++) {
      const struct agx16_mmio_span *sp = &lay->mmio[m];
      rc = map_host(s, sp->va, sp->scratch ? s->r.sgx + AGX16_SCRATCH_REGISTER : sp->pa, sp->size, sp->pte);
   }
   for (int i = 0; i < G_COUNT && !rc; i++)
      if (s->g[i].pte && s->g[i].bytes)
         rc = map_host(s, s->g[i].va, s->g[i].pa, s->g[i].bytes, s->g[i].pte);
   if (rc)
      return fail(s, "agx16: host-window mapping failed", -13);
   /* context-0 lower tree */
   if (alloc_obj(s, &s->lower_root, PAGE) || alloc_obj(s, &s->lower_l2, PAGE) ||
       alloc_obj(s, &s->lower_l3, PAGE))
      return fail(s, "agx16: lower tree allocation failed", -14);
   agx16_put64(s->lower_root.cpu, ((AGX16_BOOTSTRAP_START >> 36) & 63) * 8, s->lower_l2.pa | 3);
   agx16_put64(s->lower_l2.cpu, ((AGX16_BOOTSTRAP_START >> 25) & 2047) * 8, s->lower_l3.pa | 3);
   rc = lower_map(s, AGX16_BOOTSTRAP_START, s->obj[AGX16_UMA].pa, PAGE);
   rc |= lower_map(s, AGX16_BOOTSTRAP_START + 0x8000, s->obj[AGX16_PARAMETER].pa, PAGE);
   rc |= lower_map(s, AGX16_WORK_PAGE, s->g[G_CU_WORK].pa, s->g[G_CU_WORK].bytes);
   if (s->render) {
      rc |= lower_map(s, s->g[G_PS_FS_WORK].lower, s->g[G_PS_FS_WORK].pa, s->g[G_PS_FS_WORK].bytes);
      rc |= lower_map(s, s->g[G_PS_TA_WORK].lower, s->g[G_PS_TA_WORK].pa, s->g[G_PS_TA_WORK].bytes);
   }
   if (rc)
      return fail(s, "agx16: lower alias outside the bootstrap table", -15);
   /* client context tree */
   if (alloc_obj(s, &s->client_root, PAGE))
      return fail(s, "agx16: client root allocation failed", -16);
   for (int i = 0; i < G_COUNT && !rc; i++)
      if (s->g[i].client && s->g[i].bytes)
         rc = map_client(s, s->g[i].client, s->g[i].pa, s->g[i].bytes);
   if (rc)
      return fail(s, "agx16: client mapping failed", -17);

   /* InitData */
   struct agx16_initdata_input in;
   agx16_memset(&in, 0, sizeof(in));
   for (int i = 0; i < AGX16_OBJECT_COUNT; i++)
      in.va[i] = s->obj[i].va;
   for (int c = 0; c < AGX16_CHANNELS; c++) {
      in.channel_state[c] = s->chan_state[c].va;
      in.channel_ring[c] = s->chan_ring[c].va;
   }
   agx16_memcpy(in.loader_va, lay->loader_va, sizeof(in.loader_va));
   in.scratch = lay->scratch_va;
   in.perf = s->perf;
   in.power_sample_clks = s->power_sample_clks;
   in.progress_recovery = 1;
   uint8_t *objects[AGX16_OBJECT_COUNT];
   for (int i = 0; i < AGX16_OBJECT_COUNT; i++)
      objects[i] = s->obj[i].cpu;
   if (agx16_initdata_encode(objects, &in))
      return fail(s, "agx16: InitData encoding refused its inputs", -18);
   agx16_loader_bytes(s->obj[AGX16_MAIN].cpu, s->loader);
   s->root_va = s->obj[AGX16_ROOT].va;

   /* the job's user bytes */
   if (job && job->cdm_stream) {
      wbytes(s, &s->g[G_USC_BASE_PAGE], 0, job->usc_base_page, job->usc_base_page_len);
      wbytes(s, &s->g[G_IOTO_PROGRAM], 0, job->ioto_program, job->ioto_program_len);
      wbytes(s, &s->g[G_CODE_CONTAINER], 0, job->code_container, job->code_container_len);
      wbytes(s, &s->g[G_CDM_STREAM], 0, job->cdm_stream, job->cdm_stream_len);
   } else {
      uint8_t carrier[8];
      agx16_put32(carrier, 0, agx16_cdm_barrier(5));
      agx16_put32(carrier, 4, AGX16_CDM_TERMINATE);
      wbytes(s, &s->g[G_CDM_STREAM], 0, carrier, 8);
   }
   agx16_memset(s->g[G_OUT_BUFFER].cpu, 0xaa, 0x400);

   /* everything to the point of coherency */
   for (int i = 0; i < AGX16_OBJECT_COUNT; i++)
      s->ops->clean(s->ctx, s->obj[i].cpu, s->obj[i].bytes);
   for (int c = 0; c < AGX16_CHANNELS; c++) {
      s->ops->clean(s->ctx, s->chan_state[c].cpu, s->chan_state[c].bytes);
      s->ops->clean(s->ctx, s->chan_ring[c].cpu, s->chan_ring[c].bytes);
   }
   for (int i = 0; i < G_COUNT; i++)
      if (s->g[i].bytes)
         s->ops->clean(s->ctx, s->g[i].cpu, bulk_object(i) ? PAGE : s->g[i].bytes);
   for (int i = 0; i < s->l3_count; i++)
      s->ops->clean(s->ctx, s->l3[i].cpu, PAGE);
   for (int i = 0; i < s->ctab_count; i++)
      s->ops->clean(s->ctx, s->ctab[i].cpu, PAGE);
   s->ops->clean(s->ctx, s->client_root.cpu, PAGE);
   s->ops->clean(s->ctx, s->lower_root.cpu, PAGE);
   s->ops->clean(s->ctx, s->lower_l2.cpu, PAGE);
   s->ops->clean(s->ctx, s->lower_l3.cpu, PAGE);
   return 0;
}

/* ---- publish ------------------------------------------------------------------------------ */

int agx16_session_publish(struct agx16_session *s)
{
   uint8_t *h = s->ops->ram(s->ctx, s->r.handoff, PAGE);
   uint8_t *l2 = s->ops->ram(s->ctx, s->r.shared_l2, PAGE);
   uint8_t *root = s->ops->ram(s->ctx, s->r.tables, PAGE);
   uint8_t *ttbat = s->ops->ram(s->ctx, s->r.ttbat, PAGE);
   if (!h || !l2 || !root || !ttbat)
      return fail(s, "agx16: reserved regions not mapped", -20);
   s->ops->invalidate(s->ctx, h, PAGE);
   uint64_t fw_magic = (uint64_t)agx16_get32(h, 8) | (uint64_t)agx16_get32(h, 12) << 32;
   agx16_put64(h, 0, AGX16_PPL_MAGIC_25G83);
   agx16_put32(h, 0x18, 0xffff);
   if (fw_magic != AGX16_PPL_MAGIC_25G83)
      h[0x638] = 1;
   agx16_memset(h + 0x20, 0, 65 * 3 * 8);
   agx16_put64(h, 0x640, 0);
   s->ops->clean(s->ctx, h, PAGE);
   for (int i = 0; i < s->l3_count; i++)
      agx16_put64(l2, s->l3[i].index * 8u, s->l3[i].pa | 3);
   s->ops->clean(s->ctx, l2, PAGE);
   agx16_put64(root, 2 * 8, s->r.shared_l2 | 3);
   s->ops->clean(s->ctx, root, 64);
   agx16_put64(ttbat, 0, s->lower_root.pa | 1);
   agx16_put64(ttbat, 8, s->r.tables | 1);
   agx16_put64(ttbat, AGX16_CLIENT_CTX * 16, s->client_root.pa | 1 | ((uint64_t)AGX16_CLIENT_CTX << 48));
   agx16_put64(ttbat, AGX16_CLIENT_CTX * 16 + 8, 0);
   s->ops->clean(s->ctx, ttbat, PAGE);
   s->ops->invalidate(s->ctx, ttbat, 64);
   if (agx16_get32(ttbat, 0) != (uint32_t)(s->lower_root.pa | 1) ||
       agx16_get32(ttbat, 8) != (uint32_t)(s->r.tables | 1))
      return fail(s, "agx16: TTBAT read-back mismatch", -21);
   return 0;
}

int agx16_session_set_context(struct agx16_session *s, uint32_t ctx, uint64_t ttb0, uint64_t ttb1)
{
   if (ctx == 0 || ctx > 63)
      return -22;
   uint8_t *ttbat = s->ops->ram(s->ctx, s->r.ttbat, PAGE);
   if (!ttbat)
      return -20;
   agx16_put64(ttbat, ctx * 16, ttb0 ? (ttb0 | 1 | ((uint64_t)ctx << 48)) : 0);
   agx16_put64(ttbat, ctx * 16 + 8, ttb1);
   s->ops->clean(s->ctx, ttbat + ctx * 16, 16);
   return 0;
}

/* ---- rings -------------------------------------------------------------------------------- */

static void drain_simple(struct agx16_session *s, const struct agx16_obj *st, const struct agx16_obj *ring,
                         uint32_t slots, bool events)
{
   uint32_t write = o32(s, st, AGX16_STATE_WRITE), read = o32(s, st, AGX16_STATE_READ);
   if (write >= slots || read >= slots)
      return;
   uint32_t n = 0;
   while (read != write) {
      if (events) {
         s->ops->invalidate(s->ctx, ring->cpu + read * AGX16_EVENT_RECORD, AGX16_EVENT_RECORD);
         for (int i = 0; i < 18; i++)
            s->last_event[i] = agx16_get32(ring->cpu, read * AGX16_EVENT_RECORD + i * 4);
         s->events++;
         /* a fault, timeout or channel-error report, as Glass's G15C code reads types 0, 4 and 8 (type 4 with the
          * pipe's event in word 3 came with the 2026-12-03 GMMU fault on the Air): counted for the recovery record */
         if (s->last_event[0] == 0 || s->last_event[0] == 4 || s->last_event[0] == 8) {
            s->rec.fault_events++;
            for (int i = 0; i < 4; i++)
               s->rec.last_fault_event[i] = s->last_event[i];
         }
         /* G6 (session 191): which kinds came; the newest that is not a type-1 stage event, whole */
         s->event_types[s->last_event[0] < 15 ? s->last_event[0] : 15]++;
         if (s->last_event[0] != 1)
            for (int i = 0; i < 18; i++)
               s->last_other_event[i] = s->last_event[i];
      }
      read = (read + 1) % slots;
      n++;
   }
   if (n)
      w32(s, st, AGX16_STATE_READ, read);
}

static void drain_logs(struct agx16_session *s)
{
   const struct agx16_obj *st = &s->obj[AGX16_LOG_STATE], *ent = &s->obj[AGX16_LOG_ENTRIES],
                          *dat = &s->obj[AGX16_LOG_DATA];
   for (uint32_t t = 0; t < AGX16_LOG_RINGS; t++) {
      uint32_t read = o32(s, st, t * 0x30 + AGX16_STATE_READ), write = o32(s, st, t * 0x30 + AGX16_STATE_WRITE);
      if (read >= AGX16_RING_SLOTS || write >= AGX16_RING_SLOTS)
         continue;
      while (read != write) {
         uint64_t e = (t * AGX16_RING_SLOTS + read) * AGX16_EVENT_RECORD;
         s->ops->invalidate(s->ctx, ent->cpu + e, AGX16_EVENT_RECORD);
         uint32_t slot = agx16_get32(ent->cpu, e + 8);
         uint64_t po = (t * AGX16_RING_SLOTS + (slot & 255)) * AGX16_LOG_PAYLOAD;
         s->ops->invalidate(s->ctx, dat->cpu + po, AGX16_LOG_PAYLOAD);
         char line[0xd0];
         int n = 0;
         line[n++] = 'f'; line[n++] = 'w'; line[n++] = ':'; line[n++] = ' ';
         for (int i = 0; i < 0xc0 && dat->cpu[po + 0x10 + i] && dat->cpu[po + 0x10 + i] != '\n'; i++)
            line[n++] = (char)dat->cpu[po + 0x10 + i];
         line[n] = 0;
         say(s, line);
         s->fwlog_lines++;
         read = (read + 1) % AGX16_RING_SLOTS;
         w32(s, st, t * 0x30 + AGX16_STATE_READ, read);
      }
   }
}

int agx16_session_service(struct agx16_session *s)
{
   uint8_t ep;
   uint64_t msg;
   int r;
   while ((r = fw_recv(s, &ep, &msg)) > 0)
      if (ep == AGX16_EP_FIRMWARE && msg == AGX16_MSG_RING_SERVICE)
         s->ring_service++;
   if (r < 0)
      return lost(s, "agx16: firmware crashed", -30);
   drain_simple(s, &s->obj[AGX16_EVENT_STATE], &s->obj[AGX16_EVENT_DATA], AGX16_RING_SLOTS, true);
   drain_simple(s, &s->obj[AGX16_STATISTICS_STATE], &s->obj[AGX16_STATISTICS_DATA], AGX16_RING_SLOTS, false);
   drain_logs(s);
   drain_simple(s, &s->obj[AGX16_KTRACE_STATE], &s->obj[AGX16_KTRACE_DATA], AGX16_TRACE_SLOTS, false);
   return 0;
}

/* ---- READY -------------------------------------------------------------------------------- */

static int set_generation(struct agx16_session *s, uint32_t v)
{
   s->ops->wr32(s->ctx, s->r.sgx + AGX16_SCRATCH_REGISTER, v);
   return s->ops->rd32(s->ctx, s->r.sgx + AGX16_SCRATCH_REGISTER) == v ? 0 : -1;
}

static int wait_boot_control(struct agx16_session *s, uint32_t target, uint32_t timeout_ms)
{
   const struct agx16_obj *d = &s->obj[AGX16_DEVCTRL_STATE];
   uint64_t start = s->ops->now_us(s->ctx), stable = 0;
   for (;;) {
      if (agx16_session_service(s))
         return -30;
      uint32_t ready = o32(s, &s->obj[AGX16_CONTROL], AGX16_CONTROL_READY);
      uint32_t read = o32(s, d, AGX16_STATE_READ), done = o32(s, d, AGX16_STATE_COMPLETION),
               write = o32(s, d, AGX16_STATE_WRITE);
      if (ready > 1 || read + 1 < target || read > target || done + 1 < target || done > target ||
          write != target)
         return fail(s, "agx16: unexpected boot-control indices", -31);
      uint64_t now = s->ops->now_us(s->ctx);
      if (ready == 1 && read == target && done == target) {
         if (!stable)
            stable = now;
         if (now - stable >= 50000)
            return 0;
      } else {
         stable = 0;
      }
      if (now - start > (uint64_t)timeout_ms * 1000)
         return fail(s, "agx16: boot control not retired in time", -32);
      s->ops->udelay(s->ctx, 1000);
   }
}

static int devctl_submit(struct agx16_session *s, uint32_t opcode, uint32_t arg0)
{
   const struct agx16_obj *d = &s->obj[AGX16_DEVCTRL_STATE];
   uint32_t producer = s->devctl_producer, next = (producer + 1) % AGX16_RING_SLOTS;
   uint64_t start = s->ops->now_us(s->ctx);
   while (o32(s, d, AGX16_STATE_READ) != producer) {
      if (agx16_session_service(s))
         return -30;
      if (s->ops->now_us(s->ctx) - start > 2000000)
         return fail(s, "agx16: earlier device-control record not consumed", -33);
      s->ops->udelay(s->ctx, 1000);
   }
   uint8_t rec[AGX16_DEVCTL_RECORD];
   agx16_devctl_record(rec, opcode, arg0);
   wbytes(s, &s->obj[AGX16_DEVCTRL_RING], producer * AGX16_DEVCTL_RECORD, rec, sizeof(rec));
   if (set_generation(s, next))
      return fail(s, "agx16: generation write not taken", -34);
   w32(s, d, AGX16_STATE_WRITE, next);
   s->devctl_producer = next;
   fw_send(s, AGX16_EP_DOORBELL, AGX16_DB_DEVCTL);
   start = s->ops->now_us(s->ctx);
   for (;;) {
      if (agx16_session_service(s))
         return -30;
      if (o32(s, d, AGX16_STATE_READ) == next && o32(s, d, AGX16_STATE_COMPLETION) == next)
         return 0;
      uint32_t phase = o32(s, &s->obj[AGX16_FIRMWARE_DATA], AGX16_FD_PHASE);
      /* A halt after READY with recovery set: answer it and keep waiting for the control in its 2 s (every control
       * today is one of the boot's, before READY, where a halt is still the boot's loss). */
      if (phase == AGX16_PHASE_HALTED && s->recover && s->ready) {
         const int rc = agx16_session_recover_handshake(s, s->job.kind != 0, 0, 0);
         if (rc < 0)
            return rc;
         continue;
      }
      if (phase == 1 || phase == 3)
         return lost(s, "agx16: firmware halted awaiting a control", -35);
      if (s->ops->now_us(s->ctx) - start > 2000000)
         return fail(s, "agx16: control not completed", -36);
      s->ops->udelay(s->ctx, 1000);
   }
}

int agx16_session_ready(struct agx16_session *s)
{
   s->ready = false;
   int boot = s->ops->fw_boot ? s->ops->fw_boot(s->ctx) : agx16_rtkit_boot(s);
   if (boot)
      return fail(s, "agx16: firmware did not boot over RTKit", -40 * 100 + boot);
   for (int i = 0; i < 10; i++) {
      s->ops->udelay(s->ctx, 10000);
      if (agx16_session_service(s))
         return -30;
   }
   const struct agx16_obj *d = &s->obj[AGX16_DEVCTRL_STATE];
   if (set_generation(s, 0))
      return fail(s, "agx16: generation 0 not taken", -41);
   if (o32(s, d, AGX16_STATE_READ) || o32(s, d, AGX16_STATE_COMPLETION) || o32(s, d, AGX16_STATE_WRITE))
      return fail(s, "agx16: device-control ring not idle", -42);
   uint8_t nop[AGX16_DEVCTL_RECORD];
   agx16_devctl_record(nop, AGX16_DEVCTL_NOP, 0);
   wbytes(s, &s->obj[AGX16_DEVCTRL_RING], 0, nop, sizeof(nop));
   if (set_generation(s, 1))
      return fail(s, "agx16: generation 1 not taken", -43);
   w32(s, d, AGX16_STATE_WRITE, 1);
   s->devctl_producer = 1;
   uint8_t *table = s->ops->ram(s->ctx, s->r.data_pa + AGX16_LOADER_TABLE_DATA_OFFSET, sizeof(s->loader));
   if (!table)
      return fail(s, "agx16: firmware DATA not mapped", -44);
   for (int pass = 0; pass < 2; pass++) {
      s->ops->invalidate(s->ctx, table, sizeof(s->loader));
      for (unsigned i = 0; i < sizeof(s->loader); i++)
         if (table[i])
            return fail(s, "agx16: loader table area not empty", -45);
   }
   agx16_memcpy(table, s->loader, sizeof(s->loader));
   s->ops->clean(s->ctx, table, sizeof(s->loader));
   fw_send(s, AGX16_EP_FIRMWARE, AGX16_MSG_INITDATA | (s->root_va & AGX16_INITDATA_ADDR_MASK));
   fw_send(s, AGX16_EP_DOORBELL, AGX16_DB_DEVCTL_INIT);
   int rc;
   if ((rc = wait_boot_control(s, 1, 5000)))
      return rc;
   if ((rc = devctl_submit(s, AGX16_DEVCTL_IMPORT_GLOBALS, 0)) || (rc = wait_boot_control(s, 2, 5000)))
      return rc;
   const struct agx16_obj *fd = &s->obj[AGX16_FIRMWARE_DATA];
   if (o32(s, fd, AGX16_FD_SCHEDULER))
      return fail(s, "agx16: scheduler word set after IMPORT_GLOBALS", -46);
   w32(s, fd, AGX16_FD_SCHEDULER, 1);
   w32(s, &s->obj[AGX16_GLOBALS], AGX16_GLOBALS_IDLE_POWER_OFF, 0); /* 25G83 holds the GPU on */
   if ((rc = devctl_submit(s, AGX16_DEVCTL_IDLE_POWER_OFF, 0)) || (rc = wait_boot_control(s, 3, 2000)))
      return rc;
   fw_send(s, AGX16_EP_DOORBELL, AGX16_DB_RECEIVE);
   for (int i = 0; i < 10; i++) {
      s->ops->udelay(s->ctx, 10000);
      if (agx16_session_service(s))
         return -30;
      if (o32(s, &s->obj[AGX16_CONTROL], AGX16_CONTROL_READY) != 1)
         return fail(s, "agx16: READY dropped after the receive doorbell", -47);
   }
   if (o32(s, d, AGX16_STATE_READ) != 3 || o32(s, d, AGX16_STATE_COMPLETION) != 3 ||
       o32(s, d, AGX16_STATE_WRITE) != 3 || o32(s, fd, AGX16_FD_SCHEDULER))
      return fail(s, "agx16: boot controls not settled", -48);
   s->ready = true;
   say(s, "agx16: firmware READY");
   return 0;
}

/* ---- performance state (aurora g16/power.rs) ----------------------------------------------- */

int agx16_session_set_pstate(struct agx16_session *s, uint32_t state)
{
   const struct agx16_obj *g = &s->obj[AGX16_GLOBALS];
   if (!g->cpu)
      return -110;
   if (!agx16_perf_valid(&s->perf) || state < 1 || state > s->perf.count - 1)
      return -111;
   for (int k = 0; k < 3; k++)
      w32(s, g, pstate_word[k], 100 * state);
   static const char what[] = "agx16: p-state selectors published: S";
   char line[sizeof(what) + 2];
   int n = 0;
   for (; what[n]; n++)
      line[n] = what[n];
   if (state >= 10) /* at most AGX16_PERF_MAX - 1 */
      line[n++] = (char)('0' + state / 10);
   line[n++] = (char)('0' + state % 10);
   line[n] = 0;
   say(s, line);
   return 0;
}

int agx16_session_read_pstate(struct agx16_session *s, uint32_t *live, uint32_t sel[3])
{
   const struct agx16_obj *g = &s->obj[AGX16_GLOBALS];
   *live = AGX16_PSTATE_UNKNOWN;
   sel[0] = sel[1] = sel[2] = 0;
   if (!g->cpu)
      return -110;
   for (int k = 0; k < 3; k++)
      sel[k] = o32(s, g, pstate_word[k]);
   if (!s->ready)
      return 1;
   if (!agx16_perf_valid(&s->perf)) /* no table to name the live state by: leave the register alone */
      return 2;
   const uint32_t v = s->ops->rd32(s->ctx, s->r.sgx + AGX16_SGX_PSTATE_LIVE) & AGX16_PSTATE_LIVE_MASK;
   if (v > s->perf.count - 1) /* not a row of the table (a GPU that is off may read all ones) */
      return 2;
   *live = v;
   return 0;
}

/* ---- register ---------------------------------------------------------------------------- */

static int post_channel(struct agx16_session *s, int ch, uint64_t qinfo, uint16_t head, uint8_t event,
                        uint8_t new_queue, uint64_t stamp)
{
   uint8_t rec[AGX16_CHANNEL_RECORD];
   uint32_t p = s->producer[ch];
   agx16_submit_record(rec, stamp, qinfo, (uint32_t)ch, head, event, new_queue);
   wbytes(s, &s->chan_ring[ch], p * AGX16_CHANNEL_RECORD, rec, sizeof(rec));
   s->producer[ch] = (p + 1) % AGX16_RING_SLOTS;
   w32(s, &s->chan_state[ch], AGX16_STATE_WRITE, s->producer[ch]);
   return fw_send(s, AGX16_EP_DOORBELL, AGX16_DB_CHANNEL(ch));
}

int agx16_session_register(struct agx16_session *s, uint32_t *context_word)
{
   struct agx16_obj *g = s->g;
   uint8_t b[0x118];
   /* graph images (aurora init_graphs: compute pipe 0, then render pair 0) */
   agx16_context_image(b);
   wbytes(s, &g[G_SCHED_CTX], 0, b, AGX16_SCHED_CTX_SIZE);
   for (int e = 0; e < 3; e++) {
      agx16_notifier_image(b, g[G_C_THRESHOLD].va + e * 8, 1);
      wbytes(s, &g[G_C_NOTIFIER], e * 0x200, b, AGX16_NOTIFIER_SIZE);
   }
   agx16_put64(b, 0, g[G_C_THRESHOLD].va);
   wbytes(s, &g[G_C_NOTIFIER], 0x400, b, 8);
   agx16_put64(b, 0, g[G_C_JOB_LIST].va);
   wbytes(s, &g[G_C_JOB_LIST], 8, b, 8);
   agx16_queue_image(b, g[G_C_QSTATE].va, g[G_C_RING].va, g[G_C_JOB_LIST].va, g[G_C_QINFO].va, g[G_SCHED_CTX].va);
   wbytes(s, &g[G_C_QINFO], 0, b, 0xb4);
   w32(s, &g[G_C_QSTATE], AGX16_QSTATE_CAP, AGX16_QUEUE_CAP);
   agx16_put64(b, 0, 1);
   wbytes(s, &g[G_C_THRESHOLD], 0, b, 8);
   static const int pages[2] = {G_R_NOTIFIER, G_R_FS_NOTIFIER};
   for (int pg = 0; pg < 2; pg++)
      for (int e = 0; e < 3; e++) {
         agx16_notifier_image(b, g[G_R_THRESHOLD].va + e * 8, 1);
         wbytes(s, &g[pages[pg]], e * 0x200, b, AGX16_NOTIFIER_SIZE);
      }
   static const int q[2][4] = {{G_TA_QINFO, G_TA_QSTATE, G_TA_RING, G_TA_JOB_LIST},
                               {G_FS_QINFO, G_FS_QSTATE, G_FS_RING, G_FS_JOB_LIST}};
   for (int e = 0; e < 2; e++) {
      agx16_put64(b, 0, g[q[e][3]].va);
      wbytes(s, &g[q[e][3]], 8, b, 8);
      agx16_queue_image(b, g[q[e][1]].va, g[q[e][2]].va, g[q[e][3]].va, g[q[e][0]].va, g[G_SCHED_CTX].va);
      wbytes(s, &g[q[e][0]], 0, b, 0xb4);
      w32(s, &g[q[e][1]], AGX16_QSTATE_CAP, AGX16_QUEUE_CAP);
      agx16_put64(b, 0, 2);
      wbytes(s, &g[G_R_THRESHOLD], e * 8, b, 8);
   }
   agx16_registration_barrier(b, g[G_LEGACY_EMPTY].va);
   wbytes(s, &g[G_REGISTRATION_BARRIER], 0, b, AGX16_BARRIER_SIZE);
   if (o32(s, &g[G_TA_QSTATE], AGX16_QSTATE_READ) || o32(s, &g[G_TA_QSTATE], AGX16_QSTATE_WRITE) ||
       (o32(s, &g[G_SCHED_CTX], 0) & 0xffffff) != 0x00ffff ||
       o32(s, &s->chan_state[AGX16_CH_TA], AGX16_STATE_READ) || s->producer[AGX16_CH_TA])
      return fail(s, "agx16: TA queue not idle before registration", -50);
   agx16_put64(b, 0, g[G_REGISTRATION_BARRIER].va);
   wbytes(s, &g[G_TA_RING], 0, b, 8);
   w32(s, &g[G_TA_QSTATE], AGX16_QSTATE_WRITE, 1);
   post_channel(s, AGX16_CH_TA, g[G_TA_QINFO].va, 1, 0, 1, s->ops->now_us(s->ctx));
   uint64_t start = s->ops->now_us(s->ctx), stable = 0;
   for (;;) {
      if (agx16_session_service(s))
         return -30;
      uint32_t c0 = o32(s, &g[G_SCHED_CTX], 0);
      bool ok = agx16_context_registered(c0) && o32(s, &g[G_TA_QSTATE], AGX16_QSTATE_READ) == 1 &&
                o32(s, &g[G_TA_QSTATE], AGX16_QSTATE_WRITE) == 1 &&
                o32(s, &s->chan_state[AGX16_CH_TA], AGX16_STATE_READ) == 1 &&
                o32(s, &s->chan_state[AGX16_CH_TA], AGX16_STATE_COMPLETION) == 1;
      uint64_t now = s->ops->now_us(s->ctx);
      if (ok) {
         if (!stable)
            stable = now;
         if (now - stable >= 50000) {
            *context_word = c0;
            say(s, "agx16: scheduling context registered");
            return 0;
         }
      } else {
         stable = 0;
      }
      if (now - start > 2000000) {
         *context_word = c0;
         return lost(s, "agx16: scheduling context not registered", -51);
      }
      s->ops->udelay(s->ctx, 1000);
   }
}

int agx16_session_map(struct agx16_session *s, uint64_t gva, uint64_t pa, uint64_t bytes)
{
   /* The client tree's root covers 64 x 64 GiB (bits 41..36): 0 .. 2^42, the USC window at 2^40
    * included. */
   if ((gva | pa | bytes) & (PAGE - 1) || !bytes || (gva >> 42) || ((gva + bytes - 1) >> 42))
      return fail(s, "agx16: map range not 16 KiB aligned or outside the client space", -70);
   if (map_client(s, gva, pa, bytes))
      return fail(s, "agx16: map collides with a mapping or ran out of tables", -71);
   /* the new table pages (zeroed by alloc) and every table that gained an entry */
   for (int i = 0; i < s->ctab_count; i++)
      s->ops->clean(s->ctx, s->ctab[i].cpu, PAGE);
   s->ops->clean(s->ctx, s->client_root.cpu, PAGE);
   return 0;
}

/* ---- the job's user bytes, between jobs -------------------------------------------------------- */

int agx16_session_load_job(struct agx16_session *s, const struct agx16_job_blobs *job)
{
   static const int obj[4] = {G_USC_BASE_PAGE, G_IOTO_PROGRAM, G_CODE_CONTAINER, G_CDM_STREAM};
   if (s->job.kind)
      return fail(s, "agx16: a job is already in flight", -88);
   const uint8_t *src[4] = {job->usc_base_page, job->ioto_program, job->code_container, job->cdm_stream};
   const uint32_t len[4] = {job->usc_base_page_len, job->ioto_program_len, job->code_container_len,
                            job->cdm_stream_len};
   for (int i = 0; i < 4; i++)
      if (!src[i] || !len[i] || len[i] > s->g[obj[i]].size)
         return fail(s, "agx16: job blob missing or larger than its object", -65);
   /* only while compute pipe 0 is idle: every posted job retired */
   if (o32(s, &s->g[G_C_QSTATE], AGX16_QSTATE_READ) != s->c_jobs % AGX16_QUEUE_CAP ||
       o32(s, &s->g[G_C_FW_STAMP], 0) != agx16_stamp(s->c_jobs))
      return fail(s, "agx16: job load while compute pipe 0 is busy", -66);
   for (int i = 0; i < 4; i++) {
      agx16_memset(s->g[obj[i]].cpu, 0, s->g[obj[i]].size);
      agx16_memcpy(s->g[obj[i]].cpu, src[i], len[i]);
      s->ops->clean(s->ctx, s->g[obj[i]].cpu, s->g[obj[i]].size);
   }
   return 0;
}

/* ---- compute ------------------------------------------------------------------------------ */

static int compute_submit(struct agx16_session *s, uint64_t cdm_base, uint64_t cdm_end, const uint64_t (*att)[2],
                          unsigned n_att, uint64_t usc_base, uint32_t ctx, uint32_t *its_ticks);

int agx16_session_compute(struct agx16_session *s, uint64_t usc_base, uint32_t *its_ticks)
{
   struct agx16_obj *g = s->g;
   /* the stream's length: up to and including its terminate word */
   uint32_t len = 0;
   s->ops->invalidate(s->ctx, g[G_CDM_STREAM].cpu, 0x100);
   for (uint32_t off = 0; off < 0x100; off += 4)
      if (agx16_get32(g[G_CDM_STREAM].cpu, off) == AGX16_CDM_TERMINATE) {
         len = off + 4;
         break;
      }
   if (!len)
      return fail(s, "agx16: compute stream has no terminate", -60);
   return compute_submit(s, AGX16_CDM_GVA, AGX16_CDM_GVA + len, 0, 0, usc_base, AGX16_CLIENT_CTX, its_ticks);
}

int agx16_session_compute_cmd(struct agx16_session *s, uint64_t cdm_base, uint64_t cdm_end,
                              const uint64_t (*att)[2], unsigned n_att, uint64_t usc_base, uint32_t ctx,
                              uint32_t *its_ticks)
{
   return compute_submit(s, cdm_base, cdm_end, att, n_att, usc_base, ctx ? ctx : AGX16_CLIENT_CTX, its_ticks);
}

/* One compute job on pipe 0 (aurora engine.rs rules for job n), published; agx16_session_poll
 * retires it. */
static int compute_post(struct agx16_session *s, uint64_t cdm_base, uint64_t cdm_end, const uint64_t (*att)[2],
                        unsigned n_att, uint64_t usc_base, uint32_t ctx)
{
   struct agx16_obj *g = s->g;
   if (s->job.kind)
      return fail(s, "agx16: a job is already in flight", -88);
   if (!g[G_CU_WORK].cpu || !g[G_CU_SEQ].cpu || !g[G_CU_UMA_PAGE].cpu)
      return fail(s, "agx16: session prepared without compute objects", -80);
   const uint32_t n = s->c_jobs + 1;            /* this job's ordinal on compute pipe 0 */
   const uint32_t slot = (n - 1) % AGX16_QUEUE_CAP, head = n % AGX16_QUEUE_CAP;
   const uint64_t counter_va = g[G_CU_UMA_PAGE].va + 0x100;
   /* The pipe's first job installs the unit, and so does the first after a recovery (c_fresh). */
   const bool fresh = n == 1 || s->c_fresh;
   if (fresh) {
      /* A fresh unit: its UMA manager descriptor and pool; later jobs leave both to the firmware. After a
       * recovery the descriptor counts every earlier job completed (Glass's G15C resync: completed = the
       * ordinal), the aborted one included. */
      uint8_t b[AGX16_UMA_DESCRIPTOR_SIZE];
      agx16_uma_manager_image(b, g[G_CU_WORK].va, AGX16_COMPUTE_UMA_SLOT, g[G_CU_POOL_STATE].client,
                              g[G_CU_PAGE_LIST].client, counter_va);
      agx16_put64(b, AGX16_UMA_COMPLETED, n - 1);
      wbytes(s, &g[G_CU_UMA_PAGE], 0, b, sizeof(b));
      agx16_uma_pool_freelist(g[G_CU_POOL_STATE].cpu, g[G_CU_POOL].client);
      s->ops->clean(s->ctx, g[G_CU_POOL_STATE].cpu, AGX16_FREELIST_BYTES);
      agx16_uma_pool_table(g[G_CU_PAGE_LIST].cpu, g[G_CU_POOL].client);
      s->ops->clean(s->ctx, g[G_CU_PAGE_LIST].cpu, 0x4000);
   }
   struct agx16_compute_refs r = {
      .notifier = g[G_C_NOTIFIER].va + 0x400, .qinfo = g[G_C_QINFO].va,
      .user_stamp = g[G_C_USER_STAMP].va, .fw_stamp = g[G_C_FW_STAMP].va, .work = g[G_CU_WORK].va,
      .work_gva = AGX16_WORK_PAGE, .seq = g[G_CU_SEQ].va, .descriptor_fw = g[G_CU_UMA_PAGE].va,
      .preempt_gva = g[G_CU_PREEMPT].client, .its = g[G_CU_ITS].va,
      .stats_fw = s->obj[AGX16_ACTIVITY_COMPUTE].va, .auxiliary_fw = g[G_CU_AUX].va,
      .auxiliary_gva = g[G_CU_AUX].client, .context_store_gva = g[G_CU_CONTEXT_STORE].client,
      .counter_fw = counter_va, .pool_state_gva = g[G_CU_POOL_STATE].client,
      .page_list_gva = g[G_CU_PAGE_LIST].client, .usc_base = usc_base,
      .record_fw = g[G_C_NOTIFIER].va + 0x400,
      .binding_generation = s->binding_generation ? s->binding_generation : 1,
      .uma_slot = AGX16_COMPUTE_UMA_SLOT, .event = AGX16_COMPUTE_EVENT,
      .command_id = ((uint64_t)(n - 1) << 32) | 1, .compute_index = n - 1, .work_818 = 0,
      .target_stamp = agx16_stamp(n), .submitted = n,
   };
   static uint8_t work[AGX16_WORK_SIZE], seq[AGX16_SEQ_SIZE];
   const uint64_t ts[2] = {0, 0};
   if (agx16_compute_encode_att(&r, cdm_base, cdm_end, att, n_att, ctx, 1, ts, work, seq))
      return fail(s, "agx16: compute encoding refused its inputs", -61);
   wbytes(s, &g[G_CU_SEQ], 0, seq, AGX16_SEQ_SIZE);
   if (fresh) {
      wbytes(s, &g[G_CU_WORK], 0, work, AGX16_BODY_ACTIVE_END);
   } else {
      /* Same unit, previous job retired: the static notifier (0xc00..0xd18) and tail
       * (0xee0..0xf08) stay in place; rewrite the active head and the body before the
       * embedded microsequence only (aurora: HEAD_ACTIVE_SIZE, BODY_ACTIVE_START..SEQ_EMBEDDED). */
      wbytes(s, &g[G_CU_WORK], 0, work, 0x180);
      wbytes(s, &g[G_CU_WORK], 0x720, work + 0x720, 0x900 - 0x720);
   }
   if (s->its_per_job) { /* G6: empty ITS cells, so the firmware writes this job's start (agx16_session.h) */
      static const uint8_t none[16];
      wbytes(s, &g[G_CU_ITS], 0, none, sizeof(none));
   }
   if (o32(s, &g[G_C_QSTATE], AGX16_QSTATE_READ) != slot || o32(s, &g[G_C_QSTATE], AGX16_QSTATE_WRITE) != slot ||
       o32(s, &s->chan_state[AGX16_CH_COMPUTE], AGX16_STATE_READ) != s->producer[AGX16_CH_COMPUTE])
      return fail(s, "agx16: compute pipe 0 not idle", -62);
   uint8_t v[8];
   agx16_put64(v, 0, g[G_CU_WORK].va);
   wbytes(s, &g[G_C_RING], slot * 8, v, 8);
   agx16_put64(v, 0, n);
   wbytes(s, &g[G_CU_UMA_PAGE], 0x100, v, 8); /* private UMA counter: the submission count */
   w32(s, &g[G_C_THRESHOLD], 0, n);
   w32(s, &g[G_C_QSTATE], AGX16_QSTATE_WRITE, head);
   post_channel(s, AGX16_CH_COMPUTE, g[G_C_QINFO].va, head, AGX16_COMPUTE_EVENT, n == 1, s->ops->now_us(s->ctx));
   agx16_memset(&s->job, 0, sizeof(s->job));
   s->job.kind = AGX16_JOB_COMPUTE;
   s->job.first = n == 1;
   s->job.n = n;
   s->job.target = agx16_stamp(n);
   s->job.head = head;
   s->job.start_us = s->ops->now_us(s->ctx);
   s->c_fresh = false;
   return 0;
}

int agx16_session_compute_post(struct agx16_session *s, uint64_t cdm_base, uint64_t cdm_end,
                               const uint64_t (*att)[2], unsigned n_att, uint64_t usc_base, uint32_t ctx)
{
   return compute_post(s, cdm_base, cdm_end, att, n_att, usc_base, ctx ? ctx : AGX16_CLIENT_CTX);
}

static void render_status(struct agx16_session *s, struct agx16_render_status *st, uint32_t target);

/* G6: the retired job's ITS cells (agx16_job_result.its), with its_per_job only: no platform call without it. */
static void read_its(struct agx16_session *s, struct agx16_job_result *res, uint32_t kind)
{
   const bool compute = kind == AGX16_JOB_COMPUTE;
   const struct agx16_obj *o = compute ? &s->g[G_CU_ITS] : &s->g[G_PS_SCENE];
   const uint64_t at = compute ? 0 : AGX16_SCENE_ITS;
   const unsigned n = compute ? 2 : 4;
   for (unsigned i = 0; i < 4; i++)
      res->its[i] = 0;
   if (!s->its_per_job || !o->cpu)
      return;
   s->ops->invalidate(s->ctx, o->cpu + at, compute ? 16 : 0x30);
   for (unsigned i = 0; i < n; i++) {
      const uint64_t off = at + (i / 2) * 0x20 + (i % 2) * 8; /* start, end; the FS pair 0x20 on */
      res->its[i] = (uint64_t)agx16_get32(o->cpu, off) | (uint64_t)agx16_get32(o->cpu, off + 4) << 32;
   }
}

/* The job in flight: retired (1, after its settle), running (0) or failed (negative). Its
 * completion signs: the service and firmware stamps at the target, the queue consumed and the
 * channel's completion caught up with its producer (both TA and FS for a render). */
int agx16_session_poll(struct agx16_session *s, struct agx16_job_result *res)
{
   struct agx16_obj *g = s->g;
   struct agx16_job_result local;
   if (!res)
      res = &local;
   const uint32_t kind = s->job.kind;
   if (!kind)
      return 0;
   if (agx16_session_service(s)) {
      s->job.kind = 0;
      return -30;
   }
   const uint32_t target = s->job.target;
   bool ok;
   uint32_t phase;
   uint64_t now, since;
   if (kind == AGX16_JOB_COMPUTE) {
      ok = o32(s, &g[G_C_USER_STAMP], 0) == target && o32(s, &g[G_C_FW_STAMP], 0) == target &&
           o32(s, &g[G_C_QSTATE], AGX16_QSTATE_READ) == s->job.head &&
           o32(s, &s->chan_state[AGX16_CH_COMPUTE], AGX16_STATE_COMPLETION) == s->producer[AGX16_CH_COMPUTE];
      now = s->ops->now_us(s->ctx);
      /* the post may have read another CPU's clock (a guest's virtual counters can disagree by
       * a little): never let a difference wrap */
      since = now > s->job.start_us ? now - s->job.start_us : 0;
      phase = o32(s, &s->obj[AGX16_FIRMWARE_DATA], AGX16_FD_PHASE);
   } else {
      struct agx16_render_status *st = &res->st;
      render_status(s, st, target);
      now = s->ops->now_us(s->ctx);
      since = now > s->job.start_us ? now - s->job.start_us : 0;
      st->elapsed_us = (uint32_t)since;
      ok = st->ta_stamp == target && st->fs_stamp == target && st->ta_fw_stamp == target &&
           st->fs_fw_stamp == target && st->ta_read == s->job.ta_head && st->fs_read == s->job.fs_head &&
           o32(s, &s->chan_state[AGX16_CH_TA], AGX16_STATE_COMPLETION) == s->producer[AGX16_CH_TA] &&
           o32(s, &s->chan_state[AGX16_CH_FS], AGX16_STATE_COMPLETION) == s->producer[AGX16_CH_FS];
      phase = st->phase;
   }
   if (ok) {
      if (!s->job.stable_us || now < s->job.stable_us)
         s->job.stable_us = now;
      /* the first job of a pipe proves it with a long settle; later jobs only need the stamps */
      if (now - s->job.stable_us >= (s->job.first ? 50000u : s->settle_us ? s->settle_us : 1000u)) {
         res->kind = kind;
         read_its(s, res, kind);
         if (kind == AGX16_JOB_COMPUTE) {
            s->ops->invalidate(s->ctx, g[G_CU_ITS].cpu, 16);
            res->its_ticks = agx16_get32(g[G_CU_ITS].cpu, 8) - agx16_get32(g[G_CU_ITS].cpu, 0);
            s->c_jobs = s->job.n;
            say(s, "agx16: compute job retired");
         } else {
            s->r_draws = s->job.n;
            s->r_submitted = s->job.submitted;
            s->r_tilemap_dirty = s->job.tilemap_dirty;
            s->r_heap_dirty = s->job.heap_dirty;
            say(s, "agx16: render retired");
         }
         s->job.kind = 0;
         return 1;
      }
   } else {
      s->job.stable_us = 0;
   }
   /* With recovery set, phase 1 is the firmware's halt waiting for the host: the job stays in flight and the session
    * ready, for agx16_session_recover. Phase 3 only answers the host's 2, which no recovery is giving now. */
   if (phase == AGX16_PHASE_HALTED && s->recover)
      return AGX16_HALTED;
   if (phase == 1 || phase == 3) {
      s->job.kind = 0;
      return kind == AGX16_JOB_COMPUTE ? lost(s, "agx16: firmware halted for recovery during the compute job", -63)
                                       : lost(s, "agx16: firmware halted for recovery during the render", -85);
   }
   if (!ok && since > AGX16_JOB_TIMEOUT_US) {
      s->job.kind = 0;
      return kind == AGX16_JOB_COMPUTE ? lost(s, "agx16: compute job not retired", -64)
                                       : lost(s, "agx16: render not retired", -86);
   }
   return 0;
}

/* Post, then poll until the job retires: the synchronous calls. A halt with recovery set is recovered here: the
 * call returns AGX16_HALTED once the firmware aborted the job and runs again, or the recovery's loss. */
static int wait_job(struct agx16_session *s, struct agx16_job_result *res)
{
   const uint32_t step = !s->job.first && s->poll_us ? s->poll_us : 1000;
   for (;;) {
      const int rc = agx16_session_poll(s, res);
      if (rc == AGX16_HALTED) {
         const int rr = agx16_session_recover(s);
         return rr < 0 ? rr : AGX16_HALTED;
      }
      if (rc)
         return rc < 0 ? rc : 0;
      s->ops->udelay(s->ctx, step);
   }
}

static int compute_submit(struct agx16_session *s, uint64_t cdm_base, uint64_t cdm_end, const uint64_t (*att)[2],
                          unsigned n_att, uint64_t usc_base, uint32_t ctx, uint32_t *its_ticks)
{
   struct agx16_job_result res;
   agx16_memset(&res, 0, sizeof(res));
   int rc = compute_post(s, cdm_base, cdm_end, att, n_att, usc_base, ctx);
   if (!rc)
      rc = wait_job(s, &res);
   if (!rc)
      *its_ticks = res.its_ticks;
   return rc;
}

/* ---- render ------------------------------------------------------------------------------- */

/* A channel record and its WRITE advance, without the doorbell (aurora Channels::post). */
static void post_record(struct agx16_session *s, int ch, uint64_t qinfo, uint16_t head, uint8_t event,
                        uint8_t new_queue, uint64_t stamp)
{
   uint8_t rec[AGX16_CHANNEL_RECORD];
   uint32_t p = s->producer[ch];
   agx16_submit_record(rec, stamp, qinfo, (uint32_t)ch, head, event, new_queue);
   wbytes(s, &s->chan_ring[ch], p * AGX16_CHANNEL_RECORD, rec, sizeof(rec));
   s->producer[ch] = (p + 1) % AGX16_RING_SLOTS;
   w32(s, &s->chan_state[ch], AGX16_STATE_WRITE, s->producer[ch]);
}

static void w64(struct agx16_session *s, const struct agx16_obj *o, uint64_t off, uint64_t v)
{
   uint8_t b[8];
   agx16_put64(b, 0, v);
   wbytes(s, o, off, b, 8);
}

static void render_status(struct agx16_session *s, struct agx16_render_status *st, uint32_t target)
{
   struct agx16_obj *g = s->g;
   st->target = target;
   st->ta_stamp = o32(s, &g[G_TA_USER_STAMP], 0);
   st->fs_stamp = o32(s, &g[G_FS_USER_STAMP], 0);
   st->ta_fw_stamp = o32(s, &g[G_TA_FW_STAMP], 0);
   st->fs_fw_stamp = o32(s, &g[G_FS_FW_STAMP], 0);
   st->ta_read = o32(s, &g[G_TA_QSTATE], AGX16_QSTATE_READ);
   st->ta_write = o32(s, &g[G_TA_QSTATE], AGX16_QSTATE_WRITE);
   st->fs_read = o32(s, &g[G_FS_QSTATE], AGX16_QSTATE_READ);
   st->fs_write = o32(s, &g[G_FS_QSTATE], AGX16_QSTATE_WRITE);
   st->phase = o32(s, &s->obj[AGX16_FIRMWARE_DATA], AGX16_FD_PHASE);
}

int agx16_render_check_layers(const struct agx16_cmd_render *cmd, unsigned n_vertex_att, unsigned n_fragment_att,
                              unsigned max_layers)
{
   const unsigned layers = max_layers <= 1 ? 1 : max_layers < AGX16_MAX_LAYERS ? max_layers : AGX16_MAX_LAYERS;
   if (!cmd->width_px || !cmd->height_px || !cmd->layers || cmd->layers > layers ||
       (cmd->samples != 1 && cmd->samples != 2 && cmd->samples != 4) ||
       (cmd->utile_width_px != 16 && cmd->utile_width_px != 32) ||
       (cmd->utile_height_px != 16 && cmd->utile_height_px != 32) ||
       n_vertex_att > 16 || n_fragment_att > 16)
      return -82;
   return 0;
}

int agx16_render_check(const struct agx16_cmd_render *cmd, unsigned n_vertex_att, unsigned n_fragment_att)
{
   return agx16_render_check_layers(cmd, n_vertex_att, n_fragment_att, 1);
}

/* ---- render coverage (G6): room for a render ---------------------------------------------------- */

uint32_t agx16_render_pb_blocks(const struct agx16_cmd_render *cmd)
{
   const uint64_t tiles = (uint64_t)((cmd->width_px + 31u) / 32u) * ((cmd->height_px + 31u) / 32u);
   const uint64_t blocks = ((tiles + 127) / 128 + 7) & ~7ull;
   return blocks ? (uint32_t)blocks : 8;
}

/* Zero the first `bytes` of a span (its prepared object, then its chunks in GVA order) and write them back. */
static void zero_span(struct agx16_session *s, unsigned span, uint64_t bytes)
{
   const struct agx16_obj *o = &s->g[span_object[span]];
   uint64_t n = bytes < o->bytes ? bytes : o->bytes;
   if (n && o->cpu) {
      agx16_memset(o->cpu, 0, n);
      s->ops->clean(s->ctx, o->cpu, n);
   }
   bytes -= n;
   for (uint32_t i = 0; i < s->room.chunks && bytes; i++) {
      const struct agx16_obj *c = &s->room.chunk[i];
      if (s->room.span[i] != span)
         continue;
      n = bytes < c->bytes ? bytes : c->bytes;
      agx16_memset(c->cpu, 0, n);
      s->ops->clean(s->ctx, c->cpu, n);
      bytes -= n;
   }
}

/* A chunk's firmware leaves, in L3 tables prepare made (the static assertion above): never a new table after publish,
 * and every leaf checked unused before any is written, so a refusal leaves the window as it was. */
static uint8_t *l3_find(struct agx16_session *s, uint64_t va)
{
   const uint16_t index = (uint16_t)((va >> 25) & 2047);
   for (int i = 0; i < s->l3_count; i++)
      if (s->l3[i].index == index)
         return s->l3[i].cpu;
   return 0;
}

static int map_host_room(struct agx16_session *s, uint64_t va, uint64_t pa, uint64_t bytes, uint64_t pte)
{
   for (uint64_t off = 0; off < bytes; off += PAGE) {
      const uint8_t *t = l3_find(s, va + off);
      const uint64_t i2 = ((va + off) >> 14) & 2047;
      if (!t || agx16_get32(t, i2 * 8) || agx16_get32(t, i2 * 8 + 4))
         return -1;
   }
   for (uint64_t off = 0; off < bytes; off += PAGE) {
      uint8_t *t = l3_find(s, va + off);
      agx16_put64(t, (((va + off) >> 14) & 2047) * 8, ((pa + off) & AGX16_PA_MASK) | pte);
      if (off + PAGE >= bytes || (((va + off + PAGE) >> 25) & 2047) != (((va + off) >> 25) & 2047))
         s->ops->clean(s->ctx, t, PAGE);
   }
   return 0;
}

/* One 4 MiB chunk at the span's end: RAM, the firmware window (the TPC only), agx16's own client context. */
static int room_chunk(struct agx16_session *s, unsigned span)
{
   struct agx16_room *rm = &s->room;
   const struct agx16_obj *o = &s->g[span_object[span]];
   struct agx16_obj *c = &rm->chunk[rm->chunks];
   const uint64_t off = o->bytes + (uint64_t)rm->grown[span] * AGX16_GROW_CHUNK;
   agx16_memset(c, 0, sizeof(*c));
   if (rm->chunks >= AGX16_GROW_CHUNKS || alloc_obj(s, c, AGX16_GROW_CHUNK)) {
      agx16_memset(c, 0, sizeof(*c));
      rm->alloc_failed++;
      return fail(s, "agx16: no RAM for a 4 MiB render chunk", -120);
   }
   c->client = o->client + off;
   if (span == AGX16_SPAN_TPC) {
      c->va = o->va + off;
      c->pte = o->pte;
   }
   if ((c->va && map_host_room(s, c->va, c->pa, c->bytes, c->pte)) ||
       agx16_session_map(s, c->client, c->pa, c->bytes)) {
      rm->broken = true; /* the chunk stays where it is, counted nowhere: nothing names it */
      return fail(s, "agx16: a render chunk could not be mapped", -121);
   }
   rm->span[rm->chunks++] = (uint8_t)span;
   rm->grown[span]++;
   return 0;
}

int agx16_session_render_room(struct agx16_session *s, const struct agx16_cmd_render *cmd, unsigned *added)
{
   struct agx16_room *rm = &s->room;
   unsigned n = 0;
   int rc = 0;
   if (added)
      *added = 0;
   if (!s->render || !s->g[G_PS_TA_WORK].cpu)
      return fail(s, "agx16: session prepared without render objects", -80);
   if (s->job.kind)
      return fail(s, "agx16: a job is already in flight", -88);
   if (agx16_render_check_layers(cmd, 0, 0, rm->max_layers))
      return fail(s, "agx16: render geometry outside what agx16 handles", -82);
   rm->calls++;
   struct agx16_geometry geo;
   agx16_render_geometry(&geo, cmd, s->g[G_PS_HEAP].client, 1, 16);
   const uint64_t want[AGX16_SPANS] = {geo.tpc_bytes, geo.tilemap_bytes,
                                       (uint64_t)agx16_render_pb_blocks(cmd) * AGX16_PB_BLOCK_BYTES};
   /* every bound first: a TPC or tilemap past its cap refuses the render before anything is allocated */
   for (unsigned sp = AGX16_SPAN_TPC; sp <= AGX16_SPAN_TILEMAP; sp++)
      if (want[sp] > s->g[span_object[sp]].bytes + (uint64_t)rm->cap[sp] * AGX16_GROW_CHUNK) {
         rm->refused++;
         return fail(s, "agx16: render geometry needs more TPC or tilemap than pass slot 0 may grow to", -83);
      }
   for (unsigned sp = 0; sp < AGX16_SPANS && !rc; sp++)
      while (agx16_span_bytes(s, sp) < want[sp] && rm->grown[sp] < rm->cap[sp]) {
         rc = rm->broken ? fail(s, "agx16: render growth stopped after a mapping failure", -121) : room_chunk(s, sp);
         if (rc)
            break;
         n++;
         if (sp == AGX16_SPAN_PB)
            s->r_fresh = true; /* the PB manager and lists name the new blocks from the next InitBM on */
      }
   /* the PB is the render's to start with, not to fit: a heap short of what it wants is the firmware's partial
    * renders, so a PB chunk that failed refuses nothing once the TPC and the tilemap fit */
   if (rc && agx16_span_bytes(s, AGX16_SPAN_TPC) >= want[AGX16_SPAN_TPC] &&
       agx16_span_bytes(s, AGX16_SPAN_TILEMAP) >= want[AGX16_SPAN_TILEMAP])
      rc = 0;
   const uint64_t pb = agx16_span_bytes(s, AGX16_SPAN_PB);
   rm->pb_short = want[AGX16_SPAN_PB] > pb ? (uint32_t)((want[AGX16_SPAN_PB] - pb) / AGX16_PB_BLOCK_BYTES) : 0;
   if (added)
      *added = n;
   return rc;
}

int agx16_session_render(struct agx16_session *s, const struct agx16_cmd_render *cmd,
                         const struct agx16_attachment *vertex_att, unsigned n_vertex_att,
                         const struct agx16_attachment *fragment_att, unsigned n_fragment_att,
                         uint64_t usc_base, struct agx16_render_status *st)
{
   struct agx16_job_result res;
   agx16_memset(&res, 0, sizeof(res));
   agx16_memset(st, 0, sizeof(*st));
   int rc = agx16_session_render_post(s, cmd, vertex_att, n_vertex_att, fragment_att, n_fragment_att, usc_base,
                                      s->client_ctx);
   if (!rc)
      rc = wait_job(s, &res);
   *st = res.st;
   return rc;
}

int agx16_session_render_post(struct agx16_session *s, const struct agx16_cmd_render *cmd,
                              const struct agx16_attachment *vertex_att, unsigned n_vertex_att,
                              const struct agx16_attachment *fragment_att, unsigned n_fragment_att,
                              uint64_t usc_base, uint32_t ctx_in)
{
   struct agx16_obj *g = s->g;
   if (s->job.kind)
      return fail(s, "agx16: a job is already in flight", -88);
   if (!s->render || !g[G_PS_TA_WORK].cpu)
      return fail(s, "agx16: session prepared without render objects", -80);
   /* A first render installs the allocator unit and a fresh PB epoch (InitBM). A later one, after
    * the previous retired, reuses both as aurora does for the same VM's retired epoch of the slot
    * (pools.rs reusable_for_mask_mode: no InitBM) and the pass slot's clean same-VM reuse
    * (slots.rs claim_pass_in, PassSlot::scrub_clean; full work false). The first render after a
    * recovery installs both again (r_fresh), as Glass's G15C resync does (a new PB epoch, InitBM),
    * and keeps the pair's ordinals: its FS queue is not new and its settle is not the first's. */
   const bool first = s->r_draws == 0;
   const bool fresh = first || s->r_fresh;
   if (agx16_render_check_layers(cmd, n_vertex_att, n_fragment_att, s->room.max_layers))
      return fail(s, "agx16: render geometry outside what agx16 handles", -82);

   /* aurora prefix_render, member 0, render pair 0, no prior render, fresh PB epoch */
   const uint32_t pair_draw = s->r_draws + 1, draw = pair_draw;
   const uint32_t target = agx16_stamp(pair_draw), k = 0;
   const uint32_t ctx = ctx_in ? ctx_in : AGX16_CLIENT_CTX;
   const uint32_t heap_blocks = pb_total(s); /* the prepared heap and every chunk it grew by (G6) */
   const uint64_t heap = g[G_PB_HEAP].client;

   if (fresh) {
   /* render allocator unit 0 (pools.rs Allocator::new_at + slots.rs init_uma_pool); after a
    * recovery its descriptor counts every earlier render completed (Glass's G15C resync) */
   agx16_uma_pool_freelist(g[G_RU_STATE].cpu, g[G_RU_POOL].client);
   s->ops->clean(s->ctx, g[G_RU_STATE].cpu, AGX16_FREELIST_BYTES);
   agx16_uma_pool_table(g[G_RU_LIST].cpu, g[G_RU_POOL].client);
   s->ops->clean(s->ctx, g[G_RU_LIST].cpu, 0x4000);
   uint8_t d[AGX16_UMA_DESCRIPTOR_SIZE];
   agx16_render_uma_manager_image(d, g[G_RU_DESCRIPTOR].va, AGX16_RENDER_UMA_SLOT + k,
                                  g[G_RU_STATE].client, g[G_RU_LIST].client, g[G_RU_SUBMITTED].va);
   agx16_put64(d, AGX16_UMA_COMPLETED, s->r_submitted);
   wbytes(s, &g[G_RU_DESCRIPTOR], 0, d, sizeof(d));

   /* PB epoch on slot k (pools.rs PbEpoch::prepare_with_scs_for) */
   for (uint32_t i = 0; i < heap_blocks * AGX16_PB_PAGES_PER_BLOCK; i++)
      agx16_put32(g[G_PB_PAGES].cpu, 4 * i, agx16_pb_page_record(heap, i));
   s->ops->clean(s->ctx, g[G_PB_PAGES].cpu, AGX16_PB_PAGE_LIST_SIZE);
   for (uint32_t b = 0; b < heap_blocks; b++)
      agx16_put64(g[G_PB_BLOCKS].cpu, 8 * b, agx16_pb_block_record(heap, b));
   s->ops->clean(s->ctx, g[G_PB_BLOCKS].cpu, AGX16_PB_BLOCK_LIST_SIZE);
   w32(s, &g[G_PB_NC], 0, agx16_pb_posted_blocks(heap_blocks));
   w32(s, &g[G_PB_NC], 4, agx16_pb_posted_blocks(heap_blocks));
   w64(s, &g[G_PB_NC], 0x100, 1);
   uint8_t m[AGX16_PB_MANAGER_SIZE];
   agx16_pb_manager_image(m, k, g[G_PB_PAGES].va, g[G_PB_PAGES].client, g[G_PB_BLOCKS].va,
                          g[G_PB_NC].va, g[G_PB_NC].va + 0x100, heap_blocks);
   wbytes(s, &g[G_PB_CACHED], k * AGX16_PB_MANAGER_STRIDE, m, sizeof(m));
   } else {
      /* clean same-VM reuse: zero the tilemap span and heap header the last render dirtied */
      if (s->r_tilemap_dirty)
         zero_span(s, AGX16_SPAN_TILEMAP, s->r_tilemap_dirty); /* into its chunks too (G6) */
      if (s->r_heap_dirty) {
         agx16_memset(g[G_PS_HEAP].cpu, 0, s->r_heap_dirty);
         s->ops->clean(s->ctx, g[G_PS_HEAP].cpu, s->r_heap_dirty);
      }
   }

   /* refs (engine.rs render_refs, pools.rs Allocator::refs) */
   const uint64_t pb_mgr = g[G_PB_CACHED].va + k * AGX16_PB_MANAGER_STRIDE;
   const struct agx16_render_refs r = {
      .notifier = g[G_R_NOTIFIER].va,
      .fs_notifier = g[G_R_FS_NOTIFIER].va,
      .legacy_empty = g[G_LEGACY_EMPTY].va,
      .qinfo = {g[G_TA_QINFO].va, g[G_FS_QINFO].va},
      .user_stamp = {g[G_TA_USER_STAMP].va, g[G_FS_USER_STAMP].va},
      .fw_stamp = {g[G_TA_FW_STAMP].va, g[G_FS_FW_STAMP].va},
      .uma_mgr = {g[G_RU_DESCRIPTOR].va, g[G_RU_DESCRIPTOR].va},
      .uma_aux = {g[G_RU_AUX].va + 0x100, g[G_RU_AUX].va + 0x200},
      .uma_gpu = g[G_RU_AUX].client,
      .pb_mgr = pb_mgr,
      .scene_list = 0,
      .mgr_misc = g[G_PB_NC].va + 0x200,
      .pb_init_blocks = heap_blocks,
      .parameter_id = k,
      .generation = s->binding_generation ? s->binding_generation : 1,
      .activity = {s->obj[AGX16_ACTIVITY_TILER].va + 4, s->obj[AGX16_ACTIVITY_FRAGMENT].va + 8},
      .counter = {2ull * draw, 2ull * draw - 1},
      .uma_submitted = s->r_submitted + 2,
      .uuid = draw + 1,
      .usc_base = usc_base,
      .event = {AGX16_TA_EVENT, AGX16_FS_EVENT},
   };
   const struct agx16_pass_refs p = {
      .ta_work = g[G_PS_TA_WORK].va,
      .ta_work_gva = g[G_PS_TA_WORK].lower,
      .fs_work = g[G_PS_FS_WORK].va,
      .fs_work_gva = g[G_PS_FS_WORK].lower,
      .ta_seq = g[G_PS_TA_SEQ].va,
      .fs_seq = g[G_PS_FS_SEQ].va,
      .scene = g[G_PS_SCENE].va,
      .tpc_gva = g[G_PS_TPC].client,
      .tpc_fw = g[G_PS_TPC].va,
      .tilemap_gva = g[G_PS_TILEMAP].client,
      .heap_gva = g[G_PS_HEAP].client,
      .scene_user_gva = g[G_PS_SCENE_USER].client,
      .scene_list = g[G_PS_SCENE_LIST].client,
      .scratch_fw = g[G_PS_SCENE_USER].va,
      .pre_gva = {g[G_PS_PRE0].client, g[G_PS_PRE1].client, g[G_PS_PRE2].client},
      .fs_scratch_gva = g[G_PS_FS_SCRATCH].client,
      .aux_gva = g[G_PS_AUX].client,
      .its = g[G_PS_ITS].va,
      .ta_scratch = g[G_PS_TA_SCRATCH].va,
   };
   struct agx16_geometry geo;
   agx16_render_geometry(&geo, cmd, p.heap_gva, 1, 16);
   if (geo.tpc_bytes > agx16_span_bytes(s, AGX16_SPAN_TPC) ||
       geo.tilemap_bytes > agx16_span_bytes(s, AGX16_SPAN_TILEMAP))
      return fail(s, "agx16: render geometry needs more TPC or tilemap than pass slot 0 has", -83);

   /* encode (full work: first use of the pass slot), in heap scratch (no large statics: aura's
    * image size is bounded) */
   if (!s->rscratch) {
      uint64_t pa;
      if (s->ops->alloc(s->ctx, 0x8000, &pa, &s->rscratch))
         return fail(s, "agx16: render scratch allocation failed", -87);
   }
   uint8_t *ta = s->rscratch, *fs = ta + 0x1000, *tq = fs + 0x1000, *fq = tq + 0x400;
   uint8_t *scene = s->rscratch + 0x4000;
   const uint64_t no_ts[4] = {0, 0, 0, 0};
   agx16_encode_ta(&r, &p, cmd, no_ts, ctx, target, &geo, ta, tq);
   agx16_encode_fs(&r, &p, cmd, no_ts, ctx, usc_base, target, &geo, fs, fq, AGX16_FS_SEQ_SIZE);
   if (s->room.partial_zs_store) /* G6: a partial render keeps the depth and stencil it has drawn so far */
      agx16_put64(fs, AGX16_FS_PARTIAL_ZLS, cmd->zls_ctrl | (cmd->depth.base ? AGX16_ZLS_Z_STORE : 0) |
                                               (cmd->stencil.base ? AGX16_ZLS_S_STORE : 0));
   agx16_render_attachments(tq, 0, AGX16_TA_FINALIZE, vertex_att, n_vertex_att);
   agx16_render_attachments(fq, 1, AGX16_FS_FINALIZE, fragment_att, n_fragment_att);
   if (fresh) {
      agx16_fill_scene(&r, &p, scene, AGX16_SCENE_SIZE);
      agx16_scene_render(&r, &p, no_ts, ctx, target, true, scene);
      wbytes(s, &g[G_PS_TA_WORK], 0, ta, AGX16_TA_WORK_SIZE);
      wbytes(s, &g[G_PS_FS_WORK], 0, fs, AGX16_FS_WORK_SIZE);
      wbytes(s, &g[G_PS_SCENE], 0, scene, AGX16_SCENE_SIZE);
   } else {
      /* prefix_render with full_work false: the work images' active head and tail, and the
       * scene's header, cleared middle, prefix (no InitBM), submitted count and timestamp cells */
      wbytes(s, &g[G_PS_TA_WORK], 0, ta, AGX16_TA_HEAD_ACTIVE);
      wbytes(s, &g[G_PS_TA_WORK], AGX16_TA_TAIL_ACTIVE, ta + AGX16_TA_TAIL_ACTIVE,
             AGX16_TA_WORK_SIZE - AGX16_TA_TAIL_ACTIVE);
      wbytes(s, &g[G_PS_FS_WORK], 0, fs, AGX16_FS_HEAD_ACTIVE);
      wbytes(s, &g[G_PS_FS_WORK], AGX16_FS_TAIL_ACTIVE, fs + AGX16_FS_TAIL_ACTIVE,
             AGX16_FS_WORK_SIZE - AGX16_FS_TAIL_ACTIVE);
      agx16_memset(scene, 0, 0x800);
      agx16_fill_scene(&r, &p, scene, 0x800);         /* its first 0x80 bytes are encode::scene */
      agx16_scene_render(&r, &p, no_ts, ctx, target, false, scene); /* prefix: barrier at +0x340 */
      wbytes(s, &g[G_PS_SCENE], 0, scene, 0x80);
      wbytes(s, &g[G_PS_SCENE], 0x80, scene + 0x80, 0x280);  /* fill(0x80, 0, 0x280) */
      wbytes(s, &g[G_PS_SCENE], 0x300, scene + 0x300, 0x80); /* scene_prefix */
      w64(s, &g[G_PS_SCENE], 0x500, r.uma_submitted);
      /* the ITS cells (read at the retirement, G6) and the user timestamp pointers */
      agx16_memset(scene + AGX16_SCENE_ITS, 0, 0x40);
      wbytes(s, &g[G_PS_SCENE], AGX16_SCENE_ITS, scene + AGX16_SCENE_ITS, 0x40);
   }
   wbytes(s, &g[G_PS_TA_SEQ], 0, tq, AGX16_TA_SEQ_SIZE);
   wbytes(s, &g[G_PS_FS_SEQ], 0, fq, AGX16_FS_SEQ_SIZE);

   /* the queues must be idle: TA holds the registration barrier (slot 0), FS is unused */
   const uint32_t ta0 = o32(s, &g[G_TA_QSTATE], AGX16_QSTATE_WRITE);
   const uint32_t fs0 = o32(s, &g[G_FS_QSTATE], AGX16_QSTATE_WRITE);
   if (o32(s, &g[G_TA_QSTATE], AGX16_QSTATE_READ) != ta0 || o32(s, &g[G_FS_QSTATE], AGX16_QSTATE_READ) != fs0 ||
       o32(s, &s->chan_state[AGX16_CH_TA], AGX16_STATE_READ) != s->producer[AGX16_CH_TA] ||
       o32(s, &s->chan_state[AGX16_CH_FS], AGX16_STATE_READ) != s->producer[AGX16_CH_FS])
      return fail(s, "agx16: render pair 0 not idle", -84);
   uint32_t ta_head = ta0, fs_head = fs0;

   /* TA ring: InitBM (fresh PB only), then the TA work */
   uint8_t rec[AGX16_RENDER_BARRIER_SIZE];
   if (fresh) {
      agx16_initbm(rec, ctx, r.parameter_id, pb_mgr, target);
      wbytes(s, &g[G_PB_CACHED], AGX16_PB_INITBM_OFF, rec, AGX16_INITBM_SIZE);
      w64(s, &g[G_TA_RING], 8 * ta_head, g[G_PB_CACHED].va + AGX16_PB_INITBM_OFF);
      ta_head = (ta_head + 1) % AGX16_QUEUE_CAP;
   }
   /* FS ring: the paired fragment's own TA dependency, then the FS work */
   agx16_render_barrier(rec, r.fw_stamp[0], target, r.event[0], target, AGX16_BARRIER_STAMP);
   wbytes(s, &g[G_PS_BARRIERS], 0, rec, AGX16_RENDER_BARRIER_SIZE);
   w64(s, &g[G_TA_RING], 8 * ta_head, g[G_PS_TA_WORK].va);
   ta_head = (ta_head + 1) % AGX16_QUEUE_CAP;
   w64(s, &g[G_FS_RING], 8 * fs_head, g[G_PS_BARRIERS].va);
   fs_head = (fs_head + 1) % AGX16_QUEUE_CAP;
   w64(s, &g[G_FS_RING], 8 * fs_head, g[G_PS_FS_WORK].va);
   fs_head = (fs_head + 1) % AGX16_QUEUE_CAP;

   /* publish (publish_prefix_body): submitted counter, thresholds, producers, records, doorbells */
   w64(s, &g[G_RU_SUBMITTED], 0, r.uma_submitted);
   w32(s, &g[G_R_THRESHOLD], 0, pair_draw);
   w32(s, &g[G_R_THRESHOLD], 8, pair_draw);
   w32(s, &g[G_TA_QSTATE], AGX16_QSTATE_WRITE, ta_head);
   w32(s, &g[G_FS_QSTATE], AGX16_QSTATE_WRITE, fs_head);
   const uint64_t now = s->ops->now_us(s->ctx);
   /* the FS queue is new with the pair's first post, the one a recovery may have ended included */
   post_record(s, AGX16_CH_FS, g[G_FS_QINFO].va, (uint16_t)fs_head, AGX16_FS_EVENT, s->r_posts == 0, now);
   post_record(s, AGX16_CH_TA, g[G_TA_QINFO].va, (uint16_t)ta_head, AGX16_TA_EVENT, 0, now);
   fw_send(s, AGX16_EP_DOORBELL, AGX16_DB_CHANNEL(AGX16_CH_FS));
   fw_send(s, AGX16_EP_DOORBELL, AGX16_DB_CHANNEL(AGX16_CH_TA));

   /* completion (agx16_session_poll): both service stamps and firmware stamps at target, both
    * queues consumed; retirement commits the pair's draw count and what this render dirtied */
   agx16_memset(&s->job, 0, sizeof(s->job));
   s->job.kind = AGX16_JOB_RENDER;
   s->job.first = first;
   s->job.n = pair_draw;
   s->job.target = target;
   s->job.ta_head = ta_head;
   s->job.fs_head = fs_head;
   s->job.submitted = r.uma_submitted;
   s->job.tilemap_dirty = geo.tilemap_bytes;
   s->job.heap_dirty = cmd->layers > 1 ? 0x1000 : 0x200;
   s->job.tpc_dirty = geo.tpc_bytes;
   s->job.start_us = s->ops->now_us(s->ctx);
   s->r_posts++;
   s->r_fresh = false;
   return 0;
}

/* ---- a captured render as one package (see agx16_session.h) --------------------------------- */

static uint64_t g64(const uint8_t *b, uint64_t off)
{
   return (uint64_t)agx16_get32(b, off) | (uint64_t)agx16_get32(b, off + 4) << 32;
}

int agx16_session_run_package(struct agx16_session *s, const uint8_t *pkg, uint64_t len,
                              struct agx16_render_status *st, const uint8_t **target,
                              uint64_t *target_bytes)
{
   enum { HDR = 6 * 8 + 320, ATT = 24, MAP = 32, BACK = 16, MAX_MAPS = 64, MAX_BACKS = 64 };
   *target = 0;
   *target_bytes = 0;
   if (s->job.kind)
      return fail(s, "agx16: a job is already in flight", -88);
   if (len < HDR || g64(pkg, 0) != AGX16_RPKG_MAGIC)
      return fail(s, "agx16: not a render package", -95);
   const uint64_t n_maps = g64(pkg, 8), n_backs = g64(pkg, 16), n_vatt = g64(pkg, 24);
   const uint64_t n_fatt = g64(pkg, 32), usc_base = g64(pkg, 40);
   if (n_maps > MAX_MAPS || n_backs > MAX_BACKS || n_vatt > 16 || n_fatt > 16 || !n_fatt)
      return fail(s, "agx16: render package counts out of range", -96);
   const uint64_t att_off = HDR, map_off = att_off + (n_vatt + n_fatt) * ATT;
   const uint64_t back_off = map_off + n_maps * MAP, end = back_off + n_backs * BACK;
   if (end > len)
      return fail(s, "agx16: render package truncated", -97);
   struct agx16_cmd_render cmd;
   agx16_memcpy(&cmd, pkg + 48, sizeof(cmd));
   struct agx16_attachment att[32];
   agx16_memcpy(att, pkg + att_off, (n_vatt + n_fatt) * ATT);
   uint64_t pa[MAX_BACKS];
   uint8_t *cpu[MAX_BACKS];
   const bool replay = s->pkg_backings != 0;
   if (replay) {
      /* the same layout again: new bytes into the installed backings, no mapping */
      if (n_backs != s->pkg_backings)
         return fail(s, "agx16: replayed render package has another layout", -103);
      for (uint64_t b = 0; b < n_backs; b++) {
         const uint64_t size = g64(pkg, back_off + b * BACK), data = g64(pkg, back_off + b * BACK + 8);
         if (size != s->pkg_size[b] || data > len || size > len - data)
            return fail(s, "agx16: replayed render package has another layout", -103);
         agx16_memcpy(s->pkg_cpu[b], pkg + data, size);
         s->ops->clean(s->ctx, s->pkg_cpu[b], size);
         cpu[b] = s->pkg_cpu[b];
         pa[b] = 0;
      }
   }
   for (uint64_t b = 0; b < n_backs && !replay; b++) {
      const uint64_t size = g64(pkg, back_off + b * BACK), data = g64(pkg, back_off + b * BACK + 8);
      if (!size || (size & (PAGE - 1)) || data > len || size > len - data)
         return fail(s, "agx16: render package backing out of range", -98);
      bool usc = false;
      for (uint64_t m = 0; m < n_maps; m++)
         usc |= g64(pkg, map_off + m * MAP + 16) == b && g64(pkg, map_off + m * MAP) == AGX16_USC_WINDOW;
      if (usc) {
         if (size != PAGE || !s->g[G_USC_BASE_PAGE].cpu)
            return fail(s, "agx16: the USC window's backing is not one page", -99);
         pa[b] = s->g[G_USC_BASE_PAGE].pa;
         cpu[b] = s->g[G_USC_BASE_PAGE].cpu;
      } else if (s->ops->alloc(s->ctx, size, &pa[b], &cpu[b])) {
         return fail(s, "agx16: render package backing allocation failed", -100);
      }
      agx16_memcpy(cpu[b], pkg + data, size);
      s->ops->clean(s->ctx, cpu[b], size);
   }
   for (uint64_t m = 0; m < n_maps && !replay; m++) {
      const uint64_t va = g64(pkg, map_off + m * MAP), size = g64(pkg, map_off + m * MAP + 8);
      const uint64_t b = g64(pkg, map_off + m * MAP + 16), off = g64(pkg, map_off + m * MAP + 24);
      if (b >= n_backs || (off & (PAGE - 1)) || off + size > g64(pkg, back_off + b * BACK))
         return fail(s, "agx16: render package mapping out of range", -101);
      if (va == AGX16_USC_WINDOW)
         continue; /* already the session's USC base page mapping */
      int rc = agx16_session_map(s, va, pa[b] + off, size);
      if (rc)
         return rc;
   }
   if (!replay) {
      s->pkg_backings = (uint32_t)n_backs;
      for (uint64_t b = 0; b < n_backs; b++) {
         s->pkg_size[b] = g64(pkg, back_off + b * BACK);
         s->pkg_cpu[b] = cpu[b];
      }
   }
   /* the render target: the first fragment attachment, inside one mapping */
   const struct agx16_attachment *rt = &att[n_vatt];
   for (uint64_t m = 0; m < n_maps && !*target; m++) {
      const uint64_t va = g64(pkg, map_off + m * MAP), size = g64(pkg, map_off + m * MAP + 8);
      const uint64_t b = g64(pkg, map_off + m * MAP + 16), off = g64(pkg, map_off + m * MAP + 24);
      if (rt->pointer >= va && rt->pointer + rt->size <= va + size) {
         *target = cpu[b] + off + (rt->pointer - va);
         *target_bytes = rt->size;
      }
   }
   if (!*target)
      return fail(s, "agx16: the render target is in no mapping", -102);
   int rc = agx16_session_render(s, &cmd, att, (unsigned)n_vatt, att + n_vatt, (unsigned)n_fatt,
                                 usc_base, st);
   if (!rc)
      s->ops->invalidate(s->ctx, (void *)*target, *target_bytes);
   return rc;
}

/* ---- same-boot recovery (25G83) ------------------------------------------------------------------
 *
 * The firmware's handshake as Glass's G15C backend answers it on 26B123 (core/agxw_g15_boot.c and
 * agxw_g15_job.c, MIT), at the 25G83 FirmwareData offsets (agx16.h): at phase 1 the firmware has
 * halted the GPU; the host captures what it needs, clears the unfinished TA's TPC storage and answers
 * 2; the firmware aborts the work in flight and writes 3 with the generation unchanged; the host
 * writes 0. The queues then drain without the aborted work's completion stamps, and the host gives
 * every completion sign the value a finished job leaves and installs the units again. The drain's
 * budgets hold between further halts too (G15C skips them there): the attempt's total is checked
 * before every further answer, and that answer waits at most what is left of it. Built and
 * host-tested; untested on the Air (the first hardware run is session 189). */

static uint64_t o64(struct agx16_session *s, const struct agx16_obj *o, uint64_t off)
{
   s->ops->invalidate(s->ctx, o->cpu + (off & ~63ull), 64);
   return (uint64_t)agx16_get32(o->cpu, off) | (uint64_t)agx16_get32(o->cpu, off + 4) << 32;
}

/* Microseconds since `since`: another CPU's counter may read a little behind, never wrap. */
static uint64_t elapsed_us(struct agx16_session *s, uint64_t since)
{
   const uint64_t t = s->ops->now_us(s->ctx);
   return t > since ? t - since : 0;
}

uint32_t agx16_session_phase(struct agx16_session *s)
{
   const struct agx16_obj *fd = &s->obj[AGX16_FIRMWARE_DATA];
   return fd->cpu ? o32(s, fd, AGX16_FD_PHASE) : 0;
}

/* A recovery that cannot go on: the firmware's state is unknown, as after any loss (the job dropped, ready
 * cleared, S1 published again). */
static int rec_lost(struct agx16_session *s, uint32_t step, const char *why, int code)
{
   s->rec.status = code;
   s->rec.step = step;
   s->rec.failed++;
   s->job.kind = 0;
   return lost(s, why, code);
}

/* The GPU MMU's 8 fault banks, the selector written back after (Glass's capture_gmmu_fault_banks). The bank
 * selected already is read first, before any selector write, and that read is kept as the first fault (G15C's
 * first_fault_status/addr): the scan reads the bank again, and a status that clears on read would leave the second
 * read without the fault. */
static void scan_fault_banks(struct agx16_session *s)
{
   struct agx16_recovery *r = &s->rec;
   r->fault_bank = AGX16_FAULT_NONE;
   r->banks_read = 0;
   r->fault_selector = 0;
   r->first_fault_status = r->first_fault_addr = 0;
   agx16_memset(r->fault_status, 0, sizeof(r->fault_status));
   agx16_memset(r->fault_addr, 0, sizeof(r->fault_addr));
   if (!s->ops->rd64 || !s->ops->wr64 || !s->r.sgx)
      return;
   const uint64_t sel = s->r.sgx + AGX16_SGX_FAULT_BANK, st = s->r.sgx + AGX16_SGX_FAULT_STATUS,
                  ad = s->r.sgx + AGX16_SGX_FAULT_ADDR;
   const uint64_t saved = s->ops->rd64(s->ctx, sel);
   const uint64_t st0 = s->ops->rd64(s->ctx, st);
   const uint64_t ad0 = s->ops->rd64(s->ctx, ad) << 6;
   r->fault_selector = saved;
   /* a fault in the bank selected already is the first one reported */
   if ((st0 & 1) && saved < AGX16_FAULT_BANKS) {
      r->fault_bank = (uint32_t)saved;
      r->first_fault_status = st0;
      r->first_fault_addr = ad0;
   }
   for (uint32_t b = 0; b < AGX16_FAULT_BANKS; b++) {
      s->ops->wr64(s->ctx, sel, b);
      r->fault_status[b] = s->ops->rd64(s->ctx, st);
      r->fault_addr[b] = s->ops->rd64(s->ctx, ad) << 6;
      if (r->fault_bank == AGX16_FAULT_NONE && (r->fault_status[b] & 1)) {
         r->fault_bank = b;
         r->first_fault_status = r->fault_status[b];
         r->first_fault_addr = r->fault_addr[b];
      }
   }
   s->ops->wr64(s->ctx, sel, saved);
   r->banks_read = AGX16_FAULT_BANKS;
}

/* The firmware's snapshot at phase 1: counted, the first entries kept, and the entry whose high word is the job's
 * target stamp found (the one 2026-12-03 entry's high word was its job's target). */
static void read_snapshot(struct agx16_session *s)
{
   struct agx16_recovery *r = &s->rec;
   const struct agx16_obj *fd = &s->obj[AGX16_FIRMWARE_DATA];
   const uint64_t lo = AGX16_FD_SNAPSHOT & ~63ull, end = AGX16_FD_SNAPSHOT + 8ull * AGX16_FD_SNAPSHOT_ENTRIES;
   r->snapshot_count = 0;
   r->snapshot_match = -1;
   agx16_memset(r->snapshot, 0, sizeof(r->snapshot));
   agx16_memset(r->snapshot_index, 0, sizeof(r->snapshot_index));
   if (!fd->cpu || fd->size < end)
      return;
   s->ops->invalidate(s->ctx, fd->cpu + lo, ((end + 63) & ~63ull) - lo);
   for (uint32_t i = 0; i < AGX16_FD_SNAPSHOT_ENTRIES; i++) {
      const uint64_t off = AGX16_FD_SNAPSHOT + 8ull * i;
      const uint32_t w0 = agx16_get32(fd->cpu, off), w1 = agx16_get32(fd->cpu, off + 4);
      if (!w0 && !w1)
         continue;
      if (r->snapshot_count < 4) {
         r->snapshot_index[r->snapshot_count] = i;
         r->snapshot[r->snapshot_count] = (uint64_t)w1 << 32 | w0;
      }
      r->snapshot_count++;
      if (r->snapshot_match < 0 && s->job.kind && w1 == s->job.target)
         r->snapshot_match = (int32_t)i;
   }
}

/* A render whose TA stage has not finished leaves its TPC storage half written; the next render of the pass
 * slot would start from it (Glass's G15C on_phase1, before the answer). */
static void clear_unfinished_tpc(struct agx16_session *s)
{
   struct agx16_recovery *r = &s->rec;
   struct agx16_obj *g = s->g;
   r->ta_unfinished = 0;
   r->tpc_cleared = 0;
   if (s->job.kind != AGX16_JOB_RENDER || !g[G_TA_FW_STAMP].cpu || !g[G_PS_TPC].cpu)
      return;
   if (o32(s, &g[G_TA_FW_STAMP], 0) == s->job.target)
      return;
   r->ta_unfinished = 1;
   const uint64_t span = agx16_span_bytes(s, AGX16_SPAN_TPC); /* the TPC's chunks too (G6) */
   const uint64_t n = s->job.tpc_dirty < span ? s->job.tpc_dirty : span;
   zero_span(s, AGX16_SPAN_TPC, n);
   r->tpc_cleared = (uint32_t)n;
}

/* At most AGX16_RECOVER_RATE answered halts in AGX16_RECOVER_RATE_US: rec_times holds when the last ones were
 * answered, rec_next the oldest once it is full. */
static bool rate_allows(const struct agx16_session *s, uint64_t t)
{
   if (s->rec.handshakes < AGX16_RECOVER_RATE)
      return true;
   const uint64_t oldest = s->rec_times[s->rec_next];
   return t > oldest && t - oldest >= AGX16_RECOVER_RATE_US;
}

/* One handshake, waiting at most limit_us (at most AGX16_RECOVER_PHASE_US) from its start. A limit shorter than
 * AGX16_RECOVER_PHASE_US is what is left of a recovery's budget (a further halt while it drains): running out of it
 * is the attempt's loss (-104), not the handshake's. */
static int handshake(struct agx16_session *s, bool has_inflight, void (*on_phase1)(void *ctx), void *ctx,
                     uint64_t limit_us)
{
   struct agx16_recovery *r = &s->rec;
   const struct agx16_obj *fd = &s->obj[AGX16_FIRMWARE_DATA];
   if (!s->recover || !s->ready || !fd->cpu)
      return rec_lost(s, AGX16_RECOVER_STEP_PRECHECK, "agx16: no recovery without a running session that allows it",
                      -90);
   if (!limit_us || limit_us > AGX16_RECOVER_PHASE_US)
      limit_us = AGX16_RECOVER_PHASE_US;
   const uint64_t start = s->ops->now_us(s->ctx);
   uint64_t answered_at = 0;
   bool answered = false;
   for (uint32_t polls = 0;; polls++) {
      if (agx16_session_service(s)) {
         /* a crash on the mailbox: the service published S1 and cleared ready */
         r->status = -30;
         r->step = AGX16_RECOVER_STEP_HANDSHAKE;
         r->failed++;
         s->job.kind = 0;
         return -30;
      }
      const uint32_t phase = o32(s, fd, AGX16_FD_PHASE);
      if (!polls)
         r->phase_first = phase;
      r->phase_last = phase;
      const uint64_t since = elapsed_us(s, start);
      if (!answered && phase == AGX16_PHASE_HALTED) {
         const uint64_t t = s->ops->now_us(s->ctx);
         if (!rate_allows(s, t))
            return rec_lost(s, AGX16_RECOVER_STEP_RATE, "agx16: more halts than the recovery rate allows", -94);
         r->halt_us = (uint32_t)since;
         r->generation = o64(s, fd, AGX16_FD_GENERATION);
         r->generation_end = 0;
         r->job_kind = s->job.kind;
         r->job_n = s->job.kind ? s->job.n : 0;
         r->job_target = s->job.kind ? s->job.target : 0;
         scan_fault_banks(s);
         read_snapshot(s);
         if (s->recover_snapshot && s->job.kind && r->snapshot_match < 0)
            return rec_lost(s, AGX16_RECOVER_STEP_SNAPSHOT, "agx16: the firmware's snapshot names no job in flight",
                            -106);
         clear_unfinished_tpc(s);
         if (on_phase1)
            on_phase1(ctx);
         w32(s, fd, AGX16_FD_PHASE, AGX16_PHASE_GO);
         s->rec_times[s->rec_next] = t;
         s->rec_next = (s->rec_next + 1) % AGX16_RECOVER_RATE;
         answered = true;
         answered_at = s->ops->now_us(s->ctx);
         say(s, "agx16: firmware halted for recovery (phase 1): answered 2");
         continue;
      }
      if (answered && phase == AGX16_PHASE_ABORTED) {
         r->generation_end = o64(s, fd, AGX16_FD_GENERATION);
         if (r->generation_end != r->generation)
            return rec_lost(s, AGX16_RECOVER_STEP_HANDSHAKE,
                            "agx16: the recovery generation changed between phase 1 and phase 3", -92);
         w32(s, fd, AGX16_FD_PHASE, 0);
         r->ack_us = (uint32_t)elapsed_us(s, answered_at);
         r->handshakes++;
         r->status = 0;
         r->step = AGX16_RECOVER_STEP_OK;
         say(s, "agx16: the firmware aborted the work (phase 3): resumed with 0");
         return 0;
      }
      if ((!answered && phase != 0) || (answered && phase != AGX16_PHASE_GO))
         return rec_lost(s, AGX16_RECOVER_STEP_HANDSHAKE, "agx16: recovery phase out of order", -91);
      /* phase 0 and nothing of the caller's in flight: a trailing report on an idle GPU, nothing to answer */
      if (!answered && !has_inflight && since >= AGX16_RECOVER_PHANTOM_US) {
         r->phantoms++;
         r->status = 0;
         r->step = AGX16_RECOVER_STEP_OK;
         return 1;
      }
      if (since >= limit_us) {
         if (limit_us < AGX16_RECOVER_PHASE_US)
            return rec_lost(s, AGX16_RECOVER_STEP_DRAIN,
                            "agx16: the recovery's budget ran out while it answered a further halt", -104);
         return rec_lost(s, AGX16_RECOVER_STEP_HANDSHAKE,
                         answered ? "agx16: no recovery phase 3 within 1 s of the answer"
                                  : "agx16: no recovery phase 1 within 1 s",
                         -93);
      }
      s->ops->udelay(s->ctx, 100);
   }
}

int agx16_session_recover_handshake(struct agx16_session *s, bool has_inflight, void (*on_phase1)(void *ctx),
                                    void *ctx)
{
   return handshake(s, has_inflight, on_phase1, ctx, AGX16_RECOVER_PHASE_US);
}

int agx16_session_recover_handshake_within(struct agx16_session *s, bool has_inflight, void (*on_phase1)(void *ctx),
                                           void *ctx, uint32_t limit_us)
{
   return handshake(s, has_inflight, on_phase1, ctx, limit_us);
}

int agx16_session_recover_quiet(struct agx16_session *s)
{
   struct agx16_obj *g = s->g;
   static const int chans[3] = {AGX16_CH_TA, AGX16_CH_FS, AGX16_CH_COMPUTE};
   static const int qstate[3] = {G_TA_QSTATE, G_FS_QSTATE, G_C_QSTATE};
   bool consumed = true, stamped = true;
   for (int i = 0; i < 3; i++) {
      const int ch = chans[i];
      if (s->chan_state[ch].cpu) {
         if (o32(s, &s->chan_state[ch], AGX16_STATE_READ) != s->producer[ch])
            consumed = false;
         else if (o32(s, &s->chan_state[ch], AGX16_STATE_COMPLETION) != s->producer[ch])
            stamped = false;
      }
      if (g[qstate[i]].cpu &&
          o32(s, &g[qstate[i]], AGX16_QSTATE_READ) != o32(s, &g[qstate[i]], AGX16_QSTATE_WRITE))
         consumed = false;
   }
   const uint32_t cn = s->job.kind == AGX16_JOB_COMPUTE ? s->job.n : s->c_jobs;
   const uint32_t rn = s->job.kind == AGX16_JOB_RENDER ? s->job.n : s->r_draws;
   if (cn && g[G_C_FW_STAMP].cpu && o32(s, &g[G_C_FW_STAMP], 0) != agx16_stamp(cn) &&
       o32(s, &g[G_C_USER_STAMP], 0) != agx16_stamp(cn))
      stamped = false;
   if (rn && g[G_TA_FW_STAMP].cpu &&
       ((o32(s, &g[G_TA_FW_STAMP], 0) != agx16_stamp(rn) && o32(s, &g[G_TA_USER_STAMP], 0) != agx16_stamp(rn)) ||
        (o32(s, &g[G_FS_FW_STAMP], 0) != agx16_stamp(rn) && o32(s, &g[G_FS_USER_STAMP], 0) != agx16_stamp(rn))))
      stamped = false;
   return !consumed ? 0 : stamped ? 2 : 1;
}

/* Zeroed and written back, as prepare left it for a first job. */
static void scrub(struct agx16_session *s, int i)
{
   struct agx16_obj *o = &s->g[i];
   if (!o->cpu || !o->size)
      return;
   agx16_memset(o->cpu, 0, o->size);
   s->ops->clean(s->ctx, o->cpu, o->size);
}

void agx16_session_recover_resync(struct agx16_session *s)
{
   struct agx16_obj *g = s->g;
   struct agx16_recovery *r = &s->rec;
   static const int chans[3] = {AGX16_CH_TA, AGX16_CH_FS, AGX16_CH_COMPUTE};
   static const int lists[3] = {G_TA_JOB_LIST, G_FS_JOB_LIST, G_C_JOB_LIST};
   /* the job in flight ends here and keeps its ordinal: the next job takes the next one and the next stamp, so
    * the stamps given below can never pass for its retirement */
   if (s->job.kind == AGX16_JOB_COMPUTE) {
      s->c_jobs = s->job.n;
   } else if (s->job.kind == AGX16_JOB_RENDER) {
      s->r_draws = s->job.n;
      s->r_submitted = s->job.submitted;
   }
   s->job.kind = 0;
   /* what the drain left, for the record */
   for (int i = 0; i < 3; i++) {
      const struct agx16_obj *st = &s->chan_state[chans[i]];
      r->completion_lag[i] = st->cpu ? (s->producer[chans[i]] + AGX16_RING_SLOTS -
                                        o32(s, st, AGX16_STATE_COMPLETION) % AGX16_RING_SLOTS) % AGX16_RING_SLOTS
                                     : 0;
      r->job_list[i][0] = g[lists[i]].cpu ? o64(s, &g[lists[i]], 0) : 0;
      r->job_list[i][1] = g[lists[i]].cpu ? o64(s, &g[lists[i]], 8) : 0;
   }
   /* every completion sign the aborted work never wrote gets the value a finished job leaves (Glass's G15C
    * resync: service and firmware stamps at their targets); a channel the firmware consumed but whose completion
    * stayed behind is caught up */
   if (s->c_jobs && g[G_C_USER_STAMP].cpu) {
      w32(s, &g[G_C_USER_STAMP], 0, agx16_stamp(s->c_jobs));
      w32(s, &g[G_C_FW_STAMP], 0, agx16_stamp(s->c_jobs));
   }
   if (s->r_draws && g[G_TA_USER_STAMP].cpu) {
      static const int stamps[4] = {G_TA_USER_STAMP, G_TA_FW_STAMP, G_FS_USER_STAMP, G_FS_FW_STAMP};
      for (int i = 0; i < 4; i++)
         w32(s, &g[stamps[i]], 0, agx16_stamp(s->r_draws));
   }
   for (int i = 0; i < 3; i++) {
      const struct agx16_obj *st = &s->chan_state[chans[i]];
      if (st->cpu && r->completion_lag[i] && o32(s, st, AGX16_STATE_READ) == s->producer[chans[i]])
         w32(s, st, AGX16_STATE_COMPLETION, s->producer[chans[i]]);
   }
   /* the compute unit and pass slot 0 as a first job finds them (Glass's G15C unit scrub); the TPC, tilemap and
    * heap whole, so nothing of the aborted pass is left to reuse */
   static const int units[] = {G_CU_ITS, G_CU_AUX, G_CU_CONTEXT_STORE, G_CU_PREEMPT, G_RU_AUX, G_PB_NC,
                               G_PS_AUX, G_PS_PRE0, G_PS_PRE1, G_PS_PRE2, G_PS_TPC, G_PS_TILEMAP, G_PS_HEAP,
                               G_PS_SCENE_USER, G_PS_SCENE_LIST, G_PS_FS_SCRATCH, G_PS_TA_SCRATCH, G_PS_SCENE,
                               G_PS_ITS, G_PS_UTS};
   for (unsigned i = 0; i < sizeof(units) / sizeof(units[0]); i++)
      scrub(s, units[i]);
   for (unsigned sp = AGX16_SPAN_TPC; sp <= AGX16_SPAN_TILEMAP; sp++) /* and their chunks (G6) */
      zero_span(s, sp, agx16_span_bytes(s, sp));
   s->r_tilemap_dirty = 0;
   s->r_heap_dirty = 0;
   /* the next compute and render install their units again; a new binding epoch (Glass's G15C bump) */
   s->c_fresh = s->c_jobs != 0;
   s->r_fresh = s->render && s->r_posts != 0;
   const uint8_t b = (uint8_t)((s->binding_generation ? s->binding_generation : 1u) + 1u);
   s->binding_generation = b ? b : 1u;
   r->recovered++;
}

int agx16_session_recover(struct agx16_session *s)
{
   struct agx16_recovery *r = &s->rec;
   const uint64_t start = s->ops->now_us(s->ctx);
   r->attempts++;
   r->further_halts = 0;
   r->drain_us = r->total_us = 0;
   int rc = agx16_session_recover_handshake(s, s->job.kind != 0, 0, 0);
   if (rc) {
      r->total_us = (uint32_t)elapsed_us(s, start);
      return rc < 0 ? rc : 0; /* 1: no halt to answer */
   }
   const uint64_t drain = s->ops->now_us(s->ctx);
   uint64_t window = drain, idle_since = 0;
   bool idle = false;
   for (;;) {
      if (agx16_session_service(s)) {
         r->status = -30;
         r->step = AGX16_RECOVER_STEP_DRAIN;
         r->failed++;
         s->job.kind = 0;
         return -30;
      }
      /* a halt first: the firmware aborts one piece of work per halt, and what is left may halt again
       * (drained queues with the firmware halted again are not drained) */
      const bool halted = agx16_session_phase(s) == AGX16_PHASE_HALTED;
      if (!halted) {
         const int q = agx16_session_recover_quiet(s);
         if (q == 2)
            break;
         if (q == 1) {
            /* consumed and idle: the aborted work's stamps never come; settled once it holds */
            if (!idle) {
               idle = true;
               idle_since = s->ops->now_us(s->ctx);
            } else if (elapsed_us(s, idle_since) >= AGX16_RECOVER_IDLE_US) {
               break;
            }
         } else {
            idle = false;
         }
      }
      /* the budgets, before a further answer too: however often the firmware halts again, the attempt ends within
       * AGX16_RECOVER_TOTAL_US of its start and each drain within AGX16_RECOVER_WINDOW_US of its handshake */
      const uint64_t spent = elapsed_us(s, start);
      if (spent >= AGX16_RECOVER_TOTAL_US || elapsed_us(s, window) >= AGX16_RECOVER_WINDOW_US)
         return rec_lost(s, AGX16_RECOVER_STEP_DRAIN, "agx16: the queues did not drain after the recovery", -104);
      if (halted) {
         if (r->further_halts >= AGX16_RECOVER_MAX_HALTS)
            return rec_lost(s, AGX16_RECOVER_STEP_HALTS, "agx16: too many halts while the queues drained", -105);
         r->further_halts++;
         /* its answer waits at most what is left of the attempt's budget */
         if ((rc = handshake(s, true, 0, 0, AGX16_RECOVER_TOTAL_US - spent)) < 0)
            return rc;
         window = s->ops->now_us(s->ctx);
         idle = false;
         continue;
      }
      s->ops->udelay(s->ctx, 100);
   }
   r->drain_us = (uint32_t)elapsed_us(s, drain);
   agx16_session_recover_resync(s);
   r->total_us = (uint32_t)elapsed_us(s, start);
   r->status = 0;
   r->step = AGX16_RECOVER_STEP_OK;
   say(s, "agx16: recovered in place: the job in flight ended, the next one runs");
   return 0;
}
