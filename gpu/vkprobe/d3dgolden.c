/* SPDX-License-Identifier: MIT */
/*
 * d3dgolden -- run every compute shader in the DXIL corpus through the full
 * D3D12 path and dump its results, so they can be recorded as golden
 * references for the native D3D12-on-AGX driver.
 *
 * Generalises d3dcompute.c from one hard-coded shader to a table. Same
 * approach: root descriptors only (no descriptor heap), headless, real signed
 * DXIL, real dispatch, real readback.
 *
 * IMPORTANT -- NOT EVERY SHADER YIELDS A PORTABLE ORACLE. This tool dumps raw
 * results; the classification of what may legitimately be asserted lives in
 * gpu/dxil-corpus/golden/. Three of the corpus shaders are only conditionally
 * comparable across implementations:
 *
 *   03_cs_wave    WaveActiveSum/WaveActiveCountBits depend on the WAVE WIDTH.
 *                 AMD runs wave32 or wave64; Apple AGX is simd32. The numbers
 *                 are therefore architecture-dependent and must NOT be used as
 *                 a cross-vendor oracle.
 *   04_cs_atomics Counter[0] (total adds) and Counter[1] (max tid) are
 *                 deterministic; Counter[2..65] receives each thread's
 *                 PRE-INCREMENT value, so it is a PERMUTATION of 0..63 whose
 *                 order depends on scheduling. Assert the permutation property,
 *                 never the order.
 *   08_cs_alu_mix uses sin/log2/sqrt. IEEE-754 does not require bit-identical
 *                 transcendentals across vendors, so this is a TOLERANCE
 *                 comparison, not an equality one.
 *
 * Only 01 and 02 are exact, order-independent, cross-vendor oracles.
 *
 * usage: d3dgolden [--adapter NAME] [--luid HIGH:LOW] [--dxbc]
 *   --adapter NAME  create the device on the first DXGI adapter whose
 *                   description contains NAME, ASCII case-insensitive
 *                   (default: the default adapter)
 *   --luid HIGH:LOW the DXGI adapter with this LUID (hex, as vkprobe prints
 *                   it); with --adapter both must hold
 *   --dxbc          compile the corpus HLSL (gpu/dxil-corpus/hlsl, embedded
 *                   below) to cs_5_0 DXBC with the system d3dcompiler_47.dll
 *                   instead of reading the signed .dxil files from the current
 *                   folder. 03_cs_wave uses SM 6 wave operations and has no
 *                   DXBC form: it is reported SKIP and not counted.
 * d3d12.dll is the one next to the executable if there is one (an app-local
 * runtime), else the system one. After device creation one "identity:" line
 * (d3dident.h) names the adapter's LUID, description, kernel driver and the
 * DX12 user-mode driver, then a "modules:" line.
 *
 * After each dump an "ORACLE" line checks what may be asserted exactly:
 * 01 Out[i] == 3i, 02 Out[i] == 63-i, 04 Counter[0] == 64, Counter[1] == 63
 * and Counter[2..65] a permutation of 0..63; 03 and 08 say "none".
 * Exit codes: 0 every shader that was not skipped ran and no exact oracle
 * failed, 2 a DLL failed to load, 3 a missing export, 4 D3D12CreateDevice
 * failed, 5 a shader did not run or an oracle failed, 6 no adapter matched.
 */
#define WIN32_LEAN_AND_MEAN
#define COBJMACROS
#include <windows.h>
#include <d3d12.h>
#include <d3dcompiler.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "d3dident.h"

typedef HRESULT (WINAPI *PFN_CreateDev)(IUnknown *, D3D_FEATURE_LEVEL, REFIID, void **);
typedef HRESULT (WINAPI *PFN_SerRS)(const D3D12_ROOT_SIGNATURE_DESC *,
    D3D_ROOT_SIGNATURE_VERSION, ID3DBlob **, ID3DBlob **);
typedef HRESULT (WINAPI *PFN_Compile)(LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO *,
    ID3DInclude *, LPCSTR, LPCSTR, UINT, UINT, ID3DBlob **, ID3DBlob **);
typedef HRESULT (WINAPI *PFN_CreateDXGIFactory1_)(REFIID, void **);

