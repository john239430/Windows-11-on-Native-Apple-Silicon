/* SPDX-License-Identifier: MIT
 *
 * G16 25G83 InitData: object inventory, T8132 register map, DVFS rows, host-window layout and the
 * byte encoder. Port of aurora-silicon/linux g16/fw/initdata.rs encode_for(V25G83),
 * g16/initdata.rs build() and g16/board/data.rs (GPL-2.0-only OR MIT, used under MIT), matching
 * tools/g16_initdata.py byte for byte except for the three firmware progress watchdogs in globals_fixed
 * (agx16/tests/compare.py lists that departure).
 */
#include "agx16.h"

const uint32_t agx16_object_size[AGX16_OBJECT_COUNT] = {
   0xc8, 0x4000, 0x4b8, 0xe48, 0x20, 0xeaf0, 0x670, 0x4000, 0x2658, 0x6578, 0x88, 0xc18, 0x1248,
   0xe10, 0x60, 0x1b0, 0x28800, 0x79800, 0x4000, 0x30, 0x4000, 0x30, 0x9000, 0x30, 0x4800, 0x4,
   0x30, 0x4800, 0x4000, 0x4000, 0x4000,
};

const char *const agx16_object_name[AGX16_OBJECT_COUNT] = {
   "root", "brn", "runtime", "globals", "control", "firmware_data", "power", "dynamic", "main",
   "power_performance", "timer", "activity_tiler", "activity_fragment", "activity_compute",
   "activity_recovery", "log_state", "log_entries", "log_data", "fwctl", "devctrl_state",
   "devctrl_ring", "ktrace_state", "ktrace_data", "statistics_state", "statistics_data",
   "temperature", "event_state", "event_data", "retention", "uma", "parameter",
};

#define L(slot, p, len, req, t, m, a) [slot] = {.pa = (p), .length = (len), .requested = (req), .tag = (t), .mode = (m), .attrs = (a)}
const struct agx16_loader agx16_loaders[AGX16_LOADER_COUNT] = {
   L(0, 0x381014000ull, 0x4000, 0x4000, 0, 2, AGX16_MMIO_RW),
   L(3, 0x2201c4000ull, 0x30000, 0x18000, 0, 2, AGX16_MMIO_RW), /* MCC, two banks */
   L(9, 0x3803d0000ull, 0x1000, 0x1000, 0, 2, AGX16_MMIO_RW),
   L(10, 0x3803c0000ull, 0x2000, 0x2000, 0, 0, AGX16_MMIO_RO),
   L(12, 0x50165c000ull, 0x4000, 0x4000, 0, 2, AGX16_MMIO_RW),
   L(14, 0x380280000ull, 0x8000, 0x8000, 0, 0, AGX16_MMIO_RO),
   L(15, 0x38c840000ull, 0x24000, 0x24000, 0, 0, AGX16_MMIO_RO),
   L(17, 0x300000000ull, 0x20000, 0x20000, 0, 2, AGX16_MMIO_RW),
   L(22, 0x301000000ull, 0x8000, 0x8000, 0, 2, AGX16_MMIO_RW),
   L(26, 0x300d04000ull, 0x8000, 0x8000, 0xd04000, 2, AGX16_MMIO_RW),
   L(27, 0x300d0d000ull, 0x1000, 0x1000, 0xd0d000, 2, AGX16_MMIO_RW),
   L(28, 0x300d58000ull, 0x8000, 0x8000, 0xd58000, 2, AGX16_MMIO_RW),
   L(29, 0x300d10000ull, 0x4000, 0x4000, 0xd10000, 2, AGX16_MMIO_RW),
   L(31, 0x300d40000ull, 0x4000, 0x4000, 0xd40000, 2, AGX16_MMIO_RW),
   L(32, 0x300d60000ull, 0x8000, 0x8000, 0xd60000, 2, AGX16_MMIO_RW),
   L(36, 0x300e00000ull, 0x4000, 0x4000, 0xe00000, 0, AGX16_MMIO_PROTECTED),
   L(39, 0x300e08000ull, 0x8000, 0x8000, 0, 2, AGX16_MMIO_RW),
   L(40, 0x300e1c000ull, 0x4000, 0x4000, 0xe1c000, 2, AGX16_MMIO_RW),
   L(41, 0x300e1f800ull, 0x4000, 0x4000, 0, 2, AGX16_MMIO_RW),
};
#undef L

#define PAGE AGX16_PAGE
#define ROUND_PAGE(x) (((x) + PAGE - 1) & ~(PAGE - 1))

