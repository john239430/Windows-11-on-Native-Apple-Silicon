/* SPDX-License-Identifier: MIT */
#ifndef ASI_APPLE_DISPLAY_CURSOR_CORE_H
#define ASI_APPLE_DISPLAY_CURSOR_CORE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define ASI_DISP_CURSOR_MAX_WIDTH 64u
#define ASI_DISP_CURSOR_MAX_HEIGHT 64u
#define ASI_DISP_CURSOR_BYTES_PER_PIXEL 4u

/* DCP rejects pitches not aligned to 64 bytes and can crash if less than a
 * 32x32 blended destination is on-screen. Center the logical Windows cursor
 * in a transparent 128x128 surface so clipping can keep a safe plane within
 * the panel at every edge. */
#define ASI_DISP_CURSOR_MIN_PLANE_WIDTH 32u
#define ASI_DISP_CURSOR_MIN_PLANE_HEIGHT 32u
#define ASI_DISP_CURSOR_SURFACE_PADDING 32u
#define ASI_DISP_CURSOR_SURFACE_WIDTH 128u
#define ASI_DISP_CURSOR_SURFACE_HEIGHT 128u
#define ASI_DISP_CURSOR_SURFACE_STRIDE                              \
    (ASI_DISP_CURSOR_SURFACE_WIDTH * ASI_DISP_CURSOR_BYTES_PER_PIXEL)
#define ASI_DISP_CURSOR_BUFFER_SIZE                                 \
    (ASI_DISP_CURSOR_SURFACE_STRIDE * ASI_DISP_CURSOR_SURFACE_HEIGHT)

enum asi_disp_cursor_status {
    ASI_DISP_CURSOR_OK = 0,
    ASI_DISP_CURSOR_ERR_ARGUMENT = -1,
    ASI_DISP_CURSOR_ERR_RANGE = -2,
    ASI_DISP_CURSOR_ERR_FORMAT = -3,
    ASI_DISP_CURSOR_ERR_BUSY = -4,
};

struct asi_disp_cursor_shape {
    /* Logical Windows cursor extent. */
    uint32_t width;
    uint32_t height;
    /* Physical DCP surface layout. */
    uint32_t stride;
    uint32_t surface_width;
    uint32_t surface_height;
    uint32_t origin_x;
    uint32_t origin_y;
    uint32_t x_hot;
    uint32_t y_hot;
};

struct asi_disp_cursor_rects {
    uint32_t src_x;
    uint32_t src_y;
    uint32_t dst_x;
    uint32_t dst_y;
    uint32_t width;
    uint32_t height;
    uint8_t visible;
};

/* requested_visible is WDDM state. hardware_visible means a successfully
 * admitted transaction in the current DCP epoch may make the plane visible.
 * This conservative value covers queued and coalesced work before exact D589
 * completion. Panel power-off or physical quiesce discards only that bit. */
struct asi_disp_cursor_visibility {
    uint8_t requested_visible;
    uint8_t hardware_visible;
};

struct asi_disp_cursor_position_policy {
    uint8_t apply;
    uint8_t update_position;
};

/* WDDM pointer-position admission. Procedural is a supported hint and does
 * not change the DCP command. An uncommitted VidPN absorbs the call. Hidden
 * notifications change visibility but X/Y are unspecified and stay intact. */
int asi_disp_cursor_position_policy(
    bool committed, bool visible, bool procedural, uint32_t reserved_bits,
    struct asi_disp_cursor_position_policy *policy);

/* Validate and copy one Windows 32-bpp ARGB DIB cursor. On a
 * little-endian machine the DIB's byte order is BGRA, which is exactly the
 * linear DCP IOSurface format, so this copies rows into the centered padded
 * surface. The caller owns the source only during SetPointerShape. dst is
 * persistent, DCP-mapped storage. */
#define ASI_DISP_CURSOR_FLAG_MONOCHROME   0x1u
#define ASI_DISP_CURSOR_FLAG_COLOR        0x2u
#define ASI_DISP_CURSOR_FLAG_MASKED_COLOR 0x4u

int asi_disp_cursor_copy_argb(
    const void *pixels, uint32_t width, uint32_t height, uint32_t pitch,
    uint32_t x_hot, uint32_t y_hot, void *dst, size_t dst_capacity,
    struct asi_disp_cursor_shape *out_shape);

int asi_disp_cursor_copy_monochrome(
    const void *pixels, uint32_t width, uint32_t height, uint32_t pitch,
    uint32_t x_hot, uint32_t y_hot, void *dst, size_t dst_capacity,
    struct asi_disp_cursor_shape *out_shape);

int asi_disp_cursor_copy_masked_color(
    const void *pixels, uint32_t width, uint32_t height, uint32_t pitch,
    uint32_t x_hot, uint32_t y_hot, void *dst, size_t dst_capacity,
    struct asi_disp_cursor_shape *out_shape);

/* Dispatch one WDDM DXGKARG_SETPOINTERSHAPE.Flags.Value format (Monochrome,
 * Color, or MaskedColor) into the 128x128 linear BGRA DCP cursor surface. */
int asi_disp_cursor_copy_shape(
    uint32_t flags, const void *pixels, uint32_t width, uint32_t height,
    uint32_t pitch, uint32_t x_hot, uint32_t y_hot, void *dst,
    size_t dst_capacity, struct asi_disp_cursor_shape *out_shape);

/* Clip a cursor top-left position against the source raster, then widen the
 * source and destination window with transparent pixels to DCP's safe 32x32
 * minimum. Windows already applies the hotspot before SetPointerPosition, so
 * x and y are top-left coordinates and need no hotspot adjustment here. */
int asi_disp_cursor_clip(
    const struct asi_disp_cursor_shape *shape, int32_t x, int32_t y,
    uint32_t display_width, uint32_t display_height,
    struct asi_disp_cursor_rects *out_rects);

/* Choose the next unclaimed image buffer. current_buffer == buffer_count means
 * no image is active. claimed_mask bit N means DCP, an accepted command, or
 * the coalesced desired state still owns buffer N. */
int asi_disp_cursor_select_buffer(
    uint32_t buffer_count, uint32_t current_buffer, uint64_t claimed_mask,
    uint32_t *out_buffer);

/* One address is immutable while any cursor ownership layer names it. */
bool asi_disp_cursor_address_claimed(
    uint64_t address, bool admissions_closed, uint64_t accepted_address,
    uint64_t command_address, uint64_t desired_address,
    bool transaction_claimed);

void asi_disp_cursor_visibility_request(
    struct asi_disp_cursor_visibility *state, bool visible);

void asi_disp_cursor_visibility_commit(
    struct asi_disp_cursor_visibility *state, bool visible);

void asi_disp_cursor_visibility_lose_firmware_state(
    struct asi_disp_cursor_visibility *state);

bool asi_disp_cursor_visibility_target(
    const struct asi_disp_cursor_visibility *state, bool shape_valid,
    bool source_visible, bool panel_powered);

#endif /* ASI_APPLE_DISPLAY_CURSOR_CORE_H */
