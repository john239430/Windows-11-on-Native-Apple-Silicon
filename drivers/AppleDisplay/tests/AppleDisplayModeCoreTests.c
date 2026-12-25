/* SPDX-License-Identifier: MIT */
#include "../AppleDisplayModeCore.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void check(int cond, const char *what)
{
    if (!cond) {
        printf("apple-display-mode: FAIL: %s\n", what);
        exit(1);
    }
}

/* ---- Pinned J414s geometry constants (WIP.md display note,
 * tools/m1n1-windows-debug.py:4264-4269) ---- */

static void test_pinned_geometry(void)
{
    check(ASI_DISP_J414S_WIDTH == 3024, "width 3024");
    check(ASI_DISP_J414S_HEIGHT == 1964, "height 1964");
    check(ASI_DISP_J414S_STRIDE == 12096, "stride 12096");
    check(ASI_DISP_J414S_STRIDE == ASI_DISP_J414S_WIDTH * 4, "packed stride");
    check(ASI_DISP_J414S_FB_SIZE == 23756544ull, "fb size 3024*1964*4");
    check(ASI_DISP_J414S_WIDTH_MM == 302, "302 mm");
    check(ASI_DISP_J414S_HEIGHT_MM == 196, "196 mm");
}

/* ---- Mu reduced-blanking synthesis (SimpleFbDxe.c:192-196) ---- */

static void test_j414s_native_timing(void)
{
    struct asi_disp_timing t;
    uint32_t htotal;
    uint32_t vtotal;
    uint32_t mhz;
    uint32_t num;
    uint32_t den;

    check(asi_disp_timing_j414s_native(&t) == ASI_DISP_OK, "native ok");
    /* ((3024+80) * (1964+24) * 120) / 10000 = 74049 (truncated). */
    check(t.pclk_10khz == 74049, "pclk 74049 x 10kHz");
    check(t.hactive == 3024 && t.hblank == 80, "h geometry");
    check(t.hfront == 24 && t.hsync == 32, "h porch/sync");
    check(t.vactive == 1964 && t.vblank == 24, "v geometry");
    check(t.vfront == 3 && t.vsync == 6, "v porch/sync");
    check(t.hpol_positive && t.vpol_positive, "positive sync");

    check(asi_disp_timing_htotal(&t, &htotal) == ASI_DISP_OK, "htotal ok");
    check(htotal == 3104, "htotal 3104");
    check(asi_disp_timing_vtotal(&t, &vtotal) == ASI_DISP_OK, "vtotal ok");
    check(vtotal == 1988, "vtotal 1988");

    check(asi_disp_timing_refresh_millihz(&t, &mhz) == ASI_DISP_OK, "refresh ok");
    /* 740_490_000 * 1000 / (3104 * 1988) = 119_999.xx -> 119_999. */
    check(mhz == 119999, "refresh 119.999 Hz");

    check(asi_disp_timing_vsync_ratio(&t, &num, &den) == ASI_DISP_OK, "ratio ok");
    check(num == 740490000u, "vsync numerator = pixel clock Hz");
    check(den == 3104u * 1988u, "vsync denominator = totals product");
    check(asi_disp_timing_period_100ns(&t, &mhz) == ASI_DISP_OK,
          "native 100ns period ok");
    check(mhz == 83333u, "native timer period rounds to 8.3333 ms");
}

