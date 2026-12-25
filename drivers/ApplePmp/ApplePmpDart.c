/* SPDX-License-Identifier: MIT */
#include "ApplePmpDart.h"

#include <string.h>

/* T8020 / T6000 registers */
#define DART_T8020_STREAM_CMD      0x0020u
#define DART_T8020_CMD_BUSY        (1u << 2)
#define DART_T8020_CMD_INVALIDATE  (1u << 20)
#define DART_T8020_STREAM_SELECT   0x0034u
#define DART_T8020_ERROR           0x0040u
#define DART_T8020_ERROR_ADDR_LO   0x0050u
#define DART_T8020_ERROR_ADDR_HI   0x0054u
#define DART_T8020_CONFIG          0x0060u
#define DART_T8020_CONFIG_LOCK     (1u << 15)
#define DART_T8020_ENABLED_STREAMS 0x00FCu
#define DART_T8020_TCR_BASE        0x0100u
#define DART_T8020_TCR_TRANSLATE   (1u << 7)
#define DART_T8020_TTBR_BASE       0x0200u
#define DART_T8020_TTBR_VALID      (1u << 31)

/* T8110 registers (M2/M3/M4/M5) */
#define DART_T8110_PARAMS1         0x0000u
#define DART_T8110_PARAMS2         0x0004u
#define DART_T8110_PARAMS3         0x0008u
#define DART_T8110_PARAMS4         0x000Cu
#define DART_T8110_TLB_CMD         0x0080u
#define DART_T8110_TLB_BUSY        (1u << 31)
#define DART_T8110_TLB_FLUSH_SID   (1u << 8)
#define DART_T8110_ERROR           0x0100u
#define DART_T8110_ERROR_ADDR_LO   0x0170u
#define DART_T8110_ERROR_ADDR_HI   0x0174u
#define DART_T8110_PROTECT         0x0200u
#define DART_T8110_PROTECT_TTBR    (1u << 0)
#define DART_T8110_ENABLE_STREAMS  0x0C00u
#define DART_T8110_TCR_BASE        0x1000u
#define DART_T8110_TCR_TRANSLATE   (1u << 0)
#define DART_T8110_TCR_FOUR_LEVEL  (1u << 3)
#define DART_T8110_TTBR_BASE       0x1400u
#define DART_T8110_TTBR_VALID      (1u << 0)

/* PTE bits (verified from aura/src/dart.c) */
#define DART_PTE_VALID             UINT64_C(1)
#define DART_T8020_PTE_DISABLE_SP  (UINT64_C(1) << 1)
#define DART_PTE_SP_END_FULL       (UINT64_C(0xFFF) << 40)

static uint64_t align_up_page(uint64_t n)
{
    return (n + APPLE_PMP_DART_PAGE_SIZE - 1u) & ~(APPLE_PMP_DART_PAGE_SIZE - 1u);
}

static uint64_t encode_table_pte(const struct apple_pmp_dart *dart, uint64_t pa)
{
    if (dart->dart_type == AURA_PMP_DART_T8020) {
        return (pa & UINT64_C(0x000000FFFFFC000)) | DART_PTE_VALID;
    }
    /* T6000 & T8110: bits [39:10] hold PA >> 14 (covers 44-bit PA). */
    return (((pa >> 14) << 10) & UINT64_C(0x000000FFFFFFFC00)) | DART_PTE_VALID;
}

static uint64_t encode_leaf_pte(const struct apple_pmp_dart *dart, uint64_t pa)
{
    if (dart->dart_type == AURA_PMP_DART_T8020) {
        return (pa & UINT64_C(0x000000FFFFFC000)) |
               DART_PTE_SP_END_FULL | DART_T8020_PTE_DISABLE_SP | DART_PTE_VALID;
    }
    return (((pa >> 14) << 10) & UINT64_C(0x000000FFFFFFFC00)) |
           DART_PTE_SP_END_FULL | DART_PTE_VALID;
}

static uint64_t decode_table_pa(const struct apple_pmp_dart *dart, uint64_t pte)
{
    if (dart->dart_type == AURA_PMP_DART_T8020) {
        return pte & UINT64_C(0x000000FFFFFC000);
    }
    return ((pte & UINT64_C(0x000000FFFFFFFC00)) >> 10) << APPLE_PMP_DART_PAGE_SHIFT;
}

