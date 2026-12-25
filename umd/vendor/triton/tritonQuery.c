/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * Queries, predication, format / multisample / counter / direct-flip
 * checks, D3D11.1 Discard/ClearView, WDDM 1.3 markers, WDDM 2.0 Query
 * with ContextType.
 *
 * D3D10DDI_QUERY enum values match D3D11_QUERY 1:1 for everything we
 * expose: EVENT=0, OCCLUSION=1, TIMESTAMP=2, TIMESTAMP_DISJOINT=3,
 * PIPELINE_STATISTICS=4, OCCLUSION_PREDICATE=5, SO_STATISTICS=6,
 * SO_OVERFLOW_PREDICATE=7.
 */

#include "triton.h"
#include "triton_log.h"
#include "tritonFirstDraw.h"

static D3D11_QUERY tritonQueryDdiToD3D11(D3D10DDI_QUERY q)
{
    switch (q) {
    case D3D10DDI_QUERY_EVENT:                          return D3D11_QUERY_EVENT;
    case D3D10DDI_QUERY_OCCLUSION:                      return D3D11_QUERY_OCCLUSION;
    case D3D10DDI_QUERY_TIMESTAMP:                      return D3D11_QUERY_TIMESTAMP;
    case D3D10DDI_QUERY_TIMESTAMPDISJOINT:              return D3D11_QUERY_TIMESTAMP_DISJOINT;
    case D3D10DDI_QUERY_PIPELINESTATS:
    case D3D11DDI_QUERY_PIPELINESTATS:                  return D3D11_QUERY_PIPELINE_STATISTICS;
    case D3D10DDI_QUERY_OCCLUSIONPREDICATE:             return D3D11_QUERY_OCCLUSION_PREDICATE;
    case D3D10DDI_QUERY_STREAMOUTPUTSTATS:
    case D3D11DDI_QUERY_STREAMOUTPUTSTATS_STREAM0:      return D3D11_QUERY_SO_STATISTICS_STREAM0;
    case D3D11DDI_QUERY_STREAMOUTPUTSTATS_STREAM1:      return D3D11_QUERY_SO_STATISTICS_STREAM1;
    case D3D11DDI_QUERY_STREAMOUTPUTSTATS_STREAM2:      return D3D11_QUERY_SO_STATISTICS_STREAM2;
    case D3D11DDI_QUERY_STREAMOUTPUTSTATS_STREAM3:      return D3D11_QUERY_SO_STATISTICS_STREAM3;
    case D3D10DDI_QUERY_STREAMOVERFLOWPREDICATE:
    case D3D11DDI_QUERY_STREAMOVERFLOWPREDICATE_STREAM0: return D3D11_QUERY_SO_OVERFLOW_PREDICATE_STREAM0;
    case D3D11DDI_QUERY_STREAMOVERFLOWPREDICATE_STREAM1: return D3D11_QUERY_SO_OVERFLOW_PREDICATE_STREAM1;
    case D3D11DDI_QUERY_STREAMOVERFLOWPREDICATE_STREAM2: return D3D11_QUERY_SO_OVERFLOW_PREDICATE_STREAM2;
    case D3D11DDI_QUERY_STREAMOVERFLOWPREDICATE_STREAM3: return D3D11_QUERY_SO_OVERFLOW_PREDICATE_STREAM3;
    default: return D3D11_QUERY_EVENT;
    }
}

SIZE_T APIENTRY
tritonCalcPrivateQuerySize(D3D10DDI_HDEVICE hDev, const D3D10DDIARG_CREATEQUERY *pArgs)
{
    TRITON_DDI_GUARD(hDev.pDrvPrivate, return 0);
    return sizeof(TRITON_QUERY);
}

void APIENTRY
tritonCreateQuery(D3D10DDI_HDEVICE hDevice, const D3D10DDIARG_CREATEQUERY *pArgs,
                  D3D10DDI_HQUERY hQuery, D3D10DDI_HRTQUERY hRTQuery)
{
    TRITON_DDI_GUARD(hDevice.pDrvPrivate, return);
    PTRITON_DEVICE pD = (PTRITON_DEVICE)(hDevice.pDrvPrivate);
    PTRITON_QUERY  q  = (PTRITON_QUERY)(hQuery.pDrvPrivate);
    if (!pD || !q) return;
    q->pQuery   = NULL;
    q->DdiType  = pArgs ? (UINT)pArgs->Query : 0u;
    tritonFdQuery(0, q->DdiType);

    D3D11_QUERY_DESC d = {};
    d.Query     = tritonQueryDdiToD3D11(pArgs->Query);
    d.MiscFlags = (pArgs->MiscFlags & D3D10DDI_QUERY_MISCFLAG_PREDICATEHINT)
                  ? D3D11_QUERY_MISC_PREDICATEHINT : 0;
    /* PREDICATEHINT means the runtime intends to use this with
     * SetPredication. CreatePredicate returns an ID3D11Predicate, which
     * derives from ID3D11Query, so the result fits the existing slot. */
    HRESULT hr;
    if (d.MiscFlags & D3D11_QUERY_MISC_PREDICATEHINT) {
        ID3D11Predicate *pPred = NULL;
        hr = ID3D11Device1_CreatePredicate(pD->pDev1, &d, &pPred);
        q->pQuery = (ID3D11Query *)pPred;
    } else {
        hr = ID3D11Device1_CreateQuery(pD->pDev1, &d, &q->pQuery);
    }
    if (FAILED(hr)) { TR_LOG("CreateQuery: 0x%08lx", hr); q->pQuery = NULL; }
}

