/* SPDX-License-Identifier: MIT */
/*
 * AppleUsb4PcieCore.c - Freestanding Thunderbolt PCIe eGPU IOMMU (dart-apciec)
 * and PCIe Resizable BAR (Extended Capability 0x0015) Core.
 */

#include "AppleUsb4PcieCore.h"

/* -------------------------------------------------------------------------
 * Internal Helpers (freestanding, zero libc dependencies)
 * ------------------------------------------------------------------------- */

static void zero_bytes(void *ptr, size_t len)
{
    uint8_t *b = (uint8_t *)ptr;
    for (size_t i = 0; i < len; i++) {
        b[i] = 0u;
    }
}

static void copy_bytes(void *dst, const void *src, size_t len)
{
    uint8_t       *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    for (size_t i = 0; i < len; i++) {
        d[i] = s[i];
    }
}

static uint64_t align_up_u64(uint64_t val, uint64_t align)
{
    if (align <= 1ULL) {
        return val;
    }
    uint64_t mask = align - 1ULL;
    if (val > UINT64_MAX - mask) {
        return UINT64_MAX;
    }
    return (val + mask) & ~mask;
}

static uint32_t align_up_u32(uint32_t val, uint32_t align)
{
    if (align <= 1u) {
        return val;
    }
    uint32_t mask = align - 1u;
    if (val > UINT32_MAX - mask) {
        return UINT32_MAX;
    }
    return (val + mask) & ~mask;
}

static int is_power_of_two_u64(uint64_t v)
{
    return (v != 0ULL) && ((v & (v - 1ULL)) == 0ULL);
}

static uint64_t max_addr_for_bits(uint8_t bits)
{
    if (bits == 0u || bits >= 64u) {
        return UINT64_MAX;
    }
    return (1ULL << bits) - 1ULL;
}

/* -------------------------------------------------------------------------
 * 'AUCT' PCIe / IOMMU / ReBAR Policy Extraction
 * ------------------------------------------------------------------------- */

void apple_usb4_pcie_policy_init_defaults(
    uint32_t               chip_id,
    AURA_USB4_PCIE_POLICY *out_policy
)
{
    if (!out_policy) {
        return;
    }
    zero_bytes(out_policy, sizeof(*out_policy));
    out_policy->Version            = AURA_USB4_PCIE_POLICY_VERSION;
    out_policy->IommuMode          = AURA_USB4_IOMMU_IDENTITY;
    out_policy->ResizableBarEnable = 1u;
    out_policy->DramBase           = 0x0000010000000000ULL;
    out_policy->DramSize           = 0ULL;

    if (chip_id == 0x8142u) {
        /* Live J813 T8142 ADT apciec0 & apciec1 aperture defaults (8 GiB 64-bit BAR window each). */
        out_policy->Ports[0].EcamBase   = 0x0000001C50000000ULL;
        out_policy->Ports[0].EcamSize   = 0x0000000010000000ULL;
        out_policy->Ports[0].Mmio64Base = 0x0000000800000000ULL;
        out_policy->Ports[0].Mmio64Size = 0x0000000200000000ULL;
        out_policy->Ports[0].Mmio32Base = 0x0000000A00100000ULL;
        out_policy->Ports[0].Mmio32Size = 0x000000003FF00000ULL;
        out_policy->Ports[0].Pref32Base = 0x0000000A40000000ULL;
        out_policy->Ports[0].Pref32Size = 0x0000000040000000ULL;

        out_policy->Ports[1].EcamBase   = 0x0000001C60000000ULL;
        out_policy->Ports[1].EcamSize   = 0x0000000010000000ULL;
        out_policy->Ports[1].Mmio64Base = 0x0000000C00000000ULL;
        out_policy->Ports[1].Mmio64Size = 0x0000000200000000ULL;
        out_policy->Ports[1].Mmio32Base = 0x0000000E00100000ULL;
        out_policy->Ports[1].Mmio32Size = 0x000000003FF00000ULL;
        out_policy->Ports[1].Pref32Base = 0x0000000E40000000ULL;
        out_policy->Ports[1].Pref32Size = 0x0000000040000000ULL;
    }
}

int apple_usb4_extract_pcie_policy(
    const uint8_t         *handoff,
    uint32_t               handoff_len,
    uint32_t               chip_id,
    AURA_USB4_PCIE_POLICY *out_policy,
    uint8_t               *out_from_handoff
)
{
    if (!out_policy) {
        return USB4_PCIE_ERR_INVALID_PARAM;
    }
    if (out_from_handoff) {
        *out_from_handoff = 0u;
    }

    apple_usb4_pcie_policy_init_defaults(chip_id, out_policy);

    if (!handoff || handoff_len < sizeof(AURA_USBC_HANDOFF_HEADER)) {
        return USB4_PCIE_OK;
    }

    AURA_USBC_HANDOFF_HEADER hdr;
    copy_bytes(&hdr, handoff, sizeof(hdr));
    if (hdr.Magic != AURA_USBC_HANDOFF_MAGIC || hdr.Version != AURA_USBC_HANDOFF_VERSION) {
        return USB4_PCIE_OK;
    }
    if (hdr.UsedBytes < sizeof(AURA_USBC_HANDOFF_HEADER) || hdr.UsedBytes > handoff_len) {
        return USB4_PCIE_OK;
    }

    uint64_t sec_bytes = (uint64_t)hdr.SectionCount * (uint64_t)sizeof(AURA_USBC_HANDOFF_SECTION);
    if (sec_bytes > (uint64_t)hdr.UsedBytes - (uint64_t)sizeof(AURA_USBC_HANDOFF_HEADER)) {
        return USB4_PCIE_OK;
    }

    for (uint32_t i = 0; i < hdr.SectionCount; i++) {
        AURA_USBC_HANDOFF_SECTION sec;
        size_t sec_off = sizeof(AURA_USBC_HANDOFF_HEADER) +
                         (size_t)i * sizeof(AURA_USBC_HANDOFF_SECTION);
        copy_bytes(&sec, handoff + sec_off, sizeof(sec));

        if (sec.SectionId != AURA_USBC_SEC_PCIE_POLICY || sec.PortIndex != 0u) {
            continue;
        }
        if (sec.DataSize < sizeof(AURA_USB4_PCIE_POLICY)) {
            continue;
        }
        if (sec.DataOffset > hdr.UsedBytes ||
            sec.DataSize > hdr.UsedBytes - sec.DataOffset) {
            continue;
        }

        AURA_USB4_PCIE_POLICY cand;
        copy_bytes(&cand, handoff + sec.DataOffset, sizeof(cand));
        if (cand.Version != AURA_USB4_PCIE_POLICY_VERSION) {
            continue;
        }
        if (cand.IommuMode >= AURA_USB4_IOMMU_COUNT || cand.ResizableBarEnable > 1u) {
            continue;
        }

        *out_policy = cand;
        if (out_from_handoff) {
            *out_from_handoff = 1u;
        }
        return USB4_PCIE_OK;
    }

    return USB4_PCIE_OK;
}

/* -------------------------------------------------------------------------
 * Apple DART v2.x (dart,t8110 / T8142) Page Table Construction & Walk
 * ------------------------------------------------------------------------- */

static uint64_t encode_dart2_table_pte(uint64_t table_pa)
{
    return ((table_pa >> USB4_DART2_PTE_ADDR_SHIFT) & USB4_DART2_PTE_ADDR_MASK) |
           USB4_DART2_PTE_VALID;
}

static uint64_t encode_dart2_leaf_pte(uint64_t page_pa)
{
    return ((page_pa >> USB4_DART2_PTE_ADDR_SHIFT) & USB4_DART2_PTE_ADDR_MASK) |
           USB4_DART2_PTE_SUBPAGE_ALL | USB4_DART2_PTE_VALID;
}

static uint64_t decode_dart2_pte_pa(uint64_t pte)
{
    return (pte & USB4_DART2_PTE_ADDR_MASK) << USB4_DART2_PTE_ADDR_SHIFT;
}

static int validate_table_pa(uint64_t pa, uint8_t pa_width)
{
    if (pa == 0ULL || (pa & USB4_DART_APCIEC_PAGE_MASK) != 0ULL) {
        return 0;
    }
    uint8_t eff_pa_width = (pa_width == 0u || pa_width > 42u) ? 42u : pa_width;
    if (pa > max_addr_for_bits(eff_pa_width)) {
        return 0;
    }
    return 1;
}

uint32_t apple_usb4_dart_calc_identity_table_count(
    uint64_t dram_base,
    uint64_t dram_size,
    uint8_t  four_level
)
{
    if (dram_size == 0ULL || dram_base > UINT64_MAX - dram_size) {
        return 0u;
    }
    const uint64_t leaf_span = (uint64_t)USB4_DART_APCIEC_PTES_PER_TABLE * USB4_DART_APCIEC_PAGE_SIZE; /* 32 MiB */
    const uint64_t mid_span  = leaf_span * (uint64_t)USB4_DART_APCIEC_PTES_PER_TABLE;                  /* 64 GiB */

    uint64_t first_leaf = dram_base / leaf_span;
    uint64_t last_leaf  = (dram_base + dram_size - 1ULL) / leaf_span;
    uint64_t leaf_cnt   = (last_leaf - first_leaf) + 1ULL;

    uint64_t total = leaf_cnt + 1ULL; /* Leaf tables + root table */
    if (four_level) {
        uint64_t first_mid = dram_base / mid_span;
        uint64_t last_mid  = (dram_base + dram_size - 1ULL) / mid_span;
        uint64_t mid_cnt   = (last_mid - first_mid) + 1ULL;
        total += mid_cnt;
    }
    if (total > UINT32_MAX) {
        return 0u;
    }
    return (uint32_t)total;
}

