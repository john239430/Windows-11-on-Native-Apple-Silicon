/* SPDX-License-Identifier: MIT */
/*
 * AppleUsb4PcieCoreTests.c - Host ASan/UBSan E2E verification for Thunderbolt
 * PCIe eGPU IOMMU (dart-apciec) and PCIe Resizable BAR (Cap 0x0015).
 */

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../AppleUsb4PcieCore.h"

/* Enforce exact ABI match with Mu's AuraUsbAcpiPublisher.h (24 + 4*64 = 280 bytes). */
_Static_assert(sizeof(AURA_USB4_PORT_PCI_WINDOWS) == 64u, "Port windows ABI size mismatch");
_Static_assert(sizeof(AURA_USB4_PCIE_POLICY) == 280u, "PCIe policy ABI size mismatch");

/* -------------------------------------------------------------------------
 * Simulated 42-bit Apple Silicon Physical Slab Pool for DART2 Page Tables
 * ------------------------------------------------------------------------- */

#define SIM_MAX_TABLES 512u
#define SIM_TABLE_PA_BASE 0x0000010010000000ULL /* True 42-bit Apple Silicon PA */

typedef struct _SIM_DART_POOL {
    uint64_t *Tables[SIM_MAX_TABLES];
    uint32_t  Count;
    uint32_t  FlushCalls;
} SIM_DART_POOL;

static int sim_alloc_table(void *ctx, uint64_t **out_va, uint64_t *out_pa)
{
    SIM_DART_POOL *p = (SIM_DART_POOL *)ctx;
    if (p->Count >= SIM_MAX_TABLES) {
        return -1;
    }
    uint64_t *mem = (uint64_t *)calloc(USB4_DART_APCIEC_PTES_PER_TABLE, sizeof(uint64_t));
    if (!mem) {
        return -1;
    }
    uint32_t idx = p->Count++;
    p->Tables[idx] = mem;
    *out_va = mem;
    *out_pa = SIM_TABLE_PA_BASE + (uint64_t)idx * USB4_DART_APCIEC_PAGE_SIZE;
    return 0;
}

static uint64_t *sim_pa_to_va(void *ctx, uint64_t pa)
{
    SIM_DART_POOL *p = (SIM_DART_POOL *)ctx;
    if (pa < SIM_TABLE_PA_BASE || (pa & USB4_DART_APCIEC_PAGE_MASK) != 0ULL) {
        return NULL;
    }
    uint64_t idx = (pa - SIM_TABLE_PA_BASE) / USB4_DART_APCIEC_PAGE_SIZE;
    if (idx >= p->Count) {
        return NULL;
    }
    return p->Tables[idx];
}

static void sim_flush_cache(void *ctx, void *va, size_t size)
{
    SIM_DART_POOL *p = (SIM_DART_POOL *)ctx;
    (void)va;
    (void)size;
    p->FlushCalls++;
}

static void sim_pool_free(SIM_DART_POOL *p)
{
    for (uint32_t i = 0; i < p->Count; i++) {
        free(p->Tables[i]);
        p->Tables[i] = NULL;
    }
    p->Count = 0u;
    p->FlushCalls = 0u;
}

/* -------------------------------------------------------------------------
 * Simulated dart-apciec MMIO Hardware (T8142 v2.4 & T6031 v2.0)
 * ------------------------------------------------------------------------- */

typedef struct _SIM_DART_HW {
    uint32_t Regs[0xC000u / 4u]; /* Up to 48 KiB aperture */
    uint32_t ApertureLen;
    int      AllowBypass;        /* 0 on T8142 J813 fused-off silicon; 1 on bypass-capable */
    uint32_t TlbFlushCount;
    uint32_t CtcFlushCount;
    uint32_t EnabledStreamsLo;
    uint32_t EnabledStreamsHi;
} SIM_DART_HW;

static void sim_dart_init(SIM_DART_HW *hw, uint8_t ver_maj, uint8_t ver_min,
                          uint32_t num_sids, uint32_t aperture_len, int allow_bypass)
{
    memset(hw, 0, sizeof(*hw));
    hw->ApertureLen = aperture_len;
    hw->AllowBypass = allow_bypass;
    hw->Regs[USB4_DART_REG_PARAMS1 / 4u] = 0x00000001u;
    /* Advertise BYPASS (bit 0) even when fused off to mirror real J813 silicon! */
    hw->Regs[USB4_DART_REG_PARAMS2 / 4u] = USB4_DART_REG_PARAMS2_BYPASS | USB4_DART_REG_PARAMS2_CTC;
    hw->Regs[USB4_DART_REG_PARAMS3 / 4u] =
        (42u << 24) | (42u << 16) | ((uint32_t)ver_maj << 8) | (uint32_t)ver_min;
    hw->Regs[USB4_DART_REG_PARAMS4 / 4u] = num_sids;
}

