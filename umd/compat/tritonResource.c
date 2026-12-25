/*
 * Copyright 2026 Turing Software LLC
 * Copyright 2026 Aurora Silicon contributors
 * SPDX-License-Identifier: MIT
 *
 * Aurora resource seam for the vendored Triton DDI bridge.
 *
 * This file is derived from Triton's MIT tritonResource.c at the commit
 * recorded in vendor/triton/PROVENANCE.txt.  The DDI-to-D3D11 forwarding
 * remains structurally the same; the virtio blob/res_id/dmabuf sharing model
 * is deliberately absent.
 *
 * STORAGE MODEL
 * -------------
 * Resources created below are real ID3D11 resources owned by the renamed
 * DXVK backend.  DXVK reaches Honeykrisp, whose Windows winsys allocates only
 * through D3DKMT/dxgkrnl.  There is no CPU-side shadow or AGX private-device
 * allocation here.
 *
 * Ordinary shared/present resources use one resource-owned dxgkrnl
 * allocation. An exact mode-sized flip primary uses that same one-allocation
 * shape with PRIMARY|SHAREABLE|DIRECT_SCANOUT. Triton returns the allocation
 * to DXGI and imports it into Honeykrisp as borrowed storage; GPU PTEs and DCP
 * therefore consume the same KMD-owned native pages. There is no donor,
 * adopter, hidden allocation, CPU shadow, or present-time copy.
 * Standard CPU-visible primaries reopened by the runtime retain their WC
 * role and exact allocation handle. Their separate GPU mirror and display
 * snapshots, including bidirectional coherence, are owned by the KMD.
 *
 * The old borrowed-allocation/adoption and bounded CPU-copy paths remain only
 * behind the explicit non-bridge A/B mode. Once HONEYKRISP_RT_DEVICE requests
 * the callback bridge, an unclaimed or incomplete handoff fails closed so a
 * bridge fault can never silently fall through to a second lifetime owner.
 */

#include "triton.h"
#include "tritonBridge.h"
#include "tritonDxgi.h"
#include "triton_log.h"
#include "tritonFirstDraw.h"
#include "agxw_contract.h"

#include <stdint.h>
#include <winioctl.h>

typedef uint64_t TRITON_VK_IMAGE;
typedef struct TRITON_VK_MEMORY_REQUIREMENTS {
    uint64_t size;
    uint64_t alignment;
    uint32_t memoryTypeBits;
    uint32_t padding;
} TRITON_VK_MEMORY_REQUIREMENTS;

typedef struct TRITON_VK_IMAGE_SUBRESOURCE {
    uint32_t aspectMask;
    uint32_t mipLevel;
    uint32_t arrayLayer;
} TRITON_VK_IMAGE_SUBRESOURCE;

typedef struct TRITON_VK_SUBRESOURCE_LAYOUT {
    uint64_t offset;
    uint64_t size;
    uint64_t rowPitch;
    uint64_t arrayPitch;
    uint64_t depthPitch;
} TRITON_VK_SUBRESOURCE_LAYOUT;

typedef struct TRITON_VK_INTEROP_DEVICE TRITON_VK_INTEROP_DEVICE;
typedef struct TRITON_VK_INTEROP_DEVICE1 TRITON_VK_INTEROP_DEVICE1;
typedef struct TRITON_VK_INTEROP_SURFACE TRITON_VK_INTEROP_SURFACE;

typedef struct TRITON_VK_INTEROP_DEVICE_VTBL {
    HRESULT (STDMETHODCALLTYPE *QueryInterface)(TRITON_VK_INTEROP_DEVICE *,
                                                 REFIID, void **);
    ULONG (STDMETHODCALLTYPE *AddRef)(TRITON_VK_INTEROP_DEVICE *);
    ULONG (STDMETHODCALLTYPE *Release)(TRITON_VK_INTEROP_DEVICE *);
    void (STDMETHODCALLTYPE *GetVulkanHandles)(TRITON_VK_INTEROP_DEVICE *,
                                                void **, void **, void **);
} TRITON_VK_INTEROP_DEVICE_VTBL;

struct TRITON_VK_INTEROP_DEVICE {
    const TRITON_VK_INTEROP_DEVICE_VTBL *lpVtbl;
};

/* Flat C form of DXVK's IDXGIVkInteropDevice1 vtable. The first nine methods
 * are the inherited IUnknown/IDXGIVkInteropDevice slots; the Aurora local-
 * allocation method is appended after the stock Device1 methods so every
 * pre-existing slot remains ABI-identical. */
typedef struct TRITON_VK_INTEROP_DEVICE1_VTBL {
    HRESULT (STDMETHODCALLTYPE *QueryInterface)(TRITON_VK_INTEROP_DEVICE1 *,
                                                 REFIID, void **);
    ULONG (STDMETHODCALLTYPE *AddRef)(TRITON_VK_INTEROP_DEVICE1 *);
    ULONG (STDMETHODCALLTYPE *Release)(TRITON_VK_INTEROP_DEVICE1 *);
    void (STDMETHODCALLTYPE *GetVulkanHandles)(TRITON_VK_INTEROP_DEVICE1 *,
                                                void **, void **, void **);
    void (STDMETHODCALLTYPE *GetSubmissionQueue)(TRITON_VK_INTEROP_DEVICE1 *,
                                                  void **, uint32_t *);
    void (STDMETHODCALLTYPE *TransitionSurfaceLayout)(
        TRITON_VK_INTEROP_DEVICE1 *, TRITON_VK_INTEROP_SURFACE *,
        const void *, uint32_t, uint32_t);
    void (STDMETHODCALLTYPE *FlushRenderingCommands)(
        TRITON_VK_INTEROP_DEVICE1 *);
    void (STDMETHODCALLTYPE *LockSubmissionQueue)(
        TRITON_VK_INTEROP_DEVICE1 *);
    void (STDMETHODCALLTYPE *ReleaseSubmissionQueue)(
        TRITON_VK_INTEROP_DEVICE1 *);
    void (STDMETHODCALLTYPE *GetSubmissionQueue1)(
        TRITON_VK_INTEROP_DEVICE1 *, void **, uint32_t *, uint32_t *);
    HRESULT (STDMETHODCALLTYPE *CreateTexture2DFromVkImage)(
        TRITON_VK_INTEROP_DEVICE1 *, const D3D11_TEXTURE2D_DESC1 *,
        TRITON_VK_IMAGE, ID3D11Texture2D **);
    HRESULT (STDMETHODCALLTYPE *CreateTexture2DFromD3DKMTAllocation)(
        TRITON_VK_INTEROP_DEVICE1 *, const D3D11_TEXTURE2D_DESC1 *, UINT,
        ID3D11Texture2D **);
    HRESULT (STDMETHODCALLTYPE *CreateTexture2DFromNtShareHandle)(
        TRITON_VK_INTEROP_DEVICE1 *, const D3D11_TEXTURE2D_DESC1 *, HANDLE,
        ID3D11Texture2D **);
} TRITON_VK_INTEROP_DEVICE1_VTBL;

struct TRITON_VK_INTEROP_DEVICE1 {
    const TRITON_VK_INTEROP_DEVICE1_VTBL *lpVtbl;
};

typedef struct TRITON_VK_INTEROP_SURFACE_VTBL {
    HRESULT (STDMETHODCALLTYPE *QueryInterface)(TRITON_VK_INTEROP_SURFACE *,
                                                 REFIID, void **);
    ULONG (STDMETHODCALLTYPE *AddRef)(TRITON_VK_INTEROP_SURFACE *);
    ULONG (STDMETHODCALLTYPE *Release)(TRITON_VK_INTEROP_SURFACE *);
    HRESULT (STDMETHODCALLTYPE *GetDevice)(TRITON_VK_INTEROP_SURFACE *,
                                            TRITON_VK_INTEROP_DEVICE **);
    HRESULT (STDMETHODCALLTYPE *GetVulkanImageInfo)(
        TRITON_VK_INTEROP_SURFACE *, TRITON_VK_IMAGE *, uint32_t *, void *);
} TRITON_VK_INTEROP_SURFACE_VTBL;

struct TRITON_VK_INTEROP_SURFACE {
    const TRITON_VK_INTEROP_SURFACE_VTBL *lpVtbl;
};

typedef void *(WINAPI *PFN_TRITON_VK_GET_DEVICE_PROC_ADDR)(
    void *, const char *);
typedef void (WINAPI *PFN_TRITON_VK_GET_IMAGE_MEMORY_REQUIREMENTS)(
    void *, TRITON_VK_IMAGE, TRITON_VK_MEMORY_REQUIREMENTS *);
typedef void (WINAPI *PFN_TRITON_VK_GET_IMAGE_SUBRESOURCE_LAYOUT)(
    void *, TRITON_VK_IMAGE, const TRITON_VK_IMAGE_SUBRESOURCE *,
    TRITON_VK_SUBRESOURCE_LAYOUT *);

static void tritonResourceHoldDevice(PTRITON_DEVICE pD, PTRITON_RESOURCE r);
static void tritonResourceReleaseDevice(PTRITON_DEVICE pD, PTRITON_RESOURCE r);

static const GUID TRITON_IID_IDXGIVkInteropSurface = {
    0x5546cf8c, 0x77e7, 0x4341,
    {0xb0, 0x5d, 0x8d, 0x4d, 0x50, 0x00, 0xe7, 0x7d}
};

static const GUID TRITON_IID_IDXGIVkInteropDevice1 = {
    0xe2ef5fa5, 0xdc21, 0x4af7,
    {0x90, 0xc4, 0xf6, 0x7e, 0xf6, 0xa0, 0x93, 0x24}
};

typedef struct TRITON_SHARED_TEXTURE_METADATA {
    UINT Width;
    UINT Height;
    UINT MipLevels;
    UINT ArraySize;
    DXGI_FORMAT Format;
    DXGI_SAMPLE_DESC SampleDesc;
    D3D11_USAGE Usage;
    UINT BindFlags;
    UINT CPUAccessFlags;
    UINT MiscFlags;
    D3D11_TEXTURE_LAYOUT TextureLayout;
} TRITON_SHARED_TEXTURE_METADATA;

#define TRITON_D3D11_MISC_RUNTIME_RESOURCE 0x20000000u

/* Disposable real-runtime AllocateCb-pair probe.  These dimensions are
 * intentionally awkward so the hook cannot collide with an application
 * texture by accident; the exact image name and opt-in environment variable
 * are independently required below. */
#define TRITON_ALLOC_PAIR_PROBE_IMAGE "aurora-allocpair-probe.exe"
#define TRITON_ALLOC_PAIR_PROBE_ENV "AURORA_ALLOC_PAIR_PROBE"
#define TRITON_ALLOC_PAIR_PROBE_WIDTH 257u
#define TRITON_ALLOC_PAIR_PROBE_HEIGHT 129u

_Static_assert(sizeof(TRITON_VK_MEMORY_REQUIREMENTS) == 24u,
               "Vulkan memory-requirements ABI drift");
_Static_assert(sizeof(TRITON_VK_IMAGE_SUBRESOURCE) == 12u,
               "Vulkan image-subresource ABI drift");
_Static_assert(sizeof(TRITON_VK_SUBRESOURCE_LAYOUT) == 40u,
               "Vulkan subresource-layout ABI drift");
_Static_assert(sizeof(TRITON_SHARED_TEXTURE_METADATA) == 48u,
               "DXVK shared-texture metadata ABI drift");

#define TRITON_IOCTL_SHARED_GPU_RESOURCE_SET_METADATA \
    CTL_CODE(FILE_DEVICE_VIDEO, 4, METHOD_BUFFERED, FILE_WRITE_ACCESS)

SIZE_T APIENTRY
tritonCalcPrivateResourceSize(D3D10DDI_HDEVICE hDevice,
                              const D3D11DDIARG_CREATERESOURCE *pArgs)
{
    TRITON_DDI_GUARD(hDevice.pDrvPrivate, return 0);
    (void)hDevice;
    (void)pArgs;
    return sizeof(TRITON_RESOURCE);
}

SIZE_T APIENTRY
tritonCalcPrivateOpenedResourceSize(D3D10DDI_HDEVICE hDevice,
                                    const D3D10DDIARG_OPENRESOURCE *pArgs)
{
    TRITON_DDI_GUARD(hDevice.pDrvPrivate, return 0);
    (void)hDevice;
    (void)pArgs;
    return sizeof(TRITON_RESOURCE);
}

static void
tritonTranslateUsage(const D3D11DDIARG_CREATERESOURCE *a,
                     D3D11_USAGE *usage, UINT *cpu, UINT *bind, UINT *misc)
{
    UINT b = 0;
    UINT m = 0;

    switch (a->Usage) {
    case D3D10_DDI_USAGE_IMMUTABLE: *usage = D3D11_USAGE_IMMUTABLE; break;
    case D3D10_DDI_USAGE_DYNAMIC:   *usage = D3D11_USAGE_DYNAMIC; break;
    case D3D10_DDI_USAGE_STAGING:   *usage = D3D11_USAGE_STAGING; break;
    default:                        *usage = D3D11_USAGE_DEFAULT; break;
    }

    *cpu = 0;
    if (a->MapFlags & D3D10_DDI_CPU_ACCESS_READ)
        *cpu |= D3D11_CPU_ACCESS_READ;
    if (a->MapFlags & D3D10_DDI_CPU_ACCESS_WRITE)
        *cpu |= D3D11_CPU_ACCESS_WRITE;

    if (a->BindFlags & D3D10_DDI_BIND_VERTEX_BUFFER)   b |= D3D11_BIND_VERTEX_BUFFER;
    if (a->BindFlags & D3D10_DDI_BIND_INDEX_BUFFER)    b |= D3D11_BIND_INDEX_BUFFER;
    if (a->BindFlags & D3D10_DDI_BIND_CONSTANT_BUFFER) b |= D3D11_BIND_CONSTANT_BUFFER;
    if (a->BindFlags & D3D10_DDI_BIND_SHADER_RESOURCE) b |= D3D11_BIND_SHADER_RESOURCE;
    if (a->BindFlags & D3D10_DDI_BIND_STREAM_OUTPUT)   b |= D3D11_BIND_STREAM_OUTPUT;
    if (a->BindFlags & D3D10_DDI_BIND_RENDER_TARGET)   b |= D3D11_BIND_RENDER_TARGET;
    if (a->BindFlags & D3D10_DDI_BIND_DEPTH_STENCIL)   b |= D3D11_BIND_DEPTH_STENCIL;
    if (a->BindFlags & D3D11_DDI_BIND_UNORDERED_ACCESS) b |= D3D11_BIND_UNORDERED_ACCESS;
    if (a->BindFlags & D3D11_DDI_BIND_DECODER)          b |= D3D11_BIND_DECODER;
    if (a->BindFlags & D3D11_DDI_BIND_VIDEO_ENCODER)    b |= D3D11_BIND_VIDEO_ENCODER;

    if (a->MiscFlags & D3D10_DDI_RESOURCE_AUTO_GEN_MIP_MAP)
        m |= D3D11_RESOURCE_MISC_GENERATE_MIPS;
    if (a->MiscFlags & D3D11_DDI_RESOURCE_MISC_DRAWINDIRECT_ARGS)
        m |= D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS;
    if (a->MiscFlags & D3D11_DDI_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS)
        m |= D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
    if (a->MiscFlags & D3D11_DDI_RESOURCE_MISC_BUFFER_STRUCTURED)
        m |= D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
    if (a->MiscFlags & D3D11_DDI_RESOURCE_MISC_RESOURCE_CLAMP)
        m |= D3D11_RESOURCE_MISC_RESOURCE_CLAMP;

    *bind = b;
    *misc = m;
}

/* The D3DDDIFORMAT recorded in a shareable allocation's standard descriptor
 * is the only format the opening process learns: OpenResource rebuilds the
 * texture from it. A format missing here cannot cross a process boundary.
 *
 * DComp creates its surfaces MISC_SHARED in the application and DWM opens
 * them. Besides BGRA it uses A8_UNORM surfaces as alpha masks (every
 * ShellHost/Explorer/StartMenu device creates one at start-up), and FP16 /
 * 10-bit surfaces for HDR/WCG content. Those used to be declined by the
 * aliased path and silently created process-local: CreateResource succeeded,
 * but the runtime's shared handle named no allocation, so DWM could not open
 * the surface and drew nothing for it. Driver key AgxwSharedBgraOnly=1
 * (REG_DWORD) restores the 32-bit-only rule. */
#define TRITON_STD_DESC_DXGI_TAG 0x8000u
static BOOL
tritonDxgiToD3dFormat(DXGI_FORMAT format, BOOL primary, uint32_t *out)
{
    if (out == NULL)
        return FALSE;
    /* Legacy D3DDDIFMT values do not encode the sRGB transfer function.
     * Preserve it across shared opens while retaining standard primaries. */
    if (!primary && (format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB ||
                     format == DXGI_FORMAT_B8G8R8X8_UNORM_SRGB ||
                     format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB)) {
        *out = TRITON_STD_DESC_DXGI_TAG | (uint32_t)format;
        return TRUE;
    }
    switch (format) {
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        *out = (uint32_t)D3DDDIFMT_A8R8G8B8;
        return TRUE;
    case DXGI_FORMAT_B8G8R8X8_UNORM:
    case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
        *out = (uint32_t)D3DDDIFMT_X8R8G8B8;
        return TRUE;
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        if (primary)
            return FALSE;
        *out = (uint32_t)D3DDDIFMT_A8B8G8R8;
        return TRUE;
    case DXGI_FORMAT_A8_UNORM:
        if (primary || tritonFdSharedBgraOnly())
            return FALSE;
        *out = (uint32_t)D3DDDIFMT_A8;
        return TRUE;
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
        if (tritonFdSharedBgraOnly())
            return FALSE;
        *out = (uint32_t)D3DDDIFMT_A16B16G16R16F;
        return TRUE;
    case DXGI_FORMAT_R10G10B10A2_UNORM:
        if (tritonFdSharedBgraOnly())
            return FALSE;
        *out = (uint32_t)D3DDDIFMT_A2B10G10R10;
        return TRUE;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
    case DXGI_FORMAT_B8G8R8X8_TYPELESS:
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
    case DXGI_FORMAT_R8G8B8A8_UINT:
    case DXGI_FORMAT_R8G8B8A8_SNORM:
    case DXGI_FORMAT_R8G8B8A8_SINT:
    case DXGI_FORMAT_R16G16B16A16_UNORM:
    case DXGI_FORMAT_R16G16B16A16_UINT:
    case DXGI_FORMAT_R16G16B16A16_SNORM:
    case DXGI_FORMAT_R16G16B16A16_SINT:
    case DXGI_FORMAT_R16G16B16A16_TYPELESS:
    case DXGI_FORMAT_R10G10B10A2_UINT:
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:
    case DXGI_FORMAT_R11G11B10_FLOAT:
    case DXGI_FORMAT_R8_UNORM:
    case DXGI_FORMAT_R8_UINT:
    case DXGI_FORMAT_R8_SNORM:
    case DXGI_FORMAT_R8_SINT:
    case DXGI_FORMAT_R8_TYPELESS:
    case DXGI_FORMAT_R8G8_UNORM:
    case DXGI_FORMAT_R8G8_UINT:
    case DXGI_FORMAT_R8G8_SNORM:
    case DXGI_FORMAT_R8G8_SINT:
    case DXGI_FORMAT_R8G8_TYPELESS:
    case DXGI_FORMAT_R16_FLOAT:
    case DXGI_FORMAT_R16_UNORM:
    case DXGI_FORMAT_R16_UINT:
    case DXGI_FORMAT_R16_SNORM:
    case DXGI_FORMAT_R16_SINT:
    case DXGI_FORMAT_R16_TYPELESS:
    case DXGI_FORMAT_R16G16_FLOAT:
    case DXGI_FORMAT_R16G16_UNORM:
    case DXGI_FORMAT_R16G16_UINT:
    case DXGI_FORMAT_R16G16_SNORM:
    case DXGI_FORMAT_R16G16_SINT:
    case DXGI_FORMAT_R16G16_TYPELESS:
    case DXGI_FORMAT_R32_FLOAT:
    case DXGI_FORMAT_R32_UINT:
    case DXGI_FORMAT_R32_SINT:
    case DXGI_FORMAT_R32_TYPELESS:
    case DXGI_FORMAT_R32G32_FLOAT:
    case DXGI_FORMAT_R32G32_UINT:
    case DXGI_FORMAT_R32G32_SINT:
    case DXGI_FORMAT_R32G32_TYPELESS:
    case DXGI_FORMAT_R32G32B32A32_FLOAT:
    case DXGI_FORMAT_R32G32B32A32_UINT:
    case DXGI_FORMAT_R32G32B32A32_SINT:
    case DXGI_FORMAT_R32G32B32A32_TYPELESS:
    case DXGI_FORMAT_B5G6R5_UNORM:
    case DXGI_FORMAT_B5G5R5A1_UNORM:
    case DXGI_FORMAT_B4G4R4A4_UNORM:
    case DXGI_FORMAT_BC1_TYPELESS:
    case DXGI_FORMAT_BC1_UNORM:
    case DXGI_FORMAT_BC1_UNORM_SRGB:
    case DXGI_FORMAT_BC2_TYPELESS:
    case DXGI_FORMAT_BC2_UNORM:
    case DXGI_FORMAT_BC2_UNORM_SRGB:
    case DXGI_FORMAT_BC3_TYPELESS:
    case DXGI_FORMAT_BC3_UNORM:
    case DXGI_FORMAT_BC3_UNORM_SRGB:
    case DXGI_FORMAT_BC4_TYPELESS:
    case DXGI_FORMAT_BC4_UNORM:
    case DXGI_FORMAT_BC4_SNORM:
    case DXGI_FORMAT_BC5_TYPELESS:
    case DXGI_FORMAT_BC5_UNORM:
    case DXGI_FORMAT_BC5_SNORM:
    case DXGI_FORMAT_BC6H_TYPELESS:
    case DXGI_FORMAT_BC6H_UF16:
    case DXGI_FORMAT_BC6H_SF16:
    case DXGI_FORMAT_BC7_TYPELESS:
    case DXGI_FORMAT_BC7_UNORM:
    case DXGI_FORMAT_BC7_UNORM_SRGB:
        if (primary || tritonFdSharedBgraOnly() || (uint32_t)format == 0u ||
            (uint32_t)format >= TRITON_STD_DESC_DXGI_TAG)
            return FALSE;
        *out = TRITON_STD_DESC_DXGI_TAG | (uint32_t)format;
        return TRUE;
    default:
        return FALSE;
    }
}