int apple_usb4_dart_init_strict_domain(
    const APPLE_USB4_DART_TABLE_OPS *ops,
    void                            *ops_ctx,
    uint8_t                          four_level,
    uint8_t                          pa_width,
    uint8_t                          va_width,
    APPLE_USB4_DART_DOMAIN          *out_domain
)
{
    if (!ops || !ops->alloc_table || !ops->pa_to_va || !out_domain) {
        return USB4_PCIE_ERR_INVALID_PARAM;
    }
    zero_bytes(out_domain, sizeof(*out_domain));

    uint8_t eff_pa = (pa_width == 0u || pa_width > 42u) ? 42u : pa_width;
    uint8_t eff_va = (va_width == 0u) ? (four_level ? 42u : 36u) : va_width;

    uint64_t *root_va = NULL;
    uint64_t  root_pa = 0ULL;
    if (ops->alloc_table(ops_ctx, &root_va, &root_pa) != 0 || !root_va) {
        return USB4_PCIE_ERR_NO_MEMORY;
    }
    if (!validate_table_pa(root_pa, eff_pa)) {
        return USB4_PCIE_ERR_RANGE_UNSUPPORTED;
    }

    zero_bytes(root_va, (size_t)USB4_DART_APCIEC_PAGE_SIZE);
    if (ops->flush_cache) {
        ops->flush_cache(ops_ctx, root_va, (size_t)USB4_DART_APCIEC_PAGE_SIZE);
    }

    out_domain->RootVa          = root_va;
    out_domain->RootPa          = root_pa;
    out_domain->FourLevel       = four_level ? 1u : 0u;
    out_domain->PaWidth         = eff_pa;
    out_domain->VaWidth         = eff_va;
    out_domain->TablesAllocated = 1u;
    out_domain->MappedPages     = 0ULL;
    return USB4_PCIE_OK;
}

int apple_usb4_dart_map_range(
    const APPLE_USB4_DART_TABLE_OPS *ops,
    void                            *ops_ctx,
    APPLE_USB4_DART_DOMAIN          *domain,
    uint64_t                         iova,
    uint64_t                         phys_addr,
    uint64_t                         size
)
{
    if (!ops || !ops->alloc_table || !ops->pa_to_va || !domain || !domain->RootVa) {
        return USB4_PCIE_ERR_INVALID_PARAM;
    }
    if (size == 0ULL ||
        (iova & USB4_DART_APCIEC_PAGE_MASK) != 0ULL ||
        (phys_addr & USB4_DART_APCIEC_PAGE_MASK) != 0ULL ||
        (size & USB4_DART_APCIEC_PAGE_MASK) != 0ULL) {
        return USB4_PCIE_ERR_INVALID_PARAM;
    }
    if (iova > UINT64_MAX - size || phys_addr > UINT64_MAX - size) {
        return USB4_PCIE_ERR_RANGE_UNSUPPORTED;
    }

    uint64_t max_va = max_addr_for_bits(domain->FourLevel ? domain->VaWidth : 36u);
    uint64_t max_pa = max_addr_for_bits(domain->PaWidth);
    if ((iova + size - 1ULL) > max_va || (phys_addr + size - 1ULL) > max_pa) {
        return USB4_PCIE_ERR_RANGE_UNSUPPORTED;
    }

    uint64_t cur_va = iova;
    uint64_t cur_pa = phys_addr;
    uint64_t end_va = iova + size;

    while (cur_va < end_va) {
        uint64_t *l1_va = domain->RootVa;
        if (domain->FourLevel) {
            uint32_t idx0 = (uint32_t)((cur_va >> 36) & USB4_DART_APCIEC_LEVEL_MASK);
            if ((domain->RootVa[idx0] & USB4_DART2_PTE_VALID) == 0ULL) {
                uint64_t *new_va = NULL;
                uint64_t  new_pa = 0ULL;
                if (ops->alloc_table(ops_ctx, &new_va, &new_pa) != 0 || !new_va) {
                    return USB4_PCIE_ERR_NO_MEMORY;
                }
                if (!validate_table_pa(new_pa, domain->PaWidth)) {
                    return USB4_PCIE_ERR_RANGE_UNSUPPORTED;
                }
                zero_bytes(new_va, (size_t)USB4_DART_APCIEC_PAGE_SIZE);
                if (ops->flush_cache) {
                    ops->flush_cache(ops_ctx, new_va, (size_t)USB4_DART_APCIEC_PAGE_SIZE);
                }
                domain->RootVa[idx0] = encode_dart2_table_pte(new_pa);
                if (ops->flush_cache) {
                    ops->flush_cache(ops_ctx, &domain->RootVa[idx0], sizeof(uint64_t));
                }
                domain->TablesAllocated++;
                l1_va = new_va;
            } else {
                l1_va = ops->pa_to_va(ops_ctx, decode_dart2_pte_pa(domain->RootVa[idx0]));
                if (!l1_va) {
                    return USB4_PCIE_ERR_INVALID_PARAM;
                }
            }
        }

        uint32_t idx1 = (uint32_t)((cur_va >> 25) & USB4_DART_APCIEC_LEVEL_MASK);
        uint64_t *l2_va = NULL;
        if ((l1_va[idx1] & USB4_DART2_PTE_VALID) == 0ULL) {
            uint64_t *new_va = NULL;
            uint64_t  new_pa = 0ULL;
            if (ops->alloc_table(ops_ctx, &new_va, &new_pa) != 0 || !new_va) {
                return USB4_PCIE_ERR_NO_MEMORY;
            }
            if (!validate_table_pa(new_pa, domain->PaWidth)) {
                return USB4_PCIE_ERR_RANGE_UNSUPPORTED;
            }
            zero_bytes(new_va, (size_t)USB4_DART_APCIEC_PAGE_SIZE);
            l1_va[idx1] = encode_dart2_table_pte(new_pa);
            if (ops->flush_cache) {
                ops->flush_cache(ops_ctx, &l1_va[idx1], sizeof(uint64_t));
            }
            domain->TablesAllocated++;
            l2_va = new_va;
        } else {
            l2_va = ops->pa_to_va(ops_ctx, decode_dart2_pte_pa(l1_va[idx1]));
            if (!l2_va) {
                return USB4_PCIE_ERR_INVALID_PARAM;
            }
        }

        uint32_t idx2_start = (uint32_t)((cur_va >> 14) & USB4_DART_APCIEC_LEVEL_MASK);
        uint32_t idx2 = idx2_start;
        for (; idx2 < USB4_DART_APCIEC_PTES_PER_TABLE && cur_va < end_va;
             idx2++, cur_va += USB4_DART_APCIEC_PAGE_SIZE, cur_pa += USB4_DART_APCIEC_PAGE_SIZE) {
            if ((l2_va[idx2] & USB4_DART2_PTE_VALID) == 0ULL) {
                domain->MappedPages++;
            }
            l2_va[idx2] = encode_dart2_leaf_pte(cur_pa);
        }
        if (ops->flush_cache) {
            ops->flush_cache(ops_ctx, &l2_va[idx2_start],
                             (size_t)(idx2 - idx2_start) * sizeof(uint64_t));
        }
    }

    return USB4_PCIE_OK;
}

int apple_usb4_dart_unmap_range(
    const APPLE_USB4_DART_TABLE_OPS *ops,
    void                            *ops_ctx,
    APPLE_USB4_DART_DOMAIN          *domain,
    uint64_t                         iova,
    uint64_t                         size
)
{
    if (!ops || !ops->pa_to_va || !domain || !domain->RootVa) {
        return USB4_PCIE_ERR_INVALID_PARAM;
    }
    if (size == 0ULL ||
        (iova & USB4_DART_APCIEC_PAGE_MASK) != 0ULL ||
        (size & USB4_DART_APCIEC_PAGE_MASK) != 0ULL ||
        iova > UINT64_MAX - size) {
        return USB4_PCIE_ERR_INVALID_PARAM;
    }

    uint64_t cur_va = iova;
    uint64_t end_va = iova + size;

    while (cur_va < end_va) {
        uint64_t *l1_va = domain->RootVa;
        if (domain->FourLevel) {
            uint32_t idx0 = (uint32_t)((cur_va >> 36) & USB4_DART_APCIEC_LEVEL_MASK);
            if ((domain->RootVa[idx0] & USB4_DART2_PTE_VALID) == 0ULL) {
                uint64_t next = ((cur_va >> 36) + 1ULL) << 36;
                cur_va = (next > cur_va && next < end_va) ? next : end_va;
                continue;
            }
            l1_va = ops->pa_to_va(ops_ctx, decode_dart2_pte_pa(domain->RootVa[idx0]));
            if (!l1_va) {
                return USB4_PCIE_ERR_INVALID_PARAM;
            }
        }

        uint32_t idx1 = (uint32_t)((cur_va >> 25) & USB4_DART_APCIEC_LEVEL_MASK);
        if ((l1_va[idx1] & USB4_DART2_PTE_VALID) == 0ULL) {
            uint64_t next = ((cur_va >> 25) + 1ULL) << 25;
            cur_va = (next > cur_va && next < end_va) ? next : end_va;
            continue;
        }
        uint64_t *l2_va = ops->pa_to_va(ops_ctx, decode_dart2_pte_pa(l1_va[idx1]));
        if (!l2_va) {
            return USB4_PCIE_ERR_INVALID_PARAM;
        }

        uint32_t idx2_start = (uint32_t)((cur_va >> 14) & USB4_DART_APCIEC_LEVEL_MASK);
        uint32_t idx2 = idx2_start;
        for (; idx2 < USB4_DART_APCIEC_PTES_PER_TABLE && cur_va < end_va;
             idx2++, cur_va += USB4_DART_APCIEC_PAGE_SIZE) {
            if ((l2_va[idx2] & USB4_DART2_PTE_VALID) != 0ULL) {
                l2_va[idx2] = 0ULL;
                if (domain->MappedPages > 0ULL) {
                    domain->MappedPages--;
                }
            }
        }
        if (ops->flush_cache) {
            ops->flush_cache(ops_ctx, &l2_va[idx2_start],
                             (size_t)(idx2 - idx2_start) * sizeof(uint64_t));
        }
    }

    return USB4_PCIE_OK;
}

