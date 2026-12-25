// SPDX-License-Identifier: MIT
#include <d3d11_1.h>
#include <d2d1_1.h>
#include <d3dcompiler.h>
#include <cstdio>
#include <wrl/client.h>
using Microsoft::WRL::ComPtr;
#define CHECK(x) do { HRESULT hr_ = (x); if (FAILED(hr_)) { printf("FAIL %s: %08lx\n", #x, hr_); return 1; } } while (0)
static int probe(ID3D11Device *d, ID3D11DeviceContext1 *c, DXGI_FORMAT fmt, unsigned bpp) {
    D3D11_TEXTURE2D_DESC t = {};
    t.Width=257; t.Height=113; t.ArraySize=t.MipLevels=t.SampleDesc.Count=1;
    t.Format=fmt; t.BindFlags=D3D11_BIND_RENDER_TARGET|D3D11_BIND_SHADER_RESOURCE;
    ComPtr<ID3D11Texture2D> texture, staging;
    ComPtr<ID3D11RenderTargetView> rtv;
    printf("DXGI %d ", (int)fmt);
    CHECK(d->CreateTexture2D(&t,nullptr,&texture));
    CHECK(d->CreateRenderTargetView(texture.Get(),nullptr,&rtv));
    t.Usage=D3D11_USAGE_STAGING; t.BindFlags=0; t.CPUAccessFlags=D3D11_CPU_ACCESS_READ;
    CHECK(d->CreateTexture2D(&t,nullptr,&staging));
    const float white[]={1,1,1,1}, black[]={0,0,0,0};
    unsigned long long outside=0, inside=0;
    for(int pass=0;pass<24;pass++) {
        D3D11_RECT r[]={{13+pass,9,73+pass,26},{157,41+pass,200,62+pass}};
        int n=1+(pass&1);
        c->ClearRenderTargetView(rtv.Get(),white);
        c->Flush();
        c->DiscardView1(rtv.Get(),r,n);
        c->ClearView(rtv.Get(),black,r,n);
        c->CopyResource(staging.Get(),texture.Get());
        D3D11_MAPPED_SUBRESOURCE m={};
        CHECK(c->Map(staging.Get(),0,D3D11_MAP_READ,0,&m));
        for(int y=0;y<(int)t.Height;y++) for(int x=0;x<(int)t.Width;x++) {
            bool changed=false;
            for(int i=0;i<n;i++) changed |= x>=r[i].left && x<r[i].right && y>=r[i].top && y<r[i].bottom;
            auto p=(const unsigned char*)m.pData+y*m.RowPitch+x*bpp;
            for(unsigned k=0;k<bpp;k++) if (p[k]!=(changed?0:255)) (changed?inside:outside)++;
        }
        c->Unmap(staging.Get(),0);
    }
    printf("outside=%llu inside=%llu\n",outside,inside);
    return (outside||inside)?1:0;
}
// Exercise pitch handling, partial updates across many submissions, and an
// independent D3D11 process opening the same allocation by legacy shared handle.
#include <cstdlib>
#include <cstring>
#include <vector>
constexpr UINT width = 257, height = 113;
static int verify(ID3D11Device *d, ID3D11DeviceContext *c, ID3D11Texture2D *src,
                  DXGI_FORMAT fmt, UINT bpp, const unsigned char *expected, UINT pitch) {
    D3D11_TEXTURE2D_DESC t{};
    src->GetDesc(&t);
    if (t.Width != width || t.Height != height || t.Format != fmt) {
        printf("Descriptor mismatch, expected format %d, got %d\n", fmt, t.Format);
        return 1;
    }
    ComPtr<ID3D11Texture2D> read;
    t.Usage=D3D11_USAGE_STAGING;
    t.BindFlags=t.MiscFlags=0;
    t.CPUAccessFlags=D3D11_CPU_ACCESS_READ;
    CHECK(d->CreateTexture2D(&t,nullptr,&read));
    c->CopyResource(read.Get(),src);
    D3D11_MAPPED_SUBRESOURCE m{};
    CHECK(c->Map(read.Get(),0,D3D11_MAP_READ,0,&m));
    unsigned diff=0;
    for(UINT y=0;y<height;++y) {
        auto row=static_cast<const unsigned char*>(m.pData)+y*m.RowPitch;
        for(UINT x=0;x<width*bpp;++x)
            diff+=row[x]!=expected[y*pitch+x];
    }
    c->Unmap(read.Get(),0);
    if (diff) printf("DXGI %d mismatched bytes %u\n",fmt,diff);
    return diff!=0;
}
static int updates(ID3D11Device *d, ID3D11DeviceContext *c, DXGI_FORMAT fmt,
                   UINT bpp, bool shared, HANDLE openHandle=nullptr) {
    UINT pitch=width*bpp+28;
    std::vector<unsigned char> data(pitch*height);
    for(UINT i=0;i<data.size();++i) data[i]=(i*73+i/17)&255;
    ComPtr<ID3D11Texture2D> tex;
    if (openHandle) {
        CHECK(d->OpenSharedResource(openHandle,IID_PPV_ARGS(&tex)));
        return verify(d,c,tex.Get(),fmt,bpp,data.data(),pitch);
    }
    printf("DXGI %d padded upload, shared=%d\n",fmt,shared);
    D3D11_TEXTURE2D_DESC t{};
    t.Width=width; t.Height=height; t.ArraySize=t.MipLevels=t.SampleDesc.Count=1;
    t.Format=fmt; t.BindFlags=D3D11_BIND_RENDER_TARGET|D3D11_BIND_SHADER_RESOURCE;
    t.MiscFlags=shared?D3D11_RESOURCE_MISC_SHARED:0;
    D3D11_SUBRESOURCE_DATA init{data.data(),pitch,0};
    CHECK(d->CreateTexture2D(&t,&init,&tex));
    if (verify(d,c,tex.Get(),fmt,bpp,data.data(),pitch)) return 1;
    if (shared) {
        ComPtr<IDXGIResource> res;
        CHECK(tex.As(&res));
        HANDLE h=nullptr;
        CHECK(res->GetSharedHandle(&h));
        c->Flush();
        wchar_t exe[MAX_PATH], cmd[2*MAX_PATH];
        DWORD n=GetModuleFileNameW(nullptr,exe,MAX_PATH);
        if (!n || n>=MAX_PATH || swprintf(cmd,2*MAX_PATH,L"\"%ls\" %llu %u",exe,
            (unsigned long long)(uintptr_t)h,(unsigned)fmt)<0) return 1;
        STARTUPINFOW si{}; si.cb=sizeof(si);
        PROCESS_INFORMATION pi{};
        if (!CreateProcessW(exe,cmd,nullptr,nullptr,FALSE,0,nullptr,nullptr,&si,&pi)) return 1;
        CloseHandle(pi.hThread);
        DWORD result=1;
        if (WaitForSingleObject(pi.hProcess,30000)==WAIT_OBJECT_0)
            GetExitCodeProcess(pi.hProcess,&result);
        else printf("Child reader timed out\n");
        CloseHandle(pi.hProcess);
        if (result) return 1;
    }
    for(UINT i=0;i<192;i++) {
        UINT x=(i*31)%220, y=(i*7)%96;
        D3D11_BOX box{x,y,0,x+37,y+17,1};
        for(UINT j=y;j<box.bottom;j++)
            memset(data.data()+pitch*j+bpp*x,(i*47)&255,bpp*37);
        c->UpdateSubresource(tex.Get(),0,&box,data.data()+pitch*y+bpp*x,pitch,0);
        c->Flush();
        if ((i%32)==31 && verify(d,c,tex.Get(),fmt,bpp,data.data(),pitch)) return 1;
    }
    return 0;
}
// Renaming a dynamic constant buffer must preserve earlier draws. Record
// many single-column draws before readback so an accidental alias is visible.
static int columns(ID3D11Device *d, ID3D11DeviceContext *c) {
    printf("Shader draw with 257 dynamic buffer updates\n");
    const char code[] =
        "cbuffer C : register(b0) {float4 color;};"
        "float4 vs(uint i:SV_VertexID):SV_Position {"
        "return float4(i==1?3:-1,i==2?-3:1,0,1);}"
        "float4 ps():SV_Target {return color;}";
    ComPtr<ID3DBlob> v,p;
    CHECK(D3DCompile(code,sizeof(code)-1,nullptr,nullptr,nullptr,"vs","vs_5_0",0,0,&v,nullptr));
    CHECK(D3DCompile(code,sizeof(code)-1,nullptr,nullptr,nullptr,"ps","ps_5_0",0,0,&p,nullptr));
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> ps;
    CHECK(d->CreateVertexShader(v->GetBufferPointer(),v->GetBufferSize(),nullptr,&vs));
    CHECK(d->CreatePixelShader(p->GetBufferPointer(),p->GetBufferSize(),nullptr,&ps));
    D3D11_BUFFER_DESC bd{};
    bd.ByteWidth=16; bd.BindFlags=D3D11_BIND_CONSTANT_BUFFER;
    bd.CPUAccessFlags=D3D11_CPU_ACCESS_WRITE; bd.Usage=D3D11_USAGE_DYNAMIC;
    ComPtr<ID3D11Buffer> cb;
    CHECK(d->CreateBuffer(&bd,nullptr,&cb));
    D3D11_TEXTURE2D_DESC t{};
    t.Width=width; t.Height=height; t.MipLevels=t.SampleDesc.Count=t.ArraySize=1;
    t.Format=DXGI_FORMAT_R8G8B8A8_UNORM; t.BindFlags=D3D11_BIND_RENDER_TARGET;
    ComPtr<ID3D11Texture2D> tex;
    ComPtr<ID3D11RenderTargetView> rtv;
    CHECK(d->CreateTexture2D(&t,nullptr,&tex));
    CHECK(d->CreateRenderTargetView(tex.Get(),nullptr,&rtv));
    c->OMSetRenderTargets(1,rtv.GetAddressOf(),nullptr);
    c->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    c->VSSetShader(vs.Get(),nullptr,0);
    c->PSSetShader(ps.Get(),nullptr,0);
    c->PSSetConstantBuffers(0,1,cb.GetAddressOf());
    std::vector<unsigned char> expected(width*height*4);
    for (UINT x=0;x<width;++x) {
        D3D11_VIEWPORT vp{float(x),0,1,float(height),0,1};
        c->RSSetViewports(1,&vp);
        D3D11_MAPPED_SUBRESOURCE map{};
        CHECK(c->Map(cb.Get(),0,D3D11_MAP_WRITE_DISCARD,0,&map));
        for(UINT k=0;k<4;++k) {
            unsigned char channel=k==3?255:((x*(k*12+13)+k*41)&255);
            static_cast<float*>(map.pData)[k]=channel/255.0f;
            for(UINT y=0;y<height;++y) expected[(y*width+x)*4+k]=channel;
        }
        c->Unmap(cb.Get(),0);
        c->Draw(3,0);
        if ((x&15)==15) c->Flush();
    }
    c->ClearState();
    return verify(d,c,tex.Get(),t.Format,4,expected.data(),width*4);
}

