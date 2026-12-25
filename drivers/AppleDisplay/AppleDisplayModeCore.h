/* SPDX-License-Identifier: MIT */
#ifndef ASI_APPLE_DISPLAY_MODE_CORE_H
#define ASI_APPLE_DISPLAY_MODE_CORE_H

/*
 * J414s display mode/timing core, host-testable seam: the single source of
 * truth for the panel geometry the WDDM display-only KMD advertises, for the
 * synthesized EDID's compatibility timing descriptor, and for the native
 * 120 Hz VidPN source/target mode table.
 *
 * Pinned inherited-framebuffer geometry (J414s, MacBook Pro 14" M2 Pro,
 * T6020).  Ground truth, not invention:
 *   - m1n1 selects the DCP-reported 3024x1964 timing and rewrites boot args
 *     to BGRA32 with stride 12096; Mu SimpleFbDxe publishes that exact
 *     one-mode GOP (WIP.md:75-84 "Display note", commits 474037b/c375f56).
 *   - The live hardware capture tool defaults encode the same contract:
 *     base=0x103DF798000 width=3024 height=1964 stride=12096 BGRA32
 *     (tools/m1n1-windows-debug.py:4264-4269, win_capture_framebuffer).
 *   - 3024 * 4 = 12096 == stride: the scanout is packed, no row padding.
 *
 * The physical base address is BOOT-SPECIFIC (it is iBoot's /vram carveout
 * for that boot, propagated through m1n1's boot-args video rewrite,
 * m1n1 src/display.c:586-606) and therefore deliberately NOT a constant
 * here: the KMD must take it from the POST display path
 * (DxgkCbAcquirePostDisplayOwnership) or from the ACPI display device's
 * memory resource, never from a compiled-in number.
 *
 * The blanking/timing numbers this module synthesizes use the SAME invented
 * reduced-blanking values Mu's SimpleFbDxe already ships in the synthesized
 * APP1414 EDID (SimpleFbDxe.c:184-257, Mu clone mu-j414s-10core-alias37
 * commit 62e52ef: HBlank=80 with 24/32 front-porch/width, VBlank=24 with
 * 3/6). The compatibility EDID is intentionally built at 60 Hz so its
 * 16-bit EDID pixel-clock field remains representable. The native VidPN/DCP
 * timing uses the same geometry at 120 Hz and keeps its wider pixel-clock
 * value in this core. DCP owns the real panel timing; these values describe
 * the mode Windows should select and the timestamped swap policy.
 *
 * Pure C11, no WDK/UEFI/MMIO dependency, no dynamic allocation; mirrors the
 * drivers/AppleDcp *Core module conventions.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* ---- Pinned J414s inherited-framebuffer geometry (see header comment) ---- */

#define ASI_DISP_J414S_WIDTH   3024u
#define ASI_DISP_J414S_HEIGHT  1964u
#define ASI_DISP_J414S_STRIDE  12096u /* == width * 4, packed BGRA32 */
#define ASI_DISP_J414S_BPP     32u
#define ASI_DISP_J414S_FB_SIZE ((uint64_t)ASI_DISP_J414S_STRIDE * ASI_DISP_J414S_HEIGHT)

/* Panel physical image size, as already shipped in the Mu EDID
 * (SimpleFbDxe.c:369: SimpleFbBuildEdid(w, h, 302, 196)) and matching the
 * Asahi J414 panel node (t6020-j414s.dts:28-33: 302 x 196 mm).
 * 3024 px / 302 mm = 254 ppi. */
/* J813 (Mac17,3) internal panel, as iBoot leaves it and Aura's BGRA shadow
 * presents it to Windows: 2560 x 1664, packed BGRA32. Its Mu firmware EDID
 * reuses the 302 x 196 mm constants above, so the identity stays the same. */