int apple_usb4_dart_build_identity_domain(
    const APPLE_USB4_DART_TABLE_OPS *ops,
    void                            *ops_ctx,
    uint64_t                         dram_base,
    uint64_t                         dram_size,
    uint8_t                          pa_width,
    uint8_t                          va_width,
    APPLE_USB4_DART_DOMAIN          *out_domain
)
{
    if (!ops || !out_domain || dram_base == 0ULL || dram_size == 0ULL) {
        return USB4_PCIE_ERR_INVALID_PARAM;
    }
    if ((dram_base & USB4_DART_APCIEC_PAGE_MASK) != 0ULL ||
        (dram_size & USB4_DART_APCIEC_PAGE_MASK) != 0ULL ||
        dram_base > UINT64_MAX - dram_size) {
        return USB4_PCIE_ERR_INVALID_PARAM;
    }

    uint8_t eff_pa = (pa_width == 0u || pa_width > 42u) ? 42u : pa_width;
    uint8_t eff_va = (va_width == 0u) ? 42u : va_width;
    uint8_t four_level = (eff_va > 36u || (dram_base + dram_size) > (1ULL << 36)) ? 1u : 0u;
    if (four_level && eff_va <= 36u) {
        return USB4_PCIE_ERR_RANGE_UNSUPPORTED;
    }

    int rc = apple_usb4_dart_init_strict_domain(ops, ops_ctx, four_level, eff_pa, eff_va, out_domain);
    if (rc != USB4_PCIE_OK) {
        return rc;
    }

    rc = apple_usb4_dart_map_range(ops, ops_ctx, out_domain, dram_base, dram_base, dram_size);
    if (rc != USB4_PCIE_OK) {
        zero_bytes(out_domain, sizeof(*out_domain));
        return rc;
    }

    return USB4_PCIE_OK;
}

int apple_usb4_dart_translate_iova(
    const APPLE_USB4_DART_TABLE_OPS *ops,
    void                            *ops_ctx,
    const APPLE_USB4_DART_DOMAIN    *domain,
    uint64_t                         iova,
    uint64_t                        *out_pa
)
{
    if (!ops || !ops->pa_to_va || !domain || !domain->RootVa || !out_pa) {
        return USB4_PCIE_ERR_INVALID_PARAM;
    }
    *out_pa = 0ULL;

    uint64_t max_va = max_addr_for_bits(domain->FourLevel ? domain->VaWidth : 36u);
    if (iova > max_va) {
        return USB4_PCIE_ERR_UNMAPPED;
    }

    const uint64_t *l1_va = domain->RootVa;
    if (domain->FourLevel) {
        uint32_t idx0 = (uint32_t)((iova >> 36) & USB4_DART_APCIEC_LEVEL_MASK);
        uint64_t pte0 = domain->RootVa[idx0];
        if ((pte0 & USB4_DART2_PTE_VALID) == 0ULL) {
            return USB4_PCIE_ERR_UNMAPPED;
        }
        l1_va = ops->pa_to_va(ops_ctx, decode_dart2_pte_pa(pte0));
        if (!l1_va) {
            return USB4_PCIE_ERR_UNMAPPED;
        }
    }

    uint32_t idx1 = (uint32_t)((iova >> 25) & USB4_DART_APCIEC_LEVEL_MASK);
    uint64_t pte1 = l1_va[idx1];
    if ((pte1 & USB4_DART2_PTE_VALID) == 0ULL) {
        return USB4_PCIE_ERR_UNMAPPED;
    }

    const uint64_t *l2_va = ops->pa_to_va(ops_ctx, decode_dart2_pte_pa(pte1));
    if (!l2_va) {
        return USB4_PCIE_ERR_UNMAPPED;
    }

    uint32_t idx2 = (uint32_t)((iova >> 14) & USB4_DART_APCIEC_LEVEL_MASK);
    uint64_t leaf = l2_va[idx2];
    if ((leaf & USB4_DART2_PTE_VALID) == 0ULL) {
        return USB4_PCIE_ERR_UNMAPPED;
    }

    /* Check subpage window [start_word, end_word] (each word = 4 bytes inside 16 KiB page). */
    uint32_t sub_start = (uint32_t)((leaf >> 52) & 0xFFFu);
    uint32_t sub_end   = (uint32_t)((leaf >> 40) & 0xFFFu);
    uint32_t off_word  = (uint32_t)((iova & USB4_DART_APCIEC_PAGE_MASK) >> 2);
    if (off_word < sub_start || off_word > sub_end) {
        return USB4_PCIE_ERR_UNMAPPED;
    }

    *out_pa = decode_dart2_pte_pa(leaf) | (iova & USB4_DART_APCIEC_PAGE_MASK);
    return USB4_PCIE_OK;
}

/* -------------------------------------------------------------------------
 * dart-apciec Hardware Programming (Identity / Strict / Bypass / Disabled)
 * ------------------------------------------------------------------------- */

int apple_usb4_dart_apciec_flush_tlb(
    const APPLE_USB4_MMIO_OPS *mmio,
    void                      *mmio_ctx,
    uint32_t                   dart_len,
    uint8_t                    ver_maj,
    uint8_t                    ver_min
)
{
    if (!mmio || !mmio->read32 || !mmio->write32 || dart_len < 0x100u) {
        return USB4_PCIE_ERR_INVALID_PARAM;
    }
    int is_v22 = (ver_maj > 2u || (ver_maj == 2u && ver_min >= 2u)) ? 1 : 0;
    uint32_t params2 = mmio->read32(mmio_ctx, USB4_DART_REG_PARAMS2);
    if (is_v22 && (params2 & USB4_DART_REG_PARAMS2_CTC) != 0u &&
        dart_len >= USB4_DART_REG_CTC_FLUSH + 4u) {
        mmio->write32(mmio_ctx, USB4_DART_REG_CTC_FLUSH, 1u);
    }

    uint32_t cmd = is_v22
        ? (USB4_DART_REG_TLB_CMD_V2 | USB4_DART_REG_TLB_CMD_STT | USB4_DART_REG_TLB_CMD_FLUSH_ALL)
        : USB4_DART_REG_TLB_CMD_FLUSH_ALL;
    mmio->write32(mmio_ctx, USB4_DART_REG_TLB_CMD, cmd);

    uint32_t spins;
    for (spins = 0; spins < 50000u; spins++) {
        if ((mmio->read32(mmio_ctx, USB4_DART_REG_TLB_CMD) & USB4_DART_REG_TLB_CMD_BUSY) == 0u) {
            break;
        }
    }
    if ((mmio->read32(mmio_ctx, USB4_DART_REG_TLB_CMD) & USB4_DART_REG_TLB_CMD_BUSY) != 0u) {
        return USB4_PCIE_ERR_HW_TIMEOUT;
    }

    if (is_v22 && dart_len >= USB4_DART_REG_TLB_BUSY2 + 4u) {
        for (spins = 0; spins < 50000u; spins++) {
            if ((mmio->read32(mmio_ctx, USB4_DART_REG_TLB_BUSY2) & 1u) == 0u) {
                break;
            }
        }
        if ((mmio->read32(mmio_ctx, USB4_DART_REG_TLB_BUSY2) & 1u) != 0u) {
            return USB4_PCIE_ERR_HW_TIMEOUT;
        }
    }

    return USB4_PCIE_OK;
}

static int probe_dart_bypass_support(
    const APPLE_USB4_MMIO_OPS *mmio,
    void                      *mmio_ctx,
    uint32_t                   dart_len
)
{
    if (dart_len < USB4_DART_REG_TCR(0u) + 4u) {
        return 0;
    }
    const uint32_t bypass_val = USB4_DART_REG_TCR_BYPASS_DART | USB4_DART_REG_TCR_BYPASS_DAPF;
    uint32_t orig = mmio->read32(mmio_ctx, USB4_DART_REG_TCR(0u));
    mmio->write32(mmio_ctx, USB4_DART_REG_TCR(0u), bypass_val);
    uint32_t rb = mmio->read32(mmio_ctx, USB4_DART_REG_TCR(0u));
    mmio->write32(mmio_ctx, USB4_DART_REG_TCR(0u), orig);
    return (rb == bypass_val) ? 1 : 0;
}

