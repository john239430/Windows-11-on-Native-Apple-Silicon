/* SPDX-License-Identifier: MIT
 *
 * The D3D11DDI_DEVICEFUNCS table.
 *
 * Every one of the 150 slots is filled from the generated table in
 * aurora_devicefuncs_gen.inc, which is derived directly from the pinned WDK
 * header (umd/tools/gen-devicefuncs.py).  Entries this driver actually
 * implements are then overwritten below.  Everything still holding a trap
 * after that is genuinely unimplemented and says so at runtime through
 * pfnSetErrorCb; nothing in this file pretends to work.
 */

#include "aurora_ddi.h"

/* Keep the mirrored DXGI_FORMAT values in umd/core/aurora_umd_format.h honest
 * against the SDK.  A renumbering would otherwise turn into wrong format caps
 * and, through the row-pitch maths, wrong allocation sizes. */
C_ASSERT((UINT)AURORA_FMT_R8G8B8A8_UNORM      == (UINT)DXGI_FORMAT_R8G8B8A8_UNORM);
C_ASSERT((UINT)AURORA_FMT_R8G8B8A8_UNORM_SRGB == (UINT)DXGI_FORMAT_R8G8B8A8_UNORM_SRGB);
C_ASSERT((UINT)AURORA_FMT_B8G8R8A8_UNORM      == (UINT)DXGI_FORMAT_B8G8R8A8_UNORM);
C_ASSERT((UINT)AURORA_FMT_R32G32B32A32_FLOAT  == (UINT)DXGI_FORMAT_R32G32B32A32_FLOAT);
C_ASSERT((UINT)AURORA_FMT_R16G16B16A16_FLOAT  == (UINT)DXGI_FORMAT_R16G16B16A16_FLOAT);
C_ASSERT((UINT)AURORA_FMT_R10G10B10A2_UNORM   == (UINT)DXGI_FORMAT_R10G10B10A2_UNORM);
C_ASSERT((UINT)AURORA_FMT_D32_FLOAT           == (UINT)DXGI_FORMAT_D32_FLOAT);
C_ASSERT((UINT)AURORA_FMT_D24_UNORM_S8_UINT   == (UINT)DXGI_FORMAT_D24_UNORM_S8_UINT);
C_ASSERT((UINT)AURORA_FMT_D16_UNORM           == (UINT)DXGI_FORMAT_D16_UNORM);
C_ASSERT((UINT)AURORA_FMT_BC1_UNORM           == (UINT)DXGI_FORMAT_BC1_UNORM);
C_ASSERT((UINT)AURORA_FMT_BC5_UNORM           == (UINT)DXGI_FORMAT_BC5_UNORM);
C_ASSERT((UINT)AURORA_FMT_A8_UNORM            == (UINT)DXGI_FORMAT_A8_UNORM);
C_ASSERT((UINT)AURORA_FMT_UNKNOWN             == (UINT)DXGI_FORMAT_UNKNOWN);

/* Same for the format-capability bits reported by pfnCheckFormatSupport.
 * These five assertions already earned their place: the first draft of
 * aurora_umd_format.h carried the *public* D3D11_FORMAT_SUPPORT values, which
 * are a different enum entirely, and these asserts is what caught it. */
C_ASSERT((UINT)AURORA_FMTCAP_SHADER_SAMPLE    == (UINT)D3D10_DDI_FORMAT_SUPPORT_SHADER_SAMPLE);
C_ASSERT((UINT)AURORA_FMTCAP_RENDER_TARGET    == (UINT)D3D10_DDI_FORMAT_SUPPORT_RENDERTARGET);
C_ASSERT((UINT)AURORA_FMTCAP_BLENDABLE        == (UINT)D3D10_DDI_FORMAT_SUPPORT_BLENDABLE);
C_ASSERT((UINT)AURORA_FMTCAP_MULTISAMPLE_RT   == (UINT)D3D10_DDI_FORMAT_SUPPORT_MULTISAMPLE_RENDERTARGET);
C_ASSERT((UINT)AURORA_FMTCAP_MULTISAMPLE_LOAD == (UINT)D3D10_DDI_FORMAT_SUPPORT_MULTISAMPLE_LOAD);

