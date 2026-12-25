/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * Minimal, truthful D3D11 video capability surface.
 *
 * Triton does not currently implement video decode, processing, protected
 * video, or video overlays.  D3D11.1 nevertheless requires a driver that
 * exposes the 11.1 graphics DDI to make its video subobject retrievable.
 * Returning E_NOINTERFACE at that seam prevents callers from completing
 * capability discovery.  These DDIs expose the subobject while reporting
 * zero capabilities, without claiming hardware-video support.
 */

#include "tritonVideo.h"
#include "triton_log.h"

#include <string.h>

typedef struct TRITON_VIDEO_PROCESSOR_ENUM {
    UINT32 marker;
} TRITON_VIDEO_PROCESSOR_ENUM;

static void APIENTRY tritonVideoGetDecoderProfileCount(
    D3D10DDI_HDEVICE hDevice, UINT *count)
{
    TRITON_DDI_GUARD(hDevice.pDrvPrivate, return);
    TRITON_DDI_PROGRESS();
    (void)hDevice;
    if (count)
        *count = 0;
}

static void APIENTRY tritonVideoGetDecoderProfile(
    D3D10DDI_HDEVICE hDevice, UINT index, GUID *profile)
{
    TRITON_DDI_GUARD(hDevice.pDrvPrivate, return);
    TRITON_DDI_PROGRESS();
    (void)hDevice;
    (void)index;
    if (profile)
        memset(profile, 0, sizeof(*profile));
}

static void APIENTRY tritonVideoCheckDecoderFormat(
    D3D10DDI_HDEVICE hDevice, const GUID *profile, DXGI_FORMAT format,
    BOOL *supported)
{
    TRITON_DDI_GUARD(hDevice.pDrvPrivate, return);
    TRITON_DDI_PROGRESS();
    (void)hDevice;
    (void)profile;
    (void)format;
    if (supported)
        *supported = FALSE;
}

static void APIENTRY tritonVideoGetDecoderConfigCount(
    D3D10DDI_HDEVICE hDevice,
    const D3D11_1DDI_VIDEO_DECODER_DESC *desc, UINT *count)
{
    TRITON_DDI_GUARD(hDevice.pDrvPrivate, return);
    TRITON_DDI_PROGRESS();
    (void)hDevice;
    (void)desc;
    if (count)
        *count = 0;
}

static void APIENTRY tritonVideoGetDecoderConfig(
    D3D10DDI_HDEVICE hDevice,
    const D3D11_1DDI_VIDEO_DECODER_DESC *desc, UINT index,
    D3D11_1DDI_VIDEO_DECODER_CONFIG *config)
{
    TRITON_DDI_GUARD(hDevice.pDrvPrivate, return);
    TRITON_DDI_PROGRESS();
    (void)hDevice;
    (void)desc;
    (void)index;
    if (config)
        memset(config, 0, sizeof(*config));
}

static void APIENTRY tritonVideoGetDecoderBufferTypeCount(
    D3D10DDI_HDEVICE hDevice,
    const D3D11_1DDI_VIDEO_DECODER_DESC *desc, UINT *count)
{
    TRITON_DDI_GUARD(hDevice.pDrvPrivate, return);
    TRITON_DDI_PROGRESS();
    (void)hDevice;
    (void)desc;
    if (count)
        *count = 0;
}

static void APIENTRY tritonVideoGetDecoderBufferInfo(
    D3D10DDI_HDEVICE hDevice,
    const D3D11_1DDI_VIDEO_DECODER_DESC *desc, UINT index,
    D3D11_1DDI_VIDEO_DECODER_BUFFER_INFO *info)
{
    TRITON_DDI_GUARD(hDevice.pDrvPrivate, return);
    TRITON_DDI_PROGRESS();
    (void)hDevice;
    (void)desc;
    (void)index;
    if (info)
        memset(info, 0, sizeof(*info));
}

static SIZE_T APIENTRY tritonVideoCalcDecoderSize(
    D3D10DDI_HDEVICE hDevice,
    const D3D11_1DDIARG_CREATEVIDEODECODER *args)
{
    TRITON_DDI_GUARD(hDevice.pDrvPrivate, return 0);
    TRITON_DDI_PROGRESS();
    (void)hDevice;
    (void)args;
    return 0;
}