/* 0x998, 0x99c and 0x9a0 are the firmware's progress-check intervals (ms) for 3D (DM1), TA (DM0) and compute; it
 * kills a pass that makes no progress for two of them. aurora (and tools/g16_initdata.py) use 40/10/250, which kill
 * passes after 80/20/500 ms; Glass #168 (5982de2d) measured real 3D passes of 81-87 ms and TA passes of 22 ms and
 * raised G16G to 1500/1000/1500 at 26B123's 0x99c/0x9a0/0x9a4, which are 0x998/0x99c/0x9a0 on 25G83. 0x9c8/0x9cc
 * stay aurora's 750/800. agx16_session_poll's host timeout (AGX16_JOB_TIMEOUT_US, 5 s) outlasts the 3 s kill. */
static const struct {
   uint32_t at, value;
} globals_fixed[] = {
   {0x78, 1}, {AGX16_GLOBALS_SOFT_FAULTS, AGX16_SOFT_FAULTS_ON}, {0x24, 3000}, {0x998, 1500}, {0x99c, 1000},
   {0x9a0, 1500}, {0x9b8, 2}, {0x9bc, 40}, {0x9c0, 5}, {0x9c8, 750}, {0x9cc, 800},
};
static const uint32_t pstate_selectors[] = {AGX16_GLOBALS_PSTATE0, AGX16_GLOBALS_PSTATE1, AGX16_GLOBALS_PSTATE2};
static const uint32_t power_fixed_u32[] = {4, 8, 0x10, 0x14, 0x2c, 0x30};
static const uint32_t power_ceiling_u32[] = {
   0x9f0, 0x9f4, 0xa38, 0xaa8, 0xaac, 0xaf0, 0xb78, 0xb7c, 0xb80, 0xbc0, 0x22b0, 0x22b4, 0x22f8,
   0x2210, 0x2870, 0x2a3c, 0x2b84, 0x2b88, 0x2b8c, 0x2bcc, 0x2c40, 0x2c44, 0x2c88, 0x279e,
};

bool agx16_perf_valid(const struct agx16_perf *p)
{
   if (p->count < 2 || p->count > AGX16_PERF_MAX)
      return false;
   for (uint32_t i = 0; i < p->count; i++) {
      uint32_t f = p->frequency[i], a = p->auxiliary[i], v = p->voltage[i], s = p->sram[i];
      if (f > 3000 || a > f || (i == 0) != (f == 0) || (i == 0) != (a == 0))
         return false;
      if (v < 100 || v > 1100 || s < 100 || s > 1100 || s < v)
         return false;
      if (i && (f <= p->frequency[i - 1] || a <= p->auxiliary[i - 1] || v < p->voltage[i - 1] ||
                s < p->sram[i - 1]))
         return false;
   }
   return true;
}

int agx16_perf_from_states(const uint32_t core_mhz[16], const uint32_t core_mv[16],
                           const uint32_t sram_mhz[16], const uint32_t sram_mv[16],
                           struct agx16_perf *out)
{
   /* aurora board/data.rs "10-row" (J713/J715): four low states, six equal-voltage pairs. */
   static const uint8_t rows_main[10] = {0, 1, 2, 3, 5, 7, 9, 11, 13, 15};
   static const uint8_t rows_aux[10] = {0, 1, 2, 3, 4, 6, 8, 10, 12, 14};
   struct agx16_perf p;
   agx16_memset(&p, 0, sizeof(p));
   p.count = 10;
   for (int i = 0; i < 10; i++) {
      int m = rows_main[i], x = rows_aux[i];
      if (core_mhz[m] != sram_mhz[m] || core_mhz[x] != sram_mhz[x] || core_mv[m] != core_mv[x] ||
          sram_mv[m] != sram_mv[x])
         return -1;
      p.frequency[i] = core_mhz[m];
      p.auxiliary[i] = core_mhz[x];
      p.voltage[i] = core_mv[m];
      p.sram[i] = sram_mv[m];
   }
   if (!agx16_perf_valid(&p))
      return -2;
   *out = p;
   return 0;
}

uint64_t agx16_object_pte(enum agx16_object id)
{
   switch (id) {
   case AGX16_UMA:
   case AGX16_PARAMETER:
      return AGX16_PTE_SHARED;
   case AGX16_RUNTIME:
   case AGX16_MAIN:
   case AGX16_ACTIVITY_TILER:
   case AGX16_ACTIVITY_FRAGMENT:
   case AGX16_ACTIVITY_COMPUTE:
      return AGX16_PTE_FW_CACHED;
   default:
      return AGX16_PTE_FW;
   }
}