int apple_usb4_dart_apciec_configure(
    const APPLE_USB4_MMIO_OPS    *mmio,
    void                         *mmio_ctx,
    uint32_t                      dart_len,
    uint8_t                       requested_mode,
    const APPLE_USB4_DART_DOMAIN *identity_domain,
    const APPLE_USB4_DART_DOMAIN *strict_domain,
    APPLE_USB4_DART_APCIEC_STATE *out_state
)
{
    if (!mmio || !mmio->read32 || !mmio->write32 || !out_state || dart_len < 0x1800u) {
        return USB4_PCIE_ERR_INVALID_PARAM;
    }
    if (requested_mode >= AURA_USB4_IOMMU_COUNT) {
        requested_mode = AURA_USB4_IOMMU_IDENTITY;
    }

    zero_bytes(out_state, sizeof(*out_state));
    out_state->RequestedMode = requested_mode;

    uint32_t p3       = mmio->read32(mmio_ctx, USB4_DART_REG_PARAMS3);
    uint32_t p4       = mmio->read32(mmio_ctx, USB4_DART_REG_PARAMS4);
    uint8_t  ver_maj  = (uint8_t)((p3 >> 8) & 0xFFu);
    uint8_t  ver_min  = (uint8_t)(p3 & 0xFFu);
    uint32_t va_width = (p3 >> 16) & 0x3Fu;
    uint32_t pa_width = (p3 >> 24) & 0x3Fu;
    uint32_t num_sids = p4 & 0x1FFu;

    if (va_width == 0u) {
        va_width = 42u;
    }
    if (pa_width == 0u) {
        pa_width = 42u;
    }
    if (num_sids == 0u) {
        num_sids = 16u;
    }
    if (num_sids > USB4_DART_APCIEC_MAX_SIDS) {
        num_sids = USB4_DART_APCIEC_MAX_SIDS;
    }
    while (num_sids > 0u && (USB4_DART_REG_TTBR(num_sids - 1u) + 4u) > dart_len) {
        num_sids--;
    }
    if (num_sids == 0u) {
        return USB4_PCIE_ERR_INVALID_PARAM;
    }

    uint8_t is_v24 = ((ver_maj > 2u || (ver_maj == 2u && ver_min >= 4u)) &&
                      dart_len >= USB4_DART_REG_V24_MIN_LEN) ? 1u : 0u;
    uint32_t sid_words = (num_sids + 31u) / 32u;

    out_state->VerMaj   = ver_maj;
    out_state->VerMin   = ver_min;
    out_state->IsV24    = is_v24;
    out_state->VaWidth  = va_width;
    out_state->PaWidth  = pa_width;
    out_state->NumSids  = num_sids;

    /* Unprotect TTBR/TCR and quiesce all streams before touching tables or TCRs. */
    mmio->write32(mmio_ctx, USB4_DART_REG_UNPROTECT, 1u);
    for (uint32_t w = 0; w < sid_words; w++) {
        mmio->write32(mmio_ctx, USB4_DART_REG_DISABLE_STREAMS(w), 0xFFFFFFFFu);
    }

    /* Mode 3: DISABLED — block all Thunderbolt PCIe DMA completely. */
    if (requested_mode == AURA_USB4_IOMMU_DISABLED) {
        for (uint32_t sid = 0; sid < num_sids; sid++) {
            mmio->write32(mmio_ctx, USB4_DART_REG_TTBR(sid), 0u);
            mmio->write32(mmio_ctx, USB4_DART_REG_TCR(sid), 0u);
        }
        (void)apple_usb4_dart_apciec_flush_tlb(mmio, mmio_ctx, dart_len, ver_maj, ver_min);
        out_state->ActiveMode = AURA_USB4_IOMMU_DISABLED;
        out_state->Active     = 0u;
        return USB4_PCIE_OK;
    }

    /* Resolve effective mode: probe hardware bypass readback when BYPASS is requested. */
    uint8_t eff_mode = requested_mode;
    if (requested_mode == AURA_USB4_IOMMU_BYPASS) {
        if (!probe_dart_bypass_support(mmio, mmio_ctx, dart_len)) {
            eff_mode = AURA_USB4_IOMMU_IDENTITY;
            out_state->BypassFallback = 1u;
        }
    }

    uint32_t ttbr_val = 0u;
    uint32_t tcr_val  = 0u;
    uint64_t mapped_pages = 0ULL;

    if (eff_mode == AURA_USB4_IOMMU_BYPASS) {
        ttbr_val = 0u;
        tcr_val  = USB4_DART_REG_TCR_BYPASS_DART | USB4_DART_REG_TCR_BYPASS_DAPF;
        out_state->FourLevel = 0u;
    } else {
        const APPLE_USB4_DART_DOMAIN *dom =
            (eff_mode == AURA_USB4_IOMMU_STRICT) ? strict_domain : identity_domain;
        if (!dom || dom->RootPa == 0ULL ||
            (eff_mode == AURA_USB4_IOMMU_IDENTITY && dom->MappedPages == 0ULL)) {
            /* Fail closed: leave streams disabled and TCR/TTBR zeroed. */
            for (uint32_t sid = 0; sid < num_sids; sid++) {
                mmio->write32(mmio_ctx, USB4_DART_REG_TTBR(sid), 0u);
                mmio->write32(mmio_ctx, USB4_DART_REG_TCR(sid), 0u);
            }
            out_state->ActiveMode = AURA_USB4_IOMMU_DISABLED;
            out_state->Active     = 0u;
            return USB4_PCIE_ERR_RANGE_UNSUPPORTED;
        }
        if (!validate_table_pa(dom->RootPa, (uint8_t)pa_width)) {
            out_state->ActiveMode = AURA_USB4_IOMMU_DISABLED;
            out_state->Active     = 0u;
            return USB4_PCIE_ERR_RANGE_UNSUPPORTED;
        }

        ttbr_val = (uint32_t)(((dom->RootPa >> 14) << 2) | USB4_DART_REG_TTBR_VALID);
        tcr_val  = USB4_DART_REG_TCR_TRANSLATE |
                   (dom->FourLevel ? USB4_DART_REG_TCR_FOUR_LEVEL : 0u);
        out_state->FourLevel = dom->FourLevel;
        mapped_pages         = dom->MappedPages;
    }

    uint32_t mask_lo = 0u;
    uint32_t mask_hi = 0u;
    for (uint32_t sid = 0; sid < num_sids; sid++) {
        mmio->write32(mmio_ctx, USB4_DART_REG_TTBR(sid), ttbr_val);
        mmio->write32(mmio_ctx, USB4_DART_REG_TCR(sid), tcr_val);
        if (sid < 32u) {
            mask_lo |= (1u << sid);
        } else if (sid < 64u) {
            mask_hi |= (1u << (sid - 32u));
        }
    }

    if (mask_lo != 0u) {
        mmio->write32(mmio_ctx, USB4_DART_REG_ENABLE_STREAMS(0u), mask_lo);
    }
    if (mask_hi != 0u && sid_words > 1u) {
        mmio->write32(mmio_ctx, USB4_DART_REG_ENABLE_STREAMS(1u), mask_hi);
    }

    int flush_rc = apple_usb4_dart_apciec_flush_tlb(mmio, mmio_ctx, dart_len, ver_maj, ver_min);
    if (flush_rc != USB4_PCIE_OK) {
        return flush_rc;
    }

    /* Clear any stale error status; keep polled (IRQs masked) to match AppleUsb4 architecture. */
    if (is_v24) {
        mmio->write32(mmio_ctx, USB4_DART_REG_V24_ERR_IRQ_ENABLE, 0u);
        mmio->write32(mmio_ctx, USB4_DART_REG_V24_ERR_IRQ_STATUS, 0xFFFFFFFFu);
    } else {
        uint32_t err0 = mmio->read32(mmio_ctx, USB4_DART_REG_T8110_ERROR);
        if ((err0 & USB4_DART_REG_T8110_ERROR_FLAG) != 0u) {
            mmio->write32(mmio_ctx, USB4_DART_REG_T8110_ERROR, err0);
        }
    }

    out_state->ActiveMode = eff_mode;
    out_state->Active     = 1u;
    out_state->TtbrVal    = ttbr_val;
    out_state->TcrVal     = tcr_val;
    out_state->SidMaskLo  = mask_lo;
    out_state->SidMaskHi  = mask_hi;
    out_state->MappedMiB  = (mapped_pages * USB4_DART_APCIEC_PAGE_SIZE) / (1024ULL * 1024ULL);
    return USB4_PCIE_OK;
}

void apple_usb4_dart_apciec_disable(
    const APPLE_USB4_MMIO_OPS    *mmio,
    void                         *mmio_ctx,
    uint32_t                      dart_len,
    APPLE_USB4_DART_APCIEC_STATE *state
)
{
    if (!mmio || !mmio->read32 || !mmio->write32 || !state || dart_len < 0x1800u) {
        return;
    }
    uint32_t num_sids = state->NumSids;
    if (num_sids == 0u || num_sids > USB4_DART_APCIEC_MAX_SIDS) {
        num_sids = 16u;
    }
    uint32_t sid_words = (num_sids + 31u) / 32u;

    mmio->write32(mmio_ctx, USB4_DART_REG_UNPROTECT, 1u);
    for (uint32_t w = 0; w < sid_words; w++) {
        mmio->write32(mmio_ctx, USB4_DART_REG_DISABLE_STREAMS(w), 0xFFFFFFFFu);
    }
    for (uint32_t sid = 0; sid < num_sids && (USB4_DART_REG_TTBR(sid) + 4u) <= dart_len; sid++) {
        mmio->write32(mmio_ctx, USB4_DART_REG_TTBR(sid), 0u);
        mmio->write32(mmio_ctx, USB4_DART_REG_TCR(sid), 0u);
    }
    (void)apple_usb4_dart_apciec_flush_tlb(mmio, mmio_ctx, dart_len, state->VerMaj, state->VerMin);
    state->Active     = 0u;
    state->ActiveMode = AURA_USB4_IOMMU_DISABLED;
    state->TtbrVal    = 0u;
    state->TcrVal     = 0u;
    state->SidMaskLo  = 0u;
    state->SidMaskHi  = 0u;
}

uint32_t apple_usb4_dart_apciec_poll_faults(
    const APPLE_USB4_MMIO_OPS    *mmio,
    void                         *mmio_ctx,
    uint32_t                      dart_len,
    APPLE_USB4_DART_APCIEC_STATE *state
)
{
    if (!mmio || !mmio->read32 || !mmio->write32 || !state || !state->Active) {
        return 0u;
    }
    if (state->IsV24 && dart_len >= USB4_DART_REG_V24_MIN_LEN) {
        uint32_t st = mmio->read32(mmio_ctx, USB4_DART_REG_V24_ERR_IRQ_STATUS);
        if (st != 0u) {
            mmio->write32(mmio_ctx, USB4_DART_REG_V24_ERR_IRQ_STATUS, st);
            state->FaultCount++;
            return 1u;
        }
    } else if (dart_len >= USB4_DART_REG_T8110_ERR_ADDR_HI + 4u) {
        uint32_t err = mmio->read32(mmio_ctx, USB4_DART_REG_T8110_ERROR);
        if ((err & USB4_DART_REG_T8110_ERROR_FLAG) != 0u) {
            uint32_t lo = mmio->read32(mmio_ctx, USB4_DART_REG_T8110_ERR_ADDR_LO);
            uint32_t hi = mmio->read32(mmio_ctx, USB4_DART_REG_T8110_ERR_ADDR_HI);
            state->LastFaultAddr = ((uint64_t)hi << 32) | (uint64_t)lo;
            mmio->write32(mmio_ctx, USB4_DART_REG_T8110_ERROR, err);
            state->FaultCount++;
            return 1u;
        }
    }
    return 0u;
}

/* -------------------------------------------------------------------------
 * PCIe ECAM eGPU Enumeration, Resizable BAR (Cap 0x0015), & Window Packing
 * ------------------------------------------------------------------------- */

typedef struct _PCIE_BAR_INFO {
    uint8_t   Valid;
    uint8_t   BarIndex;
    uint8_t   Is64;
    uint8_t   Prefetchable;
    uint8_t   IsRebar;
    uint8_t   RebarCode;
    uint16_t  RebarCtrlReg;
    uint64_t  RebarSupportedMask;
    uint64_t  Size;
    uint64_t  AssignedAddr;
} PCIE_BAR_INFO;

