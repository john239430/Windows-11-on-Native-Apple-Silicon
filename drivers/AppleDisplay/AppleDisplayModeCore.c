/* SPDX-License-Identifier: MIT */
/* See AppleDisplayModeCore.h for provenance and scope. */

#include "AppleDisplayModeCore.h"

/* EDID DTD field widths (EDID 1.4, detailed timing descriptor). */
#define DTD_MAX_ACTIVE 0xFFFu /* 12 bits */
#define DTD_MAX_BLANK  0xFFFu /* 12 bits */
#define DTD_MAX_HPORCH 0x3FFu /* 10 bits */
#define DTD_MAX_VPORCH 0x3Fu  /* 6 bits */
#define TIMING_MAX_PCLK_10KHZ (UINT32_MAX / 10000u)

/* Mu SimpleFbDxe reduced-blanking constants (SimpleFbDxe.c:192-196, 227-244,
 * Mu clone mu-j414s-10core-alias37 commit 62e52ef). */
#define MU_RB_HBLANK 80u
#define MU_RB_HFRONT 24u
#define MU_RB_HSYNC  32u
#define MU_RB_VBLANK 24u
#define MU_RB_VFRONT 3u
#define MU_RB_VSYNC  6u

int asi_disp_timing_validate(const struct asi_disp_timing *t)
{
    if (t == NULL)
        return ASI_DISP_ERR_ARGUMENT;
    if (t->pclk_10khz == 0 || t->hactive == 0 || t->vactive == 0)
        return ASI_DISP_ERR_RANGE;
    if (t->hactive > DTD_MAX_ACTIVE || t->hblank > DTD_MAX_BLANK ||
        t->vactive > DTD_MAX_ACTIVE || t->vblank > DTD_MAX_BLANK)
        return ASI_DISP_ERR_RANGE;
    if (t->hfront > DTD_MAX_HPORCH || t->hsync > DTD_MAX_HPORCH ||
        t->vfront > DTD_MAX_VPORCH || t->vsync > DTD_MAX_VPORCH)
        return ASI_DISP_ERR_RANGE;
    if (t->pclk_10khz > TIMING_MAX_PCLK_10KHZ)
        return ASI_DISP_ERR_RANGE;
    if ((uint32_t)t->hfront + t->hsync > t->hblank)
        return ASI_DISP_ERR_RANGE;
    if ((uint32_t)t->vfront + t->vsync > t->vblank)
        return ASI_DISP_ERR_RANGE;
    return ASI_DISP_OK;
}

int asi_disp_timing_htotal(const struct asi_disp_timing *t, uint32_t *out)
{
    int rc = asi_disp_timing_validate(t);

    if (rc != ASI_DISP_OK)
        return rc;
    if (out == NULL)
        return ASI_DISP_ERR_ARGUMENT;
    *out = (uint32_t)t->hactive + t->hblank;
    return ASI_DISP_OK;
}

int asi_disp_timing_vtotal(const struct asi_disp_timing *t, uint32_t *out)
{
    int rc = asi_disp_timing_validate(t);

    if (rc != ASI_DISP_OK)
        return rc;
    if (out == NULL)
        return ASI_DISP_ERR_ARGUMENT;
    *out = (uint32_t)t->vactive + t->vblank;
    return ASI_DISP_OK;
}

int asi_disp_timing_refresh_millihz(const struct asi_disp_timing *t, uint32_t *out)
{
    uint32_t htotal;
    uint32_t vtotal;
    uint64_t hz_x1000;
    int rc;

    if (out == NULL)
        return ASI_DISP_ERR_ARGUMENT;
    rc = asi_disp_timing_htotal(t, &htotal);
    if (rc != ASI_DISP_OK)
        return rc;
    rc = asi_disp_timing_vtotal(t, &vtotal);
    if (rc != ASI_DISP_OK)
        return rc;

    /* pclk_10khz <= UINT32_MAX / 10_000, so the 64-bit intermediate remains
     * comfortably below UINT64_MAX. htotal*vtotal >= 1 by validate(). */
    hz_x1000 = ((uint64_t)t->pclk_10khz * 10000u * 1000u) /
               ((uint64_t)htotal * vtotal);
    if (hz_x1000 > UINT32_MAX)
        return ASI_DISP_ERR_RANGE;
    *out = (uint32_t)hz_x1000;
    return ASI_DISP_OK;
}

int asi_disp_timing_vsync_ratio(const struct asi_disp_timing *t, uint32_t *num,
                                  uint32_t *den)
{
    uint32_t htotal;
    uint32_t vtotal;
    uint64_t hz;
    int rc;

    if (num == NULL || den == NULL)
        return ASI_DISP_ERR_ARGUMENT;
    rc = asi_disp_timing_htotal(t, &htotal);
    if (rc != ASI_DISP_OK)
        return rc;
    rc = asi_disp_timing_vtotal(t, &vtotal);
    if (rc != ASI_DISP_OK)
        return rc;

    hz = (uint64_t)t->pclk_10khz * 10000u;
    if (hz > UINT32_MAX)
        return ASI_DISP_ERR_RANGE;
    *num = (uint32_t)hz;
    *den = htotal * vtotal; /* both <= 0x1FFE by validate(): no overflow */
    return ASI_DISP_OK;
}