// Verify TBDR architecture reporting and Direct2D thin rounded-rectangle
// border + stroke opacity (regression guard for D2D 16x TIR 1/16 opacity bug).
static int d2dBorders(ID3D11Device *d, ID3D11DeviceContext *c) {
    D3D11_FEATURE_DATA_ARCHITECTURE_INFO arch{};
    CHECK(d->CheckFeatureSupport(D3D11_FEATURE_ARCHITECTURE_INFO, &arch, sizeof(arch)));
    printf("Architecture TileBasedDeferredRenderer=%d\n", arch.TileBasedDeferredRenderer ? 1 : 0);
    if (!arch.TileBasedDeferredRenderer) {
        printf("FAIL expected TileBasedDeferredRenderer=1 on AGX\n");
        return 1;
    }

    HMODULE d2dMod = LoadLibraryW(L"d2d1.dll");
    if (!d2dMod) {
        printf("SKIP d2d1.dll unavailable\n");
        return 0;
    }
    using FnCreateFactory = HRESULT(WINAPI *)(D2D1_FACTORY_TYPE, REFIID, const D2D1_FACTORY_OPTIONS *, void **);
    auto fnCreate = reinterpret_cast<FnCreateFactory>(GetProcAddress(d2dMod, "D2D1CreateFactory"));
    if (!fnCreate) {
        printf("FAIL D2D1CreateFactory missing\n");
        return 1;
    }

    ComPtr<IDXGIDevice> dxgiDev;
    CHECK(d->QueryInterface(IID_PPV_ARGS(&dxgiDev)));
    ComPtr<ID2D1Factory1> factory;
    CHECK(fnCreate(D2D1_FACTORY_TYPE_SINGLE_THREADED, __uuidof(ID2D1Factory1), nullptr,
                   reinterpret_cast<void **>(factory.GetAddressOf())));
    ComPtr<ID2D1Device> d2dDev;
    CHECK(factory->CreateDevice(dxgiDev.Get(), &d2dDev));
    ComPtr<ID2D1DeviceContext> d2dCtx;
    CHECK(d2dDev->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &d2dCtx));

    D3D11_TEXTURE2D_DESC t{};
    t.Width = 128; t.Height = 64; t.MipLevels = t.ArraySize = t.SampleDesc.Count = 1;
    t.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    t.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    ComPtr<ID3D11Texture2D> tex, staging;
    CHECK(d->CreateTexture2D(&t, nullptr, &tex));
    ComPtr<IDXGISurface> surf;
    CHECK(tex.As(&surf));

    D2D1_BITMAP_PROPERTIES1 bp = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
    ComPtr<ID2D1Bitmap1> target;
    CHECK(d2dCtx->CreateBitmapFromDxgiSurface(surf.Get(), &bp, &target));
    d2dCtx->SetTarget(target.Get());
    d2dCtx->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);

    ComPtr<ID2D1SolidColorBrush> blackBrush;
    CHECK(d2dCtx->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, 1.0f), &blackBrush));

    d2dCtx->BeginDraw();
    d2dCtx->Clear(D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f));
    d2dCtx->DrawRoundedRectangle(
        D2D1::RoundedRect(D2D1::RectF(10.5f, 10.5f, 117.5f, 53.5f), 8.0f, 8.0f),
        blackBrush.Get(), 1.5f);
    d2dCtx->DrawLine(D2D1::Point2F(24.0f, 20.0f), D2D1::Point2F(104.0f, 44.0f),
                     blackBrush.Get(), 1.5f);
    CHECK(d2dCtx->EndDraw());
    c->Flush();

    t.Usage = D3D11_USAGE_STAGING; t.BindFlags = 0; t.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    CHECK(d->CreateTexture2D(&t, nullptr, &staging));
    c->CopyResource(staging.Get(), tex.Get());
    D3D11_MAPPED_SUBRESOURCE m{};
    CHECK(c->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &m));
    unsigned minBorder = 255, minDiag = 255, darkBorderPx = 0, darkDiagPx = 0;
    for (UINT y = 8; y < 14; ++y) {
        auto row = static_cast<const unsigned char *>(m.pData) + y * m.RowPitch;
        for (UINT x = 24; x < 104; ++x) {
            unsigned v = row[x * 4 + 2];
            if (v < minBorder) minBorder = v;
            if (v < 80) darkBorderPx++;
        }
    }
    for (UINT y = 20; y < 44; ++y) {
        auto row = static_cast<const unsigned char *>(m.pData) + y * m.RowPitch;
        for (UINT x = 24; x < 104; ++x) {
            unsigned v = row[x * 4 + 2];
            if (v < minDiag) minDiag = v;
            if (v < 80) darkDiagPx++;
        }
    }
    c->Unmap(staging.Get(), 0);
    printf("D2D 1.5px border min=%u darkPx=%u; diag min=%u darkPx=%u\n",
           minBorder, darkBorderPx, minDiag, darkDiagPx);
    if (minBorder > 40 || darkBorderPx < 40 || minDiag > 60 || darkDiagPx < 30) {
        printf("FAIL D2D thin stroke/border too faint (possible TIR 1/16 opacity bug)\n");
        return 1;
    }
    return 0;
}