/* Formats admitted to the shared path in addition to the 32-bit ones. */
static BOOL
tritonIsWidenedSharedFormat(DXGI_FORMAT format)
{
    return format == DXGI_FORMAT_A8_UNORM ||
           format == DXGI_FORMAT_R16G16B16A16_FLOAT ||
           format == DXGI_FORMAT_R10G10B10A2_UNORM;
}

static DXGI_FORMAT
tritonD3dToDxgiFormat(uint32_t format)
{
    if ((format & TRITON_STD_DESC_DXGI_TAG) != 0u)
        return (DXGI_FORMAT)(format & ~TRITON_STD_DESC_DXGI_TAG);
    switch ((D3DDDIFORMAT)format) {
    case D3DDDIFMT_A8R8G8B8: return DXGI_FORMAT_B8G8R8A8_UNORM;
    case D3DDDIFMT_X8R8G8B8: return DXGI_FORMAT_B8G8R8X8_UNORM;
    case D3DDDIFMT_A8B8G8R8: return DXGI_FORMAT_R8G8B8A8_UNORM;
    case D3DDDIFMT_A8: return DXGI_FORMAT_A8_UNORM;
    case D3DDDIFMT_A16B16G16R16F: return DXGI_FORMAT_R16G16B16A16_FLOAT;
    case D3DDDIFMT_A2B10G10R10:
    case D3DDDIFMT_A2R10G10B10: return DXGI_FORMAT_R10G10B10A2_UNORM;
    default: return DXGI_FORMAT_UNKNOWN;
    }
}

static void
tritonBuildSharedMetadata(const D3D11_TEXTURE2D_DESC *desc,
                          TRITON_SHARED_TEXTURE_METADATA *metadata)
{
    memset(metadata, 0, sizeof(*metadata));
    metadata->Width = desc->Width;
    metadata->Height = desc->Height;
    metadata->MipLevels = desc->MipLevels;
    metadata->ArraySize = desc->ArraySize;
    metadata->Format = desc->Format;
    metadata->SampleDesc = desc->SampleDesc;
    metadata->Usage = desc->Usage;
    metadata->BindFlags = desc->BindFlags;
    metadata->CPUAccessFlags = desc->CPUAccessFlags;
    metadata->MiscFlags = desc->MiscFlags;
    metadata->TextureLayout = D3D11_TEXTURE_LAYOUT_UNDEFINED;
}

static BOOL
tritonSetSharedMetadata(HANDLE handle,
                        const TRITON_SHARED_TEXTURE_METADATA *metadata)
{
    DWORD returned = 0;

    return handle != NULL && handle != INVALID_HANDLE_VALUE &&
           metadata != NULL &&
           DeviceIoControl(handle,
                           TRITON_IOCTL_SHARED_GPU_RESOURCE_SET_METADATA,
                           (void *)metadata, (DWORD)sizeof(*metadata),
                           NULL, 0, &returned, NULL);
}

static BOOL
tritonShareKmObject(D3DKMT_HANDLE object, HANDLE *out_handle)
{
    OBJECT_ATTRIBUTES attributes;
    NTSTATUS status;

    if (object == 0 || out_handle == NULL)
        return FALSE;
    *out_handle = NULL;
    InitializeObjectAttributes(&attributes, NULL, 0, NULL, NULL);
    status = D3DKMTShareObjects(1, &object, &attributes, GENERIC_ALL,
                               out_handle);
    if (status < 0 || *out_handle == NULL ||
        *out_handle == INVALID_HANDLE_VALUE)
        TR_LOG("external: ShareObjects object=%u status=0x%08lx handle=%p last=%lu",
               (unsigned)object, (unsigned long)status, *out_handle,
               (unsigned long)GetLastError());
    return status >= 0 && *out_handle != NULL &&
           *out_handle != INVALID_HANDLE_VALUE;
}

static BOOL
tritonMeasureTextureObject(PTRITON_DEVICE pD,
                           ID3D11Texture2D *texture,
                           uint64_t *out_size,
                           TRITON_VK_SUBRESOURCE_LAYOUT *out_layout)
{
    TRITON_VK_INTEROP_SURFACE *surface = NULL;
    TRITON_VK_INTEROP_DEVICE *device = NULL;
    HMODULE loader;
    void *vk_device = NULL;
    TRITON_VK_IMAGE image = 0;
    TRITON_VK_MEMORY_REQUIREMENTS requirements;
    TRITON_VK_IMAGE_SUBRESOURCE subresource;
    TRITON_VK_SUBRESOURCE_LAYOUT layout;
    PFN_TRITON_VK_GET_DEVICE_PROC_ADDR gdpa = NULL;
    PFN_TRITON_VK_GET_IMAGE_MEMORY_REQUIREMENTS get_requirements = NULL;
    PFN_TRITON_VK_GET_IMAGE_SUBRESOURCE_LAYOUT get_layout = NULL;
    HRESULT hr;
    BOOL ok = FALSE;
    union {
        FARPROC source;
        PFN_TRITON_VK_GET_DEVICE_PROC_ADDR target;
    } gdpa_cast;
    union {
        void *source;
        PFN_TRITON_VK_GET_IMAGE_MEMORY_REQUIREMENTS target;
    } requirements_cast;
    union {
        void *source;
        PFN_TRITON_VK_GET_IMAGE_SUBRESOURCE_LAYOUT target;
    } layout_cast;

    if (pD == NULL || pD->pDev1 == NULL || texture == NULL ||
        out_size == NULL)
        return FALSE;
    *out_size = 0;
    if (out_layout != NULL)
        memset(out_layout, 0, sizeof(*out_layout));
    hr = ID3D11Texture2D_QueryInterface(
        texture, &TRITON_IID_IDXGIVkInteropSurface, (void **)&surface);
    if (FAILED(hr) || surface == NULL) {
        TR_LOG("external: measure interop surface failed hr=0x%08lx surface=%p",
               (unsigned long)hr, surface);
        goto done;
    }
    hr = surface->lpVtbl->GetDevice(surface, &device);
    if (FAILED(hr) || device == NULL) {
        TR_LOG("external: measure interop device failed hr=0x%08lx device=%p",
               (unsigned long)hr, device);
        goto done;
    }
    hr = surface->lpVtbl->GetVulkanImageInfo(surface, &image, NULL, NULL);
    if (FAILED(hr) || image == 0) {
        TR_LOG("external: measure image failed hr=0x%08lx image=0x%llx",
               (unsigned long)hr, (unsigned long long)image);
        goto done;
    }
    device->lpVtbl->GetVulkanHandles(device, NULL, NULL, &vk_device);
    if (vk_device == NULL) {
        TR_LOG("external: measure returned no Vulkan device");
        goto done;
    }
    /* DXVK's VkDevice is a loader dispatch handle. Calling an ICD entry point
     * directly with it makes the ICD interpret the loader object as its own
     * vk_device and trips vk_object's type assertion. Resolve the device
     * command through the already-loaded Vulkan loader so it unwraps the
     * dispatchable handle before entering Honeykrisp. */
    loader = GetModuleHandleA("vulkan-1.dll");
    if (loader == NULL) {
        TR_LOG("external: Vulkan loader module is absent last=%lu",
               (unsigned long)GetLastError());
        goto done;
    }
    gdpa_cast.source = GetProcAddress(loader, "vkGetDeviceProcAddr");
    gdpa = gdpa_cast.target;
    if (gdpa == NULL) {
        TR_LOG("external: vkGetDeviceProcAddr is absent last=%lu",
               (unsigned long)GetLastError());
        goto done;
    }
    requirements_cast.source =
        gdpa(vk_device, "vkGetImageMemoryRequirements");
    get_requirements = requirements_cast.target;
    if (get_requirements == NULL) {
        TR_LOG("external: vkGetImageMemoryRequirements is absent");
        goto done;
    }
    if (out_layout != NULL) {
        layout_cast.source =
            gdpa(vk_device, "vkGetImageSubresourceLayout");
        get_layout = layout_cast.target;
        if (get_layout == NULL) {
            TR_LOG("external: vkGetImageSubresourceLayout is absent");
            goto done;
        }
    }
    memset(&requirements, 0, sizeof(requirements));
    get_requirements(vk_device, image, &requirements);
    if (requirements.size == 0u || requirements.alignment == 0u ||
        requirements.alignment > AGXW_WDDM_LARGE_PAGE_SIZE ||
        requirements.size > (uint64_t)SIZE_MAX) {
        TR_LOG("external: invalid requirements size=%llu align=%llu bits=0x%x",
               (unsigned long long)requirements.size,
               (unsigned long long)requirements.alignment,
               (unsigned)requirements.memoryTypeBits);
        goto done;
    }
    TR_LOG("external: measured image=0x%llx size=%llu align=%llu bits=0x%x",
           (unsigned long long)image,
           (unsigned long long)requirements.size,
           (unsigned long long)requirements.alignment,
           (unsigned)requirements.memoryTypeBits);
    *out_size = requirements.size;
    if (out_layout != NULL) {
        memset(&subresource, 0, sizeof(subresource));
        memset(&layout, 0, sizeof(layout));
        subresource.aspectMask = 1u; /* VK_IMAGE_ASPECT_COLOR_BIT */
        get_layout(vk_device, image, &subresource, &layout);
        TR_LOG("external: linear layout offset=%llu size=%llu row=%llu array=%llu depth=%llu",
               (unsigned long long)layout.offset,
               (unsigned long long)layout.size,
               (unsigned long long)layout.rowPitch,
               (unsigned long long)layout.arrayPitch,
               (unsigned long long)layout.depthPitch);
        *out_layout = layout;
    }
    ok = TRUE;

done:
    if (device != NULL)
        device->lpVtbl->Release(device);
    if (surface != NULL)
        surface->lpVtbl->Release(surface);
    return ok;
}

static BOOL
tritonMeasureExternalTexture(PTRITON_DEVICE pD,
                             const D3D11_TEXTURE2D_DESC *desc,
                             uint64_t *out_size,
                             TRITON_VK_SUBRESOURCE_LAYOUT *out_layout)
{
    ID3D11Texture2D *probe = NULL;
    HRESULT hr;
    BOOL ok;

    if (pD == NULL || pD->pDev1 == NULL || desc == NULL || out_size == NULL)
        return FALSE;
    *out_size = 0;
    if (out_layout != NULL)
        memset(out_layout, 0, sizeof(*out_layout));
    hr = ID3D11Device1_CreateTexture2D(pD->pDev1, desc, NULL, &probe);
    if (FAILED(hr) || probe == NULL) {
        TR_LOG("external: measure CreateTexture2D failed hr=0x%08lx texture=%p",
               (unsigned long)hr, probe);
        return FALSE;
    }
    ok = tritonMeasureTextureObject(pD, probe, out_size, out_layout);
    ID3D11Texture2D_Release(probe);
    return ok;
}

static HRESULT
tritonOpenLocalAllocationTexture(PTRITON_DEVICE pD,
                                 const D3D11_TEXTURE2D_DESC *desc,
                                 D3DKMT_HANDLE allocation,
                                 ID3D11Resource **out_resource)
{
    TRITON_VK_INTEROP_DEVICE1 *interop = NULL;
    ID3D11Texture2D *texture = NULL;
    D3D11_TEXTURE2D_DESC1 desc1;
    HRESULT hr;

    if (pD == NULL || pD->pDev1 == NULL || desc == NULL || allocation == 0u ||
        out_resource == NULL)
        return E_INVALIDARG;
    *out_resource = NULL;
    hr = ID3D11Device1_QueryInterface(
        pD->pDev1, &TRITON_IID_IDXGIVkInteropDevice1, (void **)&interop);
    if (FAILED(hr) || interop == NULL) {
        TR_LOG("external: local allocation interop QI failed hr=0x%08lx",
               (unsigned long)hr);
        return FAILED(hr) ? hr : E_NOINTERFACE;
    }

    memset(&desc1, 0, sizeof(desc1));
    desc1.Width = desc->Width;
    desc1.Height = desc->Height;
    desc1.MipLevels = desc->MipLevels;
    desc1.ArraySize = desc->ArraySize;
    desc1.Format = desc->Format;
    desc1.SampleDesc = desc->SampleDesc;
    desc1.Usage = desc->Usage;
    desc1.BindFlags = desc->BindFlags;
    desc1.CPUAccessFlags = desc->CPUAccessFlags;
    desc1.MiscFlags = (desc->MiscFlags | D3D11_RESOURCE_MISC_SHARED) &
                      ~(D3D11_RESOURCE_MISC_SHARED_NTHANDLE |
                        D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX);
    desc1.TextureLayout = D3D11_TEXTURE_LAYOUT_UNDEFINED;
    hr = interop->lpVtbl->CreateTexture2DFromD3DKMTAllocation(
        interop, &desc1, allocation, &texture);
    TR_LOG("external: local allocation import=%u hr=0x%08lx texture=%p",
           (unsigned)allocation, (unsigned long)hr, texture);
    interop->lpVtbl->Release(interop);
    if (SUCCEEDED(hr) && texture != NULL)
        *out_resource = (ID3D11Resource *)texture;
    else if (texture != NULL)
        ID3D11Texture2D_Release(texture);
    return FAILED(hr) ? hr :
           (*out_resource != NULL ? S_OK : E_OUTOFMEMORY);
}

/*
 * Open a SHARED kernel resource into the renamed-DXVK/Honeykrisp device
 * through the one cross-device aliasing dxgkrnl permits.
 *
 * This remains the cross-device path. The direct-scanout import above works
 * because the runtime-device bridge makes Honeykrisp use the allocation's
 * owning D3DKMT device. Without that bridge, an hAllocation is device-scoped
 * and MakeResident/UpdateGpuVirtualAddress is refused before KMD. A resource
 * share is different:
 * D3DKMTShareObjects mints an NT handle from the hKMResource this DDI
 * already receives, and Honeykrisp opens that handle into its own device
 * with QueryResourceInfoFromNtHandle/OpenResourceFromNtHandle, gaining its
 * own device-scoped handle to the same pixel store. No second copy, and
 * lifetime is refcounted by dxgkrnl: the runtime keeps its reference, the
 * DXVK texture owns only the reference its open created.
 */
static HRESULT
tritonOpenNtShareTexture(PTRITON_DEVICE pD, const D3D11_TEXTURE2D_DESC *desc,
                         D3DKMT_HANDLE hKMResource,
                         ID3D11Resource **out_resource)
{
    TRITON_VK_INTEROP_DEVICE1 *interop = NULL;
    ID3D11Texture2D *texture = NULL;
    HANDLE nt_handle = NULL;
    D3D11_TEXTURE2D_DESC1 desc1;
    HRESULT hr;

    if (pD == NULL || pD->pDev1 == NULL || desc == NULL || hKMResource == 0u ||
        out_resource == NULL)
        return E_INVALIDARG;
    *out_resource = NULL;
    if (!tritonShareKmObject(hKMResource, &nt_handle))
        return HRESULT_FROM_WIN32(GetLastError());

    hr = ID3D11Device1_QueryInterface(
        pD->pDev1, &TRITON_IID_IDXGIVkInteropDevice1, (void **)&interop);
    if (FAILED(hr) || interop == NULL) {
        TR_LOG("external: NT share interop QI failed hr=0x%08lx",
               (unsigned long)hr);
        CloseHandle(nt_handle);
        return FAILED(hr) ? hr : E_NOINTERFACE;
    }

    memset(&desc1, 0, sizeof(desc1));
    desc1.Width = desc->Width;
    desc1.Height = desc->Height;
    desc1.MipLevels = desc->MipLevels;
    desc1.ArraySize = desc->ArraySize;
    desc1.Format = desc->Format;
    desc1.SampleDesc = desc->SampleDesc;
    desc1.Usage = desc->Usage;
    desc1.BindFlags = desc->BindFlags;
    desc1.CPUAccessFlags = desc->CPUAccessFlags;
    desc1.MiscFlags = (desc->MiscFlags | D3D11_RESOURCE_MISC_SHARED |
                       D3D11_RESOURCE_MISC_SHARED_NTHANDLE) &
                      ~D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX;
    desc1.TextureLayout = D3D11_TEXTURE_LAYOUT_UNDEFINED;
    hr = interop->lpVtbl->CreateTexture2DFromNtShareHandle(
        interop, &desc1, nt_handle, &texture);
    TR_LOG("external: NT share import resource=%u hr=0x%08lx texture=%p",
           (unsigned)hKMResource, (unsigned long)hr, texture);
    interop->lpVtbl->Release(interop);
    /* The Vulkan import consumes the handle synchronously and does not take
     * ownership; the opened kernel reference lives in the texture. */
    CloseHandle(nt_handle);
    if (SUCCEEDED(hr) && texture != NULL)
        *out_resource = (ID3D11Resource *)texture;
    return FAILED(hr) ? hr :
           (*out_resource != NULL ? S_OK : E_OUTOFMEMORY);
}