void APIENTRY
tritonDestroyQuery(D3D10DDI_HDEVICE hDev, D3D10DDI_HQUERY hQuery)
{
    TRITON_DDI_GUARD(hDev.pDrvPrivate, return);
    PTRITON_QUERY q = (PTRITON_QUERY)(hQuery.pDrvPrivate);
    if (!q) return;
    if (q->pQuery) { ID3D11Query_Release(q->pQuery); q->pQuery = NULL; }
}

void APIENTRY
tritonQueryBegin(D3D10DDI_HDEVICE hDevice, D3D10DDI_HQUERY hQuery)
{
    TRITON_DDI_GUARD(hDevice.pDrvPrivate, return);
    PTRITON_DEVICE pD = (PTRITON_DEVICE)(hDevice.pDrvPrivate);
    PTRITON_QUERY  q  = (PTRITON_QUERY)(hQuery.pDrvPrivate);
    if (q != NULL)
        tritonFdQuery(1, q->DdiType);
    if (!pD || !q || !q->pQuery) return;
    ID3D11DeviceContext1_Begin(pD->pCtx1, (ID3D11Asynchronous *)q->pQuery);
}

void APIENTRY
tritonQueryEnd(D3D10DDI_HDEVICE hDevice, D3D10DDI_HQUERY hQuery)
{
    TRITON_DDI_GUARD(hDevice.pDrvPrivate, return);
    PTRITON_DEVICE pD = (PTRITON_DEVICE)(hDevice.pDrvPrivate);
    PTRITON_QUERY  q  = (PTRITON_QUERY)(hQuery.pDrvPrivate);
    if (q != NULL)
        tritonFdQuery(2, q->DdiType);
    if (!pD || !q || !q->pQuery) return;
    ID3D11DeviceContext1_End(pD->pCtx1, (ID3D11Asynchronous *)q->pQuery);
}

void APIENTRY
tritonQueryGetData(D3D10DDI_HDEVICE hDevice, D3D10DDI_HQUERY hQuery,
                   VOID *pData, UINT DataSize, UINT Flags)
{
    TRITON_DDI_GUARD(hDevice.pDrvPrivate, return);
    PTRITON_DEVICE pD = (PTRITON_DEVICE)(hDevice.pDrvPrivate);
    PTRITON_QUERY  q  = (PTRITON_QUERY)(hQuery.pDrvPrivate);
    if (q != NULL)
        tritonFdQuery(3, q->DdiType);
    if (!pD || !q || !q->pQuery) return;
    /* DDI's D3D10_DDI_GET_DATA_FLAG values match D3D11_ASYNC_GETDATA_DONOTFLUSH.
     * GetData returns S_FALSE when the query result isn't ready. The DDI's
     * QueryGetData is VOID, so we propagate that via pfnSetErrorCb so the
     * app doesn't read stale pData. */
    HRESULT hr = ID3D11DeviceContext1_GetData(pD->pCtx1, (ID3D11Asynchronous *)q->pQuery,
                                              pData, DataSize, Flags);
    if (hr == S_FALSE)
        tritonSetError(pD, DXGI_DDI_ERR_WASSTILLDRAWING);
    else if (FAILED(hr))
        tritonSetError(pD, hr);
}

void APIENTRY
tritonSetPredication(D3D10DDI_HDEVICE hDevice, D3D10DDI_HQUERY hPred, BOOL PredicateValue)
{
    TRITON_DDI_GUARD(hDevice.pDrvPrivate, return);
    TRITON_DDI_PROGRESS();
    PTRITON_DEVICE pD = (PTRITON_DEVICE)(hDevice.pDrvPrivate);
    PTRITON_QUERY  q  = hPred.pDrvPrivate ? (PTRITON_QUERY)(hPred.pDrvPrivate) : NULL;
    if (!pD) return;
    ID3D11DeviceContext1_SetPredication(pD->pCtx1,
        q ? (ID3D11Predicate *)q->pQuery : NULL, PredicateValue);
}

/* ---------- Format / multisample / counter checks ---------- */

/* The DDI's *pFormatCaps is the D3D10_DDI_FORMAT_SUPPORT_* /
 * D3D11_1DDI_FORMAT_SUPPORT_* / D3DWDDM*_* bitfield, which is a DIFFERENT
 * layout from the public D3D11_FORMAT_SUPPORT(2) API bits (e.g. SHADER
 * sample is DDI 0x1 vs API 0x200; RENDER_TARGET is DDI 0x2 vs API
 * 0x4000). It reports the optional, format-dependent caps the runtime
 * can't infer from the feature level, and it merges what the API splits
 * across FORMAT_SUPPORT and FORMAT_SUPPORT2, so it must be translated
 * bit-by-bit rather than forwarded. Unmapped DDI bits (CAPTURE,
 * MULTIPLANE_OVERLAY, TILED, DISPLAYABLE) have no CheckFormatSupport API
 * equivalent and stay 0. */
/* Cap-query results are constant per host device, but DWM/Direct2D re-query
 * format caps on every composition frame, and each query is a host round-trip
 * whose reply-wait sleeps the calling (compositor) thread.  Answer re-queries
 * from a local cache.
 *
 * The full 32-bit DDI mask must remain representable because
 * D3D10_DDI_FORMAT_SUPPORT_NOT_SUPPORTED is bit 31.  Per-device value and
 * validity arrays therefore stay separate; an interlocked validity read/write
 * supplies the acquire/release ordering around the ordinary value access. */
