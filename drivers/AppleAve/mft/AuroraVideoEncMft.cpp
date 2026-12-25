/* SPDX-License-Identifier: MIT */
/*
 * AuroraVideoEncMft.cpp - Windows Media Foundation Hardware Video Encoder MFT
 * (H.264 + HEVC) backed by AppleAve.sys (Apple Silicon AVE hardware).
 *
 * Implements:
 *   - IMFTransform (Async Hardware MFT model, MF_TRANSFORM_ASYNC = TRUE)
 *   - IMFMediaEventGenerator (via MFCreateEventQueue)
 *   - ICodecAPI (bitrate, RC mode, quality, GOP, force keyframe, low latency)
 *   - COM ClassFactory + DllRegisterServer / DllUnregisterServer (MFTRegister)
 *   - Best-effort WDDM Node 2 (Video Encode) Task Manager utilization brackets
 */

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <initguid.h>
#include <cguid.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mftransform.h>
#include <mferror.h>
#include <codecapi.h>
#include <strmif.h>
#include <shlwapi.h>

#include <atomic>
#include <cstdint>
#include <cstring>
#include <deque>
#include <new>
#include <vector>

#include "../AppleAveIoctl.h"
#include "../AveWddmUtil.h"

/* CLSID_AuroraAveH264Encoder: {A5E81420-4832-4634-8001-4155524F5241} */
DEFINE_GUID(CLSID_AuroraAveH264Encoder,
    0xa5e81420, 0x4832, 0x4634, 0x80, 0x01, 0x41, 0x55, 0x52, 0x4f, 0x52, 0x41);

/* CLSID_AuroraAveHevcEncoder: {A5E81420-4845-5643-8002-4155524F5241} */
DEFINE_GUID(CLSID_AuroraAveHevcEncoder,
    0xa5e81420, 0x4845, 0x5643, 0x80, 0x02, 0x41, 0x55, 0x52, 0x4f, 0x52, 0x41);

/* Ensure MFVideoFormat_HEVC / I420 GUIDs are available regardless of SDK version */
DEFINE_GUID(AURORA_MFVideoFormat_HEVC,
    0x43564548, 0x0000, 0x0010, 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71);

DEFINE_GUID(AURORA_MFVideoFormat_I420,
    0x30323449, 0x0000, 0x0010, 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71);

/* Ensure CODECAPI GUIDs exist even if not linked from strmiids */
DEFINE_GUID(AURORA_CODECAPI_AVEncCommonRateControlMode,
    0x1c0608e9, 0x370c, 0x4710, 0x8a, 0x58, 0xcb, 0x61, 0x81, 0xc4, 0x24, 0x23);
DEFINE_GUID(AURORA_CODECAPI_AVEncCommonMeanBitRate,
    0xf7222374, 0x2144, 0x4815, 0xb5, 0x50, 0xa3, 0x7f, 0x8e, 0x12, 0xee, 0x52);
DEFINE_GUID(AURORA_CODECAPI_AVEncCommonMaxBitRate,
    0x9651eae4, 0x39b9, 0x4ebf, 0x85, 0xef, 0xd7, 0xf4, 0x44, 0xec, 0x74, 0x65);
DEFINE_GUID(AURORA_CODECAPI_AVEncCommonQuality,
    0xfcbf57a3, 0x7ea5, 0x4b0c, 0x96, 0x44, 0x69, 0xb4, 0x0c, 0x39, 0xc3, 0x91);
DEFINE_GUID(AURORA_CODECAPI_AVEncCommonQualityVsSpeed,
    0x98332df8, 0x03cd, 0x476b, 0x89, 0xfa, 0x3f, 0x9e, 0x44, 0x2d, 0xec, 0x9f);
DEFINE_GUID(AURORA_CODECAPI_AVEncMPVGOPSize,
    0x95f31b26, 0x95a4, 0x41aa, 0x93, 0x03, 0x24, 0x6a, 0x7f, 0xc6, 0xee, 0xf1);
DEFINE_GUID(AURORA_CODECAPI_AVEncVideoForceKeyFrame,
    0x398c1b98, 0x8353, 0x475a, 0x9e, 0xf2, 0x8f, 0x26, 0x5d, 0x26, 0x03, 0x45);
DEFINE_GUID(AURORA_CODECAPI_AVLowLatencyMode,
    0x9c27891a, 0xed7a, 0x40e1, 0x88, 0xe8, 0xb2, 0x27, 0x27, 0xa0, 0x24, 0xee);
DEFINE_GUID(AURORA_CODECAPI_AVEncMPVDefaultBPictureCount,
    0x8d390aac, 0xdc5c, 0x4200, 0xb5, 0x7f, 0x81, 0x4d, 0x04, 0xba, 0xba, 0xb2);
DEFINE_GUID(AURORA_CODECAPI_AVEncH264CABACEnable,
    0xee6cad62, 0xd305, 0x4248, 0xa5, 0x0e, 0xe1, 0xb2, 0x55, 0xf7, 0xca, 0xf8);
DEFINE_GUID(AURORA_CODECAPI_AVScenarioInfo,
    0xb28a6e64, 0x3ff9, 0x446a, 0x8a, 0x4b, 0x0d, 0x7a, 0x53, 0x41, 0x32, 0x36);
DEFINE_GUID(AURORA_CODECAPI_AVEncVideoEncodeQP,
    0x2cb5696b, 0x23fb, 0x4ce1, 0xa0, 0xf9, 0xef, 0x5b, 0x90, 0xfd, 0x55, 0xca);
DEFINE_GUID(AURORA_CODECAPI_AVEncCommonBufferSize,
    0x0db96574, 0xb6a4, 0x4c8b, 0x81, 0x06, 0x37, 0x73, 0xde, 0x03, 0x10, 0xcd);

/* Standard MF attribute GUIDs if missing from headers */
DEFINE_GUID(AURORA_MFSampleExtension_CleanPoint,
    0x9cdf01d8, 0xa0f0, 0x43ba, 0xb0, 0x77, 0xea, 0xa0, 0x6c, 0xbd, 0x72, 0x8a);
DEFINE_GUID(AURORA_MFSampleExtension_DecodeTimestamp,
    0x73a954d4, 0x09e2, 0x4861, 0xbe, 0xfc, 0x94, 0xbd, 0x97, 0xc0, 0x8e, 0x6e);
DEFINE_GUID(AURORA_MFT_SUPPORT_DYNAMIC_FORMAT_CHANGE,
    0x53476a11, 0x3f13, 0x49fb, 0xac, 0x42, 0xee, 0x27, 0x33, 0xc9, 0x67, 0x41);
DEFINE_GUID(AURORA_MF_SA_D3D11_AWARE,
    0x206b4fc8, 0xfcf9, 0x4c51, 0xaf, 0xe3, 0x97, 0x64, 0x36, 0x9e, 0x33, 0xa0);

static HMODULE g_hModule = nullptr;
static std::atomic<long> g_dllRefCount{0};

struct CritLock {
    CRITICAL_SECTION &cs;
    explicit CritLock(CRITICAL_SECTION &c) : cs(c) { EnterCriticalSection(&cs); }
    ~CritLock() { LeaveCriticalSection(&cs); }
    CritLock(const CritLock &) = delete;
    CritLock &operator=(const CritLock &) = delete;
};

static bool ProbeAppleAveReady(uint32_t codec, uint32_t *outLayoutId)
{
    if (outLayoutId)
        *outLayoutId = APPLE_AVE_LAYOUT_UNKNOWN;
    HANDLE h = CreateFileA(APPLE_AVE_USER_PATH, GENERIC_READ | GENERIC_WRITE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE)
        return false;
    AVE_CAPS_OUT caps{};
    DWORD br = 0;
    BOOL ok = DeviceIoControl(h, IOCTL_AVE_GET_CAPS, nullptr, 0, &caps, sizeof(caps), &br, nullptr);
    CloseHandle(h);
    if (!ok || !caps.Ready)
        return false;
    if (outLayoutId)
        *outLayoutId = caps.LayoutId;
    uint32_t needCap = (codec == APPLE_AVE_CODEC_HEVC) ? APPLE_AVE_CAP_HEVC : APPLE_AVE_CAP_H264;
    return (caps.Capabilities & needCap) != 0;
}

