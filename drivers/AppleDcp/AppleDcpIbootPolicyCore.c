/* SPDX-License-Identifier: MIT */
#include "AppleDcpIbootPolicyCore.h"

#include <string.h>

uint32_t asi_dcp_target_fps_16_16(uint32_t width, uint32_t height)
{
    if ((width == ASI_DCP_J414S_WIDTH && height == ASI_DCP_J414S_HEIGHT) ||
        (width == 3456u && height == 2234u))
        return ASI_DCP_J414S_TARGET_FPS;
    return 60u << 16;
}

static int timing_payload_valid(const uint8_t *payload, size_t payload_size,
                                uint32_t *count)
{
    if (payload == NULL || count == NULL) {
        return ASI_DCP_IBOOT_POLICY_ERR_ARGUMENT;
    }
    if (asi_dcp_ib_timing_modes_count_parse(payload, payload_size,
                                               count) != ASI_DCP_OK ||
        *count == 0 ||
        *count > (payload_size - ASI_DCP_MODES_RESP_HDR_SIZE) /
                     ASI_DCP_TIMING_MODE_SIZE) {
        return ASI_DCP_IBOOT_POLICY_ERR_RANGE;
    }
    return ASI_DCP_IBOOT_POLICY_OK;
}

int asi_dcp_iboot_select_timing(
    const uint8_t *payload, size_t payload_size, uint32_t width,
    uint32_t height, uint32_t target_fps,
    uint8_t selected[ASI_DCP_TIMING_MODE_SIZE], uint32_t *selected_fps)
{
    uint64_t best_distance = UINT64_MAX;
    uint32_t count;
    uint32_t index;
    int found = 0;
    int status;

    if (selected == NULL || selected_fps == NULL || width == 0 ||
        height == 0) {
        return ASI_DCP_IBOOT_POLICY_ERR_ARGUMENT;
    }
    status = timing_payload_valid(payload, payload_size, &count);
    if (status != ASI_DCP_IBOOT_POLICY_OK) {
        return status;
    }
    for (index = 0; index < count; index++) {
        uint32_t valid;
        uint32_t candidate_width;
        uint32_t candidate_height;
        uint32_t fps;
        uint64_t distance;

        if (asi_dcp_timing_mode_at_parse(
                payload, payload_size, index, &valid, &candidate_width,
                &candidate_height, &fps) != ASI_DCP_OK) {
            return ASI_DCP_IBOOT_POLICY_ERR_RANGE;
        }
        if (valid == 0 || candidate_width != width ||
            candidate_height != height) {
            continue;
        }
        distance = fps >= target_fps ? (uint64_t)fps - target_fps
                                     : (uint64_t)target_fps - fps;
        if (!found || distance < best_distance) {
            const uint8_t *entry =
                payload + ASI_DCP_MODES_RESP_HDR_SIZE +
                (size_t)index * ASI_DCP_TIMING_MODE_SIZE;

            memcpy(selected, entry, ASI_DCP_TIMING_MODE_SIZE);
            *selected_fps = fps;
            best_distance = distance;
            found = 1;
        }
    }
    return found ? ASI_DCP_IBOOT_POLICY_OK
                 : ASI_DCP_IBOOT_POLICY_ERR_NOT_FOUND;
}

static int color_better(uint32_t bpp, uint32_t colorimetry,
                        uint32_t encoding, uint32_t eotf,
                        uint32_t best_bpp, uint32_t best_colorimetry,
                        uint32_t best_encoding, uint32_t best_eotf)
{
    if ((bpp <= 32u) != (best_bpp <= 32u)) {
        return bpp <= 32u;
    }
    if (bpp != best_bpp) {
        return bpp > best_bpp;
    }
    if (colorimetry != best_colorimetry) {
        return colorimetry < best_colorimetry;
    }
    if (encoding != best_encoding) {
        return encoding < best_encoding;
    }
    return eotf < best_eotf;
}

int asi_dcp_iboot_select_color(
    const uint8_t *payload, size_t payload_size,
    uint8_t selected[ASI_DCP_COLOR_MODE_SIZE])
{
    uint32_t count;
    uint32_t index;
    uint32_t best_colorimetry = 0;
    uint32_t best_eotf = 0;
    uint32_t best_encoding = 0;
    uint32_t best_bpp = 0;
    int found = 0;

    if (payload == NULL || selected == NULL ||
        asi_dcp_ib_color_modes_count_parse(payload, payload_size,
                                              &count) != ASI_DCP_OK ||
        count == 0 ||
        count > (payload_size - ASI_DCP_MODES_RESP_HDR_SIZE) /
                    ASI_DCP_COLOR_MODE_SIZE) {
        return payload == NULL || selected == NULL
                   ? ASI_DCP_IBOOT_POLICY_ERR_ARGUMENT
                   : ASI_DCP_IBOOT_POLICY_ERR_RANGE;
    }
    for (index = 0; index < count; index++) {
        uint32_t valid;
        uint32_t colorimetry;
        uint32_t eotf;
        uint32_t encoding;
        uint32_t bpp;

        if (asi_dcp_color_mode_at_parse(
                payload, payload_size, index, &valid, &colorimetry, &eotf,
                &encoding, &bpp) != ASI_DCP_OK) {
            return ASI_DCP_IBOOT_POLICY_ERR_RANGE;
        }
        if (valid == 0) {
            continue;
        }
        if (!found || color_better(bpp, colorimetry, encoding, eotf,
                                   best_bpp, best_colorimetry,
                                   best_encoding, best_eotf)) {
            const uint8_t *entry =
                payload + ASI_DCP_MODES_RESP_HDR_SIZE +
                (size_t)index * ASI_DCP_COLOR_MODE_SIZE;

            memcpy(selected, entry, ASI_DCP_COLOR_MODE_SIZE);
            best_bpp = bpp;
            best_colorimetry = colorimetry;
            best_encoding = encoding;
            best_eotf = eotf;
            found = 1;
        }
    }
    return found ? ASI_DCP_IBOOT_POLICY_OK
                 : ASI_DCP_IBOOT_POLICY_ERR_NOT_FOUND;
}