static UINT tritonMsaaQuality(UINT SampleCount)
{
    /* The packaged Honeykrisp pin exposes 1x, 2x and 4x for every optimal 2D
     * colour/depth attachment format (hk_physical_device.c and hk_image.c).
     * Triton's exact typed-target filter is the per-format half of that
     * contract.  Answering the pinned mask locally avoids recursively entering
     * a nested D3D11 capability query while the outer runtime finalizes this
     * same device; live 0.1.688 measured one such recursive q4 call at roughly
     * a minute.  Quality level count is one for each supported sample count. */
    if (SampleCount == 1u || SampleCount == 2u || SampleCount == 4u)
        return 1u;
    return 0u;
}
/* D3D11 logic ops apply to INTEGER render targets only. Anything else must
 * not carry OUTPUT_MERGER_LOGIC_OP, however enthusiastic the host is. */
static BOOL tritonFormatIsIntegerRenderTarget(DXGI_FORMAT f)
{
    switch (f) {
    case DXGI_FORMAT_R32G32B32A32_UINT: case DXGI_FORMAT_R32G32B32A32_SINT:
    case DXGI_FORMAT_R32G32B32_UINT:    case DXGI_FORMAT_R32G32B32_SINT:
    case DXGI_FORMAT_R16G16B16A16_UINT: case DXGI_FORMAT_R16G16B16A16_SINT:
    case DXGI_FORMAT_R32G32_UINT:       case DXGI_FORMAT_R32G32_SINT:
    case DXGI_FORMAT_R10G10B10A2_UINT:
    case DXGI_FORMAT_R8G8B8A8_UINT:     case DXGI_FORMAT_R8G8B8A8_SINT:
    case DXGI_FORMAT_R16G16_UINT:       case DXGI_FORMAT_R16G16_SINT:
    case DXGI_FORMAT_R32_UINT:          case DXGI_FORMAT_R32_SINT:
    case DXGI_FORMAT_R8G8_UINT:         case DXGI_FORMAT_R8G8_SINT:
    case DXGI_FORMAT_R16_UINT:          case DXGI_FORMAT_R16_SINT:
    case DXGI_FORMAT_R8_UINT:           case DXGI_FORMAT_R8_SINT:
        return TRUE;
    default:
        return FALSE;
    }
}

static BOOL tritonFormatCarriesDepthMsaa(DXGI_FORMAT f)
{
    switch (f) {
    case DXGI_FORMAT_R32G8X24_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
    case DXGI_FORMAT_R32_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT:
    case DXGI_FORMAT_R24G8_TYPELESS:
    case DXGI_FORMAT_D24_UNORM_S8_UINT:
    case DXGI_FORMAT_R16_TYPELESS:
    case DXGI_FORMAT_D16_UNORM:
        return TRUE;
    default:
        return FALSE;
    }
}

static BOOL tritonFormatMayBeNotSupported(DXGI_FORMAT f)
{
    switch (f) {
    case DXGI_FORMAT_A8P8:
    case DXGI_FORMAT_AI44:
    case DXGI_FORMAT_AYUV:
    case DXGI_FORMAT_IA44:
    case DXGI_FORMAT_NV11:
    case DXGI_FORMAT_P010:
    case DXGI_FORMAT_P016:
    case DXGI_FORMAT_P8:
    case DXGI_FORMAT_R10G10B10_XR_BIAS_A2_UNORM:
    case DXGI_FORMAT_Y210:
    case DXGI_FORMAT_Y216:
    case DXGI_FORMAT_Y410:
    case DXGI_FORMAT_Y416:
        return TRUE;
    default:
        return FALSE;
    }
}