class AuroraAveMft final : public IMFTransform, public IMFMediaEventGenerator, public ICodecAPI {
public:
    explicit AuroraAveMft(uint32_t codec)
        : m_ref(1), m_codec(codec)
    {
        g_dllRefCount.fetch_add(1, std::memory_order_relaxed);
        InitializeCriticalSection(&m_cs);
    }

    ~AuroraAveMft()
    {
        CloseSessionLocked();
        ClearOutputQueueLocked();
        if (m_eventQueue) {
            m_eventQueue->Shutdown();
            m_eventQueue->Release();
            m_eventQueue = nullptr;
        }
        if (m_inType) { m_inType->Release(); m_inType = nullptr; }
        if (m_outType) { m_outType->Release(); m_outType = nullptr; }
        if (m_attrs) { m_attrs->Release(); m_attrs = nullptr; }
        DeleteCriticalSection(&m_cs);
        g_dllRefCount.fetch_sub(1, std::memory_order_relaxed);
    }

    HRESULT Init()
    {
        if (!ProbeAppleAveReady(m_codec, &m_layoutId))
            return E_FAIL;

        HRESULT hr = MFCreateAttributes(&m_attrs, 8);
        if (FAILED(hr))
            return hr;
        hr = m_attrs->SetUINT32(MF_TRANSFORM_ASYNC, TRUE);
        if (FAILED(hr))
            return hr;
        hr = m_attrs->SetUINT32(MF_TRANSFORM_ASYNC_UNLOCK, FALSE);
        if (FAILED(hr))
            return hr;
        hr = m_attrs->SetUINT32(AURORA_MFT_SUPPORT_DYNAMIC_FORMAT_CHANGE, TRUE);
        if (FAILED(hr))
            return hr;
        hr = m_attrs->SetUINT32(AURORA_MF_SA_D3D11_AWARE, FALSE);
        if (FAILED(hr))
            return hr;
        const wchar_t *url = (m_codec == APPLE_AVE_CODEC_HEVC)
            ? L"AuroraAppleAveHevc" : L"AuroraAppleAveH264";
        (void)m_attrs->SetString(MFT_ENUM_HARDWARE_URL_Attribute, url);

        hr = MFCreateEventQueue(&m_eventQueue);
        if (FAILED(hr))
            return hr;

        return S_OK;
    }

