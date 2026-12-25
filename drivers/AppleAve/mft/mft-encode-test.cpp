/* SPDX-License-Identifier: MIT */
/*
 * mft-encode-test.cpp - ARM64 E2E verification tool for AuroraVideoEncMft.dll
 * and WDDM Task Manager GPU Engine Video Decode (Node 1) / Video Encode (Node 2).
 *
 * Verifies:
 *   1. Media Foundation hardware encoder enumeration (MFTEnumEx) & activation
 *      of CLSID_AuroraAveH264Encoder (or --hevc for CLSID_AuroraAveHevcEncoder).
 *   2. Encoding 30 NV12 frames (1280x720 by default) through the Async MFT
 *      event loop (METransformNeedInput / METransformHaveOutput / Drain).
 *   3. Valid Annex-B H.264 NAL units (00 00 00 01 67/68/65/...) on every frame.
 *   4. WDDM adapter node metadata (Node 0 3D, Node 1 VideoDecode, Node 2
 *      VideoEncode), D3DKMTQueryStatistics running-time & packet deltas, and
 *      PDH GPU Engine counter instance discovery.
 */

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <initguid.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mftransform.h>
#include <mferror.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "../AveWddmUtil.h"

/* CLSID_AuroraAveH264Encoder: {A5E81420-4832-4634-8001-4155524F5241} */
DEFINE_GUID(TEST_CLSID_AuroraAveH264Encoder,
    0xa5e81420, 0x4832, 0x4634, 0x80, 0x01, 0x41, 0x55, 0x52, 0x4f, 0x52, 0x41);

/* CLSID_AuroraAveHevcEncoder: {A5E81420-4845-5643-8002-4155524F5241} */
DEFINE_GUID(TEST_CLSID_AuroraAveHevcEncoder,
    0xa5e81420, 0x4845, 0x5643, 0x80, 0x02, 0x41, 0x55, 0x52, 0x4f, 0x52, 0x41);

DEFINE_GUID(TEST_MFVideoFormat_HEVC,
    0x43564548, 0x0000, 0x0010, 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71);

DEFINE_GUID(TEST_MFSampleExtension_CleanPoint,
    0x9cdf01d8, 0xa0f0, 0x43ba, 0xb0, 0x77, 0xea, 0xa0, 0x6c, 0xbd, 0x72, 0x8a);

typedef HRESULT (WINAPI *PFN_DllGetClassObject)(REFCLSID, REFIID, LPVOID *);

/* ---------------- Optional PDH GPU Engine Counter Discovery --------------- */

typedef LONG (WINAPI *PFN_PdhEnumObjectItemsA)(
    LPCSTR szDataSource, LPCSTR szMachineName, LPCSTR szObjectName,
    LPSTR mszCounterList, LPDWORD pcchCounterListLength,
    LPSTR mszInstanceList, LPDWORD pcchInstanceListLength,
    DWORD dwDetailLevel, DWORD dwFlags);

static void ProbePdhGpuEngineInstances()
{
    HMODULE pdh = LoadLibraryA("pdh.dll");
    if (!pdh) {
        printf("PDH_GPU_ENGINE: pdh.dll unavailable (non-fatal)\n");
        return;
    }
    auto fnEnum = reinterpret_cast<PFN_PdhEnumObjectItemsA>(
        reinterpret_cast<void *>(GetProcAddress(pdh, "PdhEnumObjectItemsA")));
    if (!fnEnum) {
        FreeLibrary(pdh);
        printf("PDH_GPU_ENGINE: PdhEnumObjectItemsA unavailable (non-fatal)\n");
        return;
    }

    DWORD cLen = 0, iLen = 0;
    const DWORD PERF_DETAIL_WIZARD_VAL = 400u;
    LONG st = fnEnum(nullptr, nullptr, "GPU Engine", nullptr, &cLen, nullptr, &iLen,
                     PERF_DETAIL_WIZARD_VAL, 0);
    if (iLen == 0) {
        printf("PDH_GPU_ENGINE: no instances returned (st=0x%08lx)\n", (unsigned long)st);
        FreeLibrary(pdh);
        return;
    }

    std::vector<char> counters(cLen + 2u, 0);
    std::vector<char> instances(iLen + 2u, 0);
    st = fnEnum(nullptr, nullptr, "GPU Engine",
                counters.data(), &cLen, instances.data(), &iLen,
                PERF_DETAIL_WIZARD_VAL, 0);
    if (st != 0) {
        printf("PDH_GPU_ENGINE: PdhEnumObjectItemsA failed st=0x%08lx\n", (unsigned long)st);
        FreeLibrary(pdh);
        return;
    }

    uint32_t total = 0, n3d = 0, nDec = 0, nEnc = 0;
    for (const char *p = instances.data(); *p; p += strlen(p) + 1) {
        total++;
        if (strstr(p, "engtype_3D")) n3d++;
        if (strstr(p, "engtype_VideoDecode") || strstr(p, "engtype_Video Decode")) nDec++;
        if (strstr(p, "engtype_VideoEncode") || strstr(p, "engtype_Video Encode")) nEnc++;
    }
    printf("PDH_GPU_ENGINE: total_instances=%u 3d=%u video_decode=%u video_encode=%u\n",
           total, n3d, nDec, nEnc);
    FreeLibrary(pdh);
}

