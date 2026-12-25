/* SPDX-License-Identifier: MIT */
#include "AppleDisplayCursorCore.h"

#include <string.h>

int asi_disp_cursor_position_policy(
    bool committed, bool visible, bool procedural, uint32_t reserved_bits,
    struct asi_disp_cursor_position_policy *policy)
{
    struct asi_disp_cursor_position_policy result;

    (void)procedural;
    if (policy == NULL)
        return ASI_DISP_CURSOR_ERR_ARGUMENT;
    if (reserved_bits != 0u)
        return ASI_DISP_CURSOR_ERR_FORMAT;
    memset(&result, 0, sizeof(result));
    result.apply = committed ? 1u : 0u;
    result.update_position = committed && visible ? 1u : 0u;
    *policy = result;
    return ASI_DISP_CURSOR_OK;
}

int asi_disp_cursor_copy_argb(
    const void *pixels, uint32_t width, uint32_t height, uint32_t pitch,
    uint32_t x_hot, uint32_t y_hot, void *dst, size_t dst_capacity,
    struct asi_disp_cursor_shape *out_shape)
{
    const uint8_t *source = (const uint8_t *)pixels;
    uint8_t *target = (uint8_t *)dst;
    uint32_t row_bytes;
    uint32_t row;
    size_t target_offset;

    if (pixels == NULL || dst == NULL || out_shape == NULL)
        return ASI_DISP_CURSOR_ERR_ARGUMENT;
    if (width == 0 || height == 0 ||
        width > ASI_DISP_CURSOR_MAX_WIDTH ||
        height > ASI_DISP_CURSOR_MAX_HEIGHT ||
        x_hot >= width || y_hot >= height) {
        return ASI_DISP_CURSOR_ERR_RANGE;
    }
    row_bytes = width * ASI_DISP_CURSOR_BYTES_PER_PIXEL;
    if (pitch < row_bytes || dst_capacity < ASI_DISP_CURSOR_BUFFER_SIZE) {
        return ASI_DISP_CURSOR_ERR_RANGE;
    }

    memset(target, 0, ASI_DISP_CURSOR_BUFFER_SIZE);
    for (row = 0; row < height; row++) {
        target_offset =
            (size_t)(ASI_DISP_CURSOR_SURFACE_PADDING + row) *
                ASI_DISP_CURSOR_SURFACE_STRIDE +
            (size_t)ASI_DISP_CURSOR_SURFACE_PADDING *
                ASI_DISP_CURSOR_BYTES_PER_PIXEL;
        memcpy(target + target_offset,
               source + (size_t)row * pitch, row_bytes);
    }
    out_shape->width = width;
    out_shape->height = height;
    out_shape->stride = ASI_DISP_CURSOR_SURFACE_STRIDE;
    out_shape->surface_width = ASI_DISP_CURSOR_SURFACE_WIDTH;
    out_shape->surface_height = ASI_DISP_CURSOR_SURFACE_HEIGHT;
    out_shape->origin_x = ASI_DISP_CURSOR_SURFACE_PADDING;
    out_shape->origin_y = ASI_DISP_CURSOR_SURFACE_PADDING;
    out_shape->x_hot = x_hot;
    out_shape->y_hot = y_hot;
    return ASI_DISP_CURSOR_OK;
}

static void asi_disp_cursor_outline_inverted(
    uint8_t *target,
    const uint64_t invert_rows[ASI_DISP_CURSOR_MAX_HEIGHT],
    uint32_t width, uint32_t height)
{
    uint32_t row;
    uint32_t col;

    for (row = 0; row < height; row++) {
        uint64_t bits = invert_rows[row];
        if (bits == 0u)
            continue;
        for (col = 0; col < width; col++) {
            int dr;
            int dc;

            if ((bits & (1ULL << col)) == 0u)
                continue;
            for (dr = -1; dr <= 1; dr++) {
                for (dc = -1; dc <= 1; dc++) {
                    int nr = (int)row + dr;
                    int nc = (int)col + dc;
                    size_t off;
                    uint32_t existing;

                    if (nr < 0 || nc < 0 ||
                        (uint32_t)nr >= height || (uint32_t)nc >= width)
                        continue;
                    off = (size_t)(ASI_DISP_CURSOR_SURFACE_PADDING + (uint32_t)nr) *
                              ASI_DISP_CURSOR_SURFACE_STRIDE +
                          (size_t)(ASI_DISP_CURSOR_SURFACE_PADDING + (uint32_t)nc) *
                              ASI_DISP_CURSOR_BYTES_PER_PIXEL;
                    memcpy(&existing, target + off, sizeof(existing));
                    if (existing == 0u) {
                        uint32_t white = 0xFFFFFFFFu;
                        memcpy(target + off, &white, sizeof(white));
                    }
                }
            }
        }
    }
}

