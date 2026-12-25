/* SPDX-License-Identifier: MIT */
/*
 * Windowed triangle throughput probe.
 *
 * Renders a real shaded triangle (not a clear) into a WINDOWED swapchain and
 * reports average FPS every second.  Windowed means DWM composites the result,
 * so this measures the whole practical path an ordinary app takes: shader
 * execution, rasterisation, swapchain rotation and DWM handoff.
 *
 * Two swap effects are selectable because they take different routes:
 *   FLIP (DXGI_SWAP_EFFECT_FLIP_DISCARD) - back buffers are shared with DWM and
 *        DWM composes straight from them, no copy.
 *   BLT  (DXGI_SWAP_EFFECT_DISCARD)      - the runtime copies into DWM's
 *        redirection surface on every Present.
 * BLT is therefore expected to be slower; if it is not, the flip path is not
 * actually flipping.
 *
 * Usage: triwin.exe [seconds] [mode 0=flip 1=blt] [syncinterval]
 */
#define COBJMACROS
#include <windows.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <stdio.h>
#include <string.h>

typedef HRESULT (WINAPI *PFN_D3DCOMPILE)(
    LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO *, ID3DInclude *,
    LPCSTR, LPCSTR, UINT, UINT, ID3DBlob **, ID3DBlob **);

static const char *g_hlsl =
    "struct VSOut { float4 pos : SV_Position; float3 col : COLOR; };\n"
    "cbuffer Cb : register(b0) { float4 spin; };\n"
    "VSOut VSMain(uint id : SV_VertexID) {\n"
    "  float2 p[3] = { float2(0.0, 0.8), float2(0.8, -0.7), float2(-0.8, -0.7) };\n"
    "  float3 c[3] = { float3(1,0,0), float3(0,1,0), float3(0,0,1) };\n"
    "  float s = sin(spin.x), co = cos(spin.x);\n"
    "  float2 q = float2(p[id].x*co - p[id].y*s, p[id].x*s + p[id].y*co);\n"
    "  VSOut o; o.pos = float4(q, 0, 1); o.col = c[id]; return o;\n"
    "}\n"
    "float4 PSMain(VSOut i) : SV_Target { return float4(i.col, 1); }\n";

