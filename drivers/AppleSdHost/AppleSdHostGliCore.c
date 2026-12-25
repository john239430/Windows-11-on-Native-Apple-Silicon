/* SPDX-License-Identifier: MIT */
#include "AppleSdHostGliCore.h"

#include <string.h>

static uint32_t field(uint32_t value, uint32_t mask, uint32_t shift)
{
    return (value << shift) & mask;
}

int ntasi_gli9755_plan_vendor_init(
    struct ntasi_gli9755_vendor_plan *plan,
    const struct ntasi_gli9755_vendor_snapshot *snapshot,
    uint8_t invert_cd,
    uint8_t invert_wp)
{
    uint32_t peconf;

    if (plan == NULL || snapshot == NULL ||
        snapshot->write_protect == UINT32_C(0xFFFFFFFF) ||
        snapshot->peconf == UINT32_C(0xFFFFFFFF) ||
        snapshot->serdes == UINT32_C(0xFFFFFFFF))
        return NTASI_GLI9755_PLL_ERR_ARGUMENT;

    memset(plan, 0, sizeof(*plan));
    plan->write_protect_unlocked =
        snapshot->write_protect | NTASI_GLI9755_WT_ENABLE;
    plan->write_protect_locked =
        plan->write_protect_unlocked & ~NTASI_GLI9755_WT_ENABLE;

    peconf = snapshot->peconf & ~(NTASI_GLI9755_PECONF_LFCLK_MASK |
                                  NTASI_GLI9755_PECONF_DMACLK |
                                  NTASI_GLI9755_PECONF_INVERT_CD |
                                  NTASI_GLI9755_PECONF_INVERT_WP);
    if (invert_cd != 0u)
        peconf |= NTASI_GLI9755_PECONF_INVERT_CD;
    if (invert_wp != 0u)
        peconf |= NTASI_GLI9755_PECONF_INVERT_WP;
    plan->peconf_final = peconf;
    plan->serdes_final = snapshot->serdes & ~NTASI_GLI9755_SERDES_SCP_DIS;
    return NTASI_GLI9755_PLL_OK;
}

int ntasi_gli9755_plan_clock(
    struct ntasi_gli9755_pll_plan *plan,
    const struct ntasi_gli9755_pll_snapshot *snapshot,
    uint32_t requested_khz)
{
    uint32_t ldiv = 0u;
    uint32_t pdiv = 0u;
    uint32_t step = 0u;
    uint32_t ppm = 0u;
    uint32_t actual = requested_khz;
    uint32_t pll;
    uint32_t ssc;
    uint32_t ssc_enable;
    int program = 0;

    if (plan == NULL || snapshot == NULL)
        return NTASI_GLI9755_PLL_ERR_ARGUMENT;

    switch (requested_khz) {
    case 0u:
    case 25000u:
        break;
    case 50000u:
        ldiv = 0x244u;
        pdiv = 3u;
        step = 0x0eu;
        ppm = 0x51ecu;
        program = 1;
        break;
    case 100000u:
        ldiv = 0x244u;
        pdiv = 1u;
        step = 0x0eu;
        ppm = 0x51ecu;
        program = 1;
        break;
    case 200000u:
    case 205000u:
        ldiv = 0x246u;
        pdiv = 0u;
        step = 0x0fu;
        ppm = 0x5a1du;
        actual = 205000u;
        program = 1;
        break;
    default:
        return NTASI_GLI9755_PLL_ERR_FREQUENCY;
    }

    memset(plan, 0, sizeof(*plan));
    plan->write_protect_unlocked =
        snapshot->write_protect | NTASI_GLI9755_WT_ENABLE;
    plan->write_protect_locked =
        plan->write_protect_unlocked & ~NTASI_GLI9755_WT_ENABLE;
    plan->requested_khz = requested_khz;
    plan->actual_khz = actual;

    pll = snapshot->pll &
          ~(NTASI_GLI9755_PLL_DIRECTION | NTASI_GLI9755_PLL_SSC_ENABLE);
    plan->pll_disabled = pll;
    plan->pllssc_programmed = snapshot->pllssc;
    plan->pll_ssc_programmed = pll;
    plan->pll_final = pll;
    if (!program)
        return NTASI_GLI9755_PLL_OK;

    ssc_enable = (snapshot->misc & NTASI_GLI9755_MISC_SSC_OFF) == 0u
                     ? NTASI_GLI9755_PLL_SSC_ENABLE
                     : 0u;
    ssc = (snapshot->pllssc & ~NTASI_GLI9755_PLLSSC_PPM_MASK) | ppm;
    pll &= ~(NTASI_GLI9755_PLL_SSC_STEP_MASK |
             NTASI_GLI9755_PLL_SSC_ENABLE);
    pll |= field(step, NTASI_GLI9755_PLL_SSC_STEP_MASK, 24u) | ssc_enable;

    plan->pllssc_programmed = ssc;
    plan->pll_ssc_programmed = pll;
    pll &= ~(NTASI_GLI9755_PLL_LDIV_MASK |
             NTASI_GLI9755_PLL_PDIV_MASK |
             NTASI_GLI9755_PLL_DIRECTION);
    pll |= field(ldiv, NTASI_GLI9755_PLL_LDIV_MASK, 0u) |
           field(pdiv, NTASI_GLI9755_PLL_PDIV_MASK, 12u) |
           NTASI_GLI9755_PLL_DIRECTION;
    plan->pll_final = pll;
    plan->program_frequency = 1u;
    return NTASI_GLI9755_PLL_OK;
}