int asi_disp_cursor_copy_monochrome(
    const void *pixels, uint32_t width, uint32_t height, uint32_t pitch,
    uint32_t x_hot, uint32_t y_hot, void *dst, size_t dst_capacity,
    struct asi_disp_cursor_shape *out_shape)
{
    const uint8_t *and_plane = (const uint8_t *)pixels;
    const uint8_t *xor_plane;
    uint8_t *target = (uint8_t *)dst;
    uint64_t invert_rows[ASI_DISP_CURSOR_MAX_HEIGHT];
    uint32_t min_pitch;
    uint32_t row;
    uint32_t col;
    bool has_invert = false;

    if (pixels == NULL || dst == NULL || out_shape == NULL)
        return ASI_DISP_CURSOR_ERR_ARGUMENT;
    if (width == 0 || height == 0 ||
        width > ASI_DISP_CURSOR_MAX_WIDTH ||
        height > ASI_DISP_CURSOR_MAX_HEIGHT ||
        x_hot >= width || y_hot >= height) {
        return ASI_DISP_CURSOR_ERR_RANGE;
    }
    min_pitch = (width + 7u) / 8u;
    if (pitch < min_pitch || dst_capacity < ASI_DISP_CURSOR_BUFFER_SIZE)
        return ASI_DISP_CURSOR_ERR_RANGE;

    xor_plane = and_plane + (size_t)height * pitch;
    memset(target, 0, ASI_DISP_CURSOR_BUFFER_SIZE);
    memset(invert_rows, 0, sizeof(invert_rows));

    for (row = 0; row < height; row++) {
        const uint8_t *and_row = and_plane + (size_t)row * pitch;
        const uint8_t *xor_row = xor_plane + (size_t)row * pitch;
        size_t dst_row_off =
            (size_t)(ASI_DISP_CURSOR_SURFACE_PADDING + row) *
                ASI_DISP_CURSOR_SURFACE_STRIDE +
            (size_t)ASI_DISP_CURSOR_SURFACE_PADDING *
                ASI_DISP_CURSOR_BYTES_PER_PIXEL;
        for (col = 0; col < width; col++) {
            uint8_t bit = (uint8_t)(0x80u >> (col & 7u));
            uint8_t a = (and_row[col >> 3] & bit) != 0u ? 1u : 0u;
            uint8_t x = (xor_row[col >> 3] & bit) != 0u ? 1u : 0u;
            uint32_t px = 0u;

            if (a == 0u && x == 0u) {
                px = 0xFF000000u;
            } else if (a == 0u && x != 0u) {
                px = 0xFFFFFFFFu;
            } else if (a != 0u && x != 0u) {
                px = 0xFF000000u;
                invert_rows[row] |= (1ULL << col);
                has_invert = true;
            }
            if (px != 0u) {
                memcpy(target + dst_row_off +
                           (size_t)col * ASI_DISP_CURSOR_BYTES_PER_PIXEL,
                       &px, sizeof(px));
            }
        }
    }
    if (has_invert)
        asi_disp_cursor_outline_inverted(target, invert_rows, width, height);

    out_shape->width = width;
    out_shape->height = height;
    out_shape->stride = ASI_DISP_CURSOR_SURFACE_STRIDE;
    out_shape->surface_width = ASI_DISP_CURSOR_SURFACE_WIDTH;
    out_shape->surface_height = ASI_DISP_CURSOR_SURFACE_HEIGHT;
    out_shape->origin_x = ASI_DISP_CURSOR_SURFACE_PADDING;
    out_shape->origin_y = ASI_DISP_CURSOR_SURFACE_PADDING;
    out_shape->x_hot = x_hot;
    out_shape->y_hot = y_hot;
    return ASI_DISP_CURSOR_OK;
}

int asi_disp_cursor_copy_masked_color(
    const void *pixels, uint32_t width, uint32_t height, uint32_t pitch,
    uint32_t x_hot, uint32_t y_hot, void *dst, size_t dst_capacity,
    struct asi_disp_cursor_shape *out_shape)
{
    const uint8_t *source = (const uint8_t *)pixels;
    uint8_t *target = (uint8_t *)dst;
    uint64_t invert_rows[ASI_DISP_CURSOR_MAX_HEIGHT];
    uint32_t row_bytes;
    uint32_t row;
    uint32_t col;
    bool has_invert = false;