static uint64_t *adopt_table_page(struct apple_pmp_dart *dart,
                                  uint64_t pa,
                                  uint32_t level,
                                  uint32_t index,
                                  uint32_t parent_slot,
                                  uint32_t *slot_out)
{
    void *va;
    uint32_t slot;

    if (pa == 0u || (pa & (APPLE_PMP_DART_PAGE_SIZE - 1u)) != 0u ||
        dart->ops.map_phys == NULL ||
        dart->table_count >= APPLE_PMP_DART_MAX_TABLES)
        return NULL;

    va = dart->ops.map_phys(dart->ops.ctx, pa, APPLE_PMP_DART_PAGE_SIZE);
    if (va == NULL)
        return NULL;

    slot = dart->table_count++;
    dart->tables[slot].va = (uint64_t *)va;
    dart->tables[slot].pa = pa;
    dart->tables[slot].level = level;
    dart->tables[slot].index = index;
    dart->tables[slot].parent_slot = parent_slot;
    dart->tables[slot].inherited = true;
    if (slot_out != NULL)
        *slot_out = slot;
    return (uint64_t *)va;
}

static bool find_free_l1_run(const uint64_t *l1,
                             uint32_t start,
                             uint32_t end,
                             uint32_t need_slots,
                             bool skip_pio_3g,
                             uint32_t *out_idx)
{
    uint32_t run = 0;
    uint32_t run_start = start;
    uint32_t i;

    if (l1 == NULL || need_slots == 0u || end > 2048u || start >= end)
        return false;

    for (i = start; i < end; i++) {
        if (skip_pio_3g && i >= 96u && i < 128u) {
            run = 0u;
            continue;
        }
        if (l1[i] == 0u) {
            if (run == 0u)
                run_start = i;
            run++;
            if (run >= need_slots) {
                *out_idx = run_start;
                return true;
            }
        } else {
            run = 0u;
        }
    }
    return false;
}

static uint64_t *alloc_table_page(struct apple_pmp_dart *dart,
                                  uint32_t level,
                                  uint32_t index,
                                  uint32_t parent_slot,
                                  uint64_t *pa_out,
                                  uint32_t *slot_out)
{
    void *va = NULL;
    uint64_t pa = 0;
    uint32_t slot;

    if (dart->table_count >= APPLE_PMP_DART_MAX_TABLES)
        return NULL;
    if (dart->ops.alloc_dma(dart->ops.ctx, APPLE_PMP_DART_PAGE_SIZE, &va, &pa) != 0 ||
        va == NULL || (pa & (APPLE_PMP_DART_PAGE_SIZE - 1u)) != 0)
        return NULL;

    memset(va, 0, APPLE_PMP_DART_PAGE_SIZE);
    slot = dart->table_count++;
    dart->tables[slot].va = (uint64_t *)va;
    dart->tables[slot].pa = pa;
    dart->tables[slot].level = level;
    dart->tables[slot].index = index;
    dart->tables[slot].parent_slot = parent_slot;
    dart->tables[slot].inherited = false;
    if (pa_out != NULL)
        *pa_out = pa;
    if (slot_out != NULL)
        *slot_out = slot;
    return (uint64_t *)va;
}

static uint64_t *get_or_create_l1(struct apple_pmp_dart *dart,
                                  uint32_t top_idx,
                                  bool create,
                                  uint32_t *l1_slot_out)
{
    uint32_t i;

    if (!dart->four_level) {
        if (dart->dart_type == AURA_PMP_DART_T8110) {
            if (top_idx != 0u || dart->root_va[0] == NULL)
                return NULL;
            if (l1_slot_out != NULL)
                *l1_slot_out = 0u;
            return dart->root_va[0];
        }
        /* T8020 / T6000 have up to 4 TTBRs (each covers 32 GiB). */
        if (top_idx >= 4u)
            return NULL;
        if (dart->root_va[top_idx] != NULL) {
            if (l1_slot_out != NULL) {
                *l1_slot_out = top_idx;
                for (i = 0; i < dart->table_count; i++) {
                    if (dart->tables[i].level == 1u && dart->tables[i].index == top_idx) {
                        *l1_slot_out = i;
                        break;
                    }
                }
            }
            return dart->root_va[top_idx];
        }
        if (!create || dart->locked)
            return NULL;
        {
            uint64_t pa = 0;
            uint32_t slot = 0;
            uint64_t *tbl = alloc_table_page(dart, 1u, top_idx, 0u, &pa, &slot);
            if (tbl == NULL)
                return NULL;
            dart->root_va[top_idx] = tbl;
            dart->root_pa[top_idx] = pa;
            if (dart->ops.barrier != NULL)
                dart->ops.barrier(dart->ops.ctx);
            dart->ops.write32(dart->ops.ctx,
                              DART_T8020_TTBR_BASE + 16u * dart->sid + 4u * top_idx,
                              (uint32_t)((pa >> 12) & 0x7FFFFFFFu) | DART_T8020_TTBR_VALID);
            if (l1_slot_out != NULL)
                *l1_slot_out = slot;
            return tbl;
        }
    }

    /* 4-level T8110: root_va[0] is L0 (64 entries, bits [41:36]). */
    if (top_idx >= 64u || dart->root_va[0] == NULL)
        return NULL;

    for (i = 0; i < dart->table_count; i++) {
        if (dart->tables[i].level == 1u && dart->tables[i].index == top_idx) {
            if (l1_slot_out != NULL)
                *l1_slot_out = i;
            return dart->tables[i].va;
        }
    }
    /* Adopt pre-existing L1 table if iBoot already populated this L0 entry. */
    if ((dart->root_va[0][top_idx] & DART_PTE_VALID) != 0u) {
        uint64_t pa = decode_table_pa(dart, dart->root_va[0][top_idx]);
        uint32_t slot = 0;
        uint64_t *l1 = adopt_table_page(dart, pa, 1u, top_idx, 0u, &slot);
        if (l1 != NULL && l1_slot_out != NULL)
            *l1_slot_out = slot;
        return l1;
    }
    if (!create)
        return NULL;
    {
        uint64_t pa = 0;
        uint32_t slot = 0;
        uint64_t *l1 = alloc_table_page(dart, 1u, top_idx, 0u, &pa, &slot);
        if (l1 == NULL)
            return NULL;
        if (dart->ops.barrier != NULL)
            dart->ops.barrier(dart->ops.ctx);
        dart->root_va[0][top_idx] = encode_table_pte(dart, pa);
        if (dart->ops.barrier != NULL)
            dart->ops.barrier(dart->ops.ctx);
        if (l1_slot_out != NULL)
            *l1_slot_out = slot;
        return l1;
    }
}