VOID APIENTRY AuroraUmdDestroyDevice(D3D10DDI_HDEVICE hDevice);

/* Rebuild the runtime handle from our own device pointer, for the few places
 * that need to report through a callback taking the handle rather than the
 * struct. */
static __inline D3D10DDI_HDEVICE
AuroraDeviceHandle(AuroraDevice *pDevice)
{
    D3D10DDI_HDEVICE h;

    h.pDrvPrivate = pDevice;
    return h;
}

#include "aurora_devicefuncs_gen.inc"

/* Each generated table must be exactly as wide as the header's struct.  If a
 * future WDK adds a slot, this fires instead of leaving the new slot NULL. */
C_ASSERT(AURORA_UMD_DEVICEFUNCS10_ENTRY_COUNT ==
         sizeof(D3D10DDI_DEVICEFUNCS) / sizeof(void *));
C_ASSERT(AURORA_UMD_DEVICEFUNCS11_ENTRY_COUNT ==
         sizeof(D3D11DDI_DEVICEFUNCS) / sizeof(void *));

/* ---------------------------------------------------------------------------
 * Implemented entries
 * ------------------------------------------------------------------------- */

/* The runtime may relocate the function table (it does so when transitioning
 * a device between the immediate and a deferred context representation).  The
 * driver must re-publish into the new storage; failing to implement this is a
 * use-after-free of the old table, so it is implemented from the start even
 * though nothing else in the device is.
 *
 * There is one of these per table width, and they are NOT interchangeable:
 * PFND3D10DDI_RELOCATEDEVICEFUNCS takes D3D10DDI_DEVICEFUNCS*
 * (d3d10umddi.h:1489-1490) while PFND3D11DDI_RELOCATEDEVICEFUNCS takes
 * D3D11DDI_DEVICEFUNCS* (:2289-2290).  Installing the wrong one would refill
 * 150 slots into a 101-slot allocation. */
static VOID APIENTRY
AuroraRelocateDeviceFuncs10(D3D10DDI_HDEVICE hDevice,
                            D3D10DDI_DEVICEFUNCS *pFuncs)
{
    AuroraDevice *pDevice = AuroraCastDevice(hDevice);

    if (pDevice == NULL || pDevice->Signature != AURORA_DEVICE_SIGNATURE ||
        pFuncs == NULL)
        return;

    AuroraUmdFillDeviceFuncs10(pDevice, pFuncs);
}

static VOID APIENTRY
AuroraRelocateDeviceFuncs11(D3D10DDI_HDEVICE hDevice,
                            D3D11DDI_DEVICEFUNCS *pFuncs)
{
    AuroraDevice *pDevice = AuroraCastDevice(hDevice);

    if (pDevice == NULL || pDevice->Signature != AURORA_DEVICE_SIGNATURE ||
        pFuncs == NULL)
        return;

    AuroraUmdFillDeviceFuncs11(pDevice, pFuncs);
}

static VOID APIENTRY
AuroraCheckFormatSupport(D3D10DDI_HDEVICE hDevice,
                         DXGI_FORMAT Format,
                         UINT *pFormatCaps)
{
    (void)hDevice;

    if (pFormatCaps == NULL)
        return;

    *pFormatCaps = aurora_umd_format_caps((uint32_t)Format);
}

/* One quality level at sample count 1 is the only honest answer while the
 * render backend does not exist: reporting zero would make the runtime believe
 * even single-sampled rendering is unavailable, and reporting more would
 * advertise MSAA that nothing implements. */
static VOID APIENTRY
AuroraCheckMultisampleQualityLevels(D3D10DDI_HDEVICE hDevice,
                                    DXGI_FORMAT Format,
                                    UINT SampleCount,
                                    UINT *pNumQualityLevels)
{
    (void)hDevice;

    if (pNumQualityLevels == NULL)
        return;

    if (SampleCount == 1u && aurora_umd_format_caps((uint32_t)Format) != 0u)
        *pNumQualityLevels = 1u;
    else
        *pNumQualityLevels = 0u;
}