static HRESULT APIENTRY tritonVideoCreateDecoder(
    D3D10DDI_HDEVICE hDevice,
    const D3D11_1DDIARG_CREATEVIDEODECODER *args,
    D3D11_1DDI_HDECODE hDecoder, D3D11_1DDI_HRTDECODE hRuntimeDecoder)
{
    TRITON_DDI_GUARD(hDevice.pDrvPrivate, return E_FAIL);
    TRITON_DDI_PROGRESS();
    (void)hDevice;
    (void)args;
    (void)hDecoder;
    (void)hRuntimeDecoder;
    return E_NOTIMPL;
}

static void APIENTRY tritonVideoDestroyDecoder(
    D3D10DDI_HDEVICE hDevice, D3D11_1DDI_HDECODE hDecoder)
{
    TRITON_DDI_GUARD(hDevice.pDrvPrivate, return);
    TRITON_DDI_PROGRESS();
    (void)hDevice;
    (void)hDecoder;
}

static HRESULT APIENTRY tritonVideoDecoderExtension(
    D3D10DDI_HDEVICE hDevice, D3D11_1DDI_HDECODE hDecoder,
    const D3D11_1DDIARG_VIDEODECODEREXTENSION *args)
{
    TRITON_DDI_GUARD(hDevice.pDrvPrivate, return E_FAIL);
    TRITON_DDI_PROGRESS();
    (void)hDevice;
    (void)hDecoder;
    (void)args;
    return E_NOTIMPL;
}

static HRESULT APIENTRY tritonVideoDecoderBeginFrame(
    D3D10DDI_HDEVICE hDevice, D3D11_1DDI_HDECODE hDecoder,
    const D3D11_1DDIARG_VIDEODECODERBEGINFRAME *args)
{
    TRITON_DDI_GUARD(hDevice.pDrvPrivate, return E_FAIL);
    TRITON_DDI_PROGRESS();
    (void)hDevice;
    (void)hDecoder;
    (void)args;
    return E_NOTIMPL;
}

static void APIENTRY tritonVideoDecoderEndFrame(
    D3D10DDI_HDEVICE hDevice, D3D11_1DDI_HDECODE hDecoder)
{
    TRITON_DDI_GUARD(hDevice.pDrvPrivate, return);
    TRITON_DDI_PROGRESS();
    (void)hDevice;
    (void)hDecoder;
}

static HRESULT APIENTRY tritonVideoDecoderSubmitBuffers(
    D3D10DDI_HDEVICE hDevice, D3D11_1DDI_HDECODE hDecoder,
    UINT bufferCount, const D3D11_1DDI_VIDEO_DECODER_BUFFER_DESC *buffers)
{
    TRITON_DDI_GUARD(hDevice.pDrvPrivate, return E_FAIL);
    TRITON_DDI_PROGRESS();
    (void)hDevice;
    (void)hDecoder;
    (void)bufferCount;
    (void)buffers;
    return E_NOTIMPL;
}

static SIZE_T APIENTRY tritonVideoCalcProcessorEnumSize(
    D3D10DDI_HDEVICE hDevice,
    const D3D11_1DDIARG_CREATEVIDEOPROCESSORENUM *args)
{
    TRITON_DDI_GUARD(hDevice.pDrvPrivate, return 0);
    TRITON_DDI_PROGRESS();
    (void)hDevice;
    (void)args;
    return 0;
}

static HRESULT APIENTRY tritonVideoCreateProcessorEnum(
    D3D10DDI_HDEVICE hDevice,
    const D3D11_1DDIARG_CREATEVIDEOPROCESSORENUM *args,
    D3D11_1DDI_HVIDEOPROCESSORENUM hEnum,
    D3D11_1DDI_HRTVIDEOPROCESSORENUM hRuntimeEnum)
{
    TRITON_DDI_GUARD(hDevice.pDrvPrivate, return E_FAIL);
    TRITON_DDI_PROGRESS();
    (void)hDevice;
    (void)args;
    (void)hEnum;
    (void)hRuntimeEnum;
    /* Returning S_OK with zeroed caps causes d3d11.dll to treat the enum as a
     * UMD contract violation (DXGI_ERROR_DEVICE_REMOVED) and causes
     * Chromium/Edge DCompPresenter to fail CreateVideoProcessor(enum, 0).
     * Report E_NOTIMPL so Media Foundation and Chromium fall back cleanly to
     * shader / CPU conversion. */
    return E_NOTIMPL;
}