    /* ---------------- IUnknown ---------------- */
    STDMETHODIMP QueryInterface(REFIID riid, void **ppv) override
    {
        if (!ppv)
            return E_POINTER;
        *ppv = nullptr;
        if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, IID_IMFTransform)) {
            *ppv = static_cast<IMFTransform *>(this);
        } else if (IsEqualIID(riid, IID_IMFMediaEventGenerator)) {
            *ppv = static_cast<IMFMediaEventGenerator *>(this);
        } else if (IsEqualIID(riid, IID_ICodecAPI)) {
            *ppv = static_cast<ICodecAPI *>(this);
        } else {
            return E_NOINTERFACE;
        }
        AddRef();
        return S_OK;
    }

    STDMETHODIMP_(ULONG) AddRef() override
    {
        return static_cast<ULONG>(m_ref.fetch_add(1, std::memory_order_relaxed) + 1);
    }

    STDMETHODIMP_(ULONG) Release() override
    {
        long r = m_ref.fetch_sub(1, std::memory_order_acq_rel) - 1;
        if (r == 0)
            delete this;
        return static_cast<ULONG>(r);
    }

    /* ---------------- IMFMediaEventGenerator ---------------- */
    STDMETHODIMP GetEvent(DWORD dwFlags, IMFMediaEvent **ppEvent) override
    {
        if (!ppEvent)
            return E_POINTER;
        IMFMediaEventQueue *q = nullptr;
        {
            CritLock lk(m_cs);
            if (!m_eventQueue)
                return MF_E_SHUTDOWN;
            q = m_eventQueue;
            q->AddRef();
        }
        HRESULT hr = q->GetEvent(dwFlags, ppEvent);
        q->Release();
        return hr;
    }

    STDMETHODIMP BeginGetEvent(IMFAsyncCallback *pCallback, IUnknown *punkState) override
    {
        CritLock lk(m_cs);
        if (!m_eventQueue)
            return MF_E_SHUTDOWN;
        return m_eventQueue->BeginGetEvent(pCallback, punkState);
    }

    STDMETHODIMP EndGetEvent(IMFAsyncResult *pResult, IMFMediaEvent **ppEvent) override
    {
        CritLock lk(m_cs);
        if (!m_eventQueue)
            return MF_E_SHUTDOWN;
        return m_eventQueue->EndGetEvent(pResult, ppEvent);
    }

    STDMETHODIMP QueueEvent(MediaEventType met, REFGUID guidExtendedType,
                            HRESULT hrStatus, const PROPVARIANT *pvValue) override
    {
        CritLock lk(m_cs);
        if (!m_eventQueue)
            return MF_E_SHUTDOWN;
        return m_eventQueue->QueueEventParamVar(met, guidExtendedType, hrStatus, pvValue);
    }

    /* ---------------- IMFTransform ---------------- */
    STDMETHODIMP GetStreamLimits(DWORD *pdwInputMinimum, DWORD *pdwInputMaximum,
                                 DWORD *pdwOutputMinimum, DWORD *pdwOutputMaximum) override
    {
        if (!pdwInputMinimum || !pdwInputMaximum || !pdwOutputMinimum || !pdwOutputMaximum)
            return E_POINTER;
        *pdwInputMinimum = 1;
        *pdwInputMaximum = 1;
        *pdwOutputMinimum = 1;
        *pdwOutputMaximum = 1;
        return S_OK;
    }

    STDMETHODIMP GetStreamCount(DWORD *pcInputStreams, DWORD *pcOutputStreams) override
    {
        if (!pcInputStreams || !pcOutputStreams)
            return E_POINTER;
        *pcInputStreams = 1;
        *pcOutputStreams = 1;
        return S_OK;
    }

    STDMETHODIMP GetStreamIDs(DWORD, DWORD *, DWORD, DWORD *) override
    {
        return E_NOTIMPL;
    }

    STDMETHODIMP GetInputStreamInfo(DWORD dwInputStreamID, MFT_INPUT_STREAM_INFO *pStreamInfo) override
    {
        if (dwInputStreamID != 0)
            return MF_E_INVALIDSTREAMNUMBER;
        if (!pStreamInfo)
            return E_POINTER;
        CritLock lk(m_cs);
        pStreamInfo->hnsMaxLatency = 0;
        pStreamInfo->dwFlags = MFT_INPUT_STREAM_WHOLE_SAMPLES | MFT_INPUT_STREAM_SINGLE_SAMPLE_PER_BUFFER;
        pStreamInfo->cbSize = (m_width && m_height) ? (m_width * m_height * 3u / 2u) : 0u;
        pStreamInfo->cbMaxLookahead = 0;
        pStreamInfo->cbAlignment = 0;
        return S_OK;
    }

    STDMETHODIMP GetOutputStreamInfo(DWORD dwOutputStreamID, MFT_OUTPUT_STREAM_INFO *pStreamInfo) override
    {
        if (dwOutputStreamID != 0)
            return MF_E_INVALIDSTREAMNUMBER;
        if (!pStreamInfo)
            return E_POINTER;
        CritLock lk(m_cs);
        pStreamInfo->dwFlags = MFT_OUTPUT_STREAM_WHOLE_SAMPLES |
                               MFT_OUTPUT_STREAM_SINGLE_SAMPLE_PER_BUFFER |
                               MFT_OUTPUT_STREAM_PROVIDES_SAMPLES;
        pStreamInfo->cbSize = m_sessOpen ? m_sessOut.MaxCodedSize : (4u * 1024u * 1024u);
        pStreamInfo->cbAlignment = 0;
        return S_OK;
    }

    STDMETHODIMP GetAttributes(IMFAttributes **pAttributes) override
    {
        if (!pAttributes)
            return E_POINTER;
        CritLock lk(m_cs);
        if (!m_attrs)
            return E_UNEXPECTED;
        *pAttributes = m_attrs;
        m_attrs->AddRef();
        return S_OK;
    }

    STDMETHODIMP GetInputStreamAttributes(DWORD dwInputStreamID, IMFAttributes **) override
    {
        return (dwInputStreamID == 0) ? E_NOTIMPL : MF_E_INVALIDSTREAMNUMBER;
    }

    STDMETHODIMP GetOutputStreamAttributes(DWORD dwOutputStreamID, IMFAttributes **) override
    {
        return (dwOutputStreamID == 0) ? E_NOTIMPL : MF_E_INVALIDSTREAMNUMBER;
    }

    STDMETHODIMP DeleteInputStream(DWORD) override { return E_NOTIMPL; }
    STDMETHODIMP AddInputStreams(DWORD, DWORD *) override { return E_NOTIMPL; }

    STDMETHODIMP GetInputAvailableType(DWORD dwInputStreamID, DWORD dwTypeIndex,
                                       IMFMediaType **ppType) override
    {
        if (dwInputStreamID != 0)
            return MF_E_INVALIDSTREAMNUMBER;
        if (!ppType)
            return E_POINTER;
        *ppType = nullptr;
        CritLock lk(m_cs);
        if (!m_outType)
            return MF_E_TRANSFORM_TYPE_NOT_SET;
        if (dwTypeIndex >= 2)
            return MF_E_NO_MORE_TYPES;

        IMFMediaType *mt = nullptr;
        HRESULT hr = MFCreateMediaType(&mt);
        if (FAILED(hr))
            return hr;
        mt->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        mt->SetGUID(MF_MT_SUBTYPE, (dwTypeIndex == 0) ? MFVideoFormat_NV12 : MFVideoFormat_IYUV);
        MFSetAttributeSize(mt, MF_MT_FRAME_SIZE, m_width, m_height);
        MFSetAttributeRatio(mt, MF_MT_FRAME_RATE, m_fpsNum, m_fpsDen);
        MFSetAttributeRatio(mt, MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
        mt->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        mt->SetUINT32(MF_MT_DEFAULT_STRIDE, m_width);
        mt->SetUINT32(MF_MT_FIXED_SIZE_SAMPLES, TRUE);
        mt->SetUINT32(MF_MT_ALL_SAMPLES_INDEPENDENT, TRUE);
        mt->SetUINT32(MF_MT_SAMPLE_SIZE, m_width * m_height * 3u / 2u);
        *ppType = mt;
        return S_OK;
    }

    STDMETHODIMP GetOutputAvailableType(DWORD dwOutputStreamID, DWORD dwTypeIndex,
                                        IMFMediaType **ppType) override
    {
        if (dwOutputStreamID != 0)
            return MF_E_INVALIDSTREAMNUMBER;
        if (!ppType)
            return E_POINTER;
        *ppType = nullptr;
        if (dwTypeIndex > 0)
            return MF_E_NO_MORE_TYPES;

        IMFMediaType *mt = nullptr;
        HRESULT hr = MFCreateMediaType(&mt);
        if (FAILED(hr))
            return hr;
        mt->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        mt->SetGUID(MF_MT_SUBTYPE,
                    (m_codec == APPLE_AVE_CODEC_HEVC) ? AURORA_MFVideoFormat_HEVC : MFVideoFormat_H264);
        *ppType = mt;
        return S_OK;
    }

    STDMETHODIMP SetInputType(DWORD dwInputStreamID, IMFMediaType *pType, DWORD dwFlags) override
    {
        if (dwInputStreamID != 0)
            return MF_E_INVALIDSTREAMNUMBER;
        CritLock lk(m_cs);
        if (!pType) {
            if (!(dwFlags & MFT_SET_TYPE_TEST_ONLY)) {
                CloseSessionLocked();
                if (m_inType) { m_inType->Release(); m_inType = nullptr; }
            }
            return S_OK;
        }
        if (!m_outType)
            return MF_E_TRANSFORM_TYPE_NOT_SET;

        GUID major{}, sub{};
        if (FAILED(pType->GetGUID(MF_MT_MAJOR_TYPE, &major)) || !IsEqualGUID(major, MFMediaType_Video))
            return MF_E_INVALIDMEDIATYPE;
        if (FAILED(pType->GetGUID(MF_MT_SUBTYPE, &sub)))
            return MF_E_INVALIDMEDIATYPE;

        bool isNv12 = IsEqualGUID(sub, MFVideoFormat_NV12);
        bool isIyuv = IsEqualGUID(sub, MFVideoFormat_IYUV) || IsEqualGUID(sub, AURORA_MFVideoFormat_I420);
        if (!isNv12 && !isIyuv)
            return MF_E_INVALIDMEDIATYPE;

        UINT32 w = 0, h = 0;
        if (SUCCEEDED(MFGetAttributeSize(pType, MF_MT_FRAME_SIZE, &w, &h))) {
            if (w != m_width || h != m_height)
                return MF_E_INVALIDMEDIATYPE;
        }

        if (dwFlags & MFT_SET_TYPE_TEST_ONLY)
            return S_OK;

        IMFMediaType *clone = nullptr;
        HRESULT hr = MFCreateMediaType(&clone);
        if (FAILED(hr))
            return hr;
        hr = pType->CopyAllItems(clone);
        if (FAILED(hr)) {
            clone->Release();
            return hr;
        }

        CloseSessionLocked();
        if (m_inType)
            m_inType->Release();
        m_inType = clone;
        m_inIsIyuv = isIyuv;

        UINT32 defStride = 0;
        if (SUCCEEDED(pType->GetUINT32(MF_MT_DEFAULT_STRIDE, &defStride)) &&
            static_cast<INT32>(defStride) > 0) {
            m_inStride = defStride;
        } else {
            m_inStride = m_width;
        }

        /* Probe sequence header immediately so MF_MT_MPEG_SEQUENCE_HEADER is ready for MP4/MKV muxers */
        hr = OpenSessionAndProbeHeaderLocked();
        return hr;
    }

    STDMETHODIMP SetOutputType(DWORD dwOutputStreamID, IMFMediaType *pType, DWORD dwFlags) override
    {
        if (dwOutputStreamID != 0)
            return MF_E_INVALIDSTREAMNUMBER;
        CritLock lk(m_cs);
        if (!pType) {
            if (!(dwFlags & MFT_SET_TYPE_TEST_ONLY)) {
                CloseSessionLocked();
                if (m_outType) { m_outType->Release(); m_outType = nullptr; }
            }
            return S_OK;
        }

        GUID major{}, sub{};
        if (FAILED(pType->GetGUID(MF_MT_MAJOR_TYPE, &major)) || !IsEqualGUID(major, MFMediaType_Video))
            return MF_E_INVALIDMEDIATYPE;
        if (FAILED(pType->GetGUID(MF_MT_SUBTYPE, &sub)))
            return MF_E_INVALIDMEDIATYPE;

        GUID wantSub = (m_codec == APPLE_AVE_CODEC_HEVC) ? AURORA_MFVideoFormat_HEVC : MFVideoFormat_H264;
        if (!IsEqualGUID(sub, wantSub))
            return MF_E_INVALIDMEDIATYPE;

        UINT32 w = 0, h = 0;
        if (FAILED(MFGetAttributeSize(pType, MF_MT_FRAME_SIZE, &w, &h)) ||
            w < 128u || w > 4096u || (w & 1u) != 0u ||
            h < 128u || h > 2160u || (h & 1u) != 0u)
            return MF_E_INVALIDMEDIATYPE;

        UINT32 fpsNum = 30u, fpsDen = 1u;
        if (FAILED(MFGetAttributeRatio(pType, MF_MT_FRAME_RATE, &fpsNum, &fpsDen)) ||
            fpsNum == 0u || fpsDen == 0u) {
            fpsNum = 30u;
            fpsDen = 1u;
        }

        if (dwFlags & MFT_SET_TYPE_TEST_ONLY)
            return S_OK;

        IMFMediaType *clone = nullptr;
        HRESULT hr = MFCreateMediaType(&clone);
        if (FAILED(hr))
            return hr;
        hr = pType->CopyAllItems(clone);
        if (FAILED(hr)) {
            clone->Release();
            return hr;
        }

        CloseSessionLocked();
        if (m_outType)
            m_outType->Release();
        m_outType = clone;
        m_width = w;
        m_height = h;
        m_fpsNum = fpsNum;
        m_fpsDen = fpsDen;

        UINT32 br = 0;
        if (SUCCEEDED(pType->GetUINT32(MF_MT_AVG_BITRATE, &br)) && br > 0u) {
            if (!m_bitrateSetViaApi)
                m_bitrate = br;
        }

        UINT32 prof = 0;
        if (SUCCEEDED(pType->GetUINT32(MF_MT_MPEG2_PROFILE, &prof))) {
            if (m_codec == APPLE_AVE_CODEC_H264) {
                if (prof == 66u)
                    m_profile = m_cabacRequested ? APPLE_AVE_H264_HIGH : APPLE_AVE_H264_BASELINE;
                else if (prof == 77u) m_profile = APPLE_AVE_H264_MAIN;
                else if (prof == 100u) m_profile = APPLE_AVE_H264_HIGH;
                else m_profile = APPLE_AVE_PROF_AUTO;
            } else {
                m_profile = APPLE_AVE_HEVC_MAIN;
            }
        }
        return S_OK;
    }

    STDMETHODIMP GetInputCurrentType(DWORD dwInputStreamID, IMFMediaType **ppType) override
    {
        if (dwInputStreamID != 0)
            return MF_E_INVALIDSTREAMNUMBER;
        if (!ppType)
            return E_POINTER;
        CritLock lk(m_cs);
        if (!m_inType)
            return MF_E_TRANSFORM_TYPE_NOT_SET;
        *ppType = m_inType;
        m_inType->AddRef();
        return S_OK;
    }

    STDMETHODIMP GetOutputCurrentType(DWORD dwOutputStreamID, IMFMediaType **ppType) override
    {
        if (dwOutputStreamID != 0)
            return MF_E_INVALIDSTREAMNUMBER;
        if (!ppType)
            return E_POINTER;
        CritLock lk(m_cs);
        if (!m_outType)
            return MF_E_TRANSFORM_TYPE_NOT_SET;
        *ppType = m_outType;
        m_outType->AddRef();
        return S_OK;
    }

    STDMETHODIMP GetInputStatus(DWORD dwInputStreamID, DWORD *pdwFlags) override
    {
        if (dwInputStreamID != 0)
            return MF_E_INVALIDSTREAMNUMBER;
        if (!pdwFlags)
            return E_POINTER;
        CritLock lk(m_cs);
        *pdwFlags = m_outQueue.empty() ? MFT_INPUT_STATUS_ACCEPT_DATA : 0u;
        return S_OK;
    }

    STDMETHODIMP GetOutputStatus(DWORD *pdwFlags) override
    {
        if (!pdwFlags)
            return E_POINTER;
        CritLock lk(m_cs);
        *pdwFlags = m_outQueue.empty() ? 0u : MFT_OUTPUT_STATUS_SAMPLE_READY;
        return S_OK;
    }

    STDMETHODIMP SetOutputBounds(LONGLONG, LONGLONG) override { return E_NOTIMPL; }
    STDMETHODIMP ProcessEvent(DWORD, IMFMediaEvent *) override { return E_NOTIMPL; }

    STDMETHODIMP ProcessMessage(MFT_MESSAGE_TYPE eMessage, ULONG_PTR ulParam) override
    {
        CritLock lk(m_cs);
        switch (eMessage) {
        case MFT_MESSAGE_NOTIFY_BEGIN_STREAMING:
            if (!m_inType || !m_outType)
                return MF_E_TRANSFORM_TYPE_NOT_SET;
            return EnsureSessionLocked();

        case MFT_MESSAGE_NOTIFY_START_OF_STREAM:
            if (!m_inType || !m_outType)
                return MF_E_TRANSFORM_TYPE_NOT_SET;
            {
                HRESULT hr = EnsureSessionLocked();
                if (FAILED(hr))
                    return hr;
                m_draining = false;
                m_eos = false;
                if (!m_needInputPending && m_outQueue.empty()) {
                    m_needInputPending = true;
                    QueueSimpleEventLocked(METransformNeedInput);
                }
            }
            return S_OK;

        case MFT_MESSAGE_COMMAND_FLUSH:
            ClearOutputQueueLocked();
            m_draining = false;
            m_forceKey = true;
            return S_OK;

        case MFT_MESSAGE_COMMAND_DRAIN:
            m_draining = true;
            if (m_outQueue.empty()) {
                QueueSimpleEventLocked(METransformDrainComplete);
            }
            return S_OK;

        case MFT_MESSAGE_COMMAND_MARKER:
            if (m_eventQueue) {
                PROPVARIANT var;
                PropVariantInit(&var);
                var.vt = VT_UI8;
                var.uhVal.QuadPart = static_cast<ULONGLONG>(ulParam);
                m_eventQueue->QueueEventParamVar(METransformMarker, GUID_NULL, S_OK, &var);
            }
            return S_OK;

        case MFT_MESSAGE_NOTIFY_END_OF_STREAM:
            m_eos = true;
            return S_OK;

        case MFT_MESSAGE_NOTIFY_END_STREAMING:
            ClearOutputQueueLocked();
            CloseSessionLocked();
            m_needInputPending = false;
            m_draining = false;
            return S_OK;

        case MFT_MESSAGE_SET_D3D_MANAGER:
            return E_NOTIMPL;

        default:
            return S_OK;
        }
    }

    STDMETHODIMP ProcessInput(DWORD dwInputStreamID, IMFSample *pSample, DWORD) override
    {
        if (dwInputStreamID != 0)
            return MF_E_INVALIDSTREAMNUMBER;
        if (!pSample)
            return E_POINTER;

        CritLock lk(m_cs);
        if (!IsAsyncUnlockedLocked())
            return MF_E_TRANSFORM_ASYNC_LOCKED;
        if (!m_inType || !m_outType)
            return MF_E_TRANSFORM_TYPE_NOT_SET;
        if (!m_outQueue.empty())
            return MF_E_NOTACCEPTING;

        HRESULT hr = EnsureSessionLocked();
        if (FAILED(hr))
            return hr;

        m_needInputPending = false;

        hr = CopySampleToAveInputLocked(pSample);
        if (FAILED(hr))
            return hr;

        LONGLONG sampleTime = 0;
        bool hasTime = SUCCEEDED(pSample->GetSampleTime(&sampleTime));
        LONGLONG sampleDur = 0;
        bool hasDur = SUCCEEDED(pSample->GetSampleDuration(&sampleDur));
        if (!hasDur) {
            sampleDur = static_cast<LONGLONG>((10000000ULL * m_fpsDen) / m_fpsNum);
        }

        AVE_ENCODE_FRAME_IN ein{};
        ein.Bitrate = m_pendingBitrate;
        m_pendingBitrate = 0u;
        ein.Flags = (m_forceKey || m_userFrames == 0u) ? APPLE_AVE_ENC_FORCE_KEY : 0u;
        m_forceKey = false;
        ein.Pts = hasTime ? static_cast<uint64_t>(sampleTime) : m_userFrames;
        ein.TimeoutMs = 5000u;

        AVE_ENCODE_FRAME_OUT eout{};
        BOOL ok = EncodeFrameLocked(ein, eout);
        if (!ok || eout.Status != 0u || eout.FwStatus != 0u || eout.DartError != 0u ||
            eout.CodedBytes == 0u || eout.CodedBytes > m_sessOut.MaxCodedSize) {
            return E_FAIL;
        }

        const uint8_t *codedPtr = reinterpret_cast<const uint8_t *>(static_cast<uintptr_t>(m_sessOut.OutputUserVa));
        bool needPrependHdr = (eout.IsKeyframe != 0u && eout.ParamSetBytes == 0u && !m_seqHdr.empty());
        size_t totalBytes = eout.CodedBytes + (needPrependHdr ? m_seqHdr.size() : 0u);

        IMFSample *outSample = nullptr;
        IMFMediaBuffer *outBuf = nullptr;
        hr = MFCreateSample(&outSample);
        if (FAILED(hr))
            return hr;
        hr = MFCreateMemoryBuffer(static_cast<DWORD>(totalBytes), &outBuf);
        if (FAILED(hr)) {
            outSample->Release();
            return hr;
        }

        BYTE *dst = nullptr;
        hr = outBuf->Lock(&dst, nullptr, nullptr);
        if (FAILED(hr)) {
            outBuf->Release();
            outSample->Release();
            return hr;
        }
        if (needPrependHdr) {
            memcpy(dst, m_seqHdr.data(), m_seqHdr.size());
            memcpy(dst + m_seqHdr.size(), codedPtr, eout.CodedBytes);
        } else {
            memcpy(dst, codedPtr, eout.CodedBytes);
        }
        outBuf->Unlock();
        outBuf->SetCurrentLength(static_cast<DWORD>(totalBytes));
        outSample->AddBuffer(outBuf);
        outBuf->Release();

        if (hasTime) {
            outSample->SetSampleTime(sampleTime);
            outSample->SetUINT64(AURORA_MFSampleExtension_DecodeTimestamp, static_cast<UINT64>(sampleTime));
        }
        outSample->SetSampleDuration(sampleDur);
        if (eout.IsKeyframe) {
            outSample->SetUINT32(AURORA_MFSampleExtension_CleanPoint, TRUE);
        }

        if (m_seqHdr.empty() && eout.ParamSetBytes > 0u && eout.ParamSetBytes <= eout.CodedBytes) {
            m_seqHdr.assign(codedPtr, codedPtr + eout.ParamSetBytes);
            if (m_outType) {
                m_outType->SetBlob(MF_MT_MPEG_SEQUENCE_HEADER,
                                   m_seqHdr.data(), static_cast<UINT32>(m_seqHdr.size()));
            }
        }

        m_userFrames++;
        m_outQueue.push_back(outSample);
        QueueSimpleEventLocked(METransformHaveOutput);
        return S_OK;
    }

    STDMETHODIMP ProcessOutput(DWORD, DWORD cOutputBufferCount,
                               MFT_OUTPUT_DATA_BUFFER *pOutputSamples,
                               DWORD *pdwStatus) override
    {
        if (pdwStatus)
            *pdwStatus = 0;
        if (cOutputBufferCount < 1 || !pOutputSamples)
            return E_INVALIDARG;
        if (pOutputSamples[0].dwStreamID != 0)
            return MF_E_INVALIDSTREAMNUMBER;

        CritLock lk(m_cs);
        if (!IsAsyncUnlockedLocked())
            return MF_E_TRANSFORM_ASYNC_LOCKED;
        if (m_outQueue.empty())
            return MF_E_TRANSFORM_NEED_MORE_INPUT;

        IMFSample *ready = m_outQueue.front();
        m_outQueue.pop_front();

        if (pOutputSamples[0].pSample == nullptr) {
            pOutputSamples[0].pSample = ready;
        } else {
            /* Caller supplied a pre-allocated output sample: copy our buffer into it */
            IMFMediaBuffer *srcBuf = nullptr;
            IMFMediaBuffer *dstBuf = nullptr;
            HRESULT hr = ready->ConvertToContiguousBuffer(&srcBuf);
            if (SUCCEEDED(hr))
                hr = pOutputSamples[0].pSample->GetBufferByIndex(0, &dstBuf);
            if (SUCCEEDED(hr)) {
                BYTE *sp = nullptr, *dp = nullptr;
                DWORD slen = 0, dmax = 0;
                if (SUCCEEDED(srcBuf->Lock(&sp, nullptr, &slen)) &&
                    SUCCEEDED(dstBuf->Lock(&dp, &dmax, nullptr))) {
                    if (slen <= dmax) {
                        memcpy(dp, sp, slen);
                        dstBuf->SetCurrentLength(slen);
                    } else {
                        hr = MF_E_BUFFERTOOSMALL;
                    }
                    dstBuf->Unlock();
                    srcBuf->Unlock();
                } else {
                    if (sp) srcBuf->Unlock();
                    hr = E_FAIL;
                }
            }
            if (SUCCEEDED(hr)) {
                LONGLONG st = 0, sd = 0;
                if (SUCCEEDED(ready->GetSampleTime(&st)))
                    pOutputSamples[0].pSample->SetSampleTime(st);
                if (SUCCEEDED(ready->GetSampleDuration(&sd)))
                    pOutputSamples[0].pSample->SetSampleDuration(sd);
                UINT32 cp = 0;
                if (SUCCEEDED(ready->GetUINT32(AURORA_MFSampleExtension_CleanPoint, &cp)) && cp)
                    pOutputSamples[0].pSample->SetUINT32(AURORA_MFSampleExtension_CleanPoint, TRUE);
            }
            if (srcBuf) srcBuf->Release();
            if (dstBuf) dstBuf->Release();
            ready->Release();
            if (FAILED(hr))
                return hr;
        }
        pOutputSamples[0].dwStatus = 0;
        pOutputSamples[0].pEvents = nullptr;

        if (m_draining) {
            if (m_outQueue.empty())
                QueueSimpleEventLocked(METransformDrainComplete);
        } else if (!m_needInputPending) {
            m_needInputPending = true;
            QueueSimpleEventLocked(METransformNeedInput);
        }
        return S_OK;
    }

    /* ---------------- ICodecAPI ---------------- */
    STDMETHODIMP IsSupported(const GUID *Api) override
    {
        if (!Api) return E_POINTER;
        if (IsEqualGUID(*Api, AURORA_CODECAPI_AVEncCommonRateControlMode) ||
            IsEqualGUID(*Api, AURORA_CODECAPI_AVEncCommonMeanBitRate) ||
            IsEqualGUID(*Api, AURORA_CODECAPI_AVEncCommonMaxBitRate) ||
            IsEqualGUID(*Api, AURORA_CODECAPI_AVEncCommonQuality) ||
            IsEqualGUID(*Api, AURORA_CODECAPI_AVEncCommonQualityVsSpeed) ||
            IsEqualGUID(*Api, AURORA_CODECAPI_AVEncMPVGOPSize) ||
            IsEqualGUID(*Api, AURORA_CODECAPI_AVEncVideoForceKeyFrame) ||
            IsEqualGUID(*Api, AURORA_CODECAPI_AVLowLatencyMode) ||
            IsEqualGUID(*Api, AURORA_CODECAPI_AVEncMPVDefaultBPictureCount) ||
            IsEqualGUID(*Api, AURORA_CODECAPI_AVEncH264CABACEnable) ||
            IsEqualGUID(*Api, AURORA_CODECAPI_AVScenarioInfo) ||
            IsEqualGUID(*Api, AURORA_CODECAPI_AVEncVideoEncodeQP) ||
            IsEqualGUID(*Api, AURORA_CODECAPI_AVEncCommonBufferSize))
            return S_OK;
        return S_FALSE;
    }

    STDMETHODIMP IsModifiable(const GUID *Api) override { return IsSupported(Api); }
    STDMETHODIMP GetParameterRange(const GUID *, VARIANT *, VARIANT *, VARIANT *) override { return E_NOTIMPL; }
    STDMETHODIMP GetParameterValues(const GUID *, VARIANT **, ULONG *) override { return E_NOTIMPL; }
    STDMETHODIMP GetDefaultValue(const GUID *, VARIANT *) override { return E_NOTIMPL; }

    STDMETHODIMP GetValue(const GUID *Api, VARIANT *Value) override
    {
        if (!Api || !Value) return E_POINTER;
        VariantInit(Value);
        CritLock lk(m_cs);
        if (IsEqualGUID(*Api, AURORA_CODECAPI_AVEncCommonMeanBitRate)) {
            Value->vt = VT_UI4; Value->ulVal = m_bitrate; return S_OK;
        }
        if (IsEqualGUID(*Api, AURORA_CODECAPI_AVEncCommonMaxBitRate)) {
            Value->vt = VT_UI4; Value->ulVal = m_maxBitrate; return S_OK;
        }
        if (IsEqualGUID(*Api, AURORA_CODECAPI_AVEncCommonQuality)) {
            Value->vt = VT_UI4; Value->ulVal = m_quality; return S_OK;
        }
        if (IsEqualGUID(*Api, AURORA_CODECAPI_AVEncMPVGOPSize)) {
            Value->vt = VT_UI4; Value->ulVal = m_gopSize; return S_OK;
        }
        if (IsEqualGUID(*Api, AURORA_CODECAPI_AVEncMPVDefaultBPictureCount)) {
            Value->vt = VT_UI4; Value->ulVal = 0u; return S_OK;
        }
        if (IsEqualGUID(*Api, AURORA_CODECAPI_AVLowLatencyMode)) {
            Value->vt = VT_BOOL; Value->boolVal = VARIANT_TRUE; return S_OK;
        }
        return E_NOTIMPL;
    }

    STDMETHODIMP RegisterForEvent(const GUID *, LONG_PTR) override { return E_NOTIMPL; }
    STDMETHODIMP UnregisterForEvent(const GUID *) override { return E_NOTIMPL; }
    STDMETHODIMP SetAllDefaults() override { return S_OK; }

    STDMETHODIMP SetValue(const GUID *Api, VARIANT *Value) override
    {
        if (!Api || !Value) return E_POINTER;
        auto getU32 = [&]() -> uint32_t {
            if (Value->vt == VT_UI4) return Value->ulVal;
            if (Value->vt == VT_I4) return static_cast<uint32_t>(Value->lVal);
            if (Value->vt == VT_UI8) return static_cast<uint32_t>(Value->ullVal);
            if (Value->vt == VT_BOOL) return Value->boolVal ? 1u : 0u;
            return 0u;
        };

        CritLock lk(m_cs);
        if (IsEqualGUID(*Api, AURORA_CODECAPI_AVEncCommonMeanBitRate)) {
            uint32_t br = getU32();
            if (br > 0u) {
                m_bitrate = br;
                m_bitrateSetViaApi = true;
                if (m_sessOpen)
                    m_pendingBitrate = br;
            }
            return S_OK;
        }
        if (IsEqualGUID(*Api, AURORA_CODECAPI_AVEncCommonMaxBitRate)) {
            m_maxBitrate = getU32();
            return S_OK;
        }
        if (IsEqualGUID(*Api, AURORA_CODECAPI_AVEncCommonRateControlMode)) {
            uint32_t mode = getU32();
            if (mode == eAVEncCommonRateControlMode_CBR)
                m_rcMode = APPLE_AVE_RC_CBR;
            else if (mode == eAVEncCommonRateControlMode_Quality)
                m_rcMode = APPLE_AVE_RC_CQ;
            else
                m_rcMode = APPLE_AVE_RC_VBR;
            return S_OK;
        }
        if (IsEqualGUID(*Api, AURORA_CODECAPI_AVEncCommonQuality)) {
            uint32_t q = getU32();
            m_quality = (q <= 100u) ? q : 100u;
            return S_OK;
        }
        if (IsEqualGUID(*Api, AURORA_CODECAPI_AVEncCommonQualityVsSpeed)) {
            m_prioritizeSpeed = (getU32() < 50u);
            return S_OK;
        }
        if (IsEqualGUID(*Api, AURORA_CODECAPI_AVEncMPVGOPSize)) {
            uint32_t g = getU32();
            if (g > 0u) m_gopSize = g;
            return S_OK;
        }
        if (IsEqualGUID(*Api, AURORA_CODECAPI_AVEncVideoForceKeyFrame)) {
            if (getU32() != 0u)
                m_forceKey = true;
            return S_OK;
        }
        if (IsEqualGUID(*Api, AURORA_CODECAPI_AVEncH264CABACEnable)) {
            m_cabacRequested = (getU32() != 0u);
            return S_OK;
        }
        if (IsEqualGUID(*Api, AURORA_CODECAPI_AVLowLatencyMode) ||
            IsEqualGUID(*Api, AURORA_CODECAPI_AVEncMPVDefaultBPictureCount) ||
            IsEqualGUID(*Api, AURORA_CODECAPI_AVScenarioInfo) ||
            IsEqualGUID(*Api, AURORA_CODECAPI_AVEncVideoEncodeQP) ||
            IsEqualGUID(*Api, AURORA_CODECAPI_AVEncCommonBufferSize)) {
            return S_OK;
        }
        return E_NOTIMPL;
    }

    STDMETHODIMP SetValueWithNotify(const GUID *Api, VARIANT *Value,
                                    GUID **ChangedParam, ULONG *ChangedParamCount) override
    {
        if (ChangedParam) *ChangedParam = nullptr;
        if (ChangedParamCount) *ChangedParamCount = 0;
        return SetValue(Api, Value);
    }

    STDMETHODIMP SetAllDefaultsWithNotify(GUID **ChangedParam, ULONG *ChangedParamCount) override
    {
        if (ChangedParam) *ChangedParam = nullptr;
        if (ChangedParamCount) *ChangedParamCount = 0;
        return S_OK;
    }

    STDMETHODIMP GetAllSettings(IStream *) override { return E_NOTIMPL; }
    STDMETHODIMP SetAllSettings(IStream *) override { return E_NOTIMPL; }
    STDMETHODIMP SetAllSettingsWithNotify(IStream *, GUID **, ULONG *) override { return E_NOTIMPL; }

private:
    bool IsAsyncUnlockedLocked() const
    {
        if (!m_attrs)
            return false;
        UINT32 unlocked = 0;
        return SUCCEEDED(m_attrs->GetUINT32(MF_TRANSFORM_ASYNC_UNLOCK, &unlocked)) && unlocked != 0;
    }

    void QueueSimpleEventLocked(MediaEventType met)
    {
        if (m_eventQueue) {
            m_eventQueue->QueueEventParamVar(met, GUID_NULL, S_OK, nullptr);
        }
    }

    void ClearOutputQueueLocked()
    {
        while (!m_outQueue.empty()) {
            m_outQueue.front()->Release();
            m_outQueue.pop_front();
        }
    }

    void CloseAveHandleOnlyLocked()
    {
        if (m_hDev != INVALID_HANDLE_VALUE) {
            if (m_sessOpen) {
                DWORD br = 0;
                DeviceIoControl(m_hDev, IOCTL_AVE_CLOSE_SESSION, nullptr, 0, nullptr, 0, &br, nullptr);
                m_sessOpen = false;
            }
            CloseHandle(m_hDev);
            m_hDev = INVALID_HANDLE_VALUE;
        }
        memset(&m_sessOut, 0, sizeof(m_sessOut));
        m_userFrames = 0;
    }

    void CloseSessionLocked()
    {
        CloseAveHandleOnlyLocked();
        AgxwWddmVideoClose(&m_wddm);
        m_wddmTried = false;
        m_seqHdr.clear();
    }

    BOOL EncodeFrameLocked(const AVE_ENCODE_FRAME_IN &ein, AVE_ENCODE_FRAME_OUT &eout)
    {
        uint64_t wddmTag = AgxwWddmVideoBegin(&m_wddm, 1500u);
        DWORD br = 0;
        BOOL ok = DeviceIoControl(m_hDev, IOCTL_AVE_ENCODE_FRAME,
                                  const_cast<AVE_ENCODE_FRAME_IN *>(&ein), sizeof(ein),
                                  &eout, sizeof(eout), &br, nullptr);
        if (wddmTag != 0ULL)
            AgxwWddmVideoEnd(&m_wddm, wddmTag);
        return ok;
    }

    HRESULT EnsureSessionLocked()
    {
        if (m_sessOpen)
            return S_OK;
        if (m_width < 128u || m_height < 128u)
            return MF_E_TRANSFORM_TYPE_NOT_SET;

        m_hDev = CreateFileA(APPLE_AVE_USER_PATH, GENERIC_READ | GENERIC_WRITE,
                             FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                             OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (m_hDev == INVALID_HANDLE_VALUE)
            return E_FAIL;

        AVE_OPEN_SESSION_IN oin{};
        oin.Codec = m_codec;
        oin.Width = m_width;
        oin.Height = m_height;
        oin.FpsNum = m_fpsNum;
        oin.FpsDen = m_fpsDen;
        oin.Bitrate = m_bitrate ? m_bitrate : 8000000u;
        oin.MaxBitrate = m_maxBitrate;
        oin.RcMode = m_rcMode;
        oin.Quality = m_quality;
        oin.GopSize = m_gopSize;
        oin.Profile = m_profile;
        oin.PrioritizeSpeed = m_prioritizeSpeed ? 1u : 0u;

        DWORD br = 0;
        memset(&m_sessOut, 0, sizeof(m_sessOut));
        BOOL ok = DeviceIoControl(m_hDev, IOCTL_AVE_OPEN_SESSION,
                                  &oin, sizeof(oin), &m_sessOut, sizeof(m_sessOut), &br, nullptr);
        if (!ok || m_sessOut.Status != 0u || m_sessOut.InputUserVa == 0 || m_sessOut.OutputUserVa == 0) {
            CloseHandle(m_hDev);
            m_hDev = INVALID_HANDLE_VALUE;
            return E_FAIL;
        }

        if (!m_wddmTried) {
            m_wddmTried = true;
            /* Best-effort WDDM Node 2 (Video Encode) tracking; non-fatal if unavailable */
            (void)AgxwWddmVideoInit(&m_wddm, 2u);
        }

        m_sessOpen = true;
        m_userFrames = 0;
        m_forceKey = true;
        return S_OK;
    }

    HRESULT OpenSessionAndProbeHeaderLocked()
    {
        HRESULT hr = EnsureSessionLocked();
        if (FAILED(hr))
            return hr;
        if (!m_seqHdr.empty())
            return S_OK;

        /* Encode 1 neutral gray probe frame (3.7 ms) to harvest exact HW SPS/PPS/VPS for MP4/MKV global header */
        uint8_t *inVa = reinterpret_cast<uint8_t *>(static_cast<uintptr_t>(m_sessOut.InputUserVa));
        uint32_t stride = m_sessOut.Stride;
        memset(inVa, 16, static_cast<size_t>(stride) * m_height);
        memset(inVa + static_cast<size_t>(stride) * m_height, 128,
               static_cast<size_t>(stride) * (m_height / 2u));

        AVE_ENCODE_FRAME_IN ein{};
        ein.Flags = APPLE_AVE_ENC_FORCE_KEY;
        ein.TimeoutMs = 5000u;
        AVE_ENCODE_FRAME_OUT eout{};
        if (EncodeFrameLocked(ein, eout) &&
            eout.Status == 0u && eout.FwStatus == 0u &&
            eout.ParamSetBytes > 0u && eout.ParamSetBytes <= eout.CodedBytes) {
            const uint8_t *outVa = reinterpret_cast<const uint8_t *>(static_cast<uintptr_t>(m_sessOut.OutputUserVa));
            m_seqHdr.assign(outVa, outVa + eout.ParamSetBytes);
            if (m_outType) {
                m_outType->SetBlob(MF_MT_MPEG_SEQUENCE_HEADER,
                                   m_seqHdr.data(), static_cast<UINT32>(m_seqHdr.size()));
            }
        }
        /*
         * Layouts without per-frame FORCE_KEY (e.g. T6031 / 26B123 counted layout)
         * only guarantee an IDR on firmware frame 0. Reopen a clean AVE session
         * (preserving harvested m_seqHdr and WDDM context) so user frame 0 is a
         * genuine hardware IDR keyframe with SPS/PPS/IDR.
         */
        if (m_layoutId != APPLE_AVE_LAYOUT_9003_78_0) {
            CloseAveHandleOnlyLocked();
            hr = EnsureSessionLocked();
            if (FAILED(hr))
                return hr;
        }
        /* Next real caller frame MUST be an IDR keyframe */
        m_forceKey = true;
        return S_OK;
    }

    HRESULT CopySampleToAveInputLocked(IMFSample *pSample)
    {
        IMFMediaBuffer *buf = nullptr;
        DWORD bufCount = 0;
        HRESULT hr = pSample->GetBufferCount(&bufCount);
        if (FAILED(hr) || bufCount == 0)
            return MF_E_INVALID_FORMAT;

        if (bufCount == 1)
            hr = pSample->GetBufferByIndex(0, &buf);
        else
            hr = pSample->ConvertToContiguousBuffer(&buf);
        if (FAILED(hr))
            return hr;

        uint8_t *dstBase = reinterpret_cast<uint8_t *>(static_cast<uintptr_t>(m_sessOut.InputUserVa));
        uint32_t dstStride = m_sessOut.Stride;
        uint8_t *dstY = dstBase;
        uint8_t *dstUV = dstBase + static_cast<size_t>(dstStride) * m_height;

        IMF2DBuffer *buf2d = nullptr;
        BYTE *src = nullptr;
        LONG srcPitch = 0;
        DWORD curLen = 0;
        bool locked2d = false;

        if (SUCCEEDED(buf->QueryInterface(IID_IMF2DBuffer, reinterpret_cast<void **>(&buf2d)))) {
            if (SUCCEEDED(buf2d->Lock2D(&src, &srcPitch))) {
                locked2d = true;
            } else {
                buf2d->Release();
                buf2d = nullptr;
            }
        }

        if (!locked2d) {
            hr = buf->Lock(&src, nullptr, &curLen);
            if (FAILED(hr)) {
                buf->Release();
                return hr;
            }
            srcPitch = static_cast<LONG>(m_inStride ? m_inStride : m_width);
        }

        if (!m_inIsIyuv) {
            /* NV12 -> AVE NV12 (64B-aligned stride) */
            const uint8_t *srcY = src;
            for (uint32_t y = 0; y < m_height; ++y) {
                memcpy(dstY + static_cast<size_t>(y) * dstStride,
                       srcY + static_cast<ptrdiff_t>(y) * srcPitch,
                       m_width);
            }
            const uint8_t *srcUV = src + static_cast<ptrdiff_t>(m_height) * srcPitch;
            for (uint32_t y = 0; y < m_height / 2u; ++y) {
                memcpy(dstUV + static_cast<size_t>(y) * dstStride,
                       srcUV + static_cast<ptrdiff_t>(y) * srcPitch,
                       m_width);
            }
        } else {
            /* IYUV / I420 -> AVE NV12 */
            const uint8_t *srcY = src;
            for (uint32_t y = 0; y < m_height; ++y) {
                memcpy(dstY + static_cast<size_t>(y) * dstStride,
                       srcY + static_cast<ptrdiff_t>(y) * srcPitch,
                       m_width);
            }
            ptrdiff_t uvPitch = srcPitch / 2;
            const uint8_t *srcU = src + static_cast<ptrdiff_t>(m_height) * srcPitch;
            const uint8_t *srcV = srcU + static_cast<ptrdiff_t>(m_height / 2u) * uvPitch;
            for (uint32_t y = 0; y < m_height / 2u; ++y) {
                const uint8_t *uRow = srcU + static_cast<ptrdiff_t>(y) * uvPitch;
                const uint8_t *vRow = srcV + static_cast<ptrdiff_t>(y) * uvPitch;
                uint8_t *dRow = dstUV + static_cast<size_t>(y) * dstStride;
                for (uint32_t x = 0; x < m_width / 2u; ++x) {
                    dRow[2u * x + 0u] = uRow[x];
                    dRow[2u * x + 1u] = vRow[x];
                }
            }
        }

        if (locked2d) {
            buf2d->Unlock2D();
            buf2d->Release();
        } else {
            buf->Unlock();
        }
        buf->Release();
        return S_OK;
    }

    std::atomic<long> m_ref;
    CRITICAL_SECTION m_cs{};
    uint32_t m_codec;

    IMFAttributes *m_attrs = nullptr;
    IMFMediaEventQueue *m_eventQueue = nullptr;
    IMFMediaType *m_inType = nullptr;
    IMFMediaType *m_outType = nullptr;

    HANDLE m_hDev = INVALID_HANDLE_VALUE;
    bool m_sessOpen = false;
    uint32_t m_layoutId = APPLE_AVE_LAYOUT_UNKNOWN;
    AVE_OPEN_SESSION_OUT m_sessOut{};
    AGXW_WDDM_VIDEO_CTX m_wddm{};
    bool m_wddmTried = false;

    uint32_t m_width = 0;
    uint32_t m_height = 0;
    uint32_t m_fpsNum = 30;
    uint32_t m_fpsDen = 1;
    uint32_t m_inStride = 0;
    bool m_inIsIyuv = false;

    uint32_t m_bitrate = 8000000;
    uint32_t m_maxBitrate = 0;
    uint32_t m_pendingBitrate = 0;
    bool m_bitrateSetViaApi = false;
    uint32_t m_rcMode = APPLE_AVE_RC_VBR;
    uint32_t m_quality = 70;
    uint32_t m_gopSize = 120;
    uint32_t m_profile = APPLE_AVE_PROF_AUTO;
    bool m_cabacRequested = false;
    bool m_prioritizeSpeed = false;

    bool m_forceKey = true;
    bool m_needInputPending = false;
    bool m_draining = false;
    bool m_eos = false;
    uint64_t m_userFrames = 0;

    std::vector<uint8_t> m_seqHdr;
    std::deque<IMFSample *> m_outQueue;
};

/* ---------------- COM ClassFactory ---------------- */

class AuroraAveClassFactory final : public IClassFactory {
public:
    explicit AuroraAveClassFactory(uint32_t codec) : m_ref(1), m_codec(codec)
    {
        g_dllRefCount.fetch_add(1, std::memory_order_relaxed);
    }
    ~AuroraAveClassFactory()
    {
        g_dllRefCount.fetch_sub(1, std::memory_order_relaxed);
    }

    STDMETHODIMP QueryInterface(REFIID riid, void **ppv) override
    {
        if (!ppv) return E_POINTER;
        if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, IID_IClassFactory)) {
            *ppv = static_cast<IClassFactory *>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }

    STDMETHODIMP_(ULONG) AddRef() override
    {
        return static_cast<ULONG>(m_ref.fetch_add(1, std::memory_order_relaxed) + 1);
    }

    STDMETHODIMP_(ULONG) Release() override
    {
        long r = m_ref.fetch_sub(1, std::memory_order_acq_rel) - 1;
        if (r == 0) delete this;
        return static_cast<ULONG>(r);
    }

    STDMETHODIMP CreateInstance(IUnknown *pUnkOuter, REFIID riid, void **ppv) override
    {
        if (pUnkOuter) return CLASS_E_NOAGGREGATION;
        if (!ppv) return E_POINTER;
        *ppv = nullptr;

        AuroraAveMft *obj = new (std::nothrow) AuroraAveMft(m_codec);
        if (!obj) return E_OUTOFMEMORY;

        HRESULT hr = obj->Init();
        if (SUCCEEDED(hr))
            hr = obj->QueryInterface(riid, ppv);
        obj->Release();
        return hr;
    }

    STDMETHODIMP LockServer(BOOL fLock) override
    {
        if (fLock) g_dllRefCount.fetch_add(1, std::memory_order_relaxed);
        else g_dllRefCount.fetch_sub(1, std::memory_order_relaxed);
        return S_OK;
    }

private:
    std::atomic<long> m_ref;
    uint32_t m_codec;
};