int main(int argc,char **argv) {
    setvbuf(stdout,nullptr,_IONBF,0);
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> ctx;
    ComPtr<ID3D11DeviceContext1> c;
    CHECK(D3D11CreateDevice(nullptr,D3D_DRIVER_TYPE_HARDWARE,nullptr,D3D11_CREATE_DEVICE_BGRA_SUPPORT,nullptr,0,D3D11_SDK_VERSION,&device,nullptr,&ctx));
    CHECK(ctx.As(&c));
    // ACPI adapters need not expose PCI IDs to DXGI.
    if (!GetModuleHandleW(L"AuroraD3D11Triton.dll")) {
        printf("Aurora hardware driver required\n");
        return 2;
    }
    if (argc==3) {
        HANDLE h=(HANDLE)(uintptr_t)strtoull(argv[1],nullptr,10);
        if (!h) return 2;
        return updates(device.Get(),c.Get(),(DXGI_FORMAT)atoi(argv[2]),4,true,h);
    }
    int failures=probe(device.Get(),c.Get(),DXGI_FORMAT_B8G8R8A8_UNORM,4);
    failures+=probe(device.Get(),c.Get(),DXGI_FORMAT_R8_UNORM,1);
    failures+=probe(device.Get(),c.Get(),DXGI_FORMAT_A8_UNORM,1);
    failures+=updates(device.Get(),c.Get(),DXGI_FORMAT_R8_UNORM,1,false);
    failures+=updates(device.Get(),c.Get(),DXGI_FORMAT_B8G8R8A8_UNORM,4,true);
    failures+=updates(device.Get(),c.Get(),DXGI_FORMAT_B8G8R8A8_UNORM_SRGB,4,true);
    failures+=columns(device.Get(),c.Get());
    failures+=d2dBorders(device.Get(),c.Get());
    CHECK(device->GetDeviceRemovedReason());
    printf("%s\n",failures?"CHECK FAILED":"PASS");
    return failures;
}