#define ASI_DISP_J813_WIDTH  2560u
#define ASI_DISP_J813_HEIGHT 1664u
#define ASI_DISP_J813_STRIDE 10240u
#define ASI_DISP_J815_WIDTH  2880u
#define ASI_DISP_J815_HEIGHT 1864u
#define ASI_DISP_J815_STRIDE 11520u
#define ASI_DISP_J815_WIDTH_MM  326u
#define ASI_DISP_J815_HEIGHT_MM 211u
#define ASI_DISP_J516C_WIDTH  3456u
#define ASI_DISP_J516C_HEIGHT 2234u
#define ASI_DISP_J516C_STRIDE 13824u
#define ASI_DISP_J516C_WIDTH_MM  346u
#define ASI_DISP_J516C_HEIGHT_MM 223u
#define ASI_DISP_J313_WIDTH  2560u
#define ASI_DISP_J313_HEIGHT 1600u
#define ASI_DISP_J313_STRIDE 10240u
#define ASI_DISP_J313_WIDTH_MM  286u
#define ASI_DISP_J313_HEIGHT_MM 179u
#define ASI_DISP_J414S_WIDTH_MM  302u
#define ASI_DISP_J414S_HEIGHT_MM 196u

/* J414s' fixed-rate modes.  The firmware-compatible EDID and POST-only path
 * remain 60 Hz.  The native ProMotion mode is legal only after DCP takeover
 * has selected the exact 120 Hz timing and IOMFB first_client_open has created
 * the client session that carries timestamped A408/D589 transactions. */
#define ASI_DISP_J414S_FALLBACK_REFRESH_HZ 60u
#define ASI_DISP_J414S_REFRESH_HZ 120u
#define ASI_DISP_J414S_FALLBACK_FPS_16_16 \
    (ASI_DISP_J414S_FALLBACK_REFRESH_HZ << 16)
#define ASI_DISP_J414S_NATIVE_FPS_16_16 \
    (ASI_DISP_J414S_REFRESH_HZ << 16)

/* A firmware timing rate is NOT a whole number of frames per second.  The
 * J414s ProMotion entry DCP actually advertises at 3024x1964 is 0x0078001F --
 * 120.000473 fps, not 120.000000 -- so demanding equality with
 * ASI_DISP_J414S_NATIVE_FPS_16_16 rejected the panel's own native timing by
 * 31/65536 fps and failed the device post-start (code 43 /
 * STATUS_GRAPHICS_MODE_NOT_PINNED).  Compare with this tolerance instead: it
 * is far tighter than the gap between any two advertised rates, so 60 can
 * never be mistaken for 120, and it fails closed on anything unexpected. */
#define ASI_DISP_FPS_TOLERANCE_16_16 0x2000u /* 0.125 fps */

/* True when a 16.16 rate is the named whole-Hz rate within tolerance. */
static inline int asi_disp_fps_matches_hz(uint32_t fps_16_16, uint32_t hz)
{
    uint32_t target = hz << 16;

    return fps_16_16 >= target
               ? (fps_16_16 - target) <= ASI_DISP_FPS_TOLERANCE_16_16
               : (target - fps_16_16) <= ASI_DISP_FPS_TOLERANCE_16_16;
}

/* ---- Status codes (drivers/AppleDcp convention) ---- */

enum asi_disp_status {
    ASI_DISP_OK = 0,
    ASI_DISP_ERR_ARGUMENT = -1, /* NULL pointer where a value was required */
    ASI_DISP_ERR_RANGE = -2,    /* geometry/timing out of representable range */
};

/* ---- Timing model ---- */

struct asi_disp_timing {
    uint32_t pclk_10khz; /* pixel clock in 10 kHz units (EDID DTD unit) */
    uint16_t hactive;
    uint16_t hblank;
    uint16_t hfront;     /* hsync offset from active end */
    uint16_t hsync;      /* hsync pulse width */
    uint16_t vactive;
    uint16_t vblank;
    uint16_t vfront;
    uint16_t vsync;
    bool hpol_positive;
    bool vpol_positive;
};

/* Validate internal consistency: nonzero actives/clock, sync+porch fit in
 * blank, and every geometry field fits its EDID DTD bit width.  The timing
 * pixel clock is kept wider than the EDID field because 3024x1964@120 Hz is
 * a valid WDDM/DCP mode but exceeds EDID 1.4's 16-bit 10-kHz clock field. */
int asi_disp_timing_validate(const struct asi_disp_timing *t);

/* Totals. Reject NULL/invalid. */
int asi_disp_timing_htotal(const struct asi_disp_timing *t, uint32_t *out);
int asi_disp_timing_vtotal(const struct asi_disp_timing *t, uint32_t *out);

/* Vertical refresh in millihertz:
 * pclk_10khz * 10_000 * 1000 / (htotal * vtotal), 64-bit intermediate,
 * truncated.  For the J414s native timing this is 119_999 mHz. */