static uint64_t *get_or_create_l2(struct apple_pmp_dart *dart,
                                  uint32_t top_idx,
                                  uint32_t l1_idx,
                                  bool create)
{
    uint32_t l1_slot = 0;
    uint64_t *l1 = get_or_create_l1(dart, top_idx, create, &l1_slot);
    uint32_t i;

    if (l1 == NULL || l1_idx >= 2048u)
        return NULL;

    for (i = 0; i < dart->table_count; i++) {
        if (dart->tables[i].level == 2u &&
            dart->tables[i].parent_slot == l1_slot &&
            dart->tables[i].index == l1_idx)
            return dart->tables[i].va;
    }
    /* Adopt pre-existing L2 table if iBoot already populated this L1 entry. */
    if ((l1[l1_idx] & DART_PTE_VALID) != 0u) {
        uint64_t pa = decode_table_pa(dart, l1[l1_idx]);
        return adopt_table_page(dart, pa, 2u, l1_idx, l1_slot, NULL);
    }
    if (!create)
        return NULL;
    {
        uint64_t pa = 0;
        uint32_t slot = 0;
        uint64_t *l2 = alloc_table_page(dart, 2u, l1_idx, l1_slot, &pa, &slot);
        if (l2 == NULL)
            return NULL;
        if (dart->ops.barrier != NULL)
            dart->ops.barrier(dart->ops.ctx);
        l1[l1_idx] = encode_table_pte(dart, pa);
        if (dart->ops.barrier != NULL)
            dart->ops.barrier(dart->ops.ctx);
        return l2;
    }
}

int apple_pmp_dart_tlb_flush(struct apple_pmp_dart *dart)
{
    uint32_t attempt;

    if (dart == NULL || !dart->initialized || dart->failed)
        return APPLE_PMP_DART_ERR_ARG;

    if (dart->ops.barrier != NULL)
        dart->ops.barrier(dart->ops.ctx);

    if (dart->dart_type == AURA_PMP_DART_T8110) {
        dart->ops.write32(dart->ops.ctx, DART_T8110_TLB_CMD,
                          DART_T8110_TLB_FLUSH_SID | (dart->sid & 0xFFu));
        for (attempt = 0; attempt < 4096u; attempt++) {
            if ((dart->ops.read32(dart->ops.ctx, DART_T8110_TLB_CMD) &
                 DART_T8110_TLB_BUSY) == 0u)
                return APPLE_PMP_DART_OK;
            if (dart->ops.delay_us != NULL)
                dart->ops.delay_us(dart->ops.ctx, 1u);
        }
        dart->failed = true;
        return APPLE_PMP_DART_ERR_TIMEOUT;
    }

    if (dart->dart_type == AURA_PMP_DART_T8020 ||
        dart->dart_type == AURA_PMP_DART_T6000) {
        dart->ops.write32(dart->ops.ctx, DART_T8020_STREAM_SELECT,
                          1u << (dart->sid & 31u));
        dart->ops.write32(dart->ops.ctx, DART_T8020_STREAM_CMD,
                          DART_T8020_CMD_INVALIDATE);
        for (attempt = 0; attempt < 4096u; attempt++) {
            if ((dart->ops.read32(dart->ops.ctx, DART_T8020_STREAM_CMD) &
                 DART_T8020_CMD_BUSY) == 0u)
                return APPLE_PMP_DART_OK;
            if (dart->ops.delay_us != NULL)
                dart->ops.delay_us(dart->ops.ctx, 1u);
        }
        dart->failed = true;
        return APPLE_PMP_DART_ERR_TIMEOUT;
    }

    return APPLE_PMP_DART_ERR_PARAMS;
}