typedef struct _PCIE_BRIDGE_INFO {
    uint8_t   Bus;
    uint8_t   Dev;
    uint8_t   Func;
    int8_t    ParentBridge;
    uint8_t   PrimaryBus;
    uint8_t   SecondaryBus;
    uint8_t   SubordinateBus;
    uint8_t   Reserved;
    uint64_t  MinPref64;
    uint64_t  MaxPref64;
    uint32_t  MinMmio32;
    uint32_t  MaxMmio32;
} PCIE_BRIDGE_INFO;

typedef struct _PCIE_ENDPOINT_INFO {
    uint8_t       Bus;
    uint8_t       Dev;
    uint8_t       Func;
    int8_t        ParentBridge;
    uint16_t      VendorId;
    uint16_t      DeviceId;
    uint32_t      ClassCode;
    uint8_t       IsDisplay;
    uint8_t       RebarFound;
    uint8_t       RebarActive;
    uint8_t       RebarPrimaryBar;
    uint32_t      RebarMaxSupportedMiB;
    PCIE_BAR_INFO Bars[6];
} PCIE_ENDPOINT_INFO;

typedef struct _PCIE_PACK_ITEM {
    uint8_t   EpIdx;
    uint8_t   BarSlot;
    uint64_t  Size;
    uint64_t  Addr;
} PCIE_PACK_ITEM;

static uint32_t ecam_off(uint8_t bus, uint8_t dev, uint8_t func, uint16_t reg)
{
    return (((uint32_t)bus & 0xFFu) << 20) |
           (((uint32_t)dev & 0x1Fu) << 15) |
           (((uint32_t)func & 0x07u) << 12) |
           ((uint32_t)reg & 0xFFCu);
}

static uint32_t ecam_read32(
    const APPLE_USB4_MMIO_OPS *ecam,
    void                      *ecam_ctx,
    uint32_t                   ecam_len,
    uint8_t                    bus,
    uint8_t                    dev,
    uint8_t                    func,
    uint16_t                   reg
)
{
    uint32_t off = ecam_off(bus, dev, func, reg);
    if (off + 4u > ecam_len) {
        return 0xFFFFFFFFu;
    }
    return ecam->read32(ecam_ctx, off);
}

static void ecam_write32(
    const APPLE_USB4_MMIO_OPS *ecam,
    void                      *ecam_ctx,
    uint32_t                   ecam_len,
    uint8_t                    bus,
    uint8_t                    dev,
    uint8_t                    func,
    uint16_t                   reg,
    uint32_t                   val
)
{
    uint32_t off = ecam_off(bus, dev, func, reg);
    if (off + 4u <= ecam_len) {
        ecam->write32(ecam_ctx, off, val);
    }
}

static uint64_t probe_single_bar_size(
    const APPLE_USB4_MMIO_OPS *ecam,
    void                      *ecam_ctx,
    uint32_t                   ecam_len,
    uint8_t                    bus,
    uint8_t                    dev,
    uint8_t                    func,
    uint8_t                    bar_idx,
    uint8_t                   *out_is64,
    uint8_t                   *out_pref
)
{
    uint16_t reg = (uint16_t)(USB4_PCI_REG_BAR0 + 4u * bar_idx);
    uint32_t orig_lo = ecam_read32(ecam, ecam_ctx, ecam_len, bus, dev, func, reg);

    /* Ignore I/O BARs (bit 0 == 1). */
    if ((orig_lo & 1u) != 0u) {
        if (out_is64) *out_is64 = 0u;
        if (out_pref) *out_pref = 0u;
        return 0ULL;
    }

    uint8_t mem_type = (uint8_t)((orig_lo >> 1) & 3u);
    uint8_t is64     = (mem_type == 2u && bar_idx + 1u < 6u) ? 1u : 0u;
    uint8_t pref     = (uint8_t)((orig_lo >> 3) & 1u);
    if (out_is64) *out_is64 = is64;
    if (out_pref) *out_pref = pref;

    if (is64) {
        uint32_t orig_hi = ecam_read32(ecam, ecam_ctx, ecam_len, bus, dev, func, (uint16_t)(reg + 4u));
        ecam_write32(ecam, ecam_ctx, ecam_len, bus, dev, func, reg, 0xFFFFFFFFu);
        ecam_write32(ecam, ecam_ctx, ecam_len, bus, dev, func, (uint16_t)(reg + 4u), 0xFFFFFFFFu);
        uint32_t mask_lo = ecam_read32(ecam, ecam_ctx, ecam_len, bus, dev, func, reg);
        uint32_t mask_hi = ecam_read32(ecam, ecam_ctx, ecam_len, bus, dev, func, (uint16_t)(reg + 4u));
        ecam_write32(ecam, ecam_ctx, ecam_len, bus, dev, func, reg, orig_lo);
        ecam_write32(ecam, ecam_ctx, ecam_len, bus, dev, func, (uint16_t)(reg + 4u), orig_hi);

        uint64_t mask = ((uint64_t)mask_hi << 32) | (uint64_t)(mask_lo & ~0xFu);
        if (mask == 0ULL || mask == ~0xFULL) {
            return 0ULL;
        }
        uint64_t sz = (~mask) + 1ULL;
        return (sz >= 16ULL && is_power_of_two_u64(sz)) ? sz : 0ULL;
    }

    ecam_write32(ecam, ecam_ctx, ecam_len, bus, dev, func, reg, 0xFFFFFFFFu);
    uint32_t mask_lo = ecam_read32(ecam, ecam_ctx, ecam_len, bus, dev, func, reg);
    ecam_write32(ecam, ecam_ctx, ecam_len, bus, dev, func, reg, orig_lo);

    uint32_t mask32 = mask_lo & ~0xFu;
    if (mask32 == 0u || mask32 == 0xFFFFFFF0u) {
        return 0ULL;
    }
    uint64_t sz = (uint64_t)((~mask32) + 1u);
    return (sz >= 16ULL && is_power_of_two_u64(sz)) ? sz : 0ULL;
}

static void scan_endpoint_rebar_cap(
    const APPLE_USB4_MMIO_OPS *ecam,
    void                      *ecam_ctx,
    uint32_t                   ecam_len,
    PCIE_ENDPOINT_INFO        *ep
)
{
    uint16_t visited[USB4_PCI_EXT_CAP_MAX_STEPS];
    uint16_t off = USB4_PCI_EXT_CAP_START;

    for (uint32_t step = 0; step < USB4_PCI_EXT_CAP_MAX_STEPS; step++) {
        if (off < USB4_PCI_EXT_CAP_START || off > 0xFFCu || (off & 3u) != 0u) {
            break;
        }
        for (uint32_t v = 0; v < step; v++) {
            if (visited[v] == off) {
                return;
            }
        }
        visited[step] = off;

        uint32_t hdr = ecam_read32(ecam, ecam_ctx, ecam_len, ep->Bus, ep->Dev, ep->Func, off);
        if (hdr == 0u || hdr == 0xFFFFFFFFu) {
            break;
        }

        uint16_t cap_id   = (uint16_t)(hdr & 0xFFFFu);
        uint16_t next_off = (uint16_t)((hdr >> 20) & 0xFFCu);

        if (cap_id == USB4_PCI_EXT_CAP_ID_REBAR) {
            if (off + 12u > 0x1000u) {
                break;
            }
            uint32_t ctrl0 = ecam_read32(ecam, ecam_ctx, ecam_len, ep->Bus, ep->Dev, ep->Func,
                                         (uint16_t)(off + 8u));
            uint32_t num_bars = (ctrl0 >> 5) & 0x7u;
            if (num_bars == 0u || num_bars > 6u) {
                num_bars = 1u;
            }

            for (uint32_t i = 0; i < num_bars; i++) {
                uint16_t cap_reg  = (uint16_t)(off + 4u + 8u * i);
                uint16_t ctrl_reg = (uint16_t)(off + 8u + 8u * i);
                if (ctrl_reg + 4u > 0x1000u) {
                    break;
                }
                uint32_t cap  = ecam_read32(ecam, ecam_ctx, ecam_len, ep->Bus, ep->Dev, ep->Func, cap_reg);
                uint32_t ctrl = ecam_read32(ecam, ecam_ctx, ecam_len, ep->Bus, ep->Dev, ep->Func, ctrl_reg);

                uint8_t  bar_idx   = (uint8_t)(ctrl & 0x7u);
                uint8_t  cur_code  = (uint8_t)((ctrl >> 8) & 0x3Fu);
                uint64_t supp_mask = ((uint64_t)(cap >> 4)) |
                                     (((uint64_t)((ctrl >> 16) & 0xFFFFu)) << 28);
                if (bar_idx >= 6u || supp_mask == 0ULL) {
                    continue;
                }

                ep->RebarFound = 1u;
                ep->Bars[bar_idx].IsRebar            = 1u;
                ep->Bars[bar_idx].RebarCode          = cur_code;
                ep->Bars[bar_idx].RebarCtrlReg       = ctrl_reg;
                ep->Bars[bar_idx].RebarSupportedMask = supp_mask;

                /* Compute maximum advertised size in MiB for telemetry. */
                for (int b = 43; b >= 0; b--) {
                    if ((supp_mask & (1ULL << (unsigned)b)) != 0ULL) {
                        uint64_t mib = (b < 32) ? (1ULL << (unsigned)b) : 0xFFFFFFFFULL;
                        uint32_t mib32 = (mib > 0xFFFFFFFFULL) ? 0xFFFFFFFFu : (uint32_t)mib;
                        if (mib32 > ep->RebarMaxSupportedMiB) {
                            ep->RebarMaxSupportedMiB = mib32;
                            ep->RebarPrimaryBar      = bar_idx;
                        }
                        break;
                    }
                }
            }
            break;
        }

        if (next_off == 0u || next_off == off) {
            break;
        }
        off = next_off;
    }
}

