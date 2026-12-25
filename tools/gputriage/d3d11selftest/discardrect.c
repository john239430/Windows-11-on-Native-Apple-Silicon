/* SPDX-License-Identifier: MIT */
/* DiscardView1 with rectangles must leave the rest of the view intact.
 *
 * DirectComposition packs many small surfaces into one atlas and, before an
 * update, discards only the update rectangle of the atlas's RTV
 * (ID3D11DeviceContext1::DiscardView1 with rects), then draws into it.  A
 * driver that drops the rectangles and discards the whole view makes every
 * other slot of the atlas undefined; a tiler that then skips the tile loads
 * stores whatever its tile memory held, and other surfaces show fragments of
 * unrelated content or nothing at all.
 *
 * The atlas is filled with a per-slot pattern, then for each step one slot
 * is DiscardView1'd by rect and redrawn with a scissored draw.  Every other
 * slot must still hold its last value.
 *
 * usage: discardrect [steps=64] [whole=0]
 *   whole=1 also runs the control: DiscardView1 with no rects (whole view),
 *   whose other slots are allowed to change, and reports how many did.
 * exit status: 0 pass, 1 other slots changed, 2 setup.
 */
#define COBJMACROS
#define INITGUID
#include <windows.h>
#include <d3d11_1.h>
#include <d3dcompiler.h>
#include <stdio.h>
#include <stdlib.h>

#define ATLAS 512
#define SLOT 64
#define SLOTS_X (ATLAS / SLOT)
#define NSLOTS (SLOTS_X * SLOTS_X)

static const char shader_src[] =
    "cbuffer c : register(b0) { float4 colour; };\n"
    "float4 vs(uint id : SV_VertexID) : SV_Position {\n"
    "  float2 uv = float2((id << 1) & 2, id & 2);\n"
    "  return float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);\n"
    "}\n"
    "float4 ps() : SV_Target { return colour; }\n";

static ID3D11Device *dev;
static ID3D11DeviceContext *ctx0;
static ID3D11DeviceContext1 *ctx;
static ID3D11Texture2D *atlas, *readback;
static ID3D11RenderTargetView *rtv;
static ID3D11Buffer *cb;
static UINT32 expect[NSLOTS];

static UINT32 colour_of(unsigned i)
{
    UINT32 h = (UINT32)(i + 1u) * 2654435761u;
    return 0xff000000u | (h & 0x00ffffffu);
}

static void draw_slot(unsigned s, UINT32 c, BOOL discard_rect, int discard_all)
{
    D3D11_RECT rc;
    float f[4];
    rc.left = (LONG)((s % SLOTS_X) * SLOT);
    rc.top = (LONG)((s / SLOTS_X) * SLOT);
    rc.right = rc.left + SLOT;
    rc.bottom = rc.top + SLOT;
    if (discard_rect)
        ID3D11DeviceContext1_DiscardView1(ctx, (ID3D11View *)rtv, &rc, 1);
    if (discard_all == 1)
        ID3D11DeviceContext1_DiscardView1(ctx, (ID3D11View *)rtv, NULL, 0);
    else if (discard_all == 2)
        ID3D11DeviceContext1_DiscardResource(ctx, (ID3D11Resource *)atlas);
    /* BGRA texture, RGBA shader output */
    f[0] = (float)((c >> 16) & 255) / 255.0f;
    f[1] = (float)((c >> 8) & 255) / 255.0f;
    f[2] = (float)(c & 255) / 255.0f;
    f[3] = 1.0f;
    ID3D11DeviceContext1_UpdateSubresource(ctx, (ID3D11Resource *)cb, 0, NULL,
                                           f, 0, 0);
    ID3D11DeviceContext1_RSSetScissorRects(ctx, 1, &rc);
    ID3D11DeviceContext1_Draw(ctx, 3, 0);
}

static unsigned verify(unsigned skip, unsigned step, BOOL quiet)
{
    D3D11_MAPPED_SUBRESOURCE m;
    unsigned bad = 0;
    ID3D11DeviceContext1_CopyResource(ctx, (ID3D11Resource *)readback,
                                      (ID3D11Resource *)atlas);
    if (FAILED(ID3D11DeviceContext1_Map(ctx, (ID3D11Resource *)readback, 0,
                                        D3D11_MAP_READ, 0, &m)))
        return NSLOTS;
    for (unsigned s = 0; s < NSLOTS; s++) {
        unsigned x0 = (s % SLOTS_X) * SLOT, y0 = (s / SLOTS_X) * SLOT;
        unsigned wrong = 0;
        UINT32 first = 0;
        for (unsigned y = y0; y < y0 + SLOT; y += 7)
            for (unsigned x = x0; x < x0 + SLOT; x += 7) {
                UINT32 p = ((UINT32 *)((BYTE *)m.pData +
                                       (size_t)y * m.RowPitch))[x];
                if (p != expect[s]) {
                    if (!wrong)
                        first = p;
                    wrong++;
                }
            }
        if (wrong) {
            if (!quiet && bad < 8)
                printf("step %u slot %u%s: %u samples wrong, e.g. 0x%08x want "
                       "0x%08x\n", step, s, s == skip ? " (drawn)" : "", wrong,
                       (unsigned)first, (unsigned)expect[s]);
            bad++;
        }
    }
    ID3D11DeviceContext1_Unmap(ctx, (ID3D11Resource *)readback, 0);
    return bad;
}

