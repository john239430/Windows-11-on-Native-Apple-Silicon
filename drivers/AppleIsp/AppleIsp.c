/* SPDX-License-Identifier: MIT */
/*
 * AppleIsp -- the AVStream (KS) capture minidriver for the J414s FaceTime
 * camera.  DriverEntry, the KSDEVICE dispatch, the filter and pin descriptors,
 * the published formats, and the capture/streaming command sequence.
 *
 * Reimplemented from the GPL-2.0 Linux driver drivers/media/platform/apple/isp/
 * (isp-cam.c isp_ch_configure_capture(), isp-v4l2.c) at Asahi linux-asahi
 * 030248d39b401c94695c9f7df2fed630d35120cd.  Command ordering and argument
 * values are firmware facts; the code is this project's own.  See LICENSES.md.
 */

#include "AppleIsp.h"

/* ------------------------------------------------------------------- GUIDs */

/*
 * NV12, as a KS media subtype.  The SDK's ksmedia.h does not define it, so it
 * is spelled out here in the standard FOURCC form: the four character codes in
 * Data1, then the fixed {0000-0010-8000-00AA00389B71} tail that every
 * FOURCC-derived DirectShow subtype carries.  'N''V''1''2' little-endian is
 * 0x3231564E.
 */
#define STATIC_NTASI_ISP_MEDIASUBTYPE_NV12                                         \
    0x3231564EL, 0x0000, 0x0010, 0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71

/*
 * Top-down 32-bit BGRA (MEDIASUBTYPE_RGB32 / BI_RGB) for Windows Camera UWP
 * and Media Foundation consumers whose D3D11 pipeline expects a BGRA shared
 * surface rather than a shared DXGI_FORMAT_NV12 texture.
 */
#define STATIC_NTASI_ISP_MEDIASUBTYPE_RGB32                                        \
    0xE436EB7EL, 0x524F, 0x11CE, 0x9F, 0x53, 0x00, 0x20, 0xAF, 0x0B, 0xA7, 0x70

static const GUID NTASI_ISP_MEDIASUBTYPE_RGB32 = {
    STATIC_NTASI_ISP_MEDIASUBTYPE_RGB32
};

static BOOLEAN AppleIspFormatIsRgb32(_In_opt_ const KSDATAFORMAT *Format)
{
    return Format != NULL &&
           IsEqualGUID(&Format->SubFormat, &NTASI_ISP_MEDIASUBTYPE_RGB32);
}

/* The private telemetry property set declared in AppleIsp.h.  No EXTERN_C on
 * the definition: in C that macro is a bare `extern`, and `extern ... = {...}`
 * is a definition with a redundant storage class.  A file-scope `const` in C
 * already has external linkage, so the header's declaration still matches. */
const GUID NTASI_ISP_PROPSETID_Telemetry = {
    0x0D5B2F21, 0x9E31, 0x4F7A,
    {0x9C, 0x2E, 0x4B, 0x1F, 0x1C, 0x9A, 0x5D, 0x80}
};

#ifndef MAKEFOURCC
#define MAKEFOURCC(a, b, c, d)                                                     \
    ((DWORD)(BYTE)(a) | ((DWORD)(BYTE)(b) << 8) | ((DWORD)(BYTE)(c) << 16) |       \
     ((DWORD)(BYTE)(d) << 24))
#endif

/* ------------------------------------------------------- published formats */

/*
 * The five landscape modes, and only those.
 *
 * Asahi shipped all ten presets and then spent nine months on application bugs
 * caused by portrait entries being picked as "the biggest mode"
 * (AsahiLinux/linux#384).  There is no upside to publishing a 1080x1920 webcam
 * on a laptop lid, so entries 1/3/5/7/9 are simply not offered.
 *
 * biWidth carries the STRIDE, not the visible width, which is the Windows
 * convention for planar formats; rcSource/rcTarget carry the visible rect.
 * On these five modes the stride happens to equal the width -- 1920, 1280 and
 * 640 are all already multiples of 64 -- and that coincidence is exactly why
 * the values below are cross-checked against ntasi_isp_nv12_geometry() at
 * device-add time instead of being trusted.  The moment anyone adds a mode
 * whose width is not 64-aligned (every portrait entry: 1080 -> 1088,
 * 1440 -> 1472, 720 -> 768, 480 -> 512) a hand-written width*bpp would produce
 * the green diagonal tearing the Asahi author documented, and it would produce
 * it only for that one mode.
 */
#define NTASI_ISP_DECLARE_RANGE(w, h, stride)                                      \
    {                                                                              \
        {   /* KSDATARANGE */                                                      \
            sizeof(KS_DATARANGE_VIDEO2), 0, 0, 0,                                  \
            {STATIC_KSDATAFORMAT_TYPE_VIDEO},                                      \
            {STATIC_NTASI_ISP_MEDIASUBTYPE_NV12},                                  \
            {STATIC_KSDATAFORMAT_SPECIFIER_VIDEOINFO2}                             \
        },                                                                         \
        TRUE,  /* bFixedSizeSamples   */                                           \
        FALSE, /* bTemporalCompression */                                          \
        0,     /* StreamDescriptionFlags */                                        \
        0,     /* MemoryAllocationFlags  */                                        \
        {                                                                          \
            {STATIC_KSDATAFORMAT_TYPE_VIDEO},                                      \
            0,                                                                     \
            {(w), (h)}, {(w), (h)}, {(w), (h)},                                    \
            1, 1, 1, 1,                                                            \
            {(w), (h)}, {(w), (h)},                                                \
            1, 1,                                                                  \
            0, 0, 0, 0,                                                            \
            NTASI_ISP_FRAME_INTERVAL_100NS,                                        \
            (LONGLONG)NTASI_ISP_FRAME_INTERVAL_100NS *                             \
                (NTASI_ISP_FRAME_RATE_FPS_MAX / NTASI_ISP_FRAME_RATE_FPS_MIN),     \
            (LONG)((stride) * (h) * 3 / 2 * 8 * NTASI_ISP_FRAME_RATE_FPS_MIN),     \
            (LONG)((stride) * (h) * 3 / 2 * 8 * NTASI_ISP_FRAME_RATE_FPS_MAX)      \
        },                                                                         \
        {   /* KS_VIDEOINFOHEADER2 -- the default format */                        \
            {0, 0, (w), (h)},                                                      \
            {0, 0, (w), (h)},                                                      \
            (DWORD)((stride) * (h) * 3 / 2 * 8 * NTASI_ISP_FRAME_RATE_FPS_MAX),    \
            0,                                                                     \
            NTASI_ISP_FRAME_INTERVAL_100NS,                                        \
            0, /* dwInterlaceFlags: progressive */                                 \
            0, /* dwCopyProtectFlags */                                            \
            (w), (h),                                                              \
            {0},                                                                   \
            0,                                                                     \
            {                                                                      \
                sizeof(KS_BITMAPINFOHEADER),                                       \
                (stride), /* biWidth carries the stride */                         \
                (h),                                                               \
                1,        /* biPlanes: always 1 for FOURCC formats */              \
                12,       /* biBitCount: NV12 is 12 bits per pixel  */             \
                MAKEFOURCC('N', 'V', '1', '2'),                                    \
                (DWORD)((stride) * (h) * 3 / 2),                                   \
                0, 0, 0, 0                                                         \
            }                                                                      \
        }                                                                          \
    }

/* Top-down 32-bit BGRA range (negative biHeight = top-down DIB). */
#define NTASI_ISP_DECLARE_RANGE_RGB32(w, h)                                        \
    {                                                                              \
        {   /* KSDATARANGE */                                                      \
            sizeof(KS_DATARANGE_VIDEO2), 0, 0, 0,                                  \
            {STATIC_KSDATAFORMAT_TYPE_VIDEO},                                      \
            {STATIC_NTASI_ISP_MEDIASUBTYPE_RGB32},                                 \
            {STATIC_KSDATAFORMAT_SPECIFIER_VIDEOINFO2}                             \
        },                                                                         \
        TRUE,  /* bFixedSizeSamples   */                                           \
        FALSE, /* bTemporalCompression */                                          \
        0,     /* StreamDescriptionFlags */                                        \
        0,     /* MemoryAllocationFlags  */                                        \
        {                                                                          \
            {STATIC_KSDATAFORMAT_TYPE_VIDEO},                                      \
            0,                                                                     \
            {(w), (h)}, {(w), (h)}, {(w), (h)},                                    \
            1, 1, 1, 1,                                                            \
            {(w), (h)}, {(w), (h)},                                                \
            1, 1,                                                                  \
            0, 0, 0, 0,                                                            \
            NTASI_ISP_FRAME_INTERVAL_100NS,                                        \
            NTASI_ISP_FRAME_INTERVAL_100NS,                                        \
            (DWORD)((w) * (h) * 4u * 8u * NTASI_ISP_FRAME_RATE_FPS_MAX),           \
            (DWORD)((w) * (h) * 4u * 8u * NTASI_ISP_FRAME_RATE_FPS_MAX)            \
        },                                                                         \
        {   /* KS_VIDEOINFOHEADER2 */                                              \
            {0, 0, (w), (h)},                                                      \
            {0, 0, (w), (h)},                                                      \
            (DWORD)((w) * (h) * 4u * 8u * NTASI_ISP_FRAME_RATE_FPS_MAX),           \
            0,                                                                     \
            NTASI_ISP_FRAME_INTERVAL_100NS,                                        \
            0, /* dwInterlaceFlags: progressive */                                 \
            0, /* dwCopyProtectFlags */                                            \
            (w), (h),                                                              \
            {0},                                                                   \
            0,                                                                     \
            {                                                                      \
                sizeof(KS_BITMAPINFOHEADER),                                       \
                (w),                                                               \
                -(h),     /* negative height = top-down BGRA32 */                  \
                1,                                                                 \
                32,                                                                \
                0,        /* BI_RGB */                                             \
                (DWORD)((w) * (h) * 4u),                                           \
                0, 0, 0, 0                                                         \
            }                                                                      \
        }                                                                          \
    }