int asi_disp_timing_period_100ns(const struct asi_disp_timing *t,
                                  uint32_t *out)
{
    uint32_t numerator;
    uint32_t denominator;
    uint64_t scaled;
    uint64_t rounded;
    int rc;

    if (out == NULL)
        return ASI_DISP_ERR_ARGUMENT;
    rc = asi_disp_timing_vsync_ratio(t, &numerator, &denominator);
    if (rc != ASI_DISP_OK)
        return rc;

    /* period_100ns = 10,000,000 * denominator / numerator.  Round to the
     * nearest 100 ns; adding half the divisor is safe because denominator is
     * bounded by the validated 13-bit totals. */
    scaled = UINT64_C(10000000) * denominator;
    rounded = (scaled + numerator / 2u) / numerator;
    if (rounded == 0 || rounded > UINT32_MAX)
        return ASI_DISP_ERR_RANGE;
    *out = (uint32_t)rounded;
    return ASI_DISP_OK;
}

int asi_disp_fixed_refresh_period_100ns(uint32_t refresh_hz,
                                        uint32_t *out)
{
    uint64_t rounded;

    if (out == NULL)
        return ASI_DISP_ERR_ARGUMENT;
    if (refresh_hz == 0)
        return ASI_DISP_ERR_RANGE;
    rounded = (UINT64_C(10000000) + refresh_hz / 2u) / refresh_hz;
    if (rounded == 0 || rounded > UINT32_MAX)
        return ASI_DISP_ERR_RANGE;
    *out = (uint32_t)rounded;
    return ASI_DISP_OK;
}

int asi_disp_fps_16_16(uint32_t refresh_hz, uint32_t *out)
{
    if (out == NULL)
        return ASI_DISP_ERR_ARGUMENT;
    if (refresh_hz == 0 || refresh_hz > 0xFFFFu)
        return ASI_DISP_ERR_RANGE;
    *out = refresh_hz << 16;
    return ASI_DISP_OK;
}

int asi_disp_timing_mu_rb(uint32_t width, uint32_t height, uint32_t refresh_hz,
                            struct asi_disp_timing *out)
{
    uint64_t pclk_10khz;

    if (out == NULL)
        return ASI_DISP_ERR_ARGUMENT;
    if (width == 0 || height == 0 || refresh_hz == 0)
        return ASI_DISP_ERR_RANGE;
    if (width > DTD_MAX_ACTIVE || height > DTD_MAX_ACTIVE)
        return ASI_DISP_ERR_RANGE;

    /* SimpleFbDxe.c:196: Clock10Khz = ((W + HBlank) * (H + VBlank) * rate)
     * / 10000 -- integer truncation, reproduced exactly. */
    pclk_10khz = ((uint64_t)(width + MU_RB_HBLANK) * (height + MU_RB_VBLANK) *
                  refresh_hz) /
                 10000u;
    if (pclk_10khz == 0 || pclk_10khz > TIMING_MAX_PCLK_10KHZ)
        return ASI_DISP_ERR_RANGE;

    out->pclk_10khz = (uint32_t)pclk_10khz;
    out->hactive = (uint16_t)width;
    out->hblank = MU_RB_HBLANK;
    out->hfront = MU_RB_HFRONT;
    out->hsync = MU_RB_HSYNC;
    out->vactive = (uint16_t)height;
    out->vblank = MU_RB_VBLANK;
    out->vfront = MU_RB_VFRONT;
    out->vsync = MU_RB_VSYNC;
    out->hpol_positive = true;
    out->vpol_positive = true;
    return asi_disp_timing_validate(out);
}

int asi_disp_timing_j414s_native(struct asi_disp_timing *out)
{
    return asi_disp_timing_mu_rb(ASI_DISP_J414S_WIDTH, ASI_DISP_J414S_HEIGHT,
                                   ASI_DISP_J414S_REFRESH_HZ, out);
}

int asi_disp_timing_j414s_fixed(uint32_t refresh_hz,
                                 struct asi_disp_timing *out)
{
    if (refresh_hz != ASI_DISP_J414S_FALLBACK_REFRESH_HZ &&
        refresh_hz != ASI_DISP_J414S_REFRESH_HZ) {
        return ASI_DISP_ERR_RANGE;
    }
    return asi_disp_timing_mu_rb(ASI_DISP_J414S_WIDTH,
                                  ASI_DISP_J414S_HEIGHT,
                                  refresh_hz, out);
}

int asi_disp_timing_j813_fixed(uint32_t refresh_hz,
                                struct asi_disp_timing *out)
{
    if (refresh_hz != ASI_DISP_J414S_FALLBACK_REFRESH_HZ)
        return ASI_DISP_ERR_RANGE;
    return asi_disp_timing_mu_rb(ASI_DISP_J813_WIDTH, ASI_DISP_J813_HEIGHT,
                                  refresh_hz, out);
}