/* ---------------- Synthetic Moving NV12 Pattern --------------------------- */

static void FillNv12Frame(uint8_t *buf, uint32_t w, uint32_t h, uint32_t f)
{
    uint8_t *yPlane = buf;
    uint8_t *uvPlane = buf + static_cast<size_t>(w) * h;
    uint32_t boxW = (w > 160u) ? 160u : (w / 4u);
    uint32_t boxH = (h > 160u) ? 160u : (h / 4u);
    uint32_t spanX = (w > boxW) ? (w - boxW) : 1u;
    uint32_t spanY = (h > boxH) ? (h - boxH) : 1u;
    uint32_t boxX = (f * 20u) % spanX;
    uint32_t boxY = (f * 14u) % spanY;

    for (uint32_t y = 0; y < h; ++y) {
        uint8_t *row = yPlane + static_cast<size_t>(y) * w;
        for (uint32_t x = 0; x < w; ++x) {
            uint8_t v = static_cast<uint8_t>(16u + (((x + f * 5u) ^ (y + f * 3u)) & 0x7fu));
            if (x >= boxX && x < boxX + boxW && y >= boxY && y < boxY + boxH)
                v = 235u;
            row[x] = v;
        }
    }
    for (uint32_t y = 0; y < h / 2u; ++y) {
        uint8_t *row = uvPlane + static_cast<size_t>(y) * w;
        for (uint32_t x = 0; x < w; x += 2u) {
            row[x + 0u] = static_cast<uint8_t>(64u + ((x / 8u + f * 3u) & 0x7fu));
            row[x + 1u] = static_cast<uint8_t>(64u + ((y / 4u + f * 5u) & 0x7fu));
        }
    }
}

/* ---------------- Annex-B NAL Scanner ------------------------------------- */

struct NalScanResult {
    bool     startsWithStartCode = false;
    uint32_t nalCount = 0;
    uint32_t spsCount = 0;
    uint32_t ppsCount = 0;
    uint32_t vpsCount = 0;
    uint32_t idrCount = 0;
    uint32_t sliceCount = 0;
    std::vector<uint8_t> nalTypes;
};