int apple_pmp_dart_init(struct apple_pmp_dart *dart,
                        const struct apple_pmp_dart_ops *ops,
                        uint32_t dart_type,
                        uint32_t sid,
                        uint32_t dma_bits,
                        uint64_t hint_vm_base,
                        uint64_t hint_vm_size)
{
    uint64_t root_pa = 0;
    uint32_t root_slot = 0;

    if (dart == NULL || ops == NULL || ops->read32 == NULL ||
        ops->write32 == NULL || ops->alloc_dma == NULL)
        return APPLE_PMP_DART_ERR_ARG;

    memset(dart, 0, sizeof(*dart));
    dart->ops = *ops;
    dart->dart_type = dart_type;
    dart->sid = sid;

    if (dart_type == AURA_PMP_DART_T8110) {
        uint32_t p1 = ops->read32(ops->ctx, DART_T8110_PARAMS1);
        uint32_t p3 = ops->read32(ops->ctx, DART_T8110_PARAMS3);
        uint32_t p4 = ops->read32(ops->ctx, DART_T8110_PARAMS4);
        uint32_t protect = ops->read32(ops->ctx, DART_T8110_PROTECT);
        uint32_t tcr = ops->read32(ops->ctx, DART_T8110_TCR_BASE + 4u * sid);
        uint32_t ttbr = ops->read32(ops->ctx, DART_T8110_TTBR_BASE + 4u * sid);
        uint32_t log2_pg = (p1 >> 24) & 0xFu;
        uint32_t sid_cnt = p4 & 0x1FFu;

        dart->hw_params3 = p3;
        dart->hw_protect = protect;
        dart->hw_tcr = tcr;
        dart->hw_ttbr = ttbr;

        if (log2_pg != APPLE_PMP_DART_PAGE_SHIFT || sid >= sid_cnt)
            return APPLE_PMP_DART_ERR_PARAMS;
        if ((p3 & 0xFFFFu) >= 0x0300u)
            return APPLE_PMP_DART_ERR_PARAMS; /* Gen3 requires 128-bit TLBI aperture */

        if ((protect & DART_T8110_PROTECT_TTBR) != 0u) {
            /*
             * iBoot-locked T8110 DART (observed on T6031 M3 Max & newer):
             * TCR/TTBR/ENABLE_STREAMS are read-only, while the page tables in
             * DRAM are writable and DART_T8110_TLB_CMD invalidates normally.
             * Adopt the live root table and carve a guaranteed-empty 256 MiB
             * DVA window without ever modifying any pre-existing iBoot PTEs.
             */
            bool found_window = false;
            dart->locked = true;
            if ((tcr & DART_T8110_TCR_TRANSLATE) == 0u ||
                (ttbr & DART_T8110_TTBR_VALID) == 0u ||
                ops->map_phys == NULL)
                return APPLE_PMP_DART_ERR_LOCKED;

            root_pa = ((uint64_t)(ttbr & 0x3FFFFFFCu) >> 2) << APPLE_PMP_DART_PAGE_SHIFT;
            dart->four_level = (tcr & DART_T8110_TCR_FOUR_LEVEL) != 0u;
            dart->root_va[0] = adopt_table_page(
                dart, root_pa, dart->four_level ? 0u : 1u, 0u, 0u, &root_slot);
            if (dart->root_va[0] == NULL)
                return APPLE_PMP_DART_ERR_NOMEM;
            dart->root_pa[0] = root_pa;

            if (dart->four_level) {
                uint32_t pref = (hint_vm_base != 0u && hint_vm_base < (UINT64_C(1) << 42))
                    ? (uint32_t)(hint_vm_base >> 36) : 16u;
                uint32_t pass;
                for (pass = 0; pass < 65u && !found_window; pass++) {
                    uint32_t top_idx;
                    if (pass == 0u)
                        top_idx = pref;
                    else if (pass <= 48u)
                        top_idx = 15u + pass; /* 16..63 */
                    else
                        top_idx = pass - 48u; /* 1..15 */
                    if (top_idx >= 64u || (pass > 0u && top_idx == pref))
                        continue;

                    if (dart->root_va[0][top_idx] == 0u) {
                        dart->dva_base  = ((uint64_t)top_idx << 36) | (UINT64_C(1) << 25);
                        dart->dva_limit = dart->dva_base + (UINT64_C(8) << 25);
                        found_window = true;
                    } else if ((dart->root_va[0][top_idx] & DART_PTE_VALID) != 0u) {
                        uint64_t *l1 = get_or_create_l1(dart, top_idx, false, NULL);
                        uint32_t free_l1 = 0;
                        if (l1 != NULL && find_free_l1_run(l1, 1u, 2048u, 8u, false, &free_l1)) {
                            dart->dva_base  = ((uint64_t)top_idx << 36) | ((uint64_t)free_l1 << 25);
                            dart->dva_limit = dart->dva_base + (UINT64_C(8) << 25);
                            found_window = true;
                        }
                    }
                }
            } else {
                uint32_t free_l1 = 0;
                if (find_free_l1_run(dart->root_va[0], 16u, 96u, 8u, true, &free_l1) ||
                    find_free_l1_run(dart->root_va[0], 128u, 2048u, 8u, true, &free_l1) ||
                    find_free_l1_run(dart->root_va[0], 1u, 2048u, 8u, false, &free_l1)) {
                    dart->dva_base  = (uint64_t)free_l1 << 25;
                    dart->dva_limit = dart->dva_base + (UINT64_C(8) << 25);
                    found_window = true;
                }
            }

            if (!found_window)
                return APPLE_PMP_DART_ERR_RANGE;

            dart->dva_cursor = dart->dva_base;
            dart->initialized = true;
            return apple_pmp_dart_tlb_flush(dart);
        }

        dart->four_level = (dma_bits >= 40u) || (hint_vm_base >= (UINT64_C(1) << 36));
        if (dart->four_level) {
            if (hint_vm_base != 0u && hint_vm_base < (UINT64_C(1) << 42)) {
                dart->dva_base = align_up_page(hint_vm_base + 0x100000u);
                dart->dva_limit = (hint_vm_size >= 0x10000000u)
                    ? (hint_vm_base + hint_vm_size)
                    : (hint_vm_base + 0x10000000u);
            } else {
                dart->dva_base  = UINT64_C(0x10000100000);
                dart->dva_limit = UINT64_C(0x10100000000);
            }
            if (dart->dva_limit > (UINT64_C(1) << 42))
                dart->dva_limit = (UINT64_C(1) << 42);
        } else {
            dart->dva_base  = UINT64_C(0x00010000000);
            dart->dva_limit = UINT64_C(0x00080000000);
        }
        dart->dva_cursor = dart->dva_base;

        dart->root_va[0] = alloc_table_page(dart, dart->four_level ? 0u : 1u,
                                            0u, 0u, &root_pa, &root_slot);
        if (dart->root_va[0] == NULL)
            return APPLE_PMP_DART_ERR_NOMEM;
        dart->root_pa[0] = root_pa;

        if (ops->barrier != NULL)
            ops->barrier(ops->ctx);

        /* Disable translation while updating TTBR, then enable with 3/4-level TCR. */
        ops->write32(ops->ctx, DART_T8110_TCR_BASE + 4u * sid, 0u);
        ops->write32(ops->ctx, DART_T8110_TTBR_BASE + 4u * sid,
                     (uint32_t)(((root_pa >> 14) << 2) & 0x3FFFFFFCu) |
                         DART_T8110_TTBR_VALID);
        ops->write32(ops->ctx, DART_T8110_TCR_BASE + 4u * sid,
                     DART_T8110_TCR_TRANSLATE |
                         (dart->four_level ? DART_T8110_TCR_FOUR_LEVEL : 0u));
        ops->write32(ops->ctx, DART_T8110_ENABLE_STREAMS + 4u * (sid / 32u),
                     1u << (sid % 32u));
        /* Clear any stale pre-boot error flag. */
        ops->write32(ops->ctx, DART_T8110_ERROR,
                     ops->read32(ops->ctx, DART_T8110_ERROR));

        dart->hw_tcr = ops->read32(ops->ctx, DART_T8110_TCR_BASE + 4u * sid);
        dart->hw_ttbr = ops->read32(ops->ctx, DART_T8110_TTBR_BASE + 4u * sid);
        dart->initialized = true;
        return apple_pmp_dart_tlb_flush(dart);
    }

    if (dart_type == AURA_PMP_DART_T8020 || dart_type == AURA_PMP_DART_T6000) {
        uint32_t cfg = ops->read32(ops->ctx, DART_T8020_CONFIG);
        uint32_t tcr = ops->read32(ops->ctx, DART_T8020_TCR_BASE + 4u * sid);
        uint32_t ttbr0 = ops->read32(ops->ctx, DART_T8020_TTBR_BASE + 16u * sid);
        uint32_t enabled;

        dart->hw_protect = cfg;
        dart->hw_tcr = tcr;
        dart->hw_ttbr = ttbr0;

        if (sid >= 32u)
            return APPLE_PMP_DART_ERR_PARAMS;
        if ((cfg & DART_T8020_CONFIG_LOCK) != 0u) {
            bool found_window = false;
            uint32_t t;
            dart->locked = true;
            dart->four_level = false;
            if ((tcr & DART_T8020_TCR_TRANSLATE) == 0u || ops->map_phys == NULL)
                return APPLE_PMP_DART_ERR_LOCKED;

            for (t = 0; t < 4u; t++) {
                uint32_t tt = ops->read32(ops->ctx, DART_T8020_TTBR_BASE + 16u * sid + 4u * t);
                if ((tt & DART_T8020_TTBR_VALID) != 0u) {
                    uint64_t rpa = ((uint64_t)(tt & 0x7FFFFFFFu)) << 12;
                    uint32_t rslot = 0;
                    uint64_t *rva = adopt_table_page(dart, rpa, 1u, t, 0u, &rslot);
                    if (rva != NULL) {
                        dart->root_va[t] = rva;
                        dart->root_pa[t] = rpa;
                    }
                }
            }
            for (t = 0; t < 4u && !found_window; t++) {
                uint32_t free_l1 = 0;
                if (dart->root_va[t] == NULL)
                    continue;
                if ((t == 0u && find_free_l1_run(dart->root_va[t], 1u, 96u, 8u, true, &free_l1)) ||
                    find_free_l1_run(dart->root_va[t], 128u, 2048u, 8u, (t == 0u), &free_l1) ||
                    find_free_l1_run(dart->root_va[t], 1u, 2048u, 8u, false, &free_l1)) {
                    dart->dva_base  = ((uint64_t)t << 36) | ((uint64_t)free_l1 << 25);
                    dart->dva_limit = dart->dva_base + (UINT64_C(8) << 25);
                    found_window = true;
                }
            }
            if (!found_window)
                return APPLE_PMP_DART_ERR_RANGE;

            dart->dva_cursor = dart->dva_base;
            dart->initialized = true;
            return apple_pmp_dart_tlb_flush(dart);
        }

        dart->four_level = false;
        /* Keep DMA below 0xC0000000 PIO_VM_BASE on 32-bit T8020 / T6000. */
        dart->dva_base   = UINT64_C(0x00100000);
        dart->dva_limit  = UINT64_C(0x40000000);
        dart->dva_cursor = dart->dva_base;

        dart->root_va[0] = alloc_table_page(dart, 1u, 0u, 0u, &root_pa, &root_slot);
        if (dart->root_va[0] == NULL)
            return APPLE_PMP_DART_ERR_NOMEM;
        dart->root_pa[0] = root_pa;

        if (ops->barrier != NULL)
            ops->barrier(ops->ctx);

        ops->write32(ops->ctx, DART_T8020_TCR_BASE + 4u * sid, 0u);
        for (uint32_t t = 0; t < 4u; t++) {
            ops->write32(ops->ctx, DART_T8020_TTBR_BASE + 16u * sid + 4u * t,
                         (t == 0u)
                             ? ((uint32_t)((root_pa >> 12) & 0x7FFFFFFFu) | DART_T8020_TTBR_VALID)
                             : 0u);
        }
        ops->write32(ops->ctx, DART_T8020_TCR_BASE + 4u * sid,
                     DART_T8020_TCR_TRANSLATE);
        enabled = ops->read32(ops->ctx, DART_T8020_ENABLED_STREAMS);
        ops->write32(ops->ctx, DART_T8020_ENABLED_STREAMS, enabled | (1u << sid));
        ops->write32(ops->ctx, DART_T8020_ERROR,
                     ops->read32(ops->ctx, DART_T8020_ERROR));

        dart->initialized = true;
        return apple_pmp_dart_tlb_flush(dart);
    }

    return APPLE_PMP_DART_ERR_PARAMS;
}