static const char *hrn(HRESULT hr)
{
    switch ((unsigned long)hr) {
    case 0x00000000ul: return "S_OK";
    case 0x887a0001ul: return "DXGI_ERROR_INVALID_CALL";
    case 0x887a0004ul: return "DXGI_ERROR_UNSUPPORTED";
    case 0x887a0005ul: return "DXGI_ERROR_DEVICE_REMOVED";
    case 0x887a0006ul: return "DXGI_ERROR_DEVICE_HUNG";
    case 0x887a0007ul: return "DXGI_ERROR_DEVICE_RESET";
    case 0x80004005ul: return "E_FAIL";
    case 0x80070057ul: return "E_INVALIDARG";
    default: return "?";
    }
}

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    int seconds = (argc > 1) ? atoi(argv[1]) : 10;
    int blt     = (argc > 2) ? atoi(argv[2]) : 0;
    UINT sync   = (argc > 3) ? (UINT)atoi(argv[3]) : 0u;

    HMODULE dc = LoadLibraryA("D3DCompiler_47.dll");
    PFN_D3DCOMPILE pD3DCompile = dc ? (PFN_D3DCOMPILE)(void *)GetProcAddress(dc, "D3DCompile") : NULL;
    if (!pD3DCompile) { printf("FAIL: no D3DCompile\n"); return 1; }

    IDXGIFactory2 *factory = NULL;
    HRESULT hr = CreateDXGIFactory1(&IID_IDXGIFactory2, (void **)&factory);
    if (FAILED(hr)) { printf("CreateDXGIFactory1 hr=0x%08lx\n", (unsigned long)hr); return 1; }
    IDXGIAdapter1 *use = NULL;
    (void)IDXGIFactory2_EnumAdapters1(factory, 0, &use);
    if (use) {
        DXGI_ADAPTER_DESC1 ad;
        if (FAILED(IDXGIAdapter1_GetDesc1(use, &ad)) ||
            (ad.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) {
            printf("FAIL: no hardware adapter\n");
            return 1;
        }
        printf("adapter0 %ls\n", ad.Description);
    }

    ID3D11Device *dev = NULL; ID3D11DeviceContext *ctx = NULL;
    D3D_FEATURE_LEVEL fl = 0;
    D3D_FEATURE_LEVEL want[2] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
    hr = D3D11CreateDevice((IDXGIAdapter *)use,
                           use ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE,
                           NULL, 0, want, 2, D3D11_SDK_VERSION, &dev, &fl, &ctx);
    printf("D3D11CreateDevice hr=0x%08lx %s fl=0x%x\n", (unsigned long)hr, hrn(hr), (unsigned)fl);
    if (FAILED(hr)) return 2;

    ID3DBlob *vs = NULL, *ps = NULL, *err = NULL;
    hr = pD3DCompile(g_hlsl, strlen(g_hlsl), "t", NULL, NULL, "VSMain", "vs_5_0", 0, 0, &vs, &err);
    if (FAILED(hr)) { printf("VS compile hr=0x%08lx %s\n", (unsigned long)hr,
                             err ? (const char *)ID3D10Blob_GetBufferPointer(err) : ""); return 3; }
    hr = pD3DCompile(g_hlsl, strlen(g_hlsl), "t", NULL, NULL, "PSMain", "ps_5_0", 0, 0, &ps, &err);
    if (FAILED(hr)) { printf("PS compile hr=0x%08lx\n", (unsigned long)hr); return 3; }
    ID3D11VertexShader *vso = NULL; ID3D11PixelShader *pso = NULL;
    hr = ID3D11Device_CreateVertexShader(dev, ID3D10Blob_GetBufferPointer(vs), ID3D10Blob_GetBufferSize(vs), NULL, &vso);
    if (FAILED(hr)) return 3;
    hr = ID3D11Device_CreatePixelShader(dev, ID3D10Blob_GetBufferPointer(ps), ID3D10Blob_GetBufferSize(ps), NULL, &pso);

    if (FAILED(hr)) return 3;
    D3D11_BUFFER_DESC cbd = {0};
    cbd.ByteWidth = 16; cbd.Usage = D3D11_USAGE_DYNAMIC;
    cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER; cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    ID3D11Buffer *cb = NULL;
    hr = ID3D11Device_CreateBuffer(dev, &cbd, NULL, &cb);
    if (FAILED(hr)) return 3;

    WNDCLASSA wc = {0};
    wc.lpfnWndProc = DefWindowProcA;
    wc.hInstance = GetModuleHandleA(NULL);
    wc.lpszClassName = "AuroraTriWin";
    RegisterClassA(&wc);
    const int W = 1024, H = 768;
    HWND hwnd = CreateWindowExA(0, "AuroraTriWin", "AuroraTriWin",
                                WS_OVERLAPPEDWINDOW, 40, 40, W, H,
                                NULL, NULL, wc.hInstance, NULL);
    if (!hwnd) return 4;
    ShowWindow(hwnd, SW_SHOW);

    DXGI_SWAP_CHAIN_DESC1 d = {0};
    d.Width = W; d.Height = H;
    d.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    d.SampleDesc.Count = 1;
    d.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    d.BufferCount = blt ? 1 : 2;
    d.SwapEffect = blt ? DXGI_SWAP_EFFECT_DISCARD : DXGI_SWAP_EFFECT_FLIP_DISCARD;
    IDXGISwapChain1 *sc = NULL;
    hr = IDXGIFactory2_CreateSwapChainForHwnd(factory, (IUnknown *)dev, hwnd, &d, NULL, NULL, &sc);
    printf("swapchain %s %dx%d buffers=%u sync=%u hr=0x%08lx %s\n",
           blt ? "BLT(DISCARD)" : "FLIP_DISCARD", W, H, d.BufferCount, sync,
           (unsigned long)hr, hrn(hr));
    if (FAILED(hr)) return 4;

    ID3D11Texture2D *bb = NULL; ID3D11RenderTargetView *rtv = NULL;
    hr = IDXGISwapChain1_GetBuffer(sc, 0, &IID_ID3D11Texture2D, (void **)&bb);
    if (SUCCEEDED(hr)) hr = ID3D11Device_CreateRenderTargetView(dev, (ID3D11Resource *)bb, NULL, &rtv);
    printf("rtv hr=0x%08lx %s\n", (unsigned long)hr, hrn(hr));
    if (FAILED(hr)) return 5;

    D3D11_VIEWPORT vp = { 0.0f, 0.0f, (float)W, (float)H, 0.0f, 1.0f };
    LARGE_INTEGER freq, t0, tsec, now;
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&t0); tsec = t0;
    long long frames = 0, frames_this_sec = 0, sec = 0, present_fail = 0;
    HRESULT last_fail = S_OK;

    for (;;) {
        QueryPerformanceCounter(&now);
        double elapsed = (double)(now.QuadPart - t0.QuadPart) / (double)freq.QuadPart;
        if (elapsed >= (double)seconds) break;

        float ang = (float)elapsed * 1.5f;
        D3D11_MAPPED_SUBRESOURCE m = {0};
        if (SUCCEEDED(ID3D11DeviceContext_Map(ctx, (ID3D11Resource *)cb, 0,
                                              D3D11_MAP_WRITE_DISCARD, 0, &m))) {
            float v[4] = { ang, 0, 0, 0 };
            memcpy(m.pData, v, sizeof(v));
            ID3D11DeviceContext_Unmap(ctx, (ID3D11Resource *)cb, 0);
        } else {
            printf("FAIL: dynamic buffer Map (frame %lld)\n", frames);
            return 6;
        }
        const float clear[4] = { 0.125f, 0.125f, 0.25f, 1.0f };
        ID3D11DeviceContext_ClearRenderTargetView(ctx, rtv, clear);
        ID3D11DeviceContext_OMSetRenderTargets(ctx, 1, &rtv, NULL);
        ID3D11DeviceContext_RSSetViewports(ctx, 1, &vp);
        ID3D11DeviceContext_IASetPrimitiveTopology(ctx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ID3D11DeviceContext_IASetInputLayout(ctx, NULL);
        ID3D11DeviceContext_VSSetShader(ctx, vso, NULL, 0);
        ID3D11DeviceContext_VSSetConstantBuffers(ctx, 0, 1, &cb);
        ID3D11DeviceContext_PSSetShader(ctx, pso, NULL, 0);
        ID3D11DeviceContext_Draw(ctx, 3, 0);

        HRESULT ph = IDXGISwapChain1_Present(sc, sync, 0);
        if (FAILED(ph)) { present_fail++; last_fail = ph;
                          printf("Present FAILED hr=0x%08lx %s (frame %lld)\n",
                                 (unsigned long)ph, hrn(ph), frames); break; }
        frames++; frames_this_sec++;

        QueryPerformanceCounter(&now);
        double since = (double)(now.QuadPart - tsec.QuadPart) / (double)freq.QuadPart;
        if (since >= 1.0) {
            sec++;
            printf("t=%llds fps=%.1f (frames=%lld total=%lld)\n",
                   sec, (double)frames_this_sec / since, frames_this_sec, frames);
            frames_this_sec = 0; tsec = now;
        }
        MSG msg;
        while (PeekMessageA(&msg, NULL, 0, 0, PM_REMOVE)) { TranslateMessage(&msg); DispatchMessageA(&msg); }
    }

    QueryPerformanceCounter(&now);
    double total = (double)(now.QuadPart - t0.QuadPart) / (double)freq.QuadPart;
    printf("SUMMARY mode=%s sync=%u frames=%lld seconds=%.2f avg_fps=%.1f present_fail=%lld last=0x%08lx\n",
           blt ? "BLT" : "FLIP", sync, frames, total,
           total > 0 ? (double)frames / total : 0.0, present_fail, (unsigned long)last_fail);
    if (!frames || present_fail || FAILED(ID3D11Device_GetDeviceRemovedReason(dev)))
        return 7;
    return 0;
}