/* Exact greedy largest-first packer for naturally aligned power-of-two 64-bit BARs. */
static int pack_bars_64(
    PCIE_PACK_ITEM *items,
    uint32_t        count,
    uint64_t        win_base,
    uint64_t        win_size
)
{
    if (count == 0u) {
        return 1;
    }
    if (win_size == 0ULL || win_base > UINT64_MAX - win_size) {
        return 0;
    }

    /* Insertion sort descending by Size (count <= 192). */
    for (uint32_t i = 1; i < count; i++) {
        PCIE_PACK_ITEM key = items[i];
        uint32_t j = i;
        while (j > 0u && items[j - 1u].Size < key.Size) {
            items[j] = items[j - 1u];
            j--;
        }
        items[j] = key;
    }

    uint64_t cur = win_base;
    uint64_t end = win_base + win_size;
    for (uint32_t i = 0; i < count; i++) {
        uint64_t sz = items[i].Size;
        if (!is_power_of_two_u64(sz)) {
            return 0;
        }
        uint64_t aligned = align_up_u64(cur, sz);
        if (aligned == UINT64_MAX || aligned > end || sz > end - aligned) {
            return 0;
        }
        items[i].Addr = aligned;
        cur = aligned + sz;
    }
    return 1;
}

static int pack_bars_32(
    PCIE_PACK_ITEM *items,
    uint32_t        count,
    uint32_t        win_base,
    uint32_t        win_size
)
{
    if (count == 0u) {
        return 1;
    }
    if (win_size == 0u || win_base > UINT32_MAX - win_size) {
        return 0;
    }

    for (uint32_t i = 1; i < count; i++) {
        PCIE_PACK_ITEM key = items[i];
        uint32_t j = i;
        while (j > 0u && items[j - 1u].Size < key.Size) {
            items[j] = items[j - 1u];
            j--;
        }
        items[j] = key;
    }

    uint32_t cur = win_base;
    uint32_t end = win_base + win_size;
    for (uint32_t i = 0; i < count; i++) {
        if (items[i].Size > UINT32_MAX || !is_power_of_two_u64(items[i].Size)) {
            return 0;
        }
        uint32_t sz = (uint32_t)items[i].Size;
        uint32_t aligned = align_up_u32(cur, sz);
        if (aligned == UINT32_MAX || aligned > end || sz > end - aligned) {
            return 0;
        }
        items[i].Addr = (uint64_t)aligned;
        cur = aligned + sz;
    }
    return 1;
}

static void propagate_bridge_windows(
    PCIE_BRIDGE_INFO *bridges,
    uint8_t           bridge_count,
    int8_t            parent_bridge,
    uint8_t           is_pref64,
    uint64_t          addr,
    uint64_t          size
)
{
    int8_t b = parent_bridge;
    uint32_t guard = 0u;
    while (b >= 0 && (uint8_t)b < bridge_count && guard < USB4_PCIE_MAX_BRIDGES) {
        PCIE_BRIDGE_INFO *br = &bridges[b];
        if (is_pref64) {
            uint64_t end = addr + size;
            if (br->MaxPref64 == 0ULL || addr < br->MinPref64) {
                br->MinPref64 = addr;
            }
            if (end > br->MaxPref64) {
                br->MaxPref64 = end;
            }
        } else {
            uint32_t a32 = (uint32_t)addr;
            uint32_t e32 = (uint32_t)(addr + size);
            if (br->MaxMmio32 == 0u || a32 < br->MinMmio32) {
                br->MinMmio32 = a32;
            }
            if (e32 > br->MaxMmio32) {
                br->MaxMmio32 = e32;
            }
        }
        b = br->ParentBridge;
        guard++;
    }
}