static HRESULT
tritonOpenAliasedTexture(PTRITON_DEVICE pD, HANDLE shared_handle,
                         const TRITON_SHARED_TEXTURE_METADATA *metadata,
                         ID3D11Resource **out_resource)
{
    ID3D11Texture2D *texture = NULL;
    HRESULT hr;

    if (pD == NULL || pD->pDev1 == NULL || metadata == NULL ||
        out_resource == NULL)
        return E_INVALIDARG;
    *out_resource = NULL;
    if (!tritonSetSharedMetadata(shared_handle, metadata)) {
        const DWORD error = GetLastError();
        TR_LOG("external: SetSharedMetadata handle=%p failed last=%lu",
               shared_handle, (unsigned long)error);
        return HRESULT_FROM_WIN32(error);
    }
    hr = ID3D11Device1_OpenSharedResource1(
        pD->pDev1, shared_handle, &IID_ID3D11Texture2D, (void **)&texture);
    TR_LOG("external: OpenSharedResource1 handle=%p hr=0x%08lx texture=%p",
           shared_handle, (unsigned long)hr, texture);
    if (SUCCEEDED(hr) && texture != NULL)
        *out_resource = (ID3D11Resource *)texture;
    return FAILED(hr) ? hr :
           (*out_resource != NULL ? S_OK : E_OUTOFMEMORY);
}

static void
tritonDeallocateRuntimeResource(PTRITON_DEVICE pD, HANDLE hResource,
                                D3DKMT_HANDLE allocation)
{
    D3DDDICB_DEALLOCATE deallocate;

    if (pD == NULL || pD->KTCallbacks.pfnDeallocateCb == NULL ||
        (hResource == NULL && allocation == 0u))
        return;
    memset(&deallocate, 0, sizeof(deallocate));
    deallocate.hResource = hResource;
    if (hResource == NULL) {
        deallocate.NumAllocations = 1u;
        deallocate.HandleList = &allocation;
    }
    (void)pD->KTCallbacks.pfnDeallocateCb(
        pD->hRTDevice.handle, &deallocate);
}

/* DXGI documents a non-NULL pPrimaryDesc as the runtime's indication that the
 * resource may become a scanned-out flip primary. Classify that contract by
 * supported surface/mode shape, never by executable name: fullscreen apps are
 * valid direct-scanout producers too. */
static BOOL
tritonIsDirectScanoutCandidate(const D3D11DDIARG_CREATERESOURCE *args,
                               UINT width, UINT height, D3D11_USAGE usage)
{
    const DXGI_DDI_PRIMARY_DESC *primary;

    if (args == NULL || args->pPrimaryDesc == NULL)
        return FALSE;
    primary = args->pPrimaryDesc;
    if (
        (args->BindFlags & (D3D10_DDI_BIND_PRESENT |
                            D3D10_DDI_BIND_RENDER_TARGET)) !=
            (D3D10_DDI_BIND_PRESENT | D3D10_DDI_BIND_RENDER_TARGET) ||
        args->ResourceDimension != D3D10DDIRESOURCE_TEXTURE2D ||
        args->pInitialDataUP != NULL || args->MipLevels != 1u ||
        args->ArraySize != 1u || args->SampleDesc.Count != 1u ||
        args->SampleDesc.Quality != 0u || usage != D3D11_USAGE_DEFAULT ||
        width == 0u || height == 0u ||
        width != primary->ModeDesc.Width ||
        height != primary->ModeDesc.Height ||
        args->Format != primary->ModeDesc.Format ||
        primary->VidPnSourceId == D3DDDI_ID_UNINITIALIZED ||
        (primary->Flags & ~(DXGI_DDI_PRIMARY_OPTIONAL |
                            DXGI_DDI_PRIMARY_NONPREROTATED)) != 0u ||
        (primary->ModeDesc.Rotation != DXGI_DDI_MODE_ROTATION_UNSPECIFIED &&
         primary->ModeDesc.Rotation != DXGI_DDI_MODE_ROTATION_IDENTITY) ||
        primary->ModeDesc.Scaling > DXGI_DDI_MODE_SCALING_CENTERED ||
        primary->ModeDesc.ScanlineOrdering >
            DXGI_DDI_MODE_SCANLINE_ORDER_PROGRESSIVE)
        return FALSE;

    return args->Format == DXGI_FORMAT_B8G8R8A8_UNORM ||
           args->Format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB ||
           args->Format == DXGI_FORMAT_B8G8R8X8_UNORM ||
           args->Format == DXGI_FORMAT_B8G8R8X8_UNORM_SRGB;
}

/* An OpenResource already names the runtime's authoritative allocation.
 * Its storage role must survive the nested texture import just as it does
 * in CreateResource; an optimal image cannot reinterpret these linear pages. */
static BOOL
tritonLinearPrimaryOpenShape(const struct agxw_alloc_private *private_data,
                             UINT width, UINT height, DXGI_FORMAT format,
                             uint64_t *row_bytes, uint64_t *used_bytes)
{
    const uint32_t standard_flags = AGXW_ALLOC_PRIMARY | AGXW_ALLOC_SHAREABLE;
    const uint32_t direct_flags = standard_flags | AGXW_ALLOC_DIRECT_SCANOUT |
                                 AGXW_ALLOC_NO_CPU_MAP;
    uint64_t row, used;

    /* Both direct-scanout primaries (e.g. J514s 3024x1964 where width % 32 != 0)
     * and standard primaries may carry AGXW_ALLOC_PITCH_ALIGN128; a standard
     * primary may also carry AGXW_ALLOC_LINEAR_TIGHT. The layout is measured
     * here regardless. */
    if (private_data == NULL || row_bytes == NULL || used_bytes == NULL ||
        ((private_data->flags & ~AGXW_ALLOC_PITCH_ALIGN128) != direct_flags &&
         (private_data->flags & ~(AGXW_ALLOC_PITCH_ALIGN128 |
                                  AGXW_ALLOC_LINEAR_TIGHT)) != standard_flags) ||
        private_data->align_log2 != AGXW_WDDM_LARGE_PAGE_BITS ||
        width == 0u || width > (UINT32_MAX - 127u) / 4u || height == 0u ||
        (format != DXGI_FORMAT_B8G8R8A8_UNORM &&
         format != DXGI_FORMAT_B8G8R8A8_UNORM_SRGB &&
         format != DXGI_FORMAT_B8G8R8X8_UNORM &&
         format != DXGI_FORMAT_B8G8R8X8_UNORM_SRGB))
        return FALSE;
    /* Standard primaries retain their CPU-visible WC role. KMD owns their
     * native GPU mirror/coherence; the same runtime allocation is imported
     * as a linear GPU image here. Do not add NO_CPU_MAP or invent an alias. */
    row = agxw_alloc_pitch(width, private_data->flags);
    if (height > UINT64_MAX / row)
        return FALSE;
    used = row * height;
    if (used > UINT64_MAX - AGXW_WDDM_LARGE_PAGE_MASK ||
        private_data->size !=
            ((used + AGXW_WDDM_LARGE_PAGE_MASK) &
             ~(uint64_t)AGXW_WDDM_LARGE_PAGE_MASK))
        return FALSE;
    *row_bytes = row;
    *used_bytes = used;
    return TRUE;
}

/* A created standard primary is the kernel's linear standard surface: offset 0,
 * rows of agxw_alloc_pitch(width, flags) bytes, which is width x 4 because
 * PITCH_ALIGN128 is always cleared for it, and an allocation of exactly that
 * pitch x height rounded to 64 KiB (the kernel's CreateAllocation check).
 * Measure the backend image actually made; anything else fails closed. */
static BOOL
tritonStandardPrimaryLayout(PTRITON_DEVICE pD, ID3D11Texture2D *texture,
                            UINT width, UINT height, uint32_t flags,
                            uint64_t allocation_size)
{
    TRITON_VK_SUBRESOURCE_LAYOUT layout;
    uint64_t measured_size = 0u;
    uint64_t row, used;

    if (texture == NULL || width == 0u || height == 0u ||
        (flags & AGXW_ALLOC_PITCH_ALIGN128) != 0u)
        return FALSE;
    row = agxw_alloc_pitch(width, flags);
    if (row != (uint64_t)width * 4u || height > UINT64_MAX / row)
        return FALSE;
    used = row * height;
    if (used > UINT64_MAX - AGXW_WDDM_LARGE_PAGE_MASK)
        return FALSE;
    memset(&layout, 0, sizeof(layout));
    return tritonMeasureTextureObject(pD, texture, &measured_size, &layout) &&
           layout.offset == 0u && layout.rowPitch == row &&
           layout.size >= used && measured_size >= used &&
           allocation_size ==
               ((used + AGXW_WDDM_LARGE_PAGE_MASK) &
                ~(uint64_t)AGXW_WDDM_LARGE_PAGE_MASK) &&
           measured_size <= allocation_size;
}

static BOOL
tritonIsAllocatePairProbeImage(void)
{
    char image[MAX_PATH];
    DWORD length;
    const char *base;
    const char *enabled = getenv(TRITON_ALLOC_PAIR_PROBE_ENV);

    if (enabled == NULL || strcmp(enabled, "1") != 0)
        return FALSE;
    length = GetModuleFileNameA(NULL, image, (DWORD)sizeof(image));
    if (length == 0u || length >= (DWORD)sizeof(image))
        return FALSE;
    base = strrchr(image, '\\');
    base = base != NULL ? base + 1 : image;
    return _stricmp(base, TRITON_ALLOC_PAIR_PROBE_IMAGE) == 0;
}

static BOOL
tritonIsAllocatePairProbeRequest(const D3D11DDIARG_CREATERESOURCE *args,
                                 UINT width, UINT height,
                                 D3D11_USAGE usage, UINT cpu,
                                 UINT bind, UINT misc)
{
    return tritonIsAllocatePairProbeImage() && args != NULL &&
           args->ResourceDimension == D3D10DDIRESOURCE_TEXTURE2D &&
           args->pMipInfoList != NULL && args->pInitialDataUP == NULL &&
           width == TRITON_ALLOC_PAIR_PROBE_WIDTH &&
           height == TRITON_ALLOC_PAIR_PROBE_HEIGHT &&
           args->MipLevels == 1u && args->ArraySize == 1u &&
           args->Format == DXGI_FORMAT_B8G8R8A8_UNORM &&
           args->SampleDesc.Count == 1u && args->SampleDesc.Quality == 0u &&
           args->pPrimaryDesc == NULL && usage == D3D11_USAGE_DEFAULT &&
           cpu == 0u && bind == D3D11_BIND_SHADER_RESOURCE && misc == 0u &&
           args->BindFlags == D3D10_DDI_BIND_SHADER_RESOURCE &&
           args->MiscFlags == 0u;
}

/* Create the one legal direct-scanout resource shape through Triton's real
 * outer runtime callback. The callback contains exactly one primary
 * allocation; the same returned handle is then borrowed by Honeykrisp.
 *
 * Live 0.1.651 evidence closed the two-allocation alternative: KMD created
 * both donor and adopter and returned STATUS_SUCCESS/output mask 3, but the
 * runtime copied only slot 0's UMD handle back (slot 1 remained zero). DWM
 * converted that failed primary create into STATUS_FATAL_MEMORY_EXHAUSTION.
 * A single runtime-visible allocation avoids that unrepresentable output and
 * gives DXGI, Honeykrisp, flip retirement, and DCP one identity. */
static HRESULT
tritonAllocateDirectScanout(PTRITON_DEVICE pD,
                            D3D10DDI_HRTRESOURCE hRTResource,
                            uint64_t allocation_size,
                            uint64_t standard_desc,
                            UINT vidpn_source_id,
                            BOOL pitch_align128,
                            D3DKMT_HANDLE *out_km_resource,
                            D3DKMT_HANDLE *out_allocation)
{
    struct agxw_resource_private resource_private;
    struct agxw_alloc_private allocation_private;
    D3DDDI_ALLOCATIONINFO2 info;
    D3DDDICB_ALLOCATE allocate;
    D3DDDICB_DEALLOCATE deallocate;
    HRESULT hr;

    if (out_km_resource != NULL)
        *out_km_resource = 0u;
    if (out_allocation != NULL)
        *out_allocation = 0u;
    if (pD == NULL || hRTResource.handle == NULL ||
        pD->KTCallbacks.pfnAllocateCb == NULL ||
        pD->KTCallbacks.pfnDeallocateCb == NULL ||
        allocation_size == 0u ||
        (allocation_size & AGXW_WDDM_LARGE_PAGE_MASK) != 0u ||
        standard_desc == 0u || out_km_resource == NULL ||
        out_allocation == NULL)
        return E_INVALIDARG;

    memset(&resource_private, 0, sizeof(resource_private));
    resource_private.version = AGXW_RESOURCE_PRIVATE_VERSION;
    resource_private.struct_size = sizeof(resource_private);
    resource_private.allocation_count = 1u;

    memset(&allocation_private, 0, sizeof(allocation_private));
    allocation_private.version = AGXW_ALLOC_PRIVATE_VERSION;
    allocation_private.struct_size = sizeof(allocation_private);
    allocation_private.size = allocation_size;
    allocation_private.flags = AGXW_ALLOC_PRIMARY | AGXW_ALLOC_SHAREABLE |
                               AGXW_ALLOC_DIRECT_SCANOUT |
                               AGXW_ALLOC_NO_CPU_MAP |
                               (pitch_align128 ? AGXW_ALLOC_PITCH_ALIGN128 : 0u);
    allocation_private.align_log2 = AGXW_WDDM_LARGE_PAGE_BITS;
    allocation_private.reserved = standard_desc;

    memset(&info, 0, sizeof(info));
    info.pPrivateDriverData = &allocation_private;
    info.PrivateDriverDataSize = sizeof(allocation_private);
    info.Flags.Primary = 1u;
    info.VidPnSourceId = vidpn_source_id;
    memset(&allocate, 0, sizeof(allocate));
    allocate.pPrivateDriverData = &resource_private;
    allocate.PrivateDriverDataSize = sizeof(resource_private);
    allocate.hResource = hRTResource.handle;
    allocate.NumAllocations = 1u;
    allocate.pAllocationInfo2 = &info;

    hr = pD->KTCallbacks.pfnAllocateCb(pD->hRTDevice.handle, &allocate);
    if (FAILED(hr) || info.hAllocation == 0u) {
        /* A successful callback owns a runtime resource even if it failed to
         * publish the UMD handle. Retire that exact resource before failing. */
        if (SUCCEEDED(hr)) {
            memset(&deallocate, 0, sizeof(deallocate));
            deallocate.hResource = hRTResource.handle;
            (void)pD->KTCallbacks.pfnDeallocateCb(
                pD->hRTDevice.handle, &deallocate);
        }
        TR_LOG("external: DIRECT allocation refused hr=0x%08lx "
               "resource=%u allocation=%u size=%llu",
               (unsigned long)hr, (unsigned)allocate.hKMResource,
               (unsigned)info.hAllocation,
               (unsigned long long)allocation_size);
        return FAILED(hr) ? hr : E_FAIL;
    }

    *out_km_resource = allocate.hKMResource;
    *out_allocation = info.hAllocation;
    TR_LOG("external: DIRECT allocation resource=%u allocation=%u "
           "size=%llu",
           (unsigned)allocate.hKMResource, (unsigned)info.hAllocation,
           (unsigned long long)allocation_size);
    return S_OK;
}

/* Exercise the production allocation AND borrowed-import ABI without
 * presentation, rendering, or command submission. */
static HRESULT
tritonRunDirectScanoutProbe(PTRITON_DEVICE pD,
                            D3D10DDI_HRTRESOURCE hRTResource)
{
    const uint64_t row_bytes =
        (uint64_t)TRITON_ALLOC_PAIR_PROBE_WIDTH * 4u;
    const uint64_t used_bytes =
        row_bytes * (uint64_t)TRITON_ALLOC_PAIR_PROBE_HEIGHT;
    const uint64_t allocation_size =
        (used_bytes + AGXW_WDDM_LARGE_PAGE_MASK) &
        ~(uint64_t)AGXW_WDDM_LARGE_PAGE_MASK;
    D3D11_TEXTURE2D_DESC desc;
    ID3D11Resource *imported = NULL;
    D3DDDICB_DEALLOCATE deallocate;
    D3DKMT_HANDLE km_resource = 0u;
    D3DKMT_HANDLE allocation = 0u;
    uint64_t standard_desc = 0;
    HRESULT allocate_hr = E_FAIL;
    HRESULT import_hr = E_FAIL;
    HRESULT free_hr = E_FAIL;
    BOOL pass;

    if (pD == NULL || hRTResource.handle == NULL ||
        pD->KTCallbacks.pfnAllocateCb == NULL ||
        pD->KTCallbacks.pfnDeallocateCb == NULL ||
        agxw_standard_desc_pack(TRITON_ALLOC_PAIR_PROBE_WIDTH,
                                TRITON_ALLOC_PAIR_PROBE_HEIGHT,
                                (uint32_t)D3DDDIFMT_A8R8G8B8,
                                &standard_desc) != 0)
        return E_INVALIDARG;

    allocate_hr = tritonAllocateDirectScanout(
        pD, hRTResource, allocation_size, standard_desc, 0u, FALSE,
        &km_resource, &allocation);
    if (SUCCEEDED(allocate_hr)) {
        memset(&desc, 0, sizeof(desc));
        desc.Width = TRITON_ALLOC_PAIR_PROBE_WIDTH;
        desc.Height = TRITON_ALLOC_PAIR_PROBE_HEIGHT;
        desc.MipLevels = 1u;
        desc.ArraySize = 1u;
        desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        desc.SampleDesc.Count = 1u;
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        desc.MiscFlags = TRITON_D3D11_MISC_LINEAR_EXPORT;
        import_hr = tritonOpenLocalAllocationTexture(
            pD, &desc, allocation, &imported);
        if (imported != NULL) {
            ID3D11Resource_Release(imported);
            imported = NULL;
        }
        memset(&deallocate, 0, sizeof(deallocate));
        deallocate.hResource = hRTResource.handle;
        free_hr = pD->KTCallbacks.pfnDeallocateCb(
            pD->hRTDevice.handle, &deallocate);
    }

    pass = SUCCEEDED(allocate_hr) && SUCCEEDED(import_hr) &&
           SUCCEEDED(free_hr);
    TR_LOG("DIRECT_SCANOUT_PROBE verdict=%s hRT=%p size=%llu "
           "allocate_hr=0x%08lx import_hr=0x%08lx hkm=%u allocation=%u "
           "free_hr=0x%08lx",
           pass ? "PASS" : "FAIL", hRTResource.handle,
           (unsigned long long)allocation_size,
           (unsigned long)allocate_hr, (unsigned long)import_hr,
           (unsigned)km_resource, (unsigned)allocation,
           (unsigned long)free_hr);
    return pass ? S_OK : E_FAIL;
}