static uint32_t sim_dart_read32(void *ctx, uint32_t off)
{
    SIM_DART_HW *hw = (SIM_DART_HW *)ctx;
    assert((off & 3u) == 0u);
    assert(off + 4u <= hw->ApertureLen);
    return hw->Regs[off / 4u];
}

static void sim_dart_write32(void *ctx, uint32_t off, uint32_t val)
{
    SIM_DART_HW *hw = (SIM_DART_HW *)ctx;
    assert((off & 3u) == 0u);
    assert(off + 4u <= hw->ApertureLen);

    if (off == USB4_DART_REG_CTC_FLUSH) {
        hw->CtcFlushCount++;
        return;
    }
    if (off == USB4_DART_REG_TLB_CMD) {
        hw->TlbFlushCount++;
        hw->Regs[off / 4u] = val & ~USB4_DART_REG_TLB_CMD_BUSY;
        return;
    }
    if (off == USB4_DART_REG_ENABLE_STREAMS(0u)) {
        hw->EnabledStreamsLo |= val;
        return;
    }
    if (off == USB4_DART_REG_ENABLE_STREAMS(1u)) {
        hw->EnabledStreamsHi |= val;
        return;
    }
    if (off == USB4_DART_REG_DISABLE_STREAMS(0u)) {
        hw->EnabledStreamsLo &= ~val;
        return;
    }
    if (off == USB4_DART_REG_DISABLE_STREAMS(1u)) {
        hw->EnabledStreamsHi &= ~val;
        return;
    }
    if (off == USB4_DART_REG_V24_ERR_IRQ_STATUS) {
        hw->Regs[off / 4u] &= ~val;
        return;
    }
    if (off == USB4_DART_REG_T8110_ERROR) {
        hw->Regs[off / 4u] &= ~val;
        return;
    }
    if (off >= USB4_DART_REG_TCR(0u) && off < USB4_DART_REG_TCR(USB4_DART_APCIEC_MAX_SIDS)) {
        if (!hw->AllowBypass) {
            val &= ~(USB4_DART_REG_TCR_BYPASS_DART | USB4_DART_REG_TCR_BYPASS_DAPF);
        }
        hw->Regs[off / 4u] = val;
        return;
    }
    hw->Regs[off / 4u] = val;
}

/* -------------------------------------------------------------------------
 * Simulated PCIe ECAM Topology (Root Port -> TBT Switch -> AMD eGPU + Audio)
 * ------------------------------------------------------------------------- */

typedef struct _SIM_PCI_BAR {
    uint8_t  Implemented;
    uint8_t  Is64;
    uint8_t  Prefetchable;
    uint64_t Size;
    uint64_t Base;
    uint8_t  ProbeMaskLo;
    uint8_t  ProbeMaskHi;
} SIM_PCI_BAR;

typedef struct _SIM_PCI_DEV {
    uint8_t     Present;
    uint8_t     Bus;
    uint8_t     Dev;
    uint8_t     Func;
    uint32_t    Cfg[1024]; /* 4 KiB PCIe config space */
    SIM_PCI_BAR Bars[6];
    uint16_t    RebarCtrlReg;
    uint8_t     RebarBarIdx;
    uint64_t    RebarSupportedMask;
} SIM_PCI_DEV;

typedef struct _SIM_ECAM {
    SIM_PCI_DEV Devs[8];
    uint32_t    DevCount;
} SIM_ECAM;

static SIM_PCI_DEV *sim_ecam_find(SIM_ECAM *e, uint8_t bus, uint8_t dev, uint8_t func)
{
    for (uint32_t i = 0; i < e->DevCount; i++) {
        if (e->Devs[i].Present &&
            e->Devs[i].Bus == bus && e->Devs[i].Dev == dev && e->Devs[i].Func == func) {
            return &e->Devs[i];
        }
    }
    return NULL;
}

static uint32_t sim_ecam_read32(void *ctx, uint32_t off)
{
    SIM_ECAM *e = (SIM_ECAM *)ctx;
    uint8_t  bus  = (uint8_t)((off >> 20) & 0xFFu);
    uint8_t  dev  = (uint8_t)((off >> 15) & 0x1Fu);
    uint8_t  func = (uint8_t)((off >> 12) & 0x07u);
    uint16_t reg  = (uint16_t)(off & 0xFFCu);

    SIM_PCI_DEV *d = sim_ecam_find(e, bus, dev, func);
    if (!d) {
        return 0xFFFFFFFFu;
    }

    uint8_t is_bridge =
        (((d->Cfg[USB4_PCI_REG_HEADER_TYPE / 4u] >> 16) & USB4_PCI_HEADER_TYPE_MASK) == USB4_PCI_HEADER_TYPE_BRIDGE)
            ? 1u : 0u;
    uint32_t bar_end = is_bridge ? (USB4_PCI_REG_BAR0 + 8u) : (USB4_PCI_REG_BAR0 + 24u);

    if (reg >= USB4_PCI_REG_BAR0 && reg < bar_end) {
        uint8_t b = (uint8_t)((reg - USB4_PCI_REG_BAR0) / 4u);
        /* Check if this slot is upper dword of a 64-bit BAR */
        if (b > 0u && d->Bars[b - 1u].Implemented && d->Bars[b - 1u].Is64) {
            SIM_PCI_BAR *bar = &d->Bars[b - 1u];
            if (bar->ProbeMaskHi) {
                uint64_t mask = ~(bar->Size - 1ULL);
                return (uint32_t)(mask >> 32);
            }
            return (uint32_t)(bar->Base >> 32);
        }
        SIM_PCI_BAR *bar = &d->Bars[b];
        if (!bar->Implemented) {
            return 0u;
        }
        uint32_t flags = (bar->Is64 ? (2u << 1) : 0u) | (bar->Prefetchable ? (1u << 3) : 0u);
        if (bar->ProbeMaskLo) {
            uint64_t mask = ~(bar->Size - 1ULL);
            return ((uint32_t)(mask & 0xFFFFFFF0ULL)) | flags;
        }
        return ((uint32_t)(bar->Base & 0xFFFFFFF0ULL)) | flags;
    }

    return d->Cfg[reg / 4u];
}