static VOID APIENTRY
AuroraCheckCounterInfo(D3D10DDI_HDEVICE hDevice,
                       D3D10DDI_COUNTER_INFO *pInfo)
{
    (void)hDevice;

    if (pInfo == NULL)
        return;

    /* No device-dependent counters.  All-zero is the defined "none" answer. */
    ZeroMemory(pInfo, sizeof *pInfo);
}

static VOID APIENTRY
AuroraCheckCounter(D3D10DDI_HDEVICE hDevice,
                   D3D10DDI_QUERY Query,
                   D3D10DDI_COUNTER_TYPE *pCounterType,
                   UINT *pActiveCounters,
                   LPSTR pName, UINT *pNameLength,
                   LPSTR pUnits, UINT *pUnitsLength,
                   LPSTR pDescription, UINT *pDescriptionLength)
{
    (void)Query;
    (void)pName;
    (void)pUnits;
    (void)pDescription;

    if (pCounterType != NULL)
        *pCounterType = D3D10DDI_COUNTER_TYPE_UINT32;
    if (pActiveCounters != NULL)
        *pActiveCounters = 0u;
    if (pNameLength != NULL)
        *pNameLength = 0u;
    if (pUnitsLength != NULL)
        *pUnitsLength = 0u;
    if (pDescriptionLength != NULL)
        *pDescriptionLength = 0u;

    /* CheckCounter has no return value; the DDI reports "unsupported" through
     * the error callback. */
    AuroraUmdReportError(hDevice, DXGI_DDI_ERR_UNSUPPORTED);
}

/* Legacy D3D10 text-filter hint.  A no-op is a complete implementation: there
 * is no state to keep when the driver does not implement the ClearType filter
 * path, and the DDI defines no failure for it. */
static VOID APIENTRY
AuroraSetTextFilterSize(D3D10DDI_HDEVICE hDevice, UINT Width, UINT Height)
{
    (void)hDevice;
    (void)Width;
    (void)Height;
}

/* ---------------------------------------------------------------------------
 * Store-only state objects: blend, depth-stencil, rasterizer, sampler.
 *
 * WHY THESE FOUR, AND WHY NOW.  MEASURED (2026-08-06, real guest and WinPE
 * QEMU, identically): after this driver's pfnCreateDevice returns S_OK, the
 * 26200 runtime calls exactly 8 trapped device functions and then reports
 * DXGI_ERROR_DEVICE_REMOVED.  8 = 4 x (CalcPrivate*Size + Create*) matches the
 * runtime constructing its default state objects.  See README §1.6.8.
 *
 * A state object without a backend is genuinely just storage: the DDI hands
 * the desc back at every Set*, so recording that the object exists -- with a
 * signature so a stale handle is detectable -- is the complete store-only
 * implementation, not a fake.  What a backend later adds is *translation* of
 * the desc, not existence.
 *
 * The paired pfnDestroy* entries are implemented alongside, as the pairing
 * rule in aurora_trap.c requires: a silent destroy trap is only correct while
 * its constructor is also a trap.
 * ------------------------------------------------------------------------- */

#define AURORA_STATEOBJ_SIGNATURE 0x4f545341u   /* 'ASTO' */

enum aurora_stateobj_kind {
    AURORA_STATEOBJ_BLEND = 1,
    AURORA_STATEOBJ_DEPTHSTENCIL,
    AURORA_STATEOBJ_RASTERIZER,
    AURORA_STATEOBJ_SAMPLER
};

typedef struct AuroraStateObject {
    UINT32 Signature;
    UINT32 Kind;
} AuroraStateObject;

static SIZE_T
AuroraStateObjectSize(void)
{
    uint64_t size = aurora_umd_size_align(sizeof(AuroraStateObject));

    return (size == AURORA_UMD_SIZE_INVALID)
        ? sizeof(AuroraStateObject) : (SIZE_T)size;
}

