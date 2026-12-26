/* SPDX-License-Identifier: MIT */
/*
 * d3d11clear -- the smallest Direct3D 11 proof on a chosen adapter: clear,
 * copy, read back, count.
 *
 * Through Microsoft's System32 runtime (never an app-local d3d11.dll or
 * dxgi.dll): create a device on the chosen DXGI adapter, clear a 64x64
 * R8G8B8A8_UNORM render target (4096 texels) to an exactly representable
 * colour, CopyResource it to a STAGING texture, Map that for reading, and
 * count the texels equal to the clear colour. A pass is 4096/4096. The colour
 * is k/255 per channel, so UNORM8 conversion is exact on any implementation:
 * R 0x10, G 0x80, B 0xe0, A 0xff (texel bytes 10 80 e0 ff).
 *
 * After device creation (or its failure) one "identity:" line (d3dident.h)
 * names the adapter's LUID, description, kernel driver and the DX11 user-mode
 * driver the runtime loaded, then a "modules:" line. On the MacBook Air M4
 * that tells Glass's AppleAgxWddm adapter from agx16kmd's.
 *
 * usage: d3d11clear [--adapter NAME] [--luid HIGH:LOW] [--warp]
 *   --adapter NAME   the first DXGI adapter whose description contains NAME
 *                    (ASCII case-insensitive), e.g. --adapter AppleAgxWddm
 *   --luid HIGH:LOW  the DXGI adapter with this LUID (hex, as vkprobe prints)
 *   --warp           control run on Microsoft's WARP (proves the probe)
 *   no choice        the default adapter (DXGI adapter 0)
 *
 * Exit codes: 0 pass (4096/4096), 2 a DLL failed to load, 3 a missing export,
 * 4 a D3D11/DXGI call failed, 5 texels differ, 6 no adapter matched.
 */
#define WIN32_LEAN_AND_MEAN
#define COBJMACROS
#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "d3dident.h"

#define DIM 64u
#define TEXELS (DIM * DIM)
#define CLEAR_R 0x10u
#define CLEAR_G 0x80u
#define CLEAR_B 0xe0u
#define CLEAR_A 0xffu

typedef HRESULT (WINAPI *PFN_CreateDXGIFactory1_)(REFIID, void **);

static int fail_hr(const char *what, HRESULT hr)
{
    printf("FAIL %s hr=0x%08lx\n", what, (unsigned long)hr);
    return 4;
}

