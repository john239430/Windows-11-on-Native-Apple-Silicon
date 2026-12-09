/* SPDX-License-Identifier: MIT */
/*
 * AppleUsb4PcieCore.h - Freestanding Thunderbolt PCIe eGPU IOMMU (dart-apciec)
 * and PCIe Resizable BAR (Extended Capability 0x0015) Core.
 *
 * Pure C11 with zero Windows/kernel header dependencies so the exact same code
 * compiles into ARM64 AppleUsb4.sys (/W4 /WX /kernel) and host ASan/UBSan tests.
 */
#pragma once

#include <stddef.h>
#include <stdint.h>

#include "../AppleTypeC/AppleTypeCIoctl.h"

#ifdef __cplusplus
extern "C" {
#endif

/* -------------------------------------------------------------------------
 * Apple DART v2.x (dart,t8110 / T8142 v2.4) Register & PTE Constants
 * ------------------------------------------------------------------------- */

#define USB4_DART_APCIEC_PAGE_SIZE          0x4000ULL /* 16 KiB */
#define USB4_DART_APCIEC_PAGE_MASK          (USB4_DART_APCIEC_PAGE_SIZE - 1ULL)
#define USB4_DART_APCIEC_PTES_PER_TABLE     2048u     /* 16 KiB / 8 B */
#define USB4_DART_APCIEC_LEVEL_MASK         0x7FFu    /* 11 bits per level */
#define USB4_DART_APCIEC_MAX_SIDS           64u

#define USB4_DART_REG_PARAMS1               0x000u
#define USB4_DART_REG_PARAMS2               0x004u
#define USB4_DART_REG_PARAMS2_BYPASS        (1u << 0)
#define USB4_DART_REG_PARAMS2_CTC           (1u << 4)
#define USB4_DART_REG_PARAMS3               0x008u
#define USB4_DART_REG_PARAMS4               0x00Cu
#define USB4_DART_REG_TLB_CMD               0x080u
#define USB4_DART_REG_TLB_CMD_BUSY          (1u << 31)
#define USB4_DART_REG_TLB_CMD_V2            (1u << 15)
#define USB4_DART_REG_TLB_CMD_STT           (1u << 13)
#define USB4_DART_REG_TLB_CMD_FLUSH_ALL     0u
#define USB4_DART_REG_T8110_ERROR           0x100u
#define USB4_DART_REG_T8110_ERROR_FLAG      (1u << 31)
#define USB4_DART_REG_T8110_ERR_ADDR_LO     0x170u
#define USB4_DART_REG_T8110_ERR_ADDR_HI     0x174u
#define USB4_DART_REG_PROTECT               0x200u
#define USB4_DART_REG_UNPROTECT             0x204u
#define USB4_DART_REG_CTC_FLUSH             0x600u
#define USB4_DART_REG_TLB_BUSY2             0x604u
#define USB4_DART_REG_ENABLE_STREAMS(w)     (0xC00u + 4u * (w))
#define USB4_DART_REG_DISABLE_STREAMS(w)    (0xC20u + 4u * (w))
#define USB4_DART_REG_TCR(sid)              (0x1000u + 4u * (sid))
#define USB4_DART_REG_TCR_TRANSLATE         (1u << 0)
#define USB4_DART_REG_TCR_BYPASS_DART       (1u << 1)
#define USB4_DART_REG_TCR_BYPASS_DAPF       (1u << 2)
#define USB4_DART_REG_TCR_FOUR_LEVEL        (1u << 3)
#define USB4_DART_REG_TTBR(sid)             (0x1400u + 4u * (sid))
#define USB4_DART_REG_TTBR_VALID            (1u << 0)
#define USB4_DART_REG_V24_ERR_IRQ_ENABLE    0x4200u
#define USB4_DART_REG_V24_ERR_IRQ_STATUS    0x4204u
#define USB4_DART_REG_V24_MIN_LEN           0x4300u

#define USB4_DART2_PTE_VALID                1ULL
#define USB4_DART2_PTE_ADDR_SHIFT           4u
#define USB4_DART2_PTE_ADDR_MASK            0x0000003FFFFFFC00ULL
#define USB4_DART2_PTE_SUBPAGE_ALL          (0xFFFULL << 40)

/* -------------------------------------------------------------------------
 * PCIe Configuration Space & Resizable BAR Constants (PCIe Base Spec 7.8.6)
 * ------------------------------------------------------------------------- */

#define USB4_PCI_VENDOR_INVALID             0xFFFFu
#define USB4_PCI_CLASS_DISPLAY              0x03u
#define USB4_PCI_HEADER_TYPE_MASK           0x7Fu
#define USB4_PCI_HEADER_TYPE_ENDPOINT       0x00u
#define USB4_PCI_HEADER_TYPE_BRIDGE         0x01u
#define USB4_PCI_HEADER_MULTIFUNC           0x80u

#define USB4_PCI_REG_VENDOR_DEVICE          0x00u
#define USB4_PCI_REG_COMMAND_STATUS         0x04u
#define USB4_PCI_REG_CLASS_REV              0x08u
#define USB4_PCI_REG_HEADER_TYPE            0x0Cu
#define USB4_PCI_REG_BAR0                   0x10u
#define USB4_PCI_REG_BUS_NUMBERS            0x18u
#define USB4_PCI_REG_MEM_BASE_LIMIT         0x20u
#define USB4_PCI_REG_PREF_BASE_LIMIT        0x24u
#define USB4_PCI_REG_PREF_BASE_UPPER32      0x28u
#define USB4_PCI_REG_PREF_LIMIT_UPPER32     0x2Cu

#define USB4_PCI_CMD_IO                     (1u << 0)
#define USB4_PCI_CMD_MEMORY                 (1u << 1)
#define USB4_PCI_CMD_MASTER                 (1u << 2)

#define USB4_PCI_EXT_CAP_START              0x100u
#define USB4_PCI_EXT_CAP_ID_REBAR           0x0015u
#define USB4_PCI_EXT_CAP_MAX_STEPS          48u

#define USB4_PCIE_MAX_BRIDGES               16u
#define USB4_PCIE_MAX_ENDPOINTS             32u

/* Core return status codes */
#define USB4_PCIE_OK                        0
#define USB4_PCIE_ERR_INVALID_PARAM         (-1)
#define USB4_PCIE_ERR_NO_MEMORY             (-2)
#define USB4_PCIE_ERR_RANGE_UNSUPPORTED     (-3)
#define USB4_PCIE_ERR_HW_TIMEOUT            (-4)
#define USB4_PCIE_ERR_NO_DEVICE             (-5)
#define USB4_PCIE_ERR_UNMAPPED              (-6)

/* -------------------------------------------------------------------------
 * Callback Interfaces (MMIO, ECAM, and 16 KiB DART Page-Table Pool)
 * ------------------------------------------------------------------------- */

typedef struct _APPLE_USB4_MMIO_OPS {
    uint32_t (*read32)(void *ctx, uint32_t offset);
    void     (*write32)(void *ctx, uint32_t offset, uint32_t value);
} APPLE_USB4_MMIO_OPS;

typedef struct _APPLE_USB4_DART_TABLE_OPS {
    int       (*alloc_table)(void *ctx, uint64_t **out_va, uint64_t *out_pa);
    uint64_t *(*pa_to_va)(void *ctx, uint64_t pa);
    void      (*flush_cache)(void *ctx, void *va, size_t size);
} APPLE_USB4_DART_TABLE_OPS;

/* -------------------------------------------------------------------------
 * DART-APCIEC IOMMU Domain & Active Hardware State
 * ------------------------------------------------------------------------- */

typedef struct _APPLE_USB4_DART_DOMAIN {
    uint64_t *RootVa;
    uint64_t  RootPa;
    uint8_t   FourLevel;
    uint8_t   PaWidth;
    uint8_t   VaWidth;
    uint8_t   Reserved;
    uint32_t  TablesAllocated;
    uint64_t  MappedPages;
} APPLE_USB4_DART_DOMAIN;

typedef struct _APPLE_USB4_DART_APCIEC_STATE {
    uint8_t   RequestedMode;
    uint8_t   ActiveMode;
    uint8_t   Active;
    uint8_t   BypassFallback;
    uint8_t   FourLevel;
    uint8_t   IsV24;
    uint8_t   VerMaj;
    uint8_t   VerMin;
    uint32_t  NumSids;
    uint32_t  VaWidth;
    uint32_t  PaWidth;
    uint32_t  TtbrVal;
    uint32_t  TcrVal;
    uint32_t  SidMaskLo;
    uint32_t  SidMaskHi;
    uint32_t  FaultCount;
    uint64_t  LastFaultAddr;
    uint64_t  MappedMiB;
} APPLE_USB4_DART_APCIEC_STATE;

/* -------------------------------------------------------------------------
 * PCIe eGPU Enumeration & Resizable BAR Result
 * ------------------------------------------------------------------------- */

typedef struct _APPLE_USB4_PCIE_ENUM_RESULT {
    uint32_t  RootId;
    uint32_t  DownstreamId;
    uint8_t   LinkUp;
    uint8_t   BridgeCount;
    uint8_t   EndpointCount;
    uint8_t   RebarPolicyEnabled;

    uint8_t   EgpuPresent;
    uint8_t   EgpuRebarSupported;
    uint8_t   EgpuRebarActive;
    uint8_t   EgpuRebarBarIndex;
    uint16_t  EgpuBdf;              /* (Bus << 8) | (Dev << 3) | Func */
    uint16_t  EgpuVendorId;
    uint16_t  EgpuDeviceId;
    uint16_t  Reserved0;
    uint32_t  EgpuClassCode;        /* (BaseClass << 16) | (SubClass << 8) | ProgIf */
    uint32_t  EgpuRebarBarSizeMiB;
    uint32_t  EgpuRebarMaxSupportedMiB;
    uint64_t  EgpuVramBarBase;
    uint64_t  AssignedMmio64Base;
    uint64_t  AssignedMmio64Limit;
    uint32_t  AssignedMmio32Base;
    uint32_t  AssignedMmio32Limit;
} APPLE_USB4_PCIE_ENUM_RESULT;

/* -------------------------------------------------------------------------
 * Public API
 * ------------------------------------------------------------------------- */

void apple_usb4_pcie_policy_init_defaults(
    uint32_t               chip_id,
    AURA_USB4_PCIE_POLICY *out_policy
);

int apple_usb4_extract_pcie_policy(
    const uint8_t         *handoff,
    uint32_t               handoff_len,
    uint32_t               chip_id,
    AURA_USB4_PCIE_POLICY *out_policy,
    uint8_t               *out_from_handoff
);

uint32_t apple_usb4_dart_calc_identity_table_count(
    uint64_t dram_base,
    uint64_t dram_size,
    uint8_t  four_level
);

int apple_usb4_dart_build_identity_domain(
    const APPLE_USB4_DART_TABLE_OPS *ops,
    void                            *ops_ctx,
    uint64_t                         dram_base,
    uint64_t                         dram_size,
    uint8_t                          pa_width,
    uint8_t                          va_width,
    APPLE_USB4_DART_DOMAIN          *out_domain
);

int apple_usb4_dart_init_strict_domain(
    const APPLE_USB4_DART_TABLE_OPS *ops,
    void                            *ops_ctx,
    uint8_t                          four_level,
    uint8_t                          pa_width,
    uint8_t                          va_width,
    APPLE_USB4_DART_DOMAIN          *out_domain
);

int apple_usb4_dart_map_range(
    const APPLE_USB4_DART_TABLE_OPS *ops,
    void                            *ops_ctx,
    APPLE_USB4_DART_DOMAIN          *domain,
    uint64_t                         iova,
    uint64_t                         phys_addr,
    uint64_t                         size
);

int apple_usb4_dart_unmap_range(
    const APPLE_USB4_DART_TABLE_OPS *ops,
    void                            *ops_ctx,
    APPLE_USB4_DART_DOMAIN          *domain,
    uint64_t                         iova,
    uint64_t                         size
);

int apple_usb4_dart_translate_iova(
    const APPLE_USB4_DART_TABLE_OPS *ops,
    void                            *ops_ctx,
    const APPLE_USB4_DART_DOMAIN    *domain,
    uint64_t                         iova,
    uint64_t                        *out_pa
);

int apple_usb4_dart_apciec_flush_tlb(
    const APPLE_USB4_MMIO_OPS *mmio,
    void                      *mmio_ctx,
    uint32_t                   dart_len,
    uint8_t                    ver_maj,
    uint8_t                    ver_min
);

int apple_usb4_dart_apciec_configure(
    const APPLE_USB4_MMIO_OPS    *mmio,
    void                         *mmio_ctx,
    uint32_t                      dart_len,
    uint8_t                       requested_mode,
    const APPLE_USB4_DART_DOMAIN *identity_domain,
    const APPLE_USB4_DART_DOMAIN *strict_domain,
    APPLE_USB4_DART_APCIEC_STATE *out_state
);

void apple_usb4_dart_apciec_disable(
    const APPLE_USB4_MMIO_OPS    *mmio,
    void                         *mmio_ctx,
    uint32_t                      dart_len,
    APPLE_USB4_DART_APCIEC_STATE *state
);

uint32_t apple_usb4_dart_apciec_poll_faults(
    const APPLE_USB4_MMIO_OPS    *mmio,
    void                         *mmio_ctx,
    uint32_t                      dart_len,
    APPLE_USB4_DART_APCIEC_STATE *state
);

int apple_usb4_pcie_enumerate_and_configure(
    const APPLE_USB4_MMIO_OPS        *ecam,
    void                             *ecam_ctx,
    uint32_t                          ecam_len,
    const AURA_USB4_PORT_PCI_WINDOWS *port_win,
    uint8_t                           rebar_enable,
    APPLE_USB4_PCIE_ENUM_RESULT      *out_result
);

#ifdef __cplusplus
}
#endif