/* RGB32 (BGRA) published first so Windows Camera UWP picks a Triton-native BGRA
 * preview surface; NV12 modes follow so isp-capture.exe and NV12 clients work unchanged. */
static const KS_DATARANGE_VIDEO2 g_FormatRgb32_1280x720 =
    NTASI_ISP_DECLARE_RANGE_RGB32(1280, 720);
static const KS_DATARANGE_VIDEO2 g_FormatRgb32_1920x1080 =
    NTASI_ISP_DECLARE_RANGE_RGB32(1920, 1080);

/* Modes 0, 2, 4, 6, 8 of ntasi_isp_j414s_modes, in table order. */
static const KS_DATARANGE_VIDEO2 g_FormatNv12_1920x1080 =
    NTASI_ISP_DECLARE_RANGE(1920, 1080, 1920);
static const KS_DATARANGE_VIDEO2 g_FormatNv12_1920x1440 =
    NTASI_ISP_DECLARE_RANGE(1920, 1440, 1920);
static const KS_DATARANGE_VIDEO2 g_FormatNv12_1280x720 =
    NTASI_ISP_DECLARE_RANGE(1280, 720, 1280);
static const KS_DATARANGE_VIDEO2 g_FormatNv12_1280x960 =
    NTASI_ISP_DECLARE_RANGE(1280, 960, 1280);
static const KS_DATARANGE_VIDEO2 g_FormatNv12_640x480 =
    NTASI_ISP_DECLARE_RANGE(640, 480, 640);

#define NTASI_ISP_RGB32_RANGE_COUNT 2u

static const PKSDATARANGE g_CapturePinRanges[] = {
    (PKSDATARANGE)&g_FormatRgb32_1280x720,
    (PKSDATARANGE)&g_FormatRgb32_1920x1080,
    (PKSDATARANGE)&g_FormatNv12_1920x1080,
    (PKSDATARANGE)&g_FormatNv12_1920x1440,
    (PKSDATARANGE)&g_FormatNv12_1280x720,
    (PKSDATARANGE)&g_FormatNv12_1280x960,
    (PKSDATARANGE)&g_FormatNv12_640x480,
};

/*
 * The published ranges, paired with the mode-table index they came from, so the
 * cross-check below can be a loop rather than five hand-written comparisons.
 */
static const UCHAR g_PublishedModeIndex[NTASI_ISP_J414S_LANDSCAPE_MODE_COUNT] = {
    0u, 2u, 4u, 6u, 8u,
};

/*
 * Confirm the static tables above still describe the host-tested mode table.
 * Called once per device-add.  This is the seam where a copy-paste slip in the
 * descriptors -- the single most likely bug in a file full of macro-expanded
 * struct literals -- turns into a refusal to start instead of into a corrupted
 * image on somebody's video call.
 */
static NTSTATUS AppleIspValidatePublishedFormats(VOID)
{
    ULONG i;

    if (RTL_NUMBER_OF(g_CapturePinRanges) !=
        NTASI_ISP_RGB32_RANGE_COUNT + NTASI_ISP_J414S_LANDSCAPE_MODE_COUNT)
        return STATUS_INTERNAL_ERROR;
    if (ntasi_isp_landscape_mode_count() != NTASI_ISP_J414S_LANDSCAPE_MODE_COUNT)
        return STATUS_INTERNAL_ERROR;

    for (i = 0; i < NTASI_ISP_J414S_LANDSCAPE_MODE_COUNT; i++) {
        const KS_DATARANGE_VIDEO2 *range =
            (const KS_DATARANGE_VIDEO2 *)g_CapturePinRanges[NTASI_ISP_RGB32_RANGE_COUNT + i];
        const KS_VIDEOINFOHEADER2 *vih = &range->VideoInfoHeader;
        ULONG modeIndex = g_PublishedModeIndex[i];
        const struct ntasi_isp_mode *mode;
        struct ntasi_isp_frame_geometry geometry;

        if (modeIndex >= NTASI_ISP_J414S_MODE_COUNT)
            return STATUS_INTERNAL_ERROR;
        if (ntasi_isp_j414s_landscape_modes[i] != modeIndex)
            return STATUS_INTERNAL_ERROR;

        mode = &ntasi_isp_j414s_modes[modeIndex];
        if (!mode->landscape)
            return STATUS_INTERNAL_ERROR;

        if (!ntasi_isp_mode_geometry(modeIndex, &geometry))
            return STATUS_INTERNAL_ERROR;

        /* Visible rect is the mode's output size. */
        if (vih->rcTarget.right != (LONG)mode->output_width ||
            vih->rcTarget.bottom != (LONG)mode->output_height)
            return STATUS_INTERNAL_ERROR;

        /* biWidth is the 64-byte-aligned stride, computed, never assumed. */
        if (vih->bmiHeader.biWidth != (LONG)geometry.stride[0])
            return STATUS_INTERNAL_ERROR;
        if (vih->bmiHeader.biHeight != (LONG)mode->output_height)
            return STATUS_INTERNAL_ERROR;
        if (vih->bmiHeader.biSizeImage != geometry.total_size)
            return STATUS_INTERNAL_ERROR;

        /* And every one of them must be config index 0. */
        if (ntasi_isp_mode_config_index(modeIndex) != 0u)
            return STATUS_INTERNAL_ERROR;
    }

    return STATUS_SUCCESS;
}

/* ---------------------------------------------------------- mode selection */

/*
 * Map a negotiated KS format back to a mode-table index.  Matching on the
 * visible rect rather than on biWidth: two different modes could in principle
 * share a stride, and the visible size is what the application asked for.
 */
static BOOLEAN AppleIspModeFromFormat(_In_ const KSDATAFORMAT *Format,
                                      _Out_ PULONG ModeIndex)
{
    LONG width = 0;
    LONG height = 0;
    LONG biWidth = 0;
    ULONG i;

    *ModeIndex = 0;

    if (Format == NULL)
        return FALSE;

    if (IsEqualGUID(&Format->Specifier, &KSDATAFORMAT_SPECIFIER_VIDEOINFO2) &&
        Format->FormatSize >= sizeof(KS_DATAFORMAT_VIDEOINFOHEADER2)) {
        const KS_DATAFORMAT_VIDEOINFOHEADER2 *v2 =
            (const KS_DATAFORMAT_VIDEOINFOHEADER2 *)Format;
        biWidth = v2->VideoInfoHeader2.bmiHeader.biWidth;
        height = v2->VideoInfoHeader2.bmiHeader.biHeight;
        if (height < 0)
            height = -height;
        if (v2->VideoInfoHeader2.rcTarget.right > v2->VideoInfoHeader2.rcTarget.left &&
            v2->VideoInfoHeader2.rcTarget.bottom > v2->VideoInfoHeader2.rcTarget.top) {
            width = v2->VideoInfoHeader2.rcTarget.right - v2->VideoInfoHeader2.rcTarget.left;
            height = v2->VideoInfoHeader2.rcTarget.bottom - v2->VideoInfoHeader2.rcTarget.top;
        } else {
            width = biWidth;
        }
    } else if (IsEqualGUID(&Format->Specifier, &KSDATAFORMAT_SPECIFIER_VIDEOINFO) &&
               Format->FormatSize >= sizeof(KS_DATAFORMAT_VIDEOINFOHEADER)) {
        const KS_DATAFORMAT_VIDEOINFOHEADER *v1 =
            (const KS_DATAFORMAT_VIDEOINFOHEADER *)Format;
        biWidth = v1->VideoInfoHeader.bmiHeader.biWidth;
        height = v1->VideoInfoHeader.bmiHeader.biHeight;
        if (height < 0)
            height = -height;
        if (v1->VideoInfoHeader.rcTarget.right > v1->VideoInfoHeader.rcTarget.left &&
            v1->VideoInfoHeader.rcTarget.bottom > v1->VideoInfoHeader.rcTarget.top) {
            width = v1->VideoInfoHeader.rcTarget.right - v1->VideoInfoHeader.rcTarget.left;
            height = v1->VideoInfoHeader.rcTarget.bottom - v1->VideoInfoHeader.rcTarget.top;
        } else {
            width = biWidth;
        }
    } else {
        return FALSE;
    }

    for (i = 0; i < NTASI_ISP_J414S_LANDSCAPE_MODE_COUNT; i++) {
        ULONG modeIndex = g_PublishedModeIndex[i];
        const struct ntasi_isp_mode *mode = &ntasi_isp_j414s_modes[modeIndex];
        LONG stride = (LONG)ntasi_isp_stride(mode->output_width, 1u);

        if ((width == (LONG)mode->output_width || width == stride) &&
            height == (LONG)mode->output_height) {
            *ModeIndex = modeIndex;
            return TRUE;
        }
    }

    return FALSE;
}

/* ---------------------------------------------------- capture configuration */

/*
 * isp_ch_configure_capture(), reproduced in order.  The ordering IS the
 * contract -- the reference sends these as a fixed sequence and the firmware
 * validates state transitions between them, so a reordering fails at some
 * later command with an error that names the wrong thing.
 */