static UINT tritonTranslateFormatSupport(DXGI_FORMAT Format, UINT s1, UINT s2)
{
    UINT caps = 0;
    /*
     * Report only the minimal DDI bit set the D3D11 runtime accepts.  The
     * API-level bits are not a 1:1 mapping of the DDI ones: for depth and
     * typeless formats the API MULTISAMPLE/RENDER_TARGET bits denote depth
     * targets while the DDI bits denote COLOR render targets, and forwarding
     * them verbatim yields combinations the runtime rejects at
     * D3D11CreateDevice with DXGI_ERROR_DRIVER_INTERNAL_ERROR (0x887a0020).
     * Gather, typed UAV load/store, buffer views and logic op ARE forwarded
     * (see below): the runtime does NOT infer them from the feature level.
     */
    if (s1 & D3D11_FORMAT_SUPPORT_SHADER_SAMPLE)             caps |= D3D10_DDI_FORMAT_SUPPORT_SHADER_SAMPLE;
    if (s1 & D3D11_FORMAT_SUPPORT_RENDER_TARGET)            caps |= D3D10_DDI_FORMAT_SUPPORT_RENDERTARGET;
    if (s1 & D3D11_FORMAT_SUPPORT_BLENDABLE)                caps |= D3D10_DDI_FORMAT_SUPPORT_BLENDABLE;
    if (s1 & D3D11_FORMAT_SUPPORT_IA_VERTEX_BUFFER)         caps |= D3D11_1DDI_FORMAT_SUPPORT_VERTEX_BUFFER;
    /* 0.1.442: report the UAV / gather / buffer / logic-op capabilities too,
     * from the host's FORMAT_SUPPORT2 -- s2 used to be discarded outright.
     *
     * The old comment claimed the runtime "infers the omitted capabilities
     * (gather, typed UAV load/store, buffer views) from the feature level +
     * D3D11_OPTIONS caps".  Measured on hardware, it does not: at FL 11_1 the
     * runtime walks formats at device finalization and requires R32_FLOAT /
     * R32_UINT / R32_SINT to support typed UAV load and store.  The sweep ran
     * cleanly to fmt=40, and the instant it read fmt=41 (R32_FLOAT) and saw
     * ddi=0x0000010f with no UAV bits -- while the host reported s2=0x000007c0,
     * i.e. UAV_TYPED_LOAD | UAV_TYPED_STORE | OUTPUT_MERGER_LOGIC_OP -- it
     * destroyed the device without a single CheckMSQL for that format.  DWM
     * repeated that create/reject cycle 116 times in one boot and never
     * allocated a resource, which is why it never presented.
     *
     * These are forwarded from the host answer, so they stay truthful per
     * format; MULTISAMPLE_RENDERTARGET remains the caller's job (derived from
     * tritonMsaaQuality) so it cannot desync from CheckMSQL. */
    /* Extended capabilities, forwarded from the host answer.  TRITON_FMT_EXT=0
     * opts out for A/B.
     *
     * OUTPUT_MERGER_LOGIC_OP is deliberately NOT forwarded verbatim: D3D11
     * logic ops are defined only for INTEGER (UINT/SINT) render targets, but
     * DXVK derives that bit from the Vulkan `logicOp` device feature and then
     * reports it for every format including floats.  Claiming it on a float
     * format is an illegal combination, and the runtime rejects the whole
     * device at finalization with DXGI_ERROR_DRIVER_INTERNAL_ERROR
     * (0x887a0020) rather than ignoring the bit.  Reproduced deterministically
     * with a 40-line user-mode probe: the sweep stops dead at fmt=41
     * (R32_FLOAT) reporting ddi=0x0002671f -- which carries 0x2000 -- and
     * D3D11CreateDevice returns 0x887a0020. */
    {
        const char *fmt_ext = getenv("TRITON_FMT_EXT");
        if (fmt_ext == NULL || fmt_ext[0] != '0') {
            if (s1 & D3D11_FORMAT_SUPPORT_MULTISAMPLE_LOAD)  caps |= D3D10_DDI_FORMAT_SUPPORT_MULTISAMPLE_LOAD;
            if (s1 & D3D11_FORMAT_SUPPORT_BUFFER)            caps |= D3D11_1DDI_FORMAT_SUPPORT_BUFFER;
            if (s1 & D3D11_FORMAT_SUPPORT_SHADER_GATHER)     caps |= D3D11_1DDI_FORMAT_SUPPORT_SHADER_GATHER;
            if (s2 & D3D11_FORMAT_SUPPORT2_UAV_TYPED_STORE)  caps |= D3D11_1DDI_FORMAT_SUPPORT_UAV_WRITES;
            if (s2 & D3D11_FORMAT_SUPPORT2_UAV_TYPED_LOAD)   caps |= D3DWDDM2_0DDI_FORMAT_SUPPORT_UAV_READS;
            if ((s2 & D3D11_FORMAT_SUPPORT2_OUTPUT_MERGER_LOGIC_OP) &&
                tritonFormatIsIntegerRenderTarget(Format))
                caps |= D3D11_1DDI_FORMAT_SUPPORT_OUTPUT_MERGER_LOGIC_OP;
        }
    }
    /* MULTISAMPLE_RENDERTARGET is intentionally NOT mapped here -- the caller
     * (tritonCheckFormatSupport) sets it from tritonMsaaQuality() so it stays
     * exactly consistent with CheckMultisampleQualityLevels. */

    /* BLENDABLE requires a colour RENDERTARGET, so drop it when RENDERTARGET
     * is absent. */
    if (!(caps & D3D10_DDI_FORMAT_SUPPORT_RENDERTARGET))
        caps &= ~(UINT)D3D10_DDI_FORMAT_SUPPORT_BLENDABLE;
    return caps;
}