static void sim_ecam_write32(void *ctx, uint32_t off, uint32_t val)
{
    SIM_ECAM *e = (SIM_ECAM *)ctx;
    uint8_t  bus  = (uint8_t)((off >> 20) & 0xFFu);
    uint8_t  dev  = (uint8_t)((off >> 15) & 0x1Fu);
    uint8_t  func = (uint8_t)((off >> 12) & 0x07u);
    uint16_t reg  = (uint16_t)(off & 0xFFCu);

    SIM_PCI_DEV *d = sim_ecam_find(e, bus, dev, func);
    if (!d) {
        return;
    }

    uint8_t is_bridge =
        (((d->Cfg[USB4_PCI_REG_HEADER_TYPE / 4u] >> 16) & USB4_PCI_HEADER_TYPE_MASK) == USB4_PCI_HEADER_TYPE_BRIDGE)
            ? 1u : 0u;
    uint32_t bar_end = is_bridge ? (USB4_PCI_REG_BAR0 + 8u) : (USB4_PCI_REG_BAR0 + 24u);

    if (reg >= USB4_PCI_REG_BAR0 && reg < bar_end) {
        uint8_t b = (uint8_t)((reg - USB4_PCI_REG_BAR0) / 4u);
        if (b > 0u && d->Bars[b - 1u].Implemented && d->Bars[b - 1u].Is64) {
            SIM_PCI_BAR *bar = &d->Bars[b - 1u];
            if (val == 0xFFFFFFFFu) {
                bar->ProbeMaskHi = 1u;
            } else {
                bar->ProbeMaskHi = 0u;
                bar->Base = (bar->Base & 0xFFFFFFFFULL) | ((uint64_t)val << 32);
            }
            return;
        }
        SIM_PCI_BAR *bar = &d->Bars[b];
        if (!bar->Implemented) {
            return;
        }
        if (val == 0xFFFFFFFFu) {
            bar->ProbeMaskLo = 1u;
        } else {
            bar->ProbeMaskLo = 0u;
            bar->Base = (bar->Base & 0xFFFFFFFF00000000ULL) | ((uint64_t)(val & ~0xFu));
        }
        return;
    }

    /* Handle ReBAR Control register write: dynamically resize the simulated GPU's BAR! */
    if (d->RebarCtrlReg != 0u && reg == d->RebarCtrlReg) {
        uint32_t code = (val >> 8) & 0x3Fu;
        if (code < 44u && (d->RebarSupportedMask & (1ULL << code)) != 0ULL) {
            d->Cfg[reg / 4u] = (d->Cfg[reg / 4u] & ~(0x3Fu << 8)) | (code << 8);
            d->Bars[d->RebarBarIdx].Size = 1ULL << (20u + code);
        }
        return;
    }

    d->Cfg[reg / 4u] = val;
}

static SIM_PCI_DEV *sim_add_bridge(SIM_ECAM *e, uint8_t bus, uint8_t dev, uint8_t func,
                                   uint16_t vid, uint16_t did)
{
    SIM_PCI_DEV *d = &e->Devs[e->DevCount++];
    memset(d, 0, sizeof(*d));
    d->Present = 1u;
    d->Bus = bus; d->Dev = dev; d->Func = func;
    d->Cfg[USB4_PCI_REG_VENDOR_DEVICE / 4u] = ((uint32_t)did << 16) | (uint32_t)vid;
    d->Cfg[USB4_PCI_REG_CLASS_REV / 4u]     = 0x06040000u; /* PCI-to-PCI bridge */
    d->Cfg[USB4_PCI_REG_HEADER_TYPE / 4u]   = (uint32_t)USB4_PCI_HEADER_TYPE_BRIDGE << 16;
    return d;
}