static VOID
AuroraStateObjectInit(D3D10DDI_HDEVICE hDevice, void *pDrvPrivate,
                      UINT32 kind, const char *what)
{
    AuroraStateObject *pObj = pDrvPrivate;

    (void)what;
    AURORA_UMD_DIAG_TRACE(what, kind);

    if (pObj == NULL) {
        AuroraUmdReportError(hDevice, E_INVALIDARG);
        return;
    }
    pObj->Signature = AURORA_STATEOBJ_SIGNATURE;
    pObj->Kind      = kind;
}

static VOID
AuroraStateObjectDestroy(void *pDrvPrivate, UINT32 kind)
{
    AuroraStateObject *pObj = pDrvPrivate;

    if (pObj == NULL || pObj->Signature != AURORA_STATEOBJ_SIGNATURE ||
        pObj->Kind != kind)
        return;             /* not ours / already gone: nothing to release */
    pObj->Signature = 0;
    pObj->Kind      = 0;
}

/* Blend.  NOTE the width split: the D3D10 table takes D3D10_DDI_BLEND_DESC,
 * the D3D11 table takes the D3D10_1 per-RT desc (PFND3D10_1DDI_CREATEBLENDSTATE
 * in the header's D3D11DDI_DEVICEFUNCS).  Store-only ignores the desc either
 * way, but the pointer types differ, so each table gets its own entry. */
static SIZE_T APIENTRY
AuroraCalcPrivateBlendStateSize10(D3D10DDI_HDEVICE hDevice,
                                  CONST D3D10_DDI_BLEND_DESC *pDesc)
{
    (void)hDevice; (void)pDesc;
    return AuroraStateObjectSize();
}

static VOID APIENTRY
AuroraCreateBlendState10(D3D10DDI_HDEVICE hDevice,
                         CONST D3D10_DDI_BLEND_DESC *pDesc,
                         D3D10DDI_HBLENDSTATE hBlendState,
                         D3D10DDI_HRTBLENDSTATE hRTBlendState)
{
    (void)pDesc; (void)hRTBlendState;
    AuroraStateObjectInit(hDevice, hBlendState.pDrvPrivate,
                          AURORA_STATEOBJ_BLEND, "CreateBlendState10");
}

static SIZE_T APIENTRY
AuroraCalcPrivateBlendStateSize10_1(D3D10DDI_HDEVICE hDevice,
                                    CONST D3D10_1_DDI_BLEND_DESC *pDesc)
{
    (void)hDevice; (void)pDesc;
    return AuroraStateObjectSize();
}

static VOID APIENTRY
AuroraCreateBlendState10_1(D3D10DDI_HDEVICE hDevice,
                           CONST D3D10_1_DDI_BLEND_DESC *pDesc,
                           D3D10DDI_HBLENDSTATE hBlendState,
                           D3D10DDI_HRTBLENDSTATE hRTBlendState)
{
    (void)pDesc; (void)hRTBlendState;
    AuroraStateObjectInit(hDevice, hBlendState.pDrvPrivate,
                          AURORA_STATEOBJ_BLEND, "CreateBlendState10_1");
}

static VOID APIENTRY
AuroraDestroyBlendState(D3D10DDI_HDEVICE hDevice,
                        D3D10DDI_HBLENDSTATE hBlendState)
{
    (void)hDevice;
    AuroraStateObjectDestroy(hBlendState.pDrvPrivate, AURORA_STATEOBJ_BLEND);
}

/* Depth-stencil state. */
static SIZE_T APIENTRY
AuroraCalcPrivateDepthStencilStateSize(D3D10DDI_HDEVICE hDevice,
                                       CONST D3D10_DDI_DEPTH_STENCIL_DESC *pDesc)
{
    (void)hDevice; (void)pDesc;
    return AuroraStateObjectSize();
}