/* ---------------- Registry & DLL Entry Points ---------------- */

static HRESULT RegisterComClsid(REFCLSID clsid, const wchar_t *name, const wchar_t *dllPath)
{
    wchar_t clsidStr[64]{};
    if (StringFromGUID2(clsid, clsidStr, 64) == 0)
        return E_FAIL;

    wchar_t keyPath[256]{};
    wsprintfW(keyPath, L"SOFTWARE\\Classes\\CLSID\\%s", clsidStr);

    HKEY hKey = nullptr;
    LONG rc = RegCreateKeyExW(HKEY_LOCAL_MACHINE, keyPath, 0, nullptr,
                              REG_OPTION_NON_VOLATILE, KEY_WRITE, nullptr, &hKey, nullptr);
    if (rc != ERROR_SUCCESS)
        return HRESULT_FROM_WIN32(rc);
    RegSetValueExW(hKey, nullptr, 0, REG_SZ,
                   reinterpret_cast<const BYTE *>(name),
                   static_cast<DWORD>((wcslen(name) + 1) * sizeof(wchar_t)));

    HKEY hInproc = nullptr;
    rc = RegCreateKeyExW(hKey, L"InprocServer32", 0, nullptr,
                         REG_OPTION_NON_VOLATILE, KEY_WRITE, nullptr, &hInproc, nullptr);
    RegCloseKey(hKey);
    if (rc != ERROR_SUCCESS)
        return HRESULT_FROM_WIN32(rc);

    RegSetValueExW(hInproc, nullptr, 0, REG_SZ,
                   reinterpret_cast<const BYTE *>(dllPath),
                   static_cast<DWORD>((wcslen(dllPath) + 1) * sizeof(wchar_t)));
    const wchar_t *model = L"Both";
    RegSetValueExW(hInproc, L"ThreadingModel", 0, REG_SZ,
                   reinterpret_cast<const BYTE *>(model),
                   static_cast<DWORD>((wcslen(model) + 1) * sizeof(wchar_t)));
    RegCloseKey(hInproc);
    return S_OK;
}