void APIENTRY
tritonCheckFormatSupport(D3D10DDI_HDEVICE hDevice, DXGI_FORMAT Format, UINT *pOut)
{
    TRITON_DDI_GUARD(hDevice.pDrvPrivate, return);
    PTRITON_DEVICE pD = (PTRITON_DEVICE)(hDevice.pDrvPrivate);
    if (!pD || !pOut) { if (pOut) *pOut = 0; return; }
    *pOut = 0;
    if ((UINT)Format < 256u) {
        if (InterlockedCompareExchange(&pD->formatSupportValid[Format],
                                       0, 0) != 0) {
            *pOut = (UINT)pD->formatSupportCache[Format];
            return;
        }
    }
    UINT s1 = 0;
    TR_LOG("FORMAT_CAP_STAGE format=%u stage=host_cfs_begin",
           (unsigned)Format);
    HRESULT cfsHr = ID3D11Device1_CheckFormatSupport(pD->pDev1, Format, &s1);
    TR_LOG("FORMAT_CAP_STAGE format=%u stage=host_cfs_end hr=0x%08lx host1=0x%08x",
           (unsigned)Format, (unsigned long)cfsHr, s1);
    if (FAILED(cfsHr)) {
        /* The DDI permits NOT_SUPPORTED only for this bounded optional/video
         * format set, and requires it to be the sole bit.  Other host failures
         * are real DDI errors rather than a capability mask. */
        if (tritonFormatMayBeNotSupported(Format))
            *pOut = D3D10_DDI_FORMAT_SUPPORT_NOT_SUPPORTED;
        else
            tritonSetError(pD, cfsHr);
        /* Unsupported-format probes are part of normal runtime capability
         * discovery.  DIAG=2 records only the first cache-miss query for each
         * format so client capability decisions can be reconstructed without
         * restoring per-frame capability-query spam. */
        TR_LOG("FORMAT_CAP format=%u host_hr=0x%08lx host1=0x%08x "
               "host2=0x%08x ddi=0x%08x",
               (unsigned)Format, (unsigned long)cfsHr, 0u, 0u, *pOut);
        if ((UINT)Format < 256u) {
            InterlockedExchange(&pD->formatSupportCache[Format],
                                (LONG)*pOut);
            InterlockedExchange(&pD->formatSupportValid[Format], 1);
        }
        return;
    }
    /* FORMAT_SUPPORT2 (typed UAV load/store, OM logic op) has no DDI bit in
     * the minimal set below, so it is queried but not currently translated. */
    UINT s2 = 0;
    D3D11_FEATURE_DATA_FORMAT_SUPPORT2 fs2 = { Format, 0 };
    TR_LOG("FORMAT_CAP_STAGE format=%u stage=host_support2_begin",
           (unsigned)Format);
    if (SUCCEEDED(ID3D11Device1_CheckFeatureSupport(pD->pDev1,
            D3D11_FEATURE_FORMAT_SUPPORT2, &fs2, sizeof(fs2))))
        s2 = fs2.OutFormatSupport2;
    TR_LOG("FORMAT_CAP_STAGE format=%u stage=host_support2_end host2=0x%08x",
           (unsigned)Format, s2);
    *pOut = tritonTranslateFormatSupport(Format, s1, s2);

    /* Preserve an exact colour resource's nested render-target answer,
     * including a typeless parent when the nested device itself reports it as
     * render-target + multisample capable. Windows validates the parent and
     * its first typed child as one cast family during device finalization;
     * stripping only the parent's DDI MSAA bit makes the first positive child
     * quality result fail the whole device with 0x887a0020. Depth remains
     * narrower because the public D3D support bits describe a castable depth
     * resource family rather than a DDI colour render target. Hardware A/Bs
     * pin the WDDM2 carrier set precisely: the typeless resource parent and
     * typed DSV must agree, while read-only depth/stencil view spellings must
     * not advertise the DDI MSAA-target bit. Preserve the exact nested promise
     * only on those eight carrier formats. Ordinary colour-capable siblings
     * remain governed by colorTarget below. This neither scans siblings nor
     * lifts a capability absent from this format's nested answer. The bundled
     * backend contract includes 4x, so its local 4x answer is also the
     * existence gate for the DDI bit. */
    const BOOL depthResource =
        tritonFormatCarriesDepthMsaa(Format) &&
        (s1 & D3D11_FORMAT_SUPPORT_DEPTH_STENCIL) != 0;
    const BOOL colorTarget =
        (*pOut & D3D10_DDI_FORMAT_SUPPORT_RENDERTARGET) != 0;
    if ((s1 & D3D11_FORMAT_SUPPORT_MULTISAMPLE_RENDERTARGET) != 0 &&
        (colorTarget || depthResource) &&
        tritonMsaaQuality(4u) > 0u)
        *pOut |= D3D10_DDI_FORMAT_SUPPORT_MULTISAMPLE_RENDERTARGET;
    else
        *pOut &= ~(UINT)D3D10_DDI_FORMAT_SUPPORT_MULTISAMPLE_RENDERTARGET;

    if ((UINT)Format < 256u) {
        InterlockedExchange(&pD->formatSupportCache[Format], (LONG)*pOut);
        InterlockedExchange(&pD->formatSupportValid[Format], 1);
    }
    TR_LOG("FORMAT_CAP format=%u host_hr=0x%08lx host1=0x%08x "
           "host2=0x%08x ddi=0x%08x",
           (unsigned)Format, (unsigned long)cfsHr, s1, s2, *pOut);
    TR_LOG("FORMAT_CAP_STAGE format=%u stage=ddi_return",
           (unsigned)Format);
}

void APIENTRY
tritonCheckMultisampleQualityLevels(D3D10DDI_HDEVICE hDevice, DXGI_FORMAT Format,
                                    UINT SampleCount, UINT *pNumQualityLevels)
{
    TRITON_DDI_GUARD(hDevice.pDrvPrivate, return);
    PTRITON_DEVICE pD = (PTRITON_DEVICE)(hDevice.pDrvPrivate);
    if (!pD || !pNumQualityLevels) { if (pNumQualityLevels) *pNumQualityLevels = 0; return; }
#if AGX_GPU_DIAG >= 2
    const LONG diagSequence = InterlockedIncrement(&pD->msaaDiagSequence);
    if (diagSequence <= 64)
        TR_LOG("MSAA_CAP sequence=%ld stage=entry format=%u samples=%u",
               diagSequence, (unsigned)Format, SampleCount);
#endif
    if (SampleCount == 1u) {
        *pNumQualityLevels = 1u;
    } else if (SampleCount == 0u || SampleCount > 32u) {
        *pNumQualityLevels = 0u;
    } else if (SampleCount != 2u && SampleCount != 4u && SampleCount != 8u &&
               SampleCount != 16u && SampleCount != 32u) {
        *pNumQualityLevels = 0u;
    } else {
        /* Answer from the same cached mask CheckFormatSupport builds, so
         * quality and the MULTISAMPLE_RENDERTARGET bit cannot diverge. */
        UINT support = 0;
        tritonCheckFormatSupport(hDevice, Format, &support);
        if (support & D3D10_DDI_FORMAT_SUPPORT_MULTISAMPLE_RENDERTARGET)
            *pNumQualityLevels = tritonMsaaQuality(SampleCount);
        else
            *pNumQualityLevels = 0u;
    }
#if AGX_GPU_DIAG >= 2
    if (diagSequence <= 64)
        TR_LOG("MSAA_CAP sequence=%ld stage=return format=%u samples=%u quality=%u",
               diagSequence, (unsigned)Format, SampleCount,
               *pNumQualityLevels);
#endif
}

