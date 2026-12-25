/* SPDX-License-Identifier: MIT */
#ifndef NTASI_APPLE_SDHOST_GLI_CORE_H
#define NTASI_APPLE_SDHOST_GLI_CORE_H

#include <stdint.h>

#define NTASI_GLI9755_WT_ENABLE          UINT32_C(0x00000001)
#define NTASI_GLI9755_PECONF_LFCLK_MASK  UINT32_C(0x00007000)
#define NTASI_GLI9755_PECONF_DMACLK      UINT32_C(0x20000000)
#define NTASI_GLI9755_PECONF_INVERT_CD   UINT32_C(0x40000000)
#define NTASI_GLI9755_PECONF_INVERT_WP   UINT32_C(0x80000000)
#define NTASI_GLI9755_SERDES_SCP_DIS     UINT32_C(0x00080000)
#define NTASI_GLI9755_PLL_LDIV_MASK      UINT32_C(0x000003ff)
#define NTASI_GLI9755_PLL_PDIV_MASK      UINT32_C(0x00007000)
#define NTASI_GLI9755_PLL_DIRECTION      UINT32_C(0x00008000)
#define NTASI_GLI9755_PLL_SSC_STEP_MASK  UINT32_C(0x1f000000)
#define NTASI_GLI9755_PLL_SSC_ENABLE     UINT32_C(0x80000000)
#define NTASI_GLI9755_PLLSSC_PPM_MASK    UINT32_C(0x0000ffff)
#define NTASI_GLI9755_MISC_SSC_OFF       UINT32_C(0x04000000)

enum ntasi_gli9755_pll_status {
    NTASI_GLI9755_PLL_OK = 0,
    NTASI_GLI9755_PLL_ERR_ARGUMENT = -140,
    NTASI_GLI9755_PLL_ERR_FREQUENCY = -141,
};

struct ntasi_gli9755_vendor_snapshot {
    uint32_t write_protect;
    uint32_t peconf;
    uint32_t serdes;
};

struct ntasi_gli9755_vendor_plan {
    uint32_t write_protect_unlocked;
    uint32_t write_protect_locked;
    uint32_t peconf_final;
    uint32_t serdes_final;
};

struct ntasi_gli9755_pll_snapshot {
    uint32_t write_protect;
    uint32_t pll;
    uint32_t pllssc;
    uint32_t misc;
};

struct ntasi_gli9755_pll_plan {
    uint32_t write_protect_unlocked;
    uint32_t pll_disabled;
    uint32_t pllssc_programmed;
    uint32_t pll_ssc_programmed;
    uint32_t pll_final;
    uint32_t write_protect_locked;
    uint32_t requested_khz;
    uint32_t actual_khz;
    uint8_t program_frequency;
};

/*
 * Derive the GL9755 vendor hardware setting transition: unlock WT (0x800),
 * program card-detect/write-protect polarity and clear LFCLK/DMACLK in PECONF
 * (0x44), enable short-circuit protection by clearing SCP_DIS in SerDes (0x70),
 * and re-lock WT.
 */
int ntasi_gli9755_plan_vendor_init(
    struct ntasi_gli9755_vendor_plan *plan,
    const struct ntasi_gli9755_vendor_snapshot *snapshot,
    uint8_t invert_cd,
    uint8_t invert_wp);

/*
 * Derive the exact protected-register transition used by GL9755. The caller
 * performs PCI config reads/writes and the mandatory 1 ms PLL-settle delay.
 * Ordinary 25 MHz mode only disables the vendor PLL; 50/100/205 MHz use the
 * same LDIV/PDIV/SSC constants as Linux's GL9755 implementation.
 */
int ntasi_gli9755_plan_clock(
    struct ntasi_gli9755_pll_plan *plan,
    const struct ntasi_gli9755_pll_snapshot *snapshot,
    uint32_t requested_khz);

#endif
