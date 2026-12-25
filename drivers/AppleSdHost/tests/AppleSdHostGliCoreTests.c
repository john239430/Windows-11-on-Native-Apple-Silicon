/* SPDX-License-Identifier: MIT */
#include "../AppleSdHostGliCore.h"

#include <stdio.h>
#include <string.h>

static int failures;

static void check(int condition, const char *message)
{
    if (!condition) {
        fprintf(stderr, "AppleSdHostGliCore: FAIL: %s\n", message);
        ++failures;
    }
}

static struct ntasi_gli9755_pll_snapshot fixture(void)
{
    struct ntasi_gli9755_pll_snapshot snapshot;

    snapshot.write_protect = UINT32_C(0x12345670);
    snapshot.pll = UINT32_C(0xa25ab155);
    snapshot.pllssc = UINT32_C(0xc5a51234);
    snapshot.misc = 0u;
    return snapshot;
}

static void test_50mhz(void)
{
    struct ntasi_gli9755_pll_snapshot snapshot = fixture();
    struct ntasi_gli9755_pll_plan plan;

    check(ntasi_gli9755_plan_clock(&plan, &snapshot, 50000u) ==
              NTASI_GLI9755_PLL_OK,
          "50 MHz plan succeeds");
    check(plan.write_protect_unlocked == UINT32_C(0x12345671) &&
              plan.write_protect_locked == UINT32_C(0x12345670),
          "write protection is bracketed without clobbering other bits");
    check((plan.pll_disabled & (NTASI_GLI9755_PLL_DIRECTION |
                                NTASI_GLI9755_PLL_SSC_ENABLE)) == 0u,
          "old PLL and SSC are disabled first");
    check((plan.pllssc_programmed & NTASI_GLI9755_PLLSSC_PPM_MASK) ==
              UINT32_C(0x51ec),
          "50 MHz SSC PPM is exact");
    check((plan.pll_final & NTASI_GLI9755_PLL_LDIV_MASK) == 0x244u &&
              ((plan.pll_final & NTASI_GLI9755_PLL_PDIV_MASK) >> 12) == 3u &&
              (plan.pll_final & NTASI_GLI9755_PLL_DIRECTION) != 0u,
          "50 MHz divider and direction are exact");
    check((plan.pll_final & NTASI_GLI9755_PLL_SSC_ENABLE) != 0u &&
              ((plan.pll_final & NTASI_GLI9755_PLL_SSC_STEP_MASK) >> 24) ==
                  0x0eu,
          "SSC enable and step follow the hardware policy");
}

static void test_ssc_off_and_ordinary_clock(void)
{
    struct ntasi_gli9755_pll_snapshot snapshot = fixture();
    struct ntasi_gli9755_pll_plan plan;

    snapshot.misc = NTASI_GLI9755_MISC_SSC_OFF;
    check(ntasi_gli9755_plan_clock(&plan, &snapshot, 50000u) ==
              NTASI_GLI9755_PLL_OK &&
              (plan.pll_final & NTASI_GLI9755_PLL_SSC_ENABLE) == 0u,
          "hardware SSC-off policy is preserved");
    check(ntasi_gli9755_plan_clock(&plan, &snapshot, 25000u) ==
              NTASI_GLI9755_PLL_OK &&
              plan.program_frequency == 0u &&
              plan.pll_final == plan.pll_disabled,
          "ordinary clock only disables the vendor PLL");
}

static void test_205mhz_and_rejections(void)
{
    struct ntasi_gli9755_pll_snapshot snapshot = fixture();
    struct ntasi_gli9755_pll_plan plan;

    check(ntasi_gli9755_plan_clock(&plan, &snapshot, 200000u) ==
              NTASI_GLI9755_PLL_OK &&
              plan.actual_khz == 205000u &&
              (plan.pll_final & NTASI_GLI9755_PLL_LDIV_MASK) == 0x246u,
          "SDR104 request selects the 205 MHz plan");
    check(ntasi_gli9755_plan_clock(&plan, &snapshot, 12345u) ==
              NTASI_GLI9755_PLL_ERR_FREQUENCY,
          "unknown clocks are rejected");
    check(ntasi_gli9755_plan_clock(NULL, &snapshot, 50000u) ==
              NTASI_GLI9755_PLL_ERR_ARGUMENT,
          "null plan is rejected");
}

static void test_vendor_init(void)
{
    struct ntasi_gli9755_vendor_snapshot snapshot;
    struct ntasi_gli9755_vendor_plan plan;

    snapshot.write_protect = UINT32_C(0x00000010);
    snapshot.peconf = UINT32_C(0x20007abc);
    snapshot.serdes = UINT32_C(0x12380456);

    check(ntasi_gli9755_plan_vendor_init(&plan, &snapshot, 1u, 1u) ==
              NTASI_GLI9755_PLL_OK,
          "vendor init with inverted CD/WP succeeds");
    check(plan.write_protect_unlocked == UINT32_C(0x00000011) &&
              plan.write_protect_locked == UINT32_C(0x00000010),
          "vendor init brackets WT bit 0 without clobbering other bits");
    check((plan.peconf_final & (NTASI_GLI9755_PECONF_LFCLK_MASK |
                                NTASI_GLI9755_PECONF_DMACLK)) == 0u,
          "vendor init clears LFCLK and DMACLK");
    check((plan.peconf_final & (NTASI_GLI9755_PECONF_INVERT_CD |
                                NTASI_GLI9755_PECONF_INVERT_WP)) ==
              (NTASI_GLI9755_PECONF_INVERT_CD |
               NTASI_GLI9755_PECONF_INVERT_WP),
          "vendor init sets inverted CD and WP bits");
    check((plan.peconf_final & UINT32_C(0x00000fff)) == UINT32_C(0x00000abc),
          "vendor init preserves unrelated PECONF bits");
    check((plan.serdes_final & NTASI_GLI9755_SERDES_SCP_DIS) == 0u &&
              plan.serdes_final == UINT32_C(0x12300456),
          "vendor init clears SCP_DIS without disturbing other SerDes bits");

    check(ntasi_gli9755_plan_vendor_init(&plan, &snapshot, 0u, 0u) ==
              NTASI_GLI9755_PLL_OK &&
              (plan.peconf_final & (NTASI_GLI9755_PECONF_INVERT_CD |
                                    NTASI_GLI9755_PECONF_INVERT_WP)) == 0u,
          "vendor init can clear CD/WP inversion when requested");

    snapshot.write_protect = UINT32_C(0xFFFFFFFF);
    check(ntasi_gli9755_plan_vendor_init(&plan, &snapshot, 1u, 1u) ==
              NTASI_GLI9755_PLL_ERR_ARGUMENT,
          "vendor init rejects dead all-ones extended config space");
}

int main(void)
{
    test_50mhz();
    test_ssc_off_and_ordinary_clock();
    test_205mhz_and_rejections();
    test_vendor_init();
    if (failures != 0)
        return 1;
    puts("AppleSdHostGliCore: PASS");
    return 0;
}