static HRESULT
tritonCreateAliasedTexture2D(PTRITON_DEVICE pD,
                             const D3D11DDIARG_CREATERESOURCE *args,
                             D3D10DDI_HRTRESOURCE hRTResource,
                             PTRITON_RESOURCE resource,
                             D3D11_USAGE usage, UINT cpu, UINT bind,
                             UINT misc)
{
    D3D11_TEXTURE2D_DESC desc;
    D3D11_TEXTURE2D_DESC native_desc;
    struct agxw_resource_private resource_private;
    struct agxw_alloc_private allocation_private;
    D3DDDI_ALLOCATIONINFO2 info;
    D3DDDICB_ALLOCATE allocate;
    TRITON_VK_SUBRESOURCE_LAYOUT linear_layout;
    ID3D11Texture2D *scanout_texture = NULL;
    struct triton_bridge_resource_scope native_scope;
    uint64_t allocation_size = 0;
    uint64_t scanout_row_bytes = 0;
    uint64_t scanout_used_bytes = 0;
    uint32_t d3d_format;
    uint64_t standard_desc = 0;
    D3DKMT_HANDLE native_km_resource = 0;
    D3DKMT_HANDLE native_allocation = 0;
    D3DKMT_HANDLE native_primary_allocation = 0;
    int native_scope_state = 0;
    BOOL native_owned = FALSE;
    int native_handoff_result = 0;
    BOOL primary;
    BOOL presentable;
    BOOL scanout_candidate;
    BOOL linear_candidate;
    BOOL linear_scanout = FALSE;
    unsigned int bridge_flags_set = 0u;
    unsigned int bridge_flags_clear = 0u;
    unsigned int bridge_info_flags = 0u;
    unsigned int bridge_vidpn_source_id = 0u;
    HRESULT import_hr = E_FAIL;
    HRESULT hr;

    /* SHAPE GATE.  This path can only represent a single-sample, single-mip,
     * single-slice, GPU-only 2D texture, because that is what a KMD-aliased
     * scanout-capable allocation is.  Anything else is a resource this path
     * DECLINES, not a resource that failed: it answers E_NOTIMPL so the caller
     * falls back to an ordinary shared texture.
     *
     * Returning a hard error here instead used to kill the device -- and
     * because tritonResourceNeedsExternalMemory() routes EVERY shared or
     * PRESENT-bound resource through here, one oddly-shaped shared texture from
     * DWM was enough to fail CreateResource, lose the device, and start the
     * create/destroy retry loop that eventually exhausted the backing pool. */
    if (pD == NULL || args == NULL || resource == NULL ||
        pD->KTCallbacks.pfnAllocateCb == NULL ||
        args->ResourceDimension != D3D10DDIRESOURCE_TEXTURE2D ||
        args->pMipInfoList == NULL ||
        (args->pInitialDataUP != NULL &&
         (pD->pCtx1 == NULL || args->pInitialDataUP[0].pSysMem == NULL ||
          (args->pPrimaryDesc != NULL &&
           (args->BindFlags & D3D10_DDI_BIND_PRESENT) != 0u))) ||
        args->MipLevels != 1u || args->ArraySize != 1u ||
        args->SampleDesc.Count != 1u || args->SampleDesc.Quality != 0u ||
        usage != D3D11_USAGE_DEFAULT || cpu != 0u ||
        !tritonDxgiToD3dFormat(
            args->Format,
            args->pPrimaryDesc != NULL &&
                (args->BindFlags & D3D10_DDI_BIND_PRESENT) != 0u,
            &d3d_format)) {
        TR_LOG("external: shape declined dim=%u mips=%u slices=%u "
               "samples=%u/%u usage=%u cpu=0x%x fmt=%u bind=0x%08x "
               "misc=0x%08x init=%d",
               args != NULL ? (unsigned)args->ResourceDimension : 0u,
               args != NULL ? (unsigned)args->MipLevels : 0u,
               args != NULL ? (unsigned)args->ArraySize : 0u,
               args != NULL ? (unsigned)args->SampleDesc.Count : 0u,
               args != NULL ? (unsigned)args->SampleDesc.Quality : 0u,
               (unsigned)usage, (unsigned)cpu,
               args != NULL ? (unsigned)args->Format : 0u,
               args != NULL ? (unsigned)args->BindFlags : 0u,
               args != NULL ? (unsigned)args->MiscFlags : 0u,
               (args != NULL && args->pInitialDataUP != NULL) ? 1 : 0);
        return E_NOTIMPL;
    }

    primary = args->pPrimaryDesc != NULL &&
        (args->BindFlags & D3D10_DDI_BIND_PRESENT) != 0u;
    presentable = primary;

    memset(&desc, 0, sizeof(desc));
    desc.Width = resource->Width;
    desc.Height = resource->Height;
    desc.MipLevels = 1u;
    desc.ArraySize = 1u;
    desc.Format = args->Format;
    desc.SampleDesc = args->SampleDesc;
    desc.Usage = usage;
    desc.BindFlags = bind;
    desc.CPUAccessFlags = 0u;
    desc.MiscFlags = (misc | D3D11_RESOURCE_MISC_SHARED) &
                     ~(D3D11_RESOURCE_MISC_SHARED_NTHANDLE |
                       D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX);
    if (desc.Width == 0u || desc.Height == 0u)
        return DXGI_ERROR_UNSUPPORTED;
    if (agxw_standard_desc_pack(desc.Width, desc.Height, d3d_format,
                                &standard_desc) != 0)
        return DXGI_ERROR_UNSUPPORTED;
    /* Enable zero-copy direct scanout for linear BGRA primaries. Widths not
     * divisible by 32 (e.g. J514s 3024x1964) use 128-byte-aligned rows
     * (12160 B/row = 95 * AIL_CACHELINE = 190 * 64 B DCP stride). */
    scanout_candidate = primary &&
        tritonBridgeRuntimeDeviceRequested() &&
        tritonIsDirectScanoutCandidate(args, desc.Width, desc.Height, usage);
    /* primary_desc=1 on the back buffers proves DXGI accepted a flip-model
     * composition target; primary_desc=0 means it is still on blt-model. */
    TR_LOG("external: create probe primary_desc=%d bind=0x%08x misc=0x%08x %ux%u",
           args->pPrimaryDesc != NULL ? 1 : 0, (unsigned)args->BindFlags,
           (unsigned)args->MiscFlags, (unsigned)desc.Width,
           (unsigned)desc.Height);
    if (args->pPrimaryDesc != NULL) {
        /* What DXGI is ACTUALLY asking for. It passes pPrimaryDesc on every
         * buffer when it is attempting FLIP-model and on the primary alone for
         * blt-model, so the count of these per swapchain says which model it
         * tried -- and DriverFlags is our answer back: setting
         * DXGI_DDI_PRIMARY_DRIVER_FLAG_NO_SCANOUT (bit 0) makes the runtime
         * abandon flip-style presentation entirely. */
        TR_LOG("external: PRIMARY REQUEST flags=0x%08x vidpn_src=%u "
               "scanout_candidate=%u "
               "mode=%ux%u fmt=%u refresh=%u/%u rotation=%u scaling=%u",
               (unsigned)args->pPrimaryDesc->Flags,
               (unsigned)args->pPrimaryDesc->VidPnSourceId,
               scanout_candidate ? 1u : 0u,
               (unsigned)args->pPrimaryDesc->ModeDesc.Width,
               (unsigned)args->pPrimaryDesc->ModeDesc.Height,
               (unsigned)args->pPrimaryDesc->ModeDesc.Format,
               (unsigned)args->pPrimaryDesc->ModeDesc.RefreshRate.Numerator,
               (unsigned)args->pPrimaryDesc->ModeDesc.RefreshRate.Denominator,
               (unsigned)args->pPrimaryDesc->ModeDesc.Rotation,
               (unsigned)args->pPrimaryDesc->ModeDesc.Scaling);
    }
    /* DriverFlags is an [out] field the driver must always fill when the
     * runtime supplies a primary desc -- not only when this create is
     * classified as THE primary.  With flip-model enabled the runtime passes
     * pPrimaryDesc for every swapchain buffer; leaving a stale bit 0
     * (DXGI_DDI_PRIMARY_DRIVER_FLAG_NO_SCANOUT) set would push DXGI straight
     * back to the blt path and mask the caps fix. */
    if (args->pPrimaryDesc != NULL)
        args->pPrimaryDesc->DriverFlags = 0u;

    /* Only the exact packed BGRA primary can become a direct scanout image.
     * Triton allocates one runtime primary and Honeykrisp borrows that same
     * handle. The runtime-device bridge makes Honeykrisp issue residency/GPUVA
     * callbacks on pD->hRTDevice, the allocation's owner. */
    linear_candidate = scanout_candidate &&
        (desc.Format == DXGI_FORMAT_B8G8R8A8_UNORM ||
         desc.Format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB ||
         desc.Format == DXGI_FORMAT_B8G8R8X8_UNORM ||
         desc.Format == DXGI_FORMAT_B8G8R8X8_UNORM_SRGB);
    if (linear_candidate) {
        BOOL pitch_align128 = (desc.Width & 31u) != 0u;
        scanout_row_bytes = pitch_align128
            ? (((uint64_t)desc.Width * 4u + 127u) & ~(uint64_t)127u)
            : (uint64_t)desc.Width * 4u;
        if (desc.Height > UINT64_MAX / scanout_row_bytes)
            return DXGI_ERROR_UNSUPPORTED;
        scanout_used_bytes = scanout_row_bytes * (uint64_t)desc.Height;
        desc.MiscFlags |= TRITON_D3D11_MISC_LINEAR_EXPORT;
        memset(&linear_layout, 0, sizeof(linear_layout));
    }

    if (linear_candidate) {
        ID3D11Resource *borrowed_resource = NULL;
        uint64_t measured_size = 0u;
        BOOL pitch_align128 = (desc.Width & 31u) != 0u;

        if (scanout_used_bytes >
            UINT64_MAX - AGXW_WDDM_LARGE_PAGE_MASK)
            return DXGI_ERROR_UNSUPPORTED;
        allocation_size =
            (scanout_used_bytes + AGXW_WDDM_LARGE_PAGE_MASK) &
            ~(uint64_t)AGXW_WDDM_LARGE_PAGE_MASK;
        hr = tritonAllocateDirectScanout(
            pD, hRTResource, allocation_size, standard_desc,
            args->pPrimaryDesc->VidPnSourceId, pitch_align128,
            &native_km_resource, &native_allocation);
        if (FAILED(hr))
            return hr;

        hr = tritonOpenLocalAllocationTexture(
            pD, &desc, native_allocation, &borrowed_resource);
        scanout_texture = (ID3D11Texture2D *)borrowed_resource;
        if (FAILED(hr) || scanout_texture == NULL ||
            !tritonMeasureTextureObject(
                pD, scanout_texture, &measured_size, &linear_layout) ||
            linear_layout.offset != 0u ||
            linear_layout.rowPitch != scanout_row_bytes ||
            linear_layout.size < scanout_used_bytes ||
            measured_size < scanout_used_bytes ||
            linear_layout.size > measured_size ||
            allocation_size < measured_size) {
            TR_LOG("external: DIRECT import/layout REFUSED hr=0x%08lx "
                   "%ux%u allocation=%u want_pitch=%llu got_pitch=%llu "
                   "offset=%llu layout=%llu measured=%llu allocation=%llu",
                   (unsigned long)hr, (unsigned)desc.Width,
                   (unsigned)desc.Height, (unsigned)native_allocation,
                   (unsigned long long)scanout_row_bytes,
                   (unsigned long long)linear_layout.rowPitch,
                   (unsigned long long)linear_layout.offset,
                   (unsigned long long)linear_layout.size,
                   (unsigned long long)measured_size,
                   (unsigned long long)allocation_size);
            if (scanout_texture != NULL)
                ID3D11Texture2D_Release(scanout_texture);
            tritonDeallocateRuntimeResource(
                pD, hRTResource.handle, 0u);
            return FAILED(hr) ? hr : DXGI_ERROR_UNSUPPORTED;
        }

        resource->pResource = (ID3D11Resource *)scanout_texture;
        resource->PresentAllocationSize = (SIZE_T)allocation_size;
        resource->ScanoutRowPitch = (SIZE_T)scanout_row_bytes;
        resource->IsLinearScanout = TRUE;
        resource->DeallocateByRuntimeResource = TRUE;
        resource->UsesCpuPresentCopy = FALSE;
        resource->hKMResource = native_km_resource;
        resource->hKMAllocation = native_allocation;
        resource->hAllocationRTResource = hRTResource;
        resource->IsShared = TRUE;
        resource->OwnsKmResource = TRUE;
        resource->IsPresentable = TRUE;
        TR_LOG("external: DIRECT SCANOUT allocation=%u "
               "kmResource=%u bytes=%llu row=%llu",
               (unsigned)native_allocation,
               (unsigned)native_km_resource,
               (unsigned long long)allocation_size,
               (unsigned long long)scanout_row_bytes);
        return S_OK;
    }

    native_desc = desc;
    /*
     * UNRESOLVED CONFLICT -- runtime-owned vs exportable.  Read before editing.
     *
     * Clearing the sharing bits here is what the runtime-owned contract in
     * dxvk patch 0007 demands (it throws "Invalid Aurora runtime-owned
     * texture" if any are set).  But DXVK only marks an image shared -- and so
     * only allocates its memory EXPORTABLE -- when a sharing bit is present
     * (d3d11_texture.cpp: `if (m_desc.MiscFlags & sharingFlags)`).
     *
     * The two requirements are mutually exclusive as specified, and DWM needs
     * both: a runtime-owned allocation that can still be exported.  The
     * observable result is that hk_GetMemoryWin32HandleKHR fails its FIRST
     * guard (memory->vk.export_handle_types is empty), DXVK logs "Failed to
     * get shared handle for memory", the BO is never tagged
     * AGXW_ALLOC_SCANOUT_DONOR, ADOPT never latches and the desktop is black.
     * Instrumenting agx_d3dkmt_bo_export_external proved it is never even
     * reached (refusals=0), so the fault is here, not in the winsys record.
     *
     * Resolving it means picking a handle type and following it through:
     * MISC_SHARED alone selects OPAQUE_WIN32_KMT, which needs a global share
     * handle the KMD does not mint (hglobal=0); SHARED_NTHANDLE selects
     * OPAQUE_WIN32, which patch 0035 supports but patch 0005's linear-export
     * contract currently forbids.  That is a deliberate decision, not a
     * one-line change, which is why it is written down rather than guessed at.
     */
    /* MISC_SHARED on a runtime-owned resource: two designs, one switch.
     *
     * DEFAULT (dxvk patch 0007's design): DROP it. That patch exists because
     * "sharing is performed by the outer D3D runtime", not by Vulkan: keeping
     * a public sharing bit "made DXVK immediately call
     * vkGetMemoryWin32HandleKHR and try to open the result into its KMT
     * bookkeeping, which cannot work for a callback-bridge resource token",
     * so 0007 carries a private pNext "instead of Vulkan external-memory
     * handle types" precisely so DXVK never runs initKmtHandles here.
     * (Confirming detail: DxvkResourceAllocation::initKmtHandles has NO caller
     * in stock DXVK -- every invocation comes from this port.)
     *
     * TRITON_KEEP_MISC_SHARED=1 restores the opposite choice: DXVK gates its
     * export path on a sharing bit, so without one the memory is allocated
     * non-exportable and vkGetMemoryWin32HandleKHR fails on empty
     * export_handle_types. That was measured once as DWM tearing down its
     * device.
     *
     * Keeping the bit while the bridge cannot mint a Win32/NT handle is the
     * WORST of both -- it re-arms the export path that 0007 disarmed, and
     * yields `Failed to get shared handle for memory` in every compositor log
     * plus `bo_export_external REFUSED ... external_type=0 resource=0`. Half
     * of each design is what produced that. Pick one; this switch is here to
     * A/B them on hardware without a rebuild.
     * NT-handle and keyed-mutex forms are dropped either way: those need a
     * resource namespace the runtime-owned path does not own. */
    native_desc.MiscFlags &=
        ~(D3D11_RESOURCE_MISC_SHARED_NTHANDLE |
          D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX);
    {
        const char *keep_shared = getenv("TRITON_KEEP_MISC_SHARED");

        if (keep_shared == NULL || keep_shared[0] != '1')
            native_desc.MiscFlags &= ~(UINT)D3D11_RESOURCE_MISC_SHARED;
    }
    native_desc.MiscFlags |= TRITON_D3D11_MISC_RUNTIME_RESOURCE;

    if (primary) {
        /* A standard primary is a linear surface in a kernel standard format
         * (A8R8G8B8/X8R8G8B8). Ask DXVK for a linear image at the exact
         * width x 4 stride (patches 0005/0006/0007; a linear image must be
         * render-target capable) and check what was made below. A primary in
         * any other format cannot be one: refuse it before anything is made. */
        if (d3d_format != (uint32_t)D3DDDIFMT_A8R8G8B8 &&
            d3d_format != (uint32_t)D3DDDIFMT_X8R8G8B8)
            return DXGI_ERROR_UNSUPPORTED;
        native_desc.MiscFlags |= TRITON_D3D11_MISC_LINEAR_EXPORT;
        native_desc.BindFlags |= D3D11_BIND_RENDER_TARGET;
        /* First-draw build: AGXW_ALLOC_LINEAR_TIGHT is NOT declared. No kernel
         * accepts that bit yet (AGXW_ALLOC_FLAGS_ALL at 0240a506 and f73c170
         * stops at DIRECT_SCANOUT), so declaring it fails every standard
         * primary at CreateAllocation. The layout is still measured: the
         * allocation is made inside the nested create, before the image can
         * be measured; tritonStandardPrimaryLayout measures it right after the
         * handoff and retires the allocation unless it is exactly linear
         * width x 4, so no primary outlives a failed check. */
        bridge_flags_set = AGXW_ALLOC_PRIMARY | AGXW_ALLOC_SHAREABLE;
        bridge_flags_clear = AGXW_ALLOC_WRITEBACK |
                             AGXW_ALLOC_VM_PRIVATE |
                             AGXW_ALLOC_NO_CPU_MAP |
                             AGXW_ALLOC_PITCH_ALIGN128 |
                             AGXW_ALLOC_SCANOUT_DONOR |
                             AGXW_ALLOC_ADOPT_EXISTING |
                             AGXW_ALLOC_DIRECT_SCANOUT;
        bridge_info_flags = 1u; /* Flags.Primary */
        bridge_vidpn_source_id = args->pPrimaryDesc->VidPnSourceId;
    }
    if ((bridge_flags_set & bridge_flags_clear) != 0u) {
        return E_FAIL;
    }

    /* Ordinary shared resources retain the nested runtime-resource bridge.
     * Direct scanout returned through the explicit atomic path above. */
    native_scope_state = tritonBridgeBeginResource(
        &native_scope, pD, hRTResource.handle,
        bridge_flags_set, bridge_flags_clear,
        standard_desc, bridge_info_flags, bridge_vidpn_source_id,
        0u, 0u, 0u, 0u, 0u);
    if (native_scope_state < 0) {
        TR_LOG("external: bridge mode could not publish resource scope");
        return E_FAIL;
    }
    if (native_scope_state > 0) {
        import_hr = ID3D11Device1_CreateTexture2D(
            pD->pDev1, &native_desc, NULL, &scanout_texture);
        native_handoff_result = tritonBridgeEndResource(
            &native_scope, &native_km_resource, &native_allocation,
            &native_primary_allocation,
            &allocation_size);
        native_owned = native_handoff_result > 0;
    }

    if (native_handoff_result < 0) {
        if (scanout_texture != NULL)
            ID3D11Texture2D_Release(scanout_texture);
        TR_LOG("external: native resource handoff failed closed hr=0x%08lx",
               (unsigned long)import_hr);
        return FAILED(import_hr) ? import_hr : E_FAIL;
    }

    if (native_owned) {
        if (FAILED(import_hr) || scanout_texture == NULL ||
            native_allocation == 0u || allocation_size == 0u) {
            /* 0.1.438: this return was SILENT, and it is the one DWM actually
             * dies on.  Measured: DWM asks for two identical 3024x1964
             * surfaces; the first logs "NATIVE resource ..." and succeeds, the
             * second reaches this branch and returns import_hr = E_INVALIDARG
             * with no trace, the caller prints only "aliased shared texture
             * failed 0x80070057", and DWM then destroys all 19 resources and
             * its device -- which is why it never presents.  Name which of the
             * four conditions failed: a nested-create failure and a
             * zero-allocation handoff need completely different fixes. */
            /* DXVK refuses a runtime-owned texture on a fixed shape contract
             * (TEXTURE2D, USAGE_DEFAULT, no CPU access, 1 mip, 1 slice, 1
             * sample, no shared bit).  Printing only the dimensions cannot say
             * which of those DWM violated, and each one needs a different fix,
             * so dump the whole descriptor that was handed to it. */
            TR_LOG("external: NATIVE resource REJECTED import_hr=0x%08lx "
                   "texture=%p allocation=%u size=%llu %ux%u primary=%u "
                   "fmt=%u mips=%u slices=%u samples=%u/%u usage=%u "
                   "cpu=0x%x bind=0x%x misc=0x%x native_misc=0x%x",
                   (unsigned long)import_hr, (void *)scanout_texture,
                   (unsigned)native_allocation,
                   (unsigned long long)allocation_size,
                   (unsigned)desc.Width, (unsigned)desc.Height,
                   primary ? 1u : 0u,
                   (unsigned)desc.Format, (unsigned)desc.MipLevels,
                   (unsigned)desc.ArraySize, (unsigned)desc.SampleDesc.Count,
                   (unsigned)desc.SampleDesc.Quality, (unsigned)desc.Usage,
                   (unsigned)desc.CPUAccessFlags, (unsigned)desc.BindFlags,
                   (unsigned)desc.MiscFlags, (unsigned)native_desc.MiscFlags);
            if (scanout_texture != NULL)
                ID3D11Texture2D_Release(scanout_texture);
            /* A completed bridge handoff transferred the runtime allocation
             * to Triton even when the nested texture create later reports a
             * failure. Honeykrisp's release above drops only its borrowed
             * bridge token; retire the authoritative outer resource here. */
            tritonDeallocateRuntimeResource(
                pD, hRTResource.handle, 0u);
            return FAILED(import_hr) ? import_hr : E_FAIL;
        }
        if (scanout_candidate) {
            uint64_t measured_size = 0;
            if (!tritonMeasureTextureObject(
                    pD, scanout_texture, &measured_size, &linear_layout) ||
                linear_layout.offset != 0u ||
                linear_layout.rowPitch != scanout_row_bytes ||
                linear_layout.size < scanout_used_bytes ||
                measured_size < scanout_used_bytes ||
                linear_layout.size > measured_size ||
                allocation_size < measured_size) {
                TR_LOG("external: native linear layout REFUSED %ux%u want_pitch=%llu got_pitch=%llu offset=%llu layout=%llu measured=%llu allocation=%llu",
                       (unsigned)desc.Width, (unsigned)desc.Height,
                       (unsigned long long)scanout_row_bytes,
                       (unsigned long long)linear_layout.rowPitch,
                       (unsigned long long)linear_layout.offset,
                       (unsigned long long)linear_layout.size,
                       (unsigned long long)measured_size,
                       (unsigned long long)allocation_size);
                ID3D11Texture2D_Release(scanout_texture);
                tritonDeallocateRuntimeResource(
                    pD, hRTResource.handle, 0u);
                return DXGI_ERROR_UNSUPPORTED;
            }
            linear_scanout = TRUE;
            TR_LOG("external: DIRECT SCANOUT allocation=%u "
                   "kmResource=%u size=%llu pitch=%llu",
                   (unsigned)native_allocation,
                   (unsigned)native_km_resource,
                   (unsigned long long)allocation_size,
                   (unsigned long long)scanout_row_bytes);
            tritonFdLog("primary: direct %ux%u fmt=%u allocation=%u size=%llu",
                        (unsigned)desc.Width, (unsigned)desc.Height,
                        (unsigned)desc.Format, (unsigned)native_allocation,
                        (unsigned long long)allocation_size);
        } else {
            if (primary &&
                !tritonStandardPrimaryLayout(pD, scanout_texture,
                                             desc.Width, desc.Height,
                                             bridge_flags_set,
                                             allocation_size)) {
                /* Fail closed: the backend did not make the kernel's linear
                 * standard surface. Retire the runtime allocation the
                 * completed handoff transferred to Triton. */
                TR_LOG("external: standard primary layout REFUSED %ux%u "
                       "allocation=%u size=%llu",
                       (unsigned)desc.Width, (unsigned)desc.Height,
                       (unsigned)native_allocation,
                       (unsigned long long)allocation_size);
                ID3D11Texture2D_Release(scanout_texture);
                tritonDeallocateRuntimeResource(
                    pD, hRTResource.handle, 0u);
                return DXGI_ERROR_UNSUPPORTED;
            }
            if (primary)
                tritonFdLog("primary: standard %ux%u fmt=%u allocation=%u "
                            "size=%llu flags=0x%x",
                            (unsigned)desc.Width, (unsigned)desc.Height,
                            (unsigned)desc.Format, (unsigned)native_allocation,
                            (unsigned long long)allocation_size,
                            bridge_flags_set);
            resource->pResource = (ID3D11Resource *)scanout_texture;
            resource->hKMResource = native_km_resource;
            resource->hKMAllocation = native_allocation;
            resource->hAllocationRTResource = hRTResource;
            resource->IsShared = TRUE;
            /* Honeykrisp owns only the bridge token. Its DestroyAllocation2
             * intentionally frees that token without invoking the runtime
             * callback, because the allocation belongs to hRTResource. Triton
             * must therefore retire the outer resource after pResource; if it
             * does not, every ordinary shared surface leaks its KMD allocation
             * and complete AGBP fallback lease. */
            resource->OwnsKmResource = TRUE;
            resource->IsPresentable = presentable;
            resource->DeallocateByRuntimeResource = TRUE;
        /*
         * A NATIVE resource that is NOT a validated tight-linear scanout does
         * not alias its runtime allocation, so presenting it moves nothing.
         *
         * Measured 2026-08-17 by reading the presented surface back at the
         * present seam: the resource holds real pixels
         * (px0=ffffffff px1=ff6327ff on the full-screen 3040x1984 surface)
         * while the kernel reads that very allocation as byte-zero through
         * both its aperture/alias view and the GPU's own page tables. The
         * present path had linear=0, adopted=0, cpucopy=0 -- i.e. every
         * transfer mechanism disabled, on the assumption that the allocation
         * IS the resource's memory. For this shape it is not, and the desktop
         * is black for exactly that reason.
         *
         * Give it the transfer that already exists and is tested: the staging
         * + Lock2 CPU present copy. Only presentable non-linear resources take
         * it; a linear scanout still aliases and still copies nothing.
         */
            resource->UsesCpuPresentCopy = FALSE;
            TR_LOG("external: NATIVE resource allocation=%u kmResource=%u size=%llu primary=%u",
                   (unsigned)native_allocation, (unsigned)native_km_resource,
                   (unsigned long long)allocation_size, primary ? 1u : 0u);
            return S_OK;
        }
    }

    if (!primary && scanout_texture != NULL) {
        ID3D11Texture2D_Release(scanout_texture);
        if (native_owned)
            tritonDeallocateRuntimeResource(
                pD, hRTResource.handle, 0u);
        scanout_texture = NULL;
    }

    /* The native bridge path above already validated the Vulkan layout and,
     * critically, returned the KMD allocation plan rounded to 64 KiB.  Do not
     * run the legacy/non-bridge probe a second time: its measurement is the
     * raw Vulkan requirement and overwriting allocation_size with that value
     * made every valid direct primary fail the rounded-size gate
     * (23,789,568 -> 23,756,544 at 3024x1964). */
    if (linear_candidate && !linear_scanout) {
        /* A non-bridge ICD already created the donor texture above. A TLS
         * setup failure is the only reason to create it here. */
        if (scanout_texture == NULL) {
            import_hr = ID3D11Device1_CreateTexture2D(
                pD->pDev1, &desc, NULL, &scanout_texture);
        }
        if (FAILED(import_hr) || scanout_texture == NULL) {
            TR_LOG("external: scanout texture create failed hr=0x%08lx",
                   (unsigned long)import_hr);
            scanout_texture = NULL;
        }
        if (scanout_texture != NULL &&
            tritonMeasureTextureObject(
                pD, scanout_texture, &allocation_size, &linear_layout) &&
            linear_layout.offset == 0u &&
            linear_layout.rowPitch == scanout_row_bytes &&
            linear_layout.size >= scanout_used_bytes &&
            allocation_size >= scanout_used_bytes &&
            linear_layout.size <= allocation_size) {
            linear_scanout = TRUE;
            TR_LOG("external: linear probe HIT %ux%u pitch=%llu size=%llu alloc=%llu",
                   (unsigned)desc.Width, (unsigned)desc.Height,
                   (unsigned long long)linear_layout.rowPitch,
                   (unsigned long long)linear_layout.size,
                   (unsigned long long)allocation_size);
        } else {
            /* Log the measured numbers, not just the verdict. Which of the
             * five conditions failed decides whether this is a pitch padding
             * problem, an offset problem or a sizing problem -- and a bare
             * "unavailable" sent me guessing once already. */
            TR_LOG("external: linear probe MISS %ux%u fmt=%u want_pitch=%llu "
                   "got_pitch=%llu offset=%llu layout_size=%llu alloc_size=%llu "
                   "used=%llu",
                   (unsigned)desc.Width, (unsigned)desc.Height,
                   (unsigned)desc.Format,
                   (unsigned long long)scanout_row_bytes,
                   (unsigned long long)linear_layout.rowPitch,
                   (unsigned long long)linear_layout.offset,
                   (unsigned long long)linear_layout.size,
                   (unsigned long long)allocation_size,
                   (unsigned long long)scanout_used_bytes);
            TR_LOG("external: tight linear scanout unavailable %ux%u fmt=%u; failing primary create",
                   (unsigned)desc.Width, (unsigned)desc.Height,
                   (unsigned)desc.Format);
            if (scanout_texture != NULL) {
                ID3D11Texture2D_Release(scanout_texture);
                scanout_texture = NULL;
            }
            desc.MiscFlags &= ~TRITON_D3D11_MISC_LINEAR_EXPORT;
            allocation_size = 0u;
        }
    }
    /* FAIL CLOSED: a primary that cannot satisfy the tight-linear adoption
     * contract must not be created at all.  dxgkrnl scans a primary out
     * directly (SetVidPnSourceAddress), so a CPU-copy primary only shows
     * pixels while its owner keeps Presenting; between/without Presents the
     * panel holds whatever the allocation last contained -- the silent black
     * screen.  A loud create failure makes the compositor retry visibly and
     * the probe MISS log above says exactly which layout condition failed.
     * Non-BGRA primaries (e.g. an HDR format probe) fail here too; the
     * compositor's format fallback lands on the adoptable BGRA path. */
    if (scanout_candidate && !linear_scanout) {
        /* This refusal is what pushes DXGI off flip-model: it asked for a
         * scanout-capable primary and we said no, so it retries the whole
         * swapchain in blt-model -- which is the rebuild loop that hoards
         * memory until the compositor cannot allocate and renders black. */
        TR_LOG("external: PRIMARY REFUSED (not tight-linear scanout) "
               "%ux%u fmt=%u bind=0x%08x misc=0x%08x",
               (unsigned)desc.Width, (unsigned)desc.Height,
               (unsigned)args->Format, (unsigned)args->BindFlags,
               (unsigned)args->MiscFlags);
        return DXGI_ERROR_UNSUPPORTED;
    }
    if (!linear_scanout &&
        !tritonMeasureExternalTexture(pD, &desc, &allocation_size, NULL))
        return DXGI_ERROR_UNSUPPORTED;

    memset(&allocation_private, 0, sizeof(allocation_private));
    allocation_private.version = AGXW_ALLOC_PRIVATE_VERSION;
    allocation_private.struct_size = sizeof(allocation_private);
    allocation_private.size = allocation_size;
    /* A primary allocation may not be returned Cached by the KMD. Direct
     * scanout is also explicitly non-CPU-visible: D3D declared DEFAULT with
     * no CPU access, and AGX plus DCP consume the same canonical pages. */
    allocation_private.flags = AGXW_ALLOC_SHAREABLE |
        (primary ? AGXW_ALLOC_PRIMARY : 0u) |
        (primary ? 0u : AGXW_ALLOC_WRITEBACK) |
        (linear_scanout ? (AGXW_ALLOC_DIRECT_SCANOUT |
                           AGXW_ALLOC_NO_CPU_MAP) : 0u);
    allocation_private.align_log2 = AGXW_WDDM_LARGE_PAGE_BITS;
    allocation_private.reserved = standard_desc;

    if (linear_scanout &&
        (allocation_size & AGXW_WDDM_LARGE_PAGE_MASK) != 0u) {
        TR_LOG("external: donor size is not 64K-rounded size=%llu",
               (unsigned long long)allocation_size);
        ID3D11Texture2D_Release(scanout_texture);
        if (native_owned)
            tritonDeallocateRuntimeResource(
                pD, hRTResource.handle, 0u);
        return E_FAIL;
    }

    memset(&info, 0, sizeof(info));
    info.pPrivateDriverData = &allocation_private;
    info.PrivateDriverDataSize = sizeof(allocation_private);
    info.Flags.Primary = primary ? 1u : 0u;
    if (primary) {
        info.VidPnSourceId = args->pPrimaryDesc->VidPnSourceId;
        args->pPrimaryDesc->DriverFlags = 0u;
    }
    memset(&resource_private, 0, sizeof(resource_private));
    resource_private.version = AGXW_RESOURCE_PRIVATE_VERSION;
    resource_private.struct_size = sizeof(resource_private);
    resource_private.allocation_count = 1u;
    memset(&allocate, 0, sizeof(allocate));
    /* Legacy/non-bridge creates still allocate here. In bridge scanout mode
     * this structure only receives the already-created direct-primary handle. */
    allocate.pPrivateDriverData = &resource_private;
    allocate.PrivateDriverDataSize = sizeof(resource_private);
    allocate.hResource = hRTResource.handle;
    allocate.NumAllocations = 1u;
    allocate.pAllocationInfo2 = &info;
    if (linear_scanout && native_owned) {
        allocate.hKMResource = native_km_resource;
        info.hAllocation = native_allocation;
        hr = S_OK;
        TR_LOG("external: direct AllocateCb result %ux%u size=%llu "
               "hRT=%p resource=%u allocation=%u primary=%u",
               (unsigned)desc.Width, (unsigned)desc.Height,
               (unsigned long long)allocation_size, hRTResource.handle,
               (unsigned)allocate.hKMResource,
               (unsigned)native_allocation,
               (unsigned)info.hAllocation);
    } else {
        hr = pD->KTCallbacks.pfnAllocateCb(
            pD->hRTDevice.handle, &allocate);
        TR_LOG("external: AllocateCb %ux%u size=%llu hr=0x%08lx hRT=%p resource=%u allocation=%u",
               (unsigned)desc.Width, (unsigned)desc.Height,
               (unsigned long long)allocation_size, (unsigned long)hr,
               hRTResource.handle,
               (unsigned)allocate.hKMResource, (unsigned)info.hAllocation);
    }
    /*
     * hKMResource being zero is NOT a failure.
     *
     * Measured on hardware: every external texture creation logged
     * "hr=0x00000000 ... resource=0 allocation=<valid>" -- pfnAllocateCb
     * succeeded and returned a good allocation handle while the runtime minted
     * no KM *resource* handle. Treating that as fatal aborted every shared
     * texture DWM and LogonUI ever created, before a single import was even
     * attempted, which is why "create flags" and "local allocation import"
     * never appeared once in 56k lines of UMD log. The compositor then had
     * nowhere to put its output and our scanout surface stayed all-zero
     * (byte_or=0x00) while the display path itself measured perfect.
     *
     * Nothing on the import path needs hKMResource: it aliases info.hAllocation
     * directly. The field is only meaningful to the cross-process share route,
     * which cannot work on Windows anyway, so carry the zero forward.
     */
    if (FAILED(hr) || info.hAllocation == 0u) {
        if (info.hAllocation != 0u && !(linear_scanout && native_owned))
            tritonDeallocateRuntimeResource(
                pD, NULL, info.hAllocation);
        /* FAIL CLOSED for the direct scanout path. Retrying with a distinct
         * primary would recreate the architecturally dead
         * CPU-copy-at-Present primary -- a surface dxgkrnl scans out
         * directly with no Present call to hook -- so the create fails
         * instead and the compositor retries visibly. */
        if (scanout_texture != NULL) {
            TR_LOG("external: direct scanout REFUSED hr=0x%08lx allocation=%u",
                   (unsigned long)hr, (unsigned)info.hAllocation);
            ID3D11Texture2D_Release(scanout_texture);
            scanout_texture = NULL;
        }
        if (linear_scanout && native_owned)
            tritonDeallocateRuntimeResource(
                pD, hRTResource.handle, 0u);
        return FAILED(hr) ? hr : E_FAIL;
    }

    TR_LOG("external: create flags bind=0x%08x misc=0x%08x primary=%u presentable=%u",
           (unsigned)args->BindFlags, (unsigned)args->MiscFlags,
           args->pPrimaryDesc != NULL ? 1u : 0u,
           presentable ? 1u : 0u);
    /* A direct primary needs no cross-device import: the DXVK texture is the
     * donor render target and the KMD-linked adopter is the runtime handle. */
    if (linear_scanout) {
        resource->pResource = (ID3D11Resource *)scanout_texture;
        scanout_texture = NULL;
        hr = S_OK;
    } else
    /* Non-primary shared resources retain their ordinary optimal local
     * import attempt and its NT-share/staging fallbacks. */
    if (!primary) {
        hr = tritonOpenLocalAllocationTexture(
            pD, &desc, info.hAllocation, &resource->pResource);
        /*
         * The tagged local import is refused for every create: a D3DKMT
         * allocation handle is scoped to the device that made it, and this one
         * belongs to the outer runtime's device while honeykrisp issues
         * MakeResident/UpdateGpuVirtualAddress against its own. Measured
         * 242/242 hr=0x80070057.
         *
         * The NT share route does work -- it is how the open path was fixed,
         * 26/26 hr=0. It needs a shareable kernel object, and pfnAllocateCb
         * hands back hKMResource=0 here, so try the ALLOCATION handle itself.
         * If D3DKMTShareObjects refuses a bare allocation the log says so and
         * we are exactly where we were; if it accepts one, the create path
         * gets the same zero-copy aliasing the open path already has.
         */
        if (FAILED(hr) || resource->pResource == NULL) {
            HRESULT nt_hr = tritonOpenNtShareTexture(
                pD, &desc, info.hAllocation, &resource->pResource);
            TR_LOG("external: create via NT share allocation=%u hr=0x%08lx",
                   (unsigned)info.hAllocation, (unsigned long)nt_hr);
            if (SUCCEEDED(nt_hr) && resource->pResource != NULL)
                hr = nt_hr;
        }
    } else if (!tritonBridgeRuntimeDeviceRequested()) {
        resource->pResource = NULL;
        hr = DXGI_ERROR_UNSUPPORTED;
    } else {
        /* Unreachable: a non-adoptable primary already failed the create
         * before pfnAllocateCb.  Kept fail-closed (deallocate and refuse)
         * so a future edit cannot silently route a primary into the
         * CPU-copy fallback below, which only non-primaries may use. */
        resource->pResource = NULL;
        hr = DXGI_ERROR_UNSUPPORTED;
        goto fail;
    }
    if (FAILED(hr) || resource->pResource == NULL) {
        D3D11_TEXTURE2D_DESC render_desc = desc;
        D3D11_TEXTURE2D_DESC staging_desc = desc;
        ID3D11Texture2D *render_texture = NULL;

        import_hr = FAILED(hr) ? hr : E_FAIL;
        resource->pResource = NULL;

        /* Non-primaries only: the CPU-present-copy shadow model, reached when
         * the ordinary local import failed.  Primaries never land here -- a
         * primary that cannot adopt already failed the create above, because
         * dxgkrnl scans a primary directly and a shadow-model primary shows
         * stale bytes whenever it is scanned without a fresh Present.
         * Opening this fallback resource in another device stays fail-closed. */
        render_desc.MiscFlags &=
            ~(D3D11_RESOURCE_MISC_SHARED |
              D3D11_RESOURCE_MISC_SHARED_NTHANDLE |
              D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX |
              TRITON_D3D11_MISC_LINEAR_EXPORT);
        hr = ID3D11Device1_CreateTexture2D(
            pD->pDev1, &render_desc, NULL, &render_texture);
        if (FAILED(hr) || render_texture == NULL)
            goto fail;

        staging_desc.Usage = D3D11_USAGE_STAGING;
        staging_desc.BindFlags = 0u;
        staging_desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        staging_desc.MiscFlags = 0u;
        hr = ID3D11Device1_CreateTexture2D(
            pD->pDev1, &staging_desc, NULL, &resource->pPresentStaging);
        if (FAILED(hr) || resource->pPresentStaging == NULL) {
            ID3D11Texture2D_Release(render_texture);
            goto fail;
        }
        resource->pResource = (ID3D11Resource *)render_texture;
        resource->PresentAllocationSize = (SIZE_T)allocation_size;
        resource->UsesCpuPresentCopy = TRUE;
        TR_LOG("external: local import unavailable hr=0x%08lx; using CPU present copy allocation=%u",
               (unsigned long)import_hr, (unsigned)info.hAllocation);
    } else if (linear_scanout) {
        resource->PresentAllocationSize = (SIZE_T)allocation_size;
        resource->ScanoutRowPitch = (SIZE_T)scanout_row_bytes;
        resource->IsLinearScanout = TRUE;
        resource->DeallocateByRuntimeResource = TRUE;
        resource->UsesCpuPresentCopy = FALSE;
        TR_LOG("external: DIRECT scanout donor=%u adopter=%u bytes=%llu row=%llu",
               (unsigned)native_allocation, (unsigned)info.hAllocation,
               (unsigned long long)allocation_size,
               (unsigned long long)scanout_row_bytes);
    }

    resource->hKMResource = allocate.hKMResource;
    resource->hKMAllocation = info.hAllocation;
    resource->hAllocationRTResource = hRTResource;
    resource->IsShared = TRUE;
    resource->OwnsKmResource = TRUE;
    resource->IsPresentable = presentable;
    return S_OK;

fail:
    resource->pResource = NULL;
    resource->pPresentStaging = NULL;
    resource->PresentAllocationSize = 0u;
    resource->UsesCpuPresentCopy = FALSE;
    resource->IsLinearScanout = FALSE;
    resource->ScanoutRowPitch = 0u;
    tritonDeallocateRuntimeResource(
        pD, NULL, info.hAllocation);
    return FAILED(hr) ? hr : E_FAIL;
}