int apple_pmp_dart_map_pages(struct apple_pmp_dart *dart,
                             uint64_t dva,
                             uint64_t pa,
                             size_t size,
                             bool mmio)
{
    uint64_t cur_dva;
    uint64_t cur_pa;
    uint64_t end_dva;

    (void)mmio;
    if (dart == NULL || !dart->initialized || dart->failed || size == 0u)
        return APPLE_PMP_DART_ERR_ARG;
    if ((dva & (APPLE_PMP_DART_PAGE_SIZE - 1u)) != 0u ||
        (pa  & (APPLE_PMP_DART_PAGE_SIZE - 1u)) != 0u ||
        (size & (APPLE_PMP_DART_PAGE_SIZE - 1u)) != 0u)
        return APPLE_PMP_DART_ERR_RANGE;

    end_dva = dva + size;
    if (end_dva < dva)
        return APPLE_PMP_DART_ERR_RANGE;

    for (cur_dva = dva, cur_pa = pa; cur_dva < end_dva;
         cur_dva += APPLE_PMP_DART_PAGE_SIZE, cur_pa += APPLE_PMP_DART_PAGE_SIZE) {
        uint32_t top_idx = (uint32_t)(cur_dva >> 36);
        uint32_t l1_idx  = (uint32_t)((cur_dva >> 25) & 0x7FFu);
        uint32_t l2_idx  = (uint32_t)((cur_dva >> 14) & 0x7FFu);
        uint64_t *l2 = get_or_create_l2(dart, top_idx, l1_idx, true);
        if (l2 == NULL)
            return APPLE_PMP_DART_ERR_NOMEM;
        l2[l2_idx] = encode_leaf_pte(dart, cur_pa);
    }

    return apple_pmp_dart_tlb_flush(dart);
}