/* CheckCounter* are vendor-specific; no counters exposed. */
void APIENTRY
tritonCheckCounterInfo(D3D10DDI_HDEVICE hDev, D3D10DDI_COUNTER_INFO *pInfo)
{
    TRITON_DDI_GUARD(hDev.pDrvPrivate, return);
    if (!pInfo) return;
    pInfo->LastDeviceDependentCounter   = (D3D10DDI_QUERY)0;
    pInfo->NumSimultaneousCounters      = 0;
    pInfo->NumDetectableParallelUnits   = 0;
}

void APIENTRY
tritonCheckCounter(D3D10DDI_HDEVICE hDev, D3D10DDI_QUERY q, D3D10DDI_COUNTER_TYPE *pType,
                   UINT *pActiveCounters,
                   LPSTR pName,             UINT *pNameLength,
                   LPSTR pUnits,            UINT *pUnitsLength,
                   LPSTR pDescription,      UINT *pDescriptionLength)
{
    TRITON_DDI_GUARD(hDev.pDrvPrivate, return);
    if (pType)              *pType = D3D10DDI_COUNTER_TYPE_UINT32;
    if (pActiveCounters)    *pActiveCounters = 0;
    if (pNameLength)        *pNameLength = 0;
    if (pUnitsLength)       *pUnitsLength = 0;
    if (pDescriptionLength) *pDescriptionLength = 0;
    (void)pName; (void)pUnits; (void)pDescription;
}

/* ---------- D3D11.1 Discard + ClearView ---------- */

void APIENTRY
tritonDiscard(D3D10DDI_HDEVICE hDevice, D3D11DDI_HANDLETYPE HandleType,
              VOID *hResourceOrView, const D3D10_DDI_RECT *pRects, UINT NumRects)
{
    TRITON_DDI_GUARD(hDevice.pDrvPrivate, return);
    TRITON_DDI_PROGRESS();
    PTRITON_DEVICE pD = (PTRITON_DEVICE)(hDevice.pDrvPrivate);
    if (!pD || !hResourceOrView) return;
    /*
     * Discard is only a hint, so skipping it is always correct.  A discard
     * with rects covers part of the resource only: D2D/DComp discard one
     * atlas slot at a time before refilling it.  Widening that to the whole
     * resource or view throws away every other slot in the atlas, and those
     * slots then show stale or missing glyphs and icons.
     */
    (void)pRects;
    if (NumRects != 0)
        return;
    if (HandleType == D3D10DDI_HT_RESOURCE) {
        PTRITON_RESOURCE r = (PTRITON_RESOURCE)(hResourceOrView);
        if (r && r->pResource)
            ID3D11DeviceContext1_DiscardResource(pD->pCtx1, r->pResource);
    } else {
        switch (HandleType) {
        case D3D10DDI_HT_SHADERRESOURCEVIEW: {
            PTRITON_SRVIEW v = (PTRITON_SRVIEW)(hResourceOrView);
            if (v && v->pSRV) ID3D11DeviceContext1_DiscardView(pD->pCtx1, (ID3D11View *)v->pSRV);
            break;
        }
        case D3D10DDI_HT_RENDERTARGETVIEW: {
            PTRITON_RTVIEW v = (PTRITON_RTVIEW)(hResourceOrView);
            if (v && v->pRTV) ID3D11DeviceContext1_DiscardView(pD->pCtx1, (ID3D11View *)v->pRTV);
            break;
        }
        case D3D10DDI_HT_DEPTHSTENCILVIEW: {
            PTRITON_DSVIEW v = (PTRITON_DSVIEW)(hResourceOrView);
            if (v && v->pDSV) ID3D11DeviceContext1_DiscardView(pD->pCtx1, (ID3D11View *)v->pDSV);
            break;
        }
        case D3D11DDI_HT_UNORDEREDACCESSVIEW: {
            PTRITON_UAVIEW v = (PTRITON_UAVIEW)(hResourceOrView);
            if (v && v->pUAV) ID3D11DeviceContext1_DiscardView(pD->pCtx1, (ID3D11View *)v->pUAV);
            break;
        }
        default: break;
        }
    }
}