/* gpu/dxil-corpus/hlsl, for --dxbc (cs_5_0). */
static const char HLSL_01[] =
    "RWStructuredBuffer<float> Out : register(u0);\n"
    "StructuredBuffer<float> A : register(t0);\n"
    "StructuredBuffer<float> B : register(t1);\n"
    "[numthreads(64, 1, 1)]\n"
    "void main(uint3 tid : SV_DispatchThreadID)\n"
    "{\n"
    "    Out[tid.x] = A[tid.x] + B[tid.x];\n"
    "}\n";
static const char HLSL_02[] =
    "RWStructuredBuffer<float> Out : register(u0);\n"
    "StructuredBuffer<float> In : register(t0);\n"
    "groupshared float tile[64];\n"
    "[numthreads(64, 1, 1)]\n"
    "void main(uint3 tid : SV_DispatchThreadID, uint gi : SV_GroupIndex)\n"
    "{\n"
    "    tile[gi] = In[tid.x];\n"
    "    GroupMemoryBarrierWithGroupSync();\n"
    "    Out[tid.x] = tile[63 - gi];\n"
    "}\n";
static const char HLSL_04[] =
    "RWStructuredBuffer<uint> Counter : register(u0);\n"
    "[numthreads(64, 1, 1)]\n"
    "void main(uint3 tid : SV_DispatchThreadID)\n"
    "{\n"
    "    uint prev;\n"
    "    InterlockedAdd(Counter[0], 1, prev);\n"
    "    InterlockedMax(Counter[1], tid.x);\n"
    "    Counter[2 + tid.x] = prev;\n"
    "}\n";
static const char HLSL_08[] =
    "RWStructuredBuffer<float> Out : register(u0);\n"
    "StructuredBuffer<uint> In : register(t0);\n"
    "[numthreads(32, 1, 1)]\n"
    "void main(uint3 tid : SV_DispatchThreadID)\n"
    "{\n"
    "    uint  u = In[tid.x];\n"
    "    int   s = (int)u - 7;\n"
    "    float f = (float)s * 0.5f;\n"
    "    f = sqrt(abs(f)) + sin(f) - log2(abs(f) + 1.0f);\n"
    "    u = (u << 3) ^ (u >> 2);\n"
    "    u = countbits(u) + firstbithigh(u);\n"
    "    [loop] for (uint k = 0; k < (u & 7u); k++) f = mad(f, 1.5f, (float)k);\n"
    "    Out[tid.x] = f + (float)u + (float)clamp(s, -4, 4);\n"
    "}\n";

enum fill { FILL_NONE, FILL_I, FILL_2I, FILL_I_UINT };
enum outty { OUT_F32, OUT_U32 };

enum oracle { ORACLE_NONE, ORACLE_3I, ORACLE_63_MINUS_I, ORACLE_ATOMICS };

struct shader {
    const char *name;
    const char *file;
    const char *hlsl;      /* for --dxbc; NULL: no DXBC form (SM 6 only) */
    enum oracle oracle;
    unsigned threads;      /* numthreads(x,1,1) */
    unsigned out_elems;    /* elements the UAV must hold */
    enum outty out_type;
    unsigned nsrv;
    enum fill srv_fill[2];
    unsigned srv_elems;
    const char *note;
};

static const struct shader SHADERS[] = {
    { "01_cs_buffer_add", "01_cs_buffer_add.dxil", HLSL_01, ORACLE_3I, 64, 64, OUT_F32, 2,
      { FILL_I, FILL_2I }, 64, "exact oracle: Out[i]==3i" },
    { "02_cs_groupshared", "02_cs_groupshared.dxil", HLSL_02, ORACLE_63_MINUS_I, 64, 64, OUT_F32, 1,
      { FILL_I, FILL_NONE }, 64, "exact oracle: Out[i]==63-i" },
    { "03_cs_wave", "03_cs_wave.dxil", NULL, ORACLE_NONE, 64, 64, OUT_U32, 0,
      { FILL_NONE, FILL_NONE }, 0, "WAVE-WIDTH DEPENDENT -- not a portable oracle" },
    { "04_cs_atomics", "04_cs_atomics.dxil", HLSL_04, ORACLE_ATOMICS, 64, 66, OUT_U32, 0,
      { FILL_NONE, FILL_NONE }, 0, "Counter[0]==64, [1]==63 exact; [2..65] a permutation of 0..63" },
    { "08_cs_alu_mix", "08_cs_alu_mix.dxil", HLSL_08, ORACLE_NONE, 32, 32, OUT_F32, 1,
      { FILL_I_UINT, FILL_NONE }, 32, "TRANSCENDENTALS -- tolerance comparison only" },
};
#define NSHADERS ((int)(sizeof SHADERS / sizeof SHADERS[0]))