static void test_fixed_refresh_selection(void)
{
    struct asi_disp_timing t;
    uint32_t refresh;
    uint32_t period;

    check(asi_disp_j414s_select_fixed_refresh(
              false, false, false, 0u, &refresh) == ASI_DISP_OK &&
              refresh == ASI_DISP_J414S_FALLBACK_REFRESH_HZ,
          "POST path selects fixed 60 Hz fallback");
    check(asi_disp_j414s_select_fixed_refresh(
              true, false, false, ASI_DISP_J414S_FALLBACK_FPS_16_16,
              &refresh) == ASI_DISP_OK &&
              refresh == ASI_DISP_J414S_FALLBACK_REFRESH_HZ,
          "DCP without IOMFB stays fixed 60 Hz");
    check(asi_disp_j414s_select_fixed_refresh(
              true, false, true, ASI_DISP_J414S_FALLBACK_FPS_16_16,
              &refresh) == ASI_DISP_OK &&
              refresh == ASI_DISP_J414S_FALLBACK_REFRESH_HZ,
          "120 gate without IOMFB stays fixed 60 Hz");
    check(asi_disp_j414s_select_fixed_refresh(
              true, true, false, ASI_DISP_J414S_FALLBACK_FPS_16_16,
              &refresh) == ASI_DISP_OK &&
              refresh == ASI_DISP_J414S_FALLBACK_REFRESH_HZ,
          "explicitly disabled 120 gate keeps exact DCP 60 Hz");
    check(asi_disp_j414s_select_fixed_refresh(
              true, true, true, ASI_DISP_J414S_NATIVE_FPS_16_16,
              &refresh) == ASI_DISP_OK &&
              refresh == ASI_DISP_J414S_REFRESH_HZ,
          "enabled gate plus IOMFB exact timing selects 120 Hz");
    check(asi_disp_j414s_select_fixed_refresh(
              true, true, true, ASI_DISP_J414S_FALLBACK_FPS_16_16,
              &refresh) == ASI_DISP_ERR_RANGE,
          "enabled gate at 60 fails closed");
    check(asi_disp_j414s_select_fixed_refresh(
              true, true, false, ASI_DISP_J414S_NATIVE_FPS_16_16,
              &refresh) == ASI_DISP_ERR_RANGE,
          "disabled gate at 120 fails closed");
    check(asi_disp_j414s_select_fixed_refresh(
              true, true, true, ASI_DISP_J414S_NATIVE_FPS_16_16,
              NULL) == ASI_DISP_ERR_ARGUMENT,
          "fixed selection rejects NULL output");
    check(asi_disp_j414s_refresh_from_selected_fps(
              ASI_DISP_J414S_FALLBACK_FPS_16_16, &refresh) == ASI_DISP_OK &&
              refresh == ASI_DISP_J414S_FALLBACK_REFRESH_HZ,
          "selected 60.0 16.16 decodes to effective 60 Hz");
    check(ASI_DISP_J414S_FALLBACK_FPS_16_16 == UINT32_C(0x003c0000),
          "selected 60.0 wire timing is exact 0x003c0000");
    check(asi_disp_j414s_refresh_from_selected_fps(
              ASI_DISP_J414S_NATIVE_FPS_16_16, &refresh) == ASI_DISP_OK &&
              refresh == ASI_DISP_J414S_REFRESH_HZ,
          "selected 120.0 16.16 decodes to effective 120 Hz");
    check(ASI_DISP_J414S_NATIVE_FPS_16_16 == UINT32_C(0x00780000),
          "selected 120.0 wire timing is exact 0x00780000");
    check(asi_disp_j414s_refresh_from_selected_fps(
              90u << 16, &refresh) == ASI_DISP_ERR_RANGE,
          "non-fixed selected rate fails closed");
    check(asi_disp_j414s_refresh_from_selected_fps(
              ASI_DISP_J414S_FALLBACK_FPS_16_16, NULL) ==
              ASI_DISP_ERR_ARGUMENT,
          "selected-rate decoder rejects NULL output");

    check(asi_disp_timing_j414s_fixed(
              ASI_DISP_J414S_FALLBACK_REFRESH_HZ, &t) == ASI_DISP_OK,
          "fixed fallback timing builds");
    check(t.pclk_10khz == 37024u, "fixed fallback pclk is EDID exact");
    check(asi_disp_timing_period_100ns(&t, &period) == ASI_DISP_OK &&
              period == 166669u,
          "quantized EDID timing period remains measurable");
    check(asi_disp_fixed_refresh_period_100ns(
              ASI_DISP_J414S_FALLBACK_REFRESH_HZ, &period) == ASI_DISP_OK &&
              period == 166667u,
          "fixed 60 Hz mode period rounds to 16.6667 ms");
    check(asi_disp_fixed_refresh_period_100ns(
              ASI_DISP_J414S_REFRESH_HZ, &period) == ASI_DISP_OK &&
              period == 83333u,
          "fixed 120 Hz mode period rounds to 8.3333 ms");
    check(asi_disp_fixed_refresh_period_100ns(0u, &period) ==
              ASI_DISP_ERR_RANGE,
          "fixed period rejects zero refresh");
    check(asi_disp_fixed_refresh_period_100ns(60u, NULL) ==
              ASI_DISP_ERR_ARGUMENT,
          "fixed period rejects NULL output");
    check(asi_disp_timing_j414s_fixed(90u, &t) == ASI_DISP_ERR_RANGE,
          "arbitrary fixed rate rejected");
    check(asi_disp_timing_period_100ns(NULL, &period) ==
              ASI_DISP_ERR_ARGUMENT,
          "period rejects NULL timing");
    check(asi_disp_timing_j414s_fixed(
              ASI_DISP_J414S_REFRESH_HZ, NULL) == ASI_DISP_ERR_ARGUMENT,
          "fixed timing rejects NULL output");
}