int apple_pmp_dart_unmap_pages(struct apple_pmp_dart *dart,
                               uint64_t dva,
                               size_t size)
{
    uint64_t cur_dva;
    uint64_t end_dva;

    if (dart == NULL || !dart->initialized || dart->failed || size == 0u)
        return APPLE_PMP_DART_ERR_ARG;
    if ((dva & (APPLE_PMP_DART_PAGE_SIZE - 1u)) != 0u ||
        (size & (APPLE_PMP_DART_PAGE_SIZE - 1u)) != 0u)
        return APPLE_PMP_DART_ERR_RANGE;

    end_dva = dva + size;
    for (cur_dva = dva; cur_dva < end_dva; cur_dva += APPLE_PMP_DART_PAGE_SIZE) {
        uint32_t top_idx = (uint32_t)(cur_dva >> 36);
        uint32_t l1_idx  = (uint32_t)((cur_dva >> 25) & 0x7FFu);
        uint32_t l2_idx  = (uint32_t)((cur_dva >> 14) & 0x7FFu);
        uint64_t *l2 = get_or_create_l2(dart, top_idx, l1_idx, false);
        if (l2 != NULL)
            l2[l2_idx] = 0u;
    }

    return apple_pmp_dart_tlb_flush(dart);
}

int apple_pmp_dart_alloc_buffer(struct apple_pmp_dart *dart,
                                size_t size,
                                void **va_out,
                                uint64_t *dva_out)
{
    size_t aligned;
    uint32_t i;
    int free_slot = -1;
    void *va = NULL;
    uint64_t pa = 0;
    uint64_t dva;
    int rc;

    if (dart == NULL || !dart->initialized || size == 0u ||
        va_out == NULL || dva_out == NULL)
        return APPLE_PMP_DART_ERR_ARG;

    aligned = (size_t)align_up_page((uint64_t)size);

    /* Reuse a previously freed slot of matching or slightly larger size. */
    for (i = 0; i < APPLE_PMP_DART_MAX_ALLOCS; i++) {
        if (dart->allocs[i].reusable && !dart->allocs[i].in_use &&
            dart->allocs[i].alloc_size >= aligned &&
            dart->allocs[i].alloc_size <= aligned + 4u * APPLE_PMP_DART_PAGE_SIZE) {
            memset(dart->allocs[i].va, 0, aligned);
            if (dart->ops.barrier != NULL)
                dart->ops.barrier(dart->ops.ctx);
            dart->allocs[i].in_use = true;
            dart->allocs[i].reusable = false;
            dart->allocs[i].req_size = size;
            dart->live_allocs++;
            dart->live_bytes += aligned;
            *va_out = dart->allocs[i].va;
            *dva_out = dart->allocs[i].dva;
            return APPLE_PMP_DART_OK;
        }
        if (!dart->allocs[i].in_use && !dart->allocs[i].reusable && free_slot < 0)
            free_slot = (int)i;
    }

    if (free_slot < 0)
        return APPLE_PMP_DART_ERR_NOMEM;
    if (dart->dva_cursor > dart->dva_limit ||
        aligned > (size_t)(dart->dva_limit - dart->dva_cursor))
        return APPLE_PMP_DART_ERR_RANGE;

    rc = dart->ops.alloc_dma(dart->ops.ctx, aligned, &va, &pa);
    if (rc != 0 || va == NULL || (pa & (APPLE_PMP_DART_PAGE_SIZE - 1u)) != 0u)
        return APPLE_PMP_DART_ERR_NOMEM;

    memset(va, 0, aligned);
    dva = dart->dva_cursor;
    rc = apple_pmp_dart_map_pages(dart, dva, pa, aligned, false);
    if (rc != APPLE_PMP_DART_OK) {
        if (dart->ops.free_dma != NULL)
            dart->ops.free_dma(dart->ops.ctx, va, aligned);
        return rc;
    }

    /* Leave 1 unmapped guard page between allocations to catch firmware overruns. */
    dart->dva_cursor += aligned + APPLE_PMP_DART_PAGE_SIZE;
    dart->allocs[free_slot].in_use = true;
    dart->allocs[free_slot].reusable = false;
    dart->allocs[free_slot].va = va;
    dart->allocs[free_slot].pa = pa;
    dart->allocs[free_slot].dva = dva;
    dart->allocs[free_slot].alloc_size = aligned;
    dart->allocs[free_slot].req_size = size;
    dart->live_allocs++;
    dart->live_bytes += aligned;

    *va_out = va;
    *dva_out = dva;
    return APPLE_PMP_DART_OK;
}