uint64_t agx16_layout_alloc(struct agx16_layout *l, uint64_t size)
{
   uint64_t va = l->fw_next;
   l->fw_next += ROUND_PAGE(size) + PAGE;
   return va;
}

void agx16_layout_build(struct agx16_layout *l)
{
   agx16_memset(l, 0, sizeof(*l));
   l->fw_next = AGX16_HOST_START;
   for (int i = 0; i < AGX16_OBJECT_COUNT; i++) {
      l->object[i].bytes = ROUND_PAGE(agx16_object_size[i]);
      l->object[i].va = agx16_layout_alloc(l, agx16_object_size[i]);
      l->object[i].pte = agx16_object_pte((enum agx16_object)i);
      l->object[i].lower = i == AGX16_UMA         ? AGX16_BOOTSTRAP_START
                           : i == AGX16_PARAMETER ? AGX16_BOOTSTRAP_START + 0x8000
                                                  : 0;
   }
   for (int c = 0; c < AGX16_CHANNELS; c++) {
      l->channel[c].state_bytes = ROUND_PAGE(AGX16_STATE_SIZE);
      l->channel[c].state_va = agx16_layout_alloc(l, AGX16_STATE_SIZE);
      l->channel[c].ring_bytes = ROUND_PAGE(AGX16_CHANNEL_RING_SIZE);
      l->channel[c].ring_va = agx16_layout_alloc(l, AGX16_CHANNEL_RING_SIZE);
   }
   for (int s = 0; s < AGX16_LOADER_COUNT; s++) {
      const struct agx16_loader *e = &agx16_loaders[s];
      if (!e->length)
         continue;
      uint64_t offset = e->pa & (PAGE - 1);
      uint64_t at = l->fw_next;
      l->fw_next += ROUND_PAGE(offset + e->length) + PAGE;
      l->loader_va[s] = at + offset;
      int banks = e->length > e->requested ? 2 : 1;
      for (int b = 0; b < banks; b++) {
         struct agx16_mmio_span *m = &l->mmio[l->mmio_count++];
         m->va = at + (uint64_t)b * e->requested;
         m->pa = (e->pa & AGX16_PA_MASK) + (uint64_t)b * 0x2000000;
         m->size = ROUND_PAGE(offset + e->requested);
         m->pte = e->attrs;
         m->scratch = 0;
      }
   }
   l->scratch_va = l->fw_next;
   l->fw_next += AGX16_SCRATCH_SIZE + PAGE;
   struct agx16_mmio_span *m = &l->mmio[l->mmio_count++];
   m->va = l->scratch_va;
   m->pa = 0;
   m->size = AGX16_SCRATCH_SIZE;
   m->pte = AGX16_PTE_FW;
   m->scratch = 1;
}

static bool object_va_ok(uint64_t va, uint64_t size)
{
   return va >= AGX16_HOST_START && va < AGX16_HOST_END && !(va & 7) && size &&
          size <= AGX16_HOST_END - va;
}

static int encode_tx(uint8_t *out, size_t at, uint64_t state, uint64_t ring, bool control)
{
   uint64_t nbytes = control ? 0x4000 : 0x1800;
   if (!object_va_ok(state, 0x30) || !object_va_ok(ring, nbytes) ||
       (state < ring + nbytes && ring < state + 0x30))
      return -1;
   agx16_put64(out, at, state);
   agx16_put64(out, at + 8, state + AGX16_STATE_COMPLETION);
   agx16_put64(out, at + 0x10, state + AGX16_STATE_WRITE);
   agx16_put64(out, at + 0x18, ring);
   return 0;
}

static int loader_encode(const struct agx16_loader *e, uint64_t va, uint8_t *out)
{
   agx16_memset(out, 0, AGX16_LOADER_STRIDE);
   if (!e->length)
      return va ? -1 : 0;
   uint64_t offset = e->pa & (PAGE - 1);
   uint64_t span = ROUND_PAGE(offset + e->length);
   if (va < AGX16_HOST_START || va >= AGX16_HOST_END || (va & (PAGE - 1)) != offset ||
       span > AGX16_HOST_END - (va - offset))
      return -1;
   agx16_put64(out, 0, e->pa);
   agx16_put64(out, 8, va);
   agx16_put32(out, 0x10, e->length);
   agx16_put32(out, 0x14, e->requested);
   agx16_put64(out, 0x18, e->tag);
   agx16_put64(out, 0x20, e->mode);
   return 0;
}