static void test_timing_validation(void)
{
    struct asi_disp_timing t;
    uint32_t out;

    check(asi_disp_timing_validate(NULL) == ASI_DISP_ERR_ARGUMENT, "NULL timing");
    check(asi_disp_timing_j414s_native(&t) == ASI_DISP_OK, "native ok");

    t.hfront = 60; /* 60 + 32 > 80 */
    check(asi_disp_timing_validate(&t) == ASI_DISP_ERR_RANGE, "porch overflow");
    check(asi_disp_timing_htotal(&t, &out) == ASI_DISP_ERR_RANGE,
          "htotal rejects invalid");

    check(asi_disp_timing_j414s_native(&t) == ASI_DISP_OK, "native ok");
    t.pclk_10khz = 0;
    check(asi_disp_timing_validate(&t) == ASI_DISP_ERR_RANGE, "zero clock");

    /* mu_rb range gates: 12-bit actives, 16-bit clock. */
    check(asi_disp_timing_mu_rb(4096, 100, 60, &t) == ASI_DISP_ERR_RANGE,
          "width > 12 bits");
    check(asi_disp_timing_mu_rb(4095, 4095, 1200, &t) == ASI_DISP_ERR_RANGE,
          "clock > 32-bit Hz representation");
    check(asi_disp_timing_mu_rb(0, 100, 60, &t) == ASI_DISP_ERR_RANGE,
          "zero width");
    check(asi_disp_timing_mu_rb(3024, 1964, 0, &t) == ASI_DISP_ERR_RANGE,
          "zero refresh");
    check(asi_disp_timing_mu_rb(3024, 1964, 60, NULL) == ASI_DISP_ERR_ARGUMENT,
          "NULL out");
}

static void test_fps_16_16(void)
{
    uint32_t fps;

    check(asi_disp_fps_16_16(60, &fps) == ASI_DISP_OK, "fps ok");
    check(fps == (60u << 16), "60 Hz 16.16");
    check(asi_disp_fps_16_16(120, &fps) == ASI_DISP_OK, "120 Hz fps ok");
    check(fps == (120u << 16), "120 Hz 16.16");
    check(asi_disp_fps_16_16(0, &fps) == ASI_DISP_ERR_RANGE, "zero rate");
    check(asi_disp_fps_16_16(0x10000, &fps) == ASI_DISP_ERR_RANGE, "rate > 16 bit");
    check(asi_disp_fps_16_16(60, NULL) == ASI_DISP_ERR_ARGUMENT, "NULL out");
}

/* ---- Framebuffer geometry gate (SimpleFbDxe.c:289-296 mirror) ---- */

