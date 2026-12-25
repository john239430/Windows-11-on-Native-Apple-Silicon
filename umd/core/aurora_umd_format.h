/* SPDX-License-Identifier: MIT
 *
 * Portable DXGI_FORMAT description used by pfnCheckFormatSupport,
 * pfnCalcPrivateResourceSize and the resource layout maths.
 *
 * The DXGI_FORMAT values are mirrored here rather than included so this
 * translation unit stays host-testable; umd/ddi/aurora_devicefuncs.c carries
 * _Static_asserts tying each mirrored value back to <dxgiformat.h>.  Mirroring
 * a foreign ABI and asserting it at the Windows boundary is the same
 * discipline as drivers/AppleAgxGpu/cores/kmd-uapi-core/kmd_uapi.h.
 *
 * Fail-closed rule: a format this table does not describe reports *zero*
 * support.  Reporting support for a format the backend cannot actually lay out
 * would surface as corrupted pixels or an out-of-bounds map, both far harder
 * to diagnose than a clean E_INVALIDARG from the runtime.
 */

#ifndef AURORA_UMD_FORMAT_H
#define AURORA_UMD_FORMAT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Mirror of the DXGI_FORMAT values this driver describes. */
enum aurora_umd_format {
    AURORA_FMT_UNKNOWN                 = 0,
    AURORA_FMT_R32G32B32A32_FLOAT      = 2,
    AURORA_FMT_R32G32B32A32_UINT       = 3,
    AURORA_FMT_R32G32B32A32_SINT       = 4,
    AURORA_FMT_R16G16B16A16_FLOAT      = 10,
    AURORA_FMT_R16G16B16A16_UNORM      = 11,
    AURORA_FMT_R16G16B16A16_UINT       = 12,
    AURORA_FMT_R16G16B16A16_SNORM      = 13,
    AURORA_FMT_R16G16B16A16_SINT       = 14,
    AURORA_FMT_R32G32_FLOAT            = 16,
    AURORA_FMT_R32G32_UINT             = 17,
    AURORA_FMT_R32G32_SINT             = 18,
    AURORA_FMT_R10G10B10A2_UNORM       = 24,
    AURORA_FMT_R11G11B10_FLOAT         = 26,
    AURORA_FMT_R8G8B8A8_UNORM          = 28,
    AURORA_FMT_R8G8B8A8_UNORM_SRGB     = 29,
    AURORA_FMT_R8G8B8A8_UINT           = 30,
    AURORA_FMT_R8G8B8A8_SNORM          = 31,
    AURORA_FMT_R8G8B8A8_SINT           = 32,
    AURORA_FMT_R16G16_FLOAT            = 34,
    AURORA_FMT_R16G16_UNORM            = 35,
    AURORA_FMT_R16G16_UINT             = 36,
    AURORA_FMT_R16G16_SNORM            = 37,
    AURORA_FMT_R16G16_SINT             = 38,
    AURORA_FMT_D32_FLOAT               = 40,
    AURORA_FMT_R32_FLOAT               = 41,
    AURORA_FMT_R32_UINT                = 42,
    AURORA_FMT_R32_SINT                = 43,
    AURORA_FMT_D24_UNORM_S8_UINT       = 45,
    AURORA_FMT_R8G8_UNORM              = 49,
    AURORA_FMT_R8G8_UINT               = 50,
    AURORA_FMT_R8G8_SNORM              = 51,
    AURORA_FMT_R8G8_SINT               = 52,
    AURORA_FMT_R16_FLOAT               = 54,
    AURORA_FMT_D16_UNORM               = 55,
    AURORA_FMT_R16_UNORM               = 56,
    AURORA_FMT_R16_UINT                = 57,
    AURORA_FMT_R16_SNORM               = 58,
    AURORA_FMT_R16_SINT                = 59,
    AURORA_FMT_R8_UNORM                = 61,
    AURORA_FMT_R8_UINT                 = 62,
    AURORA_FMT_R8_SNORM                = 63,
    AURORA_FMT_R8_SINT                 = 64,
    AURORA_FMT_A8_UNORM                = 65,
    AURORA_FMT_BC1_UNORM               = 71,
    AURORA_FMT_BC1_UNORM_SRGB          = 72,
    AURORA_FMT_BC2_UNORM               = 74,
    AURORA_FMT_BC2_UNORM_SRGB          = 75,
    AURORA_FMT_BC3_UNORM               = 77,
    AURORA_FMT_BC3_UNORM_SRGB          = 78,
    AURORA_FMT_BC4_UNORM               = 80,
    AURORA_FMT_BC5_UNORM               = 83,
    AURORA_FMT_B8G8R8A8_UNORM          = 87,
    AURORA_FMT_B8G8R8X8_UNORM          = 88,
    AURORA_FMT_B8G8R8A8_UNORM_SRGB     = 91
};

/* Mirror of the D3D10_DDI_FORMAT_SUPPORT_* bits, WDK 26100.6584
 * um/d3d10umddi.h:425-429.  The DDI's format-capability set is much narrower
 * than the public D3D11_FORMAT_SUPPORT API enum: there is no depth-stencil
 * bit and no mip-autogen bit at this layer, because the runtime derives those
 * from the bind flags it validates rather than from the driver.  Advertising a
 * bit that does not exist in the DDI would set a flag the runtime interprets
 * as something else entirely, so this list is exactly the header's. */
enum {
    AURORA_FMTCAP_SHADER_SAMPLE     = 0x00000001u, /* :425 */
    AURORA_FMTCAP_RENDER_TARGET     = 0x00000002u, /* :426 */
    AURORA_FMTCAP_BLENDABLE         = 0x00000004u, /* :427 */
    AURORA_FMTCAP_MULTISAMPLE_RT    = 0x00000008u, /* :428 */
    AURORA_FMTCAP_MULTISAMPLE_LOAD  = 0x00000010u  /* :429 */
};

struct aurora_umd_format_info {
    uint32_t format;       /* enum aurora_umd_format */
    uint8_t  bytes;        /* bytes per pixel, or per compressed block */
    uint8_t  block_w;      /* 1 for uncompressed */
    uint8_t  block_h;      /* 1 for uncompressed */
    uint32_t caps;         /* AURORA_FMTCAP_* the driver may advertise */
};

/* Description for `format`, or NULL when the format is not described.
 * NULL is the fail-closed answer and callers must report zero caps. */
const struct aurora_umd_format_info *
aurora_umd_format_lookup(uint32_t format);

/* Caps to report from pfnCheckFormatSupport.  Zero for undescribed formats. */
uint32_t aurora_umd_format_caps(uint32_t format);

/* Row pitch in bytes for `width` texels, or 0 on overflow / unknown format.
 * Overflow returns 0 rather than wrapping: a wrapped pitch becomes an
 * undersized allocation that the GPU then writes past. */
uint64_t aurora_umd_format_row_pitch(uint32_t format, uint32_t width);

/* Bytes for a tightly packed `width` x `height` slice, 0 on overflow. */
uint64_t aurora_umd_format_slice_size(uint32_t format,
                                      uint32_t width,
                                      uint32_t height);

/* Number of mip levels for the given dimensions (>= 1). */
uint32_t aurora_umd_format_mip_count(uint32_t width,
                                     uint32_t height,
                                     uint32_t depth);

/* Count of described formats; used by the host tests to detect silent
 * truncation of the table. */
size_t aurora_umd_format_table_size(void);

#ifdef __cplusplus
}
#endif

#endif /* AURORA_UMD_FORMAT_H */