static SIM_PCI_DEV *sim_add_egpu_topology(SIM_ECAM *e, int include_bar2_doorbell, int cyclic_ext_cap)
{
    memset(e, 0, sizeof(*e));
    /* 00:00.0 Apple Root Port -> 01:00.0 TBT Switch Up -> 02:01.0 TBT Switch Down -> 03:00.0/1 eGPU */
    (void)sim_add_bridge(e, 0u, 0u, 0u, 0x106Bu, 0x1006u);
    (void)sim_add_bridge(e, 1u, 0u, 0u, 0x8086u, 0x0B26u);
    (void)sim_add_bridge(e, 2u, 1u, 0u, 0x8086u, 0x0B26u);

    /* 03:00.0: AMD Radeon RX 7900 / 9070 XT eGPU (Class 0x030000, multi-function) */
    SIM_PCI_DEV *gpu = &e->Devs[e->DevCount++];
    memset(gpu, 0, sizeof(*gpu));
    gpu->Present = 1u;
    gpu->Bus = 3u; gpu->Dev = 0u; gpu->Func = 0u;
    gpu->Cfg[USB4_PCI_REG_VENDOR_DEVICE / 4u] = (0x744Cu << 16) | 0x1002u;
    gpu->Cfg[USB4_PCI_REG_CLASS_REV / 4u]     = 0x030000C8u; /* VGA Display Controller */
    gpu->Cfg[USB4_PCI_REG_HEADER_TYPE / 4u]   = (uint32_t)USB4_PCI_HEADER_MULTIFUNC << 16;

    /* BAR 0: 64-bit prefetchable VRAM (power-on 256 MiB, ReBAR supports 256M..16G) */
    gpu->Bars[0].Implemented  = 1u;
    gpu->Bars[0].Is64         = 1u;
    gpu->Bars[0].Prefetchable = 1u;
    gpu->Bars[0].Size         = 256ULL * 1024ULL * 1024ULL;

    if (include_bar2_doorbell) {
        /* BAR 2: 64-bit prefetchable doorbell (2 MiB fixed) */
        gpu->Bars[2].Implemented  = 1u;
        gpu->Bars[2].Is64         = 1u;
        gpu->Bars[2].Prefetchable = 1u;
        gpu->Bars[2].Size         = 2ULL * 1024ULL * 1024ULL;
    }

    /* BAR 5: 32-bit non-prefetchable MMIO registers (512 KiB) */
    gpu->Bars[5].Implemented  = 1u;
    gpu->Bars[5].Is64         = 0u;
    gpu->Bars[5].Prefetchable = 0u;
    gpu->Bars[5].Size         = 512ULL * 1024ULL;

    if (cyclic_ext_cap) {
        /* Malformed cyclic extended capability chain: 0x100 -> 0x140 -> 0x100 */
        gpu->Cfg[0x100u / 4u] = (0x140u << 20) | (1u << 16) | 0x0001u;
        gpu->Cfg[0x140u / 4u] = (0x100u << 20) | (1u << 16) | 0x0002u;
    } else {
        /* Cap 0x0001 (AER) at 0x100 -> Cap 0x0015 (ReBAR) at 0x200 */
        gpu->Cfg[0x100u / 4u] = (0x200u << 20) | (1u << 16) | 0x0001u;
        gpu->Cfg[0x200u / 4u] = (0x000u << 20) | (1u << 16) | USB4_PCI_EXT_CAP_ID_REBAR;
        /* Supported sizes: 256M (bit 8) .. 16G (bit 14) -> bits [14:8] shifted left 4 into CapReg[31:4] */
        uint64_t supp_mask = 0x7F00ULL; /* bits 8,9,10,11,12,13,14 = 256M,512M,1G,2G,4G,8G,16G */
        gpu->Cfg[0x204u / 4u] = (uint32_t)(supp_mask << 4);
        /* CtrlReg: BarIndex=0, NumBars=1 (1<<5), CurSize=8 (256M: 8<<8) */
        gpu->Cfg[0x208u / 4u] = (8u << 8) | (1u << 5) | 0u;
        gpu->RebarCtrlReg       = 0x208u;
        gpu->RebarBarIdx        = 0u;
        gpu->RebarSupportedMask = supp_mask;
    }

    /* 03:00.1: AMD HDMI/DP Audio companion function (BAR 0 = 16 KiB 32-bit non-pref) */
    SIM_PCI_DEV *aud = &e->Devs[e->DevCount++];
    memset(aud, 0, sizeof(*aud));
    aud->Present = 1u;
    aud->Bus = 3u; aud->Dev = 0u; aud->Func = 1u;
    aud->Cfg[USB4_PCI_REG_VENDOR_DEVICE / 4u] = (0xAB30u << 16) | 0x1002u;
    aud->Cfg[USB4_PCI_REG_CLASS_REV / 4u]     = 0x04030000u; /* HDA Audio */
    aud->Cfg[USB4_PCI_REG_HEADER_TYPE / 4u]   = 0u;
    aud->Bars[0].Implemented = 1u;
    aud->Bars[0].Size        = 16ULL * 1024ULL;

    return gpu;
}