void APIENTRY
tritonClearView(D3D10DDI_HDEVICE hDevice, D3D11DDI_HANDLETYPE HandleType,
                VOID *hView, const FLOAT Color[4],
                const D3D10_DDI_RECT *pRect, UINT NumRects)
{
    TRITON_DDI_GUARD(hDevice.pDrvPrivate, return);
    FD_COUNT(FD_C_CLEAR_VIEW);
    FD_FIRST_DETAIL("clear: first ClearView handle-type=%u rects=%u",
                    (unsigned)HandleType, NumRects);
    TRITON_DDI_PROGRESS();
    PTRITON_DEVICE pD = (PTRITON_DEVICE)(hDevice.pDrvPrivate);
    if (!pD || !hView) return;
    /* PFND3D11_1DDI_CLEARVIEW: valid types are RTV, UAV, and the video
     * view family. DSV uses pfnClearDepthStencilView instead. */
    ID3D11View *pView = NULL;
    switch (HandleType) {
    case D3D10DDI_HT_RENDERTARGETVIEW: {
        PTRITON_RTVIEW v = (PTRITON_RTVIEW)(hView);
        pView = v ? (ID3D11View *)v->pRTV : NULL; break;
    }
    case D3D11DDI_HT_UNORDEREDACCESSVIEW: {
        PTRITON_UAVIEW v = (PTRITON_UAVIEW)(hView);
        pView = v ? (ID3D11View *)v->pUAV : NULL; break;
    }
    default: break;
    }
    if (pView) {
        ID3D11DeviceContext1_ClearView(pD->pCtx1, pView, Color,
                                       (const D3D11_RECT *)(pRect), NumRects);
    }
}

void APIENTRY
tritonCheckDirectFlipSupport(D3D10DDI_HDEVICE hDev, D3D10DDI_HRESOURCE hRes, D3D10DDI_HRESOURCE hRes2,
                             UINT flags, BOOL *pSupported)
{
    TRITON_DDI_GUARD(hDev.pDrvPrivate, return);
    PTRITON_DEVICE pD = (PTRITON_DEVICE)(hDev.pDrvPrivate);
    PTRITON_RESOURCE a = (PTRITON_RESOURCE)(hRes.pDrvPrivate);
    PTRITON_RESOURCE b = (PTRITON_RESOURCE)(hRes2.pDrvPrivate);

    if (pSupported == NULL)
        return;
    *pSupported = FALSE;
    /* 0.1.431: this was an unconditional FALSE, which contradicted the two
     * other places that decide DirectFlip:
     *   AppleAgxWddmCaps.c SupportDirectFlip = TRUE (adapter)
     *   AppleAgxWddmCaps.c FlipCaps.FlipIndependent = TRUE
     * Answering FALSE here for every pair means DXGI is told the adapter
     * supports DirectFlip, offers a flip-model composition target, and is then
     * refused for each concrete allocation pair -- so the compositor's output
     * gets CPU-copied instead of flipped, which is the whole cost this driver
     * is trying to avoid at 60 Hz.
     *
     * A pair is directly flippable exactly when both sides are OUR scanout
     * primaries: IsPresentable means the KM allocation is a flippable scanout
     * primary the KMD publishes via SET_SCANOUT_BLOB, and
     * DxgkDdiSetVidPnSourceAddress can point DCP at an arbitrary such
     * allocation.  Requiring a real hKMAllocation on both sides keeps the
     * answer to surfaces we actually own; geometry and format must match
     * because the flip retargets scanout without any conversion. */
    if (pD == NULL || a == NULL || b == NULL)
        return;
    if (a->IsPresentable && b->IsPresentable &&
        a->IsLinearScanout && b->IsLinearScanout &&
        a->hKMAllocation != 0u && b->hKMAllocation != 0u &&
        a->Width == b->Width && a->Height == b->Height &&
        a->Format == b->Format)
        *pSupported = TRUE;
    TR_LOG("CheckDirectFlipSupport flags=0x%08x a=%ux%u fmt=%u pres=%d "
           "b=%ux%u fmt=%u pres=%d -> %d",
           flags, a->Width, a->Height, (UINT)a->Format, a->IsPresentable ? 1 : 0,
           b->Width, b->Height, (UINT)b->Format, b->IsPresentable ? 1 : 0,
           *pSupported ? 1 : 0);
}

void APIENTRY
tritonAssignDebugBinary(D3D10DDI_HDEVICE hDev, D3D10DDI_HSHADER hShader, UINT size, const VOID *pData) {
    TRITON_DDI_GUARD(hDev.pDrvPrivate, return);
    TRITON_DDI_PROGRESS();}

/* WDDM 1.3 CheckMultisampleQualityLevels (Flags-aware). */

void APIENTRY
tritonCheckMultisampleQualityLevels_1_3(D3D10DDI_HDEVICE hDevice, DXGI_FORMAT Format,
                                        UINT SampleCount, UINT Flags,
                                        UINT *pNumQualityLevels)
{
    TRITON_DDI_GUARD(hDevice.pDrvPrivate, return);
    PTRITON_DEVICE pD = (PTRITON_DEVICE)(hDevice.pDrvPrivate);
    if (!pD || !pNumQualityLevels) { if (pNumQualityLevels) *pNumQualityLevels = 0; return; }
    if (SampleCount == 1u) {
        *pNumQualityLevels = 1u;
        return;
    }
    if (SampleCount == 0u || SampleCount > 32u) {
        *pNumQualityLevels = 0u;
        return;
    }
    if (SampleCount != 2u && SampleCount != 4u && SampleCount != 8u &&
        SampleCount != 16u && SampleCount != 32u) {
        *pNumQualityLevels = 0u;
        return;
    }
    /* The ordinary (Flags == 0) WDDM 1.3 query has the same contract as the
     * legacy DDI, including its exact-format cache. */
    if (Flags == 0) {
        tritonCheckMultisampleQualityLevels(hDevice, Format, SampleCount, pNumQualityLevels);
        return;
    }
    /* Tiled-resource multisampling is optional and not implemented by this
     * forwarding layer.  Fail closed without recursively querying Device3. */
    *pNumQualityLevels = 0;
}

