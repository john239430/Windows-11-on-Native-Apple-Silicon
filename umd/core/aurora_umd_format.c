/* SPDX-License-Identifier: MIT
 *
 * Portable DXGI_FORMAT description.  See aurora_umd_format.h.
 */

#include "aurora_umd_format.h"

#define SAMP  AURORA_FMTCAP_SHADER_SAMPLE
#define RT    AURORA_FMTCAP_RENDER_TARGET
#define BLEND AURORA_FMTCAP_BLENDABLE

/* MSAA is not advertised anywhere in this table.  The DDI's
 * MULTISAMPLE_RENDERTARGET / MULTISAMPLE_LOAD bits are a promise that the
 * driver can resolve and `ld2dms` those formats, and nothing behind this DDI
 * can do either yet.  Mesa's d3d10umd guards the same two bits behind its own
 * SUPPORT_MSAA switch (Device.cpp:478-483, :490-493) for the same reason.
 *
 * Depth formats therefore report SAMP only: the depth-stencil bind path is
 * validated by the runtime from the bind flags, not from a caps bit. */
#define COLOR_BLENDABLE (SAMP | RT | BLEND)
#define COLOR_INTEGER   (SAMP | RT)
#define DEPTH_ONLY      (SAMP)

static const struct aurora_umd_format_info kFormats[] = {
    /* 128-bit */
    { AURORA_FMT_R32G32B32A32_FLOAT,  16, 1, 1, COLOR_BLENDABLE },
    { AURORA_FMT_R32G32B32A32_UINT,   16, 1, 1, COLOR_INTEGER },
    { AURORA_FMT_R32G32B32A32_SINT,   16, 1, 1, COLOR_INTEGER },

    /* 64-bit */
    { AURORA_FMT_R16G16B16A16_FLOAT,   8, 1, 1, COLOR_BLENDABLE },
    { AURORA_FMT_R16G16B16A16_UNORM,   8, 1, 1, COLOR_BLENDABLE },
    { AURORA_FMT_R16G16B16A16_UINT,    8, 1, 1, COLOR_INTEGER },
    { AURORA_FMT_R16G16B16A16_SNORM,   8, 1, 1, COLOR_BLENDABLE },
    { AURORA_FMT_R16G16B16A16_SINT,    8, 1, 1, COLOR_INTEGER },
    { AURORA_FMT_R32G32_FLOAT,         8, 1, 1, COLOR_BLENDABLE },
    { AURORA_FMT_R32G32_UINT,          8, 1, 1, COLOR_INTEGER },
    { AURORA_FMT_R32G32_SINT,          8, 1, 1, COLOR_INTEGER },

    /* 32-bit */
    { AURORA_FMT_R10G10B10A2_UNORM,    4, 1, 1, COLOR_BLENDABLE },
    { AURORA_FMT_R11G11B10_FLOAT,      4, 1, 1, COLOR_BLENDABLE },
    { AURORA_FMT_R8G8B8A8_UNORM,       4, 1, 1, COLOR_BLENDABLE },
    { AURORA_FMT_R8G8B8A8_UNORM_SRGB,  4, 1, 1, COLOR_BLENDABLE },
    { AURORA_FMT_R8G8B8A8_UINT,        4, 1, 1, COLOR_INTEGER },
    { AURORA_FMT_R8G8B8A8_SNORM,       4, 1, 1, COLOR_BLENDABLE },
    { AURORA_FMT_R8G8B8A8_SINT,        4, 1, 1, COLOR_INTEGER },
    { AURORA_FMT_R16G16_FLOAT,         4, 1, 1, COLOR_BLENDABLE },
    { AURORA_FMT_R16G16_UNORM,         4, 1, 1, COLOR_BLENDABLE },
    { AURORA_FMT_R16G16_UINT,          4, 1, 1, COLOR_INTEGER },
    { AURORA_FMT_R16G16_SNORM,         4, 1, 1, COLOR_BLENDABLE },
    { AURORA_FMT_R16G16_SINT,          4, 1, 1, COLOR_INTEGER },
    { AURORA_FMT_R32_FLOAT,            4, 1, 1, COLOR_BLENDABLE },
    { AURORA_FMT_R32_UINT,             4, 1, 1, COLOR_INTEGER },
    { AURORA_FMT_R32_SINT,             4, 1, 1, COLOR_INTEGER },
    { AURORA_FMT_B8G8R8A8_UNORM,       4, 1, 1, COLOR_BLENDABLE },
    { AURORA_FMT_B8G8R8X8_UNORM,       4, 1, 1, COLOR_BLENDABLE },
    { AURORA_FMT_B8G8R8A8_UNORM_SRGB,  4, 1, 1, COLOR_BLENDABLE },

    /* depth/stencil */
    { AURORA_FMT_D32_FLOAT,            4, 1, 1, DEPTH_ONLY },
    { AURORA_FMT_D24_UNORM_S8_UINT,    4, 1, 1, DEPTH_ONLY },
    { AURORA_FMT_D16_UNORM,            2, 1, 1, DEPTH_ONLY },

    /* 16-bit */
    { AURORA_FMT_R8G8_UNORM,           2, 1, 1, COLOR_BLENDABLE },
    { AURORA_FMT_R8G8_UINT,            2, 1, 1, COLOR_INTEGER },
    { AURORA_FMT_R8G8_SNORM,           2, 1, 1, COLOR_BLENDABLE },
    { AURORA_FMT_R8G8_SINT,            2, 1, 1, COLOR_INTEGER },
    { AURORA_FMT_R16_FLOAT,            2, 1, 1, COLOR_BLENDABLE },
    { AURORA_FMT_R16_UNORM,            2, 1, 1, COLOR_BLENDABLE },
    { AURORA_FMT_R16_UINT,             2, 1, 1, COLOR_INTEGER },
    { AURORA_FMT_R16_SNORM,            2, 1, 1, COLOR_BLENDABLE },
    { AURORA_FMT_R16_SINT,             2, 1, 1, COLOR_INTEGER },

    /* 8-bit */
    { AURORA_FMT_R8_UNORM,             1, 1, 1, COLOR_BLENDABLE },
    { AURORA_FMT_R8_UINT,              1, 1, 1, COLOR_INTEGER },
    { AURORA_FMT_R8_SNORM,             1, 1, 1, COLOR_BLENDABLE },
    { AURORA_FMT_R8_SINT,              1, 1, 1, COLOR_INTEGER },
    { AURORA_FMT_A8_UNORM,             1, 1, 1, COLOR_BLENDABLE },

    /* Block compressed.  Sample-only: BCn is never a render target in D3D. */
    { AURORA_FMT_BC1_UNORM,            8, 4, 4, SAMP },
    { AURORA_FMT_BC1_UNORM_SRGB,       8, 4, 4, SAMP },
    { AURORA_FMT_BC2_UNORM,           16, 4, 4, SAMP },
    { AURORA_FMT_BC2_UNORM_SRGB,      16, 4, 4, SAMP },
    { AURORA_FMT_BC3_UNORM,           16, 4, 4, SAMP },
    { AURORA_FMT_BC3_UNORM_SRGB,      16, 4, 4, SAMP },
    { AURORA_FMT_BC4_UNORM,            8, 4, 4, SAMP },
    { AURORA_FMT_BC5_UNORM,           16, 4, 4, SAMP }
};