static NTSTATUS AppleIspConfigureCapture(_Inout_ PNTASI_ISP_DEVICE Device,
                                         _In_ ULONG ModeIndex)
{
    const struct ntasi_isp_mode *mode = &ntasi_isp_j414s_modes[ModeIndex];
    struct ntasi_isp_frame_geometry geometry;
    /* uint32_t, not ULONG: on this target ULONG is `unsigned long` and the core
     * takes `unsigned int`, and the two are distinct types even at equal width. */
    uint32_t strides[NTASI_ISP_OUTPUT_STRIDE_SLOTS];
    PUCHAR block = Device->CommandBlock;
    size_t space = (size_t)Device->Layout.cmd_space;
    size_t length;
    NTSTATUS status;

#define NTASI_ISP_SEND(expr, outsize)                                              \
    do {                                                                           \
        length = (expr);                                                           \
        if (length == 0u)                                                          \
            return STATUS_INVALID_PARAMETER;                                        \
        status = AppleIspCommandSend(Device, (ULONG)length, (outsize));             \
        if (!NT_SUCCESS(status))                                                    \
            return status;                                                          \
    } while (0)

    if (!ntasi_isp_mode_geometry(ModeIndex, &geometry))
        return STATUS_INVALID_PARAMETER;

    RtlZeroMemory(strides, sizeof(strides));
    strides[0] = geometry.stride[0];
    strides[1] = geometry.stride[1];

    /*
     * THE PIN.  Config index 0, always, on every mode.  Every other preset on
     * this machine enables MLVNR, which runs on the Apple Neural Engine; there
     * is no ANE driver on Linux and none here, and the ISP firmware crashes
     * mid-stream with no host-side diagnostic if it is asked for one.  The
     * encoder itself refuses a non-zero preset -- there is no override
     * parameter -- so this cannot be loosened by accident from here.
     */
    NTASI_ISP_SEND(ntasi_isp_cmd_ch_camera_config_select(
                       block, space, 0u, ntasi_isp_mode_config_index(ModeIndex)),
                   0u);
    AppleIspAdvancePhase(Device, NtasiIspPhaseConfigSelected);

    NTASI_ISP_SEND(ntasi_isp_cmd_ch_sbs_enable(block, space, 0u, 0u), 0u);

    /* Crop from the 1920x1920 square down to the mode's source rectangle. */
    NTASI_ISP_SEND(ntasi_isp_cmd_ch_crop_set(
                       block, space, NTASI_ISP_T6020_SCL1, 0u, mode->crop_x,
                       mode->crop_y, (ULONG)mode->crop_x + mode->crop_width,
                       (ULONG)mode->crop_y + mode->crop_height),
                   0u);

    NTASI_ISP_SEND(ntasi_isp_cmd_ch_output_config_set(
                       block, space, NTASI_ISP_T6020_SCL1, 0u,
                       mode->output_width, mode->output_height, strides,
                       NTASI_ISP_COLORSPACE_REC709,
                       NTASI_ISP_OUTPUT_FORMAT_YUV_2PLANE),
                   0u);

    NTASI_ISP_SEND(ntasi_isp_cmd_ch_preview_stream_set(block, space, 0u, 1u), 0u);
    NTASI_ISP_SEND(ntasi_isp_cmd_ch_cnr_start(block, space, 0u), 0u);
    NTASI_ISP_SEND(ntasi_isp_cmd_ch_mbnr_enable(block, space, 0u, 0u,
                                                NTASI_ISP_MBNR_MODE_ENABLE, 1u),
                   0u);
    NTASI_ISP_SEND(ntasi_isp_cmd_apple_ch_temporal_filter_start(block, space, 0u,
                                                                0u),
                   0u);
    NTASI_ISP_SEND(ntasi_isp_cmd_apple_ch_motion_history_start(block, space, 0u),
                   0u);
    NTASI_ISP_SEND(ntasi_isp_cmd_apple_ch_temporal_filter_enable(block, space, 0u),
                   0u);

    /* T6020 sets .lpdp -- the DisplayPort receiver needs its tuning command. */
#if NTASI_ISP_T6020_LPDP
    NTASI_ISP_SEND(ntasi_isp_cmd_ch_lpdp_hs_receiver_tuning_set(
                       block, space, 0u, NTASI_ISP_LPDP_TUNING_UNK1,
                       NTASI_ISP_LPDP_TUNING_UNK2),
                   0u);
#endif

    NTASI_ISP_SEND(ntasi_isp_cmd_ch_sif_pixel_format_set(block, space, 0u), 0u);

    NTASI_ISP_SEND(ntasi_isp_cmd_ch_ae_stability_set(block, space, 0u,
                                                     NTASI_ISP_AE_STABILITY),
                   0u);
    NTASI_ISP_SEND(ntasi_isp_cmd_ch_ae_stability_to_stable_set(
                       block, space, 0u, NTASI_ISP_AE_STABILITY_TO_STABLE),
                   0u);
    NTASI_ISP_SEND(ntasi_isp_cmd_apple_ch_ae_metering_mode_set(
                       block, space, 0u, NTASI_ISP_AE_METERING_MODE),
                   0u);
    NTASI_ISP_SEND(ntasi_isp_cmd_apple_ch_ae_fd_scene_metering_config_set(
                       block, space, 0u),
                   0u);

    /*
     * Frame rate is fixed point in 1/256 fps units and is expressed as the
     * denominator: 7680/256 = 30 and 3840/256 = 15.  The reference refuses
     * frame-rate SETs from userspace outright ("No use. Plus floats.") and so
     * do we -- the published KS ranges advertise exactly this pair.
     */
    NTASI_ISP_SEND(ntasi_isp_cmd_ch_ae_frame_rate_max_set(
                       block, space, 0u, NTASI_ISP_FRAME_RATE_DEN_MAX),
                   0u);
    NTASI_ISP_SEND(ntasi_isp_cmd_ch_ae_frame_rate_min_set(
                       block, space, 0u, NTASI_ISP_FRAME_RATE_DEN_MIN),
                   0u);

    NTASI_ISP_SEND(ntasi_isp_cmd_flicker_sensor_set(block, space, 0u), 0u);

    /*
     * Buffer pools.  The firmware TIMES OUT rather than erroring if more
     * buffers are submitted than the pool it was told about, so each of these
     * counts has to be the number of buffers the frame loop will actually
     * hand that pool -- and the two pools have different depths.  The meta
     * pool gets ISP_MAX_BUFFERS because the reference keeps that many
     * statistics blocks alive; the render pool gets the four frame surfaces
     * the driver allocates.  Declaring one number for both is what makes the
     * firmware wait for twelve meta buffers that are never coming.
     */
    NTASI_ISP_SEND(ntasi_isp_cmd_ch_buffer_pool_config_set(
                       block, space, 0u, NTASI_ISP_POOL_TYPE_META,
                       (USHORT)NTASI_ISP_META_BUFFERS, NTASI_ISP_META_SIZE),
                   0u);
    NTASI_ISP_SEND(ntasi_isp_cmd_ch_buffer_pool_config_set(
                       block, space, 0u,
                       NTASI_ISP_T6020_SCL1 ? NTASI_ISP_POOL_TYPE_RENDERED_SCL1
                                            : NTASI_ISP_POOL_TYPE_RENDERED,
                       (USHORT)NTASI_ISP_FRAME_BUFFERS, 0u),
                   0u);

    NTASI_ISP_SEND(ntasi_isp_cmd_ch_buffer_recycle_mode_set(
                       block, space, 0u,
                       NTASI_ISP_BUFFER_RECYCLE_MODE_EMPTY_ONLY),
                   0u);
    NTASI_ISP_SEND(ntasi_isp_cmd_ch_buffer_recycle_start(block, space, 0u), 0u);

#undef NTASI_ISP_SEND

    Device->ActiveModeIndex = ModeIndex;
    AppleIspAdvancePhase(Device, NtasiIspPhaseCaptureConfigured);
    return STATUS_SUCCESS;
}

/* --------------------------------------------------------- firmware identity */

static NTSTATUS AppleIspIdentifySensor(_Inout_ PNTASI_ISP_DEVICE Device)
{
    struct ntasi_isp_ch_info_result info;
    struct ntasi_isp_config_get_result config;
    PUCHAR block = Device->CommandBlock;
    size_t space = (size_t)Device->Layout.cmd_space;
    size_t length;
    NTSTATUS status;

    /* Hand the firmware the addresses it needs before asking it anything. */
    length = ntasi_isp_cmd_set_isp_pmu_base(block, space, NTASI_ISP_PMU_BASE);
    if (length == 0u)
        return STATUS_INVALID_PARAMETER;
    status = AppleIspCommandSend(Device, (ULONG)length, 0u);
    if (!NT_SUCCESS(status))
        return status;

    length = ntasi_isp_cmd_set_dsid_clr_req_base(block, space,
                                                 NTASI_ISP_T6020_DSID_CLR_BASE0,
                                                 NTASI_ISP_T6020_DSID_CLR_RANGE0);
    if (length == 0u)
        return STATUS_INVALID_PARAMETER;
    status = AppleIspCommandSend(Device, (ULONG)length, 0u);
    if (!NT_SUCCESS(status))
        return status;

    length = ntasi_isp_cmd_pmp_ctrl_set(
        block, space, NTASI_ISP_T6020_CLOCK_SCRATCH, NTASI_ISP_T6020_CLOCK_BASE,
        NTASI_ISP_T6020_CLOCK_BIT, NTASI_ISP_T6020_CLOCK_SIZE,
        NTASI_ISP_T6020_BANDWIDTH_SCRATCH, NTASI_ISP_T6020_BANDWIDTH_BASE,
        NTASI_ISP_T6020_BANDWIDTH_BIT, NTASI_ISP_T6020_BANDWIDTH_SIZE);
    if (length == 0u)
        return STATUS_INVALID_PARAMETER;
    status = AppleIspCommandSend(Device, (ULONG)length, 0u);
    if (!NT_SUCCESS(status))
        return status;

    AppleIspAdvancePhase(Device, NtasiIspPhaseCommandChannelLive);

    length = ntasi_isp_cmd_config_get(block, space);
    if (length == 0u)
        return STATUS_INVALID_PARAMETER;
    status = AppleIspCommandSend(Device, (ULONG)length, (ULONG)length);
    if (!NT_SUCCESS(status))
        return status;
    if (ntasi_isp_cmd_config_get_decode(block, space, &config)) {
        Device->Telemetry.TimestampFrequency = config.timestamp_freq;
        NTASI_ISP_INFO("firmware reports %lu channels, timestamp %lu Hz",
                       config.num_channels, config.timestamp_freq);
    }

    length = ntasi_isp_cmd_ch_info_get(block, space, 0u);
    if (length == 0u)
        return STATUS_INVALID_PARAMETER;
    status = AppleIspCommandSend(Device, (ULONG)length, (ULONG)length);
    if (!NT_SUCCESS(status))
        return status;

    if (!ntasi_isp_cmd_ch_info_decode(block, space, &info))
        return STATUS_DEVICE_PROTOCOL_ERROR;

    Device->Telemetry.SensorVersion = info.version;
    Device->Telemetry.PresetCount = info.num_presets;

    if (!ntasi_isp_sensor_version_is_supported(info.version)) {
        NTASI_ISP_ERR("sensor version %04lx is not one this driver knows",
                      info.version);
        return STATUS_DEVICE_NOT_CONNECTED;
    }
    if (info.version != NTASI_ISP_SENSOR_VERSION_IMX558) {
        NTASI_ISP_ERR("sensor is %04lx, not the IMX558 this machine should have",
                      info.version);
        return STATUS_DEVICE_NOT_CONNECTED;
    }

    /*
     * The firmware WILL report more than one preset and WILL accept a higher
     * config index, then crash mid-stream.  Log the count so the discrepancy is
     * on the record, and carry on using 0 regardless.
     */
    NTASI_ISP_INFO("IMX558 identified, sn '%s', firmware offers %lu presets "
                   "(this driver uses index 0 only)",
                   info.module_sn, info.num_presets);

    AppleIspAdvancePhase(Device, NtasiIspPhaseSensorIdentified);
    return STATUS_SUCCESS;
}