/* WDDM 1.3 profiling markers. The DDI provides no name string with
 * pfnSetMarker and signals mode via pfnSetMarkerMode; the public D3D11
 * marker API (ID3DUserDefinedAnnotation) requires LPCWSTR names and has
 * no mode concept, so DDI semantics can't be reconstructed on top of it. */

void APIENTRY
tritonSetMarker(D3D10DDI_HDEVICE hDev)
{
    TRITON_DDI_GUARD(hDev.pDrvPrivate, return);
    TRITON_DDI_PROGRESS();
    TR_STUB("SetMarker (DDI has no name; D3D11 marker API requires one)");
}

void APIENTRY
tritonSetMarkerMode(D3D10DDI_HDEVICE hDev, D3DWDDM1_3DDI_MARKER_TYPE type, UINT flags)
{
    TRITON_DDI_GUARD(hDev.pDrvPrivate, return);
    TRITON_DDI_PROGRESS();
    TR_STUB("SetMarkerMode (driver-internal; no D3D11 equivalent)");
}

/* WDDM 2.0 Query / Flush with ContextType.
 *
 * The DDI's D3DWDDM2_0DDI_CONTEXTTYPE_FLAG is a BIT flag (ALL=0, 3D=1,
 * COMPUTE=2, COPY=4, VIDEO=8); D3D11_CONTEXT_TYPE is a SEQUENTIAL enum
 * (ALL=0, 3D=1, COMPUTE=2, COPY=3, VIDEO=4). They diverge at COPY/VIDEO,
 * so a raw cast mis-maps them — convert explicitly. ID3D11Query1 derives
 * from ID3D11Query so the result fits the existing TRITON_QUERY slot.
 * Falls back to the 11.x path without Device3 (ContextType pinned to 3D).
 * Non-static: shared with tritonFlush_WDDM2_0 in tritonView.c. */

D3D11_CONTEXT_TYPE tritonContextFlagToEnum(UINT flag)
{
    switch (flag) {
    case 0:                                          return D3D11_CONTEXT_TYPE_ALL;
    case 1 /* D3DWDDM2_0DDI_CONTEXTTYPE_3D */:       return D3D11_CONTEXT_TYPE_3D;
    case 2 /* D3DWDDM2_0DDI_CONTEXTTYPE_COMPUTE */:  return D3D11_CONTEXT_TYPE_COMPUTE;
    case 4 /* D3DWDDM2_0DDI_CONTEXTTYPE_COPY */:     return D3D11_CONTEXT_TYPE_COPY;
    case 8 /* D3DWDDM2_0DDI_CONTEXTTYPE_VIDEO */:    return D3D11_CONTEXT_TYPE_VIDEO;
    default:                                         return D3D11_CONTEXT_TYPE_ALL;
    }
}

SIZE_T APIENTRY
tritonCalcPrivateQuerySize_WDDM2_0(D3D10DDI_HDEVICE hDev, const D3DWDDM2_0DDIARG_CREATEQUERY *pArgs)
{
    TRITON_DDI_GUARD(hDev.pDrvPrivate, return 0);
    return sizeof(TRITON_QUERY);
}

void APIENTRY
tritonCreateQuery_WDDM2_0(D3D10DDI_HDEVICE hDevice,
                          const D3DWDDM2_0DDIARG_CREATEQUERY *pArgs,
                          D3D10DDI_HQUERY hQuery, D3D10DDI_HRTQUERY hRTQuery)
{
    TRITON_DDI_GUARD(hDevice.pDrvPrivate, return);
    PTRITON_DEVICE pD = (PTRITON_DEVICE)(hDevice.pDrvPrivate);
    PTRITON_QUERY  q  = (PTRITON_QUERY)(hQuery.pDrvPrivate);
    if (!pD || !q) return;

    if (!pD->pDev3) {
        D3D10DDIARG_CREATEQUERY a;
        a.Query     = pArgs->Query;
        a.MiscFlags = pArgs->MiscFlags;
        tritonCreateQuery(hDevice, &a, hQuery, hRTQuery);
        if (pArgs->ContextType != 0 && pArgs->ContextType != 1)
            TR_LOG("CreateQuery_WDDM2_0: non-3D ContextType=%u without Device3", pArgs->ContextType);
        return;
    }

    q->pQuery  = NULL;

    D3D11_QUERY_DESC1 d = {};
    d.Query       = tritonQueryDdiToD3D11(pArgs->Query);
    d.MiscFlags   = (pArgs->MiscFlags & D3D10DDI_QUERY_MISCFLAG_PREDICATEHINT)
                    ? D3D11_QUERY_MISC_PREDICATEHINT : 0;
    d.ContextType = tritonContextFlagToEnum(pArgs->ContextType);

    HRESULT hr;
    if (d.MiscFlags & D3D11_QUERY_MISC_PREDICATEHINT) {
        /* No CreatePredicate1 with ContextType in D3D11.3; fall back to
         * the 11.0 path (ContextType discarded for predicates). */
        D3D11_QUERY_DESC d0 = { d.Query, d.MiscFlags };
        ID3D11Predicate *pPred = NULL;
        hr = ID3D11Device1_CreatePredicate(pD->pDev1, &d0, &pPred);
        q->pQuery = (ID3D11Query *)pPred;
    } else {
        ID3D11Query1 *pQuery1 = NULL;
        hr = ID3D11Device3_CreateQuery1(pD->pDev3, &d, &pQuery1);
        q->pQuery = (ID3D11Query *)pQuery1;
    }
    if (FAILED(hr)) { TR_LOG("CreateQuery_WDDM2_0: 0x%08lx", hr); q->pQuery = NULL; }
}