    if (pixels == NULL || dst == NULL || out_shape == NULL)
        return ASI_DISP_CURSOR_ERR_ARGUMENT;
    if (width == 0 || height == 0 ||
        width > ASI_DISP_CURSOR_MAX_WIDTH ||
        height > ASI_DISP_CURSOR_MAX_HEIGHT ||
        x_hot >= width || y_hot >= height) {
        return ASI_DISP_CURSOR_ERR_RANGE;
    }
    row_bytes = width * ASI_DISP_CURSOR_BYTES_PER_PIXEL;
    if (pitch < row_bytes || dst_capacity < ASI_DISP_CURSOR_BUFFER_SIZE)
        return ASI_DISP_CURSOR_ERR_RANGE;

    memset(target, 0, ASI_DISP_CURSOR_BUFFER_SIZE);
    memset(invert_rows, 0, sizeof(invert_rows));

    for (row = 0; row < height; row++) {
        const uint8_t *src_row = source + (size_t)row * pitch;
        size_t dst_row_off =
            (size_t)(ASI_DISP_CURSOR_SURFACE_PADDING + row) *
                ASI_DISP_CURSOR_SURFACE_STRIDE +
            (size_t)ASI_DISP_CURSOR_SURFACE_PADDING *
                ASI_DISP_CURSOR_BYTES_PER_PIXEL;
        for (col = 0; col < width; col++) {
            uint32_t raw;
            uint32_t px = 0u;
            uint8_t mask;

            memcpy(&raw, src_row + (size_t)col * 4u, sizeof(raw));
            mask = (uint8_t)(raw >> 24);
            if (mask == 0u) {
                px = (raw & 0x00FFFFFFu) | 0xFF000000u;
            } else if ((raw & 0x00FFFFFFu) != 0u) {
                px = 0xFF000000u;
                invert_rows[row] |= (1ULL << col);
                has_invert = true;
            }
            if (px != 0u) {
                memcpy(target + dst_row_off +
                           (size_t)col * ASI_DISP_CURSOR_BYTES_PER_PIXEL,
                       &px, sizeof(px));
            }
        }
    }
    if (has_invert)
        asi_disp_cursor_outline_inverted(target, invert_rows, width, height);

    out_shape->width = width;
    out_shape->height = height;
    out_shape->stride = ASI_DISP_CURSOR_SURFACE_STRIDE;
    out_shape->surface_width = ASI_DISP_CURSOR_SURFACE_WIDTH;
    out_shape->surface_height = ASI_DISP_CURSOR_SURFACE_HEIGHT;
    out_shape->origin_x = ASI_DISP_CURSOR_SURFACE_PADDING;
    out_shape->origin_y = ASI_DISP_CURSOR_SURFACE_PADDING;
    out_shape->x_hot = x_hot;
    out_shape->y_hot = y_hot;
    return ASI_DISP_CURSOR_OK;
}

int asi_disp_cursor_copy_shape(
    uint32_t flags, const void *pixels, uint32_t width, uint32_t height,
    uint32_t pitch, uint32_t x_hot, uint32_t y_hot, void *dst,
    size_t dst_capacity, struct asi_disp_cursor_shape *out_shape)
{
    if (flags == ASI_DISP_CURSOR_FLAG_MONOCHROME) {
        return asi_disp_cursor_copy_monochrome(
            pixels, width, height, pitch, x_hot, y_hot,
            dst, dst_capacity, out_shape);
    }
    if (flags == ASI_DISP_CURSOR_FLAG_COLOR) {
        return asi_disp_cursor_copy_argb(
            pixels, width, height, pitch, x_hot, y_hot,
            dst, dst_capacity, out_shape);
    }
    if (flags == ASI_DISP_CURSOR_FLAG_MASKED_COLOR) {
        return asi_disp_cursor_copy_masked_color(
            pixels, width, height, pitch, x_hot, y_hot,
            dst, dst_capacity, out_shape);
    }
    return ASI_DISP_CURSOR_ERR_FORMAT;
}

int asi_disp_cursor_clip(
    const struct asi_disp_cursor_shape *shape, int32_t x, int32_t y,
    uint32_t display_width, uint32_t display_height,
    struct asi_disp_cursor_rects *out_rects)
{
    int64_t left;
    int64_t top;
    int64_t right;
    int64_t bottom;
    int64_t clipped_left;
    int64_t clipped_top;
    int64_t clipped_right;
    int64_t clipped_bottom;
    int64_t plane_left;
    int64_t plane_top;
    int64_t plane_width;
    int64_t plane_height;
    int64_t source_left;
    int64_t source_top;