static void APIENTRY tritonVideoDestroyProcessorEnum(
    D3D10DDI_HDEVICE hDevice, D3D11_1DDI_HVIDEOPROCESSORENUM hEnum)
{
    TRITON_DDI_GUARD(hDevice.pDrvPrivate, return);
    TRITON_DDI_PROGRESS();
    (void)hDevice;
    if (hEnum.pDrvPrivate)
        ((TRITON_VIDEO_PROCESSOR_ENUM *)hEnum.pDrvPrivate)->marker = 0;
}

static void APIENTRY tritonVideoCheckProcessorFormat(
    D3D10DDI_HDEVICE hDevice, D3D11_1DDI_HVIDEOPROCESSORENUM hEnum,
    DXGI_FORMAT format, UINT *flags)
{
    TRITON_DDI_GUARD(hDevice.pDrvPrivate, return);
    TRITON_DDI_PROGRESS();
    (void)hDevice;
    (void)hEnum;
    (void)format;
    if (flags)
        *flags = 0;
}

static void APIENTRY tritonVideoGetProcessorCaps(
    D3D10DDI_HDEVICE hDevice, D3D11_1DDI_HVIDEOPROCESSORENUM hEnum,
    D3D11_1DDI_VIDEO_PROCESSOR_CAPS *caps)
{
    TRITON_DDI_GUARD(hDevice.pDrvPrivate, return);
    TRITON_DDI_PROGRESS();
    (void)hDevice;
    (void)hEnum;
    if (caps)
        memset(caps, 0, sizeof(*caps));
}

static void APIENTRY tritonVideoGetRateConversionCaps(
    D3D10DDI_HDEVICE hDevice, D3D11_1DDI_HVIDEOPROCESSORENUM hEnum,
    UINT index, D3D11_1DDI_VIDEO_PROCESSOR_RATE_CONVERSION_CAPS *caps)
{
    TRITON_DDI_GUARD(hDevice.pDrvPrivate, return);
    TRITON_DDI_PROGRESS();
    (void)hDevice;
    (void)hEnum;
    (void)index;
    if (caps)
        memset(caps, 0, sizeof(*caps));
}

static void APIENTRY tritonVideoGetCustomRate(
    D3D10DDI_HDEVICE hDevice, D3D11_1DDI_HVIDEOPROCESSORENUM hEnum,
    UINT rateIndex, UINT customRateIndex,
    D3D11_1DDI_VIDEO_PROCESSOR_CUSTOM_RATE *rate)
{
    TRITON_DDI_GUARD(hDevice.pDrvPrivate, return);
    TRITON_DDI_PROGRESS();
    (void)hDevice;
    (void)hEnum;
    (void)rateIndex;
    (void)customRateIndex;
    if (rate)
        memset(rate, 0, sizeof(*rate));
}

static void APIENTRY tritonVideoGetFilterRange(
    D3D10DDI_HDEVICE hDevice, D3D11_1DDI_HVIDEOPROCESSORENUM hEnum,
    D3D11_1DDI_VIDEO_PROCESSOR_FILTER filter,
    D3D11_1DDI_VIDEO_PROCESSOR_FILTER_RANGE *range)
{
    TRITON_DDI_GUARD(hDevice.pDrvPrivate, return);
    TRITON_DDI_PROGRESS();
    (void)hDevice;
    (void)hEnum;
    (void)filter;
    if (range)
        memset(range, 0, sizeof(*range));
}

static SIZE_T APIENTRY tritonVideoCalcProcessorSize(
    D3D10DDI_HDEVICE hDevice,
    const D3D11_1DDIARG_CREATEVIDEOPROCESSOR *args)
{
    TRITON_DDI_GUARD(hDevice.pDrvPrivate, return 0);
    TRITON_DDI_PROGRESS();
    (void)hDevice;
    (void)args;
    return 0;
}