int agx16_initdata_encode(uint8_t *const o[AGX16_OBJECT_COUNT], const struct agx16_initdata_input *in)
{
   const struct agx16_perf *perf = &in->perf;
   if (!agx16_perf_valid(perf) || !in->power_sample_clks || !object_va_ok(in->scratch, 0x8000))
      return -1;
   const uint32_t ceiling = perf->count - 1;
   const uint64_t *va = in->va;
   for (int i = 0; i < AGX16_OBJECT_COUNT; i++) {
      if (!object_va_ok(va[i], agx16_object_size[i]))
         return -2;
      for (int j = 0; j < i; j++)
         if (va[i] < va[j] + agx16_object_size[j] && va[j] < va[i] + agx16_object_size[i])
            return -3;
   }
   for (int i = 0; i < AGX16_OBJECT_COUNT; i++)
      agx16_memset(o[i], 0, agx16_object_size[i]);

   uint8_t *r = o[AGX16_ROOT];
   agx16_put64(r, 0, AGX16_VERSION_25G83);
   static const struct { uint32_t at; int id; } root_ptrs[] = {
      {0x08, AGX16_BRN}, {0x18, AGX16_RUNTIME}, {0x20, AGX16_GLOBALS}, {0xa8, AGX16_CONTROL},
      {0xb0, AGX16_FIRMWARE_DATA}, {0xb8, AGX16_POWER}, {0xc0, AGX16_DYNAMIC},
   };
   for (size_t k = 0; k < sizeof(root_ptrs) / sizeof(root_ptrs[0]); k++)
      agx16_put64(r, root_ptrs[k].at, va[root_ptrs[k].id]);
   agx16_put64(r, 0x28, 1ull << 32);
   agx16_put32(r, 0x30, 0x030e4000);
   static const struct { uint8_t shift; uint16_t count; } levels[3] = {{36, 64}, {25, 2048}, {14, 2048}};
   for (int n = 0; n < 3; n++) {
      size_t at = 0x34 + n * 0x20;
      uint8_t hdr[8] = {8, 14, 14, levels[n].shift, (uint8_t)levels[n].count,
                        (uint8_t)(levels[n].count >> 8), 0, 0x40};
      agx16_memcpy(r + at, hdr, 8);
      agx16_put64(r, at + 8, 1);
      agx16_put64(r, at + 0x10, AGX16_PA_MASK);
      agx16_put64(r, at + 0x18, (uint64_t)(levels[n].count - 1) << levels[n].shift);
   }

   uint8_t *rt = o[AGX16_RUNTIME];
   static const struct { uint32_t at; int id; } runtime_ptrs[] = {
      {0x000, AGX16_MAIN}, {0x010, AGX16_TIMER}, {0x1c0, AGX16_EVENT_STATE},
      {0x1c8, AGX16_EVENT_DATA}, {0x1d0, AGX16_LOG_STATE}, {0x1d8, AGX16_LOG_ENTRIES},
      {0x1e0, AGX16_KTRACE_STATE}, {0x1e8, AGX16_KTRACE_DATA}, {0x1f0, AGX16_STATISTICS_STATE},
      {0x1f8, AGX16_STATISTICS_DATA}, {0x200, AGX16_LOG_DATA}, {0x254, AGX16_ACTIVITY_TILER},
      {0x25c, AGX16_ACTIVITY_FRAGMENT}, {0x264, AGX16_ACTIVITY_COMPUTE},
      {0x26c, AGX16_ACTIVITY_RECOVERY}, {0x2d8, AGX16_PARAMETER}, {0x2e8, AGX16_UMA},
      {0x469, AGX16_POWER_PERFORMANCE},
   };
   for (size_t k = 0; k < sizeof(runtime_ptrs) / sizeof(runtime_ptrs[0]); k++)
      agx16_put64(rt, runtime_ptrs[k].at, va[runtime_ptrs[k].id]);
   agx16_put64(rt, 0x18, in->scratch);
   agx16_put64(rt, 0x2d0, AGX16_BOOTSTRAP_START + 0x8000);
   agx16_put64(rt, 0x2e0, AGX16_BOOTSTRAP_START);
   agx16_put32(rt, 0x250, 1);
   agx16_put32(rt, 0x2f8, 4);
   for (int n = 0; n < AGX16_CHANNELS; n++)
      if (encode_tx(rt, 0x20 + n * 0x20, in->channel_state[n], in->channel_ring[n], false))
         return -4;
   if (encode_tx(rt, 0x1a0, va[AGX16_DEVCTRL_STATE], va[AGX16_DEVCTRL_RING], true))
      return -4;

   uint8_t *fd = o[AGX16_FIRMWARE_DATA];
   agx16_put64(fd, AGX16_FD_FWCTL, va[AGX16_FWCTL]);
   agx16_put64(fd, AGX16_FD_FWCTL + 8, va[AGX16_FWCTL] + 0x40);
   agx16_put32(fd, AGX16_FD_SCHEDULER, 1);
   agx16_put32(o[AGX16_CONTROL], 0, in->ktrace_mask);
   agx16_put32(o[AGX16_ACTIVITY_FRAGMENT], 0xc18, 0xffffffff);
   agx16_put32(o[AGX16_ACTIVITY_FRAGMENT], 0xc30, 0xffffffff);

   uint8_t *g = o[AGX16_GLOBALS];
   for (size_t k = 0; k < sizeof(globals_fixed) / sizeof(globals_fixed[0]); k++)
      agx16_put32(g, globals_fixed[k].at, globals_fixed[k].value);
   for (size_t k = 0; k < 3; k++)
      agx16_put32(g, pstate_selectors[k], 100 * ceiling);

   uint8_t *m = o[AGX16_MAIN];
   agx16_put64(m, 0x28, AGX16_HOST_END);
   agx16_put64(m, 0xe88, va[AGX16_RETENTION]);
   static const struct { uint32_t at, value; } main_fixed[] = {
      {0xea0, 1}, {0xee0, 1}, {0xeb8, 1}, {0xed0, 24000}, {0xed4, 1}, {0xed8, 8},
      {0xfc0, 0 /* count */}, {0x259c, 1}, {0x2544, 4}, {0x2548, 6}, {0x254c, 3}, {0x2550, 7},
      {0x2554, 7}, {0x2568, 8}, {0x2570, 1},
   };
   for (size_t k = 0; k < sizeof(main_fixed) / sizeof(main_fixed[0]); k++)
      agx16_put32(m, main_fixed[k].at, main_fixed[k].at == 0xfc0 ? perf->count : main_fixed[k].value);
   agx16_put32(m, 0xea4, in->progress_recovery);
   agx16_put64(m, 0xf24, 0x0000000607002004ull);
   agx16_put32(m, 0xfc4, ceiling);
   for (uint32_t i = 0; i <= ceiling; i++) {
      agx16_put32(m, 0xfc8 + i * 4, perf->frequency[i]);
      agx16_put32(m, 0x1808 + i * 4, perf->auxiliary[i]);
      for (uint32_t core = 0; core < 16; core++) {
         agx16_put32(m, 0x1008 + (i * 16 + core) * 4, perf->voltage[i]);
         agx16_put32(m, 0x1408 + (i * 16 + core) * 4, perf->sram[i]);
      }
   }
   for (int s = 0; s < AGX16_LOADER_COUNT; s++)
      if (loader_encode(&agx16_loaders[s], in->loader_va[s], m + 0x640 + s * AGX16_LOADER_STRIDE))
         return -5;

   uint8_t *pp = o[AGX16_POWER_PERFORMANCE];
   agx16_put64(pp, 0x3b50, va[AGX16_TEMPERATURE]);
   const uint32_t fixed_values[6] = {in->power_sample_clks, in->power_sample_clks, 4, 0x3f800000,
                                     ceiling, ceiling};
   for (int k = 0; k < 6; k++)
      agx16_put32(pp, power_fixed_u32[k], fixed_values[k]);
   for (size_t k = 0; k < sizeof(power_ceiling_u32) / sizeof(power_ceiling_u32[0]); k++)
      agx16_put32(pp, power_ceiling_u32[k], 100 * ceiling);

   /* build(): start at S1; the tables carry the top row, the published selectors do not. */
   for (size_t k = 0; k < 3; k++)
      agx16_put32(g, pstate_selectors[k], 100 * AGX16_PSTATE_BOOT);
   return 0;
}

void agx16_loader_bytes(const uint8_t *main, uint8_t out[AGX16_LOADER_RECORDS * AGX16_LOADER_STRIDE])
{
   agx16_memcpy(out, main + 0x640, AGX16_LOADER_RECORDS * AGX16_LOADER_STRIDE);
}

void agx16_devctl_record(uint8_t out[AGX16_DEVCTL_RECORD], uint32_t opcode, uint32_t arg0)
{
   agx16_memset(out, 0, AGX16_DEVCTL_RECORD);
   agx16_put32(out, 0, opcode);
   agx16_put32(out, 4, arg0);
}