/* ------------------------------------------------------------- boot the ISP */

static NTSTATUS AppleIspBring(_Inout_ PNTASI_ISP_DEVICE Device)
{
    NTSTATUS status;

    /*
     * Order matters and is not arbitrary.  The DART walk happens FIRST, before
     * a single power domain is raised, because it is the only step that can
     * distinguish "the firmware carveout was destroyed" from "the coprocessor
     * did not come up", and once the core has been reset into a destroyed image
     * those two look identical forever after.
     */
    status = AppleIspDartAdopt(Device);
    if (!NT_SUCCESS(status))
        goto failed;

    status = ntasi_isp_iova_init(&Device->Iova, NTASI_ISP_DEFAULT_HEAP_TOP,
                                 NTASI_ISP_DART_VM_SIZE) == NTASI_ISP_IOVA_OK
                 ? STATUS_SUCCESS
                 : STATUS_INVALID_PARAMETER;
    if (!NT_SUCCESS(status))
        goto failed;

    status = AppleIspPowerUp(Device);
    if (!NT_SUCCESS(status))
        goto failed;

    status = AppleIspResetCoproc(Device);
    if (!NT_SUCCESS(status))
        goto failed;

    status = AppleIspStage1(Device);
    if (!NT_SUCCESS(status))
        goto failed;

    status = AppleIspStage2(Device);
    if (!NT_SUCCESS(status))
        goto failed;

    status = AppleIspStage3(Device);
    if (!NT_SUCCESS(status))
        goto failed;

    status = AppleIspIdentifySensor(Device);
    if (!NT_SUCCESS(status))
        goto failed;

    return STATUS_SUCCESS;

failed:
    AppleIspRecordFailure(Device, status);
    return status;
}

/* ------------------------------------------------------------ interrupt path */

/*
 * Channel servicing runs at PASSIVE_LEVEL on the service thread, never here.
 * A SHAREDMALLOC request is answered with MmAllocateContiguousMemory and a
 * frame return reads a whole luma plane, neither of which belongs at
 * DISPATCH_LEVEL -- so the DPC's only job is to set an event.  Doing it this
 * way instead of allocating a work item per interrupt also means the frame
 * loop cannot fail because the pool was busy.
 */
static VOID AppleIspDpc(_In_ PKDPC Dpc, _In_opt_ PVOID Context,
                        _In_opt_ PVOID Arg1, _In_opt_ PVOID Arg2)
{
    PNTASI_ISP_DEVICE device = (PNTASI_ISP_DEVICE)Context;

    UNREFERENCED_PARAMETER(Dpc);
    UNREFERENCED_PARAMETER(Arg1);
    UNREFERENCED_PARAMETER(Arg2);

    if (device != NULL)
        AppleIspServiceSignal(device);
}

static BOOLEAN AppleIspIsr(_In_ PKINTERRUPT Interrupt, _In_opt_ PVOID Context)
{
    PNTASI_ISP_DEVICE device = (PNTASI_ISP_DEVICE)Context;
    PVOID mbox2;
    ULONG pending;

    UNREFERENCED_PARAMETER(Interrupt);

    if (device == NULL)
        return FALSE;

    if (device->IsT8152)
        return FALSE;

    if (device->Backend != NULL)
        return device->Backend->IsrAck(device);

    mbox2 = device->Mapped[NTASI_ISP_RES_MBOX2];
    if (mbox2 == NULL)
        return FALSE;

    pending = AppleIspRead32(mbox2, NTASI_ISP_MBOX2_IRQ_ACK);
    if (pending == 0u)
        return FALSE;

    /* Acknowledge by writing the bits back, then hand off. */
    AppleIspWrite32(mbox2, NTASI_ISP_MBOX2_IRQ_ACK, pending);
    KeInsertQueueDpc(&device->Dpc, NULL, NULL);
    return TRUE;
}

/* -------------------------------------------------------------- resources */

static NTSTATUS AppleIspMapResources(_Inout_ PNTASI_ISP_DEVICE Device,
                                     _In_ PCM_RESOURCE_LIST Translated)
{
    PCM_PARTIAL_RESOURCE_LIST partial;
    ULONG memoryIndex = 0;
    ULONG i;

    if (Translated == NULL || Translated->Count == 0)
        return STATUS_DEVICE_CONFIGURATION_ERROR;

    partial = &Translated->List[0].PartialResourceList;

    for (i = 0; i < partial->Count; i++) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR desc = &partial->PartialDescriptors[i];

        switch (desc->Type) {
        case CmResourceTypeMemory:
        case CmResourceTypeMemoryLarge:
            if (memoryIndex >= NTASI_ISP_RES_MAX)
                break;
            Device->Mapped[memoryIndex] =
                MmMapIoSpaceEx(desc->u.Memory.Start, desc->u.Memory.Length,
                               PAGE_READWRITE | PAGE_NOCACHE);
            if (Device->Mapped[memoryIndex] == NULL)
                return STATUS_INSUFFICIENT_RESOURCES;
            Device->MappedLength[memoryIndex] = desc->u.Memory.Length;
            memoryIndex++;
            break;

        case CmResourceTypeInterrupt:
            /*
             * AIC line 569.  Unlike the entire audio subsystem (1211-1222), it
             * is BELOW the GIC carrier's 1019 limit, so it is a legal plain
             * GSIV needing no CSRT ALI2 translation entry.  See ISP.asl.
             *
             * Take Level and Affinity from the TRANSLATED descriptor rather
             * than deriving them from the vector.  On ARM64 the translated
             * Level is the synchronisation IRQL and has no arithmetic relation
             * to the GSIV; computing one from the other happens to look
             * plausible and then raises to the wrong IRQL.
             */
            Device->Gsiv = desc->u.Interrupt.Vector;
            Device->InterruptLevel = (KIRQL)desc->u.Interrupt.Level;
            Device->InterruptAffinity = desc->u.Interrupt.Affinity;
            Device->InterruptLatched =
                (desc->Flags & CM_RESOURCE_INTERRUPT_LATCHED) != 0;
            break;

        default:
            break;
        }
    }

    Device->ResourceCount = memoryIndex;
    Device->Telemetry.Gsiv = Device->Gsiv;

    if (memoryIndex < NTASI_ISP_RES_REQUIRED) {
        /*
         * Fail closed.  The _CRS order is a contract with
         * integration/hardware/m2-pro/isp/ISP.asl and a short list means the
         * SSDT and this driver disagree about which window is which -- which
         * would put a TTBR write into a coproc register.
         */
        NTASI_ISP_ERR("_CRS gave %lu memory windows, need %u", memoryIndex,
                      NTASI_ISP_RES_REQUIRED);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    return STATUS_SUCCESS;
}

static VOID AppleIspUnmapResources(_Inout_ PNTASI_ISP_DEVICE Device)
{
    ULONG i;

    for (i = 0; i < NTASI_ISP_RES_MAX; i++) {
        if (Device->Mapped[i] != NULL) {
            MmUnmapIoSpace(Device->Mapped[i], Device->MappedLength[i]);
            Device->Mapped[i] = NULL;
            Device->MappedLength[i] = 0;
        }
    }
    Device->ResourceCount = 0;
}

static VOID AppleIspReleaseSurfaces(_Inout_ PNTASI_ISP_DEVICE Device)
{
    ULONG i;

    AppleIspStreamRelease(Device);

    /* The run-time SHAREDMALLOC surfaces.  Freed here and only here: the
     * firmware keeps using them for the whole boot and this is the one point
     * at which the coprocessor is known to be stopped. */
    for (i = 0; i < Device->SharedSurfaceCount; i++)
        AppleIspSurfaceDestroy(Device, &Device->SharedSurface[i]);
    Device->SharedSurfaceCount = 0;

    AppleIspSurfaceDestroy(Device, &Device->ExtraSurface);
    AppleIspSurfaceDestroy(Device, &Device->DataSurface);
    AppleIspSurfaceDestroy(Device, &Device->IpcSurface);

    Device->CommandBlock = NULL;
    Device->CommandIova = 0;
}

/* ------------------------------------------------------ KS device dispatch */