static HRESULT APIENTRY tritonVideoCreateProcessor(
    D3D10DDI_HDEVICE hDevice,
    const D3D11_1DDIARG_CREATEVIDEOPROCESSOR *args,
    D3D11_1DDI_HVIDEOPROCESSOR hProcessor,
    D3D11_1DDI_HRTVIDEOPROCESSOR hRuntimeProcessor)
{
    TRITON_DDI_GUARD(hDevice.pDrvPrivate, return E_FAIL);
    TRITON_DDI_PROGRESS();
    (void)hDevice;
    (void)args;
    (void)hProcessor;
    (void)hRuntimeProcessor;
    return E_NOTIMPL;
}

static void APIENTRY tritonVideoDestroyProcessor(
    D3D10DDI_HDEVICE hDevice, D3D11_1DDI_HVIDEOPROCESSOR hProcessor)
{
    TRITON_DDI_GUARD(hDevice.pDrvPrivate, return);
    TRITON_DDI_PROGRESS();
    (void)hDevice;
    (void)hProcessor;
}

static void tritonFillVideo11_1(D3D11_1DDI_VIDEODEVICEFUNCS *funcs)
{
    memset(funcs, 0, sizeof(*funcs));
    funcs->pfnGetVideoDecoderProfileCount = tritonVideoGetDecoderProfileCount;
    funcs->pfnGetVideoDecoderProfile = tritonVideoGetDecoderProfile;
    funcs->pfnCheckVideoDecoderFormat = tritonVideoCheckDecoderFormat;
    funcs->pfnGetVideoDecoderConfigCount = tritonVideoGetDecoderConfigCount;
    funcs->pfnGetVideoDecoderConfig = tritonVideoGetDecoderConfig;
    funcs->pfnGetVideoDecoderBufferTypeCount = tritonVideoGetDecoderBufferTypeCount;
    funcs->pfnGetVideoDecoderBufferInfo = tritonVideoGetDecoderBufferInfo;
    funcs->pfnCalcPrivateVideoDecoderSize = tritonVideoCalcDecoderSize;
    funcs->pfnCreateVideoDecoder = tritonVideoCreateDecoder;
    funcs->pfnDestroyVideoDecoder = tritonVideoDestroyDecoder;
    funcs->pfnVideoDecoderExtension = tritonVideoDecoderExtension;
    funcs->pfnVideoDecoderBeginFrame = tritonVideoDecoderBeginFrame;
    funcs->pfnVideoDecoderEndFrame = tritonVideoDecoderEndFrame;
    funcs->pfnVideoDecoderSubmitBuffers = tritonVideoDecoderSubmitBuffers;
    funcs->pfnCalcPrivateVideoProcessorEnumSize = tritonVideoCalcProcessorEnumSize;
    funcs->pfnCreateVideoProcessorEnum = tritonVideoCreateProcessorEnum;
    funcs->pfnDestroyVideoProcessorEnum = tritonVideoDestroyProcessorEnum;
    funcs->pfnCheckVideoProcessorFormat = tritonVideoCheckProcessorFormat;
    funcs->pfnGetVideoProcessorCaps = tritonVideoGetProcessorCaps;
    funcs->pfnGetVideoProcessorRateConversionCaps = tritonVideoGetRateConversionCaps;
    funcs->pfnGetVideoProcessorCustomRate = tritonVideoGetCustomRate;
    funcs->pfnGetVideoProcessorFilterRange = tritonVideoGetFilterRange;
    funcs->pfnCalcPrivateVideoProcessorSize = tritonVideoCalcProcessorSize;
    funcs->pfnCreateVideoProcessor = tritonVideoCreateProcessor;
    funcs->pfnDestroyVideoProcessor = tritonVideoDestroyProcessor;
}

#if D3D11DDI_MINOR_HEADER_VERSION >= 5
static void APIENTRY tritonVideoCheckProcessorFormatConversion(
    D3D10DDI_HDEVICE hDevice, D3D11_1DDI_HVIDEOPROCESSORENUM hEnum,
    D3DWDDM2_0DDI_CHECK_VIDEO_PROCESSOR_FORMAT_CONVERSION *conversion)
{
    TRITON_DDI_GUARD(hDevice.pDrvPrivate, return);
    TRITON_DDI_PROGRESS();
    (void)hDevice;
    (void)hEnum;
    if (conversion)
        conversion->Supported = FALSE;
}