static ID3D12Device *g_dev;
static PFN_SerRS g_serrs;
static PFN_Compile g_compile; /* --dxbc only */
static int g_oracle_failures;

/* cs_5_0 DXBC for one corpus shader, from the system d3dcompiler_47.dll. */
static void *compile_dxbc(const struct shader *s, SIZE_T *len)
{
    ID3DBlob *code = NULL, *err = NULL;
    HRESULT hr = g_compile(s->hlsl, strlen(s->hlsl), s->name, NULL, NULL, "main", "cs_5_0",
                           D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &err);
    if (FAILED(hr)) {
        printf("ERROR D3DCompile 0x%08lx %s\n", (unsigned long)hr,
               err ? (const char *)ID3D10Blob_GetBufferPointer(err) : "");
        return NULL;
    }
    SIZE_T n = ID3D10Blob_GetBufferSize(code);
    void *buf = malloc(n);
    if (buf) { memcpy(buf, ID3D10Blob_GetBufferPointer(code), n); *len = n; }
    ID3D10Blob_Release(code);
    if (err) ID3D10Blob_Release(err);
    return buf;
}

/* The exact checks the golden classification allows (see the top). */
static void check_oracle(const struct shader *s, const void *res)
{
    const float *f = (const float *)res;
    const unsigned *u = (const unsigned *)res;
    unsigned bad = 0, seen[64];

    switch (s->oracle) {
    case ORACLE_3I:
        for (unsigned i = 0; i < s->out_elems; i++) bad += f[i] != (float)(3 * i);
        break;
    case ORACLE_63_MINUS_I:
        for (unsigned i = 0; i < s->out_elems; i++) bad += f[i] != (float)(63 - i);
        break;
    case ORACLE_ATOMICS:
        memset(seen, 0, sizeof seen);
        bad += u[0] != 64u;
        bad += u[1] != 63u;
        for (unsigned i = 2; i < s->out_elems; i++) {
            if (u[i] >= 64u || seen[u[i]]) bad++;
            else seen[u[i]] = 1;
        }
        break;
    default:
        printf("ORACLE %s none (compare with gpu/dxil-corpus/golden/)\n", s->name);
        return;
    }
    printf("ORACLE %s %s (%u wrong)\n", s->name, bad ? "FAIL" : "PASS", bad);
    if (bad) g_oracle_failures++;
}