static void UnregisterComClsid(REFCLSID clsid)
{
    wchar_t clsidStr[64]{};
    if (StringFromGUID2(clsid, clsidStr, 64) == 0)
        return;
    wchar_t keyPath[256]{};
    wsprintfW(keyPath, L"SOFTWARE\\Classes\\CLSID\\%s", clsidStr);
    RegDeleteTreeW(HKEY_LOCAL_MACHINE, keyPath);
}

static HRESULT RegisterOneEncoder(REFCLSID clsid, const wchar_t *name, const wchar_t *hwUrl,
                                  const GUID &outSubtype, const wchar_t *dllPath)
{
    HRESULT hr = RegisterComClsid(clsid, name, dllPath);
    if (FAILED(hr))
        return hr;

    MFT_REGISTER_TYPE_INFO inTypes[2] = {
        { MFMediaType_Video, MFVideoFormat_NV12 },
        { MFMediaType_Video, MFVideoFormat_IYUV },
    };
    MFT_REGISTER_TYPE_INFO outTypes[1] = {
        { MFMediaType_Video, outSubtype },
    };

    IMFAttributes *attrs = nullptr;
    if (SUCCEEDED(MFCreateAttributes(&attrs, 4))) {
        attrs->SetString(MFT_ENUM_HARDWARE_URL_Attribute, hwUrl);
        attrs->SetUINT32(MF_TRANSFORM_ASYNC, TRUE);
    }

    hr = MFTRegister(clsid, MFT_CATEGORY_VIDEO_ENCODER, const_cast<LPWSTR>(name),
                     MFT_ENUM_FLAG_HARDWARE,
                     2, inTypes, 1, outTypes, attrs);
    if (attrs)
        attrs->Release();
    return hr;
}