static NalScanResult ScanAnnexBNals(const uint8_t *data, size_t len, bool isHevc)
{
    NalScanResult r;
    if (len >= 4u && data[0] == 0u && data[1] == 0u && data[2] == 0u && data[3] == 1u)
        r.startsWithStartCode = true;
    else if (len >= 3u && data[0] == 0u && data[1] == 0u && data[2] == 1u)
        r.startsWithStartCode = true;

    size_t i = 0;
    while (i + 3u < len) {
        size_t scLen = 0;
        if (i + 4u < len && data[i] == 0u && data[i + 1u] == 0u &&
            data[i + 2u] == 0u && data[i + 3u] == 1u) {
            scLen = 4u;
        } else if (data[i] == 0u && data[i + 1u] == 0u && data[i + 2u] == 1u) {
            scLen = 3u;
        }
        if (scLen == 0) {
            ++i;
            continue;
        }
        size_t hdrPos = i + scLen;
        if (hdrPos >= len)
            break;
        uint8_t hdr = data[hdrPos];
        uint8_t nalType = isHevc ? static_cast<uint8_t>((hdr >> 1) & 0x3fu)
                                 : static_cast<uint8_t>(hdr & 0x1fu);
        r.nalCount++;
        if (r.nalTypes.size() < 12u)
            r.nalTypes.push_back(nalType);
        if (!isHevc) {
            if (nalType == 7u) r.spsCount++;
            else if (nalType == 8u) r.ppsCount++;
            else if (nalType == 5u) r.idrCount++;
            else if (nalType == 1u) r.sliceCount++;
        } else {
            if (nalType == 32u) r.vpsCount++;
            else if (nalType == 33u) r.spsCount++;
            else if (nalType == 34u) r.ppsCount++;
            else if (nalType == 19u || nalType == 20u || nalType == 21u) r.idrCount++;
            else if (nalType <= 9u) r.sliceCount++;
        }
        i = hdrPos + 1u;
    }
    return r;
}

static void CheckMftRegistration(const GUID &sub, bool isHevc)
{
    MFT_REGISTER_TYPE_INFO outInfo = { MFMediaType_Video, sub };
    IMFActivate **acts = nullptr;
    UINT32 count = 0;
    HRESULT hr = MFTEnumEx(MFT_CATEGORY_VIDEO_ENCODER,
                           MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_SORTANDFILTER,
                           nullptr, &outInfo, &acts, &count);
    printf("MFT_ENUM(%s_HW): hr=0x%08lx count=%u\n",
           isHevc ? "HEVC" : "H264", (unsigned long)hr, count);
    if (SUCCEEDED(hr) && acts) {
        for (UINT32 i = 0; i < count; ++i) {
            wchar_t name[256] = {};
            acts[i]->GetString(MFT_FRIENDLY_NAME_Attribute, name, 256, nullptr);
            UINT32 flags = 0;
            acts[i]->GetUINT32(MF_TRANSFORM_FLAGS_Attribute, &flags);
            printf("  [%u] '%ls' flags=0x%x\n", i, name, flags);
            acts[i]->Release();
        }
        CoTaskMemFree(acts);
    }
}

static HRESULT CreateEncoderMft(const CLSID &clsid, const char *dllPath,
                                IMFTransform **outMft, HMODULE *outDll)
{
    *outMft = nullptr;
    *outDll = nullptr;

    HRESULT hr = CoCreateInstance(clsid, nullptr, CLSCTX_INPROC_SERVER,
                                  IID_IMFTransform, reinterpret_cast<void **>(outMft));
    if (SUCCEEDED(hr)) {
        printf("MFT_CREATE: CoCreateInstance succeeded (registered COM server)\n");
        return S_OK;
    }
    printf("MFT_CREATE: CoCreateInstance hr=0x%08lx\n", (unsigned long)hr);

    if (!dllPath)
        return hr;

    HMODULE hDll = LoadLibraryA(dllPath);
    if (!hDll) {
        printf("MFT_CREATE: LoadLibrary(%s) failed gle=%lu\n", dllPath, (unsigned long)GetLastError());
        return hr;
    }
    auto fnGetClass = reinterpret_cast<PFN_DllGetClassObject>(
        reinterpret_cast<void *>(GetProcAddress(hDll, "DllGetClassObject")));
    if (!fnGetClass) {
        FreeLibrary(hDll);
        return E_FAIL;
    }
    IClassFactory *cf = nullptr;
    hr = fnGetClass(clsid, IID_IClassFactory, reinterpret_cast<void **>(&cf));
    if (SUCCEEDED(hr) && cf) {
        hr = cf->CreateInstance(nullptr, IID_IMFTransform, reinterpret_cast<void **>(outMft));
        cf->Release();
    }
    if (SUCCEEDED(hr)) {
        *outDll = hDll;
        printf("MFT_CREATE: direct DllGetClassObject(%s) succeeded\n", dllPath);
    } else {
        FreeLibrary(hDll);
    }
    return hr;
}

