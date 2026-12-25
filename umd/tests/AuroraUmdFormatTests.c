/* SPDX-License-Identifier: MIT
 *
 * Host tests for the portable DXGI_FORMAT description.
 */

#include "aurora_umd_format.h"

#include <stdio.h>
#include <stdlib.h>

static void
check(int condition, const char *what)
{
    if (!condition) {
        printf("FAIL: %s\n", what);
        exit(1);
    }
}

/* Fail closed: anything not in the table reports nothing.  A stray cap bit on
 * an undescribed format would let the runtime create a resource whose layout
 * this driver cannot compute. */
static void
test_unknown_formats_report_nothing(void)
{
    check(aurora_umd_format_lookup(AURORA_FMT_UNKNOWN) == NULL,
          "DXGI_FORMAT_UNKNOWN is not described");
    check(aurora_umd_format_caps(AURORA_FMT_UNKNOWN) == 0u,
          "DXGI_FORMAT_UNKNOWN reports no caps");
    check(aurora_umd_format_caps(0xffffffffu) == 0u,
          "garbage format reports no caps");
    /* 130 is DXGI_FORMAT_P208, deliberately absent from the table. */
    check(aurora_umd_format_caps(130u) == 0u,
          "an undescribed video format reports no caps");
    check(aurora_umd_format_row_pitch(0xffffffffu, 16u) == 0u,
          "garbage format has no row pitch");

    printf("aurora-umd-format-unknown: OK\n");
}

/* Every cap the table advertises must be one of the five DDI bits, and
 * BLENDABLE is only legal alongside RENDERTARGET (d3d10umddi.h:427: "can only
 * be set if format can be renderTarget"). */
static void
test_cap_bits_are_wellformed(void)
{
    static const uint32_t kAll =
        AURORA_FMTCAP_SHADER_SAMPLE | AURORA_FMTCAP_RENDER_TARGET |
        AURORA_FMTCAP_BLENDABLE | AURORA_FMTCAP_MULTISAMPLE_RT |
        AURORA_FMTCAP_MULTISAMPLE_LOAD;

    static const uint32_t kProbe[] = {
        AURORA_FMT_R8G8B8A8_UNORM, AURORA_FMT_B8G8R8A8_UNORM,
        AURORA_FMT_R32G32B32A32_FLOAT, AURORA_FMT_R16G16B16A16_FLOAT,
        AURORA_FMT_R32_UINT, AURORA_FMT_D32_FLOAT,
        AURORA_FMT_D24_UNORM_S8_UINT, AURORA_FMT_D16_UNORM,
        AURORA_FMT_BC1_UNORM, AURORA_FMT_BC5_UNORM,
        AURORA_FMT_R8_UNORM, AURORA_FMT_A8_UNORM,
        AURORA_FMT_R10G10B10A2_UNORM
    };
    size_t i;

    for (i = 0; i < sizeof kProbe / sizeof kProbe[0]; ++i) {
        uint32_t caps = aurora_umd_format_caps(kProbe[i]);

        check(caps != 0u, "probe format is described");
        check((caps & ~kAll) == 0u, "no cap bit outside the DDI's five");
        if (caps & AURORA_FMTCAP_BLENDABLE) {
            check((caps & AURORA_FMTCAP_RENDER_TARGET) != 0u,
                  "BLENDABLE implies RENDERTARGET");
        }
    }

    /* MSAA is not implemented behind this DDI, so it must not be advertised
     * anywhere.  This test is the guard against advertising it by accident
     * when a format row is added. */
    check((aurora_umd_format_caps(AURORA_FMT_R8G8B8A8_UNORM) &
           (AURORA_FMTCAP_MULTISAMPLE_RT | AURORA_FMTCAP_MULTISAMPLE_LOAD)) == 0u,
          "MSAA is not advertised while it is not implemented");

    /* BCn is sample-only in D3D: it can never be a render target. */
    check(aurora_umd_format_caps(AURORA_FMT_BC3_UNORM) ==
              AURORA_FMTCAP_SHADER_SAMPLE,
          "BC3 is sample-only");

    printf("aurora-umd-format-caps: OK\n");
}