static D3D11_SUBRESOURCE_DATA *
tritonBuildInitData(const D3D11DDIARG_CREATERESOURCE *a)
{
    UINT arraySize;
    UINT count;
    D3D11_SUBRESOURCE_DATA *out;

    if (a->pInitialDataUP == NULL)
        return NULL;
    arraySize = a->ArraySize;
    if (a->ResourceDimension == D3D10DDIRESOURCE_TEXTURECUBE && arraySize == 0)
        arraySize = 6;
    if (a->MipLevels == 0 || arraySize == 0 ||
        a->MipLevels > UINT_MAX / arraySize)
        return NULL;
    count = a->MipLevels * arraySize;
    out = HeapAlloc(GetProcessHeap(), 0, count * sizeof(*out));
    if (out == NULL)
        return NULL;
    for (UINT i = 0; i < count; ++i) {
        out[i].pSysMem = a->pInitialDataUP[i].pSysMem;
        out[i].SysMemPitch = a->pInitialDataUP[i].SysMemPitch;
        out[i].SysMemSlicePitch = a->pInitialDataUP[i].SysMemSlicePitch;
    }
    return out;
}

static BOOL
tritonResourceNeedsExternalMemory(const D3D11DDIARG_CREATERESOURCE *a)
{
    /* 0x100/0x200 are reserved in the DDI enum for the D3D11 shared-keyed
     * mutex and GDI-compatible bits; the runtime can still pass them.  The
     * remote/restricted flags likewise imply externally visible storage. */
    const UINT externalMisc = D3D10_DDI_RESOURCE_MISC_SHARED |
                              0x00000100u | 0x00000200u |
                              D3D10_DDI_RESOURCE_MISC_REMOTE |
                              D3D11_1DDI_RESOURCE_MISC_RESTRICTED_CONTENT |
                              D3D11_1DDI_RESOURCE_MISC_RESTRICT_SHARED_RESOURCE_DRIVER;
    return (a->BindFlags & D3D10_DDI_BIND_PRESENT) != 0 ||
           (a->MiscFlags & externalMisc) != 0 ||
           a->pPrimaryDesc != NULL;
}