static void *read_file(const char *p, SIZE_T *len)
{
    FILE *f = fopen(p, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
    if (n <= 0) { fclose(f); return NULL; }
    void *b = malloc((size_t)n);
    if (b && fread(b, 1, (size_t)n, f) != (size_t)n) { free(b); b = NULL; }
    fclose(f); if (b) *len = (SIZE_T)n; return b;
}

static HRESULT mkbuf(UINT64 bytes, D3D12_HEAP_TYPE heap, D3D12_RESOURCE_FLAGS fl,
                     D3D12_RESOURCE_STATES st, ID3D12Resource **out)
{
    D3D12_HEAP_PROPERTIES hp; memset(&hp, 0, sizeof hp);
    hp.Type = heap; hp.CreationNodeMask = 1; hp.VisibleNodeMask = 1;
    D3D12_RESOURCE_DESC rd; memset(&rd, 0, sizeof rd);
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Width = bytes; rd.Height = 1; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
    rd.Format = DXGI_FORMAT_UNKNOWN; rd.SampleDesc.Count = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR; rd.Flags = fl;
    return ID3D12Device_CreateCommittedResource(g_dev, &hp, D3D12_HEAP_FLAG_NONE,
                                                &rd, st, NULL, &IID_ID3D12Resource,
                                                (void **)out);
}

/* 1 ran, 0 failed, 2 skipped (no DXBC form under --dxbc). */
static int run_one(const struct shader *s, int dxbc)
{
    printf("SHADER %s\n", s->name);
    printf("NOTE %s\n", s->note);

    if (dxbc && !s->hlsl) {
        printf("SKIP %s: SM 6 wave operations have no cs_5_0 form\n\n", s->name);
        return 2;
    }
    SIZE_T dlen = 0;
    void *dxil = dxbc ? compile_dxbc(s, &dlen) : read_file(s->file, &dlen);
    if (!dxil) { if (!dxbc) printf("ERROR cannot read %s\n", s->file); return 0; }

    /* root sig: [0]=UAV u0, then one SRV per input at t0, t1 ... */
    D3D12_ROOT_PARAMETER rp[3]; memset(rp, 0, sizeof rp);
    rp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    rp[0].Descriptor.ShaderRegister = 0;
    for (unsigned i = 0; i < s->nsrv; i++) {
        rp[1 + i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
        rp[1 + i].Descriptor.ShaderRegister = i;
    }
    D3D12_ROOT_SIGNATURE_DESC rsd; memset(&rsd, 0, sizeof rsd);
    rsd.NumParameters = 1 + s->nsrv; rsd.pParameters = rp;

    ID3DBlob *blob = NULL, *err = NULL;
    if (FAILED(g_serrs(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &err))) {
        printf("ERROR serialize root signature\n"); return 0;
    }
    ID3D12RootSignature *rs = NULL;
    if (FAILED(ID3D12Device_CreateRootSignature(g_dev, 0,
            ID3D10Blob_GetBufferPointer(blob), ID3D10Blob_GetBufferSize(blob),
            &IID_ID3D12RootSignature, (void **)&rs))) {
        printf("ERROR create root signature\n"); return 0;
    }

    D3D12_COMPUTE_PIPELINE_STATE_DESC pd; memset(&pd, 0, sizeof pd);
    pd.pRootSignature = rs;
    pd.CS.pShaderBytecode = dxil; pd.CS.BytecodeLength = dlen;
    ID3D12PipelineState *pso = NULL;
    HRESULT hr = ID3D12Device_CreateComputePipelineState(g_dev, &pd,
                     &IID_ID3D12PipelineState, (void **)&pso);
    if (FAILED(hr)) { printf("ERROR CreateComputePipelineState 0x%08lx\n", (unsigned long)hr); return 0; }

    const UINT64 obytes = s->out_elems * 4ull;
    const UINT64 sbytes = (s->srv_elems ? s->srv_elems : 1) * 4ull;
    ID3D12Resource *out = NULL, *rb = NULL, *zero = NULL, *srv[2] = {NULL, NULL};
    if (FAILED(mkbuf(obytes, D3D12_HEAP_TYPE_DEFAULT,
                     D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                     D3D12_RESOURCE_STATE_COPY_DEST, &out)) ||
        FAILED(mkbuf(obytes, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_FLAG_NONE,
                     D3D12_RESOURCE_STATE_COPY_DEST, &rb)) ||
        FAILED(mkbuf(obytes, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_FLAG_NONE,
                     D3D12_RESOURCE_STATE_GENERIC_READ, &zero))) {
        printf("ERROR buffer creation\n"); return 0;
    }
    /* Explicitly zero the UAV rather than relying on committed-resource
     * zeroing: 04_cs_atomics accumulates into it, so a nonzero start would
     * silently corrupt the golden value. */
    void *zp = NULL; D3D12_RANGE nr = {0, 0};
    ID3D12Resource_Map(zero, 0, &nr, &zp);
    memset(zp, 0, (size_t)obytes);
    ID3D12Resource_Unmap(zero, 0, NULL);

    for (unsigned i = 0; i < s->nsrv; i++) {
        if (FAILED(mkbuf(sbytes, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_FLAG_NONE,
                         D3D12_RESOURCE_STATE_GENERIC_READ, &srv[i]))) {
            printf("ERROR srv buffer\n"); return 0;
        }
        void *p = NULL;
        ID3D12Resource_Map(srv[i], 0, &nr, &p);
        for (unsigned k = 0; k < s->srv_elems; k++) {
            switch (s->srv_fill[i]) {
            case FILL_I:      ((float *)p)[k] = (float)k; break;
            case FILL_2I:     ((float *)p)[k] = (float)(2 * k); break;
            case FILL_I_UINT: ((unsigned *)p)[k] = k; break;
            default: break;
            }
        }
        ID3D12Resource_Unmap(srv[i], 0, NULL);
    }

    D3D12_COMMAND_QUEUE_DESC qd; memset(&qd, 0, sizeof qd);
    qd.Type = D3D12_COMMAND_LIST_TYPE_COMPUTE;
    ID3D12CommandQueue *q = NULL; ID3D12CommandAllocator *al = NULL;
    ID3D12GraphicsCommandList *cl = NULL;
    if (FAILED(ID3D12Device_CreateCommandQueue(g_dev, &qd, &IID_ID3D12CommandQueue, (void **)&q)) ||
        FAILED(ID3D12Device_CreateCommandAllocator(g_dev, D3D12_COMMAND_LIST_TYPE_COMPUTE,
                    &IID_ID3D12CommandAllocator, (void **)&al)) ||
        FAILED(ID3D12Device_CreateCommandList(g_dev, 0, D3D12_COMMAND_LIST_TYPE_COMPUTE,
                    al, pso, &IID_ID3D12GraphicsCommandList, (void **)&cl))) {
        printf("ERROR queue/list\n"); return 0;
    }

    D3D12_RESOURCE_BARRIER b; memset(&b, 0, sizeof b);
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = out;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;

    ID3D12GraphicsCommandList_CopyResource(cl, out, zero);
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    b.Transition.StateAfter  = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    ID3D12GraphicsCommandList_ResourceBarrier(cl, 1, &b);

    ID3D12GraphicsCommandList_SetComputeRootSignature(cl, rs);
    ID3D12GraphicsCommandList_SetPipelineState(cl, pso);
    ID3D12GraphicsCommandList_SetComputeRootUnorderedAccessView(cl, 0,
        ID3D12Resource_GetGPUVirtualAddress(out));
    for (unsigned i = 0; i < s->nsrv; i++)
        ID3D12GraphicsCommandList_SetComputeRootShaderResourceView(cl, 1 + i,
            ID3D12Resource_GetGPUVirtualAddress(srv[i]));
    ID3D12GraphicsCommandList_Dispatch(cl, 1, 1, 1);

    b.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    b.Transition.StateAfter  = D3D12_RESOURCE_STATE_COPY_SOURCE;
    ID3D12GraphicsCommandList_ResourceBarrier(cl, 1, &b);
    ID3D12GraphicsCommandList_CopyResource(cl, rb, out);
    if (FAILED(ID3D12GraphicsCommandList_Close(cl))) { printf("ERROR close\n"); return 0; }

    ID3D12CommandList *lists[1] = { (ID3D12CommandList *)cl };
    ID3D12CommandQueue_ExecuteCommandLists(q, 1, lists);

    ID3D12Fence *fence = NULL;
    ID3D12Device_CreateFence(g_dev, 0, D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence, (void **)&fence);
    HANDLE ev = CreateEventA(NULL, FALSE, FALSE, NULL);
    ID3D12CommandQueue_Signal(q, fence, 1);
    if (ID3D12Fence_GetCompletedValue(fence) < 1) {
        ID3D12Fence_SetEventOnCompletion(fence, 1, ev);
        if (WaitForSingleObject(ev, 15000) != WAIT_OBJECT_0) {
            printf("ERROR fence timeout\n"); return 0;
        }
    }

    void *res = NULL; D3D12_RANGE full = {0, (SIZE_T)obytes};
    if (FAILED(ID3D12Resource_Map(rb, 0, &full, &res))) { printf("ERROR map readback\n"); return 0; }
    printf("COUNT %u\n", s->out_elems);
    for (unsigned i = 0; i < s->out_elems; i++) {
        if (s->out_type == OUT_F32) printf("%u %.6f\n", i, ((float *)res)[i]);
        else                        printf("%u %u\n", i, ((unsigned *)res)[i]);
    }
    check_oracle(s, res);
    ID3D12Resource_Unmap(rb, 0, NULL);
    printf("END %s\n\n", s->name);

    CloseHandle(ev);
    free(dxil);
    return 1;
}

int main(int argc, char **argv)
{
    struct d3dident_pick pick;
    int dxbc = 0;

    setvbuf(stdout, NULL, _IONBF, 0);
    memset(&pick, 0, sizeof pick);
    for (int i = 1; i < argc; i++) {
        int took = d3dident_take_arg(argc, argv, &i, &pick);
        if (took < 0) return 6;
        if (took) continue;
        if (!strcmp(argv[i], "--dxbc")) dxbc = 1;
        else { printf("ERROR unknown option %s\n", argv[i]); return 6; }
    }
    printf("d3dgolden -- %s\n", dxbc ? "cs_5_0 DXBC from d3dcompiler_47" : "signed DXIL from the current folder");

    HMODULE h = NULL;
    char path[MAX_PATH] = {0};
    GetModuleFileNameA(NULL, path, MAX_PATH);
    char *sl = strrchr(path, '\\');
    if (sl) {
        sl[1] = '\0';
        strcat(path, "d3d12.dll");
        if (GetFileAttributesA(path) != INVALID_FILE_ATTRIBUTES) h = LoadLibraryA(path);
    }
    if (!h) h = LoadLibraryExA("d3d12.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!h) { printf("ERROR cannot load d3d12.dll\n"); return 2; }
    if (dxbc) {
        HMODULE c = LoadLibraryExA("d3dcompiler_47.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
        g_compile = c ? (PFN_Compile)(void *)GetProcAddress(c, "D3DCompile") : NULL;
        if (!g_compile) { printf("ERROR cannot load D3DCompile from d3dcompiler_47.dll\n"); return 2; }
    }

    PFN_CreateDev cd = (PFN_CreateDev)(void *)GetProcAddress(h, "D3D12CreateDevice");
    g_serrs = (PFN_SerRS)(void *)GetProcAddress(h, "D3D12SerializeRootSignature");
    if (!cd || !g_serrs) { printf("ERROR missing exports\n"); return 3; }

    /* Every adapter is listed; with no choice the device goes on the default
     * adapter (NULL, as before) and the identity line describes adapter 0. */
    IDXGIAdapter1 *adapter = NULL;
    DXGI_ADAPTER_DESC1 chosen;
    memset(&chosen, 0, sizeof chosen);
    d3dident_print_pick(&pick);
    {
        HMODULE dxgi = LoadLibraryExA("dxgi.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
        PFN_CreateDXGIFactory1_ create = dxgi ?
            (PFN_CreateDXGIFactory1_)(void *)GetProcAddress(dxgi, "CreateDXGIFactory1") : NULL;
        IDXGIFactory1 *f = NULL;
        if (create && SUCCEEDED(create(&IID_IDXGIFactory1, (void **)&f))) {
            IDXGIAdapter1 *a = NULL;
            for (UINT i = 0; IDXGIFactory1_EnumAdapters1(f, i, &a) == S_OK; i++) {
                DXGI_ADAPTER_DESC1 d;
                int keep = 0;
                if (SUCCEEDED(IDXGIAdapter1_GetDesc1(a, &d))) {
                    printf("adapter %u: %ls | vendor 0x%04x device 0x%04x | luid %08lx:%08lx | flags 0x%x\n",
                           i, d.Description, d.VendorId, d.DeviceId,
                           (unsigned long)d.AdapterLuid.HighPart,
                           (unsigned long)d.AdapterLuid.LowPart, d.Flags);
                    if (!adapter && (d3dident_any(&pick) ? d3dident_matches(&pick, &d) : i == 0)) {
                        chosen = d;
                        keep = d3dident_any(&pick);
                        if (keep) adapter = a;
                    }
                }
                if (!keep) IDXGIAdapter1_Release(a);
            }
            IDXGIFactory1_Release(f);
        } else {
            printf("adapter: cannot create a DXGI factory\n");
        }
    }
    if (d3dident_any(&pick) && !adapter) { printf("ERROR no adapter matches the choice\n"); return 6; }

    HRESULT hr = cd((IUnknown *)adapter, D3D_FEATURE_LEVEL_11_0, &IID_ID3D12Device, (void **)&g_dev);
    d3dident_print(&chosen, D3DIDENT_UMD_DX12);
    d3dident_print_modules();
    if (FAILED(hr) || !g_dev) {
        printf("ERROR D3D12CreateDevice 0x%08lx\n", (unsigned long)hr); return 4;
    }

    int ok = 0, skipped = 0;
    for (int i = 0; i < NSHADERS; i++) {
        int r = run_one(&SHADERS[i], dxbc);
        if (r == 2) skipped++;
        else ok += r;
    }
    printf("RAN %d/%d%s, oracle failures %d\n", ok, NSHADERS - skipped,
           skipped ? " (03_cs_wave skipped: no DXBC form)" : "", g_oracle_failures);
    return ok == NSHADERS - skipped && g_oracle_failures == 0 ? 0 : 5;
}