#define AURORA_UMD_FORMAT_COUNT (sizeof kFormats / sizeof kFormats[0])

const struct aurora_umd_format_info *
aurora_umd_format_lookup(uint32_t format)
{
    size_t i;

    if (format == (uint32_t)AURORA_FMT_UNKNOWN)
        return NULL;

    for (i = 0; i < AURORA_UMD_FORMAT_COUNT; ++i) {
        if (kFormats[i].format == format)
            return &kFormats[i];
    }
    return NULL;
}

uint32_t
aurora_umd_format_caps(uint32_t format)
{
    const struct aurora_umd_format_info *info = aurora_umd_format_lookup(format);

    return (info != NULL) ? info->caps : 0u;
}

uint64_t
aurora_umd_format_row_pitch(uint32_t format, uint32_t width)
{
    const struct aurora_umd_format_info *info = aurora_umd_format_lookup(format);
    uint64_t blocks;

    if (info == NULL || width == 0u)
        return 0u;

    blocks = ((uint64_t)width + info->block_w - 1u) / info->block_w;
    /* blocks <= 2^32 and bytes <= 16, so the product cannot overflow u64. */
    return blocks * (uint64_t)info->bytes;
}

uint64_t
aurora_umd_format_slice_size(uint32_t format, uint32_t width, uint32_t height)
{
    const struct aurora_umd_format_info *info = aurora_umd_format_lookup(format);
    uint64_t pitch;
    uint64_t rows;

    if (info == NULL || height == 0u)
        return 0u;

    pitch = aurora_umd_format_row_pitch(format, width);
    if (pitch == 0u)
        return 0u;

    rows = ((uint64_t)height + info->block_h - 1u) / info->block_h;
    if (rows != 0u && pitch > UINT64_MAX / rows)
        return 0u;

    return pitch * rows;
}

uint32_t
aurora_umd_format_mip_count(uint32_t width, uint32_t height, uint32_t depth)
{
    uint32_t largest = width;
    uint32_t levels = 1u;

    if (height > largest)
        largest = height;
    if (depth > largest)
        largest = depth;
    if (largest == 0u)
        return 1u;

    while (largest > 1u) {
        largest >>= 1;
        ++levels;
    }
    return levels;
}

size_t
aurora_umd_format_table_size(void)
{
    return AURORA_UMD_FORMAT_COUNT;
}