static void test_fb_validate(void)
{
    check(asi_disp_fb_validate(3024, 1964, 12096, 0) == ASI_DISP_OK, "pinned ok");
    check(asi_disp_fb_validate(3024, 1964, 12096, 23756544) == ASI_DISP_OK,
          "exact region ok");
    check(asi_disp_fb_validate(3024, 1964, 12096, 23756543) == ASI_DISP_ERR_RANGE,
          "region too small");
    check(asi_disp_fb_validate(0, 1964, 12096, 0) == ASI_DISP_ERR_RANGE,
          "zero width");
    check(asi_disp_fb_validate(3024, 0, 12096, 0) == ASI_DISP_ERR_RANGE,
          "zero height");
    check(asi_disp_fb_validate(3024, 1964, 12092, 0) == ASI_DISP_ERR_RANGE,
          "stride < width*4");
    check(asi_disp_fb_validate(3024, 1964, 12098, 0) == ASI_DISP_ERR_RANGE,
          "stride not multiple of 4");
    /* A padded stride is legal in general (it is just not the J414s one). */
    check(asi_disp_fb_validate(3024, 1964, 12160, 0) == ASI_DISP_OK,
          "padded stride ok");

    check(asi_disp_fb_is_j414s_native(3024, 1964, 12096), "native match");
    check(!asi_disp_fb_is_j414s_native(3024, 1964, 12160), "padded not native");
    check(!asi_disp_fb_is_j414s_native(3456, 2234, 13824),
          "j416 geometry not native");

    check(asi_disp_fb_is_j815_native(2880, 1864, 11520), "j815 native match");
    check(!asi_disp_fb_is_j815_native(2560, 1664, 10240), "j813 not j815");
    check(!asi_disp_fb_is_j815_native(2880, 1864, 11584), "j815 padded stride");
    {
        struct asi_disp_timing t;
        check(asi_disp_timing_j815_fixed(60, &t) == ASI_DISP_OK, "j815 60 Hz");
        check(t.hactive == 2880u && t.vactive == 1864u, "j815 active size");
        check(asi_disp_timing_j815_fixed(120, &t) == ASI_DISP_ERR_RANGE,
              "j815 rejects 120 Hz");
    }

    check(ASI_DISP_J313_WIDTH == 2560u && ASI_DISP_J313_HEIGHT == 1600u &&
              ASI_DISP_J313_STRIDE == 10240u &&
              ASI_DISP_J313_WIDTH_MM == 286u &&
              ASI_DISP_J313_HEIGHT_MM == 179u,
          "j313 geometry constants");
    check(asi_disp_fb_is_j313_native(2560, 1600, 10240), "j313 native match");
    check(!asi_disp_fb_is_j313_native(2560, 1664, 10240), "j813 not j313");
    check(!asi_disp_fb_is_j313_native(2560, 1600, 10304), "j313 padded stride");
    {
        struct asi_disp_timing t;
        check(asi_disp_timing_j313_fixed(60, &t) == ASI_DISP_OK, "j313 60 Hz");
        check(t.hactive == 2560u && t.vactive == 1600u, "j313 active size");
        check(asi_disp_timing_j313_fixed(120, &t) == ASI_DISP_ERR_RANGE,
              "j313 rejects 120 Hz");
    }
}