extern "C" BOOL WINAPI DllMain(HINSTANCE hInst, DWORD reason, LPVOID)
{
    if (reason == DLL_PROCESS_ATTACH) {
        g_hModule = hInst;
        DisableThreadLibraryCalls(hInst);
    }
    return TRUE;
}

extern "C" HRESULT WINAPI DllCanUnloadNow()
{
    return (g_dllRefCount.load(std::memory_order_acquire) == 0) ? S_OK : S_FALSE;
}

extern "C" HRESULT WINAPI DllGetClassObject(REFCLSID rclsid, REFIID riid, LPVOID *ppv)
{
    if (!ppv) return E_POINTER;
    *ppv = nullptr;

    uint32_t codec = 0;
    if (IsEqualCLSID(rclsid, CLSID_AuroraAveH264Encoder))
        codec = APPLE_AVE_CODEC_H264;
    else if (IsEqualCLSID(rclsid, CLSID_AuroraAveHevcEncoder))
        codec = APPLE_AVE_CODEC_HEVC;
    else
        return CLASS_E_CLASSNOTAVAILABLE;

    AuroraAveClassFactory *f = new (std::nothrow) AuroraAveClassFactory(codec);
    if (!f) return E_OUTOFMEMORY;
    HRESULT hr = f->QueryInterface(riid, ppv);
    f->Release();
    return hr;
}