int apple_pmp_dart_free_buffer(struct apple_pmp_dart *dart, uint64_t dva)
{
    int i;

    if (dart == NULL || !dart->initialized || dva == 0u)
        return APPLE_PMP_DART_ERR_ARG;

    for (i = (int)APPLE_PMP_DART_MAX_ALLOCS - 1; i >= 0; i--) {
        if (dart->allocs[i].in_use && dart->allocs[i].dva == dva) {
            dart->allocs[i].in_use = false;
            dart->allocs[i].reusable = true;
            if (dart->live_allocs > 0u)
                dart->live_allocs--;
            if (dart->live_bytes >= dart->allocs[i].alloc_size)
                dart->live_bytes -= dart->allocs[i].alloc_size;
            return APPLE_PMP_DART_OK;
        }
    }
    return APPLE_PMP_DART_ERR_RANGE;
}

void *apple_pmp_dart_lookup(struct apple_pmp_dart *dart, uint64_t dva, size_t *size_out)
{
    int i;

    if (dart == NULL || dva == 0u)
        return NULL;

    for (i = (int)APPLE_PMP_DART_MAX_ALLOCS - 1; i >= 0; i--) {
        if (dart->allocs[i].in_use &&
            dva >= dart->allocs[i].dva &&
            dva < dart->allocs[i].dva + dart->allocs[i].alloc_size) {
            size_t off = (size_t)(dva - dart->allocs[i].dva);
            if (size_out != NULL)
                *size_out = dart->allocs[i].alloc_size - off;
            return (uint8_t *)dart->allocs[i].va + off;
        }
    }
    return NULL;
}