int apple_usb4_pcie_enumerate_and_configure(
    const APPLE_USB4_MMIO_OPS        *ecam,
    void                             *ecam_ctx,
    uint32_t                          ecam_len,
    const AURA_USB4_PORT_PCI_WINDOWS *port_win,
    uint8_t                           rebar_enable,
    APPLE_USB4_PCIE_ENUM_RESULT      *out_result
)
{
    if (!ecam || !ecam->read32 || !ecam->write32 || !out_result || ecam_len < 0x100000u) {
        return USB4_PCIE_ERR_INVALID_PARAM;
    }

    zero_bytes(out_result, sizeof(*out_result));
    out_result->RebarPolicyEnabled = rebar_enable ? 1u : 0u;

    uint32_t max_buses = ecam_len / 0x100000u;
    if (max_buses > 256u) {
        max_buses = 256u;
    }
    uint8_t max_bus = (uint8_t)(max_buses - 1u);

    out_result->RootId = ecam_read32(ecam, ecam_ctx, ecam_len, 0u, 0u, 0u, USB4_PCI_REG_VENDOR_DEVICE);
    if ((out_result->RootId & 0xFFFFu) == USB4_PCI_VENDOR_INVALID || out_result->RootId == 0u) {
        return USB4_PCIE_ERR_NO_DEVICE;
    }
    if (max_bus >= 1u) {
        out_result->DownstreamId = ecam_read32(ecam, ecam_ctx, ecam_len, 1u, 0u, 0u, USB4_PCI_REG_VENDOR_DEVICE);
    }

    PCIE_BRIDGE_INFO   bridges[USB4_PCIE_MAX_BRIDGES];
    PCIE_ENDPOINT_INFO endpoints[USB4_PCIE_MAX_ENDPOINTS];
    uint8_t bridge_count   = 0u;
    uint8_t endpoint_count = 0u;
    zero_bytes(bridges, sizeof(bridges));
    zero_bytes(endpoints, sizeof(endpoints));

    /* Iterative BFS bus enumeration starting from bus 0. */
    typedef struct _BUS_WORK {
        uint8_t Bus;
        int8_t  ParentBridge;
    } BUS_WORK;
    BUS_WORK queue[16];
    uint8_t  visited_bus[256];
    zero_bytes(visited_bus, sizeof(visited_bus));

    uint32_t q_head = 0u;
    uint32_t q_tail = 0u;
    uint8_t  next_free_bus = 1u;
    queue[q_tail].Bus          = 0u;
    queue[q_tail].ParentBridge = -1;
    q_tail++;
    visited_bus[0] = 1u;

    while (q_head < q_tail) {
        BUS_WORK cur = queue[q_head++];
        uint8_t max_dev = (cur.Bus == 0u) ? 1u : 32u;

        for (uint8_t dev = 0u; dev < max_dev; dev++) {
            uint32_t vd0 = ecam_read32(ecam, ecam_ctx, ecam_len, cur.Bus, dev, 0u, USB4_PCI_REG_VENDOR_DEVICE);
            if ((vd0 & 0xFFFFu) == USB4_PCI_VENDOR_INVALID || vd0 == 0u) {
                continue;
            }
            uint32_t hdr0 = ecam_read32(ecam, ecam_ctx, ecam_len, cur.Bus, dev, 0u, USB4_PCI_REG_HEADER_TYPE);
            uint8_t  ht0  = (uint8_t)((hdr0 >> 16) & 0xFFu);
            uint8_t  max_func = ((ht0 & USB4_PCI_HEADER_MULTIFUNC) != 0u) ? 8u : 1u;

            for (uint8_t func = 0u; func < max_func; func++) {
                uint32_t vd = (func == 0u) ? vd0 : ecam_read32(ecam, ecam_ctx, ecam_len, cur.Bus, dev, func, USB4_PCI_REG_VENDOR_DEVICE);
                if ((vd & 0xFFFFu) == USB4_PCI_VENDOR_INVALID || vd == 0u) {
                    continue;
                }
                uint32_t cls_rev = ecam_read32(ecam, ecam_ctx, ecam_len, cur.Bus, dev, func, USB4_PCI_REG_CLASS_REV);
                uint32_t hdr_reg = (func == 0u) ? hdr0 : ecam_read32(ecam, ecam_ctx, ecam_len, cur.Bus, dev, func, USB4_PCI_REG_HEADER_TYPE);
                uint8_t  ht      = (uint8_t)((hdr_reg >> 16) & USB4_PCI_HEADER_TYPE_MASK);

                if (cur.Bus > 0u && out_result->DownstreamId == 0xFFFFFFFFu) {
                    out_result->DownstreamId = vd;
                }
                if (cur.Bus > 0u) {
                    out_result->LinkUp = 1u;
                }

                if (ht == USB4_PCI_HEADER_TYPE_BRIDGE) {
                    if (bridge_count >= USB4_PCIE_MAX_BRIDGES) {
                        continue;
                    }
                    uint32_t bus_reg = ecam_read32(ecam, ecam_ctx, ecam_len, cur.Bus, dev, func, USB4_PCI_REG_BUS_NUMBERS);
                    uint8_t  sec_bus = (uint8_t)((bus_reg >> 8) & 0xFFu);
                    uint8_t  sub_bus = (uint8_t)((bus_reg >> 16) & 0xFFu);

                    if (sec_bus == 0u || sec_bus <= cur.Bus || sec_bus > max_bus) {
                        while (next_free_bus <= max_bus && visited_bus[next_free_bus]) {
                            next_free_bus++;
                        }
                        if (next_free_bus > max_bus) {
                            continue;
                        }
                        sec_bus = next_free_bus++;
                        sub_bus = max_bus;
                        uint32_t new_bus_reg = (bus_reg & 0xFF000000u) |
                                               ((uint32_t)sub_bus << 16) |
                                               ((uint32_t)sec_bus << 8) |
                                               (uint32_t)cur.Bus;
                        ecam_write32(ecam, ecam_ctx, ecam_len, cur.Bus, dev, func,
                                     USB4_PCI_REG_BUS_NUMBERS, new_bus_reg);
                    } else if (sub_bus < sec_bus || sub_bus > max_bus) {
                        sub_bus = max_bus;
                    }

                    uint8_t bi = bridge_count++;
                    bridges[bi].Bus            = cur.Bus;
                    bridges[bi].Dev            = dev;
                    bridges[bi].Func           = func;
                    bridges[bi].ParentBridge   = cur.ParentBridge;
                    bridges[bi].PrimaryBus     = cur.Bus;
                    bridges[bi].SecondaryBus   = sec_bus;
                    bridges[bi].SubordinateBus = sub_bus;

                    if (sec_bus <= max_bus && !visited_bus[sec_bus] && q_tail < 16u) {
                        visited_bus[sec_bus] = 1u;
                        queue[q_tail].Bus          = sec_bus;
                        queue[q_tail].ParentBridge = (int8_t)bi;
                        q_tail++;
                    }
                } else if (ht == USB4_PCI_HEADER_TYPE_ENDPOINT) {
                    if (endpoint_count >= USB4_PCIE_MAX_ENDPOINTS) {
                        continue;
                    }
                    PCIE_ENDPOINT_INFO *ep = &endpoints[endpoint_count++];
                    ep->Bus          = cur.Bus;
                    ep->Dev          = dev;
                    ep->Func         = func;
                    ep->ParentBridge = cur.ParentBridge;
                    ep->VendorId     = (uint16_t)(vd & 0xFFFFu);
                    ep->DeviceId     = (uint16_t)((vd >> 16) & 0xFFFFu);
                    ep->ClassCode    = (cls_rev >> 8) & 0xFFFFFFu;
                    ep->IsDisplay    = (((ep->ClassCode >> 16) & 0xFFu) == USB4_PCI_CLASS_DISPLAY) ? 1u : 0u;

                    /* Disable MSE/IOSE while probing BAR masks and Resizable BAR capabilities. */
                    uint32_t cmd_sts = ecam_read32(ecam, ecam_ctx, ecam_len, ep->Bus, ep->Dev, ep->Func,
                                                   USB4_PCI_REG_COMMAND_STATUS);
                    uint16_t orig_cmd = (uint16_t)(cmd_sts & 0xFFFFu);
                    ecam_write32(ecam, ecam_ctx, ecam_len, ep->Bus, ep->Dev, ep->Func,
                                 USB4_PCI_REG_COMMAND_STATUS,
                                 (uint32_t)(orig_cmd & ~(USB4_PCI_CMD_IO | USB4_PCI_CMD_MEMORY)));

                    for (uint8_t b = 0u; b < 6u; ) {
                        uint8_t is64 = 0u, pref = 0u;
                        uint64_t sz = probe_single_bar_size(ecam, ecam_ctx, ecam_len,
                                                            ep->Bus, ep->Dev, ep->Func,
                                                            b, &is64, &pref);
                        if (sz > 0ULL) {
                            ep->Bars[b].Valid        = 1u;
                            ep->Bars[b].BarIndex     = b;
                            ep->Bars[b].Is64         = is64;
                            ep->Bars[b].Prefetchable = pref;
                            ep->Bars[b].Size         = sz;
                        }
                        b = (uint8_t)(b + (is64 ? 2u : 1u));
                    }

                    scan_endpoint_rebar_cap(ecam, ecam_ctx, ecam_len, ep);
                }
            }
        }
    }

    out_result->BridgeCount   = bridge_count;
    out_result->EndpointCount = endpoint_count;

    /* Tighten SubordinateBus on each Type 1 bridge to the exact max bus in its subtree. */
    if (bridge_count > 0u) {
        uint8_t subtree_max[USB4_PCIE_MAX_BRIDGES];
        for (uint8_t bi = 0u; bi < bridge_count; bi++) {
            subtree_max[bi] = bridges[bi].SecondaryBus;
        }
        for (int bi = (int)bridge_count - 1; bi >= 0; bi--) {
            int8_t p = bridges[bi].ParentBridge;
            if (p >= 0 && (uint8_t)p < bridge_count && subtree_max[bi] > subtree_max[p]) {
                subtree_max[p] = subtree_max[bi];
            }
        }
        for (uint8_t bi = 0u; bi < bridge_count; bi++) {
            if (bridges[bi].SubordinateBus != subtree_max[bi]) {
                bridges[bi].SubordinateBus = subtree_max[bi];
                uint32_t bus_reg = ecam_read32(ecam, ecam_ctx, ecam_len,
                                               bridges[bi].Bus, bridges[bi].Dev, bridges[bi].Func,
                                               USB4_PCI_REG_BUS_NUMBERS);
                uint32_t new_bus_reg = (bus_reg & 0xFF000000u) |
                                       ((uint32_t)bridges[bi].SubordinateBus << 16) |
                                       ((uint32_t)bridges[bi].SecondaryBus << 8) |
                                       (uint32_t)bridges[bi].PrimaryBus;
                ecam_write32(ecam, ecam_ctx, ecam_len,
                             bridges[bi].Bus, bridges[bi].Dev, bridges[bi].Func,
                             USB4_PCI_REG_BUS_NUMBERS, new_bus_reg);
            }
        }
    }

    if (endpoint_count == 0u) {
        return USB4_PCIE_OK;
    }

    /* Resolve port aperture windows (64-bit pref + 32-bit PCI bus MMIO). */
    uint64_t win64_base = (port_win != NULL) ? port_win->Mmio64Base : 0ULL;
    uint64_t win64_size = (port_win != NULL) ? port_win->Mmio64Size : 0ULL;
    uint32_t win32_base = (port_win != NULL && port_win->Mmio32Size > 0ULL)
                              ? (uint32_t)(port_win->Mmio32Base & 0xFFFFFFFFULL)
                              : 0x00100000u;
    uint32_t win32_size = (port_win != NULL && port_win->Mmio32Size > 0ULL)
                              ? (uint32_t)((port_win->Mmio32Size > 0xFFFFFFFFULL) ? 0x3FF00000u : port_win->Mmio32Size)
                              : 0x3FF00000u;

    /* Negotiate Resizable BAR (Cap 0x0015) on eGPUs / ReBAR endpoints when enabled by UEFI policy. */
    if (rebar_enable && win64_size > 0ULL) {
        for (uint8_t pass = 0u; pass < 2u; pass++) {
            /* Pass 0: prioritize Display Controller (Class 0x03) eGPUs; Pass 1: any other ReBAR endpoint. */
            for (uint8_t ei = 0u; ei < endpoint_count; ei++) {
                PCIE_ENDPOINT_INFO *ep = &endpoints[ei];
                if (!ep->RebarFound) {
                    continue;
                }
                if ((pass == 0u && !ep->IsDisplay) || (pass == 1u && ep->IsDisplay)) {
                    continue;
                }

                for (uint8_t b = 0u; b < 6u; b++) {
                    PCIE_BAR_INFO *bar = &ep->Bars[b];
                    if (!bar->Valid || !bar->IsRebar || !bar->Is64) {
                        continue;
                    }

                    /* Collect all 64-bit BARs across all endpoints to dry-run exact packing. */
                    PCIE_PACK_ITEM trial[USB4_PCIE_MAX_ENDPOINTS * 3u];
                    uint32_t       trial_cnt = 0u;
                    uint32_t       self_slot = UINT32_MAX;
                    for (uint8_t oe = 0u; oe < endpoint_count; oe++) {
                        for (uint8_t ob = 0u; ob < 6u; ob++) {
                            if (endpoints[oe].Bars[ob].Valid && endpoints[oe].Bars[ob].Is64) {
                                if (oe == ei && ob == b) {
                                    self_slot = trial_cnt;
                                }
                                if (trial_cnt < (uint32_t)(USB4_PCIE_MAX_ENDPOINTS * 3u)) {
                                    trial[trial_cnt].EpIdx   = oe;
                                    trial[trial_cnt].BarSlot = ob;
                                    trial[trial_cnt].Size    = endpoints[oe].Bars[ob].Size;
                                    trial[trial_cnt].Addr    = 0ULL;
                                    trial_cnt++;
                                }
                            }
                        }
                    }
                    if (self_slot == UINT32_MAX) {
                        continue;
                    }

                    /* Pick largest supported ReBAR size code that fits with all other 64-bit BARs. */
                    int best_code = -1;
                    for (int code = 43; code >= 0; code--) {
                        if ((bar->RebarSupportedMask & (1ULL << (unsigned)code)) == 0ULL) {
                            continue;
                        }
                        if (20 + code >= 63) {
                            continue;
                        }
                        uint64_t cand_sz = 1ULL << (unsigned)(20 + code);
                        if (cand_sz > win64_size) {
                            continue;
                        }

                        PCIE_PACK_ITEM copy_trial[USB4_PCIE_MAX_ENDPOINTS * 3u];
                        copy_bytes(copy_trial, trial, (size_t)trial_cnt * sizeof(PCIE_PACK_ITEM));
                        copy_trial[self_slot].Size = cand_sz;
                        if (pack_bars_64(copy_trial, trial_cnt, win64_base, win64_size)) {
                            best_code = code;
                            break;
                        }
                    }

                    if (best_code < 0) {
                        continue;
                    }

                    uint32_t ctrl = ecam_read32(ecam, ecam_ctx, ecam_len,
                                                ep->Bus, ep->Dev, ep->Func, bar->RebarCtrlReg);
                    uint32_t new_ctrl = (ctrl & ~(0x3Fu << 8)) | (((uint32_t)best_code & 0x3Fu) << 8);
                    ecam_write32(ecam, ecam_ctx, ecam_len,
                                 ep->Bus, ep->Dev, ep->Func, bar->RebarCtrlReg, new_ctrl);
                    uint32_t rb = ecam_read32(ecam, ecam_ctx, ecam_len,
                                              ep->Bus, ep->Dev, ep->Func, bar->RebarCtrlReg);
                    if (((rb >> 8) & 0x3Fu) == (uint32_t)best_code) {
                        uint8_t is64 = 0u, pref = 0u;
                        uint64_t new_sz = probe_single_bar_size(ecam, ecam_ctx, ecam_len,
                                                                ep->Bus, ep->Dev, ep->Func,
                                                                b, &is64, &pref);
                        if (new_sz > 0ULL) {
                            bar->Size      = new_sz;
                            bar->RebarCode = (uint8_t)best_code;
                            ep->RebarActive = 1u;
                        }
                    }
                }
            }
        }
    }

    /* Final resource packing & BAR programming for all 64-bit and 32-bit MMIO BARs. */
    PCIE_PACK_ITEM items64[USB4_PCIE_MAX_ENDPOINTS * 3u];
    PCIE_PACK_ITEM items32[USB4_PCIE_MAX_ENDPOINTS * 6u];
    uint32_t cnt64 = 0u;
    uint32_t cnt32 = 0u;

    for (uint8_t ei = 0u; ei < endpoint_count; ei++) {
        for (uint8_t b = 0u; b < 6u; b++) {
            PCIE_BAR_INFO *bar = &endpoints[ei].Bars[b];
            if (!bar->Valid) {
                continue;
            }
            if (bar->Is64) {
                if (cnt64 < (uint32_t)(USB4_PCIE_MAX_ENDPOINTS * 3u)) {
                    items64[cnt64].EpIdx   = ei;
                    items64[cnt64].BarSlot = b;
                    items64[cnt64].Size    = bar->Size;
                    items64[cnt64].Addr    = 0ULL;
                    cnt64++;
                }
            } else {
                if (cnt32 < (uint32_t)(USB4_PCIE_MAX_ENDPOINTS * 6u)) {
                    items32[cnt32].EpIdx   = ei;
                    items32[cnt32].BarSlot = b;
                    items32[cnt32].Size    = bar->Size;
                    items32[cnt32].Addr    = 0ULL;
                    cnt32++;
                }
            }
        }
    }

    if (cnt64 > 0u && pack_bars_64(items64, cnt64, win64_base, win64_size)) {
        uint64_t min64 = UINT64_MAX;
        uint64_t max64 = 0ULL;
        for (uint32_t i = 0; i < cnt64; i++) {
            PCIE_ENDPOINT_INFO *ep  = &endpoints[items64[i].EpIdx];
            PCIE_BAR_INFO      *bar = &ep->Bars[items64[i].BarSlot];
            bar->AssignedAddr = items64[i].Addr;

            uint16_t reg = (uint16_t)(USB4_PCI_REG_BAR0 + 4u * bar->BarIndex);
            ecam_write32(ecam, ecam_ctx, ecam_len, ep->Bus, ep->Dev, ep->Func,
                         reg, (uint32_t)(bar->AssignedAddr & 0xFFFFFFFFULL));
            ecam_write32(ecam, ecam_ctx, ecam_len, ep->Bus, ep->Dev, ep->Func,
                         (uint16_t)(reg + 4u), (uint32_t)(bar->AssignedAddr >> 32));

            propagate_bridge_windows(bridges, bridge_count, ep->ParentBridge,
                                     1u, bar->AssignedAddr, bar->Size);
            if (bar->AssignedAddr < min64) {
                min64 = bar->AssignedAddr;
            }
            if (bar->AssignedAddr + bar->Size > max64) {
                max64 = bar->AssignedAddr + bar->Size;
            }
        }
        if (max64 > min64) {
            out_result->AssignedMmio64Base  = min64;
            out_result->AssignedMmio64Limit = max64 - 1ULL;
        }
    }

    if (cnt32 > 0u && pack_bars_32(items32, cnt32, win32_base, win32_size)) {
        uint32_t min32 = UINT32_MAX;
        uint32_t max32 = 0u;
        for (uint32_t i = 0; i < cnt32; i++) {
            PCIE_ENDPOINT_INFO *ep  = &endpoints[items32[i].EpIdx];
            PCIE_BAR_INFO      *bar = &ep->Bars[items32[i].BarSlot];
            bar->AssignedAddr = items32[i].Addr;

            uint16_t reg = (uint16_t)(USB4_PCI_REG_BAR0 + 4u * bar->BarIndex);
            ecam_write32(ecam, ecam_ctx, ecam_len, ep->Bus, ep->Dev, ep->Func,
                         reg, (uint32_t)(bar->AssignedAddr & 0xFFFFFFFFULL));

            propagate_bridge_windows(bridges, bridge_count, ep->ParentBridge,
                                     0u, bar->AssignedAddr, bar->Size);
            uint32_t a32 = (uint32_t)bar->AssignedAddr;
            uint32_t e32 = a32 + (uint32_t)bar->Size;
            if (a32 < min32) {
                min32 = a32;
            }
            if (e32 > max32) {
                max32 = e32;
            }
        }
        if (max32 > min32) {
            out_result->AssignedMmio32Base  = min32;
            out_result->AssignedMmio32Limit = max32 - 1u;
        }
    }

    /* Program upstream Type 1 bridge windows & enable Memory Space + Bus Master. */
    for (uint8_t bi = 0u; bi < bridge_count; bi++) {
        PCIE_BRIDGE_INFO *br = &bridges[bi];
        if (br->MaxPref64 > br->MinPref64) {
            uint64_t p_base = br->MinPref64 & ~0xFFFFFULL;
            uint64_t p_end  = align_up_u64(br->MaxPref64, 0x100000ULL) - 1ULL;
            uint16_t b16 = (uint16_t)(((p_base >> 16) & 0xFFF0ULL) | 0x0001u);
            uint16_t l16 = (uint16_t)(((p_end  >> 16) & 0xFFF0ULL) | 0x0001u);
            ecam_write32(ecam, ecam_ctx, ecam_len, br->Bus, br->Dev, br->Func,
                         USB4_PCI_REG_PREF_BASE_LIMIT, ((uint32_t)l16 << 16) | (uint32_t)b16);
            ecam_write32(ecam, ecam_ctx, ecam_len, br->Bus, br->Dev, br->Func,
                         USB4_PCI_REG_PREF_BASE_UPPER32, (uint32_t)(p_base >> 32));
            ecam_write32(ecam, ecam_ctx, ecam_len, br->Bus, br->Dev, br->Func,
                         USB4_PCI_REG_PREF_LIMIT_UPPER32, (uint32_t)(p_end >> 32));
        } else {
            ecam_write32(ecam, ecam_ctx, ecam_len, br->Bus, br->Dev, br->Func,
                         USB4_PCI_REG_PREF_BASE_LIMIT, 0x0001FFF1u);
            ecam_write32(ecam, ecam_ctx, ecam_len, br->Bus, br->Dev, br->Func,
                         USB4_PCI_REG_PREF_BASE_UPPER32, 0u);
            ecam_write32(ecam, ecam_ctx, ecam_len, br->Bus, br->Dev, br->Func,
                         USB4_PCI_REG_PREF_LIMIT_UPPER32, 0u);
        }

        if (br->MaxMmio32 > br->MinMmio32) {
            uint32_t m_base = br->MinMmio32 & ~0xFFFFFu;
            uint32_t m_end  = align_up_u32(br->MaxMmio32, 0x100000u) - 1u;
            uint16_t b16 = (uint16_t)((m_base >> 16) & 0xFFF0u);
            uint16_t l16 = (uint16_t)((m_end  >> 16) & 0xFFF0u);
            ecam_write32(ecam, ecam_ctx, ecam_len, br->Bus, br->Dev, br->Func,
                         USB4_PCI_REG_MEM_BASE_LIMIT, ((uint32_t)l16 << 16) | (uint32_t)b16);
        } else {
            ecam_write32(ecam, ecam_ctx, ecam_len, br->Bus, br->Dev, br->Func,
                         USB4_PCI_REG_MEM_BASE_LIMIT, 0x0000FFF0u);
        }

        uint32_t cmd = ecam_read32(ecam, ecam_ctx, ecam_len, br->Bus, br->Dev, br->Func,
                                   USB4_PCI_REG_COMMAND_STATUS);
        ecam_write32(ecam, ecam_ctx, ecam_len, br->Bus, br->Dev, br->Func,
                     USB4_PCI_REG_COMMAND_STATUS,
                     (cmd & 0xFFFFu) | USB4_PCI_CMD_MEMORY | USB4_PCI_CMD_MASTER);
    }

    /* Enable Memory Space + Bus Master on configured endpoints and record primary eGPU telemetry. */
    for (uint8_t ei = 0u; ei < endpoint_count; ei++) {
        PCIE_ENDPOINT_INFO *ep = &endpoints[ei];
        uint8_t all_assigned = 1u;
        for (uint8_t b = 0u; b < 6u; b++) {
            if (ep->Bars[b].Valid && ep->Bars[b].AssignedAddr == 0ULL) {
                all_assigned = 0u;
                break;
            }
        }
        if (all_assigned) {
            uint32_t cmd = ecam_read32(ecam, ecam_ctx, ecam_len, ep->Bus, ep->Dev, ep->Func,
                                       USB4_PCI_REG_COMMAND_STATUS);
            ecam_write32(ecam, ecam_ctx, ecam_len, ep->Bus, ep->Dev, ep->Func,
                         USB4_PCI_REG_COMMAND_STATUS,
                         (cmd & 0xFFFFu) | USB4_PCI_CMD_MEMORY | USB4_PCI_CMD_MASTER);
        }

        if (ep->IsDisplay && !out_result->EgpuPresent) {
            out_result->EgpuPresent              = 1u;
            out_result->EgpuBdf                  = (uint16_t)(((uint16_t)ep->Bus << 8) |
                                                              ((uint16_t)(ep->Dev & 0x1Fu) << 3) |
                                                              (uint16_t)(ep->Func & 0x7u));
            out_result->EgpuVendorId             = ep->VendorId;
            out_result->EgpuDeviceId             = ep->DeviceId;
            out_result->EgpuClassCode            = ep->ClassCode;
            out_result->EgpuRebarSupported       = ep->RebarFound;
            out_result->EgpuRebarActive          = ep->RebarActive;
            out_result->EgpuRebarMaxSupportedMiB = ep->RebarMaxSupportedMiB;

            /* Pick the ReBAR BAR (or largest 64-bit BAR) for VRAM BAR telemetry. */
            uint8_t vram_bar = ep->RebarPrimaryBar;
            if (!ep->RebarFound || vram_bar >= 6u || !ep->Bars[vram_bar].Valid) {
                uint64_t best_sz = 0ULL;
                vram_bar = 0u;
                for (uint8_t b = 0u; b < 6u; b++) {
                    if (ep->Bars[b].Valid && ep->Bars[b].Size > best_sz) {
                        best_sz  = ep->Bars[b].Size;
                        vram_bar = b;
                    }
                }
            }
            if (vram_bar < 6u && ep->Bars[vram_bar].Valid) {
                uint64_t mib = ep->Bars[vram_bar].Size / (1024ULL * 1024ULL);
                out_result->EgpuRebarBarIndex   = vram_bar;
                out_result->EgpuRebarBarSizeMiB = (mib > 0xFFFFFFFFULL) ? 0xFFFFFFFFu : (uint32_t)mib;
                out_result->EgpuVramBarBase     = ep->Bars[vram_bar].AssignedAddr;
            }
        }
    }

    return USB4_PCIE_OK;
}