static NTSTATUS AppleIspDeviceAdd(_In_ PKSDEVICE Device)
{
    PNTASI_ISP_DEVICE device;
    NTSTATUS status;

    status = AppleIspValidatePublishedFormats();
    if (!NT_SUCCESS(status)) {
        NTASI_ISP_ERR("published KS formats disagree with the mode table -- "
                      "refusing to start");
        return status;
    }

    device = (PNTASI_ISP_DEVICE)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, sizeof(NTASI_ISP_DEVICE), NTASI_ISP_POOL_TAG);
    if (device == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;

    RtlZeroMemory(device, sizeof(*device));
    device->KsDevice = Device;
    device->Telemetry.Version = NTASI_ISP_TELEMETRY_VERSION;
    device->Telemetry.Size = sizeof(device->Telemetry);
    device->Telemetry.ConfigIndexPinned = 1u;
    device->Telemetry.PublishedModeCount =
        NTASI_ISP_J414S_LANDSCAPE_MODE_COUNT;
    /* 0/255/0 until the first frame, so "no frame yet" and "a frame that was
     * uniformly black" are distinguishable: the second has LumaMin == 0. */
    device->Telemetry.LumaMin = 255;

    KeInitializeMutex(&device->RestartLock, 0);
    KeInitializeMutex(&device->CommandLock, 0);
    KeInitializeSpinLock(&device->StateLock);
    KeInitializeDpc(&device->Dpc, AppleIspDpc, device);
    AppleIspAneInit(device);

    Device->Context = device;
    return STATUS_SUCCESS;
}

static NTSTATUS AppleIspDeviceStart(_In_ PKSDEVICE Device, _In_ PIRP Irp,
                                    _In_opt_ PCM_RESOURCE_LIST Translated,
                                    _In_opt_ PCM_RESOURCE_LIST Untranslated)
{
    PNTASI_ISP_DEVICE device = (PNTASI_ISP_DEVICE)Device->Context;
    IO_CONNECT_INTERRUPT_PARAMETERS connect;
    NTSTATUS status;

    UNREFERENCED_PARAMETER(Irp);
    UNREFERENCED_PARAMETER(Untranslated);

    if (device == NULL)
        return STATUS_DEVICE_CONFIGURATION_ERROR;

    if (AppleIspT8152Detect(Translated)) {
        device->IsT8152 = TRUE;
        status = AppleIspT8152MapResources(device, Translated);
    } else {
        device->Backend = AppleIspDirectDetectBackend(Translated);
        if (device->Backend != NULL) {
            status = device->Backend->MapResources(device, Translated);
        } else {
            if (Translated == NULL)
                return STATUS_DEVICE_CONFIGURATION_ERROR;
            status = AppleIspMapResources(device, Translated);
        }
    }
    if (!NT_SUCCESS(status)) {
        AppleIspRecordFailure(device, status);
        return status;
    }
    AppleIspAdvancePhase(device, NtasiIspPhaseResourcesMapped);

    AppleIspAneReadPolicy(device, Device->PhysicalDeviceObject);

    if (device->Gsiv != 0) {
        RtlZeroMemory(&connect, sizeof(connect));
        connect.Version = CONNECT_FULLY_SPECIFIED;
        connect.FullySpecified.PhysicalDeviceObject = Device->PhysicalDeviceObject;
        connect.FullySpecified.InterruptObject = &device->Interrupt;
        connect.FullySpecified.ServiceRoutine = AppleIspIsr;
        connect.FullySpecified.ServiceContext = device;
        connect.FullySpecified.Vector = device->Gsiv;
        connect.FullySpecified.Irql = device->InterruptLevel;
        connect.FullySpecified.SynchronizeIrql = device->InterruptLevel;
        connect.FullySpecified.InterruptMode =
            device->InterruptLatched ? Latched : LevelSensitive;
        connect.FullySpecified.ShareVector = FALSE;
        connect.FullySpecified.ProcessorEnableMask = device->InterruptAffinity;
        connect.FullySpecified.FloatingSave = FALSE;

        /*
         * A failure here is NOT fatal.  The entire bring-up below is polled, on
         * purpose: an interrupt that has never been observed to fire on this
         * machine must not be able to prevent the measurement that would tell
         * us whether it fires.
         */
        if (NT_SUCCESS(IoConnectInterruptEx(&connect))) {
            device->InterruptConnected = TRUE;
            device->Telemetry.InterruptConnected = 1u;
        } else {
            NTASI_ISP_ERR("could not connect GSIV %lu; continuing polled",
                          device->Gsiv);
        }
    }

    /*
     * Before AppleIspBring, not after.  The firmware issues SHAREDMALLOC
     * requests during the boot handshake, and although AppleIspCommandSend
     * drains them inline while it polls, an unsolicited request that arrives
     * between two commands has nothing else to answer it.
     */
    device->RuntimeUp = TRUE;
    status = AppleIspServiceStart(device);
    if (!NT_SUCCESS(status)) {
        AppleIspRecordFailure(device, status);
        return STATUS_SUCCESS;
    }

    status = device->IsT8152
                 ? AppleIspT8152Bring(device)
                 : (device->Backend != NULL)
                       ? device->Backend->Bring(device)
                       : AppleIspBring(device);
    if (!NT_SUCCESS(status)) {
        /*
         * Stay loaded.  A driver that unloads on failure takes its telemetry
         * with it, and the telemetry is the entire point of the first boot.
         * The pin will refuse to run and say why.
         */
        NTASI_ISP_ERR("bring-up stopped at phase %lu with 0x%08lx",
                      device->Telemetry.Phase, status);
    }

    return STATUS_SUCCESS;
}

/*
 * Take the coprocessor and everything it can reach back to nothing.
 *
 * Split out of AppleIspDeviceStop because a power transition has to do exactly
 * this and then start again: the ISP loses its firmware state across D3, so
 * "resume" is a full teardown and a full bring-up rather than a restore.  That
 * is not a shortcut -- AppleIspBring re-adopts the DART and re-checks that the
 * firmware carveout is still intact, which is the measurement the whole driver
 * is built around and is exactly as worth taking on resume as on boot.
 *
 * The mapped register windows and the interrupt connection are NOT touched:
 * they survive D3 and re-acquiring them is PnP's job, not power's.
 */
static VOID AppleIspTeardownRuntime(_Inout_ PNTASI_ISP_DEVICE Device)
{
    PAGED_CODE();

    /*
     * D3 can follow D3, and stop or remove follows D3.  The first pass left the
     * ISP gated, and a register access to a gated block takes the machine down
     * with an SError, so there is nothing more to do and nothing safe to touch.
     */
    if (!Device->RuntimeUp)
        return;
    Device->RuntimeUp = FALSE;

    /*
     * Order: the pin's timer and thread, then the firmware, then the memory.
     * Reversing any pair leaves a DMA engine writing into pages that are being
     * unmapped, or a thread reading a ring whose surface is gone.
     */
    AppleIspServiceStop(Device);
    if (Device->IsT8152) {
        AppleIspT8152StreamHalt(Device);
        AppleIspT8152Teardown(Device);
    } else if (Device->Backend != NULL) {
        AppleIspDirectStreamHalt(Device);
        Device->Backend->Teardown(Device);
    } else {
        AppleIspShutdownFirmware(Device);
        AppleIspReleaseSurfaces(Device);
        AppleIspDartRelease(Device);
        AppleIspPowerDown(Device);
    }

    Device->Streaming = FALSE;
    Device->CapturePin = NULL;
}

/*
 * The ISP has no register state worth saving across D3 and no way to be told
 * what it had; the firmware is reloaded by the same three-stage handshake that
 * ran at boot.  So leaving D0 is a teardown and returning to it is a bring-up,
 * and a pin that was streaming stops -- AVStream takes its pins down before
 * the device leaves D0, so by the time this runs there is nothing to preserve.
 */
static VOID AppleIspDeviceSetPower(_In_ PKSDEVICE Device, _In_ PIRP Irp,
                                   _In_ DEVICE_POWER_STATE To,
                                   _In_ DEVICE_POWER_STATE From)
{
    PNTASI_ISP_DEVICE device = (PNTASI_ISP_DEVICE)Device->Context;
    NTSTATUS status;

    UNREFERENCED_PARAMETER(Irp);

    if (device == NULL)
        return;

    if (To != PowerDeviceD0) {
        AppleIspTeardownRuntime(device);
        return;
    }

    if (From == PowerDeviceD0)
        return;

    /*
     * Start the phase record over.  Phase only ever advances and
     * FailureStatus keeps the first failure, both so that a boot's telemetry
     * says the last thing that worked and why the next thing did not -- and
     * both of which would otherwise carry the previous power cycle's answer
     * into this one, so a resume that died at phase 3 would still report the
     * phase 14 the machine reached before it slept.
     *
     * The frame-loop counters are deliberately NOT reset: they count what this
     * driver has done since it loaded, and a resume is not a new driver.
     */
    device->Telemetry.Phase = (ULONG)NtasiIspPhaseUnstarted;
    device->Telemetry.FailureStatus = STATUS_SUCCESS;
    device->Telemetry.FailedBootStep = 0;

    /*
     * Returning to D0.  Nothing here can refuse the transition -- the dispatch
     * returns void, which is AVStream saying the device is coming back whether
     * the driver likes it or not -- so a failed bring-up is recorded and the
     * pin refuses to run instead, exactly as a failed boot does.
     */
    device->RuntimeUp = TRUE;
    status = AppleIspServiceStart(device);
    if (!NT_SUCCESS(status)) {
        AppleIspRecordFailure(device, status);
        return;
    }

    status = device->IsT8152
                 ? AppleIspT8152Bring(device)
                 : (device->Backend != NULL)
                       ? device->Backend->Bring(device)
                       : AppleIspBring(device);
    if (!NT_SUCCESS(status)) {
        NTASI_ISP_ERR("resume bring-up stopped at phase %lu with 0x%08lx",
                      device->Telemetry.Phase, status);
    }
}