extern "C" HRESULT WINAPI DllRegisterServer()
{
    wchar_t dllPath[MAX_PATH]{};
    if (GetModuleFileNameW(g_hModule, dllPath, MAX_PATH) == 0)
        return HRESULT_FROM_WIN32(GetLastError());

    /* Ensure global MF Hardware Encoder policy is enabled */
    HKEY hPolicy = nullptr;
    if (RegCreateKeyExW(HKEY_LOCAL_MACHINE,
                        L"SOFTWARE\\Microsoft\\Windows Media Foundation\\HardwareMFT",
                        0, nullptr, REG_OPTION_NON_VOLATILE, KEY_WRITE, nullptr, &hPolicy, nullptr) == ERROR_SUCCESS) {
        DWORD one = 1;
        RegSetValueExW(hPolicy, L"EnableEncoders", 0, REG_DWORD,
                       reinterpret_cast<const BYTE *>(&one), sizeof(one));
        RegCloseKey(hPolicy);
    }

    HRESULT hr = RegisterOneEncoder(CLSID_AuroraAveH264Encoder,
                                    L"Apple Silicon Hardware H.264 Encoder",
                                    L"AuroraAppleAveH264",
                                    MFVideoFormat_H264, dllPath);
    if (FAILED(hr))
        return hr;

    hr = RegisterOneEncoder(CLSID_AuroraAveHevcEncoder,
                            L"Apple Silicon Hardware HEVC Encoder",
                            L"AuroraAppleAveHevc",
                            AURORA_MFVideoFormat_HEVC, dllPath);
    return hr;
}

extern "C" HRESULT WINAPI DllUnregisterServer()
{
    MFTUnregister(CLSID_AuroraAveH264Encoder);
    MFTUnregister(CLSID_AuroraAveHevcEncoder);
    UnregisterComClsid(CLSID_AuroraAveH264Encoder);
    UnregisterComClsid(CLSID_AuroraAveHevcEncoder);
    return S_OK;
}