int main(int argc, char **argv)
{
    unsigned steps = argc > 1 ? strtoul(argv[1], NULL, 10) : 64u;
    int whole = argc > 2 ? atoi(argv[2]) : 0;
    BOOL shared = argc > 3 && atoi(argv[3]) != 0;
    D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_1, got;
    D3D11_TEXTURE2D_DESC d = { 0 };
    D3D11_BUFFER_DESC bd = { 0 };
    D3D11_RASTERIZER_DESC rd = { 0 };
    D3D11_VIEWPORT vp = { 0, 0, ATLAS, ATLAS, 0, 1 };
    ID3DBlob *vsb = NULL, *psb = NULL, *err = NULL;
    ID3D11VertexShader *vs;
    ID3D11PixelShader *ps;
    ID3D11RasterizerState *rs;
    unsigned bad = 0, control_bad = 0;

    if (FAILED(D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, 0, &fl,
                                 1, D3D11_SDK_VERSION, &dev, &got, &ctx0)) ||
        FAILED(ID3D11DeviceContext_QueryInterface(
            ctx0, &IID_ID3D11DeviceContext1, (void **)&ctx))) {
        printf("device setup failed\n");
        return 2;
    }
    if (FAILED(D3DCompile(shader_src, sizeof(shader_src) - 1, NULL, NULL, NULL,
                          "vs", "vs_4_0", 0, 0, &vsb, &err)) ||
        FAILED(D3DCompile(shader_src, sizeof(shader_src) - 1, NULL, NULL, NULL,
                          "ps", "ps_4_0", 0, 0, &psb, &err))) {
        printf("compile: %s\n",
               err ? (const char *)ID3D10Blob_GetBufferPointer(err) : "?");
        return 2;
    }
    ID3D11Device_CreateVertexShader(dev, ID3D10Blob_GetBufferPointer(vsb),
                                    ID3D10Blob_GetBufferSize(vsb), NULL, &vs);
    ID3D11Device_CreatePixelShader(dev, ID3D10Blob_GetBufferPointer(psb),
                                   ID3D10Blob_GetBufferSize(psb), NULL, &ps);

    d.Width = d.Height = ATLAS;
    d.MipLevels = d.ArraySize = 1;
    d.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    d.SampleDesc.Count = 1;
    d.Usage = D3D11_USAGE_DEFAULT;
    d.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    d.MiscFlags = shared ? D3D11_RESOURCE_MISC_SHARED : 0;
    if (FAILED(ID3D11Device_CreateTexture2D(dev, &d, NULL, &atlas)))
        return 2;
    d.MiscFlags = 0;
    d.Usage = D3D11_USAGE_STAGING;
    d.BindFlags = 0;
    d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    if (FAILED(ID3D11Device_CreateTexture2D(dev, &d, NULL, &readback)))
        return 2;
    ID3D11Device_CreateRenderTargetView(dev, (ID3D11Resource *)atlas, NULL,
                                        &rtv);
    bd.ByteWidth = 16;
    bd.Usage = D3D11_USAGE_DEFAULT;
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    ID3D11Device_CreateBuffer(dev, &bd, NULL, &cb);
    rd.FillMode = D3D11_FILL_SOLID;
    rd.CullMode = D3D11_CULL_NONE;
    rd.ScissorEnable = TRUE;
    rd.DepthClipEnable = TRUE;
    ID3D11Device_CreateRasterizerState(dev, &rd, &rs);

    ID3D11DeviceContext1_IASetPrimitiveTopology(
        ctx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ID3D11DeviceContext1_VSSetShader(ctx, vs, NULL, 0);
    ID3D11DeviceContext1_PSSetShader(ctx, ps, NULL, 0);
    ID3D11DeviceContext1_PSSetConstantBuffers(ctx, 0, 1, &cb);
    ID3D11DeviceContext1_RSSetState(ctx, rs);
    ID3D11DeviceContext1_RSSetViewports(ctx, 1, &vp);
    ID3D11DeviceContext1_OMSetRenderTargets(ctx, 1, &rtv, NULL);

    for (unsigned s = 0; s < NSLOTS; s++) {
        expect[s] = colour_of(10000u + s);
        draw_slot(s, expect[s], FALSE, FALSE);
    }
    ID3D11DeviceContext1_Flush(ctx);
    if (verify(NSLOTS, 0, FALSE)) {
        printf("initial fill wrong\n");
        return 2;
    }

    for (unsigned i = 0; i < steps; i++) {
        unsigned s = (i * 13u) % NSLOTS;
        /* Draw into the atlas, submit, then the slot update the way DComp
         * does it: discard the slot's rectangle, draw the slot. */
        expect[s] = colour_of(i);
        draw_slot(s, expect[s], TRUE, FALSE);
        ID3D11DeviceContext1_Flush(ctx);
        bad += verify(s, i + 1, FALSE);
        /* Resync so one failure does not count again in later steps. */
        if (bad)
            break;
    }

    if (whole) {
        unsigned s = 5;
        expect[s] = colour_of(999999u);
        draw_slot(s, expect[s], FALSE, whole);
        ID3D11DeviceContext1_Flush(ctx);
        control_bad = verify(s, 0, TRUE);
        printf("control: whole-%s discard changed %u of %u other slots "
               "(allowed)\n", whole == 2 ? "resource" : "view", control_bad,
               NSLOTS - 1);
    }

    printf("discardrect steps=%u: %s (%u slots wrong)\n", steps,
           bad ? "FAIL" : "PASS", bad);
    return bad ? 1 : 0;
}