static VOID APIENTRY
AuroraCreateDepthStencilState(D3D10DDI_HDEVICE hDevice,
                              CONST D3D10_DDI_DEPTH_STENCIL_DESC *pDesc,
                              D3D10DDI_HDEPTHSTENCILSTATE hState,
                              D3D10DDI_HRTDEPTHSTENCILSTATE hRTState)
{
    (void)pDesc; (void)hRTState;
    AuroraStateObjectInit(hDevice, hState.pDrvPrivate,
                          AURORA_STATEOBJ_DEPTHSTENCIL,
                          "CreateDepthStencilState");
}

static VOID APIENTRY
AuroraDestroyDepthStencilState(D3D10DDI_HDEVICE hDevice,
                               D3D10DDI_HDEPTHSTENCILSTATE hState)
{
    (void)hDevice;
    AuroraStateObjectDestroy(hState.pDrvPrivate, AURORA_STATEOBJ_DEPTHSTENCIL);
}

/* Rasterizer state. */
static SIZE_T APIENTRY
AuroraCalcPrivateRasterizerStateSize(D3D10DDI_HDEVICE hDevice,
                                     CONST D3D10_DDI_RASTERIZER_DESC *pDesc)
{
    (void)hDevice; (void)pDesc;
    return AuroraStateObjectSize();
}

static VOID APIENTRY
AuroraCreateRasterizerState(D3D10DDI_HDEVICE hDevice,
                            CONST D3D10_DDI_RASTERIZER_DESC *pDesc,
                            D3D10DDI_HRASTERIZERSTATE hState,
                            D3D10DDI_HRTRASTERIZERSTATE hRTState)
{
    (void)pDesc; (void)hRTState;
    AuroraStateObjectInit(hDevice, hState.pDrvPrivate,
                          AURORA_STATEOBJ_RASTERIZER, "CreateRasterizerState");
}

static VOID APIENTRY
AuroraDestroyRasterizerState(D3D10DDI_HDEVICE hDevice,
                             D3D10DDI_HRASTERIZERSTATE hState)
{
    (void)hDevice;
    AuroraStateObjectDestroy(hState.pDrvPrivate, AURORA_STATEOBJ_RASTERIZER);
}

/* Sampler. */
static SIZE_T APIENTRY
AuroraCalcPrivateSamplerSize(D3D10DDI_HDEVICE hDevice,
                             CONST D3D10_DDI_SAMPLER_DESC *pDesc)
{
    (void)hDevice; (void)pDesc;
    return AuroraStateObjectSize();
}

static VOID APIENTRY
AuroraCreateSampler(D3D10DDI_HDEVICE hDevice,
                    CONST D3D10_DDI_SAMPLER_DESC *pDesc,
                    D3D10DDI_HSAMPLER hSampler,
                    D3D10DDI_HRTSAMPLER hRTSampler)
{
    (void)pDesc; (void)hRTSampler;
    AuroraStateObjectInit(hDevice, hSampler.pDrvPrivate,
                          AURORA_STATEOBJ_SAMPLER, "CreateSampler");
}

static VOID APIENTRY
AuroraDestroySampler(D3D10DDI_HDEVICE hDevice, D3D10DDI_HSAMPLER hSampler)
{
    (void)hDevice;
    AuroraStateObjectDestroy(hSampler.pDrvPrivate, AURORA_STATEOBJ_SAMPLER);
}

/* The three width-shared pairs; blend is assigned per table because the desc
 * pointer types differ (see above). */
#define AURORA_UMD_FILL_STATE_OBJECT_ENTRIES(pFuncs)                          \
    do {                                                                      \
        (pFuncs)->pfnCalcPrivateDepthStencilStateSize =                       \
            AuroraCalcPrivateDepthStencilStateSize;                           \
        (pFuncs)->pfnCreateDepthStencilState  = AuroraCreateDepthStencilState;\
        (pFuncs)->pfnDestroyDepthStencilState = AuroraDestroyDepthStencilState;\
        (pFuncs)->pfnCalcPrivateRasterizerStateSize =                         \
            AuroraCalcPrivateRasterizerStateSize;                             \
        (pFuncs)->pfnCreateRasterizerState  = AuroraCreateRasterizerState;    \
        (pFuncs)->pfnDestroyRasterizerState = AuroraDestroyRasterizerState;   \
        (pFuncs)->pfnCalcPrivateSamplerSize = AuroraCalcPrivateSamplerSize;   \
        (pFuncs)->pfnCreateSampler  = AuroraCreateSampler;                    \
        (pFuncs)->pfnDestroySampler = AuroraDestroySampler;                   \
        (pFuncs)->pfnDestroyBlendState = AuroraDestroyBlendState;             \
    } while (0)