/* -------------------------------------------------------------------------
 * Test Cases
 * ------------------------------------------------------------------------- */

static void test_handoff_policy_parsing(void)
{
    uint8_t buf[1024];
    memset(buf, 0, sizeof(buf));

    AURA_USB4_PCIE_POLICY pol;
    uint8_t from_handoff = 1u;

    /* 1. Missing/empty handoff -> clean J813 defaults, from_handoff = 0 */
    assert(apple_usb4_extract_pcie_policy(NULL, 0u, 0x8142u, &pol, &from_handoff) == USB4_PCIE_OK);
    assert(from_handoff == 0u);
    assert(pol.IommuMode == AURA_USB4_IOMMU_IDENTITY);
    assert(pol.ResizableBarEnable == 1u);
    assert(pol.Ports[0].Mmio64Base == 0x800000000ULL);
    assert(pol.Ports[0].Mmio64Size == 0x200000000ULL);

    /* 2. Valid 'AUCT' section 0x35 carrying Strict IOMMU + ReBAR OFF */
    AURA_USBC_HANDOFF_HEADER *hdr = (AURA_USBC_HANDOFF_HEADER *)buf;
    hdr->Magic        = AURA_USBC_HANDOFF_MAGIC;
    hdr->Version      = AURA_USBC_HANDOFF_VERSION;
    hdr->TotalSize    = (uint32_t)sizeof(buf);
    hdr->ChipId       = 0x8142u;
    hdr->SectionCount = 1u;

    AURA_USBC_HANDOFF_SECTION *sec =
        (AURA_USBC_HANDOFF_SECTION *)(buf + sizeof(AURA_USBC_HANDOFF_HEADER));
    uint32_t payload_off = (uint32_t)(sizeof(AURA_USBC_HANDOFF_HEADER) + sizeof(AURA_USBC_HANDOFF_SECTION));
    sec->SectionId  = AURA_USBC_SEC_PCIE_POLICY;
    sec->PortIndex  = 0u;
    sec->Flags      = AURA_USBC_SEC_FLAG_RAW;
    sec->DataOffset = payload_off;
    sec->DataSize   = (uint32_t)sizeof(AURA_USB4_PCIE_POLICY);

    AURA_USB4_PCIE_POLICY src;
    apple_usb4_pcie_policy_init_defaults(0x8142u, &src);
    src.IommuMode          = AURA_USB4_IOMMU_STRICT;
    src.ResizableBarEnable = 0u;
    src.DramBase           = 0x10000000000ULL;
    src.DramSize           = 0x400000000ULL; /* 16 GiB */
    memcpy(buf + payload_off, &src, sizeof(src));
    hdr->UsedBytes = payload_off + (uint32_t)sizeof(src);

    assert(apple_usb4_extract_pcie_policy(buf, (uint32_t)sizeof(buf), 0x8142u, &pol, &from_handoff) == USB4_PCIE_OK);
    assert(from_handoff == 1u);
    assert(pol.IommuMode == AURA_USB4_IOMMU_STRICT);
    assert(pol.ResizableBarEnable == 0u);
    assert(pol.DramSize == 0x400000000ULL);
    assert(pol.Ports[1].Mmio64Base == 0xC00000000ULL);

    /* 3. Malformed section (out-of-range IommuMode = 99) -> rejected safely, falls back to defaults */
    src.IommuMode = 99u;
    memcpy(buf + payload_off, &src, sizeof(src));
    assert(apple_usb4_extract_pcie_policy(buf, (uint32_t)sizeof(buf), 0x8142u, &pol, &from_handoff) == USB4_PCIE_OK);
    assert(from_handoff == 0u);
    assert(pol.IommuMode == AURA_USB4_IOMMU_IDENTITY);

    /* 4. OOB section DataOffset -> rejected without reading out of bounds */
    sec->DataOffset = 900u;
    assert(apple_usb4_extract_pcie_policy(buf, (uint32_t)sizeof(buf), 0x8142u, &pol, &from_handoff) == USB4_PCIE_OK);
    assert(from_handoff == 0u);
}

