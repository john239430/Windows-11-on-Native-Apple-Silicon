// SPDX-License-Identifier: MIT
// Windowed, vsynced hardware presentation. No WARP fallback or driver changes.
#include <windows.h>
#include <d3d11.h>
#include <dwmapi.h>
#include <wrl/client.h>
#include <cmath>
#include <cstdio>
#include <algorithm>
#include <vector>
using Microsoft::WRL::ComPtr;
static int failed(const char *step, HRESULT hr, ID3D11Device *device) {
    std::printf("%s failed 0x%08lx, device status 0x%08lx\n", step,
                (unsigned long)hr, (unsigned long)(device ? device->GetDeviceRemovedReason() : hr));
    return 1;
}
int main() {
    SetProcessDPIAware();
    const int sw = GetSystemMetrics(SM_CXSCREEN), sh = GetSystemMetrics(SM_CYSCREEN);
    const int w = sw / 2, h = sh / 2;
    HWND win = CreateWindowExW(0,L"STATIC",L"J316s frame check - Esc to stop",
        WS_VISIBLE|WS_CAPTION|WS_SYSMENU|WS_CLIPSIBLINGS,sw/4,sh/4,w,h,
        nullptr,nullptr,GetModuleHandleW(nullptr),nullptr);
    if (!win) return 1;
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    ComPtr<IDXGISwapChain> chain;
    ComPtr<ID3D11Texture2D> back;
    ComPtr<ID3D11RenderTargetView> target;
    DXGI_SWAP_CHAIN_DESC d={};
    d.BufferDesc.Format=DXGI_FORMAT_B8G8R8A8_UNORM;
    d.SampleDesc.Count=1;
    d.BufferUsage=DXGI_USAGE_RENDER_TARGET_OUTPUT;
    d.BufferCount=2; d.OutputWindow=win; d.Windowed=TRUE;
    d.SwapEffect=DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
#define VERIFY(x) do { HRESULT hr=(x); if(FAILED(hr)) return failed(#x,hr,dev.Get()); } while(0)
    VERIFY(D3D11CreateDeviceAndSwapChain(nullptr,D3D_DRIVER_TYPE_HARDWARE,
        nullptr,D3D11_CREATE_DEVICE_BGRA_SUPPORT,nullptr,0,D3D11_SDK_VERSION,&d,
        &chain,&dev,nullptr,&ctx));
    VERIFY(chain->GetBuffer(0,IID_PPV_ARGS(&back)));
    VERIFY(dev->CreateRenderTargetView(back.Get(),nullptr,&target));
    DWM_TIMING_INFO start={}, end={}; start.cbSize=end.cbSize=sizeof(start);
    LARGE_INTEGER freq,now,prev;
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&prev);
    auto begin=prev.QuadPart;
    std::vector<double> ms; ms.reserve(16000);
    bool measured=false;
    for (;;) {
        MSG msg;
        while(PeekMessageW(&msg,nullptr,0,0,PM_REMOVE)) {
            TranslateMessage(&msg); DispatchMessageW(&msg);
        }
        if (!IsWindow(win) || (GetAsyncKeyState(VK_ESCAPE)&0x8000)) return 2;
        double t=(prev.QuadPart-begin)/(double)freq.QuadPart;
        if(t>=62) break;
        if(t>=2 && !measured){
            measured=true;
            VERIFY(DwmGetCompositionTimingInfo(nullptr,&start));
        }
        SetWindowPos(win,nullptr,sw/4+(int)(sw*0.17*sin(t*2.7)),
            sh/4+(int)(sh*0.14*sin(t*3.1)),0,0,SWP_NOZORDER|SWP_NOSIZE|SWP_NOACTIVATE);
        float color[]={0.06f,0.25f+0.05f*(float)sin(t),0.47f,1};
        ctx->ClearRenderTargetView(target.Get(),color);
        HRESULT hr=chain->Present(1,0);
        if(hr!=S_OK) return failed("Present",hr,dev.Get());
        QueryPerformanceCounter(&now);
        if(measured) ms.push_back(1000.*(now.QuadPart-prev.QuadPart)/freq.QuadPart);
        prev=now;
    }
    VERIFY(dev->GetDeviceRemovedReason());
    VERIFY(DwmGetCompositionTimingInfo(nullptr,&end));
    if(ms.empty() || end.cFramesDropped<start.cFramesDropped ||
       end.cFramesMissed<start.cFramesMissed) return 3;
    std::sort(ms.begin(),ms.end());
    std::printf("60s hardware Present intervals (ms), frames=%zu p50=%.2f p95=%.2f p99=%.2f max=%.2f over50=%zu\n",
       ms.size(),ms[ms.size()/2],ms[(ms.size()-1)*95/100],ms[(ms.size()-1)*99/100],
       ms.back(),(size_t)(ms.end()-std::upper_bound(ms.begin(),ms.end(),50.0)));
    std::printf("DWM desktop counters dropped=%llu missed=%llu\n",
       (unsigned long long)(end.cFramesDropped-start.cFramesDropped),
       (unsigned long long)(end.cFramesMissed-start.cFramesMissed));
    return 0;
}