    if (shape == NULL || out_rects == NULL ||
        shape->width == 0 || shape->height == 0 ||
        shape->width > ASI_DISP_CURSOR_MAX_WIDTH ||
        shape->height > ASI_DISP_CURSOR_MAX_HEIGHT ||
        shape->surface_width != ASI_DISP_CURSOR_SURFACE_WIDTH ||
        shape->surface_height != ASI_DISP_CURSOR_SURFACE_HEIGHT ||
        shape->stride != ASI_DISP_CURSOR_SURFACE_STRIDE ||
        shape->origin_x != ASI_DISP_CURSOR_SURFACE_PADDING ||
        shape->origin_y != ASI_DISP_CURSOR_SURFACE_PADDING ||
        display_width == 0 || display_height == 0) {
        return ASI_DISP_CURSOR_ERR_ARGUMENT;
    }
    memset(out_rects, 0, sizeof(*out_rects));
    left = x;
    top = y;
    right = left + shape->width;
    bottom = top + shape->height;
    clipped_left = left < 0 ? 0 : left;
    clipped_top = top < 0 ? 0 : top;
    clipped_right = right > display_width ? display_width : right;
    clipped_bottom = bottom > display_height ? display_height : bottom;
    if (clipped_left >= clipped_right || clipped_top >= clipped_bottom)
        return ASI_DISP_CURSOR_OK;

    if (display_width < ASI_DISP_CURSOR_MIN_PLANE_WIDTH ||
        display_height < ASI_DISP_CURSOR_MIN_PLANE_HEIGHT) {
        return ASI_DISP_CURSOR_ERR_RANGE;
    }

    plane_width = clipped_right - clipped_left;
    if (plane_width < ASI_DISP_CURSOR_MIN_PLANE_WIDTH)
        plane_width = ASI_DISP_CURSOR_MIN_PLANE_WIDTH;
    plane_height = clipped_bottom - clipped_top;
    if (plane_height < ASI_DISP_CURSOR_MIN_PLANE_HEIGHT)
        plane_height = ASI_DISP_CURSOR_MIN_PLANE_HEIGHT;

    plane_left = clipped_left;
    if (plane_left + plane_width > display_width)
        plane_left = (int64_t)display_width - plane_width;
    plane_top = clipped_top;
    if (plane_top + plane_height > display_height)
        plane_top = (int64_t)display_height - plane_height;

    source_left = (int64_t)shape->origin_x + plane_left - left;
    source_top = (int64_t)shape->origin_y + plane_top - top;
    if (source_left < 0 || source_top < 0 ||
        source_left + plane_width > shape->surface_width ||
        source_top + plane_height > shape->surface_height) {
        return ASI_DISP_CURSOR_ERR_RANGE;
    }

    out_rects->src_x = (uint32_t)source_left;
    out_rects->src_y = (uint32_t)source_top;
    out_rects->dst_x = (uint32_t)plane_left;
    out_rects->dst_y = (uint32_t)plane_top;
    out_rects->width = (uint32_t)plane_width;
    out_rects->height = (uint32_t)plane_height;
    out_rects->visible = 1;
    return ASI_DISP_CURSOR_OK;
}

int asi_disp_cursor_select_buffer(
    uint32_t buffer_count, uint32_t current_buffer, uint64_t claimed_mask,
    uint32_t *out_buffer)
{
    uint32_t candidate;
    uint32_t offset;

    if (buffer_count == 0u || buffer_count > 64u || out_buffer == NULL ||
        current_buffer > buffer_count) {
        return ASI_DISP_CURSOR_ERR_ARGUMENT;
    }
    for (offset = 0u; offset < buffer_count; offset++) {
        candidate = current_buffer == buffer_count
                        ? offset
                        : (current_buffer + 1u + offset) % buffer_count;
        if ((claimed_mask & (UINT64_C(1) << candidate)) == 0u) {
            *out_buffer = candidate;
            return ASI_DISP_CURSOR_OK;
        }
    }
    return ASI_DISP_CURSOR_ERR_BUSY;
}

bool asi_disp_cursor_address_claimed(
    uint64_t address, bool admissions_closed, uint64_t accepted_address,
    uint64_t command_address, uint64_t desired_address,
    bool transaction_claimed)
{
    if (address == 0u)
        return false;
    return admissions_closed || address == accepted_address ||
           address == command_address || address == desired_address ||
           transaction_claimed;
}

void asi_disp_cursor_visibility_request(
    struct asi_disp_cursor_visibility *state, bool visible)
{
    if (state != NULL)
        state->requested_visible = visible ? 1u : 0u;
}

void asi_disp_cursor_visibility_commit(
    struct asi_disp_cursor_visibility *state, bool visible)
{
    if (state != NULL)
        state->hardware_visible = visible ? 1u : 0u;
}

void asi_disp_cursor_visibility_lose_firmware_state(
    struct asi_disp_cursor_visibility *state)
{
    if (state != NULL)
        state->hardware_visible = 0u;
}

bool asi_disp_cursor_visibility_target(
    const struct asi_disp_cursor_visibility *state, bool shape_valid,
    bool source_visible, bool panel_powered)
{
    return state != NULL && state->requested_visible != 0u && shape_valid &&
           source_visible && panel_powered;
}