static void
tritonCreateResourceNow(D3D10DDI_HDEVICE hDevice,
                        const D3D11DDIARG_CREATERESOURCE *pArgs,
                        D3D10DDI_HRESOURCE hResource,
                        D3D10DDI_HRTRESOURCE hRTResource)
{
    TRITON_DDI_GUARD(hDevice.pDrvPrivate, return);
    PTRITON_DEVICE pD = (PTRITON_DEVICE)hDevice.pDrvPrivate;
    PTRITON_RESOURCE r = (PTRITON_RESOURCE)hResource.pDrvPrivate;
    D3D11_SUBRESOURCE_DATA *initial = NULL;
    D3D11_USAGE usage;
    UINT cpu, bind, misc;
    HRESULT hr = E_INVALIDARG;

    if (pD == NULL || pArgs == NULL || r == NULL || pD->pDev1 == NULL) {
        tritonSetError(pD, E_INVALIDARG);
        return;
    }
    memset(r, 0, sizeof(*r));
    r->CreatedAsPrimary = pArgs->pPrimaryDesc != NULL;
    r->hRTResource = hRTResource;
    r->Format = pArgs->Format;
    r->MipLevels = pArgs->MipLevels;
    r->ArraySize = pArgs->ArraySize;
    r->BindFlags = pArgs->BindFlags;
    r->MiscFlags = pArgs->MiscFlags;
    r->MapFlags = pArgs->MapFlags;
    r->Usage = pArgs->Usage;
    r->SampleDesc = pArgs->SampleDesc;
    r->ByteStride = pArgs->ByteStride;
    if (pArgs->pMipInfoList != NULL) {
        r->Width = pArgs->pMipInfoList[0].TexelWidth;
        r->Height = pArgs->pMipInfoList[0].TexelHeight;
        r->Depth = pArgs->pMipInfoList[0].TexelDepth;
    }

    tritonTranslateUsage(pArgs, &usage, &cpu, &bind, &misc);
    if (tritonIsAllocatePairProbeRequest(
            pArgs, r->Width, r->Height, usage, cpu, bind, misc)) {
        hr = tritonRunDirectScanoutProbe(pD, hRTResource);
        if (FAILED(hr))
            tritonSetError(pD, E_OUTOFMEMORY);
        return;
    }
    if (tritonResourceNeedsExternalMemory(pArgs)) {
        hr = tritonCreateAliasedTexture2D(
            pD, pArgs, hRTResource, r, usage, cpu, bind, misc);
        if (pArgs->pPrimaryDesc != NULL)
            tritonFdLog("primary create: %ux%u fmt=%u bind=0x%x misc=0x%x "
                        "hr=0x%08lx allocation=%u direct=%u",
                        (unsigned)r->Width, (unsigned)r->Height,
                        (unsigned)pArgs->Format, (unsigned)pArgs->BindFlags,
                        (unsigned)pArgs->MiscFlags, (unsigned long)hr,
                        (unsigned)r->hKMAllocation,
                        r->IsLinearScanout ? 1u : 0u);
        if (FAILED(hr) && hr != E_NOTIMPL && pArgs->pPrimaryDesc == NULL &&
            tritonIsWidenedSharedFormat(pArgs->Format)) {
            /* A newly admitted shared format that the native path could not
             * build must not turn into a device error: keep the previous
             * outcome, a process-local texture. */
            tritonFdLog("shared: fmt=%u %ux%u native create failed hr=0x%08lx; "
                        "process-local fallback",
                        (unsigned)pArgs->Format, (unsigned)r->Width,
                        (unsigned)r->Height, (unsigned long)hr);
            hr = E_NOTIMPL;
        }
        if (hr == E_NOTIMPL) {
            /* The aliased path declined this shape.  It is an optimization --
             * KMD-visible storage for scanout and cross-process sharing -- not
             * a requirement, so build an ordinary texture instead of failing.
             * Only a resource that actually reaches the panel needs the alias. */
            TR_LOG("CreateResource: aliased path declined; ordinary create");
            memset(r, 0, sizeof(*r));
            r->CreatedAsPrimary = pArgs->pPrimaryDesc != NULL;
            r->hRTResource = hRTResource;
            r->Format = pArgs->Format;
            r->MipLevels = pArgs->MipLevels;
            r->ArraySize = pArgs->ArraySize;
            r->BindFlags = pArgs->BindFlags;
            r->MiscFlags = pArgs->MiscFlags;
            r->MapFlags = pArgs->MapFlags;
            r->Usage = pArgs->Usage;
            r->SampleDesc = pArgs->SampleDesc;
            r->ByteStride = pArgs->ByteStride;
            if (pArgs->pMipInfoList != NULL) {
                r->Width = pArgs->pMipInfoList[0].TexelWidth;
                r->Height = pArgs->pMipInfoList[0].TexelHeight;
                r->Depth = pArgs->pMipInfoList[0].TexelDepth;
            }
        } else if (FAILED(hr)) {
            /* NEVER report the raw HRESULT here. CreateResource is a VOID DDI,
             * so this goes out through pfnSetErrorCb, which accepts only
             * E_OUTOFMEMORY and D3DDDIERR_DEVICEREMOVED -- every other value is
             * treated as a critical driver error and the D3D11 runtime REMOVES
             * THE DEVICE.
             *
             * MEASURED 2026-08-19 on 0.1.591 and 0.1.593: a native-size
             * 3024x1964 flip-model swapchain (the size at which DXGI attaches
             * pPrimaryDesc) returned DXGI_ERROR_DEVICE_REMOVED straight out of
             * CreateSwapChainForHwnd, and SetFullscreenState returned the same
             * for BOTH flip and blt -- with TDR attempts=0 and PnP restart 0/0,
             * because no kernel DDI ever ran. The refusal was here, in user
             * mode, all along. STATUS.md:178-186 records the same escalation. */
            TR_LOG("CreateResource: aliased shared texture failed 0x%08lx "
                   "-> reported as E_OUTOFMEMORY (the raw HRESULT would remove "
                   "the device)",
                   (unsigned long)hr);
            tritonSetError(pD, E_OUTOFMEMORY);
            return;
        } else {
            /* Every successful alias path owns one default subresource.
             * Upload once after import and layout validation have succeeded. */
            if (pArgs->pInitialDataUP != NULL) {
                ID3D11DeviceContext1_UpdateSubresource(
                    pD->pCtx1, r->pResource, 0u, NULL,
                    pArgs->pInitialDataUP[0].pSysMem,
                    pArgs->pInitialDataUP[0].SysMemPitch,
                    pArgs->pInitialDataUP[0].SysMemSlicePitch);
            }
            tritonResourceHoldDevice(pD, r);
            TR_LOG("CreateResource: aliased allocation=%u %ux%u fmt=%u",
                   (unsigned)r->hKMAllocation, (unsigned)r->Width,
                   (unsigned)r->Height, (unsigned)r->Format);
            return;
        }
    }

    initial = tritonBuildInitData(pArgs);
    if (pArgs->pInitialDataUP != NULL && initial == NULL) {
        tritonSetError(pD, E_OUTOFMEMORY);
        return;
    }

    switch (pArgs->ResourceDimension) {
    case D3D10DDIRESOURCE_BUFFER:
    case D3D11DDIRESOURCE_BUFFEREX: {
        D3D11_BUFFER_DESC d = {0};
        ID3D11Buffer *buffer = NULL;
        d.ByteWidth = r->Width;
        d.Usage = usage;
        d.BindFlags = bind;
        d.CPUAccessFlags = cpu;
        d.MiscFlags = misc;
        d.StructureByteStride = r->ByteStride;
        hr = ID3D11Device1_CreateBuffer(pD->pDev1, &d, initial, &buffer);
        r->pResource = (ID3D11Resource *)buffer;
        break;
    }
    case D3D10DDIRESOURCE_TEXTURE1D: {
        D3D11_TEXTURE1D_DESC d = {0};
        ID3D11Texture1D *texture = NULL;
        d.Width = r->Width; d.MipLevels = r->MipLevels; d.ArraySize = r->ArraySize;
        d.Format = r->Format; d.Usage = usage; d.BindFlags = bind;
        d.CPUAccessFlags = cpu; d.MiscFlags = misc;
        hr = ID3D11Device1_CreateTexture1D(pD->pDev1, &d, initial, &texture);
        r->pResource = (ID3D11Resource *)texture;
        break;
    }
    case D3D10DDIRESOURCE_TEXTURE2D:
    case D3D10DDIRESOURCE_TEXTURECUBE: {
        D3D11_TEXTURE2D_DESC d = {0};
        ID3D11Texture2D *texture = NULL;
        d.Width = r->Width; d.Height = r->Height; d.MipLevels = r->MipLevels;
        d.ArraySize = r->ArraySize;
        if (pArgs->ResourceDimension == D3D10DDIRESOURCE_TEXTURECUBE) {
            d.ArraySize = d.ArraySize ? d.ArraySize : 6;
            misc |= D3D11_RESOURCE_MISC_TEXTURECUBE;
        }
        d.Format = r->Format; d.SampleDesc = r->SampleDesc; d.Usage = usage;
        d.BindFlags = bind; d.CPUAccessFlags = cpu; d.MiscFlags = misc;
        hr = ID3D11Device1_CreateTexture2D(pD->pDev1, &d, initial, &texture);
        r->pResource = (ID3D11Resource *)texture;
        break;
    }
    case D3D10DDIRESOURCE_TEXTURE3D: {
        D3D11_TEXTURE3D_DESC d = {0};
        ID3D11Texture3D *texture = NULL;
        d.Width = r->Width; d.Height = r->Height; d.Depth = r->Depth;
        d.MipLevels = r->MipLevels; d.Format = r->Format; d.Usage = usage;
        d.BindFlags = bind; d.CPUAccessFlags = cpu; d.MiscFlags = misc;
        hr = ID3D11Device1_CreateTexture3D(pD->pDev1, &d, initial, &texture);
        r->pResource = (ID3D11Resource *)texture;
        break;
    }
    default:
        break;
    }

    if (initial != NULL)
        HeapFree(GetProcessHeap(), 0, initial);
    if (FAILED(hr) || r->pResource == NULL) {
        r->pResource = NULL;
        tritonSetError(pD, FAILED(hr) ? hr : E_OUTOFMEMORY);
    } else {
        tritonResourceHoldDevice(pD, r);
    }
}

/* Keep the D3D11 device alive for as long as this resource's DXVK texture is.
 * The runtime does not guarantee every resource is destroyed before its device
 * -- DWM abandons and rebuilds swapchains, and the device teardown can run
 * first -- and DxvkImage::~DxvkImage() unconditionally dereferences its
 * allocator, so a texture outliving its device is an access violation inside
 * DXVK rather than a clean failure. */
static void tritonResourceHoldDevice(PTRITON_DEVICE pD, PTRITON_RESOURCE r)
{
    if (pD == NULL || r == NULL || r->pResource == NULL || r->HoldsDeviceRef)
        return;
    if (pD->pDev1 == NULL)
        return;
    ID3D11Device1_AddRef(pD->pDev1);
    r->HoldsDeviceRef = TRUE;
}

static void tritonResourceReleaseDevice(PTRITON_DEVICE pD, PTRITON_RESOURCE r)
{
    if (pD == NULL || r == NULL || !r->HoldsDeviceRef)
        return;
    r->HoldsDeviceRef = FALSE;
    if (pD->pDev1 != NULL)
        ID3D11Device1_Release(pD->pDev1);
}

void APIENTRY
tritonDestroyResource(D3D10DDI_HDEVICE hDevice, D3D10DDI_HRESOURCE hResource)
{
    TRITON_DDI_GUARD(hDevice.pDrvPrivate, return);
    TR_LOG("DestroyResource: entry");
    PTRITON_DEVICE pD = (PTRITON_DEVICE)hDevice.pDrvPrivate;
    PTRITON_RESOURCE r = (PTRITON_RESOURCE)hResource.pDrvPrivate;
    BOOL needs_gpu_wait = FALSE;
    BOOL owns_km = FALSE;
    BOOL is_shared = FALSE;
    BOOL is_primary = FALSE;
    D3DKMT_HANDLE alloc_dbg = 0u;
    UINT width_dbg = 0u, height_dbg = 0u;
    HRESULT wait_hr = S_OK;

    if (r != NULL) {
        owns_km = r->OwnsKmResource;
        is_shared = r->IsShared;
        is_primary = r->CreatedAsPrimary;
        alloc_dbg = r->hKMAllocation;
        width_dbg = r->Width;
        height_dbg = r->Height;
        needs_gpu_wait = owns_km || is_shared;
    }
    /* The view may release its GPU VA as soon as DXVK drops its last
     * reference. Hold the view and the outer allocation through the wait. */
    if (needs_gpu_wait && pD != NULL && pD->pCtx1 != NULL && pD->presentLockInit) {
        static volatile LONG s_destroy_shared_logged = 0;
        BOOL trace = InterlockedIncrement(&s_destroy_shared_logged) <= 24;
        if (trace)
            tritonFdLog("destroy-shared: wait-start allocation=%u", (unsigned)alloc_dbg);
        wait_hr = tritonDeviceFlushAndWait(pD);
        if (trace) {
            tritonFdLog("destroy-shared: allocation=%u %ux%u primary=%u owns=%u shared=%u wait_hr=0x%08lx",
                        (unsigned)alloc_dbg, (unsigned)width_dbg, (unsigned)height_dbg,
                        is_primary ? 1u : 0u, owns_km ? 1u : 0u, is_shared ? 1u : 0u,
                        (unsigned long)wait_hr);
        }
    }
    if (r != NULL && r->pPresentStaging != NULL) {
        ID3D11Texture2D_Release(r->pPresentStaging);
        r->pPresentStaging = NULL;
    }
    if (r != NULL && r->pResource != NULL) {
        ID3D11Resource_Release(r->pResource);
        r->pResource = NULL;
    }
    if (r != NULL && r->OwnsKmResource) {
        HANDLE owner = r->hAllocationRTResource.handle != NULL
                           ? r->hAllocationRTResource.handle
                           : r->hRTResource.handle;
        tritonDeallocateRuntimeResource(
            pD, owner,
            r->DeallocateByRuntimeResource ? 0u : r->hKMAllocation);
        r->OwnsKmResource = FALSE;
        r->hKMResource = 0;
        r->hKMAllocation = 0;
        r->hAllocationRTResource.handle = NULL;
    }
    /* Last: the texture is gone, so the device may go now. */
    tritonResourceReleaseDevice(pD, r);
}