bool apple_pmp_dart_read_fault(struct apple_pmp_dart *dart,
                               uint32_t *error_reg_out,
                               uint64_t *fault_addr_out)
{
    uint32_t err = 0;
    uint64_t addr = 0;

    if (error_reg_out != NULL)
        *error_reg_out = 0u;
    if (fault_addr_out != NULL)
        *fault_addr_out = 0u;
    if (dart == NULL || !dart->initialized)
        return false;

    if (dart->dart_type == AURA_PMP_DART_T8110) {
        err = dart->ops.read32(dart->ops.ctx, DART_T8110_ERROR);
        addr = (uint64_t)dart->ops.read32(dart->ops.ctx, DART_T8110_ERROR_ADDR_LO) |
               ((uint64_t)dart->ops.read32(dart->ops.ctx, DART_T8110_ERROR_ADDR_HI) << 32);
    } else if (dart->dart_type == AURA_PMP_DART_T8020 ||
               dart->dart_type == AURA_PMP_DART_T6000) {
        err = dart->ops.read32(dart->ops.ctx, DART_T8020_ERROR);
        addr = (uint64_t)dart->ops.read32(dart->ops.ctx, DART_T8020_ERROR_ADDR_LO) |
               ((uint64_t)dart->ops.read32(dart->ops.ctx, DART_T8020_ERROR_ADDR_HI) << 32);
    }

    if (error_reg_out != NULL)
        *error_reg_out = err;
    if (fault_addr_out != NULL)
        *fault_addr_out = addr;
    return (err & 0x80000000u) != 0u;
}
