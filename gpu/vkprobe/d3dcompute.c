/* SPDX-License-Identifier: MIT */
/*
 * d3dcompute -- execute a real signed DXIL compute shader through the full
 * D3D12 path, headlessly, and verify the numerical result.
 *
 * This is the deepest validation in the probe family. vkprobe proves the Vulkan
 * loader works; d3dprobe proves D3D device creation works. Neither runs a
 * shader, and neither proves the submit path. This does: root signature
 * creation, PSO creation from a real DXIL container, command recording,
 * ExecuteCommandLists, fence synchronisation, and readback of computed data.
 *
 * It also produces something reusable: a GOLDEN REFERENCE. The shader is
 * gpu/dxil-corpus/01_cs_buffer_add (Out[i] = A[i] + B[i], numthreads(64,1,1)),
 * fed A[i]=i and B[i]=2i, so a correct run yields Out[i] == 3i for i in [0,64).
 * Any future native D3D12-on-AGX implementation must reproduce exactly this,
 * against exactly this DXIL, and can be checked against it without a Windows
 * box in the loop.
 *
 * Deliberately uses ROOT DESCRIPTORS rather than descriptor tables, so no
 * descriptor heap is involved. That keeps the test focused on execution rather
 * than on descriptor plumbing, which is validated separately.
 *
 * Exit codes: 0 pass, 2 DLL/shader load failure, 3 missing export,
 * 4 a D3D12 call failed, 5 the computed values were WRONG, 6 no adapter
 * matched --adapter/--luid.
 *
 * usage: d3dcompute [--adapter NAME] [--luid HIGH:LOW] [--dxbc | SHADER.dxil]
 *   --adapter NAME  create the device on the first DXGI adapter whose
 *                   description contains NAME, ASCII case-insensitive
 *                   (default: the default adapter, which is the display
 *                   adapter and may be WARP)
 *   --luid HIGH:LOW the DXGI adapter with this LUID (hex, as vkprobe prints
 *                   it); with --adapter both must hold
 * After device creation one "identity:" line (d3dident.h) names the adapter's
 * LUID, description, kernel driver and the DX12 user-mode driver the runtime
 * loaded, then a "modules:" line; on the MacBook Air M4 that tells Glass's
 * AppleAgxWddm adapter (--adapter AppleAgxWddm) from agx16kmd's.
 *   --dxbc          compile the same shader (01_cs_buffer_add.hlsl, embedded)
 *                   to cs_5_0 DXBC with the system d3dcompiler_47.dll instead
 *                   of reading a DXIL container: for drivers that also take
 *                   DXBC, on machines without a DXIL compiler
 * d3d12.dll is the one next to the executable if there is one (an app-local
 * runtime), else the system one.
 */
#define WIN32_LEAN_AND_MEAN
#define COBJMACROS
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <d3dcompiler.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "d3dident.h"

#define NUM_ELEMS 64

typedef HRESULT (WINAPI *PFN_D3D12CreateDevice_)(IUnknown *, D3D_FEATURE_LEVEL, REFIID, void **);
typedef HRESULT (WINAPI *PFN_D3D12SerializeRootSignature_)(const D3D12_ROOT_SIGNATURE_DESC *,
    D3D_ROOT_SIGNATURE_VERSION, ID3DBlob **, ID3DBlob **);
typedef HRESULT (WINAPI *PFN_CreateDXGIFactory1_)(REFIID, void **);
typedef HRESULT (WINAPI *PFN_D3DCompile_)(LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO *,
    ID3DInclude *, LPCSTR, LPCSTR, UINT, UINT, ID3DBlob **, ID3DBlob **);

/* gpu/dxil-corpus/hlsl/01_cs_buffer_add.hlsl */
static const char cs_buffer_add_hlsl[] =
    "RWStructuredBuffer<float> Out : register(u0);\n"
    "StructuredBuffer<float> A : register(t0);\n"
    "StructuredBuffer<float> B : register(t1);\n"
    "[numthreads(64, 1, 1)]\n"
    "void main(uint3 tid : SV_DispatchThreadID)\n"
    "{\n"
    "    Out[tid.x] = A[tid.x] + B[tid.x];\n"
    "}\n";