static VOID AppleIspDeviceStop(_In_ PKSDEVICE Device, _In_ PIRP Irp)
{
    PNTASI_ISP_DEVICE device = (PNTASI_ISP_DEVICE)Device->Context;
    IO_DISCONNECT_INTERRUPT_PARAMETERS disconnect;

    UNREFERENCED_PARAMETER(Irp);

    if (device == NULL)
        return;

    AppleIspTeardownRuntime(device);
    AppleIspAneRelease(device);

    if (device->InterruptConnected) {
        RtlZeroMemory(&disconnect, sizeof(disconnect));
        disconnect.Version = CONNECT_FULLY_SPECIFIED;
        disconnect.ConnectionContext.InterruptObject = device->Interrupt;
        IoDisconnectInterruptEx(&disconnect);
        device->InterruptConnected = FALSE;
        device->Interrupt = NULL;
    }

    KeFlushQueuedDpcs();
    if (device->IsT8152)
        AppleIspT8152UnmapResources(device);
    else if (device->Backend != NULL)
        device->Backend->UnmapResources(device);
    else
        AppleIspUnmapResources(device);
}

static VOID AppleIspDeviceRemove(_In_ PKSDEVICE Device, _In_ PIRP Irp)
{
    PNTASI_ISP_DEVICE device = (PNTASI_ISP_DEVICE)Device->Context;

    AppleIspDeviceStop(Device, Irp);

    if (device != NULL) {
        ExFreePoolWithTag(device, NTASI_ISP_POOL_TAG);
        Device->Context = NULL;
    }
}

static const KSDEVICE_DISPATCH g_DeviceDispatch = {
    AppleIspDeviceAdd,    /* Add          */
    AppleIspDeviceStart,  /* Start        */
    NULL,                 /* PostStart    */
    NULL,                 /* QueryStop    */
    NULL,                 /* CancelStop   */
    AppleIspDeviceStop,   /* Stop         */
    NULL,                 /* QueryRemove  */
    NULL,                 /* CancelRemove */
    AppleIspDeviceRemove, /* Remove       */
    NULL,                 /* QueryCapabilities */
    NULL,                 /* SurpriseRemoval   */
    NULL,                    /* QueryPower  */
    AppleIspDeviceSetPower,  /* SetPower    */
    NULL,                 /* QueryInterface    */
};

/* --------------------------------------------------------------- telemetry */

static NTSTATUS AppleIspGetTelemetry(_In_ PIRP Irp, _In_ PKSPROPERTY Property,
                                     _Out_ PVOID Data)
{
    PKSFILTER filter = KsGetFilterFromIrp(Irp);
    PKSDEVICE ksDevice;
    PNTASI_ISP_DEVICE device;

    UNREFERENCED_PARAMETER(Property);

    if (filter == NULL)
        return STATUS_INVALID_DEVICE_REQUEST;

    ksDevice = KsFilterGetDevice(filter);
    if (ksDevice == NULL || ksDevice->Context == NULL)
        return STATUS_INVALID_DEVICE_REQUEST;

    device = (PNTASI_ISP_DEVICE)ksDevice->Context;
    RtlCopyMemory(Data, &device->Telemetry, sizeof(device->Telemetry));

    Irp->IoStatus.Information = sizeof(device->Telemetry);
    return STATUS_SUCCESS;
}

static NTSTATUS AppleIspGetFwLog(_In_ PIRP Irp, _In_ PKSPROPERTY Property,
                                 _Out_ PVOID Data)
{
    PKSFILTER filter = KsGetFilterFromIrp(Irp);
    PKSDEVICE ksDevice;
    PNTASI_ISP_DEVICE device;
    ULONG outLen;
    ULONG copyLen;

    UNREFERENCED_PARAMETER(Property);

    if (filter == NULL)
        return STATUS_INVALID_DEVICE_REQUEST;
    ksDevice = KsFilterGetDevice(filter);
    if (ksDevice == NULL || ksDevice->Context == NULL)
        return STATUS_INVALID_DEVICE_REQUEST;

    device = (PNTASI_ISP_DEVICE)ksDevice->Context;
    outLen = IoGetCurrentIrpStackLocation(Irp)->Parameters.DeviceIoControl.OutputBufferLength;
    if (device->IsT8152) {
        copyLen = device->T8152.FwLogLen;
        if (copyLen > outLen)
            copyLen = outLen;
        if (copyLen > 0u)
            RtlCopyMemory(Data, device->T8152.FwLog, copyLen);
    } else {
        copyLen = (device->Backend != NULL) ? device->Direct.FwLogLen : 0u;
        if (copyLen > outLen)
            copyLen = outLen;
        if (copyLen > 0u)
            RtlCopyMemory(Data, (const VOID *)device->Direct.FwLog, copyLen);
    }
    Irp->IoStatus.Information = copyLen;
    return STATUS_SUCCESS;
}

static const KSPROPERTY_ITEM g_TelemetryProperties[] = {
    DEFINE_KSPROPERTY_ITEM(NTASI_ISP_PROPERTY_TELEMETRY, AppleIspGetTelemetry,
                           sizeof(KSPROPERTY), sizeof(NTASI_ISP_TELEMETRY), NULL,
                           NULL, 0, NULL, NULL, 0),
    DEFINE_KSPROPERTY_ITEM(NTASI_ISP_PROPERTY_FWLOG, AppleIspGetFwLog,
                           sizeof(KSPROPERTY), 0, NULL,
                           NULL, 0, NULL, NULL, 0),
};

static const KSPROPERTY_SET g_FilterPropertySets[] = {
    DEFINE_KSPROPERTY_SET(&NTASI_ISP_PROPSETID_Telemetry,
                          RTL_NUMBER_OF(g_TelemetryProperties),
                          g_TelemetryProperties, 0, NULL),
};

DEFINE_KSAUTOMATION_TABLE(g_FilterAutomation) {
    DEFINE_KSAUTOMATION_PROPERTIES(g_FilterPropertySets),
    DEFINE_KSAUTOMATION_METHODS_NULL,
    DEFINE_KSAUTOMATION_EVENTS_NULL
};

/* ------------------------------------------------------------- pin dispatch */

/*
 * Take the channel down and get the buffers back.
 *
 * CH_STOP alone is not enough: the firmware is still holding every surface it
 * was given, and freeing contiguous pages out from under a running DMA engine
 * is the one mistake in this file that would not show up as a camera bug.
 * CISP_CMD_CH_BUFFER_RETURN is the command that makes it hand them back, and
 * the drain loop after it is how the host finds out that it did.
 */
static VOID AppleIspStreamHalt(_Inout_ PNTASI_ISP_DEVICE Device)
{
    if (Device->IsT8152) {
        AppleIspT8152StreamHalt(Device);
        return;
    }

    if (Device->Backend != NULL) {
        AppleIspDirectStreamHalt(Device);
        return;
    }

    PUCHAR block = Device->CommandBlock;
    size_t space = (size_t)Device->Layout.cmd_space;
    size_t length;
    ULONG waited;
    BOOLEAN wasStreaming;
    ULONG submitted = 0u;
    KIRQL irql;
    ULONG i;

    AppleIspPollStop(Device);

    wasStreaming = Device->Streaming;
    Device->Streaming = FALSE;
    InterlockedExchange(&Device->ResubmitPending, 0);

    KeAcquireSpinLock(&Device->StateLock, &irql);
    for (i = 0; i < NTASI_ISP_FRAME_BUFFERS; i++)
        submitted += Device->FrameSlot[i].submitted ? 1u : 0u;
    for (i = 0; i < NTASI_ISP_META_BUFFERS; i++)
        submitted += Device->MetaSlot[i].submitted ? 1u : 0u;
    KeReleaseSpinLock(&Device->StateLock, irql);

    if (!wasStreaming && submitted == 0u)
        return;

    if (wasStreaming) {
        length = ntasi_isp_cmd_ch_stop(block, space, 0u);
        if (length != 0u)
            (VOID)AppleIspCommandSend(Device, (ULONG)length, 0u);
    }

    length = ntasi_isp_cmd_ch_buffer_return(block, space, 0u);
    if (length != 0u)
        (VOID)AppleIspCommandSend(Device, (ULONG)length, 0u);

    /*
     * Bounded, and its expiry is not fatal.  If the firmware still claims a
     * buffer after this the surfaces are freed anyway -- the alternative is a
     * pin that never closes -- but the count is logged, because a non-zero one
     * is the signature of a firmware that did not honour BUFFER_RETURN and the
     * next thing to look at after an unexplained fault.
     */
    for (waited = 0; waited < NTASI_ISP_STREAM_DRAIN_MS; waited++) {
        ULONG outstanding = 0;
        KIRQL irql;
        ULONG i;

        AppleIspServiceChannels(Device);

        KeAcquireSpinLock(&Device->StateLock, &irql);
        for (i = 0; i < NTASI_ISP_FRAME_BUFFERS; i++)
            outstanding += Device->FrameSlot[i].submitted ? 1u : 0u;
        for (i = 0; i < NTASI_ISP_META_BUFFERS; i++)
            outstanding += Device->MetaSlot[i].submitted ? 1u : 0u;
        KeReleaseSpinLock(&Device->StateLock, irql);

        if (outstanding == 0u)
            return;

        AppleIspDelayMs(1);
    }

    NTASI_ISP_ERR("firmware still holds buffers %u ms after CH_BUFFER_RETURN",
                  NTASI_ISP_STREAM_DRAIN_MS);
}

/*
 * ACQUIRE -> PAUSE: everything that has to happen before the first frame can
 * exist.  Split out of the state machine because the failure of any step here
 * must leave the surfaces released rather than half-allocated.
 */