static void APIENTRY tritonVideoQueryCapabilities(
    D3D10DDI_HDEVICE hDevice,
    D3DWDDM2_0DDI_VIDEO_CAPABILITY_QUERY query,
    UINT dataSize, void *data)
{
    TRITON_DDI_GUARD(hDevice.pDrvPrivate, return);
    TRITON_DDI_PROGRESS();
    (void)hDevice;
    if (!data)
        return;

    switch (query) {
    case D3DWDDM2_0DDI_VIDEO_CAPABILITY_QUERY_DECODER_DOWNSAMPLING:
        if (dataSize >= sizeof(D3DWDDM2_0DDI_VIDEO_CAPABILITY_DECODER_DOWNSAMPLING)) {
            D3DWDDM2_0DDI_VIDEO_CAPABILITY_DECODER_DOWNSAMPLING *caps = data;
            caps->Supported = FALSE;
            caps->RealTime = FALSE;
        }
        break;
    case D3DWDDM2_0DDI_VIDEO_CAPABILITY_QUERY_DECODER_CAPS:
        if (dataSize >= sizeof(D3DWDDM2_0DDI_VIDEO_CAPABILITY_DECODER_CAPS)) {
            D3DWDDM2_0DDI_VIDEO_CAPABILITY_DECODER_CAPS *caps = data;
            caps->Caps = D3DWDDM2_0DDI_VIDEO_DECODER_CAP_UNSUPPORTED;
        }
        break;
    case D3DWDDM2_0DDI_VIDEO_CAPABILITY_QUERY_DECODER_DOWNSAMPLE_OUTPUT_FORMAT:
        if (dataSize >= sizeof(D3DWDDM2_0DDI_VIDEO_CAPABILITY_DECODER_DOWNSAMPLE_OUTPUT_FORMAT)) {
            D3DWDDM2_0DDI_VIDEO_CAPABILITY_DECODER_DOWNSAMPLE_OUTPUT_FORMAT *caps = data;
            caps->Supported = FALSE;
        }
        break;
    case D3DWDDM2_0DDI_VIDEO_CAPABILITY_QUERY_RECOMMEND_DECODER_DOWNSAMPLING:
    default:
        break;
    }
}

static void tritonFillVideoWddm2_0(D3DWDDM2_0DDI_VIDEODEVICEFUNCS *funcs)
{
    memset(funcs, 0, sizeof(*funcs));
    tritonFillVideo11_1((D3D11_1DDI_VIDEODEVICEFUNCS *)funcs);
    funcs->pfnQueryVideoCapabilities = tritonVideoQueryCapabilities;
    funcs->pfnCheckVideoProcessorFormatConversion =
        tritonVideoCheckProcessorFormatConversion;
}
#endif

HRESULT APIENTRY tritonRetrieveSubObject(
    D3D10DDI_HDEVICE hDevice, UINT32 subDeviceId, SIZE_T paramSize,
    void *params, SIZE_T outputParamSize, void *outputParams)
{
    TRITON_DDI_GUARD(hDevice.pDrvPrivate, return E_FAIL);
    (void)hDevice;

    TR_LOG("VIDEO_SUBOBJECT id=%u param_size=%zu output_size=%zu",
           (unsigned)subDeviceId, paramSize, outputParamSize);

    if (!params || !outputParams)
        return E_INVALIDARG;

    /* Triton does not implement D3D11 hardware video decoding or video
     * processing.  Advertising the video sub-object with zeroed capabilities or
     * E_NOTIMPL from CreateVideoProcessorEnum causes d3d11.dll to treat the
     * UMD as broken and remove the device (DXGI_ERROR_DEVICE_REMOVED), which
     * breaks Media Foundation / Windows Camera preview, and causes Chromium/Edge
     * DirectComposition to crash-loop in SwapChainPresenter::
     * InitializeVideoProcessor.  Return E_NOINTERFACE here (matching WARP /
     * Basic Display Adapter) so ID3D11Device::QueryInterface(IID_ID3D11VideoDevice)
     * fails cleanly and callers use the standard D3D11 shader / CPU path. */
    (void)tritonFillVideo11_1;
#if D3D11DDI_MINOR_HEADER_VERSION >= 5
    (void)tritonFillVideoWddm2_0;
#endif
    return E_NOINTERFACE;
}