static void test_dart_apciec_all_four_modes(void)
{
    static const APPLE_USB4_DART_TABLE_OPS kOps = {
        sim_alloc_table, sim_pa_to_va, sim_flush_cache
    };
    static const APPLE_USB4_MMIO_OPS kMmio = {
        sim_dart_read32, sim_dart_write32
    };

    /* Verify exact table count formula for J813 16 GiB DRAM at 0x100_0000_0000 (512 leaves + 1 mid + 1 root = 514) */
    assert(apple_usb4_dart_calc_identity_table_count(0x10000000000ULL, 0x400000000ULL, 1u) == 514u);

    SIM_DART_POOL pool;
    memset(&pool, 0, sizeof(pool));

    /* Build 4-level identity domain covering 128 MiB at real Apple Silicon DRAM base 0x100_0000_0000 */
    const uint64_t dram_base = 0x10000000000ULL;
    const uint64_t dram_size = 0x00008000000ULL; /* 128 MiB = 4 leaf tables + 1 mid + 1 root = 6 tables */
    APPLE_USB4_DART_DOMAIN id_dom;
    assert(apple_usb4_dart_build_identity_domain(&kOps, &pool, dram_base, dram_size, 42u, 42u, &id_dom) == USB4_PCIE_OK);
    assert(id_dom.FourLevel == 1u);
    assert(id_dom.TablesAllocated == 6u);
    assert(id_dom.MappedPages == dram_size / USB4_DART_APCIEC_PAGE_SIZE);
    assert(pool.FlushCalls > 0u);

    /* Walk actual DART2 page tables: verify base, middle, unaligned subpage, end, and unmapped bounds */
    uint64_t pa = 0ULL;
    assert(apple_usb4_dart_translate_iova(&kOps, &pool, &id_dom, dram_base, &pa) == USB4_PCIE_OK);
    assert(pa == dram_base);
    assert(apple_usb4_dart_translate_iova(&kOps, &pool, &id_dom, dram_base + 0x123456Cu, &pa) == USB4_PCIE_OK);
    assert(pa == dram_base + 0x123456Cu);
    assert(apple_usb4_dart_translate_iova(&kOps, &pool, &id_dom, dram_base + dram_size - 4ULL, &pa) == USB4_PCIE_OK);
    assert(pa == dram_base + dram_size - 4ULL);
    assert(apple_usb4_dart_translate_iova(&kOps, &pool, &id_dom, dram_base - 0x4000ULL, &pa) == USB4_PCIE_ERR_UNMAPPED);
    assert(apple_usb4_dart_translate_iova(&kOps, &pool, &id_dom, dram_base + dram_size, &pa) == USB4_PCIE_ERR_UNMAPPED);

    /* Mode 0: IDENTITY on T8142 v2.4 (48 KiB aperture, 16 SIDs, bypass fused off) */
    SIM_DART_HW hw;
    sim_dart_init(&hw, 2u, 4u, 16u, 0xC000u, 0);
    APPLE_USB4_DART_APCIEC_STATE st;
    assert(apple_usb4_dart_apciec_configure(&kMmio, &hw, hw.ApertureLen,
                                            AURA_USB4_IOMMU_IDENTITY, &id_dom, NULL, &st) == USB4_PCIE_OK);
    assert(st.Active == 1u);
    assert(st.ActiveMode == AURA_USB4_IOMMU_IDENTITY);
    assert(st.FourLevel == 1u);
    assert(st.IsV24 == 1u);
    assert(st.BypassFallback == 0u);
    assert(st.MappedMiB == 128ULL);
    assert(hw.EnabledStreamsLo == 0xFFFFu);
    assert(hw.CtcFlushCount == 1u && hw.TlbFlushCount == 1u);
    assert(hw.Regs[USB4_DART_REG_TCR(0u) / 4u] == (USB4_DART_REG_TCR_TRANSLATE | USB4_DART_REG_TCR_FOUR_LEVEL));
    assert(hw.Regs[USB4_DART_REG_TTBR(0u) / 4u] == (uint32_t)(((id_dom.RootPa >> 14) << 2) | USB4_DART_REG_TTBR_VALID));

    /* Mode 2: BYPASS on T8142 (bypass fused off) -> MUST probe readback & fall back to 4L IDENTITY! */
    assert(apple_usb4_dart_apciec_configure(&kMmio, &hw, hw.ApertureLen,
                                            AURA_USB4_IOMMU_BYPASS, &id_dom, NULL, &st) == USB4_PCIE_OK);
    assert(st.Active == 1u);
    assert(st.RequestedMode == AURA_USB4_IOMMU_BYPASS);
    assert(st.ActiveMode == AURA_USB4_IOMMU_IDENTITY);
    assert(st.BypassFallback == 1u);
    assert(st.FourLevel == 1u);
    assert(hw.Regs[USB4_DART_REG_TCR(0u) / 4u] == (USB4_DART_REG_TCR_TRANSLATE | USB4_DART_REG_TCR_FOUR_LEVEL));

    /* Mode 2: BYPASS on bypass-capable v2.0 16 KiB aperture (must NEVER touch +0x4200!) */
    SIM_DART_HW hw_v20;
    sim_dart_init(&hw_v20, 2u, 0u, 16u, 0x4000u, 1);
    assert(apple_usb4_dart_apciec_configure(&kMmio, &hw_v20, hw_v20.ApertureLen,
                                            AURA_USB4_IOMMU_BYPASS, &id_dom, NULL, &st) == USB4_PCIE_OK);
    assert(st.Active == 1u);
    assert(st.ActiveMode == AURA_USB4_IOMMU_BYPASS);
    assert(st.BypassFallback == 0u);
    assert(st.IsV24 == 0u);
    assert(hw_v20.Regs[USB4_DART_REG_TCR(0u) / 4u] ==
           (USB4_DART_REG_TCR_BYPASS_DART | USB4_DART_REG_TCR_BYPASS_DAPF));
    assert(hw_v20.Regs[USB4_DART_REG_TTBR(0u) / 4u] == 0u);

    /* Mode 1: STRICT (deny-all root + explicit MapRange / UnmapRange + v2.4 fault IRQ polling) */
    APPLE_USB4_DART_DOMAIN strict_dom;
    assert(apple_usb4_dart_init_strict_domain(&kOps, &pool, 1u, 42u, 42u, &strict_dom) == USB4_PCIE_OK);
    assert(strict_dom.MappedPages == 0ULL);
    assert(apple_usb4_dart_translate_iova(&kOps, &pool, &strict_dom, 0x10020000000ULL, &pa) == USB4_PCIE_ERR_UNMAPPED);

    assert(apple_usb4_dart_apciec_configure(&kMmio, &hw, hw.ApertureLen,
                                            AURA_USB4_IOMMU_STRICT, &id_dom, &strict_dom, &st) == USB4_PCIE_OK);
    assert(st.Active == 1u);
    assert(st.ActiveMode == AURA_USB4_IOMMU_STRICT);
    assert(st.MappedMiB == 0ULL);

    /* Explicitly map a 64 KiB DMA buffer in Strict mode, verify walk, then unmap */
    assert(apple_usb4_dart_map_range(&kOps, &pool, &strict_dom,
                                     0x10020000000ULL, 0x10030000000ULL, 0x10000ULL) == USB4_PCIE_OK);
    assert(strict_dom.MappedPages == 4ULL);
    assert(apple_usb4_dart_translate_iova(&kOps, &pool, &strict_dom, 0x10020008008ULL, &pa) == USB4_PCIE_OK);
    assert(pa == 0x10030008008ULL);
    assert(apple_usb4_dart_translate_iova(&kOps, &pool, &strict_dom, 0x10020010000ULL, &pa) == USB4_PCIE_ERR_UNMAPPED);
    assert(apple_usb4_dart_unmap_range(&kOps, &pool, &strict_dom, 0x10020000000ULL, 0x10000ULL) == USB4_PCIE_OK);
    assert(strict_dom.MappedPages == 0ULL);
    assert(apple_usb4_dart_translate_iova(&kOps, &pool, &strict_dom, 0x10020008008ULL, &pa) == USB4_PCIE_ERR_UNMAPPED);

    /* Inject simulated v2.4 DART fault and verify poll_faults detects & clears it */
    hw.Regs[USB4_DART_REG_V24_ERR_IRQ_STATUS / 4u] = 0x00000001u;
    assert(apple_usb4_dart_apciec_poll_faults(&kMmio, &hw, hw.ApertureLen, &st) == 1u);
    assert(st.FaultCount == 1u);
    assert(hw.Regs[USB4_DART_REG_V24_ERR_IRQ_STATUS / 4u] == 0u);

    /* Mode 3: DISABLED -> blocks all streams and clears TCR/TTBR */
    assert(apple_usb4_dart_apciec_configure(&kMmio, &hw, hw.ApertureLen,
                                            AURA_USB4_IOMMU_DISABLED, &id_dom, &strict_dom, &st) == USB4_PCIE_OK);
    assert(st.Active == 0u);
    assert(st.ActiveMode == AURA_USB4_IOMMU_DISABLED);
    assert(hw.EnabledStreamsLo == 0u);
    assert(hw.Regs[USB4_DART_REG_TCR(0u) / 4u] == 0u);
    assert(hw.Regs[USB4_DART_REG_TTBR(0u) / 4u] == 0u);

    /* Clean disable helper after active mode */
    assert(apple_usb4_dart_apciec_configure(&kMmio, &hw, hw.ApertureLen,
                                            AURA_USB4_IOMMU_IDENTITY, &id_dom, NULL, &st) == USB4_PCIE_OK);
    apple_usb4_dart_apciec_disable(&kMmio, &hw, hw.ApertureLen, &st);
    assert(st.Active == 0u && hw.EnabledStreamsLo == 0u);

    sim_pool_free(&pool);
}