int main(int argc, char **argv)
{
    struct d3dident_pick pick;
    int warp = 0;
    HMODULE hDxgi, hD3d11;
    PFN_CreateDXGIFactory1_ pCreateFactory;
    PFN_D3D11_CREATE_DEVICE pCreateDevice;
    IDXGIFactory1 *factory = NULL;
    IDXGIAdapter1 *adapter = NULL;
    DXGI_ADAPTER_DESC1 chosen;
    ID3D11Device *dev = NULL;
    ID3D11DeviceContext *ctx = NULL;
    ID3D11Texture2D *rt = NULL, *staging = NULL;
    ID3D11RenderTargetView *rtv = NULL;
    D3D11_TEXTURE2D_DESC td;
    D3D11_MAPPED_SUBRESOURCE map;
    D3D_FEATURE_LEVEL got = 0;
    const D3D_FEATURE_LEVEL want[] = {
        D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0,
    };
    const FLOAT colour[4] = {
        (FLOAT)CLEAR_R / 255.0f, (FLOAT)CLEAR_G / 255.0f,
        (FLOAT)CLEAR_B / 255.0f, (FLOAT)CLEAR_A / 255.0f,
    };
    const UINT expect = CLEAR_R | CLEAR_G << 8 | CLEAR_B << 16 | CLEAR_A << 24;
    UINT equal = 0, bad_index = 0, bad_value = 0;
    int have_bad = 0;
    HRESULT hr;

    setvbuf(stdout, NULL, _IONBF, 0);
    memset(&pick, 0, sizeof pick);
    memset(&chosen, 0, sizeof chosen);
    for (int i = 1; i < argc; i++) {
        int took = d3dident_take_arg(argc, argv, &i, &pick);
        if (took < 0) return 6;
        if (took) continue;
        if (!strcmp(argv[i], "--warp")) warp = 1;
        else { printf("FAIL unknown option: %s\n", argv[i]); return 6; }
    }
    if (warp && d3dident_any(&pick)) {
        printf("FAIL --warp takes no adapter choice\n");
        return 6;
    }
    printf("== d3d11clear: %s, %ux%u R8G8B8A8_UNORM, clear to 0x%08x ==\n",
           warp ? "CONTROL, Microsoft WARP" : "System32 D3D11 runtime", DIM, DIM, expect);

    /* System32 only: an app-local d3d11.dll/dxgi.dll beside the program must
     * not stand in for the runtime that loads the adapter's UMD. */
    hDxgi = LoadLibraryExA("dxgi.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    hD3d11 = LoadLibraryExA("d3d11.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!hDxgi || !hD3d11) {
        printf("FAIL LoadLibrary(System32 %s) err=%lu\n", hDxgi ? "d3d11.dll" : "dxgi.dll",
               (unsigned long)GetLastError());
        return 2;
    }
    pCreateFactory = (PFN_CreateDXGIFactory1_)(void *)GetProcAddress(hDxgi, "CreateDXGIFactory1");
    pCreateDevice = (PFN_D3D11_CREATE_DEVICE)(void *)GetProcAddress(hD3d11, "D3D11CreateDevice");
    if (!pCreateFactory || !pCreateDevice) {
        printf("FAIL missing export\n");
        return 3;
    }

    if (!warp) {
        d3dident_print_pick(&pick);
        hr = pCreateFactory(&IID_IDXGIFactory1, (void **)&factory);
        if (FAILED(hr)) return fail_hr("CreateDXGIFactory1", hr);
        for (UINT i = 0;; i++) {
            IDXGIAdapter1 *candidate = NULL;
            DXGI_ADAPTER_DESC1 d;

            if (IDXGIFactory1_EnumAdapters1(factory, i, &candidate) != S_OK)
                break;
            memset(&d, 0, sizeof d);
            IDXGIAdapter1_GetDesc1(candidate, &d);
            printf("adapter %u: %ls | vendor 0x%04x device 0x%04x | luid %08lx:%08lx | flags 0x%x\n",
                   i, d.Description, (unsigned)d.VendorId, (unsigned)d.DeviceId,
                   (unsigned long)d.AdapterLuid.HighPart, (unsigned long)d.AdapterLuid.LowPart,
                   (unsigned)d.Flags);
            if (!adapter && (d3dident_any(&pick) ? d3dident_matches(&pick, &d) : i == 0)) {
                adapter = candidate;
                chosen = d;
            } else {
                IDXGIAdapter1_Release(candidate);
            }
        }
        IDXGIFactory1_Release(factory);
        if (!adapter) {
            printf("FAIL no DXGI adapter%s\n", d3dident_any(&pick) ? " matches the choice" : "");
            return 6;
        }
        hr = pCreateDevice((IDXGIAdapter *)adapter, D3D_DRIVER_TYPE_UNKNOWN, NULL, 0, want,
                           3, D3D11_SDK_VERSION, &dev, &got, &ctx);
        d3dident_print(&chosen, D3DIDENT_UMD_DX11);
        d3dident_print_modules();
    } else {
        hr = pCreateDevice(NULL, D3D_DRIVER_TYPE_WARP, NULL, 0, want, 3, D3D11_SDK_VERSION,
                           &dev, &got, &ctx);
    }
    if (FAILED(hr) || !dev || !ctx) return fail_hr("D3D11CreateDevice", hr);
    printf("device: created, feature level %u.%u\n", (unsigned)(got >> 12) & 0xfu,
           (unsigned)(got >> 8) & 0xfu);

    memset(&td, 0, sizeof td);
    td.Width = DIM;
    td.Height = DIM;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET;
    hr = ID3D11Device_CreateTexture2D(dev, &td, NULL, &rt);
    if (FAILED(hr)) return fail_hr("CreateTexture2D(render target)", hr);
    hr = ID3D11Device_CreateRenderTargetView(dev, (ID3D11Resource *)rt, NULL, &rtv);
    if (FAILED(hr)) return fail_hr("CreateRenderTargetView", hr);
    td.Usage = D3D11_USAGE_STAGING;
    td.BindFlags = 0;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    hr = ID3D11Device_CreateTexture2D(dev, &td, NULL, &staging);
    if (FAILED(hr)) return fail_hr("CreateTexture2D(staging)", hr);

    ID3D11DeviceContext_ClearRenderTargetView(ctx, rtv, colour);
    ID3D11DeviceContext_CopyResource(ctx, (ID3D11Resource *)staging, (ID3D11Resource *)rt);
    printf("clear + CopyResource: recorded\n");

    /* Map without DO_NOT_WAIT waits for the copy to finish on the GPU. */
    hr = ID3D11DeviceContext_Map(ctx, (ID3D11Resource *)staging, 0, D3D11_MAP_READ, 0, &map);
    if (FAILED(hr)) return fail_hr("Map(staging)", hr);
    if (map.pData == NULL || map.RowPitch < DIM * 4u) {
        printf("FAIL Map returned data=%p row pitch %u\n", map.pData, (unsigned)map.RowPitch);
        return 4;
    }
    for (UINT y = 0; y < DIM; y++) {
        const unsigned char *row = (const unsigned char *)map.pData + (size_t)y * map.RowPitch;
        for (UINT x = 0; x < DIM; x++) {
            const unsigned char *t = row + 4u * x;
            UINT v = (UINT)t[0] | (UINT)t[1] << 8 | (UINT)t[2] << 16 | (UINT)t[3] << 24;
            if (v == expect) {
                equal++;
            } else if (!have_bad) {
                have_bad = 1;
                bad_index = y * DIM + x;
                bad_value = v;
            }
        }
    }
    ID3D11DeviceContext_Unmap(ctx, (ID3D11Resource *)staging, 0);
    printf("texels equal to the clear colour: %u/%u (row pitch %u)\n", equal, TEXELS,
           (unsigned)map.RowPitch);
    if (equal != TEXELS) {
        if (have_bad)
            printf("first other texel: #%u (x %u, y %u) = 0x%08x\n", bad_index,
                   bad_index % DIM, bad_index / DIM, bad_value);
        printf("FAIL d3d11clear %u/%u\n", equal, TEXELS);
        return 5;
    }
    printf("PASS d3d11clear %u/%u\n", equal, TEXELS);

    ID3D11Texture2D_Release(staging);
    ID3D11RenderTargetView_Release(rtv);
    ID3D11Texture2D_Release(rt);
    ID3D11DeviceContext_Release(ctx);
    ID3D11Device_Release(dev);
    if (adapter)
        IDXGIAdapter1_Release(adapter);
    return 0;
}