/* The seven entries below are the ones whose *correct* implementation does not
 * depend on a backend, so they are the same in both tables.  The macro keeps
 * the two fill functions from drifting apart, which matters because a slot
 * implemented in one table and trapped in the other would behave differently
 * depending only on which DDI version the runtime happened to negotiate.
 *
 * Everything else -- every draw, dispatch, resource, view, shader, query and
 * map entry point -- stays a trap until the WDDM render miniport lands and the
 * backend can allocate and submit.  See umd/README.md. */
#define AURORA_UMD_FILL_BACKEND_FREE_ENTRIES(pFuncs)                    \
    do {                                                                \
        (pFuncs)->pfnDestroyDevice = AuroraUmdDestroyDevice;            \
        (pFuncs)->pfnCheckFormatSupport = AuroraCheckFormatSupport;     \
        (pFuncs)->pfnCheckMultisampleQualityLevels =                    \
            AuroraCheckMultisampleQualityLevels;                        \
        (pFuncs)->pfnCheckCounterInfo = AuroraCheckCounterInfo;         \
        (pFuncs)->pfnCheckCounter = AuroraCheckCounter;                 \
        (pFuncs)->pfnSetTextFilterSize = AuroraSetTextFilterSize;       \
    } while (0)

VOID
AuroraUmdFillDeviceFuncs10(AuroraDevice *pDevice, D3D10DDI_DEVICEFUNCS *pFuncs)
{
    if (pDevice == NULL || pFuncs == NULL)
        return;

    /* Trap-fill first so no slot can be left NULL by an omission below. */
    AuroraUmdFillDeviceFuncTraps10(pFuncs);

    AURORA_UMD_FILL_BACKEND_FREE_ENTRIES(pFuncs);
    AURORA_UMD_FILL_STATE_OBJECT_ENTRIES(pFuncs);
    pFuncs->pfnCalcPrivateBlendStateSize = AuroraCalcPrivateBlendStateSize10;
    pFuncs->pfnCreateBlendState          = AuroraCreateBlendState10;
    pFuncs->pfnRelocateDeviceFuncs = AuroraRelocateDeviceFuncs10;

    /* Checked here, not trusted to review: a silent destructor is correct only
     * while its constructor is also a stub.  See AuroraUmdTrapDestroyVoid. */
    if (!AuroraUmdCheckDestroyPairing10(pFuncs))
        AuroraUmdReportError(AuroraDeviceHandle(pDevice), E_UNEXPECTED);
}

VOID
AuroraUmdFillDeviceFuncs11(AuroraDevice *pDevice, D3D11DDI_DEVICEFUNCS *pFuncs)
{
    if (pDevice == NULL || pFuncs == NULL)
        return;

    AuroraUmdFillDeviceFuncTraps11(pFuncs);

    AURORA_UMD_FILL_BACKEND_FREE_ENTRIES(pFuncs);
    AURORA_UMD_FILL_STATE_OBJECT_ENTRIES(pFuncs);
    pFuncs->pfnCalcPrivateBlendStateSize = AuroraCalcPrivateBlendStateSize10_1;
    pFuncs->pfnCreateBlendState          = AuroraCreateBlendState10_1;
    pFuncs->pfnRelocateDeviceFuncs = AuroraRelocateDeviceFuncs11;

    if (!AuroraUmdCheckDestroyPairing11(pFuncs))
        AuroraUmdReportError(AuroraDeviceHandle(pDevice), E_UNEXPECTED);
}