static void
test_row_pitch_and_slice(void)
{
    /* Uncompressed: pitch is width * bytes. */
    check(aurora_umd_format_row_pitch(AURORA_FMT_R8G8B8A8_UNORM, 1024u) ==
              4096ull,
          "RGBA8 pitch at 1024");
    check(aurora_umd_format_row_pitch(AURORA_FMT_R8_UNORM, 3024u) == 3024ull,
          "R8 pitch at the J414s panel width");
    check(aurora_umd_format_row_pitch(AURORA_FMT_R32G32B32A32_FLOAT, 4u) ==
              64ull,
          "RGBA32F pitch at 4");

    /* Block compressed: 4x4 blocks, rounded up. */
    check(aurora_umd_format_row_pitch(AURORA_FMT_BC1_UNORM, 16u) == 32ull,
          "BC1 pitch at 16 is 4 blocks * 8 bytes");
    check(aurora_umd_format_row_pitch(AURORA_FMT_BC1_UNORM, 1u) == 8ull,
          "BC1 pitch at 1 rounds up to one block");
    check(aurora_umd_format_row_pitch(AURORA_FMT_BC3_UNORM, 17u) == 80ull,
          "BC3 pitch at 17 rounds up to 5 blocks * 16 bytes");

    check(aurora_umd_format_slice_size(AURORA_FMT_BC1_UNORM, 16u, 16u) ==
              128ull,
          "BC1 16x16 is 4x4 blocks * 8 bytes");
    check(aurora_umd_format_slice_size(AURORA_FMT_BC1_UNORM, 1u, 1u) == 8ull,
          "BC1 1x1 is one block");
    check(aurora_umd_format_slice_size(AURORA_FMT_R8G8B8A8_UNORM,
                                       3024u, 1964u) == 23756544ull,
          "RGBA8 at the J414s inherited framebuffer geometry");

    /* Zero extents are not a valid resource and must not produce a size. */
    check(aurora_umd_format_row_pitch(AURORA_FMT_R8G8B8A8_UNORM, 0u) == 0u,
          "zero width has no pitch");
    check(aurora_umd_format_slice_size(AURORA_FMT_R8G8B8A8_UNORM, 16u, 0u) == 0u,
          "zero height has no slice size");

    /* The widest legal texture at the widest format must still be exact and
     * must not wrap: 2^32-1 texels * 16 bytes exceeds 32 bits. */
    check(aurora_umd_format_row_pitch(AURORA_FMT_R32G32B32A32_FLOAT,
                                      0xffffffffu) == 0xffffffff0ull,
          "maximum-width RGBA32F pitch does not wrap 32 bits");

    printf("aurora-umd-format-pitch: OK\n");
}

static void
test_mip_count(void)
{
    check(aurora_umd_format_mip_count(1u, 1u, 1u) == 1u, "1x1x1 has 1 mip");
    check(aurora_umd_format_mip_count(2u, 1u, 1u) == 2u, "2x1x1 has 2 mips");
    check(aurora_umd_format_mip_count(256u, 256u, 1u) == 9u,
          "256x256 has 9 mips");
    check(aurora_umd_format_mip_count(3024u, 1964u, 1u) == 12u,
          "3024x1964 has 12 mips");
    check(aurora_umd_format_mip_count(0u, 0u, 0u) == 1u,
          "degenerate extents still yield one level");
    check(aurora_umd_format_mip_count(0x80000000u, 1u, 1u) == 32u,
          "2^31 has 32 mips");

    printf("aurora-umd-format-mips: OK\n");
}

static void
test_table_is_not_truncated(void)
{
    check(aurora_umd_format_table_size() >= 40,
          "format table still covers the core set");
    printf("aurora-umd-format-table: OK\n");
}

int
main(void)
{
    test_unknown_formats_report_nothing();
    test_cap_bits_are_wellformed();
    test_row_pitch_and_slice();
    test_mip_count();
    test_table_is_not_truncated();
    return 0;
}