static HMODULE load_sibling(const char *dll)
{
    char path[MAX_PATH] = {0};
    DWORD n = GetModuleFileNameA(NULL, path, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return NULL;
    char *slash = strrchr(path, '\\');
    if (!slash) return NULL;
    slash[1] = '\0';
    strcat(path, dll);
    if (GetFileAttributesA(path) == INVALID_FILE_ATTRIBUTES)
        return LoadLibraryExA(dll, NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    return LoadLibraryA(path);
}

/* Lists every DXGI adapter. Returns the first that matches pick (or adapter
 * 0, the default, when pick is empty) with its description in *chosen, or
 * NULL. */
static IDXGIAdapter1 *find_adapter(const struct d3dident_pick *pick, DXGI_ADAPTER_DESC1 *chosen)
{
    HMODULE dxgi = LoadLibraryExA("dxgi.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!dxgi) { printf("adapter: cannot load dxgi.dll\n"); return NULL; }
    PFN_CreateDXGIFactory1_ create =
        (PFN_CreateDXGIFactory1_)(void *)GetProcAddress(dxgi, "CreateDXGIFactory1");
    IDXGIFactory1 *f = NULL;
    if (!create || FAILED(create(&IID_IDXGIFactory1, (void **)&f))) {
        printf("adapter: CreateDXGIFactory1 failed\n"); return NULL;
    }
    IDXGIAdapter1 *a = NULL, *hit = NULL;
    for (UINT i = 0; IDXGIFactory1_EnumAdapters1(f, i, &a) == S_OK; i++) {
        DXGI_ADAPTER_DESC1 d;
        if (SUCCEEDED(IDXGIAdapter1_GetDesc1(a, &d))) {
            printf("adapter %u: %ls | vendor 0x%04x device 0x%04x | luid %08lx:%08lx | flags 0x%x\n",
                   i, d.Description, d.VendorId, d.DeviceId,
                   (unsigned long)d.AdapterLuid.HighPart, (unsigned long)d.AdapterLuid.LowPart,
                   d.Flags);
            if (!hit && (d3dident_any(pick) ? d3dident_matches(pick, &d) : i == 0)) {
                hit = a;
                *chosen = d;
                continue;
            }
        }
        IDXGIAdapter1_Release(a);
    }
    IDXGIFactory1_Release(f);
    return hit;
}

/* cs_5_0 DXBC for cs_buffer_add_hlsl from the system d3dcompiler_47.dll. */
static void *compile_dxbc(SIZE_T *out_len)
{
    HMODULE c = LoadLibraryExA("d3dcompiler_47.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!c) { printf("FAIL: cannot load d3dcompiler_47.dll\n"); return NULL; }
    PFN_D3DCompile_ compile = (PFN_D3DCompile_)(void *)GetProcAddress(c, "D3DCompile");
    if (!compile) { printf("FAIL: no D3DCompile\n"); return NULL; }
    ID3DBlob *code = NULL, *err = NULL;
    HRESULT hr = compile(cs_buffer_add_hlsl, sizeof(cs_buffer_add_hlsl) - 1, "01_cs_buffer_add.hlsl",
                         NULL, NULL, "main", "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &err);
    if (FAILED(hr)) {
        printf("FAIL: D3DCompile 0x%08lx %s\n", (unsigned long)hr,
               err ? (const char *)ID3D10Blob_GetBufferPointer(err) : "");
        return NULL;
    }
    SIZE_T n = ID3D10Blob_GetBufferSize(code);
    void *buf = malloc(n);
    if (!buf) return NULL;
    memcpy(buf, ID3D10Blob_GetBufferPointer(code), n);
    *out_len = n;
    return buf;
}

static void *read_file(const char *path, SIZE_T *out_len)
{
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long len = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (len <= 0) { fclose(f); return NULL; }
    void *buf = malloc((size_t)len);
    if (!buf) { fclose(f); return NULL; }
    if (fread(buf, 1, (size_t)len, f) != (size_t)len) { free(buf); fclose(f); return NULL; }
    fclose(f);
    *out_len = (SIZE_T)len;
    return buf;
}

/* Buffers only -- every resource in this test is a linear buffer, so one
 * helper covers all of them. */
static HRESULT make_buffer(ID3D12Device *dev, UINT64 bytes, D3D12_HEAP_TYPE heap,
                           D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES state,
                           ID3D12Resource **out)
{
    D3D12_HEAP_PROPERTIES hp;
    memset(&hp, 0, sizeof hp);
    hp.Type = heap;
    hp.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_UNKNOWN;
    hp.MemoryPoolPreference = D3D12_MEMORY_POOL_UNKNOWN;
    hp.CreationNodeMask = 1;
    hp.VisibleNodeMask = 1;

    D3D12_RESOURCE_DESC rd;
    memset(&rd, 0, sizeof rd);
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Width = bytes;
    rd.Height = 1;
    rd.DepthOrArraySize = 1;
    rd.MipLevels = 1;
    rd.Format = DXGI_FORMAT_UNKNOWN;
    rd.SampleDesc.Count = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    rd.Flags = flags;

    return ID3D12Device_CreateCommittedResource(dev, &hp, D3D12_HEAP_FLAG_NONE,
                                                &rd, state, NULL,
                                                &IID_ID3D12Resource, (void **)out);
}

int main(int argc, char **argv)
{
    const char *dxil_path = "01_cs_buffer_add.dxil";
    struct d3dident_pick pick;
    int use_dxbc = 0;
    memset(&pick, 0, sizeof pick);
    setvbuf(stdout, NULL, _IONBF, 0);
    for (int i = 1; i < argc; i++) {
        int took = d3dident_take_arg(argc, argv, &i, &pick);
        if (took < 0) return 6;
        if (took) continue;
        if (!strcmp(argv[i], "--dxbc")) use_dxbc = 1;
        else dxil_path = argv[i];
    }
    printf("d3dcompute -- full D3D12 execution path, %s\n",
           use_dxbc ? "cs_5_0 DXBC from d3dcompiler_47" : "real signed DXIL");
    if (!use_dxbc) printf("shader: %s\n", dxil_path);
    printf("\n");

    SIZE_T dxil_len = 0;
    void *dxil = use_dxbc ? compile_dxbc(&dxil_len) : read_file(dxil_path, &dxil_len);
    if (!dxil) { if (!use_dxbc) printf("FAIL: cannot read %s\n", dxil_path); return 2; }
    printf("%s: %llu bytes, magic %.4s\n", use_dxbc ? "DXBC" : "DXIL",
           (unsigned long long)dxil_len, (char *)dxil);

    /* Every adapter is listed; with no choice the device goes on the default
     * adapter (NULL, as before) and the identity line describes adapter 0. */
    DXGI_ADAPTER_DESC1 chosen;
    memset(&chosen, 0, sizeof chosen);
    d3dident_print_pick(&pick);
    IDXGIAdapter1 *adapter = find_adapter(&pick, &chosen);
    if (!adapter && d3dident_any(&pick)) { printf("FAIL: no adapter matches the choice\n"); return 6; }
    if (adapter && !d3dident_any(&pick)) { IDXGIAdapter1_Release(adapter); adapter = NULL; }

    HMODULE h = load_sibling("d3d12.dll");
    if (!h) { printf("FAIL: cannot load d3d12.dll\n"); return 2; }

    PFN_D3D12CreateDevice_ pCreateDevice =
        (PFN_D3D12CreateDevice_)(void *)GetProcAddress(h, "D3D12CreateDevice");
    PFN_D3D12SerializeRootSignature_ pSerializeRS =
        (PFN_D3D12SerializeRootSignature_)(void *)GetProcAddress(h, "D3D12SerializeRootSignature");
    if (!pCreateDevice || !pSerializeRS) { printf("FAIL: missing d3d12 exports\n"); return 3; }

    ID3D12Device *dev = NULL;
    HRESULT hr = pCreateDevice((IUnknown *)adapter, D3D_FEATURE_LEVEL_11_0, &IID_ID3D12Device, (void **)&dev);
    d3dident_print(&chosen, D3DIDENT_UMD_DX12);
    d3dident_print_modules();
    if (FAILED(hr) || !dev) { printf("FAIL: D3D12CreateDevice 0x%08lx\n", (unsigned long)hr); return 4; }
    printf("device: created\n");

    /* Root signature: three root descriptors matching the HLSL registers --
     * u0 = Out (UAV), t0 = A, t1 = B (SRVs). No descriptor heap needed. */
    D3D12_ROOT_PARAMETER rp[3];
    memset(rp, 0, sizeof rp);
    rp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    rp[0].Descriptor.ShaderRegister = 0;
    rp[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    rp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
    rp[1].Descriptor.ShaderRegister = 0;
    rp[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    rp[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
    rp[2].Descriptor.ShaderRegister = 1;
    rp[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    D3D12_ROOT_SIGNATURE_DESC rsd;
    memset(&rsd, 0, sizeof rsd);
    rsd.NumParameters = 3;
    rsd.pParameters = rp;

    ID3DBlob *rs_blob = NULL, *rs_err = NULL;
    hr = pSerializeRS(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &rs_blob, &rs_err);
    if (FAILED(hr)) {
        printf("FAIL: SerializeRootSignature 0x%08lx %s\n", (unsigned long)hr,
               rs_err ? (const char *)ID3D10Blob_GetBufferPointer(rs_err) : "");
        return 4;
    }
    ID3D12RootSignature *rs = NULL;
    hr = ID3D12Device_CreateRootSignature(dev, 0,
            ID3D10Blob_GetBufferPointer(rs_blob), ID3D10Blob_GetBufferSize(rs_blob),
            &IID_ID3D12RootSignature, (void **)&rs);
    if (FAILED(hr)) { printf("FAIL: CreateRootSignature 0x%08lx\n", (unsigned long)hr); return 4; }
    printf("root signature: created (3 root descriptors)\n");

    D3D12_COMPUTE_PIPELINE_STATE_DESC pd;
    memset(&pd, 0, sizeof pd);
    pd.pRootSignature = rs;
    pd.CS.pShaderBytecode = dxil;
    pd.CS.BytecodeLength = dxil_len;
    ID3D12PipelineState *pso = NULL;
    hr = ID3D12Device_CreateComputePipelineState(dev, &pd, &IID_ID3D12PipelineState, (void **)&pso);
    if (FAILED(hr)) { printf("FAIL: CreateComputePipelineState 0x%08lx\n", (unsigned long)hr); return 4; }
    printf("PSO: created from real DXIL\n");

    const UINT64 bytes = NUM_ELEMS * sizeof(float);
    ID3D12Resource *bufA = NULL, *bufB = NULL, *bufOut = NULL, *bufRead = NULL;
    if (FAILED(make_buffer(dev, bytes, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_FLAG_NONE,
                           D3D12_RESOURCE_STATE_GENERIC_READ, &bufA)) ||
        FAILED(make_buffer(dev, bytes, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_FLAG_NONE,
                           D3D12_RESOURCE_STATE_GENERIC_READ, &bufB)) ||
        FAILED(make_buffer(dev, bytes, D3D12_HEAP_TYPE_DEFAULT,
                           D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                           D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &bufOut)) ||
        FAILED(make_buffer(dev, bytes, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_FLAG_NONE,
                           D3D12_RESOURCE_STATE_COPY_DEST, &bufRead))) {
        printf("FAIL: buffer creation\n"); return 4;
    }
    printf("buffers: 4 created (%llu B each)\n", (unsigned long long)bytes);

    /* A[i] = i, B[i] = 2i  =>  Out[i] must be 3i. */
    D3D12_RANGE nored = {0, 0};
    float *pa = NULL, *pb = NULL;
    if (FAILED(ID3D12Resource_Map(bufA, 0, &nored, (void **)&pa)) ||
        FAILED(ID3D12Resource_Map(bufB, 0, &nored, (void **)&pb))) {
        printf("FAIL: Map upload buffers\n"); return 4;
    }
    for (int i = 0; i < NUM_ELEMS; i++) { pa[i] = (float)i; pb[i] = (float)(2 * i); }
    ID3D12Resource_Unmap(bufA, 0, NULL);
    ID3D12Resource_Unmap(bufB, 0, NULL);

    D3D12_COMMAND_QUEUE_DESC qd;
    memset(&qd, 0, sizeof qd);
    qd.Type = D3D12_COMMAND_LIST_TYPE_COMPUTE;
    ID3D12CommandQueue *q = NULL;
    ID3D12CommandAllocator *alloc = NULL;
    ID3D12GraphicsCommandList *cl = NULL;
    if (FAILED(ID3D12Device_CreateCommandQueue(dev, &qd, &IID_ID3D12CommandQueue, (void **)&q)) ||
        FAILED(ID3D12Device_CreateCommandAllocator(dev, D3D12_COMMAND_LIST_TYPE_COMPUTE,
                    &IID_ID3D12CommandAllocator, (void **)&alloc)) ||
        FAILED(ID3D12Device_CreateCommandList(dev, 0, D3D12_COMMAND_LIST_TYPE_COMPUTE,
                    alloc, pso, &IID_ID3D12GraphicsCommandList, (void **)&cl))) {
        printf("FAIL: queue/allocator/list creation\n"); return 4;
    }
    printf("queue + command list: created\n");

    ID3D12GraphicsCommandList_SetComputeRootSignature(cl, rs);
    ID3D12GraphicsCommandList_SetPipelineState(cl, pso);
    ID3D12GraphicsCommandList_SetComputeRootUnorderedAccessView(cl, 0,
        ID3D12Resource_GetGPUVirtualAddress(bufOut));
    ID3D12GraphicsCommandList_SetComputeRootShaderResourceView(cl, 1,
        ID3D12Resource_GetGPUVirtualAddress(bufA));
    ID3D12GraphicsCommandList_SetComputeRootShaderResourceView(cl, 2,
        ID3D12Resource_GetGPUVirtualAddress(bufB));
    ID3D12GraphicsCommandList_Dispatch(cl, 1, 1, 1);   /* 64 threads == NUM_ELEMS */

    D3D12_RESOURCE_BARRIER br;
    memset(&br, 0, sizeof br);
    br.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    br.Transition.pResource = bufOut;
    br.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    br.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    br.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    ID3D12GraphicsCommandList_ResourceBarrier(cl, 1, &br);
    ID3D12GraphicsCommandList_CopyResource(cl, bufRead, bufOut);

    hr = ID3D12GraphicsCommandList_Close(cl);
    if (FAILED(hr)) { printf("FAIL: Close 0x%08lx\n", (unsigned long)hr); return 4; }

    ID3D12CommandList *lists[1] = { (ID3D12CommandList *)cl };
    ID3D12CommandQueue_ExecuteCommandLists(q, 1, lists);
    printf("dispatch: submitted\n");

    ID3D12Fence *fence = NULL;
    if (FAILED(ID3D12Device_CreateFence(dev, 0, D3D12_FENCE_FLAG_NONE,
                                        &IID_ID3D12Fence, (void **)&fence))) {
        printf("FAIL: CreateFence\n"); return 4;
    }
    HANDLE ev = CreateEventA(NULL, FALSE, FALSE, NULL);
    ID3D12CommandQueue_Signal(q, fence, 1);
    if (ID3D12Fence_GetCompletedValue(fence) < 1) {
        ID3D12Fence_SetEventOnCompletion(fence, 1, ev);
        if (WaitForSingleObject(ev, 10000) != WAIT_OBJECT_0) {
            printf("FAIL: fence wait timed out\n"); return 4;
        }
    }
    printf("fence: signalled, GPU work complete\n\n");

    float *res = NULL;
    D3D12_RANGE full = {0, (SIZE_T)bytes};
    if (FAILED(ID3D12Resource_Map(bufRead, 0, &full, (void **)&res))) {
        printf("FAIL: Map readback\n"); return 4;
    }

    int bad = 0;
    for (int i = 0; i < NUM_ELEMS; i++) {
        float want = (float)(3 * i);
        if (res[i] != want) {
            if (bad < 8)
                printf("  MISMATCH [%2d] got %.1f want %.1f\n", i, res[i], want);
            bad++;
        }
    }
    printf("first 8 results: ");
    for (int i = 0; i < 8; i++) printf("%.0f ", res[i]);
    printf("\nlast  4 results: ");
    for (int i = NUM_ELEMS - 4; i < NUM_ELEMS; i++) printf("%.0f ", res[i]);
    printf("\n\n");
    ID3D12Resource_Unmap(bufRead, 0, NULL);

    if (bad) { printf("FAIL: %d/%d elements wrong\n", bad, NUM_ELEMS); return 5; }
    printf("PASS: all %d elements correct (Out[i] == 3i)\n", NUM_ELEMS);

    CloseHandle(ev);
    free(dxil);
    return 0;
}
