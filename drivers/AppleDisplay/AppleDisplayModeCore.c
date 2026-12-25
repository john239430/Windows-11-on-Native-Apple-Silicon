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

int asi_disp_timing_j313_fixed(uint32_t refresh_hz,
                                struct asi_disp_timing *out)
{
    if (refresh_hz != ASI_DISP_J414S_FALLBACK_REFRESH_HZ)
        return ASI_DISP_ERR_RANGE;
    return asi_disp_timing_mu_rb(ASI_DISP_J313_WIDTH, ASI_DISP_J313_HEIGHT,
                                  refresh_hz, out);
}

bool asi_disp_fb_is_j313_native(uint32_t width, uint32_t height,
                                uint32_t stride)
{
    return width == ASI_DISP_J313_WIDTH && height == ASI_DISP_J313_HEIGHT &&
           stride == ASI_DISP_J313_STRIDE;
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

uint32_t asi_disp_panel_notch_rows(uint32_t panel_w, uint32_t panel_h)
{
    uint32_t below_16_10;
    uint32_t diff;

    if (panel_w < 2560u || (panel_w & 15u) != 0u)
        return 0u;
    below_16_10 = (panel_w / 16u) * 10u;
    if (panel_h <= below_16_10)
        return 0u;
    diff = panel_h - below_16_10;
    if (diff < 32u || diff > 96u || (diff & 1u) != 0u)
        return 0u;
    return diff;
}

static void scaled_mode_try_append(struct asi_disp_mode_size *out,
                                   uint32_t *count, uint32_t max_out,
                                   uint32_t panel_w, uint32_t panel_h,
                                   uint32_t w, uint32_t h)
{
    uint32_t i;

    if (*count >= max_out || w < 640u || h < 480u)
        return;
    if ((w & 15u) != 0u || (h & 1u) != 0u)
        return;
    if (w > panel_w || h > panel_h || (w == panel_w && h == panel_h))
        return;
    if ((uint64_t)panel_w > (uint64_t)w * 4u ||
        (uint64_t)panel_h > (uint64_t)h * 4u)
        return;
    for (i = 0u; i < *count; i++) {
        if (out[i].width == w && out[i].height == h)
            return;
    }
    out[*count].width = w;
    out[*count].height = h;
    (*count)++;
}

static uint32_t scaled_height_for_aspect(uint32_t width, uint32_t panel_w,
                                         uint32_t panel_h)
{
    uint32_t h;

    if (panel_w == 0u || panel_h == 0u)
        return 0u;
    h = (uint32_t)(((uint64_t)width * (uint64_t)panel_h + panel_w / 2u) /
                   (uint64_t)panel_w);
    h = (h + 1u) & ~1u;
    if (h > panel_h)
        h = panel_h & ~1u;
    return h;
}

uint32_t asi_disp_scaled_modes_for_panel(uint32_t panel_w, uint32_t panel_h,
                                         struct asi_disp_mode_size *out,
                                         uint32_t max_out)
{
    static const uint32_t aspect_widths[] = { 2560u, 1920u, 1520u, 1280u };
    static const struct asi_disp_mode_size std_modes[] = {
        { 2560u, 1600u },
        { 2560u, 1440u },
        { 2048u, 1280u },
        { 1920u, 1200u },
        { 1920u, 1080u },
        { 1680u, 1050u },
        { 1600u, 900u  },
        { 1440u, 900u  },
        { 1280u, 800u  },
        { 1280u, 720u  },
    };
    uint32_t count = 0u;
    uint32_t notch_rows;
    uint32_t i;

    if (out == NULL || max_out == 0u || panel_w == 0u || panel_h == 0u)
        return 0u;
    /* Index 0 is always the native panel resolution. */
    out[count].width = panel_w;
    out[count].height = panel_h;
    count++;
    if (panel_w < 640u || panel_h < 480u)
        return count;
    /* On notched panels, expose the exact 16:10 below-notch native resolution
     * right after full native so Windows Display Settings can toggle the notch
     * area off/on without scaling blur (e.g. 3024x1890 on 3024x1964). */
    notch_rows = asi_disp_panel_notch_rows(panel_w, panel_h);
    if (notch_rows != 0u) {
        scaled_mode_try_append(out, &count, max_out, panel_w, panel_h,
                               panel_w, panel_h - notch_rows);
    }
    /* Emit native-aspect scaled modes first, then standard 16:10 / 16:9 modes,
     * keeping all entries 16-pixel width-aligned (64B DCP stride alignment). */
    for (i = 0u; i < sizeof(aspect_widths) / sizeof(aspect_widths[0]); i++) {
        uint32_t w = aspect_widths[i];
        uint32_t h = scaled_height_for_aspect(w, panel_w, panel_h);
        scaled_mode_try_append(out, &count, max_out, panel_w, panel_h, w, h);
    }
    for (i = 0u; i < sizeof(std_modes) / sizeof(std_modes[0]); i++) {
        scaled_mode_try_append(out, &count, max_out, panel_w, panel_h,
                               std_modes[i].width, std_modes[i].height);
    }
    return count;
}

bool asi_disp_mode_is_supported_for_panel(uint32_t panel_w, uint32_t panel_h,
                                          uint32_t width, uint32_t height)
{
    struct asi_disp_mode_size modes[ASI_DISP_MAX_SCALED_MODES];
    uint32_t count;
    uint32_t i;

    if (panel_w == 0u || panel_h == 0u || width == 0u || height == 0u)
        return false;
    if (width == panel_w && height == panel_h)
        return true;
    count = asi_disp_scaled_modes_for_panel(panel_w, panel_h, modes,
                                            ASI_DISP_MAX_SCALED_MODES);
    for (i = 0u; i < count; i++) {
        if (modes[i].width == width && modes[i].height == height)
            return true;
    }
    return false;
}

int asi_disp_compute_scaled_dst_rect(uint32_t src_w, uint32_t src_h,
                                     uint32_t panel_w, uint32_t panel_h,
                                     enum asi_disp_scaling scaling,
                                     struct asi_disp_rect *dst)
{
    uint32_t dw = 0u;
    uint32_t dh = 0u;
    uint32_t dx = 0u;
    uint32_t dy = 0u;
    uint32_t notch_rows;
    uint32_t active_h;
    bool notchless_mode;

    if (dst == NULL)
        return ASI_DISP_ERR_ARGUMENT;
    dst->x = 0u;
    dst->y = 0u;
    dst->width = 0u;
    dst->height = 0u;
    if (src_w == 0u || src_h == 0u || panel_w == 0u || panel_h == 0u ||
        src_w > panel_w || src_h > panel_h)
        return ASI_DISP_ERR_RANGE;

    if (src_w == panel_w && src_h == panel_h) {
        dst->x = 0u;
        dst->y = 0u;
        dst->width = panel_w;
        dst->height = panel_h;
        return ASI_DISP_OK;
    }

    notch_rows = asi_disp_panel_notch_rows(panel_w, panel_h);
    active_h = panel_h - notch_rows;
    /* On notched panels, 16:10 and wider modes (3024x1890, 2560x1600,
     * 2048x1280, 1920x1200, 1920x1080, 1680x1050, 1440x900, 1280x800, ...)
     * target the below-notch 16:10 active area so the camera band stays pure
     * black even if Windows commits STRETCHED. Modes taller than 16:10
     * (native-aspect modes like 2560x1662, 1920x1248) keep full-panel
     * scaling including the notch area. */
    notchless_mode = (notch_rows != 0u &&
                      (uint64_t)src_w * (uint64_t)active_h >=
                          (uint64_t)panel_w * (uint64_t)src_h);

    switch (scaling) {
    case ASI_DISP_SCALING_IDENTITY:
        return ASI_DISP_ERR_RANGE;
    case ASI_DISP_SCALING_CENTERED:
        dw = src_w;
        dh = src_h;
        dx = (panel_w - dw) / 2u;
        if (notch_rows != 0u && dh <= active_h)
            dy = notch_rows + (active_h - dh) / 2u;
        else
            dy = (panel_h - dh) / 2u;
        break;
    case ASI_DISP_SCALING_STRETCHED:
        if (notchless_mode) {
            dx = 0u;
            dy = notch_rows;
            dw = panel_w;
            dh = active_h;
        } else {
            dx = 0u;
            dy = 0u;
            dw = panel_w;
            dh = panel_h;
        }
        break;
    case ASI_DISP_SCALING_ASPECT_RATIO_CENTERED_MAX:
        if (notchless_mode) {
            dw = panel_w;
            dh = (uint32_t)(((uint64_t)panel_w * (uint64_t)src_h +
                             (uint64_t)src_w / 2u) /
                            (uint64_t)src_w);
            if (dh == 0u)
                dh = 1u;
            if (dh > active_h)
                dh = active_h;
            dx = 0u;
            dy = notch_rows + (active_h - dh) / 2u;
        } else if ((uint64_t)src_w * (uint64_t)panel_h >=
                   (uint64_t)panel_w * (uint64_t)src_h) {
            dw = panel_w;
            dh = (uint32_t)(((uint64_t)panel_w * (uint64_t)src_h +
                             (uint64_t)src_w / 2u) /
                            (uint64_t)src_w);
            if (dh == 0u)
                dh = 1u;
            if (dh > panel_h)
                dh = panel_h;
            dx = (panel_w - dw) / 2u;
            dy = (panel_h - dh) / 2u;
        } else {
            dh = panel_h;
            dw = (uint32_t)(((uint64_t)panel_h * (uint64_t)src_w +
                             (uint64_t)src_h / 2u) /
                            (uint64_t)src_h);
            if (dw == 0u)
                dw = 1u;
            if (dw > panel_w)
                dw = panel_w;
            dx = (panel_w - dw) / 2u;
            dy = (panel_h - dh) / 2u;
        }
        break;
    default:
        return ASI_DISP_ERR_RANGE;
    }

    /* DCP hardware scaler supports at most 2x downscale and 4x upscale. */
    if ((uint64_t)src_w > (uint64_t)dw * 2u ||
        (uint64_t)dw > (uint64_t)src_w * 4u ||
        (uint64_t)src_h > (uint64_t)dh * 2u ||
        (uint64_t)dh > (uint64_t)src_h * 4u ||
        (uint64_t)dx + (uint64_t)dw > (uint64_t)panel_w ||
        (uint64_t)dy + (uint64_t)dh > (uint64_t)panel_h)
        return ASI_DISP_ERR_RANGE;

    dst->x = dx;
    dst->y = dy;
    dst->width = dw;
    dst->height = dh;
    return ASI_DISP_OK;
}

int asi_disp_scale_cursor_rect(uint32_t src_w, uint32_t src_h,
                               const struct asi_disp_rect *primary_dst,
                               const struct asi_disp_rect *cursor_in_src,
                               struct asi_disp_rect *out_panel_dst)
{
    uint32_t x0, x1, y0, y1, w, h;

    if (primary_dst == NULL || cursor_in_src == NULL || out_panel_dst == NULL)
        return ASI_DISP_ERR_ARGUMENT;
    if (src_w == 0u || src_h == 0u ||
        primary_dst->width == 0u || primary_dst->height == 0u ||
        cursor_in_src->width == 0u || cursor_in_src->height == 0u ||
        (uint64_t)cursor_in_src->x + (uint64_t)cursor_in_src->width > src_w ||
        (uint64_t)cursor_in_src->y + (uint64_t)cursor_in_src->height > src_h)
        return ASI_DISP_ERR_RANGE;

    if (src_w == primary_dst->width && src_h == primary_dst->height) {
        out_panel_dst->x = primary_dst->x + cursor_in_src->x;
        out_panel_dst->y = primary_dst->y + cursor_in_src->y;
        out_panel_dst->width = cursor_in_src->width;
        out_panel_dst->height = cursor_in_src->height;
        return ASI_DISP_OK;
    }

    x0 = primary_dst->x +
         (uint32_t)(((uint64_t)cursor_in_src->x * (uint64_t)primary_dst->width) /
                    (uint64_t)src_w);
    x1 = primary_dst->x +
         (uint32_t)(((uint64_t)(cursor_in_src->x + cursor_in_src->width) *
                         (uint64_t)primary_dst->width +
                     (uint64_t)src_w - 1u) /
                    (uint64_t)src_w);
    if (x1 > primary_dst->x + primary_dst->width)
        x1 = primary_dst->x + primary_dst->width;
    w = (x1 > x0) ? (x1 - x0) : 1u;
    if ((uint64_t)w > (uint64_t)cursor_in_src->width * 4u)
        w = cursor_in_src->width * 4u;
    if (x0 + w > primary_dst->x + primary_dst->width)
        x0 = primary_dst->x + primary_dst->width - w;

    y0 = primary_dst->y +
         (uint32_t)(((uint64_t)cursor_in_src->y * (uint64_t)primary_dst->height) /
                    (uint64_t)src_h);
    y1 = primary_dst->y +
         (uint32_t)(((uint64_t)(cursor_in_src->y + cursor_in_src->height) *
                         (uint64_t)primary_dst->height +
                     (uint64_t)src_h - 1u) /
                    (uint64_t)src_h);
    if (y1 > primary_dst->y + primary_dst->height)
        y1 = primary_dst->y + primary_dst->height;
    h = (y1 > y0) ? (y1 - y0) : 1u;
    if ((uint64_t)h > (uint64_t)cursor_in_src->height * 4u)
        h = cursor_in_src->height * 4u;
    if (y0 + h > primary_dst->y + primary_dst->height)
        y0 = primary_dst->y + primary_dst->height - h;

    out_panel_dst->x = x0;
    out_panel_dst->y = y0;
    out_panel_dst->width = w;
    out_panel_dst->height = h;
    return ASI_DISP_OK;
}
