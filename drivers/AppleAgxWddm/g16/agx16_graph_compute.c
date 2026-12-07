/* SPDX-License-Identifier: MIT
 *
 * G16 25G83 queue graph records and base-unit compute work. Port of aurora-silicon/linux
 * g16/fw/graph.rs, fw/work.rs (barrier), fw/channels.rs (SubmitRecord), fw/buffer.rs
 * (compute_uma_manager_image), slots.rs (init_uma_pool) and encode/compute.rs
 * (encode_compute_rt with ComputeRt::DISABLED, V25G83 layout); GPL-2.0-only OR MIT, used under
 * MIT. Matches tools/g16_graph.py and tools/g16_compute.py byte for byte.
 */
#include "agx16.h"

/* ---- queue graph ---------------------------------------------------------------------- */

void agx16_queue_image(uint8_t q[0xb4], uint64_t state, uint64_t ring, uint64_t job_list,
                       uint64_t qinfo, uint64_t sched_ctx)
{
   agx16_memset(q, 0, 0xb4);
   agx16_put64(q, 0, state);
   agx16_put64(q, 8, ring);
   agx16_put64(q, 0x10, job_list);
   agx16_put64(q, 0x18, qinfo + AGX16_QINFO_HEADER);
   agx16_put64(q, 0x38, 0xffff000000000000ull);
   agx16_put64(q, 0xa4, sched_ctx);
   agx16_put32(q, 0x2c, 0xffffffff);
   agx16_put32(q, 0x30, 2);
   agx16_put32(q, 0x34, 2);
   agx16_put32(q, 0x48, 2);
   agx16_put32(q, 0x4c, 0xffffffff);
}

void agx16_context_image(uint8_t s[AGX16_SCHED_CTX_SIZE])
{
   agx16_memset(s, 0, AGX16_SCHED_CTX_SIZE);
   s[0] = s[1] = 0xff;
   s[5] = 1;
   s[0x26] = 2;
   s[0x33] = 0xff;
}

void agx16_notifier_image(uint8_t n[AGX16_NOTIFIER_SIZE], uint64_t threshold, uint32_t context)
{
   agx16_memset(n, 0, AGX16_NOTIFIER_SIZE);
   agx16_put64(n, 0, threshold);
   agx16_put32(n, 0x10, 0x50);
   agx16_put32(n, 0x24, context);
   agx16_memset(n + 0xa8, 0xff, 8);
   agx16_put32(n, 0x114, 1);
}

void agx16_registration_barrier(uint8_t b[AGX16_BARRIER_SIZE], uint64_t zero_va)
{
   agx16_memset(b, 0, AGX16_BARRIER_SIZE);
   agx16_put32(b, 0, 4);
   agx16_put64(b, 4, zero_va);
   agx16_put64(b, 0xc, zero_va);
   agx16_put32(b, 0x20, 0x80);
}

void agx16_submit_record(uint8_t r[AGX16_CHANNEL_RECORD], uint64_t stamp, uint64_t qinfo,
                         uint32_t kind, uint16_t head, uint8_t event, uint8_t new_queue)
{
   agx16_put64(r, 0, stamp);
   agx16_put64(r, 8, qinfo);
   agx16_put32(r, 0x10, kind);
   agx16_put16(r, 0x14, head);
   r[0x16] = event;
   r[0x17] = new_queue;
}

/* ---- compute ---------------------------------------------------------------------------- */

#define REGS 0x20
#define SEQ_EMBEDDED 0x900
#define TS_START 0x1bc
#define TS_END 0x20c
#define FINALIZE 0x258
#define END 0x2d4
#define DESCRIPTOR 0xe00
#define NOTIFIER 0xc00
#define START_SCS 0x40
#define GENERATION 0x88b
#define COMPLETION 0x88c
#define AUXILIARY 0x89c
#define TARGET 0x8ac
#define PREEMPT_TAIL 0x1480ull
#define REG_HAL200_USC_BASE 0x10071
#define STAGE_CTRL_DEFAULT 0x1cull
#define COMPUTE_UMA_PTC (0x20ull | (0x40ull << 16) | (0x132ull << 32))
#define DEFAULT_DUPM_CONTROL (1ull | (2ull << 32))
#define POOL_ROW 0x200000ull
#define ROW_WORDS(seeds) ((uint32_t)(((uint64_t)(seeds) * 0x1000 / POOL_ROW) * 8))

static const uint32_t sel[24] = {
   0x1a510, 0x1a420, 0x1a4d0, 0x1a4d8, 0x1a4e0, 0x1a4e8, 0x1a440, 0x1a458, 0x101d9, 0x1a089,
   0x1a091, 0x1a059, 0x1a061, 0x1a0b9, 0x1a0c1, 0x101d1, 0xd479, 0x1a0e9, 0x107a1, 0xa599, 0xd411,
   0x1a540, 0x14a9, 0xa351,
};
static const uint64_t context_store_offsets[4] = {0, 0xf400, 0x1e800, 0x1f000};