int main(int argc, char **argv)
{
    bool isHevc = false;
    bool requireWddm = false;
    uint32_t width = 1280u;
    uint32_t height = 720u;
    uint32_t fps = 30u;
    uint32_t bitrate = 4000000u;
    uint32_t targetFrames = 30u;
    const char *outPath = nullptr;
    const char *dllPath = nullptr;

    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--hevc") == 0) isHevc = true;
        else if (strcmp(argv[i], "--h264") == 0) isHevc = false;
        else if (strcmp(argv[i], "--require-wddm") == 0) requireWddm = true;
        else if (strcmp(argv[i], "--frames") == 0 && i + 1 < argc) targetFrames = (uint32_t)atoi(argv[++i]);
        else if (strcmp(argv[i], "--width") == 0 && i + 1 < argc) width = (uint32_t)atoi(argv[++i]);
        else if (strcmp(argv[i], "--height") == 0 && i + 1 < argc) height = (uint32_t)atoi(argv[++i]);
        else if (strcmp(argv[i], "--fps") == 0 && i + 1 < argc) fps = (uint32_t)atoi(argv[++i]);
        else if (strcmp(argv[i], "--bitrate") == 0 && i + 1 < argc) bitrate = (uint32_t)atoi(argv[++i]);
        else if (strcmp(argv[i], "--out") == 0 && i + 1 < argc) outPath = argv[++i];
        else if (strcmp(argv[i], "--dll") == 0 && i + 1 < argc) dllPath = argv[++i];
    }
    if (targetFrames == 0u) targetFrames = 30u;

    /* ---------------- WDDM Before Snapshot -------------------------------- */
    AGXW_WDDM_VIDEO_CTX wddm{};
    uint32_t nodeCount = 0;
    bool haveWddm = (AgxwWddmOpenAdapterOnly(&wddm) != 0);
    AGXW_WDDM_NODE_STATS beforeStats[4]{};
    bool haveNodeBefore[4]{};
    uint32_t nodeEngineType[4]{};

    if (haveWddm) {
        (void)AgxwWddmQueryAdapterNodeCount(&wddm, &nodeCount);
        printf("WDDM_ADAPTER: agxw=%u luid=%08lx:%08lx node_count=%u\n",
               wddm.isAgxwAdapter,
               (unsigned long)(uint32_t)wddm.adapterLuid.HighPart,
               (unsigned long)(uint32_t)wddm.adapterLuid.LowPart,
               nodeCount);
        uint32_t limit = (nodeCount > 4u) ? 4u : nodeCount;
        for (uint32_t n = 0; n < limit; ++n) {
            WCHAR name[32]{};
            uint32_t et = 0;
            if (AgxwWddmQueryNodeMetadata(&wddm, n, &et, name)) {
                nodeEngineType[n] = et;
                printf("  WDDM_NODE[%u]: engine=%u(%s) name='%ls'\n",
                       n, et, AgxwWddmEngineTypeName(et), name);
            } else {
                printf("  WDDM_NODE[%u]: metadata unavailable\n", n);
            }
            haveNodeBefore[n] = (AgxwWddmQueryNodeStats(&wddm, n, &beforeStats[n]) != 0);
        }
    } else {
        printf("WDDM_ADAPTER: unavailable (non-fatal; stage=%s st=0x%08lx)\n",
               wddm.initFailStage ? wddm.initFailStage : "none",
               (unsigned long)(uint32_t)wddm.lastInitStatus);
    }

    ProbePdhGpuEngineInstances();

    /* ---------------- Media Foundation MFT Encode E2E --------------------- */
    HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (FAILED(hr)) {
        fprintf(stderr, "FAIL: CoInitializeEx hr=0x%08lx\n", (unsigned long)hr);
        AgxwWddmVideoClose(&wddm);
        return 1;
    }
    hr = MFStartup(MF_VERSION, MFSTARTUP_NOSOCKET);
    if (FAILED(hr)) {
        fprintf(stderr, "FAIL: MFStartup hr=0x%08lx\n", (unsigned long)hr);
        CoUninitialize();
        AgxwWddmVideoClose(&wddm);
        return 1;
    }

    const GUID &outSubtype = isHevc ? TEST_MFVideoFormat_HEVC : MFVideoFormat_H264;
    const CLSID &clsid = isHevc ? TEST_CLSID_AuroraAveHevcEncoder : TEST_CLSID_AuroraAveH264Encoder;

    CheckMftRegistration(outSubtype, isHevc);

    IMFTransform *mft = nullptr;
    HMODULE loadedDll = nullptr;
    hr = CreateEncoderMft(clsid, dllPath, &mft, &loadedDll);
    if (FAILED(hr) || !mft) {
        fprintf(stderr, "FAIL: could not instantiate Aurora AVE MFT (hr=0x%08lx)\n", (unsigned long)hr);
        MFShutdown();
        CoUninitialize();
        AgxwWddmVideoClose(&wddm);
        return 2;
    }

    int rc = 0;
    IMFMediaEventGenerator *evGen = nullptr;
    IMFAttributes *attrs = nullptr;
    IMFMediaType *outType = nullptr;
    IMFMediaType *inType = nullptr;
    FILE *fp = nullptr;

    do {
        hr = mft->GetAttributes(&attrs);
        if (FAILED(hr) || !attrs) {
            fprintf(stderr, "FAIL: GetAttributes hr=0x%08lx\n", (unsigned long)hr);
            rc = 3;
            break;
        }
        UINT32 isAsync = 0;
        attrs->GetUINT32(MF_TRANSFORM_ASYNC, &isAsync);
        hr = attrs->SetUINT32(MF_TRANSFORM_ASYNC_UNLOCK, TRUE);
        if (FAILED(hr)) {
            fprintf(stderr, "FAIL: SetUINT32(MF_TRANSFORM_ASYNC_UNLOCK) hr=0x%08lx\n", (unsigned long)hr);
            rc = 3;
            break;
        }
        printf("MFT_ATTRS: async=%u unlocked=1\n", isAsync);

        hr = mft->QueryInterface(IID_IMFMediaEventGenerator, reinterpret_cast<void **>(&evGen));
        if (FAILED(hr) || !evGen) {
            fprintf(stderr, "FAIL: QI(IMFMediaEventGenerator) hr=0x%08lx\n", (unsigned long)hr);
            rc = 3;
            break;
        }

        hr = MFCreateMediaType(&outType);
        if (FAILED(hr)) { rc = 4; break; }
        outType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        outType->SetGUID(MF_MT_SUBTYPE, outSubtype);
        MFSetAttributeSize(outType, MF_MT_FRAME_SIZE, width, height);
        MFSetAttributeRatio(outType, MF_MT_FRAME_RATE, fps, 1u);
        MFSetAttributeRatio(outType, MF_MT_PIXEL_ASPECT_RATIO, 1u, 1u);
        outType->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        outType->SetUINT32(MF_MT_AVG_BITRATE, bitrate);
        hr = mft->SetOutputType(0, outType, 0);
        if (FAILED(hr)) {
            fprintf(stderr, "FAIL: SetOutputType(%ux%u@%u) hr=0x%08lx\n",
                    width, height, fps, (unsigned long)hr);
            rc = 4;
            break;
        }

        hr = MFCreateMediaType(&inType);
        if (FAILED(hr)) { rc = 4; break; }
        inType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        inType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
        MFSetAttributeSize(inType, MF_MT_FRAME_SIZE, width, height);
        MFSetAttributeRatio(inType, MF_MT_FRAME_RATE, fps, 1u);
        MFSetAttributeRatio(inType, MF_MT_PIXEL_ASPECT_RATIO, 1u, 1u);
        inType->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        inType->SetUINT32(MF_MT_DEFAULT_STRIDE, width);
        inType->SetUINT32(MF_MT_SAMPLE_SIZE, width * height * 3u / 2u);
        hr = mft->SetInputType(0, inType, 0);
        if (FAILED(hr)) {
            fprintf(stderr, "FAIL: SetInputType(NV12 %ux%u) hr=0x%08lx\n",
                    width, height, (unsigned long)hr);
            rc = 4;
            break;
        }

        /* Inspect harvested sequence header blob on current output type */
        IMFMediaType *curOut = nullptr;
        UINT32 seqHdrLen = 0;
        if (SUCCEEDED(mft->GetOutputCurrentType(0, &curOut)) && curOut) {
            (void)curOut->GetBlobSize(MF_MT_MPEG_SEQUENCE_HEADER, &seqHdrLen);
            curOut->Release();
        }
        printf("MFT_TYPES_OK: %s %ux%u@%ufps bitrate=%u seq_hdr_blob=%uB\n",
               isHevc ? "HEVC" : "H264", width, height, fps, bitrate, seqHdrLen);

        if (outPath) {
            fp = fopen(outPath, "wb");
            if (!fp) {
                fprintf(stderr, "FAIL: fopen(%s)\n", outPath);
                rc = 5;
                break;
            }
        }

        hr = mft->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
        if (FAILED(hr)) {
            fprintf(stderr, "FAIL: BEGIN_STREAMING hr=0x%08lx\n", (unsigned long)hr);
            rc = 5;
            break;
        }
        hr = mft->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
        if (FAILED(hr)) {
            fprintf(stderr, "FAIL: START_OF_STREAM hr=0x%08lx\n", (unsigned long)hr);
            rc = 5;
            break;
        }

        const size_t nv12Bytes = static_cast<size_t>(width) * height * 3u / 2u;
        const LONGLONG frameDur = static_cast<LONGLONG>(10000000ULL / fps);
        uint32_t sentFrames = 0;
        uint32_t recvFrames = 0;
        bool drainSent = false;
        uint64_t totalBytes = 0;
        uint32_t totalSps = 0, totalPps = 0, totalVps = 0, totalIdr = 0, totalSlices = 0;
        uint32_t badStartCodes = 0;

        LARGE_INTEGER qpf, t0, t1;
        QueryPerformanceFrequency(&qpf);
        QueryPerformanceCounter(&t0);

        while (true) {
            IMFMediaEvent *ev = nullptr;
            hr = evGen->GetEvent(0, &ev);
            if (FAILED(hr) || !ev) {
                fprintf(stderr, "FAIL: GetEvent hr=0x%08lx\n", (unsigned long)hr);
                rc = 6;
                break;
            }
            MediaEventType met = MEUnknown;
            ev->GetType(&met);
            ev->Release();

            if (met == METransformNeedInput) {
                if (sentFrames < targetFrames) {
                    IMFSample *inSample = nullptr;
                    IMFMediaBuffer *inBuf = nullptr;
                    hr = MFCreateSample(&inSample);
                    if (SUCCEEDED(hr))
                        hr = MFCreateMemoryBuffer(static_cast<DWORD>(nv12Bytes), &inBuf);
                    if (FAILED(hr)) {
                        if (inBuf) inBuf->Release();
                        if (inSample) inSample->Release();
                        fprintf(stderr, "FAIL: alloc input sample hr=0x%08lx\n", (unsigned long)hr);
                        rc = 6;
                        break;
                    }
                    BYTE *p = nullptr;
                    hr = inBuf->Lock(&p, nullptr, nullptr);
                    if (SUCCEEDED(hr)) {
                        FillNv12Frame(p, width, height, sentFrames);
                        inBuf->Unlock();
                        inBuf->SetCurrentLength(static_cast<DWORD>(nv12Bytes));
                        inSample->AddBuffer(inBuf);
                        inSample->SetSampleTime(static_cast<LONGLONG>(sentFrames) * frameDur);
                        inSample->SetSampleDuration(frameDur);
                        hr = mft->ProcessInput(0, inSample, 0);
                    }
                    inBuf->Release();
                    inSample->Release();
                    if (FAILED(hr)) {
                        fprintf(stderr, "FAIL: ProcessInput[%u] hr=0x%08lx\n", sentFrames, (unsigned long)hr);
                        rc = 6;
                        break;
                    }
                    sentFrames++;
                } else if (!drainSent) {
                    drainSent = true;
                    (void)mft->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
                    hr = mft->ProcessMessage(MFT_MESSAGE_COMMAND_DRAIN, 0);
                    if (FAILED(hr)) {
                        fprintf(stderr, "FAIL: COMMAND_DRAIN hr=0x%08lx\n", (unsigned long)hr);
                        rc = 6;
                        break;
                    }
                }
            } else if (met == METransformHaveOutput) {
                MFT_OUTPUT_DATA_BUFFER odb{};
                odb.dwStreamID = 0;
                odb.pSample = nullptr;
                DWORD outStatus = 0;
                hr = mft->ProcessOutput(0, 1, &odb, &outStatus);
                if (odb.pEvents)
                    odb.pEvents->Release();
                if (FAILED(hr) || !odb.pSample) {
                    fprintf(stderr, "FAIL: ProcessOutput[%u] hr=0x%08lx\n", recvFrames, (unsigned long)hr);
                    rc = 7;
                    break;
                }
                UINT32 cleanPoint = 0;
                (void)odb.pSample->GetUINT32(TEST_MFSampleExtension_CleanPoint, &cleanPoint);

                IMFMediaBuffer *cbuf = nullptr;
                hr = odb.pSample->ConvertToContiguousBuffer(&cbuf);
                if (SUCCEEDED(hr) && cbuf) {
                    BYTE *data = nullptr;
                    DWORD curLen = 0;
                    if (SUCCEEDED(cbuf->Lock(&data, nullptr, &curLen)) && data && curLen > 0) {
                        NalScanResult scan = ScanAnnexBNals(data, curLen, isHevc);
                        if (!scan.startsWithStartCode || scan.nalCount == 0u)
                            badStartCodes++;
                        totalSps += scan.spsCount;
                        totalPps += scan.ppsCount;
                        totalVps += scan.vpsCount;
                        totalIdr += scan.idrCount;
                        totalSlices += scan.sliceCount;
                        totalBytes += curLen;

                        if (fp)
                            fwrite(data, 1, curLen, fp);

                        if (recvFrames < 3u || recvFrames == targetFrames - 1u) {
                            printf("  sample[%u]: bytes=%lu key=%u annexb=%u nals=%u [",
                                   recvFrames, (unsigned long)curLen, cleanPoint ? 1u : 0u,
                                   scan.startsWithStartCode ? 1u : 0u, scan.nalCount);
                            for (size_t k = 0; k < scan.nalTypes.size(); ++k) {
                                printf("%s%u", k ? "," : "", scan.nalTypes[k]);
                            }
                            printf("] head=%02x%02x%02x%02x%02x%02x\n",
                                   curLen > 0 ? data[0] : 0, curLen > 1 ? data[1] : 0,
                                   curLen > 2 ? data[2] : 0, curLen > 3 ? data[3] : 0,
                                   curLen > 4 ? data[4] : 0, curLen > 5 ? data[5] : 0);
                        }
                        cbuf->Unlock();
                    } else {
                        badStartCodes++;
                    }
                    cbuf->Release();
                } else {
                    badStartCodes++;
                }
                odb.pSample->Release();
                recvFrames++;
            } else if (met == METransformDrainComplete) {
                break;
            }
        }

        QueryPerformanceCounter(&t1);
        (void)mft->ProcessMessage(MFT_MESSAGE_NOTIFY_END_STREAMING, 0);

        double wallMs = static_cast<double>(t1.QuadPart - t0.QuadPart) * 1000.0 / static_cast<double>(qpf.QuadPart);
        double fpsAchieved = (wallMs > 0.0) ? (static_cast<double>(recvFrames) * 1000.0 / wallMs) : 0.0;

        if (rc == 0) {
            bool nalOk = (recvFrames == targetFrames) && (badStartCodes == 0u) &&
                         (totalSps > 0u) && (totalPps > 0u) && (totalIdr > 0u) &&
                         (!isHevc || totalVps > 0u);
            printf("MFT_SUMMARY: codec=%s frames=%u/%u bytes=%llu wall_ms=%.2f fps=%.1f "
                   "sps=%u pps=%u vps=%u idr=%u slices=%u bad_annexb=%u\n",
                   isHevc ? "HEVC" : "H264", recvFrames, targetFrames,
                   (unsigned long long)totalBytes, wallMs, fpsAchieved,
                   totalSps, totalPps, totalVps, totalIdr, totalSlices, badStartCodes);
            if (nalOk) {
                printf("MFT_ENCODE_PASS: %u valid Annex-B %s frames encoded via AuroraVideoEncMft!\n",
                       recvFrames, isHevc ? "HEVC" : "H.264");
            } else {
                fprintf(stderr, "MFT_ENCODE_FAIL: invalid Annex-B or missing SPS/PPS/IDR\n");
                rc = 8;
            }
        }
    } while (false);

    if (fp) fclose(fp);
    if (inType) inType->Release();
    if (outType) outType->Release();
    if (evGen) evGen->Release();
    if (attrs) attrs->Release();
    mft->Release();
    MFShutdown();
    CoUninitialize();
    if (loadedDll) FreeLibrary(loadedDll);

    /* ---------------- WDDM After Snapshot & Verification ------------------ */
    if (haveWddm) {
        uint32_t limit = (nodeCount > 4u) ? 4u : nodeCount;
        int64_t node2Delta = 0;
        int64_t node1Total = 0;
        for (uint32_t n = 0; n < limit; ++n) {
            AGXW_WDDM_NODE_STATS after{};
            bool haveAfter = (AgxwWddmQueryNodeStats(&wddm, n, &after) != 0);
            int64_t dRun = (haveNodeBefore[n] && haveAfter)
                ? (after.globalRunningTime - beforeStats[n].globalRunningTime) : 0;
            int64_t dSys = (haveNodeBefore[n] && haveAfter)
                ? (after.systemRunningTime - beforeStats[n].systemRunningTime) : 0;
            uint32_t dCs = (haveNodeBefore[n] && haveAfter)
                ? (after.globalContextSwitch - beforeStats[n].globalContextSwitch) : 0u;
            uint64_t dSub = (haveNodeBefore[n] && haveAfter)
                ? (after.globalPacketsSubmitted - beforeStats[n].globalPacketsSubmitted) : 0ULL;
            uint64_t dCmp = (haveNodeBefore[n] && haveAfter)
                ? (after.globalPacketsCompleted - beforeStats[n].globalPacketsCompleted) : 0ULL;
            if (n == 1u) node1Total = after.globalRunningTime;
            if (n == 2u) node2Delta = dRun;

            printf("WDDM_NODE[%u]_STATS(%s): total_running_100ns=%lld delta_running_100ns=%lld (%.3fms) "
                   "sys_delta_100ns=%lld ctx_sw_delta=%u pkts_delta=%llu/%llu\n",
                   n, AgxwWddmEngineTypeName(nodeEngineType[n]),
                   (long long)after.globalRunningTime, (long long)dRun,
                   static_cast<double>(dRun) / 10000.0,
                   (long long)dSys, dCs,
                   (unsigned long long)dSub, (unsigned long long)dCmp);
        }

        bool nodesExposed = (nodeCount >= 3u) &&
                            (nodeEngineType[1] == AGXW_DXGK_ENGINE_VIDEO_DECODE) &&
                            (nodeEngineType[2] == AGXW_DXGK_ENGINE_VIDEO_ENCODE);
        if (nodesExposed && node2Delta > 0) {
            printf("WDDM_VIDEO_UTIL_PASS: Node1(VideoDecode) total_100ns=%lld, "
                   "Node2(VideoEncode) delta_100ns=%lld (%.3fms)\n",
                   (long long)node1Total, (long long)node2Delta,
                   static_cast<double>(node2Delta) / 10000.0);
        } else {
            printf("WDDM_VIDEO_UTIL_INFO: nodes=%u node1_type=%u node2_type=%u node2_delta_100ns=%lld\n",
                   nodeCount, nodeEngineType[1], nodeEngineType[2], (long long)node2Delta);
            if (requireWddm && rc == 0) {
                fprintf(stderr, "FAIL: --require-wddm set but Node 1/2 metadata or Node 2 running time delta == 0\n");
                rc = 9;
            }
        }
    } else if (requireWddm && rc == 0) {
        fprintf(stderr, "FAIL: --require-wddm set but WDDM adapter unavailable\n");
        rc = 9;
    }

    AgxwWddmVideoClose(&wddm);
    return rc;
}