static NTSTATUS AppleIspPinPrepare(_Inout_ PNTASI_ISP_DEVICE Device,
                                   _In_ const KSDATAFORMAT *Format)
{
    struct ntasi_isp_frame_geometry geometry;
    ULONG modeIndex = 0;
    NTSTATUS status;

    if (!AppleIspModeFromFormat(Format, &modeIndex)) {
        NTASI_ISP_ERR("negotiated format is not one of the five published "
                      "landscape modes");
        return STATUS_INVALID_PARAMETER;
    }

    if (!ntasi_isp_mode_geometry(modeIndex, &geometry))
        return STATUS_INVALID_PARAMETER;

    Device->OutputRgb32 = AppleIspFormatIsRgb32(Format);

    if (Device->IsT8152) {
        status = AppleIspT8152ConfigureCapture(Device, modeIndex);
        if (!NT_SUCCESS(status))
            return status;

        status = AppleIspT8152StreamAllocate(Device, &geometry);
        if (!NT_SUCCESS(status))
            return status;

        /* Defer pre-start BUF_H2T submission to KSSTATE_RUN (right before
         * CH_START) so ACQUIRE -> PAUSE -> ACQUIRE/STOP format probes never
         * strand in-flight buffers in the firmware pool. */
        return STATUS_SUCCESS;
    }

    if (Device->Backend != NULL) {
        status = Device->Backend->ConfigureCapture(Device, modeIndex);
        if (!NT_SUCCESS(status))
            return status;

        status = AppleIspDirectStreamAllocate(Device, &geometry);
        if (!NT_SUCCESS(status))
            return status;

        /* Defer pre-start BUF_H2T submission to KSSTATE_RUN (right before
         * CH_START) so ACQUIRE -> PAUSE -> ACQUIRE/STOP probes leave
         * hPoolMan->InFlight == 0 and RUN -> PAUSE -> RUN resumes cleanly. */
        return STATUS_SUCCESS;
    }

    status = AppleIspConfigureCapture(Device, modeIndex);
    if (!NT_SUCCESS(status))
        return status;

    status = AppleIspStreamAllocate(Device, &geometry);
    if (!NT_SUCCESS(status))
        return status;

    return STATUS_SUCCESS;
}

static NTSTATUS AppleIspPinSetDeviceState(_In_ PKSPIN Pin, _In_ KSSTATE ToState,
                                          _In_ KSSTATE FromState)
{
    PKSDEVICE ksDevice = KsPinGetDevice(Pin);
    PNTASI_ISP_DEVICE device;
    NTSTATUS status;

    BOOLEAN queueBgRestart = FALSE;

    if (ksDevice == NULL || ksDevice->Context == NULL)
        return STATUS_INVALID_DEVICE_REQUEST;

    device = (PNTASI_ISP_DEVICE)ksDevice->Context;

    if (ToState == FromState)
        return STATUS_SUCCESS;

    /*
     * AVStream does not serialise this callback against the Process handler --
     * that is what KsPinAcquireProcessingMutex is for.  Without it, tearing
     * the pool down on the STOP transition can run concurrently with a frame
     * copy out of the surface being freed.  Taken around the whole transition
     * rather than around the release alone, so the pool cannot be rebuilt
     * underneath a Process call either.
     *
     * Lock order is processing mutex, then CommandLock.  The service thread
     * takes CommandLock and then only ever pokes the pin asynchronously, so
     * there is no path that takes them the other way round.
     */
    KsPinAcquireProcessingMutex(Pin);
    (VOID)KeWaitForSingleObject(&device->RestartLock, Executive, KernelMode, FALSE, NULL);

    /*
     * Refuse anything above ACQUIRE unless the whole bring-up succeeded, and
     * say which step it stopped at rather than returning a generic failure.  A
     * camera application that gets "device not ready" here has a phase number
     * it can quote; one that gets a hang has nothing.
     */
    if (ToState > KSSTATE_ACQUIRE &&
        device->Telemetry.Phase < (ULONG)NtasiIspPhaseSensorIdentified) {
        NTASI_ISP_ERR("pin refused: bring-up reached phase %lu of %u (0x%08lx)",
                      device->Telemetry.Phase,
                      (ULONG)NtasiIspPhaseSensorIdentified,
                      device->Telemetry.FailureStatus);
        status = STATUS_DEVICE_NOT_READY;
        goto done;
    }

    status = STATUS_SUCCESS;

    switch (ToState) {
    case KSSTATE_PAUSE:
        /*
         * PAUSE is reached from both directions and they are not the same
         * operation.  Coming down from RUN it means "stop producing but keep
         * the pool"; coming up from ACQUIRE it means "build the pool".  An
         * earlier revision handled only the second and left the firmware
         * streaming into buffers nobody was reading.
         */
        if (FromState == KSSTATE_RUN) {
            AppleIspStreamHalt(device);
            break;
        }
        if (FromState != KSSTATE_ACQUIRE)
            break;

        device->CapturePin = Pin;
        status = AppleIspPinPrepare(device, Pin->ConnectionFormat);
        if (!NT_SUCCESS(status)) {
            /* AppleIspPinPrepare's own failure paths release the stream, which
             * clears CapturePin; clear it here too for the one failure that
             * happens before any allocation. */
            device->CapturePin = NULL;
            AppleIspRecordFailure(device, status);
        }
        break;

    case KSSTATE_RUN: {
        PUCHAR block;
        size_t length;

        if (device->Backend != NULL && device->Direct.NeedColdRestart) {
            status = AppleIspPinPrepare(device, Pin->ConnectionFormat);
            if (!NT_SUCCESS(status)) {
                AppleIspRecordFailure(device, status);
                break;
            }
        }

        block = device->CommandBlock;
        length = ntasi_isp_cmd_ch_start(
            block, (size_t)device->Layout.cmd_space, 0u);

        if (length == 0u) {
            status = STATUS_INVALID_PARAMETER;
            break;
        }

        device->StreamStartTime = KeQueryInterruptTime();

        if (device->IsT8152) {
            status = AppleIspT8152StreamSubmit(device, TRUE);
            if (!NT_SUCCESS(status)) {
                AppleIspRecordFailure(device, status);
                break;
            }
            AppleIspAdvancePhase(device, NtasiIspPhaseBuffersSubmitted);

            status = AppleIspT8152StreamStart(device);
            if (!NT_SUCCESS(status)) {
                AppleIspT8152StreamHalt(device);
                AppleIspRecordFailure(device, status);
                break;
            }
        } else if (device->Backend != NULL) {
            const NTASI_ISP_DIRECT_BACKEND *b = device->Backend;

            /* Pre-start BUF_H2T batch right before CH_START (also handles
             * RUN -> PAUSE -> RUN resumes cleanly). */
            status = AppleIspDirectStreamSubmit(device, TRUE);
            if (!NT_SUCCESS(status)) {
                AppleIspRecordFailure(device, status);
                break;
            }
            AppleIspAdvancePhase(device, NtasiIspPhaseBuffersSubmitted);

            /* Refresh command block after BUF_H2T used it for the buffer list. */
            block = device->CommandBlock;
            length = ntasi_isp_cmd_ch_start(
                block, (size_t)device->Layout.cmd_space, 0u);
            if (length == 0u) {
                AppleIspDirectStreamHalt(device);
                status = STATUS_INVALID_PARAMETER;
                break;
            }

            if (b->WdtKick != NULL) {
                b->WdtKick(device);
                AppleIspPollStart(device);
            }
            status = AppleIspDirectCommandSend(device, (ULONG)length, 0u);
            if (!NT_SUCCESS(status)) {
                AppleIspDirectStreamHalt(device);
                AppleIspAneStreamFailed(device);
                AppleIspRecordFailure(device, status);
                break;
            }
            if (b->DeferFramesUntilStart) {
                if (b->WdtKick != NULL)
                    b->WdtKick(device);
                status = AppleIspDirectStreamSubmit(device, FALSE);
                if (!NT_SUCCESS(status)) {
                    device->Streaming = TRUE;
                    AppleIspDirectStreamHalt(device);
                    AppleIspAneStreamFailed(device);
                    AppleIspRecordFailure(device, status);
                    break;
                }
            }
            AppleIspAneStreamStarted(device);
        } else {
            status = AppleIspStreamSubmit(device);
            if (!NT_SUCCESS(status)) {
                AppleIspRecordFailure(device, status);
                break;
            }
            AppleIspAdvancePhase(device, NtasiIspPhaseBuffersSubmitted);

            block = device->CommandBlock;
            length = ntasi_isp_cmd_ch_start(
                block, (size_t)device->Layout.cmd_space, 0u);
            if (length == 0u) {
                AppleIspStreamHalt(device);
                status = STATUS_INVALID_PARAMETER;
                break;
            }

            status = AppleIspCommandSend(device, (ULONG)length, 0u);
            if (!NT_SUCCESS(status)) {
                AppleIspStreamHalt(device);
                AppleIspRecordFailure(device, status);
                break;
            }
        }

        device->Streaming = TRUE;
        AppleIspAdvancePhase(device, NtasiIspPhaseStreaming);

        /*
         * The poll is what actually drains BUF_T2H on this machine.  Armed
         * after CH_START rather than before it so an idle pin costs nothing,
         * and after Streaming is set so the first tick can already resubmit.
         */
        AppleIspPollStart(device);
        AppleIspServiceSignal(device);
        break;
    }

    case KSSTATE_STOP:
    case KSSTATE_ACQUIRE:
        AppleIspStreamHalt(device);
        /* Clears device->CapturePin as part of releasing the stream state,
         * under the lock that excludes the service thread. */
        AppleIspStreamRelease(device);
        if (device->Backend != NULL &&
            (device->Direct.NeedColdRestart ||
             device->Telemetry.CommandTimeouts > 0u ||
             (ToState == KSSTATE_STOP && device->SharedSurfaceCount > 100u))) {
            queueBgRestart = TRUE;
        }
        break;

    default:
        break;
    }

done:
    (VOID)KeReleaseMutex(&device->RestartLock, FALSE);
    KsPinReleaseProcessingMutex(Pin);
    if (queueBgRestart) {
        InterlockedExchange(&device->Direct.BgRestartPending, 1);
        AppleIspServiceSignal(device);
    }
    return status;
}