void agx16_unit_gva(uint32_t k, struct agx16_unit_gva *out)
{
   uint64_t b = 0x7001000000ull + (uint64_t)k * 0x04000000ull;
   out->pool = b;
   out->state = b + 0x2000000;
   out->list = b + 0x2020000;
   out->preempt = b + 0x2030000;
   out->aux = b + 0x2040000;
   out->context = b + 0x2080000;
}

void agx16_uma_manager_image(uint8_t m[AGX16_UMA_DESCRIPTOR_SIZE], uint64_t work_fw, uint32_t slot,
                             uint64_t state_gpu, uint64_t list_gpu, uint64_t counter_fw)
{
   agx16_render_uma_manager_image(m, work_fw, slot, state_gpu, list_gpu, counter_fw);
   agx16_put32(m, 0x5c, 1); /* compute exclusion */
}

/* aurora fw/buffer.rs uma_manager_image: the render allocator's descriptor (no exclusion). */
void agx16_render_uma_manager_image(uint8_t m[AGX16_UMA_DESCRIPTOR_SIZE], uint64_t descriptor,
                                    uint32_t slot, uint64_t state_gpu, uint64_t list_gpu,
                                    uint64_t submitted_fw)
{
   const uint64_t work_fw = descriptor, counter_fw = submitted_fw;
   agx16_memset(m, 0, AGX16_UMA_DESCRIPTOR_SIZE);
   agx16_put64(m, 0, work_fw);
   agx16_put32(m, 8, slot);
   agx16_put32(m, 0x10, 2);
   agx16_put64(m, 0x14, state_gpu);
   agx16_put32(m, 0x1c, AGX16_FREELIST_RECORDS);
   agx16_put32(m, 0x24, AGX16_BASE_SEEDS);
   agx16_put32(m, 0x2c, AGX16_BASE_SEEDS);
   agx16_put64(m, 0x30, list_gpu);
   agx16_put32(m, 0x40, 4);
   agx16_put32(m, 0x48, ROW_WORDS(AGX16_BASE_SEEDS));
   agx16_put64(m, 0x4c, counter_fw);
   agx16_put32(m, 0x84, 1);
   agx16_put32(m, 0x94, 2);
}

void agx16_uma_pool_freelist(uint8_t *out, uint64_t pool_gva)
{
   agx16_memset(out, 0, AGX16_FREELIST_BYTES);
   for (uint32_t i = 0; i < AGX16_BASE_SEEDS; i++)
      agx16_put64(out, (size_t)i * 8, pool_gva + (uint64_t)i * 0x1000);
}

void agx16_uma_pool_table(uint8_t *out, uint64_t pool_gva)
{
   agx16_memset(out, 0, 0x4000);
   for (uint32_t i = 0; i < AGX16_BASE_SEEDS / 512; i++)
      agx16_put64(out, (size_t)i * 0x40, (pool_gva + (uint64_t)i * POOL_ROW) | (1ull << 61));
}

static void timestamp(uint8_t *q, size_t off, bool end, const struct agx16_compute_refs *r,
                      bool requested)
{
   agx16_put32(q, off, end ? 3 : 0x80000003);
   agx16_put64(q, off + 4, r->work + 0x82c);
   agx16_put64(q, off + 0xc, r->work + 0x834);
   agx16_put64(q, off + 0x14, r->work + (end ? 0x83c : 0x834));
   agx16_put64(q, off + 0x1c, r->qinfo);
   agx16_put64(q, off + 0x24, requested ? r->work + 0x844 : 0);
   agx16_put64(q, off + 0x2c, r->work + AUXILIARY);
   agx16_put64(q, off + 0x34, r->work + 0x7dc);
   agx16_put64(q, off + 0x44, 1);
}

int agx16_compute_encode(const struct agx16_compute_refs *r, uint64_t cdm_base, uint64_t cdm_end,
                         uint32_t ctx, uint32_t fault_mask, const uint64_t ts_va[2],
                         uint8_t w[AGX16_WORK_SIZE], uint8_t q[AGX16_SEQ_SIZE])
{
   return agx16_compute_encode_att(r, cdm_base, cdm_end, 0, 0, ctx, fault_mask, ts_va, w, q);
}

/* aurora encode/compute.rs gpu(): [va, va+size) inside the client VM, aligned. */
#define CLIENT_VM_START 0x4000ull
#define CLIENT_VM_END   ((1ull << 42) - 0x8000)
static bool client_range(uint64_t va, uint64_t size, uint64_t alignment)
{
   return va >= CLIENT_VM_START && va < CLIENT_VM_END && !(va & (alignment - 1)) && size &&
          size <= CLIENT_VM_END - va;
}