static void
tritonOpenResourceNow(D3D10DDI_HDEVICE hDevice,
                      const D3D10DDIARG_OPENRESOURCE *pArgs,
                      D3D10DDI_HRESOURCE hResource,
                      D3D10DDI_HRTRESOURCE hRTResource)
{
    TRITON_DDI_GUARD(hDevice.pDrvPrivate, return);
    PTRITON_DEVICE pD = (PTRITON_DEVICE)hDevice.pDrvPrivate;
    PTRITON_RESOURCE r = (PTRITON_RESOURCE)hResource.pDrvPrivate;
    const D3DDDI_OPENALLOCATIONINFO2 *open_info;
    const struct agxw_alloc_private *private_data;
    D3D11_TEXTURE2D_DESC desc;
    TRITON_SHARED_TEXTURE_METADATA metadata;
    HANDLE shared_handle = NULL;
    uint32_t width, height, d3d_format;
    DXGI_FORMAT format;
    BOOL linear_primary;
    uint64_t primary_row = 0u, primary_used = 0u;
    HRESULT hr;

    if (pD == NULL || r == NULL || pArgs == NULL || pD->pDev1 == NULL ||
        pArgs->NumAllocations != 1u || pArgs->pOpenAllocationInfo2 == NULL ||
        pArgs->hKMResource.handle == 0u) {
        tritonSetError(pD, E_INVALIDARG);
        return;
    }
    memset(r, 0, sizeof(*r));
    open_info = &pArgs->pOpenAllocationInfo2[0];
    private_data =
        (const struct agxw_alloc_private *)open_info->pPrivateDriverData;
    if (open_info->hAllocation == 0u ||
        agxw_alloc_private_validate(
            private_data, open_info->PrivateDriverDataSize) != 0 ||
        (private_data->flags & AGXW_ALLOC_SHAREABLE) == 0u ||
        agxw_standard_desc_unpack(private_data->reserved, &width, &height,
                                  &d3d_format) != 0) {
        tritonSetError(pD, DXGI_ERROR_UNSUPPORTED);
        return;
    }
    format = tritonD3dToDxgiFormat(d3d_format);
    if (format == DXGI_FORMAT_UNKNOWN) {
        tritonSetError(pD, DXGI_ERROR_UNSUPPORTED);
        return;
    }
    linear_primary =
        (private_data->flags & (AGXW_ALLOC_PRIMARY |
                               AGXW_ALLOC_DIRECT_SCANOUT)) != 0u;
    if (linear_primary &&
        (hRTResource.handle == NULL || !tritonBridgeRuntimeDeviceRequested() ||
         !tritonLinearPrimaryOpenShape(private_data, width, height, format,
                                       &primary_row, &primary_used))) {
        tritonFdLog("open-linear-primary refused: flags=0x%x align=%u size=%llu "
                    "%ux%u fmt=%u bridge=%d",
                    (unsigned)private_data->flags,
                    (unsigned)private_data->align_log2,
                    (unsigned long long)private_data->size,
                    (unsigned)width, (unsigned)height, (unsigned)format,
                    tritonBridgeRuntimeDeviceRequested() ? 1 : 0);
        tritonSetError(pD, DXGI_ERROR_UNSUPPORTED);
        return;
    }

    memset(&desc, 0, sizeof(desc));
    desc.Width = width;
    desc.Height = height;
    desc.MipLevels = 1u;
    desc.ArraySize = 1u;
    desc.Format = format;
    desc.SampleDesc.Count = 1u;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    /* Block-compressed textures cannot be render targets. */
    if (!((format >= DXGI_FORMAT_BC1_TYPELESS && format <= DXGI_FORMAT_BC5_SNORM) ||
          (format >= DXGI_FORMAT_BC6H_TYPELESS && format <= DXGI_FORMAT_BC7_UNORM_SRGB)))
        desc.BindFlags |= D3D11_BIND_RENDER_TARGET;
    desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED |
                     D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
    if (linear_primary) {
        TRITON_VK_SUBRESOURCE_LAYOUT layout;
        uint64_t measured_size = 0u;

        desc.MiscFlags |= TRITON_D3D11_MISC_LINEAR_EXPORT;
        memset(&layout, 0, sizeof(layout));
        hr = tritonOpenLocalAllocationTexture(pD, &desc,
                                              open_info->hAllocation,
                                              &r->pResource);
        if (FAILED(hr) || r->pResource == NULL ||
            !tritonMeasureTextureObject(pD,
                (ID3D11Texture2D *)r->pResource, &measured_size, &layout) ||
            layout.offset != 0u || layout.rowPitch != primary_row ||
            layout.size < primary_used || measured_size < primary_used ||
            layout.size > measured_size || private_data->size < measured_size) {
            tritonFdLog("open-linear-primary layout refused: hr=0x%08lx %ux%u "
                        "want_row=%llu got_row=%llu off=%llu lsz=%llu msz=%llu psz=%llu",
                        (unsigned long)hr, (unsigned)width, (unsigned)height,
                        (unsigned long long)primary_row,
                        (unsigned long long)layout.rowPitch,
                        (unsigned long long)layout.offset,
                        (unsigned long long)layout.size,
                        (unsigned long long)measured_size,
                        (unsigned long long)private_data->size);
            if (r->pResource != NULL) {
                ID3D11Resource_Release(r->pResource);
                r->pResource = NULL;
            }
            tritonSetError(pD, FAILED(hr) ? hr : DXGI_ERROR_UNSUPPORTED);
            return;
        }
        r->PresentAllocationSize = (SIZE_T)private_data->size;
        r->ScanoutRowPitch = (SIZE_T)primary_row;
        r->IsLinearScanout = TRUE;
        r->UsesCpuPresentCopy = FALSE;
    } else {
    /*
     * In runtime-device mode Honeykrisp submits through this exact D3D
     * runtime device's callbacks. The hAllocation supplied to OpenResource is
     * therefore already in the only device-handle domain that can use it, and
     * the tagged borrowed-allocation import is the zero-copy path.
     *
     * Do not try the old NT-share route first in that mode. Its Vulkan winsys
     * uses a bridge sentinel instead of a D3DKMT hDevice; leaving the raw
     * D3DKMTOpenResourceFromNtHandle thunk installed and passing that sentinel
     * produced STATUS_INVALID_PARAMETER for every LogonUI/taskbar/app surface,
     * then poisoned DWM's user-mode device. There is no kernel open callback
     * in D3DDDI_DEVICECALLBACKS to translate that operation, and no open is
     * needed: the runtime has already opened this allocation for this device.
     *
     * The NT resource share remains the correct first choice only in legacy
     * mode, where Honeykrisp owns a genuinely separate D3DKMT device. Both
     * modes retain the other route as a fail-closed fallback, followed by the
     * legacy metadata path strictly last.
     */
    tritonBuildSharedMetadata(&desc, &metadata);
    if (tritonBridgeRuntimeDeviceRequested()) {
        hr = tritonOpenLocalAllocationTexture(pD, &desc,
                                              open_info->hAllocation,
                                              &r->pResource);
        TR_LOG("external: open via runtime allocation=%u hr=0x%08lx",
               (unsigned)open_info->hAllocation, (unsigned long)hr);
        if (FAILED(hr) || r->pResource == NULL) {
            r->pResource = NULL;
            hr = tritonOpenNtShareTexture(pD, &desc,
                                          pArgs->hKMResource.handle,
                                          &r->pResource);
            TR_LOG("external: fallback NT share resource=%u hr=0x%08lx",
                   (unsigned)pArgs->hKMResource.handle, (unsigned long)hr);
        }
    } else {
        hr = tritonOpenNtShareTexture(pD, &desc,
                                      pArgs->hKMResource.handle,
                                      &r->pResource);
        TR_LOG("external: open via NT share resource=%u hr=0x%08lx",
               (unsigned)pArgs->hKMResource.handle, (unsigned long)hr);
        if (FAILED(hr) || r->pResource == NULL) {
            r->pResource = NULL;
            hr = tritonOpenLocalAllocationTexture(pD, &desc,
                                                  open_info->hAllocation,
                                                  &r->pResource);
            TR_LOG("external: fallback local allocation=%u hr=0x%08lx",
                   (unsigned)open_info->hAllocation, (unsigned long)hr);
        }
    }
    if (FAILED(hr) || r->pResource == NULL) {
        r->pResource = NULL;
        if (!tritonShareKmObject(pArgs->hKMResource.handle, &shared_handle)) {
            tritonSetError(pD, HRESULT_FROM_WIN32(GetLastError()));
            return;
        }
        hr = tritonOpenAliasedTexture(pD, shared_handle, &metadata,
                                      &r->pResource);
        CloseHandle(shared_handle);
    }
    if (FAILED(hr) || r->pResource == NULL) {
        r->pResource = NULL;
        tritonSetError(pD, FAILED(hr) ? hr : E_FAIL);
        return;
    }
    }

    r->hRTResource = hRTResource;
    r->Format = format;
    r->Width = width;
    r->Height = height;
    r->Depth = 1u;
    r->MipLevels = 1u;
    r->ArraySize = 1u;
    r->BindFlags = D3D10_DDI_BIND_SHADER_RESOURCE;
    if (desc.BindFlags & D3D11_BIND_RENDER_TARGET)
        r->BindFlags |= D3D10_DDI_BIND_RENDER_TARGET | D3D10_DDI_BIND_PRESENT;
    r->SampleDesc.Count = 1u;
    r->Usage = D3D10_DDI_USAGE_DEFAULT;
    r->IsPresentable = (r->BindFlags & D3D10_DDI_BIND_PRESENT) != 0u;
    r->IsShared = TRUE;
    r->OwnsKmResource = FALSE;
    r->hKMResource = pArgs->hKMResource.handle;
    r->hKMAllocation = open_info->hAllocation;
    tritonResourceHoldDevice(pD, r);
    TR_LOG("OpenResource: aliased resource=%u allocation=%u %ux%u fmt=%u",
           (unsigned)r->hKMResource, (unsigned)r->hKMAllocation,
           (unsigned)width,
           (unsigned)height, (unsigned)format);
}

void APIENTRY
tritonResourceMap(D3D10DDI_HDEVICE hDevice, D3D10DDI_HRESOURCE hResource,
                  UINT subresource, D3D10_DDI_MAP map, UINT flags,
                  D3D10DDI_MAPPED_SUBRESOURCE *mapped)
{
    TRITON_DDI_GUARD(hDevice.pDrvPrivate, return);
    TRITON_DDI_PROGRESS();
    PTRITON_DEVICE pD = (PTRITON_DEVICE)hDevice.pDrvPrivate;
    PTRITON_RESOURCE r = (PTRITON_RESOURCE)hResource.pDrvPrivate;
    FD_COUNT(FD_C_MAP0 + ((unsigned)map & 7u));
    if (r != NULL && (r->CreatedAsPrimary || r->IsShared))
        FD_FIRST_DETAIL("map: first map of a primary/shared resource %u %ux%u "
                        "p%u s%u type=%u flags=0x%x", FD_RID(r), (unsigned)map,
                        flags);
    D3D11_MAPPED_SUBRESOURCE m = {0};
    HRESULT hr;
    UINT mapFlags = (flags & D3D10_DDI_MAP_FLAG_DONOTWAIT) ?
                    D3D11_MAP_FLAG_DO_NOT_WAIT : 0;
    if (mapped != NULL)
        memset(mapped, 0, sizeof(*mapped));
    if (pD == NULL || r == NULL || r->pResource == NULL || mapped == NULL)
        return;
    if (tritonCheckDeviceRemoved(pD))
        return;
    /* Publish pending G13 copies before DXVK enters its blocking map
     * path. Explicit Flush waits for submission in this runtime. Map
     * still owns completion and nonblocking probes must never flush. */
    if (pD->GpuGeneration == 13u && mapFlags == 0u &&
        r->Usage == D3D10_DDI_USAGE_STAGING &&
        (map == D3D10_DDI_MAP_READ || map == D3D10_DDI_MAP_READWRITE)) {
        ID3D11DeviceContext1_Flush(pD->pCtx1);
        if (tritonCheckDeviceRemoved(pD))
            return;
    }
    hr = ID3D11DeviceContext1_Map(pD->pCtx1, r->pResource, subresource,
                                  (D3D11_MAP)map, mapFlags, &m);
    if (FAILED(hr)) {
        if (!tritonCheckDeviceRemoved(pD))
            tritonSetError(pD, hr == DXGI_ERROR_WAS_STILL_DRAWING ?
                           DXGI_DDI_ERR_WASSTILLDRAWING : hr);
        return;
    }
    if (tritonCheckDeviceRemoved(pD)) {
        ID3D11DeviceContext1_Unmap(pD->pCtx1, r->pResource, subresource);
        return;
    }
    mapped->pData = m.pData;
    mapped->RowPitch = m.RowPitch;
    mapped->DepthPitch = m.DepthPitch;
}

void APIENTRY
tritonResourceUnmap(D3D10DDI_HDEVICE hDevice, D3D10DDI_HRESOURCE hResource,
                    UINT subresource)
{
    TRITON_DDI_GUARD(hDevice.pDrvPrivate, return);
    TRITON_DDI_PROGRESS();
    PTRITON_DEVICE pD = (PTRITON_DEVICE)hDevice.pDrvPrivate;
    PTRITON_RESOURCE r = (PTRITON_RESOURCE)hResource.pDrvPrivate;
    if (pD != NULL && r != NULL && r->pResource != NULL)
        ID3D11DeviceContext1_Unmap(pD->pCtx1, r->pResource, subresource);
}

BOOL APIENTRY
tritonResourceIsStagingBusy(D3D10DDI_HDEVICE hDevice,
                            D3D10DDI_HRESOURCE hResource)
{
    TRITON_DDI_GUARD(hDevice.pDrvPrivate, return 0);
    TRITON_DDI_PROGRESS();
    PTRITON_DEVICE pD = (PTRITON_DEVICE)hDevice.pDrvPrivate;
    PTRITON_RESOURCE r = (PTRITON_RESOURCE)hResource.pDrvPrivate;
    D3D11_MAPPED_SUBRESOURCE mapped = {0};
    D3D11_MAP map;
    HRESULT hr;
    if (pD == NULL || r == NULL || r->pResource == NULL)
        return TRUE;
    if (r->MapFlags & D3D10_DDI_CPU_ACCESS_READ)
        map = D3D11_MAP_READ;
    else if (r->MapFlags & D3D10_DDI_CPU_ACCESS_WRITE)
        map = D3D11_MAP_WRITE;
    else
        return TRUE;
    if (pD->GpuGeneration == 13u && tritonCheckDeviceRemoved(pD))
        return FALSE;
    hr = ID3D11DeviceContext1_Map(pD->pCtx1, r->pResource, 0, map,
                                  D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped);
    if (SUCCEEDED(hr))
        ID3D11DeviceContext1_Unmap(pD->pCtx1, r->pResource, 0);
    /* Report removal even when DXVK keeps returning STILL_DRAWING.
     * No work on a lost device can become ready by polling again. */
    if ((pD->GpuGeneration == 13u ||
         (FAILED(hr) && hr != DXGI_ERROR_WAS_STILL_DRAWING)) &&
        tritonCheckDeviceRemoved(pD))
        return FALSE;
    return FAILED(hr);
}

void APIENTRY
tritonResourceUpdateSubresourceUP(D3D10DDI_HDEVICE hDevice,
    D3D10DDI_HRESOURCE hResource, UINT subresource, const D3D10_DDI_BOX *box,
    const VOID *source, UINT rowPitch, UINT depthPitch)
{
    TRITON_DDI_GUARD(hDevice.pDrvPrivate, return);
    TRITON_DDI_PROGRESS();
    PTRITON_DEVICE pD = (PTRITON_DEVICE)hDevice.pDrvPrivate;
    PTRITON_RESOURCE r = (PTRITON_RESOURCE)hResource.pDrvPrivate;
    if (pD != NULL && r != NULL && r->pResource != NULL)
        ID3D11DeviceContext1_UpdateSubresource(pD->pCtx1, r->pResource,
            subresource, (const D3D11_BOX *)box, source, rowPitch, depthPitch);
}

void APIENTRY
tritonResourceUpdateSubresourceUP_11_1(D3D10DDI_HDEVICE hDevice,
    D3D10DDI_HRESOURCE hResource, UINT subresource, const D3D10_DDI_BOX *box,
    const VOID *source, UINT rowPitch, UINT depthPitch, UINT flags)
{
    TRITON_DDI_GUARD(hDevice.pDrvPrivate, return);
    TRITON_DDI_PROGRESS();
    PTRITON_DEVICE pD = (PTRITON_DEVICE)hDevice.pDrvPrivate;
    PTRITON_RESOURCE r = (PTRITON_RESOURCE)hResource.pDrvPrivate;
    if (pD != NULL && r != NULL && r->pResource != NULL)
        ID3D11DeviceContext1_UpdateSubresource1(pD->pCtx1, r->pResource,
            subresource, (const D3D11_BOX *)box, source, rowPitch, depthPitch,
            flags);
}

void APIENTRY
tritonResourceCopy(D3D10DDI_HDEVICE hDevice, D3D10DDI_HRESOURCE hDst,
                   D3D10DDI_HRESOURCE hSrc)
{
    TRITON_DDI_GUARD(hDevice.pDrvPrivate, return);
    TRITON_DDI_PROGRESS();
    PTRITON_DEVICE pD = (PTRITON_DEVICE)hDevice.pDrvPrivate;
    PTRITON_RESOURCE dst = (PTRITON_RESOURCE)hDst.pDrvPrivate;
    PTRITON_RESOURCE src = (PTRITON_RESOURCE)hSrc.pDrvPrivate;
    FD_COUNT(FD_C_COPY);
    FD_FIRST_DETAIL("copy: first CopyResource dst=%u %ux%u p%u s%u src=%u %ux%u "
                    "p%u s%u", FD_RID(dst), FD_RID(src));
    if (pD != NULL && dst != NULL && src != NULL &&
        dst->pResource != NULL && src->pResource != NULL)
        ID3D11DeviceContext1_CopyResource(pD->pCtx1, dst->pResource, src->pResource);
}

void APIENTRY
tritonResourceCopyRegion(D3D10DDI_HDEVICE hDevice,
    D3D10DDI_HRESOURCE hDst, UINT dstSubresource, UINT x, UINT y, UINT z,
    D3D10DDI_HRESOURCE hSrc, UINT srcSubresource, const D3D10_DDI_BOX *box)
{
    TRITON_DDI_GUARD(hDevice.pDrvPrivate, return);
    TRITON_DDI_PROGRESS();
    PTRITON_DEVICE pD = (PTRITON_DEVICE)hDevice.pDrvPrivate;
    PTRITON_RESOURCE dst = (PTRITON_RESOURCE)hDst.pDrvPrivate;
    PTRITON_RESOURCE src = (PTRITON_RESOURCE)hSrc.pDrvPrivate;
    FD_COUNT(FD_C_COPY_REGION);
    FD_FIRST_DETAIL("copy: first CopySubresourceRegion dst=%u %ux%u p%u s%u src=%u %ux%u "
                    "p%u s%u", FD_RID(dst), FD_RID(src));
    if (pD != NULL && dst != NULL && src != NULL &&
        dst->pResource != NULL && src->pResource != NULL)
        ID3D11DeviceContext1_CopySubresourceRegion(pD->pCtx1, dst->pResource,
            dstSubresource, x, y, z, src->pResource, srcSubresource,
            (const D3D11_BOX *)box);
}

void APIENTRY
tritonResourceCopyRegion_11_1(D3D10DDI_HDEVICE hDevice,
    D3D10DDI_HRESOURCE hDst, UINT dstSubresource, UINT x, UINT y, UINT z,
    D3D10DDI_HRESOURCE hSrc, UINT srcSubresource, const D3D10_DDI_BOX *box,
    UINT flags)
{
    TRITON_DDI_GUARD(hDevice.pDrvPrivate, return);
    TRITON_DDI_PROGRESS();
    PTRITON_DEVICE pD = (PTRITON_DEVICE)hDevice.pDrvPrivate;
    PTRITON_RESOURCE dst = (PTRITON_RESOURCE)hDst.pDrvPrivate;
    PTRITON_RESOURCE src = (PTRITON_RESOURCE)hSrc.pDrvPrivate;
    FD_COUNT(FD_C_COPY_REGION);
    FD_FIRST_DETAIL("copy: first CopySubresourceRegion1 dst=%u %ux%u p%u s%u src=%u %ux%u "
                    "p%u s%u", FD_RID(dst), FD_RID(src));
    if (pD != NULL && dst != NULL && src != NULL &&
        dst->pResource != NULL && src->pResource != NULL)
        ID3D11DeviceContext1_CopySubresourceRegion1(pD->pCtx1, dst->pResource,
            dstSubresource, x, y, z, src->pResource, srcSubresource,
            (const D3D11_BOX *)box, flags);
}

void APIENTRY
tritonResourceResolveSubresource(D3D10DDI_HDEVICE hDevice,
    D3D10DDI_HRESOURCE hDst, UINT dstSubresource, D3D10DDI_HRESOURCE hSrc,
    UINT srcSubresource, DXGI_FORMAT format)
{
    TRITON_DDI_GUARD(hDevice.pDrvPrivate, return);
    TRITON_DDI_PROGRESS();
    PTRITON_DEVICE pD = (PTRITON_DEVICE)hDevice.pDrvPrivate;
    PTRITON_RESOURCE dst = (PTRITON_RESOURCE)hDst.pDrvPrivate;
    PTRITON_RESOURCE src = (PTRITON_RESOURCE)hSrc.pDrvPrivate;
    FD_COUNT(FD_C_RESOLVE);
    FD_FIRST_DETAIL("copy: first ResolveSubresource dst=%u %ux%u p%u s%u src=%u %ux%u "
                    "p%u s%u", FD_RID(dst), FD_RID(src));
    if (pD != NULL && dst != NULL && src != NULL &&
        dst->pResource != NULL && src->pResource != NULL)
        ID3D11DeviceContext1_ResolveSubresource(pD->pCtx1, dst->pResource,
            dstSubresource, src->pResource, srcSubresource, format);
}