static void test_scaled_modes_and_rects(void)
{
    struct asi_disp_mode_size modes[ASI_DISP_MAX_SCALED_MODES];
    struct asi_disp_rect dst, cur;
    uint32_t n;
    uint32_t i;
    int has_1920x1200 = 0, has_1920x1080 = 0, has_1920x1248 = 0, has_1280x800 = 0;

    n = asi_disp_scaled_modes_for_panel(3024u, 1964u, modes, ASI_DISP_MAX_SCALED_MODES);
    check(n >= 8u && n <= ASI_DISP_MAX_SCALED_MODES, "j514s scaled mode count");
    check(modes[0].width == 3024u && modes[0].height == 1964u, "mode 0 is native");
    check(modes[1].width == 3024u && modes[1].height == 1890u, "mode 1 is notchless 16:10");
    for (i = 0u; i < n; i++) {
        check((modes[i].width % 16u) == 0u, "scaled width 16px aligned (64B stride)");
        check(asi_disp_mode_is_supported_for_panel(3024u, 1964u, modes[i].width, modes[i].height),
              "listed mode supported");
        if (modes[i].width == 1920u && modes[i].height == 1200u) has_1920x1200 = 1;
        if (modes[i].width == 1920u && modes[i].height == 1080u) has_1920x1080 = 1;
        if (modes[i].width == 1920u && modes[i].height == 1248u) has_1920x1248 = 1;
        if (modes[i].width == 1280u && modes[i].height == 800u) has_1280x800 = 1;
    }
    check(has_1920x1200 && has_1920x1080 && has_1920x1248 && has_1280x800,
          "expected scaled resolutions present");
    check(!asi_disp_mode_is_supported_for_panel(3024u, 1964u, 640u, 480u),
          "rejects >4x upscale mode");
    check(!asi_disp_mode_is_supported_for_panel(3024u, 1964u, 3840u, 2160u),
          "rejects >panel mode");

    /* Notch row detection across Apple Silicon notched and non-notched panels. */
    check(asi_disp_panel_notch_rows(3024u, 1964u) == 74u, "14-inch MBP notch rows");
    check(asi_disp_panel_notch_rows(3456u, 2234u) == 74u, "16-inch MBP notch rows");
    check(asi_disp_panel_notch_rows(2560u, 1664u) == 64u, "13-inch MBA notch rows");
    check(asi_disp_panel_notch_rows(2880u, 1864u) == 64u, "15-inch MBA notch rows");
    check(asi_disp_panel_notch_rows(2560u, 1600u) == 0u, "non-notched 16:10 panel");
    check(asi_disp_panel_notch_rows(3840u, 2160u) == 0u, "non-notched 16:9 4K panel");
    check(asi_disp_panel_notch_rows(2560u, 1708u) == 0u, "non-notched 3:2 panel");

    /* Exact notchless native mode: 3024x1890 maps 1:1 beneath the 74px notch band
     * under Centered, AspectRatioCenteredMax, and Stretched, while Identity rejects. */
    check(asi_disp_compute_scaled_dst_rect(3024u, 1890u, 3024u, 1964u,
              ASI_DISP_SCALING_IDENTITY, &dst) == ASI_DISP_ERR_RANGE,
          "3024x1890 rejects identity scaling");
    check(asi_disp_compute_scaled_dst_rect(3024u, 1890u, 3024u, 1964u,
              ASI_DISP_SCALING_ASPECT_RATIO_CENTERED_MAX, &dst) == ASI_DISP_OK &&
          dst.x == 0u && dst.y == 74u && dst.width == 3024u && dst.height == 1890u,
          "3024x1890 aspect-max below notch");
    check(asi_disp_compute_scaled_dst_rect(3024u, 1890u, 3024u, 1964u,
              ASI_DISP_SCALING_CENTERED, &dst) == ASI_DISP_OK &&
          dst.x == 0u && dst.y == 74u && dst.width == 3024u && dst.height == 1890u,
          "3024x1890 centered below notch");
    check(asi_disp_compute_scaled_dst_rect(3024u, 1890u, 3024u, 1964u,
              ASI_DISP_SCALING_STRETCHED, &dst) == ASI_DISP_OK &&
          dst.x == 0u && dst.y == 74u && dst.width == 3024u && dst.height == 1890u,
          "3024x1890 stretched stays 1:1 below notch");
    {
        struct asi_disp_rect cur_top = { 0u, 0u, 32u, 32u };
        check(asi_disp_scale_cursor_rect(3024u, 1890u, &dst, &cur_top, &cur) ==
                  ASI_DISP_OK &&
              cur.x == 0u && cur.y == 74u && cur.width == 32u && cur.height == 32u,
              "3024x1890 cursor at origin offset by notch rows");
    }

    /* Other notched panels expose their exact 16:10 mode at index 1. */
    n = asi_disp_scaled_modes_for_panel(3456u, 2234u, modes, ASI_DISP_MAX_SCALED_MODES);
    check(n <= ASI_DISP_MAX_SCALED_MODES &&
          modes[0].width == 3456u && modes[0].height == 2234u &&
          modes[1].width == 3456u && modes[1].height == 2160u,
          "16-inch MBP exposes 3456x2160 notchless mode");
    n = asi_disp_scaled_modes_for_panel(2560u, 1664u, modes, ASI_DISP_MAX_SCALED_MODES);
    check(n <= ASI_DISP_MAX_SCALED_MODES &&
          modes[0].width == 2560u && modes[0].height == 1664u &&
          modes[1].width == 2560u && modes[1].height == 1600u,
          "13-inch MBA exposes 2560x1600 notchless mode");
    n = asi_disp_scaled_modes_for_panel(2880u, 1864u, modes, ASI_DISP_MAX_SCALED_MODES);
    check(n <= ASI_DISP_MAX_SCALED_MODES &&
          modes[0].width == 2880u && modes[0].height == 1864u &&
          modes[1].width == 2880u && modes[1].height == 1800u,
          "15-inch MBA exposes 2880x1800 notchless mode");

    /* Aspect-preserving scaling on notched panel: 16:10/16:9 modes anchor below
     * the 74px notch band so the notch area stays pure black. */
    check(asi_disp_compute_scaled_dst_rect(1920u, 1200u, 3024u, 1964u,
              ASI_DISP_SCALING_ASPECT_RATIO_CENTERED_MAX, &dst) == ASI_DISP_OK &&
          dst.x == 0u && dst.y == 74u && dst.width == 3024u && dst.height == 1890u,
          "1920x1200 aspect-preserved below notch on 3024x1964");
    /* 1920x1080 -> 3024x1701 centered inside below-notch [74, 1964): y=74+(1890-1701)/2=168. */
    check(asi_disp_compute_scaled_dst_rect(1920u, 1080u, 3024u, 1964u,
              ASI_DISP_SCALING_ASPECT_RATIO_CENTERED_MAX, &dst) == ASI_DISP_OK &&
          dst.x == 0u && dst.y == 168u && dst.width == 3024u && dst.height == 1701u,
          "1920x1080 aspect-preserved below notch on 3024x1964");
    /* Native-aspect scaled mode taller than 16:10 keeps full-panel scaling. */
    check(asi_disp_compute_scaled_dst_rect(1920u, 1248u, 3024u, 1964u,
              ASI_DISP_SCALING_ASPECT_RATIO_CENTERED_MAX, &dst) == ASI_DISP_OK &&
          dst.y == 0u && dst.height == 1964u,
          "1920x1248 native-aspect fills full panel");
    /* Non-notched panel keeps symmetric vertical centering. */
    check(asi_disp_compute_scaled_dst_rect(1920u, 1080u, 2560u, 1600u,
              ASI_DISP_SCALING_ASPECT_RATIO_CENTERED_MAX, &dst) == ASI_DISP_OK &&
          dst.x == 0u && dst.y == 80u && dst.width == 2560u && dst.height == 1440u,
          "1920x1080 centered on non-notched 2560x1600");
    /* Stretched stays below notch for 16:10/16:9 notchless modes, while filling
     * full panel for native-aspect (notch-included) modes and non-notched panels. */
    check(asi_disp_compute_scaled_dst_rect(1920u, 1200u, 3024u, 1964u,
              ASI_DISP_SCALING_STRETCHED, &dst) == ASI_DISP_OK &&
          dst.x == 0u && dst.y == 74u && dst.width == 3024u && dst.height == 1890u,
          "1920x1200 stretched stays below notch");
    check(asi_disp_compute_scaled_dst_rect(2560u, 1600u, 3024u, 1964u,
              ASI_DISP_SCALING_STRETCHED, &dst) == ASI_DISP_OK &&
          dst.x == 0u && dst.y == 74u && dst.width == 3024u && dst.height == 1890u,
          "2560x1600 stretched stays below notch");
    check(asi_disp_compute_scaled_dst_rect(2048u, 1280u, 3024u, 1964u,
              ASI_DISP_SCALING_ASPECT_RATIO_CENTERED_MAX, &dst) == ASI_DISP_OK &&
          dst.x == 0u && dst.y == 74u && dst.width == 3024u && dst.height == 1890u,
          "2048x1280 aspect-preserved below notch");
    check(asi_disp_compute_scaled_dst_rect(1920u, 1248u, 3024u, 1964u,
              ASI_DISP_SCALING_STRETCHED, &dst) == ASI_DISP_OK &&
          dst.x == 0u && dst.y == 0u && dst.width == 3024u && dst.height == 1964u,
          "native-aspect stretched fills full panel including notch");
    check(asi_disp_compute_scaled_dst_rect(1920u, 1080u, 2560u, 1600u,
              ASI_DISP_SCALING_STRETCHED, &dst) == ASI_DISP_OK &&
          dst.x == 0u && dst.y == 0u && dst.width == 2560u && dst.height == 1600u,
          "non-notched panel stretched fills full panel");
    /* Centered 1:1 centers inside the below-notch area on a notched panel:
     * y = 74 + (1890 - 1200) / 2 = 419. */
    check(asi_disp_compute_scaled_dst_rect(1920u, 1200u, 3024u, 1964u,
              ASI_DISP_SCALING_CENTERED, &dst) == ASI_DISP_OK &&
          dst.x == 552u && dst.y == 419u && dst.width == 1920u && dst.height == 1200u,
          "centered 1:1 rect below notch");
    /* >4x upscale rejected. */
    check(asi_disp_compute_scaled_dst_rect(640u, 400u, 3024u, 1964u,
              ASI_DISP_SCALING_STRETCHED, &dst) == ASI_DISP_ERR_RANGE,
          "rejects >4x upscale");

    /* Cursor affine scaling maps logical cursor into primary dst rect. */
    {
        struct asi_disp_rect cur_src = { 960u, 600u, 64u, 64u };
        check(asi_disp_compute_scaled_dst_rect(1920u, 1200u, 3024u, 1964u,
                  ASI_DISP_SCALING_ASPECT_RATIO_CENTERED_MAX, &dst) == ASI_DISP_OK,
              "primary dst for cursor test");
        check(asi_disp_scale_cursor_rect(1920u, 1200u, &dst, &cur_src, &cur) ==
                  ASI_DISP_OK &&
              cur.x == 1512u && cur.y == 1019u &&
              cur.width == 101u && cur.height == 101u,
              "scaled cursor rect at center below notch");
    }
}

int main(void)
{
    test_pinned_geometry();
    test_j414s_native_timing();
    test_fixed_refresh_selection();
    test_timing_validation();
    test_fps_16_16();
    test_fb_validate();
    test_scaled_modes_and_rects();
    printf("apple-display-mode: OK\n");
    return 0;
}