static NTSTATUS AppleIspPinCreate(_In_ PKSPIN Pin, _In_ PIRP Irp)
{
    struct ntasi_isp_frame_geometry geometry;
    ULONG modeIndex = 0;

    UNREFERENCED_PARAMETER(Irp);

    if (Pin == NULL || !AppleIspModeFromFormat(Pin->ConnectionFormat, &modeIndex) ||
        !ntasi_isp_mode_geometry(modeIndex, &geometry))
        return STATUS_SUCCESS;

    if (NT_SUCCESS(KsEdit(Pin, &Pin->Descriptor, NTASI_ISP_POOL_TAG)) &&
        NT_SUCCESS(KsEdit(Pin, &Pin->Descriptor->AllocatorFraming, NTASI_ISP_POOL_TAG))) {
        PKSALLOCATOR_FRAMING_EX framing =
            (PKSALLOCATOR_FRAMING_EX)Pin->Descriptor->AllocatorFraming;
        ULONG frameSize = AppleIspFormatIsRgb32(Pin->ConnectionFormat)
                              ? (ULONG)(geometry.width * geometry.height * 4u)
                              : geometry.total_size;
        framing->FramingItem[0].PhysicalRange.MinFrameSize = frameSize;
        framing->FramingItem[0].PhysicalRange.MaxFrameSize = frameSize;
        framing->FramingItem[0].FramingRange.Range.MinFrameSize = frameSize;
        framing->FramingItem[0].FramingRange.Range.MaxFrameSize = frameSize;
    }

    return STATUS_SUCCESS;
}

static const KSPIN_DISPATCH g_CapturePinDispatch = {
    AppleIspPinCreate,          /* Create         */
    NULL,                       /* Close          */
    AppleIspPinProcess,         /* Process        */
    NULL,                       /* Reset          */
    NULL,                       /* SetDataFormat  */
    AppleIspPinSetDeviceState,  /* SetDeviceState */
    NULL,                       /* Connect        */
    NULL,                       /* Disconnect     */
    NULL,                       /* Clock          */
    NULL,                       /* Allocator      */
};

/* ------------------------------------------------------- allocator framing */

DECLARE_SIMPLE_FRAMING_EX(
    g_CapturePinAllocatorFraming,
    STATIC_KSMEMORY_TYPE_KERNEL_PAGED,
    KSALLOCATOR_REQUIREMENTF_SYSTEM_MEMORY |
        KSALLOCATOR_REQUIREMENTF_PREFERENCES_ONLY,
    NTASI_ISP_FRAME_BUFFERS,
    FILE_64_BYTE_ALIGNMENT - 1,
    0,
    1920u * 1080u * 4u);

/*
 * ==========================================================================
 * THE FRAME LOOP, AND WHAT IT STILL CANNOT TELL YOU
 * ==========================================================================
 * Everything from CISP_CMD_CH_START through BUF_H2T submission, the BUF_T2H
 * return, and the copy into a client buffer is implemented above and in
 * AppleIspStream.c.  What has still never happened is any of it running on the
 * hardware.
 *
 * NTASI_ISP_PROPSETID_Telemetry is how the first boot answers that, and the
 * four counters are deliberately separate because each gap between them names
 * a different bug -- BuffersSubmitted with no BuffersReturned is a firmware
 * that never finished a frame; BuffersReturned with no FramesRendered is
 * buffers coming back flagged something other than RENDER; FramesRendered with
 * no FramesDelivered is a Process handler that is not being called.  A
 * non-zero ReturnsUnmatched means the low-32-bit match rule went wrong and
 * nothing downstream of it can be believed.
 *
 * LumaMean separates the last two outcomes that look identical from user
 * space: frames arriving full of zeroes (the firmware returned buffers it
 * never wrote) from frames arriving with a picture in them.
 */
static NTSTATUS AppleIspPinIntersectHandler(
    _In_ PVOID Context,
    _In_ PIRP Irp,
    _In_ PKSP_PIN Pin,
    _In_ PKSDATARANGE DataRange,
    _In_ PKSDATARANGE MatchingDataRange,
    _In_ ULONG DataBufferSize,
    _Out_writes_bytes_opt_(DataBufferSize) PVOID Data,
    _Out_ PULONG DataSize)
{
    const KS_DATARANGE_VIDEO2 *match = (const KS_DATARANGE_VIDEO2 *)MatchingDataRange;
    const ULONG needed = sizeof(KS_DATAFORMAT_VIDEOINFOHEADER2);

    UNREFERENCED_PARAMETER(Context);
    UNREFERENCED_PARAMETER(Irp);
    UNREFERENCED_PARAMETER(Pin);

    if (MatchingDataRange == NULL ||
        MatchingDataRange->FormatSize < sizeof(KS_DATARANGE_VIDEO2))
        return STATUS_NO_MATCH;

    if (DataRange != NULL &&
        DataRange->FormatSize >= sizeof(KS_DATARANGE_VIDEO2) &&
        IsEqualGUID(&DataRange->Specifier, &KSDATAFORMAT_SPECIFIER_VIDEOINFO2)) {
        const KS_DATARANGE_VIDEO2 *req = (const KS_DATARANGE_VIDEO2 *)DataRange;
        LONG reqW = req->VideoInfoHeader.bmiHeader.biWidth;
        LONG reqH = req->VideoInfoHeader.bmiHeader.biHeight;
        LONG matchH = match->VideoInfoHeader.bmiHeader.biHeight;
        if (!IsEqualGUID(&DataRange->SubFormat, &KSDATAFORMAT_SUBTYPE_WILDCARD) &&
            !IsEqualGUID(&DataRange->SubFormat, &MatchingDataRange->SubFormat))
            return STATUS_NO_MATCH;
        if (reqH < 0) reqH = -reqH;
        if (matchH < 0) matchH = -matchH;
        if (reqW != 0 && reqW != match->VideoInfoHeader.bmiHeader.biWidth)
            return STATUS_NO_MATCH;
        if (reqH != 0 && reqH != matchH)
            return STATUS_NO_MATCH;
    }

    *DataSize = needed;
    if (DataBufferSize == 0u)
        return STATUS_BUFFER_OVERFLOW;
    if (DataBufferSize < needed || Data == NULL)
        return STATUS_BUFFER_TOO_SMALL;

    PKS_DATAFORMAT_VIDEOINFOHEADER2 out = (PKS_DATAFORMAT_VIDEOINFOHEADER2)Data;
    RtlZeroMemory(out, needed);
    out->DataFormat = match->DataRange;
    out->DataFormat.FormatSize = needed;
    out->DataFormat.SampleSize = match->VideoInfoHeader.bmiHeader.biSizeImage;
    out->VideoInfoHeader2 = match->VideoInfoHeader;
    return STATUS_SUCCESS;
}

static const KSPIN_DESCRIPTOR_EX g_PinDescriptors[] = {
    {
        &g_CapturePinDispatch,
        NULL, /* AutomationTable: ks.sys serves AllocatorFraming natively */
        {
            0, NULL, /* Interfaces */
            0, NULL, /* Mediums    */
            RTL_NUMBER_OF(g_CapturePinRanges),
            g_CapturePinRanges,
            KSPIN_DATAFLOW_OUT,
            KSPIN_COMMUNICATION_BOTH,
            &PINNAME_VIDEO_CAPTURE, /* Category */
            &PINNAME_VIDEO_CAPTURE, /* Name     */
            {0},
        },
        KSPIN_FLAG_PROCESS_IN_RUN_STATE_ONLY | KSPIN_FLAG_FIXED_FORMAT |
            KSPIN_FLAG_ASYNCHRONOUS_PROCESSING |
            KSPIN_FLAG_INITIATE_PROCESSING_ON_EVERY_ARRIVAL |
            KSPIN_FLAG_FRAMES_NOT_REQUIRED_FOR_PROCESSING,
        1, /* InstancesPossible: one consumer of the camera at a time */
        0, /* InstancesNecessary */
        &g_CapturePinAllocatorFraming,
        AppleIspPinIntersectHandler, /* IntersectHandler */
    },
};

static const GUID g_FilterCategories[] = {
    STATIC_KSCATEGORY_VIDEO_CAMERA,
    STATIC_KSCATEGORY_CAPTURE,
};

DEFINE_KSFILTER_DESCRIPTOR(g_FilterDescriptor)
{
    NULL, /* Dispatch */
    &g_FilterAutomation,
    KSFILTER_DESCRIPTOR_VERSION,
    0, /* Flags */
    NULL, /* ReferenceGuid */
    DEFINE_KSFILTER_PIN_DESCRIPTORS(g_PinDescriptors),
    DEFINE_KSFILTER_CATEGORIES(g_FilterCategories),
    DEFINE_KSFILTER_NODE_DESCRIPTORS_NULL,
    DEFINE_KSFILTER_DEFAULT_CONNECTIONS,
    NULL /* ComponentId */
};

DEFINE_KSFILTER_DESCRIPTOR_TABLE(g_FilterDescriptors)
{
    &g_FilterDescriptor,
};

const KSDEVICE_DESCRIPTOR g_AppleIspDeviceDescriptor = {
    &g_DeviceDispatch,
    RTL_NUMBER_OF(g_FilterDescriptors),
    g_FilterDescriptors,
    KSDEVICE_DESCRIPTOR_VERSION,
    0,
};

/* -------------------------------------------------------------- entry point */

DRIVER_INITIALIZE DriverEntry;

NTSTATUS DriverEntry(_In_ PDRIVER_OBJECT DriverObject,
                     _In_ PUNICODE_STRING RegistryPath)
{
    /*
     * KsInitializeDriver installs AddDevice and the whole major-function table.
     * There is no WdfDriverCreate here and there cannot be one -- see the
     * comment at the top of AppleIsp.h.
     */
    return KsInitializeDriver(DriverObject, RegistryPath,
                              &g_AppleIspDeviceDescriptor);
}