void APIENTRY
tritonResourceReadAfterWriteHazard(D3D10DDI_HDEVICE hDevice,
                                  D3D10DDI_HRESOURCE hResource)
{
    TRITON_DDI_GUARD(hDevice.pDrvPrivate, return);
    TRITON_DDI_PROGRESS();
    (void)hDevice; (void)hResource;
}

void APIENTRY
tritonShaderResourceViewReadAfterWriteHazard(D3D10DDI_HDEVICE hDevice,
    D3D10DDI_HSHADERRESOURCEVIEW hView, D3D10DDI_HRESOURCE hResource)
{
    TRITON_DDI_GUARD(hDevice.pDrvPrivate, return);
    TRITON_DDI_PROGRESS();
    (void)hDevice; (void)hView; (void)hResource;
}

static BOOL
tritonFillConstantBuffers(UINT start, UINT count,
                          const D3D10DDI_HRESOURCE *handles,
                          ID3D11Buffer **out)
{
    if (start > D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT ||
        count > D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - start)
        return FALSE;
    for (UINT i = 0; i < count; ++i) {
        PTRITON_RESOURCE r = handles ? (PTRITON_RESOURCE)handles[i].pDrvPrivate : NULL;
        out[i] = r ? (ID3D11Buffer *)r->pResource : NULL;
    }
    return TRUE;
}

#define TRITON_CB10(stage, method) \
void APIENTRY tritonCs_ ## stage ## _Set10(D3D10DDI_HDEVICE hDevice, UINT start, \
    UINT count, const D3D10DDI_HRESOURCE *handles) \
{ \
    TRITON_DDI_GUARD(hDevice.pDrvPrivate, return); \
    TRITON_DDI_PROGRESS(); \
    PTRITON_DEVICE pD = (PTRITON_DEVICE)hDevice.pDrvPrivate; \
    ID3D11Buffer *buffers[D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT] = {0}; \
    if (pD == NULL || !tritonFillConstantBuffers(start, count, handles, buffers)) { \
        tritonSetError(pD, E_INVALIDARG); return; \
    } \
    ID3D11DeviceContext1_ ## method(pD->pCtx1, start, count, buffers); \
}

TRITON_CB10(VS, VSSetConstantBuffers)
TRITON_CB10(PS, PSSetConstantBuffers)
TRITON_CB10(GS, GSSetConstantBuffers)
TRITON_CB10(HS, HSSetConstantBuffers)
TRITON_CB10(DS, DSSetConstantBuffers)
TRITON_CB10(CS, CSSetConstantBuffers)
#undef TRITON_CB10

#define TRITON_CB11(stage, method) \
void APIENTRY tritonCs_ ## stage ## _Set11_1(D3D10DDI_HDEVICE hDevice, UINT start, \
    UINT count, const D3D10DDI_HRESOURCE *handles, const UINT *first, \
    const UINT *numbers) \
{ \
    TRITON_DDI_GUARD(hDevice.pDrvPrivate, return); \
    TRITON_DDI_PROGRESS(); \
    PTRITON_DEVICE pD = (PTRITON_DEVICE)hDevice.pDrvPrivate; \
    ID3D11Buffer *buffers[D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT] = {0}; \
    if (pD == NULL || !tritonFillConstantBuffers(start, count, handles, buffers)) { \
        tritonSetError(pD, E_INVALIDARG); return; \
    } \
    ID3D11DeviceContext1_ ## method(pD->pCtx1, start, count, buffers, first, numbers); \
}

TRITON_CB11(VS, VSSetConstantBuffers1)
TRITON_CB11(PS, PSSetConstantBuffers1)
TRITON_CB11(GS, GSSetConstantBuffers1)
TRITON_CB11(HS, HSSetConstantBuffers1)
TRITON_CB11(DS, DSSetConstantBuffers1)
TRITON_CB11(CS, CSSetConstantBuffers1)
#undef TRITON_CB11

void APIENTRY
tritonDefaultCbUpdateSubresourceUP(D3D10DDI_HDEVICE hDevice,
    D3D10DDI_HRESOURCE hResource, UINT subresource, const D3D10_DDI_BOX *box,
    const VOID *source, UINT rowPitch, UINT depthPitch)
{
    TRITON_DDI_GUARD(hDevice.pDrvPrivate, return);
    TRITON_DDI_PROGRESS();
    tritonResourceUpdateSubresourceUP(hDevice, hResource, subresource, box,
                                      source, rowPitch, depthPitch);
}

void APIENTRY
tritonDefaultCbUpdateSubresourceUP_11_1(D3D10DDI_HDEVICE hDevice,
    D3D10DDI_HRESOURCE hResource, UINT subresource, const D3D10_DDI_BOX *box,
    const VOID *source, UINT rowPitch, UINT depthPitch, UINT flags)
{
    TRITON_DDI_GUARD(hDevice.pDrvPrivate, return);
    TRITON_DDI_PROGRESS();
    tritonResourceUpdateSubresourceUP_11_1(hDevice, hResource, subresource, box,
                                           source, rowPitch, depthPitch, flags);
}

void APIENTRY
tritonUpdateTileMappings(D3D10DDI_HDEVICE hDevice, D3D10DDI_HRESOURCE hTiled,
    UINT regions, const D3DWDDM1_3DDI_TILED_RESOURCE_COORDINATE *coords,
    const D3DWDDM1_3DDI_TILE_REGION_SIZE *sizes, D3D10DDI_HRESOURCE hPool,
    UINT ranges, const UINT *rangeFlags, const UINT *starts,
    const UINT *counts, UINT flags)
{
    TRITON_DDI_GUARD(hDevice.pDrvPrivate, return);
    TRITON_DDI_PROGRESS();
    PTRITON_DEVICE pD = (PTRITON_DEVICE)hDevice.pDrvPrivate;
    PTRITON_RESOURCE tiled = (PTRITON_RESOURCE)hTiled.pDrvPrivate;
    PTRITON_RESOURCE pool = (PTRITON_RESOURCE)hPool.pDrvPrivate;
    HRESULT hr;
    if (pD == NULL || pD->pCtx2 == NULL || tiled == NULL || tiled->pResource == NULL)
        return;
    hr = ID3D11DeviceContext2_UpdateTileMappings(pD->pCtx2, tiled->pResource,
        regions, (const D3D11_TILED_RESOURCE_COORDINATE *)coords,
        (const D3D11_TILE_REGION_SIZE *)sizes,
        pool ? (ID3D11Buffer *)pool->pResource : NULL, ranges, rangeFlags,
        starts, counts, flags);
    if (FAILED(hr)) tritonSetError(pD, hr);
}

void APIENTRY
tritonCopyTileMappings(D3D10DDI_HDEVICE hDevice, D3D10DDI_HRESOURCE hDst,
    const D3DWDDM1_3DDI_TILED_RESOURCE_COORDINATE *dstCoord,
    D3D10DDI_HRESOURCE hSrc,
    const D3DWDDM1_3DDI_TILED_RESOURCE_COORDINATE *srcCoord,
    const D3DWDDM1_3DDI_TILE_REGION_SIZE *size, UINT flags)
{
    TRITON_DDI_GUARD(hDevice.pDrvPrivate, return);
    TRITON_DDI_PROGRESS();
    PTRITON_DEVICE pD = (PTRITON_DEVICE)hDevice.pDrvPrivate;
    PTRITON_RESOURCE dst = (PTRITON_RESOURCE)hDst.pDrvPrivate;
    PTRITON_RESOURCE src = (PTRITON_RESOURCE)hSrc.pDrvPrivate;
    HRESULT hr;
    if (pD == NULL || pD->pCtx2 == NULL || dst == NULL || src == NULL ||
        dst->pResource == NULL || src->pResource == NULL) return;
    hr = ID3D11DeviceContext2_CopyTileMappings(pD->pCtx2, dst->pResource,
        (const D3D11_TILED_RESOURCE_COORDINATE *)dstCoord, src->pResource,
        (const D3D11_TILED_RESOURCE_COORDINATE *)srcCoord,
        (const D3D11_TILE_REGION_SIZE *)size, flags);
    if (FAILED(hr)) tritonSetError(pD, hr);
}

void APIENTRY
tritonCopyTiles(D3D10DDI_HDEVICE hDevice, D3D10DDI_HRESOURCE hTiled,
    const D3DWDDM1_3DDI_TILED_RESOURCE_COORDINATE *coord,
    const D3DWDDM1_3DDI_TILE_REGION_SIZE *size, D3D10DDI_HRESOURCE hBuffer,
    UINT64 offset, UINT flags)
{
    TRITON_DDI_GUARD(hDevice.pDrvPrivate, return);
    TRITON_DDI_PROGRESS();
    PTRITON_DEVICE pD = (PTRITON_DEVICE)hDevice.pDrvPrivate;
    PTRITON_RESOURCE tiled = (PTRITON_RESOURCE)hTiled.pDrvPrivate;
    PTRITON_RESOURCE buffer = (PTRITON_RESOURCE)hBuffer.pDrvPrivate;
    if (pD != NULL && pD->pCtx2 != NULL && tiled != NULL && buffer != NULL &&
        tiled->pResource != NULL && buffer->pResource != NULL)
        ID3D11DeviceContext2_CopyTiles(pD->pCtx2, tiled->pResource,
            (const D3D11_TILED_RESOURCE_COORDINATE *)coord,
            (const D3D11_TILE_REGION_SIZE *)size,
            (ID3D11Buffer *)buffer->pResource, offset, flags);
}

void APIENTRY
tritonUpdateTiles(D3D10DDI_HDEVICE hDevice, D3D10DDI_HRESOURCE hTiled,
    const D3DWDDM1_3DDI_TILED_RESOURCE_COORDINATE *coord,
    const D3DWDDM1_3DDI_TILE_REGION_SIZE *size, const VOID *source, UINT flags)
{
    TRITON_DDI_GUARD(hDevice.pDrvPrivate, return);
    TRITON_DDI_PROGRESS();
    PTRITON_DEVICE pD = (PTRITON_DEVICE)hDevice.pDrvPrivate;
    PTRITON_RESOURCE tiled = (PTRITON_RESOURCE)hTiled.pDrvPrivate;
    if (pD != NULL && pD->pCtx2 != NULL && tiled != NULL && tiled->pResource != NULL)
        ID3D11DeviceContext2_UpdateTiles(pD->pCtx2, tiled->pResource,
            (const D3D11_TILED_RESOURCE_COORDINATE *)coord,
            (const D3D11_TILE_REGION_SIZE *)size, source, flags);
}

static ID3D11DeviceChild *
tritonHandleToChild(D3D11DDI_HANDLETYPE type, VOID *handle)
{
    if (handle == NULL) return NULL;
    switch (type) {
    case D3D10DDI_HT_RESOURCE:
        return (ID3D11DeviceChild *)((PTRITON_RESOURCE)handle)->pResource;
    case D3D10DDI_HT_SHADERRESOURCEVIEW:
        return (ID3D11DeviceChild *)((PTRITON_SRVIEW)handle)->pSRV;
    case D3D10DDI_HT_RENDERTARGETVIEW:
        return (ID3D11DeviceChild *)((PTRITON_RTVIEW)handle)->pRTV;
    case D3D10DDI_HT_DEPTHSTENCILVIEW:
        return (ID3D11DeviceChild *)((PTRITON_DSVIEW)handle)->pDSV;
    case D3D11DDI_HT_UNORDEREDACCESSVIEW:
        return (ID3D11DeviceChild *)((PTRITON_UAVIEW)handle)->pUAV;
    default:
        return NULL;
    }
}

void APIENTRY
tritonTiledResourceBarrier(D3D10DDI_HDEVICE hDevice,
    D3D11DDI_HANDLETYPE beforeType, VOID *before,
    D3D11DDI_HANDLETYPE afterType, VOID *after)
{
    TRITON_DDI_GUARD(hDevice.pDrvPrivate, return);
    TRITON_DDI_PROGRESS();
    PTRITON_DEVICE pD = (PTRITON_DEVICE)hDevice.pDrvPrivate;
    if (pD != NULL && pD->pCtx2 != NULL)
        ID3D11DeviceContext2_TiledResourceBarrier(pD->pCtx2,
            tritonHandleToChild(beforeType, before),
            tritonHandleToChild(afterType, after));
}

void APIENTRY
tritonGetMipPacking(D3D10DDI_HDEVICE hDevice, D3D10DDI_HRESOURCE hResource,
                    UINT *packed, UINT *tiles)
{
    TRITON_DDI_GUARD(hDevice.pDrvPrivate, return);
    PTRITON_DEVICE pD = (PTRITON_DEVICE)hDevice.pDrvPrivate;
    PTRITON_RESOURCE r = (PTRITON_RESOURCE)hResource.pDrvPrivate;
    D3D11_PACKED_MIP_DESC desc = {0};
    UINT count = 0;
    if (packed) *packed = 0;
    if (tiles) *tiles = 0;
    if (pD == NULL || pD->pDev2 == NULL || r == NULL || r->pResource == NULL)
        return;
    ID3D11Device2_GetResourceTiling(pD->pDev2, r->pResource, NULL, &desc,
                                    NULL, &count, 0, NULL);
    if (packed) *packed = desc.NumPackedMips;
    if (tiles) *tiles = desc.NumTilesForPackedMips;
}

void APIENTRY
tritonResizeTilePool(D3D10DDI_HDEVICE hDevice, D3D10DDI_HRESOURCE hResource,
                     UINT64 size)
{
    TRITON_DDI_GUARD(hDevice.pDrvPrivate, return);
    TRITON_DDI_PROGRESS();
    PTRITON_DEVICE pD = (PTRITON_DEVICE)hDevice.pDrvPrivate;
    PTRITON_RESOURCE r = (PTRITON_RESOURCE)hResource.pDrvPrivate;
    HRESULT hr;
    if (pD == NULL || pD->pCtx2 == NULL || r == NULL || r->pResource == NULL)
        return;
    hr = ID3D11DeviceContext2_ResizeTilePool(pD->pCtx2,
                                             (ID3D11Buffer *)r->pResource, size);
    if (FAILED(hr)) tritonSetError(pD, hr);
}

void APIENTRY
tritonGetResourceLayout(D3D10DDI_HDEVICE hDevice, D3D10DDI_HRESOURCE hResource,
    UINT count, D3DKMT_HANDLE *allocation, D3DWDDM2_0DDI_TEXTURE_LAYOUT *layout,
    UINT *transition, D3DWDDM2_0DDI_SUBRESOURCE_LAYOUT *subresources)
{
    TRITON_DDI_GUARD(hDevice.pDrvPrivate, return);
    (void)hDevice; (void)hResource;
    if (allocation) *allocation = 0;
    if (layout) *layout = D3DWDDM2_0DDI_TL_UNDEFINED;
    if (transition) *transition = 0;
    if (subresources) memset(subresources, 0, count * sizeof(*subresources));
}

void APIENTRY tritonSetHardwareProtection(D3D10DDI_HDEVICE d, D3D10DDI_HRESOURCE r, BOOL f)
{
    TRITON_DDI_GUARD(d.pDrvPrivate, return);
    TRITON_DDI_PROGRESS(); (void)d; (void)r; (void)f; }
void APIENTRY tritonSetHardwareProtectionState(D3D10DDI_HDEVICE d, BOOL f)
{
    TRITON_DDI_GUARD(d.pDrvPrivate, return);
    TRITON_DDI_PROGRESS(); (void)d; (void)f; }
void APIENTRY tritonAcquireResource(D3D10DDI_HDEVICE d, D3D10DDI_HRESOURCE r, HANDLE h)
{
    TRITON_DDI_GUARD(d.pDrvPrivate, return);
    TRITON_DDI_PROGRESS(); (void)d; (void)r; (void)h; }
void APIENTRY tritonReleaseResource(D3D10DDI_HDEVICE d, D3D10DDI_HRESOURCE r, HANDLE h)
{
    TRITON_DDI_GUARD(d.pDrvPrivate, return);
    TRITON_DDI_PROGRESS(); (void)d; (void)r; (void)h; }

/* First-draw call map: the first 32 resource creations and the first 16
 * opens of this process, one line each, after the DDI has run. */
void APIENTRY
tritonCreateResource(D3D10DDI_HDEVICE hDevice,
                     const D3D11DDIARG_CREATERESOURCE *pArgs,
                     D3D10DDI_HRESOURCE hResource,
                     D3D10DDI_HRTRESOURCE hRTResource)
{
    static LONG count;
    const TRITON_RESOURCE *r = (const TRITON_RESOURCE *)hResource.pDrvPrivate;
    const D3D10DDI_MIPINFO *mip;
    const DXGI_DDI_PRIMARY_DESC *primary;
    LONG n;

    tritonCreateResourceNow(hDevice, pArgs, hResource, hRTResource);
    n = InterlockedIncrement(&count);
    if (n > 32 || pArgs == NULL)
        return;
    mip = pArgs->pMipInfoList;
    primary = pArgs->pPrimaryDesc;
    tritonFdLog("resource %ld create %ux%u mips=%u array=%u fmt=%u bind=0x%x "
                "misc=0x%x usage=%u cpu=0x%x samples=%u primary=%u source=%u "
                "mode=%ux%u -> made=%u shared=%u allocation=%u",
                n, mip ? (unsigned)mip[0].TexelWidth : 0u,
                mip ? (unsigned)mip[0].TexelHeight : 0u,
                (unsigned)pArgs->MipLevels, (unsigned)pArgs->ArraySize,
                (unsigned)pArgs->Format, (unsigned)pArgs->BindFlags,
                (unsigned)pArgs->MiscFlags, (unsigned)pArgs->Usage,
                (unsigned)pArgs->MapFlags, (unsigned)pArgs->SampleDesc.Count,
                primary ? 1u : 0u,
                primary ? (unsigned)primary->VidPnSourceId : 0u,
                primary ? (unsigned)primary->ModeDesc.Width : 0u,
                primary ? (unsigned)primary->ModeDesc.Height : 0u,
                r && r->pResource ? 1u : 0u, r && r->IsShared ? 1u : 0u,
                r ? (unsigned)r->hKMAllocation : 0u);
}

void APIENTRY
tritonOpenResource(D3D10DDI_HDEVICE hDevice,
                   const D3D10DDIARG_OPENRESOURCE *pArgs,
                   D3D10DDI_HRESOURCE hResource,
                   D3D10DDI_HRTRESOURCE hRTResource)
{
    static LONG count;
    const TRITON_RESOURCE *r = (const TRITON_RESOURCE *)hResource.pDrvPrivate;
    LONG n;

    tritonOpenResourceNow(hDevice, pArgs, hResource, hRTResource);
    n = InterlockedIncrement(&count);
    if (n > 16 || pArgs == NULL)
        return;
    tritonFdLog("resource %ld open allocations=%u first=%u -> %ux%u fmt=%u "
                "bind=0x%x misc=0x%x made=%u shared=%u allocation=%u",
                n, (unsigned)pArgs->NumAllocations,
                pArgs->NumAllocations != 0u && pArgs->pOpenAllocationInfo != NULL
                    ? (unsigned)pArgs->pOpenAllocationInfo[0].hAllocation : 0u,
                r ? (unsigned)r->Width : 0u, r ? (unsigned)r->Height : 0u,
                r ? (unsigned)r->Format : 0u, r ? r->BindFlags : 0u,
                r ? r->MiscFlags : 0u, r && r->pResource ? 1u : 0u,
                r && r->IsShared ? 1u : 0u,
                r ? (unsigned)r->hKMAllocation : 0u);
}