int asi_disp_timing_refresh_millihz(const struct asi_disp_timing *t, uint32_t *out);

/* WDDM VSYNCFREQ-style exact rational: numerator = pixel clock in Hz,
 * denominator = htotal * vtotal. */
int asi_disp_timing_vsync_ratio(const struct asi_disp_timing *t, uint32_t *num,
                                  uint32_t *den);

/* Nearest representable Windows high-resolution timer period in 100 ns
 * units.  The ratio is derived from the same quantized pixel clock and raster
 * published in D3DKMDT_VIDEO_SIGNAL_INFO, so the WDDM mode and synthesized
 * CRTC notifications cannot silently use different rates. */
int asi_disp_timing_period_100ns(const struct asi_disp_timing *t,
                                  uint32_t *out);

/* Nearest 100-ns period for an exact fixed whole-Hz WDDM mode.  This is the
 * cadence of the driver-origin 60/120 mode, not the quantized 10-kHz EDID
 * compatibility clock. */
int asi_disp_fixed_refresh_period_100ns(uint32_t refresh_hz,
                                        uint32_t *out);

/* DCP 16.16 fixed-point fps encoding for a whole-Hz rate (m1n1
 * src/display.c:133 treats fps as 16.16; rung (b) SET_MODE consumes this).
 * Rejects rates that do not fit 16 bits. */
int asi_disp_fps_16_16(uint32_t refresh_hz, uint32_t *out);

/*
 * Synthesize the Mu-SimpleFbDxe reduced-blanking timing for
 * width x height @ refresh: HBlank=80 (front 24, sync 32, back 24),
 * VBlank=24 (front 3, sync 6, back 15), both sync polarities positive,
 * pixel clock = ((width+80) * (height+24) * refresh) / 10000 TRUNCATED --
 * byte-for-byte the arithmetic of SimpleFbBuildEdid (SimpleFbDxe.c:192-196,
 * 227-244), reproduced exactly rather than "improved" so the KMD EDID DTD
 * equals the firmware EDID DTD.  Rejects results that do not fit the DTD
 * field widths.
 */
int asi_disp_timing_mu_rb(uint32_t width, uint32_t height, uint32_t refresh_hz,
                            struct asi_disp_timing *out);

/* The canonical J414s native timing: mu_rb(3024, 1964, 120).
 * Expected (host-tested): pclk_10khz=74049 (740.49 MHz), htotal=3104,
 * vtotal=1988, refresh 119_999 mHz. */
int asi_disp_timing_j414s_native(struct asi_disp_timing *out);

/* Build one of the only two fixed J414s rates.  A caller must not pass an
 * arbitrary rate and accidentally turn a timing approximation into a mode
 * claim. */
int asi_disp_timing_j414s_fixed(uint32_t refresh_hz,
                                 struct asi_disp_timing *out);

/* J813 POST-only: mu_rb(2560, 1664, 60), the timing the firmware EDID's DTD
 * carries for the same geometry. 60 Hz only. */
int asi_disp_timing_j813_fixed(uint32_t refresh_hz,
                                struct asi_disp_timing *out);
bool asi_disp_fb_is_j813_native(uint32_t width, uint32_t height,
                                uint32_t stride);
int asi_disp_timing_j815_fixed(uint32_t refresh_hz,
                                struct asi_disp_timing *out);
bool asi_disp_fb_is_j815_native(uint32_t width, uint32_t height,
                                uint32_t stride);
int asi_disp_timing_j516c_fixed(uint32_t refresh_hz,
                                 struct asi_disp_timing *out);
bool asi_disp_fb_is_j516c_native(uint32_t width, uint32_t height,
                                 uint32_t stride);
int asi_disp_timing_j313_fixed(uint32_t refresh_hz,
                                struct asi_disp_timing *out);
bool asi_disp_fb_is_j313_native(uint32_t width, uint32_t height,
                                uint32_t stride);

/* Choose the WDDM-visible fixed rate from measured DCP state and the release
 * gate. POST-only is 60 Hz. A takeover must prove the exact selected firmware
 * rate: 60 while the 120 gate is off or IOMFB is unavailable, 120 only when
 * both gate and the IOMFB client session are present. The distinction matters:
 * dcpep transport readiness alone cannot carry timestamped A408 swaps or D589
 * completions. Any mismatch fails closed. */