#define ATTACHMENTS       0x58
#define ATTACHMENT_STRIDE 16

int agx16_compute_check(uint64_t cdm_base, uint64_t cdm_end, const uint64_t (*att)[2], unsigned n_att)
{
   if ((cdm_base & 3) || (cdm_end & 3) || cdm_end <= cdm_base || cdm_end - cdm_base < 4 ||
       cdm_end - cdm_base > (1ull << 31) || !client_range(cdm_base, cdm_end - cdm_base, 4))
      return -3;
   if (n_att > AGX16_COMPUTE_MAX_ATTACHMENTS)
      return -5;
   for (unsigned i = 0; i < n_att; i++) {
      const uint64_t p = att[i][0], size = att[i][1];
      if (!size || p > ~0ull - size || p + size > ~0ull - 127)
         return -5;
      const uint64_t start = p & ~127ull, end = (p + size + 127) & ~127ull;
      if (end <= start || (end - start) / 128 > 0xffffffffull || !client_range(start, end - start, 128))
         return -5;
   }
   return 0;
}

int agx16_compute_encode_att(const struct agx16_compute_refs *r, uint64_t cdm_base, uint64_t cdm_end,
                             const uint64_t (*att)[2], unsigned n_att, uint32_t ctx, uint32_t fault_mask,
                             const uint64_t ts_va[2], uint8_t w[AGX16_WORK_SIZE], uint8_t q[AGX16_SEQ_SIZE])
{
   if (ctx == 0 || ctx >= 64)
      return -1;
   if (!r->binding_generation || r->uma_slot == 0 || r->uma_slot > 32 || r->event == 0 ||
       r->event >= 128 || (r->target_stamp & 0xff) || !r->submitted)
      return -2;
   const int checked = agx16_compute_check(cdm_base, cdm_end, att, n_att);
   if (checked)
      return checked;
   if ((r->work_gva | r->auxiliary_gva | r->context_store_gva | r->pool_state_gva |
        r->page_list_gva) & 0x3fff)
      return -4;
   const uint64_t pre = r->preempt_gva, tail = PREEMPT_TAIL;
   const uint64_t values[24] = {
      pre, cdm_base, pre + tail, pre + tail + 8, pre + tail + 0x10, pre + tail + 0x18,
      0x154024201ull, 0x10c08860ull, STAGE_CTRL_DEFAULT, 0, 0, 0, 0, 0, 0, /* intersection */
      0, 0, 8, 0xff0000,                                                   /* size tail stack window */
      COMPUTE_UMA_PTC, DEFAULT_DUPM_CONTROL, 1, 1, 1,
   };
   agx16_memset(w, 0, AGX16_WORK_SIZE);
   agx16_memset(q, 0, AGX16_SEQ_SIZE);
   uint16_t count = 0;
   for (int i = 0; i < 24; i++, count++) {
      agx16_put32(w, REGS + count * 12, sel[i]);
      agx16_put64(w, REGS + count * 12 + 4, values[i]);
   }
   if (r->usc_base) {
      agx16_put32(w, REGS + count * 12, REG_HAL200_USC_BASE);
      agx16_put64(w, REGS + count * 12 + 4, r->usc_base);
      count++;
   }
   agx16_put32(w, 0, 3);
   agx16_put32(w, 0xc, ctx);
   agx16_put64(w, 0x10, r->record_fw ? r->record_fw : r->notifier);
   agx16_put64(w, 0x720, r->work_gva + 0x20);
   agx16_put16(w, 0x728, count);
   agx16_put16(w, 0x72a, (uint16_t)(count * 12));
   agx16_put64(w, 0x760, r->seq);
   agx16_put32(w, 0x768, AGX16_SEQ_SIZE);
   agx16_put64(w, 0x798, pre);
   agx16_put64(w, 0x7a0, cdm_end - 4);
   agx16_put64(w, 0x7c8, 0x154024201ull);
   agx16_put32(w, 0x7e8, 0xffffffff);
   agx16_put64(w, 0x800, r->user_stamp);
   agx16_put64(w, 0x808, r->fw_stamp);
   agx16_put32(w, 0x810, r->target_stamp);
   agx16_put32(w, 0x814, r->event);
   agx16_put32(w, 0x81c, 1);
   agx16_put32(w, 0x818, r->work_818);
   agx16_put64(w, 0x820, r->command_id);
   agx16_put64(w, 0x834, r->its);
   agx16_put64(w, 0x83c, r->its + 8);
   agx16_put64(w, 0x844, ts_va[0]);
   agx16_put64(w, 0x84c, ts_va[1]);
   const uint64_t descriptor_fw = r->descriptor_fw ? r->descriptor_fw : r->work + DESCRIPTOR;
   agx16_put64(w, 0x86a, descriptor_fw);
   agx16_put8(w, 0x872, 1);
   agx16_put64(w, 0x873, 0x1588000);
   agx16_put64(w, 0x87b, 0xef8000);
   agx16_put64(w, 0x883, r->auxiliary_fw);
   agx16_put8(w, GENERATION, r->binding_generation);

   agx16_put32(q, 0, 0xb); /* StartCompute */
   agx16_put64(q, 0x14, r->work + 0x20);
   agx16_put64(q, 0x1c, r->stats_fw);
   agx16_put64(q, 0x24, r->qinfo);
   agx16_put32(q, 0x2c, ctx);
   agx16_put32(q, 0x30, fault_mask ? 1 : 0);
   agx16_put32(q, 0x38, r->compute_index);
   agx16_put32(q, 0x3c, r->work_818);
   agx16_put32(q, START_SCS, 0);
   agx16_put64(q, 0x44, r->work + 0x76c);
   agx16_put32(q, 0x50, 1);
   for (unsigned i = 0; i < n_att; i++) {
      const uint64_t start = att[i][0] & ~127ull, end = (att[i][0] + att[i][1] + 127) & ~127ull;
      const size_t off = ATTACHMENTS + i * ATTACHMENT_STRIDE;
      agx16_put64(q, off, start);
      agx16_put32(q, off + 8, (uint32_t)((end - start) / 128));
      agx16_put16(q, off + 0xc, 0x18);
      agx16_put16(q, off + 0xe, 1);
   }
   agx16_put32(q, 0x158, n_att);
   agx16_put64(q, 0x160, descriptor_fw);
   agx16_put64(q, 0x178, r->auxiliary_gva);
   for (int i = 0; i < 4; i++)
      agx16_put64(q, 0x188 + i * 8, r->context_store_gva + context_store_offsets[i]);
   agx16_put64(q, 0x1a8, r->work + TARGET);
   agx16_put32(q, 0x1b8, r->event);
   const bool requested = ts_va[0] || ts_va[1];
   timestamp(q, TS_START, false, r, requested);
   agx16_put32(q, 0x208, 1);
   timestamp(q, TS_END, true, r, requested);
   const size_t f = FINALIZE;
   agx16_put32(q, f, 0xc);
   agx16_put64(q, f + 4, r->stats_fw);
   agx16_put64(q, f + 0xc, r->qinfo);
   agx16_put32(q, f + 0x14, ctx);
   agx16_put64(q, f + 0x18, r->work + 0x76c);
   agx16_put32(q, f + 0x24, 1);
   agx16_put64(q, f + 0x2c, r->fw_stamp);
   agx16_put32(q, f + 0x34, r->target_stamp);
   agx16_put64(q, f + 0x5c, r->seq + 0x160);
   agx16_put32(q, f + 0x64, (uint32_t)(0u - (uint32_t)f));
   agx16_put8(q, f + 0x68, n_att ? 1 : 0);
   agx16_put64(q, f + 0x69, r->work + TARGET);
   agx16_put64(q, f + 0x71, r->work + COMPLETION);
   agx16_put32(q, END, 0x40000002);
   agx16_memcpy(w + SEQ_EMBEDDED, q, AGX16_SEQ_SIZE);

   agx16_put64(w, NOTIFIER, r->work + 0xf00);
   agx16_put32(w, NOTIFIER + 0x10, 0x50);
   agx16_put32(w, NOTIFIER + 0x24, ctx);
   agx16_put64(w, NOTIFIER + 0xa8, 0xffffffffffffffffull);
   agx16_put32(w, NOTIFIER + 0x114, 1);
   const size_t d = DESCRIPTOR;
   agx16_put64(w, d + 0, r->work);
   agx16_put32(w, d + 8, r->uma_slot);
   agx16_put32(w, d + 0x10, 2);
   agx16_put64(w, d + 0x14, r->pool_state_gva);
   agx16_put32(w, d + 0x1c, AGX16_FREELIST_RECORDS);
   agx16_put32(w, d + 0x24, AGX16_BASE_SEEDS);
   agx16_put32(w, d + 0x2c, AGX16_BASE_SEEDS);
   agx16_put64(w, d + 0x30, r->page_list_gva);
   agx16_put32(w, d + 0x40, 4);
   agx16_put32(w, d + 0x48, ROW_WORDS(AGX16_BASE_SEEDS));
   agx16_put64(w, d + 0x4c, r->counter_fw);
   agx16_put32(w, d + 0x5c, 1);
   agx16_put32(w, d + 0x84, 1);
   agx16_put32(w, d + 0x94, 2);
   agx16_put32(w, 0xee0, 0xffffffff);
   agx16_put32(w, 0xee4, 0xffffffff);
   agx16_put64(w, 0xf00, 1);
   return 0;
}