bool asi_disp_fb_is_j813_native(uint32_t width, uint32_t height,
                                uint32_t stride)
{
    return width == ASI_DISP_J813_WIDTH && height == ASI_DISP_J813_HEIGHT &&
           stride == ASI_DISP_J813_STRIDE;
}

int asi_disp_timing_j815_fixed(uint32_t refresh_hz,
                                struct asi_disp_timing *out)
{
    if (refresh_hz != ASI_DISP_J414S_FALLBACK_REFRESH_HZ)
        return ASI_DISP_ERR_RANGE;
    return asi_disp_timing_mu_rb(ASI_DISP_J815_WIDTH, ASI_DISP_J815_HEIGHT,
                                  refresh_hz, out);
}

bool asi_disp_fb_is_j815_native(uint32_t width, uint32_t height,
                                uint32_t stride)
{
    return width == ASI_DISP_J815_WIDTH && height == ASI_DISP_J815_HEIGHT &&
           stride == ASI_DISP_J815_STRIDE;
}

int asi_disp_timing_j516c_fixed(uint32_t refresh_hz,
                                 struct asi_disp_timing *out)
{
    if (refresh_hz != ASI_DISP_J414S_FALLBACK_REFRESH_HZ &&
        refresh_hz != ASI_DISP_J414S_REFRESH_HZ)
        return ASI_DISP_ERR_RANGE;
    return asi_disp_timing_mu_rb(ASI_DISP_J516C_WIDTH, ASI_DISP_J516C_HEIGHT,
                                  refresh_hz, out);
}

bool asi_disp_fb_is_j516c_native(uint32_t width, uint32_t height,
                                 uint32_t stride)
{
    return width == ASI_DISP_J516C_WIDTH && height == ASI_DISP_J516C_HEIGHT &&
           stride == ASI_DISP_J516C_STRIDE;
}

int asi_disp_j414s_select_fixed_refresh(bool takeover_active,
                                         bool iomfb_ready,
                                         bool fixed_120_enabled,
                                         uint32_t selected_fps_16_16,
                                         uint32_t *refresh_hz)
{
    uint32_t expected_fps;

    if (refresh_hz == NULL)
        return ASI_DISP_ERR_ARGUMENT;
    if (!takeover_active) {
        *refresh_hz = ASI_DISP_J414S_FALLBACK_REFRESH_HZ;
        return ASI_DISP_OK;
    }
    expected_fps = iomfb_ready && fixed_120_enabled
                       ? ASI_DISP_J414S_NATIVE_FPS_16_16
                       : ASI_DISP_J414S_FALLBACK_FPS_16_16;
    /* Tolerance, not equality: the firmware's own rate carries a fractional
     * part (see ASI_DISP_FPS_TOLERANCE_16_16). */
    if (!asi_disp_fps_matches_hz(selected_fps_16_16, expected_fps >> 16))
        return ASI_DISP_ERR_RANGE;
    return asi_disp_j414s_refresh_from_selected_fps(selected_fps_16_16,
                                                     refresh_hz);
}

int asi_disp_j414s_refresh_from_selected_fps(
    uint32_t selected_fps_16_16, uint32_t *refresh_hz)
{
    if (refresh_hz == NULL)
        return ASI_DISP_ERR_ARGUMENT;
    if (asi_disp_fps_matches_hz(selected_fps_16_16,
                                ASI_DISP_J414S_FALLBACK_REFRESH_HZ)) {
        *refresh_hz = ASI_DISP_J414S_FALLBACK_REFRESH_HZ;
        return ASI_DISP_OK;
    }
    if (asi_disp_fps_matches_hz(selected_fps_16_16,
                                ASI_DISP_J414S_REFRESH_HZ)) {
        *refresh_hz = ASI_DISP_J414S_REFRESH_HZ;
        return ASI_DISP_OK;
    }
    return ASI_DISP_ERR_RANGE;
}

int asi_disp_fb_validate(uint32_t width, uint32_t height, uint32_t stride,
                           uint64_t region_size)
{
    uint64_t size;

    if (width == 0 || height == 0)
        return ASI_DISP_ERR_RANGE;
    /* SimpleFbDxe.c:289-296: stride >= width * 4 and stride % 4 == 0. */
    if ((uint64_t)stride < (uint64_t)width * 4u)
        return ASI_DISP_ERR_RANGE;
    if ((stride % 4u) != 0)
        return ASI_DISP_ERR_RANGE;
    size = (uint64_t)stride * height;
    if (region_size != 0 && size > region_size)
        return ASI_DISP_ERR_RANGE;
    return ASI_DISP_OK;
}

bool asi_disp_fb_is_j414s_native(uint32_t width, uint32_t height, uint32_t stride)
{
    return width == ASI_DISP_J414S_WIDTH && height == ASI_DISP_J414S_HEIGHT &&
           stride == ASI_DISP_J414S_STRIDE;
}