static void test_egpu_rebar_negotiation(void)
{
    static const APPLE_USB4_MMIO_OPS kEcamOps = {
        sim_ecam_read32, sim_ecam_write32
    };

    AURA_USB4_PCIE_POLICY pol;
    apple_usb4_pcie_policy_init_defaults(0x8142u, &pol);
    const AURA_USB4_PORT_PCI_WINDOWS *j813_p0 = &pol.Ports[0]; /* 0x800000000 + 8 GiB */

    /* Case A: AMD 16 GiB eGPU with BAR0 (ReBAR) + BAR2 (2 MiB doorbell) in 8 GiB J813 aperture, ReBAR=ON
     * Must negotiate 4 GiB for BAR0 at 0x800000000 and pack BAR2 at 0x900000000 (zero overlap!). */
    SIM_ECAM ecam;
    SIM_PCI_DEV *gpu = sim_add_egpu_topology(&ecam, 1, 0);
    APPLE_USB4_PCIE_ENUM_RESULT res;
    assert(apple_usb4_pcie_enumerate_and_configure(&kEcamOps, &ecam, 0x1000000u,
                                                   j813_p0, 1u, &res) == USB4_PCIE_OK);
    assert(res.LinkUp == 1u);
    assert(res.BridgeCount == 3u);
    assert(res.EndpointCount == 2u); /* eGPU + HDMI audio */
    assert(res.EgpuPresent == 1u);
    assert(res.EgpuVendorId == 0x1002u && res.EgpuDeviceId == 0x744Cu);
    assert(res.EgpuBdf == ((3u << 8) | 0u));
    assert(res.EgpuRebarSupported == 1u);
    assert(res.EgpuRebarActive == 1u);
    assert(res.EgpuRebarMaxSupportedMiB == 16384u);
    assert(res.EgpuRebarBarSizeMiB == 4096u);
    assert(res.EgpuVramBarBase == 0x800000000ULL);
    assert(gpu->Bars[0].Size == 4096ULL * 1024ULL * 1024ULL);
    assert(gpu->Bars[0].Base == 0x800000000ULL);
    assert(gpu->Bars[2].Base == 0x900000000ULL);
    assert(gpu->Bars[5].Base == 0x00100000ULL);
    assert((gpu->Cfg[USB4_PCI_REG_COMMAND_STATUS / 4u] & (USB4_PCI_CMD_MEMORY | USB4_PCI_CMD_MASTER)) ==
           (USB4_PCI_CMD_MEMORY | USB4_PCI_CMD_MASTER));

    /* Verify Root Port (00:00.0) Type 1 bridge programmed exact Subordinate=3 and 64-bit Prefetchable Upper32 */
    SIM_PCI_DEV *rp = sim_ecam_find(&ecam, 0u, 0u, 0u);
    assert(((rp->Cfg[USB4_PCI_REG_BUS_NUMBERS / 4u] >> 16) & 0xFFu) == 3u);
    assert(rp->Cfg[USB4_PCI_REG_PREF_BASE_UPPER32 / 4u] == 0x00000008u);
    assert(rp->Cfg[USB4_PCI_REG_PREF_LIMIT_UPPER32 / 4u] == 0x00000009u);

    /* Case B: Single 64-bit BAR eGPU in 8 GiB J813 aperture, ReBAR=ON -> MUST negotiate full 8 GiB! */
    gpu = sim_add_egpu_topology(&ecam, 0, 0);
    assert(apple_usb4_pcie_enumerate_and_configure(&kEcamOps, &ecam, 0x1000000u,
                                                   j813_p0, 1u, &res) == USB4_PCIE_OK);
    assert(res.EgpuPresent == 1u);
    assert(res.EgpuRebarActive == 1u);
    assert(res.EgpuRebarBarSizeMiB == 8192u);
    assert(res.EgpuVramBarBase == 0x800000000ULL);
    assert(gpu->Bars[0].Size == 8192ULL * 1024ULL * 1024ULL);

    /* Case C: UEFI PCIe Resizable BAR = OFF -> MUST preserve power-on 256 MiB BAR size! */
    gpu = sim_add_egpu_topology(&ecam, 1, 0);
    assert(apple_usb4_pcie_enumerate_and_configure(&kEcamOps, &ecam, 0x1000000u,
                                                   j813_p0, 0u, &res) == USB4_PCIE_OK);
    assert(res.RebarPolicyEnabled == 0u);
    assert(res.EgpuPresent == 1u);
    assert(res.EgpuRebarSupported == 1u);
    assert(res.EgpuRebarActive == 0u);
    assert(res.EgpuRebarBarSizeMiB == 256u);
    assert(gpu->Bars[0].Size == 256ULL * 1024ULL * 1024ULL);
    assert(gpu->Bars[0].Base == 0x800000000ULL);
    assert(gpu->Bars[2].Base == 0x810000000ULL);

    /* Case D: Malformed cyclic Extended Capability chain -> must terminate cleanly with RebarSupported=0 */
    (void)sim_add_egpu_topology(&ecam, 1, 1);
    assert(apple_usb4_pcie_enumerate_and_configure(&kEcamOps, &ecam, 0x1000000u,
                                                   j813_p0, 1u, &res) == USB4_PCIE_OK);
    assert(res.EgpuPresent == 1u);
    assert(res.EgpuRebarSupported == 0u);
    assert(res.EgpuRebarActive == 0u);
    assert(res.EgpuRebarBarSizeMiB == 256u);
}

int main(void)
{
    test_handoff_policy_parsing();
    test_dart_apciec_all_four_modes();
    test_egpu_rebar_negotiation();
    printf("AppleUsb4PcieCoreTests: ALL PASSED (AUCT v1 policy, 4x dart-apciec IOMMU modes, eGPU ReBAR Cap 0x0015)\n");
    return 0;
}