int asi_disp_j414s_select_fixed_refresh(bool takeover_active,
                                         bool iomfb_ready,
                                         bool fixed_120_enabled,
                                         uint32_t selected_fps_16_16,
                                         uint32_t *refresh_hz);

/* Decode the effective rate that DCP actually accepted. Only the two fixed
 * J414s rates are valid; policy intent must never substitute for this
 * post-selection fact when building an A408 or reporting its cadence. */
int asi_disp_j414s_refresh_from_selected_fps(
    uint32_t selected_fps_16_16, uint32_t *refresh_hz);

/* ---- Inherited framebuffer geometry validation ---- */

/*
 * Accept an inherited-framebuffer report (from AcquirePostDisplayOwnership
 * or the ACPI fallback) only if it is internally consistent: nonzero
 * width/height, stride >= width*4, stride a multiple of 4, and
 * stride*height <= region_size (pass region_size = 0 to skip the region
 * check).  Mirrors SimpleFbDxe's own sanity gate (SimpleFbDxe.c:289-296).
 * This is the fail-closed gate before the KMD touches a single framebuffer
 * byte.
 */
int asi_disp_fb_validate(uint32_t width, uint32_t height, uint32_t stride,
                           uint64_t region_size);

/* True iff the report is exactly the pinned J414s geometry (used to decide
 * whether to advertise the canonical native timing or fall back to a bare
 * inherited mode with no native-timing claim). */
bool asi_disp_fb_is_j414s_native(uint32_t width, uint32_t height, uint32_t stride);

/* ---- Scaled VidPN source modes and DCP hardware scaler geometry ---- */

#define ASI_DISP_MAX_SCALED_MODES 16u

enum asi_disp_scaling {
    ASI_DISP_SCALING_IDENTITY = 0,
    ASI_DISP_SCALING_CENTERED = 1,
    ASI_DISP_SCALING_STRETCHED = 2,
    ASI_DISP_SCALING_ASPECT_RATIO_CENTERED_MAX = 3,
};

struct asi_disp_mode_size {
    uint32_t width;
    uint32_t height;
};

struct asi_disp_rect {
    uint32_t x;
    uint32_t y;
    uint32_t width;
    uint32_t height;
};

/* Return the height in physical rows of the top camera-housing (notch) band on
 * notched 16:10+notch panels (e.g. 74 rows on 3024x1964 / 3456x2234, 64 rows
 * on 2560x1664 / 2880x1864), or 0 for non-notched panels. */
uint32_t asi_disp_panel_notch_rows(uint32_t panel_w, uint32_t panel_h);

/* Populate supported source modes for a native panel_w x panel_h display.
 * Index 0 is always the native panel mode; on notched panels index 1 is the
 * exact 16:10 notchless native mode (panel_w x (panel_h - notch_rows));
 * subsequent entries are lower resolutions with 16-pixel-aligned widths (so
 * BGRA32 packed stride is 64B aligned for DCP) within DCP's 4x hardware
 * upscale limit. */
uint32_t asi_disp_scaled_modes_for_panel(uint32_t panel_w, uint32_t panel_h,
                                         struct asi_disp_mode_size *out,
                                         uint32_t max_out);

bool asi_disp_mode_is_supported_for_panel(uint32_t panel_w, uint32_t panel_h,
                                          uint32_t width, uint32_t height);

/* Compute the DCP destination rectangle inside panel_w x panel_h for a source
 * surface of size src_w x src_h under `scaling`, enforcing DCP's hardware
 * scaler ratio limits (at most 2x downscale, 4x upscale). */
int asi_disp_compute_scaled_dst_rect(uint32_t src_w, uint32_t src_h,
                                     uint32_t panel_w, uint32_t panel_h,
                                     enum asi_disp_scaling scaling,
                                     struct asi_disp_rect *dst);

/* Map a clipped hardware cursor rectangle from logical source coordinates
 * [0, src_w) x [0, src_h) into physical panel coordinates inside primary_dst,
 * clamping to DCP's 4x hardware upscale bound. */
int asi_disp_scale_cursor_rect(uint32_t src_w, uint32_t src_h,
                               const struct asi_disp_rect *primary_dst,
                               const struct asi_disp_rect *cursor_in_src,
                               struct asi_disp_rect *out_panel_dst);

#endif
