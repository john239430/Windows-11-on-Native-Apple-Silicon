/* SPDX-License-Identifier: MIT */
/* Keep the pinned DDI entrypoint unit intact. Its adapter GetCaps reports
 * TileBasedDeferredRenderer = FALSE, which causes Windows Direct2D on
 * D3D_FEATURE_LEVEL_11_1 to enable 16x Target-Independent Rasterization
 * (ForcedSampleCount = 4 / 16 into TIRCoverageMaskTexture normalized by 1/16).
 * Apple AGX is a TBDR GPU with max 4x MSAA and no mixed-sample RTV TIR, so
 * 16x TIR produces 1-bit coverage (1/16 = 6.25% opacity) on stroked vector
 * icons, rounded-rectangle borders, and drop shadow masks. Reporting
 * TileBasedDeferredRenderer = TRUE reflects the AGX hardware and directs
 * Direct2D onto its TBDR analytic-AA path instead of TIR. */

#include "triton.h"
#include "triton_log.h"
#include "npt_common.h"
#include "tritonBridge.h"
#include "tritonDxgi.h"
#include "tritonFirstDraw.h"
#include "tritonKif.h"
#include "tritonPresent.h"
#include "tritonVideo.h"

#pragma push_macro("__declspec")
#undef __declspec
#define __declspec(x) static
#define OpenAdapter10_2 tritonOpenAdapter10_2Vendor
#include "../vendor/triton/tritonDDI.c"
#undef OpenAdapter10_2
#pragma pop_macro("__declspec")

static HRESULT APIENTRY
tritonGetCapsAurora(D3D10DDI_HADAPTER hAdapter,
                    const D3D10_2DDIARG_GETCAPS *pArgs)
{
    HRESULT hr = tritonGetCaps(hAdapter, pArgs);
    if (SUCCEEDED(hr) && pArgs != NULL && pArgs->pData != NULL &&
        pArgs->Type == D3D11_1DDICAPS_ARCHITECTURE_INFO &&
        pArgs->DataSize >= sizeof(D3D11_1DDI_ARCHITECTURE_INFO_DATA)) {
        D3D11_1DDI_ARCHITECTURE_INFO_DATA *pCaps =
            (D3D11_1DDI_ARCHITECTURE_INFO_DATA *)pArgs->pData;
        pCaps->TileBasedDeferredRenderer = TRUE;
    }
    return hr;
}

__declspec(dllexport)
HRESULT APIENTRY
OpenAdapter10_2(D3D10DDIARG_OPENADAPTER *pOpenData)
{
    HRESULT hr = tritonOpenAdapter10_2Vendor(pOpenData);
    if (SUCCEEDED(hr) && pOpenData != NULL &&
        pOpenData->pAdapterFuncs_2 != NULL) {
        pOpenData->pAdapterFuncs_2->pfnGetCaps = tritonGetCapsAurora;
    }
    return hr;
}
