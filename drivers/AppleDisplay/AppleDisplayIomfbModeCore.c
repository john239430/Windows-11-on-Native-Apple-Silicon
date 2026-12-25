/* SPDX-License-Identifier: MIT */
#include "AppleDisplayIomfbModeCore.h"

#include "AppleDisplayModeCore.h"

int asi_disp_iomfb_mode_select(
    const struct asi_dcp_iomfb_timing_catalog *catalog,
    bool fixed120_requested, uint32_t width, uint32_t height,
    struct asi_dcp_iomfb_timing_mode *selected)
{
    const struct asi_dcp_iomfb_timing_mode *candidate;
    uint32_t target_hz;
    uint8_t expected_timestamps;

    if (catalog == NULL || selected == NULL)
        return ASI_DISP_IOMFB_MODE_ERR_ARGUMENT;
    candidate = fixed120_requested ? &catalog->hz120 : &catalog->hz60;
    if (candidate->valid == 0u)
        return ASI_DISP_IOMFB_MODE_ERR_NOT_FOUND;
    target_hz = fixed120_requested ? ASI_DISP_J414S_REFRESH_HZ
                                   : ASI_DISP_J414S_FALLBACK_REFRESH_HZ;
    expected_timestamps = fixed120_requested ? 1u : 0u;
    if (!((width == ASI_DISP_J414S_WIDTH &&
           height == ASI_DISP_J414S_HEIGHT) ||
          (width == ASI_DISP_J516C_WIDTH &&
           height == ASI_DISP_J516C_HEIGHT)) ||
        candidate->h_active != width || candidate->v_active != height ||
        candidate->h_total < candidate->h_active ||
        candidate->v_total < candidate->v_active ||
        candidate->h_front_porch > candidate->h_total - candidate->h_active ||
        candidate->h_sync_width >
            candidate->h_total - candidate->h_active -
                candidate->h_front_porch ||
        candidate->v_front_porch > candidate->v_total - candidate->v_active ||
        candidate->v_sync_width >
            candidate->v_total - candidate->v_active -
                candidate->v_front_porch ||
        !asi_disp_fps_matches_hz(candidate->precise_sync_rate, target_hz) ||
        candidate->use_swap_timestamps != expected_timestamps) {
        return ASI_DISP_IOMFB_MODE_ERR_RANGE;
    }
    *selected = *candidate;
    return ASI_DISP_IOMFB_MODE_OK;
}
