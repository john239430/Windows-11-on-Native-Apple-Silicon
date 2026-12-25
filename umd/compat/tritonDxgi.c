#ifndef AGX_GPU_DIAG
#define AGX_GPU_DIAG 0
#endif

/*
 * Copyright 2026 Turing Software LLC
 * Copyright 2026 Aurora Silicon contributors
 * SPDX-License-Identifier: MIT
 *
 * Aurora DXGI seam for the vendored Triton DDI bridge.  Derived from the
 * wiring in Triton's MIT tritonDxgi.c at the commit recorded in
 * vendor/triton/PROVENANCE.txt; virtio scanout and dmabuf assumptions are not
 * carried over.
 *
 * Presentation is armed only when a TRITON_RESOURCE has a D3DKMT allocation.
 * The preferred path aliases that allocation directly into Honeykrisp. If
 * dxgkrnl scopes it to the outer D3D runtime device, a bounded staging readback
 * copies the completed GPU pixels into its CPU-visible allocation before the
 * same pfnPresentCb submission, so the fallback never presents stale storage.
 */

#include <stdint.h>

#include "triton.h"
#include "tritonDxgi.h"
#include "tritonFirstDraw.h"
#include "agxw_contract.h"
#include "tritonPresent.h"
#include "triton_log.h"

/* Own the D3D11.3/11.4 interface identifiers locally. llvm-mingw declares
 * the SDK IID names as externs, which makes a compile-only seam audit depend
 * on dxguid even though QueryInterface only needs their immutable bytes. */
static const GUID TRITON_IID_ID3D11Device5 = {
    0x8ffde202, 0xa0e7, 0x45df,
    {0x9e, 0x01, 0xe8, 0x37, 0x80, 0x1b, 0x5e, 0xa0}
};
static const GUID TRITON_IID_ID3D11DeviceContext4 = {
    0x917600da, 0xf58c, 0x4c33,
    {0x98, 0xd8, 0x3e, 0x15, 0xb3, 0x90, 0xfa, 0x24}
};
static const GUID TRITON_IID_ID3D11Fence = {
    0xaffde9d1, 0x1df7, 0x4bb7,
    {0x8a, 0x34, 0x0f, 0x46, 0x25, 0x1d, 0xab, 0x80}
};

static BOOL
tritonPresentEnsureFenceLocked(PTRITON_DEVICE pD)
{
    ID3D11Device5 *device5 = NULL;
    ID3D11DeviceContext4 *context4 = NULL;
    ID3D11Fence *fence = NULL;
    HRESULT hr;

    if (pD->presentFenceReady)
        return TRUE;
    if (pD->presentFenceDisabled || pD->pDev1 == NULL || pD->pCtx1 == NULL)
        return FALSE;
    pD->presentFenceDisabled = TRUE;

    hr = ID3D11Device1_QueryInterface(
        pD->pDev1, &TRITON_IID_ID3D11Device5, (void **)&device5);
    if (FAILED(hr) || device5 == NULL)
        goto fail;
    hr = ID3D11DeviceContext1_QueryInterface(
        pD->pCtx1, &TRITON_IID_ID3D11DeviceContext4, (void **)&context4);
    if (FAILED(hr) || context4 == NULL)
        goto fail;
    hr = ID3D11Device5_CreateFence(
        /* DXVK's pinned native header incorrectly spells NONE as 1; the
         * Microsoft D3D11 ABI value is zero. Keep the wire value explicit so
         * this ordinary fence is never misclassified as an unsupported flag. */
        device5, 0u, (D3D11_FENCE_FLAG)0u,
        &TRITON_IID_ID3D11Fence, (void **)&fence);
    if (FAILED(hr) || fence == NULL)
        goto fail;

    ID3D11Device5_Release(device5);
    pD->pCtx4 = context4;
    pD->pPresentFence = fence;
    pD->presentFenceValue = 0u;
    pD->presentFenceDisabled = FALSE;
    pD->presentFenceReady = TRUE;
    TR_LOG("present-fence: completion gate ready");
    return TRUE;

fail:
    if (fence != NULL)
        ID3D11Fence_Release(fence);
    if (context4 != NULL)
        ID3D11DeviceContext4_Release(context4);
    if (device5 != NULL)
        ID3D11Device5_Release(device5);
    TR_LOG("present-fence: unavailable hr=0x%08lx", (unsigned long)hr);
    return FALSE;
}

static HANDLE
tritonPresentTakeEventLocked(PTRITON_DEVICE pD)
{
    for (UINT i = 0u; i < pD->presentEventPoolCount; ++i) {
        HANDLE event = pD->presentEventPool[i];
        if (!pD->presentEventPoolArmed[i] ||
            WaitForSingleObject(event, 0u) == WAIT_OBJECT_0) {
            UINT last = --pD->presentEventPoolCount;
            pD->presentEventPool[i] = pD->presentEventPool[last];
            pD->presentEventPoolArmed[i] =
                pD->presentEventPoolArmed[last];
            return event;
        }
    }
    /* Count checked-out events too: nested calls must not exceed retained
     * ownership capacity and strand an armed handle on return. */
    if (pD->presentEventCount >= TRITON_PRESENT_EVENT_POOL) {
        SetLastError(ERROR_NOT_ENOUGH_MEMORY);
        return NULL;
    }
    HANDLE event = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (event) ++pD->presentEventCount;
    return event;
}

static void
tritonPresentReturnEventLocked(PTRITON_DEVICE pD, HANDLE event, BOOL armed)
{
    if (event == NULL)
        return;
    if (pD->presentEventPoolCount < TRITON_PRESENT_EVENT_POOL) {
        const UINT index = pD->presentEventPoolCount++;
        pD->presentEventPool[index] = event;
        pD->presentEventPoolArmed[index] = armed;
    } else if (!armed) {
        CloseHandle(event);
        --pD->presentEventCount;
    } else {
        /* Unreachable when total ownership is bounded before checkout. */
        TR_LOG("present-fence: invalid armed overflow; preserving owner");
        for (;;) Sleep(1000);
    }
}

static HRESULT
tritonPresentPublishDirect(PTRITON_DEVICE pD)
{
    UINT64 value;
    HRESULT hr;

    if (pD == NULL || pD->pCtx1 == NULL || !pD->presentLockInit)
        return DXGI_ERROR_UNSUPPORTED;

    EnterCriticalSection(&pD->presentLock);
    if (!tritonPresentEnsureFenceLocked(pD)) {
        LeaveCriticalSection(&pD->presentLock);
        return DXGI_ERROR_UNSUPPORTED;
    }

    value = ++pD->presentFenceValue;
    /* DXVK patch 0011 makes D3D11 Signal wait only until its command list has
     * crossed vkQueueSubmit2. This is not a GPU-completion wait: it merely
     * guarantees Honeykrisp/KMD submission validation has marked the exact
     * direct allocation gpu_dirty before PresentCb can reach dxgkrnl. KMD's
     * display worker then waits for real completion and wakes on gpu_dirty
     * clear, without blocking the compositor thread on rendering. */
    hr = ID3D11DeviceContext4_Signal(
        pD->pCtx4, pD->pPresentFence, value);
    if (FAILED(hr)) {
        TR_LOG("present-fence: direct publication failed hr=0x%08lx value=%llu",
               (unsigned long)hr, (unsigned long long)value);
    }
    LeaveCriticalSection(&pD->presentLock);
    return hr;
}

/* Flush alone does not establish completion for another owner. Older
 * nested devices may only implement the D3D11 event query interface. */
static HRESULT
tritonPresentWaitQuery(PTRITON_DEVICE pD)
{
    D3D11_QUERY_DESC desc = { D3D11_QUERY_EVENT, 0u };
    ID3D11Query *query = NULL;
    HRESULT hr;
    ULONGLONG deadline;

    if (pD->pDev1 == NULL)
        return DXGI_ERROR_UNSUPPORTED;
    hr = ID3D11Device1_CreateQuery(pD->pDev1, &desc, &query);
    if (FAILED(hr))
        return hr;
    ID3D11DeviceContext1_End(pD->pCtx1, (ID3D11Asynchronous *)query);
    ID3D11DeviceContext1_Flush(pD->pCtx1);
    deadline = GetTickCount64() + TRITON_PRESENT_DEADLINE_MS *
               (1u + TRITON_PRESENT_MAX_EXTENSIONS);
    for (;;) {
        hr = ID3D11DeviceContext1_GetData(pD->pCtx1,
            (ID3D11Asynchronous *)query, NULL, 0u, D3D11_ASYNC_GETDATA_DONOTFLUSH);
        if (SUCCEEDED(hr)) {
            HRESULT reason = ID3D11Device1_GetDeviceRemovedReason(pD->pDev1);
            if (FAILED(reason))
                hr = reason;
        }
        if (hr != S_FALSE)
            break;
        if (GetTickCount64() >= deadline) {
            hr = DXGI_ERROR_DEVICE_HUNG;
            break;
        }
        Sleep(1);
    }
    ID3D11Query_Release(query);
    return hr;
}

/* Wait for the producer on redirected surfaces and G13 primaries. */
static HRESULT
tritonPresentFlushAndWait(PTRITON_DEVICE pD)
{
    ID3D11Fence *fence = NULL;
    HANDLE event = NULL;
    UINT64 value, completed;
    BOOL armed = FALSE;
    HRESULT hr = S_OK;
    unsigned extensions = 0u;
    ULONGLONG deadline;

    if (pD == NULL || pD->pCtx1 == NULL || !pD->presentLockInit)
        return DXGI_ERROR_UNSUPPORTED;

    EnterCriticalSection(&pD->presentLock);
    if (pD->GpuGeneration == 13u && pD->pDev1 != NULL) {
        hr = ID3D11Device1_GetDeviceRemovedReason(pD->pDev1);
        if (FAILED(hr)) {
            LeaveCriticalSection(&pD->presentLock);
            return hr;
        }
    }
    if (!tritonPresentEnsureFenceLocked(pD)) {
        LeaveCriticalSection(&pD->presentLock);
        return pD->GpuGeneration == 13u ? tritonPresentWaitQuery(pD)
                                        : DXGI_ERROR_UNSUPPORTED;
    }

    value = ++pD->presentFenceValue;
    hr = ID3D11DeviceContext4_Signal(
        pD->pCtx4, pD->pPresentFence, value);
    if (FAILED(hr)) {
        TR_LOG("present-fence: redirected signal failed hr=0x%08lx value=%llu",
               (unsigned long)hr, (unsigned long long)value);
        LeaveCriticalSection(&pD->presentLock);
        return hr;
    }
    /* DXVK Signal already executes an explicit flush. A second flush
     * on every G13 present adds a redundant submission boundary. */
    if (pD->GpuGeneration != 13u)
        ID3D11DeviceContext1_Flush(pD->pCtx1);
    completed = ID3D11Fence_GetCompletedValue(pD->pPresentFence);
    if (completed >= value) {
        LeaveCriticalSection(&pD->presentLock);
        return completed == UINT64_MAX ? DXGI_ERROR_DEVICE_REMOVED : S_OK;
    }

    event = tritonPresentTakeEventLocked(pD);
    if (event == NULL) {
        LeaveCriticalSection(&pD->presentLock);
        return HRESULT_FROM_WIN32(GetLastError());
    }
    while (WaitForSingleObject(event, 0u) == WAIT_OBJECT_0)
        ;
    hr = ID3D11Fence_SetEventOnCompletion(pD->pPresentFence, value, event);
    if (FAILED(hr)) {
        tritonPresentReturnEventLocked(pD, event, FALSE);
        LeaveCriticalSection(&pD->presentLock);
        return hr;
    }
    armed = TRUE;
    fence = pD->pPresentFence;
    ID3D11Fence_AddRef(fence);
    LeaveCriticalSection(&pD->presentLock);

    deadline = GetTickCount64() + TRITON_PRESENT_DEADLINE_MS;
    while (ID3D11Fence_GetCompletedValue(fence) < value) {
        ULONGLONG now = GetTickCount64();
        DWORD wait_result;

        if (now >= deadline) {
            if (extensions < TRITON_PRESENT_MAX_EXTENSIONS &&
                ID3D11Device1_GetDeviceRemovedReason(pD->pDev1) == S_OK) {
                ++extensions;
                deadline = now + TRITON_PRESENT_DEADLINE_MS;
                continue;
            }
            hr = DXGI_ERROR_DEVICE_HUNG;
            break;
        }
        /* A delayed event must not park the compositor for an entire
         * second after the fence has retired. Recheck the actual value
         * without rearming the same event or extending the deadline. */
        DWORD slice = (DWORD)(deadline - now);
        if (pD->GpuGeneration == 13u && slice > 1u)
            slice = 1u;
        wait_result = WaitForSingleObject(event, slice);
        if (wait_result == WAIT_TIMEOUT) {
            /* A reset can leave the event unsignalled. Stop waiting as
             * soon as the nested device reports removal. */
            if (pD->GpuGeneration == 13u) {
                HRESULT reason = ID3D11Device1_GetDeviceRemovedReason(pD->pDev1);
                if (FAILED(reason)) {
                    hr = reason;
                    break;
                }
            }
            continue;
        }
        if (wait_result != WAIT_OBJECT_0) {
            hr = HRESULT_FROM_WIN32(GetLastError());
            break;
        }
        armed = FALSE;
        if (ID3D11Fence_GetCompletedValue(fence) >= value)
            break;

        EnterCriticalSection(&pD->presentLock);
        hr = ID3D11Fence_SetEventOnCompletion(fence, value, event);
        LeaveCriticalSection(&pD->presentLock);
        if (FAILED(hr))
            break;
        armed = TRUE;
    }

    completed = ID3D11Fence_GetCompletedValue(fence);
    if (completed == UINT64_MAX)
        hr = DXGI_ERROR_DEVICE_REMOVED;
    else if (SUCCEEDED(hr) && completed < value)
        hr = DXGI_ERROR_DEVICE_HUNG;
    EnterCriticalSection(&pD->presentLock);
    tritonPresentReturnEventLocked(pD, event, armed);
    LeaveCriticalSection(&pD->presentLock);
#if AGX_GPU_DIAG >= 2
    if (FAILED(hr)) {
        HRESULT removed = ID3D11Device1_GetDeviceRemovedReason(pD->pDev1);

        TR_LOG("present-fence: redirected surface blocked hr=0x%08lx value=%llu "
               "completed=%llu removed=0x%08lx",
               (unsigned long)hr, (unsigned long long)value,
               (unsigned long long)completed, (unsigned long)removed);
    }
#endif
    ID3D11Fence_Release(fence);
    return hr;
}

HRESULT
tritonDeviceFlushAndWait(PTRITON_DEVICE pD)
{
    return tritonPresentFlushAndWait(pD);
}

static HRESULT
tritonCopyPresentToRuntimeAllocation(PTRITON_DEVICE pD,
                                     PTRITON_RESOURCE src)
{
    D3D11_MAPPED_SUBRESOURCE mapped;
    D3DDDICB_LOCK2 lock;
    D3DDDICB_UNLOCK2 unlock;
    SIZE_T row_bytes;
    SIZE_T copy_bytes;
    HRESULT hr;
    BOOL mapped_ok = FALSE;
    BOOL locked = FALSE;

    if (pD == NULL || src == NULL)
        return E_INVALIDARG;
    if (!src->UsesCpuPresentCopy)
        return S_OK;
    if (pD->pCtx1 == NULL || src->pResource == NULL ||
        src->pPresentStaging == NULL || src->hKMAllocation == 0u ||
        pD->KTCallbacks.pfnLock2Cb == NULL ||
        pD->KTCallbacks.pfnUnlock2Cb == NULL ||
        src->Width == 0u || src->Height == 0u ||
        src->Width > (UINT_MAX / 4u))
        return DXGI_ERROR_UNSUPPORTED;
    switch (src->Format) {
    case DXGI_FORMAT_B8G8R8X8_UNORM:
    case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        break;
    default:
        return DXGI_ERROR_UNSUPPORTED;
    }
    row_bytes = (SIZE_T)src->Width * 4u;
    if ((SIZE_T)src->Height > SIZE_MAX / row_bytes)
        return E_INVALIDARG;
    copy_bytes = row_bytes * (SIZE_T)src->Height;
    if (copy_bytes > src->PresentAllocationSize)
        return E_INVALIDARG;

    memset(&mapped, 0, sizeof(mapped));
    memset(&lock, 0, sizeof(lock));
    memset(&unlock, 0, sizeof(unlock));
    if (pD->presentLockInit)
        EnterCriticalSection(&pD->presentLock);
    TR_LOG("present: CPU shadow copy begin allocation=%u", 
           (unsigned)src->hKMAllocation);
    ID3D11DeviceContext1_CopyResource(
        pD->pCtx1, (ID3D11Resource *)src->pPresentStaging, src->pResource);
    if (pD->GpuGeneration == 13u) {
        ID3D11DeviceContext1_Flush(pD->pCtx1);
        hr = ID3D11Device1_GetDeviceRemovedReason(pD->pDev1);
        if (FAILED(hr))
            goto done;
    }
    TR_LOG("present: CPU shadow map begin allocation=%u",
           (unsigned)src->hKMAllocation);
    hr = ID3D11DeviceContext1_Map(
        pD->pCtx1, (ID3D11Resource *)src->pPresentStaging, 0u,
        D3D11_MAP_READ, 0u, &mapped);
    TR_LOG("present: CPU shadow map end allocation=%u hr=0x%08lx",
           (unsigned)src->hKMAllocation, (unsigned long)hr);
    if (FAILED(hr))
        goto done;
    mapped_ok = TRUE;
    /* A reset during blocking Map can leave an apparently valid zeroed
     * staging resource. Never publish those bytes to the framebuffer. */
    if (pD->GpuGeneration == 13u) {
        hr = ID3D11Device1_GetDeviceRemovedReason(pD->pDev1);
        if (FAILED(hr))
            goto done;
    }
    if (mapped.pData == NULL || mapped.RowPitch < row_bytes) {
        hr = E_FAIL;
        goto done;
    }

    if (src->IsPresentable && pD->KTCallbacks.pfnEscapeCb != NULL &&
        pD->pAdapter != NULL && pD->pAdapter->hRTAdapter.handle != NULL) {
        struct {
            struct agxw_escape_header hdr;
            struct agxw_g13_present_fb fb;
        } blob;
        D3DDDICB_ESCAPE esc;
        HRESULT esc_hr;

        memset(&blob, 0, sizeof(blob));
        blob.hdr.magic = AGXW_ESCAPE_MAGIC;
        blob.hdr.version = AGXW_ESCAPE_VERSION;
        blob.hdr.op = AGXW_ESC_G13_PRESENT_FB;
        blob.hdr.payload_size = sizeof(blob.fb);
        blob.fb.user_va = (uint64_t)(uintptr_t)mapped.pData;
        blob.fb.width = src->Width;
        blob.fb.height = src->Height;
        blob.fb.row_pitch = mapped.RowPitch;
        blob.fb.allocation = (uint32_t)src->hKMAllocation;
        memset(&esc, 0, sizeof(esc));
        esc.hDevice = pD->hRTDevice.handle;
        esc.pPrivateDriverData = &blob;
        esc.PrivateDriverDataSize = sizeof(blob);
        esc_hr = pD->KTCallbacks.pfnEscapeCb(
            pD->pAdapter->hRTAdapter.handle, &esc);
        if (SUCCEEDED(esc_hr) && blob.hdr.status == 0) {
            hr = S_OK;
            goto done;
        }
    }

    lock.hAllocation = src->hKMAllocation;
    TR_LOG("present: Lock2 begin allocation=%u",
           (unsigned)src->hKMAllocation);
    hr = pD->KTCallbacks.pfnLock2Cb(pD->hRTDevice.handle, &lock);
    TR_LOG("present: Lock2 end allocation=%u hr=0x%08lx pData=%p",
           (unsigned)src->hKMAllocation, (unsigned long)hr, lock.pData);
    if (FAILED(hr))
        goto done;
    locked = TRUE;
    if (lock.pData == NULL) {
        hr = E_FAIL;
        goto done;
    }
    for (UINT y = 0u; y < src->Height; ++y) {
        memcpy((uint8_t *)lock.pData + (SIZE_T)y * row_bytes,
               (const uint8_t *)mapped.pData +
                   (SIZE_T)y * (SIZE_T)mapped.RowPitch,
               row_bytes);
    }
    hr = S_OK;
    #if AGX_GPU_DIAG >= 2
    {
        /*
         * Did the bytes actually land in the ALLOCATION?
         *
         * The kernel reads this same allocation as byte-zero -- through its
         * aperture/alias view, through the GPU page tables, and in the AGBP
         * backing DCP scans -- while this copy demonstrably has pixels to
         * write (the present probe reads px0=ffffffff off src->pResource).
         * Only two things can explain that: the write is not reaching the
         * allocation's real pages, or the kernel is reading a different
         * allocation.  Read straight back out of the mapping we just wrote and
         * log what is there; a non-zero readback here with zeros in the kernel
         * settles it as an identity problem, not a transfer problem.
         */
        static volatile LONG verified = 0;

        if (InterlockedIncrement(&verified) <= 4) {
            const uint8_t *check = (const uint8_t *)lock.pData;
            unsigned or0 = 0u;
            SIZE_T i;

            for (i = 0u; i < 256u && i < row_bytes; ++i)
                or0 |= check[i];
            TR_LOG("present: WRITEBACK allocation=%u first=%02x%02x%02x%02x "
                   "or=%02x rows=%u row_bytes=%llu",
                   (unsigned)src->hKMAllocation, check[0], check[1], check[2],
                   check[3], or0, (unsigned)src->Height,
                   (unsigned long long)row_bytes);
        }
    }
    #endif
    TR_LOG("present: CPU shadow copy end allocation=%u bytes=%llu",
           (unsigned)src->hKMAllocation,
           (unsigned long long)copy_bytes);

done:
    if (locked) {
        HRESULT unlock_hr;
        unlock.hAllocation = src->hKMAllocation;
        unlock_hr = pD->KTCallbacks.pfnUnlock2Cb(
            pD->hRTDevice.handle, &unlock);
        if (SUCCEEDED(hr) && FAILED(unlock_hr))
            hr = unlock_hr;
    }
    if (mapped_ok)
        ID3D11DeviceContext1_Unmap(
            pD->pCtx1, (ID3D11Resource *)src->pPresentStaging, 0u);
    if (pD->presentLockInit)
        LeaveCriticalSection(&pD->presentLock);
    if (FAILED(hr))
        TR_LOG("Present CPU copy failed allocation=%u hr=0x%08lx",
               (unsigned)src->hKMAllocation, (unsigned long)hr);
    return hr;
}

#if AGX_GPU_DIAG >= 2
/*
 * What is actually IN the surface we are about to present?
 *
 * The kernel reads every presented allocation as byte-zero -- through its own
 * aperture/alias view AND through the GPU's page tables -- while an ordinary
 * full-screen shared surface takes GPU writes pixel-exact (measured
 * 23,247/23,247).  Those two facts can only both hold if the resource userland
 * renders into and the allocation the kernel presents are not the same memory.
 *
 * Read the first pixels of src->pResource straight back through a staging copy
 * and log them beside the hKMAllocation this present hands to dxgkrnl.  Pixels
 * here plus zeros in the kernel localises the fault to the resource/allocation
 * binding; zeros here mean the compositor never rendered into this surface at
 * all.  Bounded to the first few presents so it cannot perturb steady state.
 */
static void tritonPresentProbeContent(PTRITON_DEVICE pD, PTRITON_RESOURCE src)
{
    static volatile LONG enabled = -1;
    static volatile LONG probes = 0;
    LONG probe_enabled = InterlockedCompareExchange(&enabled, -1, -1);
    D3D11_TEXTURE2D_DESC td;
    D3D11_MAPPED_SUBRESOURCE mapped;
    D3D11_BOX box;
    ID3D11Texture2D *staging = NULL;
    HRESULT hr;

    /* This probe inserts CopyResource + Flush + blocking Map into Present.
     * Compiling forensic logging must not silently change compositor
     * scheduling, so the expensive readback is a separate explicit opt-in.
     * Cache the process environment decision once; the normal hot path is one
     * atomic load and an immediate return. */
    if (probe_enabled < 0) {
        char value[2] = {0};

        probe_enabled =
            GetEnvironmentVariableA(
                "TRITON_PRESENT_CONTENT_PROBE", value,
                (DWORD)sizeof(value)) == 1u && value[0] == '1';
        (void)InterlockedCompareExchange(
            &enabled, probe_enabled, -1);
        probe_enabled = InterlockedCompareExchange(&enabled, -1, -1);
    }
    if (probe_enabled == 0)
        return;
    if (InterlockedIncrement(&probes) > 6)
        return;
    if (pD == NULL || pD->pDev1 == NULL || pD->pCtx1 == NULL ||
        src == NULL || src->pResource == NULL)
        return;
    memset(&td, 0, sizeof(td));
    td.Width = 4; td.Height = 1; td.MipLevels = 1; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_STAGING;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    hr = ID3D11Device1_CreateTexture2D(pD->pDev1, &td, NULL, &staging);
    if (FAILED(hr) || staging == NULL) {
        TR_LOG("present: SOURCE CONTENT probe staging hr=0x%08lx",
               (unsigned long)hr);
        return;
    }
    memset(&box, 0, sizeof(box));
    box.right = 4; box.bottom = 1; box.back = 1;
    ID3D11DeviceContext1_CopySubresourceRegion(
        pD->pCtx1, (ID3D11Resource *)staging, 0, 0, 0, 0,
        src->pResource, 0, &box);
    ID3D11DeviceContext1_Flush(pD->pCtx1);
    memset(&mapped, 0, sizeof(mapped));
    hr = ID3D11DeviceContext1_Map(
        pD->pCtx1, (ID3D11Resource *)staging, 0, D3D11_MAP_READ, 0, &mapped);
    if (SUCCEEDED(hr) && mapped.pData != NULL) {
        const unsigned char *px = (const unsigned char *)mapped.pData;

        TR_LOG("present: SOURCE CONTENT allocation=%u km=%u px0=%02x%02x%02x%02x "
               "px1=%02x%02x%02x%02x linear=%u resource_owner=%u cpucopy=%u %ux%u",
               (unsigned)src->hKMAllocation, (unsigned)src->hKMResource,
               px[0], px[1], px[2], px[3], px[4], px[5], px[6], px[7],
               src->IsLinearScanout ? 1u : 0u,
               src->DeallocateByRuntimeResource ? 1u : 0u,
               src->UsesCpuPresentCopy ? 1u : 0u,
               (unsigned)src->Width, (unsigned)src->Height);
        ID3D11DeviceContext1_Unmap(pD->pCtx1, (ID3D11Resource *)staging, 0);
    } else {
        TR_LOG("present: SOURCE CONTENT probe map hr=0x%08lx",
               (unsigned long)hr);
    }
    ID3D11Texture2D_Release(staging);
}
#endif

/* First-draw log: where a present left our code. FD_P_CALLBACK means the
 * runtime's present callback was called and hr is its result; every other
 * value is an early return of ours, before the kernel is asked. */
enum {
    FD_P_ARGS = 1,
    FD_P_NO_CONTEXT,
    FD_P_NO_CALLBACK,
    FD_P_NO_ALLOCATION,
    FD_P_CPU_COPY,
    FD_P_PUBLISH_DIRECT,
    FD_P_FLUSH_WAIT,
    FD_P_MPO_SOURCE,
    FD_P_LOOK_ONLY,
    FD_P_CALLBACK
};

static const char *const fd_p_names[] = {
    "?", "args", "no-kernel-context", "no-present-callback",
    "no-source-allocation", "cpu-copy", "publish-direct", "flush-wait",
    "mpo-source", "look-only", "callback"
};

/* Call map: a resource handle's allocation, size and primary flag. */
static PTRITON_RESOURCE
fd_res(UINT_PTR handle)
{
    return (PTRITON_RESOURCE)(uintptr_t)handle;
}
#define FD_RES(h)                                                          \
    (fd_res((UINT_PTR)(h)) ? (unsigned)fd_res((UINT_PTR)(h))->hKMAllocation \
                           : 0u),                                          \
    (fd_res((UINT_PTR)(h)) ? (unsigned)fd_res((UINT_PTR)(h))->Width : 0u),  \
    (fd_res((UINT_PTR)(h)) ? (unsigned)fd_res((UINT_PTR)(h))->Height : 0u), \
    (fd_res((UINT_PTR)(h)) && fd_res((UINT_PTR)(h))->CreatedAsPrimary ? 1u : 0u)

/* The first three presents of this process and the first failure of each
 * kind: entry, DXGI flags, source and destination, the source's creation
 * shape, and where it left our code. */
static void
tritonFdLogPresent(const char *entry, UINT flags, PTRITON_RESOURCE src,
                   PTRITON_RESOURCE dst, int stage, HRESULT hr)
{
    static LONG count, failed_kinds;
    LONG n = InterlockedIncrement(&count);
    BOOL first_kind = FALSE;

    if (stage < 0 || stage > FD_P_CALLBACK)
        stage = 0;
    if (FAILED(hr)) {
        LONG bit = 1L << stage;
        first_kind = (InterlockedOr(&failed_kinds, bit) & bit) == 0;
    }
    if (n > 3 && !first_kind)
        return;
    tritonFdLog("present %ld %s flags=0x%08x(blt=%u flip=%u) src=%u %ux%u "
                "fmt=%u bind=0x%x "
                "misc=0x%x primary=%u shared=%u presentable=%u cpucopy=%u "
                "direct=%u size=%llu dst=%u %ux%u %s=%s hr=0x%08lx",
                n, entry, flags, flags & 1u, (flags >> 1) & 1u,
                src ? (unsigned)src->hKMAllocation : 0u,
                src ? (unsigned)src->Width : 0u, src ? (unsigned)src->Height : 0u,
                src ? (unsigned)src->Format : 0u, src ? src->BindFlags : 0u,
                src ? src->MiscFlags : 0u,
                src && src->CreatedAsPrimary ? 1u : 0u,
                src && src->IsShared ? 1u : 0u,
                src && src->IsPresentable ? 1u : 0u,
                src && src->UsesCpuPresentCopy ? 1u : 0u,
                src && src->IsLinearScanout ? 1u : 0u,
                src ? (unsigned long long)src->PresentAllocationSize : 0ull,
                dst ? (unsigned)dst->hKMAllocation : 0u,
                dst ? (unsigned)dst->Width : 0u, dst ? (unsigned)dst->Height : 0u,
                stage == FD_P_CALLBACK ? "path" : "early", fd_p_names[stage],
                (unsigned long)hr);
}

static HRESULT
tritonSubmitPresentNow(PTRITON_DEVICE pD, PTRITON_RESOURCE src,
                       PTRITON_RESOURCE dst, void *context, int *stage)
{
    DXGIDDICB_PRESENT cb;
    HRESULT hr;

    *stage = FD_P_ARGS;
    if (pD == NULL || src == NULL)
        return E_INVALIDARG;
    /* LOOK ONLY (default; AgxwFirstDrawPresent != 'J13F'): refuse as boot
     * 166 did, before the present context, any copy, fence or flush wait,
     * and the runtime's callback. Only the logged identity query runs. */
    tritonFdSummaryAtPresent();
    if (!tritonFdPresentReal()) {
        tritonPresentLookIdentity(pD);
        *stage = FD_P_LOOK_ONLY;
        return DXGI_ERROR_UNSUPPORTED;
    }
    InterlockedIncrement(&pD->presentInFlight);
    if (pD->hKMContext == NULL)
        tritonPresentEnsureKernelContext(pD);
    if (pD->hKMContext == NULL || pD->pfnPresentCb == NULL ||
        src->hKMAllocation == 0) {
        *stage = pD->hKMContext == NULL ? FD_P_NO_CONTEXT :
                 pD->pfnPresentCb == NULL ? FD_P_NO_CALLBACK :
                 FD_P_NO_ALLOCATION;
        InterlockedDecrement(&pD->presentInFlight);
        TR_LOG("Present refused: no aliasing D3DKMT allocation");
        return DXGI_ERROR_UNSUPPORTED;
    }

#if AGX_GPU_DIAG >= 2
    tritonPresentProbeContent(pD, src);
#endif

    *stage = FD_P_CPU_COPY;
    hr = tritonCopyPresentToRuntimeAllocation(pD, src);
    if (FAILED(hr)) {
        InterlockedDecrement(&pD->presentInFlight);
        return hr;
    }
    /* G13 needs completion before handoff, including linear scanout. */
    if (src->IsLinearScanout && pD->GpuGeneration >= 15u) {
        *stage = FD_P_PUBLISH_DIRECT;
        hr = tritonPresentPublishDirect(pD);
    } else if (!src->UsesCpuPresentCopy) {
        *stage = FD_P_FLUSH_WAIT;
        hr = tritonPresentFlushAndWait(pD);
    }
    if (FAILED(hr)) {
        InterlockedDecrement(&pD->presentInFlight);
        return hr;
    }
    *stage = FD_P_CALLBACK;
    memset(&cb, 0, sizeof(cb));
    cb.hSrcAllocation = src->hKMAllocation;
    cb.hDstAllocation = dst ? dst->hKMAllocation : 0;
    cb.pDXGIContext = context;
    cb.hContext = pD->hKMContext;
    if (pD->presentLockInit)
        EnterCriticalSection(&pD->kmCtxLock);
    TR_LOG("present: PresentCb begin allocation=%u context=%p",
           (unsigned)src->hKMAllocation, pD->hKMContext);
    hr = pD->pfnPresentCb(pD->hRTDevice.handle, &cb);
    TR_LOG("present: PresentCb end allocation=%u hr=0x%08lx",
           (unsigned)src->hKMAllocation, (unsigned long)hr);
    if (pD->presentLockInit)
        LeaveCriticalSection(&pD->kmCtxLock);
    InterlockedDecrement(&pD->presentInFlight);
    return hr;
}

static HRESULT
tritonSubmitPresent(PTRITON_DEVICE pD, PTRITON_RESOURCE src,
                    PTRITON_RESOURCE dst, void *context, const char *entry,
                    UINT flags)
{
    int stage = 0;
    HRESULT hr = tritonSubmitPresentNow(pD, src, dst, context, &stage);

    tritonFdLogPresent(entry, flags, src, dst, stage, hr);
    return hr;
}

static HRESULT APIENTRY
tritonDxgiPresent(DXGI_DDI_ARG_PRESENT *args)
{
    TRITON_DDI_GUARD((args ? (const void *)(UINT_PTR)args->hDevice : NULL), return E_FAIL);
    TRITON_DDI_PROGRESS();
    FD_FIRST_CALL("call: Present");
    TR_LOG("DXGI DDI: tritonDxgiPresent entry");
    if (args == NULL)
        return E_INVALIDARG;
    return tritonSubmitPresent(
        (PTRITON_DEVICE)(uintptr_t)args->hDevice,
        (PTRITON_RESOURCE)(uintptr_t)args->hSurfaceToPresent,
        (PTRITON_RESOURCE)(uintptr_t)args->hDstResource,
        args->pDXGIContext, "Present", args->Flags.Value);
}

static HRESULT APIENTRY
tritonDxgiGetGammaCaps(DXGI_DDI_ARG_GET_GAMMA_CONTROL_CAPS *args)
{
    TRITON_DDI_GUARD((args ? (const void *)(UINT_PTR)args->hDevice : NULL), return E_FAIL);
    TRITON_DDI_PROGRESS();
    FD_FIRST_CALL("call: GetGammaCaps");
    TR_LOG("DXGI DDI: DxgiGetGammaCaps");
    DXGI_GAMMA_CONTROL_CAPABILITIES *caps;
    if (args == NULL || args->pGammaCapabilities == NULL)
        return E_INVALIDARG;
    caps = args->pGammaCapabilities;
    memset(caps, 0, sizeof(*caps));
    caps->MinConvertedValue = 0.0f;
    caps->MaxConvertedValue = 1.0f;
    return S_OK;
}

static HRESULT APIENTRY
tritonDxgiSetDisplayMode(DXGI_DDI_ARG_SETDISPLAYMODE *args)
{
    TRITON_DDI_GUARD((args ? (const void *)(UINT_PTR)args->hDevice : NULL), return E_FAIL);
    TRITON_DDI_PROGRESS();
    FD_FIRST_CALL("call: SetDisplayMode resource=%u %ux%u primary=%u subresource=%u", FD_RES(args ? args->hResource : 0), args ? (unsigned)args->SubResourceIndex : 0u);
    TR_LOG("DXGI DDI: DxgiSetDisplayMode resource=%p subresource=%u",
           args != NULL ? (void *)(uintptr_t)args->hResource : NULL,
           args != NULL ? (unsigned)args->SubResourceIndex : 0u);
    PTRITON_DEVICE pD;
    PTRITON_RESOURCE r;
    D3DDDICB_SETDISPLAYMODE cb = {0};
    HRESULT hr;
    static volatile LONG recorded;
    BOOL drain, trace;

    if (args == NULL)
        return E_INVALIDARG;
    pD = (PTRITON_DEVICE)(uintptr_t)args->hDevice;
    r = (PTRITON_RESOURCE)(uintptr_t)args->hResource;
    drain = tritonFdMapOn();
    trace = drain && InterlockedIncrement(&recorded) <= 16;
    drain = drain || (pD != NULL && pD->GpuGeneration == 13u);
    cb.hPrimaryAllocation = r != NULL ? r->hKMAllocation : 0;
    if (pD == NULL || cb.hPrimaryAllocation == 0 ||
        pD->KTCallbacks.pfnSetDisplayModeCb == NULL) {
        hr = DXGI_ERROR_UNSUPPORTED;
    } else {
        /* The outer mode transition can retire the old swap chain while its
         * initialization clears are still queued on the nested device. Drain
         * those commands before giving the runtime the new primary. */
        if (drain) {
            if (trace)
                tritonFdLog("mode-drain: begin allocation=%u", (unsigned)cb.hPrimaryAllocation);
            hr = tritonDeviceFlushAndWait(pD);
            if (trace)
                tritonFdLog("mode-drain: end allocation=%u hr=0x%08lx",
                            (unsigned)cb.hPrimaryAllocation, (unsigned long)hr);
            if (FAILED(hr))
                return hr;
        }
        TR_LOG("SetDisplayModeCb begin allocation=%u",
               (unsigned)cb.hPrimaryAllocation);
        hr = pD->KTCallbacks.pfnSetDisplayModeCb(pD->hRTDevice.handle, &cb);
        TR_LOG("SetDisplayModeCb end allocation=%u hr=0x%08lx",
               (unsigned)cb.hPrimaryAllocation, (unsigned long)hr);
    }
    if (trace)
        tritonFdLog("mode-result: allocation=%u hr=0x%08lx",
                    (unsigned)cb.hPrimaryAllocation, (unsigned long)hr);
    return hr;
}

static HRESULT APIENTRY
tritonDxgiSetResourcePriority(DXGI_DDI_ARG_SETRESOURCEPRIORITY *args)
{
    TRITON_DDI_GUARD((args ? (const void *)(UINT_PTR)args->hDevice : NULL), return E_FAIL);
    TRITON_DDI_PROGRESS();
    FD_FIRST_CALL("call: SetResourcePriority resource=%u %ux%u primary=%u priority=0x%x", FD_RES(args ? args->hResource : 0), args ? (unsigned)args->Priority : 0u);
    TR_LOG("DXGI DDI: DxgiSetResourcePriority");
    (void)args;
    return S_OK;
}

static HRESULT APIENTRY
tritonDxgiQueryResourceResidency(DXGI_DDI_ARG_QUERYRESOURCERESIDENCY *args)
{
    TRITON_DDI_GUARD((args ? (const void *)(UINT_PTR)args->hDevice : NULL), return E_FAIL);
    TRITON_DDI_PROGRESS();
    FD_FIRST_CALL("call: QueryResourceResidency resources=%llu", args ? (unsigned long long)args->Resources : 0ull);
    TR_LOG("DXGI DDI: DxgiQueryResourceResidency");
    if (args == NULL || args->pStatus == NULL)
        return E_INVALIDARG;
    for (SIZE_T i = 0; i < args->Resources; ++i)
        args->pStatus[i] = DXGI_DDI_RESIDENCY_FULLY_RESIDENT;
    return S_OK;
}

static HRESULT APIENTRY
tritonDxgiRotateResourceIdentities(
    DXGI_DDI_ARG_ROTATE_RESOURCE_IDENTITIES *args)
{
    TRITON_DDI_GUARD((args ? (const void *)(UINT_PTR)args->hDevice : NULL), return E_FAIL);
    TRITON_DDI_PROGRESS();
    FD_FIRST_CALL("call: RotateResourceIdentities resources=%u first=%u %ux%u primary=%u", args ? (unsigned)args->Resources : 0u, FD_RES(args && args->pResources != NULL && args->Resources != 0u ? args->pResources[0] : 0));
    TR_LOG("DXGI DDI: DxgiRotateResourceIdentities count=%u",
           args != NULL ? (unsigned)args->Resources : 0u);
    PTRITON_DEVICE pD;
    PTRITON_RESOURCE first;
    ID3D11Resource *resource;
    D3DKMT_HANDLE kmResource, allocation;
    D3D10DDI_HRTRESOURCE allocationRTResource;
    D3DKMT_HANDLE importAllocation, importResource;
    ID3D11Texture2D *presentStaging;
    SIZE_T presentAllocationSize;
    SIZE_T scanoutRowPitch;
    BOOL shared, presentable, ownsKmResource, holdsDeviceRef;
    BOOL usesCpuPresentCopy;
    BOOL linearScanout;
    BOOL deallocateByRuntimeResource;

    if (args == NULL)
        return E_INVALIDARG;
    pD = (PTRITON_DEVICE)(uintptr_t)args->hDevice;
    if (pD == NULL || args->Resources < 2 || args->pResources == NULL)
        return S_OK;
    for (UINT i = 0; i < args->Resources; ++i) {
        PTRITON_RESOURCE r = (PTRITON_RESOURCE)(uintptr_t)args->pResources[i];
        if (r == NULL || r->pResource == NULL)
            return E_INVALIDARG;
    }

    first = (PTRITON_RESOURCE)(uintptr_t)args->pResources[0];
    resource = first->pResource;
    kmResource = first->hKMResource;
    allocation = first->hKMAllocation;
    allocationRTResource = first->hAllocationRTResource;
    importAllocation = first->hImportAlloc;
    importResource = first->hImportResKmt;
    presentStaging = first->pPresentStaging;
    presentAllocationSize = first->PresentAllocationSize;
    scanoutRowPitch = first->ScanoutRowPitch;
    shared = first->IsShared;
    presentable = first->IsPresentable;
    ownsKmResource = first->OwnsKmResource;
    holdsDeviceRef = first->HoldsDeviceRef;
    usesCpuPresentCopy = first->UsesCpuPresentCopy;
    linearScanout = first->IsLinearScanout;
    deallocateByRuntimeResource = first->DeallocateByRuntimeResource;
    for (UINT i = 0; i + 1 < args->Resources; ++i) {
        PTRITON_RESOURCE a = (PTRITON_RESOURCE)(uintptr_t)args->pResources[i];
        PTRITON_RESOURCE b = (PTRITON_RESOURCE)(uintptr_t)args->pResources[i + 1];
        a->pResource = b->pResource;
        a->hKMResource = b->hKMResource;
        a->hKMAllocation = b->hKMAllocation;
        a->hAllocationRTResource = b->hAllocationRTResource;
        a->hImportAlloc = b->hImportAlloc;
        a->hImportResKmt = b->hImportResKmt;
        a->pPresentStaging = b->pPresentStaging;
        a->PresentAllocationSize = b->PresentAllocationSize;
        a->ScanoutRowPitch = b->ScanoutRowPitch;
        a->IsShared = b->IsShared;
        a->IsPresentable = b->IsPresentable;
        a->OwnsKmResource = b->OwnsKmResource;
        a->HoldsDeviceRef = b->HoldsDeviceRef;
        a->UsesCpuPresentCopy = b->UsesCpuPresentCopy;
        a->IsLinearScanout = b->IsLinearScanout;
        a->DeallocateByRuntimeResource =
            b->DeallocateByRuntimeResource;
    }
    {
        PTRITON_RESOURCE last =
            (PTRITON_RESOURCE)(uintptr_t)args->pResources[args->Resources - 1];
        last->pResource = resource;
        last->hKMResource = kmResource;
        last->hKMAllocation = allocation;
        last->hAllocationRTResource = allocationRTResource;
        last->hImportAlloc = importAllocation;
        last->hImportResKmt = importResource;
        last->pPresentStaging = presentStaging;
        last->PresentAllocationSize = presentAllocationSize;
        last->ScanoutRowPitch = scanoutRowPitch;
        last->IsShared = shared;
        last->IsPresentable = presentable;
        last->OwnsKmResource = ownsKmResource;
        last->HoldsDeviceRef = holdsDeviceRef;
        last->UsesCpuPresentCopy = usesCpuPresentCopy;
        last->IsLinearScanout = linearScanout;
        last->DeallocateByRuntimeResource =
            deallocateByRuntimeResource;
    }
    {
        HRESULT hr = tritonRotateResourceViews(
            pD, args->pResources, args->Resources);
        if (FAILED(hr)) {
            TR_LOG("RotateResourceIdentities: rotate views FAILED "
                   "resources=%u hr=0x%08lx", args->Resources,
                   (unsigned long)hr);
            return hr;
        }
    }
    TR_LOG("RotateResourceIdentities: ok resources=%u", args->Resources);
    return S_OK;
}

static HRESULT
tritonDxgiBltCommon(DXGI_DDI_HDEVICE hDevice,
                    DXGI_DDI_HRESOURCE hDst, UINT dstSubresource,
                    UINT dstLeft, UINT dstTop, UINT dstRight, UINT dstBottom,
                    DXGI_DDI_HRESOURCE hSrc, UINT srcSubresource,
                    UINT srcLeft, UINT srcTop, UINT srcRight, UINT srcBottom,
                    DXGI_DDI_ARG_BLT_FLAGS flags, DXGI_DDI_MODE_ROTATION rotate)
{
    PTRITON_DEVICE pD = (PTRITON_DEVICE)(uintptr_t)hDevice;
    PTRITON_RESOURCE dst = (PTRITON_RESOURCE)(uintptr_t)hDst;
    PTRITON_RESOURCE src = (PTRITON_RESOURCE)(uintptr_t)hSrc;
    D3D11_BOX box;

    if (pD == NULL || dst == NULL || src == NULL ||
        dst->pResource == NULL || src->pResource == NULL)
        return E_INVALIDARG;
    if (rotate != DXGI_DDI_MODE_ROTATION_IDENTITY || flags.Convert || flags.Stretch)
        return DXGI_ERROR_UNSUPPORTED;
    if (flags.Resolve) {
        ID3D11DeviceContext1_ResolveSubresource(pD->pCtx1, dst->pResource,
            dstSubresource, src->pResource, srcSubresource, dst->Format);
    } else {
        memset(&box, 0, sizeof(box));
        box.left = srcLeft;
        box.top = srcTop;
        box.front = 0;
        box.right = srcRight;
        box.bottom = srcBottom;
        box.back = 1;
        if (box.right <= box.left || box.bottom <= box.top)
            return E_INVALIDARG;
        if (dstRight <= dstLeft || dstBottom <= dstTop)
            return E_INVALIDARG;
        if (dstRight - dstLeft != box.right - box.left ||
            dstBottom - dstTop != box.bottom - box.top)
            return DXGI_ERROR_UNSUPPORTED;
        ID3D11DeviceContext1_CopySubresourceRegion(pD->pCtx1, dst->pResource,
            dstSubresource, dstLeft, dstTop, 0, src->pResource, srcSubresource,
            &box);
    }
    if (flags.Present) {
        if (dst->UsesCpuPresentCopy)
            return tritonCopyPresentToRuntimeAllocation(pD, dst);
        if (pD->GpuGeneration == 13u)
            return tritonPresentFlushAndWait(pD);
        ID3D11DeviceContext1_Flush(pD->pCtx1);
    }
    return S_OK;
}

static HRESULT APIENTRY
tritonDxgiBlt(DXGI_DDI_ARG_BLT *args)
{
    TRITON_DDI_GUARD((args ? (const void *)(UINT_PTR)args->hDevice : NULL), return E_FAIL);
    TRITON_DDI_PROGRESS();
    FD_FIRST_CALL("call: Blt src=%u %ux%u primary=%u dst=%u %ux%u primary=%u flags=0x%x rotate=%u", FD_RES(args ? args->hSrcResource : 0), FD_RES(args ? args->hDstResource : 0), args ? (unsigned)args->Flags.Value : 0u, args ? (unsigned)args->Rotate : 0u);
    TR_LOG("DXGI DDI: tritonDxgiBlt entry");
    PTRITON_RESOURCE src;
    if (args == NULL)
        return E_INVALIDARG;
    src = (PTRITON_RESOURCE)(uintptr_t)args->hSrcResource;
    if (src == NULL)
        return E_INVALIDARG;
    return tritonDxgiBltCommon(args->hDevice, args->hDstResource,
        args->DstSubresource, args->DstLeft, args->DstTop, args->DstRight,
        args->DstBottom, args->hSrcResource, args->SrcSubresource,
        0, 0, src->Width, src->Height, args->Flags, args->Rotate);
}

static HRESULT APIENTRY
tritonDxgiResolveSharedResource(DXGI_DDI_ARG_RESOLVESHAREDRESOURCE *args)
{
    TRITON_DDI_GUARD((args ? (const void *)(UINT_PTR)args->hDevice : NULL), return E_FAIL);
    TRITON_DDI_PROGRESS();
    FD_FIRST_CALL("call: ResolveSharedResource resource=%u %ux%u primary=%u", FD_RES(args ? args->hResource : 0));
    PTRITON_DEVICE pD;
    PTRITON_RESOURCE resource;

    if (args == NULL)
        return E_INVALIDARG;
    pD = (PTRITON_DEVICE)(uintptr_t)args->hDevice;
    resource = (PTRITON_RESOURCE)(uintptr_t)args->hResource;
    if (pD == NULL || pD->pCtx1 == NULL || resource == NULL ||
        resource->pResource == NULL)
        return E_INVALIDARG;

    /*
     * ResolveSharedResource is an ownership boundary, not an optional
     * format resolve. DXGI calls it when a keyed/shared surface changes
     * owner (and for GDI interop), and requires the UMD to publish any
     * partially generated commands that can modify that surface before the
     * next owner observes it. Wait for GPU completion here (falling back to
     * synchronous submission Flush if the monitored-fence path is unavailable)
     * so both GPU consumers (DWM) and CPU/GDI interop readers see final pixels.
     */
    {
        HRESULT hr = tritonPresentFlushAndWait(pD);
        if (hr == DXGI_ERROR_UNSUPPORTED && pD->GpuGeneration != 13u) {
            ID3D11DeviceContext1_Flush(pD->pCtx1);
            hr = S_OK;
        }
        if (FAILED(hr)) {
            TR_LOG("DXGI DDI: ResolveSharedResource flush FAILED resource=%p "
                   "allocation=%u hr=0x%08lx",
                   resource, (unsigned)resource->hKMAllocation,
                   (unsigned long)hr);
            return hr;
        }
    }
    TR_LOG("DXGI DDI: ResolveSharedResource resource=%p allocation=%u",
           resource, (unsigned)resource->hKMAllocation);
    return S_OK;
}

static HRESULT APIENTRY
tritonDxgiBlt1(DXGI_DDI_ARG_BLT1 *args)
{
    TRITON_DDI_GUARD((args ? (const void *)(UINT_PTR)args->hDevice : NULL), return E_FAIL);
    TRITON_DDI_PROGRESS();
    FD_FIRST_CALL("call: Blt1 src=%u %ux%u primary=%u dst=%u %ux%u primary=%u flags=0x%x rotate=%u", FD_RES(args ? args->hSrcResource : 0), FD_RES(args ? args->hDstResource : 0), args ? (unsigned)args->Flags.Value : 0u, args ? (unsigned)args->Rotate : 0u);
    TR_LOG("DXGI DDI: tritonDxgiBlt1 entry");
    if (args == NULL)
        return E_INVALIDARG;
    return tritonDxgiBltCommon(args->hDevice, args->hDstResource,
        args->DstSubresource, args->DstLeft, args->DstTop, args->DstRight,
        args->DstBottom, args->hSrcResource, args->SrcSubresource,
        args->SrcLeft, args->SrcTop, args->SrcRight, args->SrcBottom,
        args->Flags, args->Rotate);
}

static HRESULT APIENTRY
tritonDxgiOfferResources(DXGI_DDI_ARG_OFFERRESOURCES *args)
{
    TRITON_DDI_GUARD((args ? (const void *)(UINT_PTR)args->hDevice : NULL), return E_FAIL);
    TRITON_DDI_PROGRESS();
    FD_FIRST_CALL("call: OfferResources resources=%u priority=%u", args ? (unsigned)args->Resources : 0u, args ? (unsigned)args->Priority : 0u);
    TR_LOG("DXGI DDI: DxgiOfferResources");
    (void)args;
    return S_OK;
}

static HRESULT APIENTRY
tritonDxgiReclaimResources(DXGI_DDI_ARG_RECLAIMRESOURCES *args)
{
    TRITON_DDI_GUARD((args ? (const void *)(UINT_PTR)args->hDevice : NULL), return E_FAIL);
    TRITON_DDI_PROGRESS();
    FD_FIRST_CALL("call: ReclaimResources resources=%u", args ? (unsigned)args->Resources : 0u);
    TR_LOG("DXGI DDI: DxgiReclaimResources");
    if (args == NULL)
        return E_INVALIDARG;
    if (args->pDiscarded != NULL)
        for (UINT i = 0; i < args->Resources; ++i)
            args->pDiscarded[i] = FALSE;
    return S_OK;
}

static HRESULT APIENTRY
tritonDxgiPresent1(DXGI_DDI_ARG_PRESENT1 *args)
{
    TRITON_DDI_GUARD((args ? (const void *)(UINT_PTR)args->hDevice : NULL), return E_FAIL);
    TRITON_DDI_PROGRESS();
    FD_FIRST_CALL("call: Present1 surfaces=%u", args ? (unsigned)args->SurfacesToPresent : 0u);
    TR_LOG("DXGI DDI: tritonDxgiPresent1 entry");
    if (args == NULL || args->SurfacesToPresent == 0 ||
        args->phSurfacesToPresent == NULL)
        return E_INVALIDARG;
    return tritonSubmitPresent(
        (PTRITON_DEVICE)(uintptr_t)args->hDevice,
        (PTRITON_RESOURCE)(uintptr_t)args->phSurfacesToPresent[0].hSurface,
        (PTRITON_RESOURCE)(uintptr_t)args->hDstResource,
        args->pDXGIContext, "Present1", args->Flags.Value);
}

static HRESULT APIENTRY
tritonDxgiCheckPresentDurationSupport(
    DXGI_DDI_ARG_CHECKPRESENTDURATIONSUPPORT *args)
{
    TRITON_DDI_GUARD((args ? (const void *)(UINT_PTR)args->hDevice : NULL), return E_FAIL);
    TRITON_DDI_PROGRESS();
    FD_FIRST_CALL("call: CheckPresentDurationSupport desired=%u", args ? (unsigned)args->DesiredPresentDuration : 0u);
    TR_LOG("DXGI DDI: DxgiCheckPresentDurationSupport requested=%u",
           args != NULL ? (unsigned)args->DesiredPresentDuration : 0u);
    if (args == NULL)
        return E_INVALIDARG;
    args->ClosestSmallerDuration = 0;
    args->ClosestLargerDuration = 0;
    return S_OK;
}

static void
tritonFillDxgiBase(DXGI_DDI_BASE_FUNCTIONS *p)
{
    memset(p, 0, sizeof(*p));
    p->pfnPresent = tritonDxgiPresent;
    p->pfnGetGammaCaps = tritonDxgiGetGammaCaps;
    p->pfnSetDisplayMode = tritonDxgiSetDisplayMode;
    p->pfnSetResourcePriority = tritonDxgiSetResourcePriority;
    p->pfnQueryResourceResidency = tritonDxgiQueryResourceResidency;
    p->pfnRotateResourceIdentities = tritonDxgiRotateResourceIdentities;
    p->pfnBlt = tritonDxgiBlt;
}

static void
tritonFillDxgi11(DXGI1_1_DDI_BASE_FUNCTIONS *p)
{
    memset(p, 0, sizeof(*p));
    tritonFillDxgiBase((DXGI_DDI_BASE_FUNCTIONS *)p);
    p->pfnResolveSharedResource = tritonDxgiResolveSharedResource;
}

static void
tritonFillDxgi12(DXGI1_2_DDI_BASE_FUNCTIONS *p)
{
    memset(p, 0, sizeof(*p));
    tritonFillDxgi11((DXGI1_1_DDI_BASE_FUNCTIONS *)p);
    p->pfnBlt1 = tritonDxgiBlt1;
    p->pfnOfferResources = tritonDxgiOfferResources;
    p->pfnReclaimResources = tritonDxgiReclaimResources;
}

static void
tritonFillDxgi13(DXGI1_3_DDI_BASE_FUNCTIONS *p)
{
    memset(p, 0, sizeof(*p));
    p->pfnPresent = tritonDxgiPresent;
    p->pfnGetGammaCaps = tritonDxgiGetGammaCaps;
    p->pfnSetDisplayMode = tritonDxgiSetDisplayMode;
    p->pfnSetResourcePriority = tritonDxgiSetResourcePriority;
    p->pfnQueryResourceResidency = tritonDxgiQueryResourceResidency;
    p->pfnRotateResourceIdentities = tritonDxgiRotateResourceIdentities;
    p->pfnBlt = tritonDxgiBlt;
    p->pfnResolveSharedResource = tritonDxgiResolveSharedResource;
    p->pfnBlt1 = tritonDxgiBlt1;
    p->pfnOfferResources = tritonDxgiOfferResources;
    p->pfnReclaimResources = tritonDxgiReclaimResources;
    p->pfnPresent1 = tritonDxgiPresent1;
    p->pfnCheckPresentDurationSupport = tritonDxgiCheckPresentDurationSupport;
}


/* ---------- WDDM 2.0 DXGI entrypoints ----------
 *
 * DXGI1_4/1_5 are what the runtime installs at the WDDM2.x device interface.
 * They are NOT supersets of DXGI1_3 in layout: slot 10 becomes
 * pfnOfferResources1, and eight further entries follow.  Filling only the
 * DXGI1_3 table (all this driver used to do) left the runtime reading present
 * entrypoints from slots this driver never wrote, which is why DWM created
 * devices and resources on WDDM2.0 yet never issued a single present
 * (measured 0.1.374: devices=3 probes=41 SetMode=10 Present=0 Rotate=0). */

static HRESULT APIENTRY
tritonDxgiOfferResources1(DXGI_DDI_ARG_OFFERRESOURCES1 *args)
{
    TRITON_DDI_GUARD((args ? (const void *)(UINT_PTR)args->hDevice : NULL), return E_FAIL);
    TRITON_DDI_PROGRESS();
    FD_FIRST_CALL("call: OfferResources1 resources=%u priority=%u", args ? (unsigned)args->Resources : 0u, args ? (unsigned)args->Priority : 0u);
    TR_LOG("DXGI DDI: DxgiOfferResources1");
    /* Offer/reclaim is advisory: this driver never discards offered content,
     * so accepting is both legal and the cheapest correct answer. */
    (void)args;
    return S_OK;
}

static HRESULT APIENTRY
tritonDxgiReclaimResources1(DXGI_DDI_ARG_RECLAIMRESOURCES1 *args)
{
    TRITON_DDI_GUARD((args ? (const void *)(UINT_PTR)args->hDevice : NULL), return E_FAIL);
    TRITON_DDI_PROGRESS();
    FD_FIRST_CALL("call: ReclaimResources1 resources=%u", args ? (unsigned)args->Resources : 0u);
    TR_LOG("DXGI DDI: DxgiReclaimResources1");
    /* Nothing was discarded, so nothing needs re-creating.  When the runtime
     * supplies a results array it wants per-resource "was it discarded"; all
     * FALSE is the truthful answer here. */
    if (args != NULL && args->pResults != NULL) {
        UINT i;
        for (i = 0; i < args->Resources; ++i)
            args->pResults[i] = D3DDDI_RECLAIM_RESULT_OK;
    }
    return S_OK;
}

static HRESULT APIENTRY
tritonDxgiTrimResidencySet(DXGI_DDI_ARG_TRIMRESIDENCYSET *args)
{
    TRITON_DDI_GUARD((args ? (const void *)(UINT_PTR)args->hDevice : NULL), return E_FAIL);
    TRITON_DDI_PROGRESS();
    FD_FIRST_CALL("call: TrimResidencySet bytes=%llu", args ? (unsigned long long)args->NumBytesToTrim : 0ull);
    TR_LOG("DXGI DDI: DxgiTrimResidencySet");
    /* Residency trimming is a hint; this driver keeps its working set resident
     * through the bridge and has nothing to release on demand. */
    (void)args;
    return S_OK;
}

static HRESULT APIENTRY
tritonDxgiGetMultiplaneOverlayCaps(DXGI_DDI_ARG_GETMULTIPLANEOVERLAYCAPS *args)
{
    TRITON_DDI_GUARD((args ? (const void *)(UINT_PTR)args->hDevice : NULL), return E_FAIL);
    TRITON_DDI_PROGRESS();
    FD_FIRST_CALL("call: GetMultiplaneOverlayCaps source=%u", args ? (unsigned)args->VidPnSourceId : 0u);
    TR_LOG("DXGI DDI: DxgiGetMultiplaneOverlayCaps");
    if (args == NULL || args->VidPnSourceId != 0u)
        return E_INVALIDARG;
    memset(&args->MultiplaneOverlayCaps, 0,
           sizeof(args->MultiplaneOverlayCaps));
    args->MultiplaneOverlayCaps.MaxPlanes = 1u;
    args->MultiplaneOverlayCaps.NumCapabilityGroups = 1u;
    TR_LOG("MPO caps: source=%u max_planes=1 groups=1",
           (unsigned)args->VidPnSourceId);
    return S_OK;
}

static HRESULT APIENTRY
tritonDxgiGetMultiplaneOverlayGroupCaps(
    DXGI_DDI_ARG_GETMULTIPLANEOVERLAYGROUPCAPS *args)
{
    TRITON_DDI_GUARD((args ? (const void *)(UINT_PTR)args->hDevice : NULL), return E_FAIL);
    TRITON_DDI_PROGRESS();
    FD_FIRST_CALL("call: GetMultiplaneOverlayGroupCaps source=%u group=%u", args ? (unsigned)args->VidPnSourceId : 0u, args ? (unsigned)args->GroupIndex : 0u);
    TR_LOG("DXGI DDI: DxgiGetMultiplaneOverlayGroupCaps");
    if (args == NULL || args->VidPnSourceId != 0u ||
        args->GroupIndex != 0u)
        return E_INVALIDARG;
    memset(&args->MultiplaneOverlayGroupCaps, 0,
           sizeof(args->MultiplaneOverlayGroupCaps));
    args->MultiplaneOverlayGroupCaps.NumPlanes = 1u;
    args->MultiplaneOverlayGroupCaps.MaxStretchFactor = 1.0f;
    args->MultiplaneOverlayGroupCaps.MaxShrinkFactor = 1.0f;
    args->MultiplaneOverlayGroupCaps.OverlayCaps =
        DXGI_DDI_MULTIPLANE_OVERLAY_FEATURE_CAPS_RGB;
    TR_LOG("MPO group: source=%u group=0 planes=1 stretch=1 shrink=1 rgb=1",
           (unsigned)args->VidPnSourceId);
    return S_OK;
}

static HRESULT APIENTRY
tritonDxgiCheckMultiplaneOverlayColorSpaceSupport(
    DXGI_DDI_ARG_CHECKMULTIPLANEOVERLAYCOLORSPACESUPPORT *args)
{
    TRITON_DDI_GUARD((args ? (const void *)(UINT_PTR)args->hDevice : NULL), return E_FAIL);
    TRITON_DDI_PROGRESS();
    FD_FIRST_CALL("call: CheckMultiplaneOverlayColorSpaceSupport source=%u format=%u colorspace=%u", args ? (unsigned)args->VidPnSourceId : 0u, args ? (unsigned)args->Format : 0u, args ? (unsigned)args->ColorSpace : 0u);
    TR_LOG("DXGI DDI: DxgiCheckMultiplaneOverlayColorSpaceSupport");
    if (args == NULL || args->VidPnSourceId != 0u)
        return E_INVALIDARG;
    args->Supported =
        (args->Format == DXGI_FORMAT_B8G8R8A8_UNORM ||
         args->Format == DXGI_FORMAT_B8G8R8X8_UNORM ||
         args->Format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB) &&
        args->ColorSpace == D3DDDI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
    TR_LOG("MPO colorspace: source=%u format=%u colorspace=%u supported=%u",
           (unsigned)args->VidPnSourceId, (unsigned)args->Format,
           (unsigned)args->ColorSpace, args->Supported ? 1u : 0u);
    return S_OK;
}

static BOOL
tritonMpoRectMatchesResource(const RECT *rect, PTRITON_RESOURCE resource)
{
    return rect != NULL && resource != NULL && rect->left == 0 &&
        rect->top == 0 && rect->right == (LONG)resource->Width &&
        rect->bottom == (LONG)resource->Height &&
        rect->right > rect->left && rect->bottom > rect->top;
}

static HRESULT
tritonSubmitMpoNow(PTRITON_DEVICE pD, PTRITON_RESOURCE resource,
                   UINT subresource, BOOL enabled, void *context, int *stage)
{
    DXGIDDICB_PRESENT_MULTIPLANE_OVERLAY cb;
    HRESULT hr = S_OK;

    *stage = FD_P_ARGS;
    if (pD == NULL)
        return E_INVALIDARG;
    /* LOOK ONLY: as tritonSubmitPresentNow. */
    tritonFdSummaryAtPresent();
    if (!tritonFdPresentReal()) {
        tritonPresentLookIdentity(pD);
        *stage = FD_P_LOOK_ONLY;
        return DXGI_ERROR_UNSUPPORTED;
    }
    InterlockedIncrement(&pD->presentInFlight);
    if (pD->hKMContext == NULL)
        tritonPresentEnsureKernelContext(pD);
    if (pD->hKMContext == NULL || pD->pfnPresentMpoCb == NULL) {
        *stage = pD->hKMContext == NULL ? FD_P_NO_CONTEXT : FD_P_NO_CALLBACK;
        hr = DXGI_ERROR_UNSUPPORTED;
        goto Done;
    }
    if (enabled) {
        if (resource == NULL || !resource->IsLinearScanout ||
            resource->hKMAllocation == 0 || subresource != 0u) {
            *stage = FD_P_MPO_SOURCE;
            hr = E_INVALIDARG;
            goto Done;
        }
#if AGX_GPU_DIAG >= 2
        tritonPresentProbeContent(pD, resource);
#endif
        *stage = FD_P_CPU_COPY;
        hr = tritonCopyPresentToRuntimeAllocation(pD, resource);
        if (SUCCEEDED(hr)) {
            if (pD->GpuGeneration >= 15u) {
                *stage = FD_P_PUBLISH_DIRECT;
                hr = tritonPresentPublishDirect(pD);
            } else {
                *stage = FD_P_FLUSH_WAIT;
                hr = tritonPresentFlushAndWait(pD);
            }
        }
        if (FAILED(hr))
            goto Done;
    }
    *stage = FD_P_CALLBACK;
    memset(&cb, 0, sizeof(cb));
    cb.pDXGIContext = context;
    cb.hContext = pD->hKMContext;
    if (enabled) {
        cb.AllocationInfoCount = 1u;
        cb.AllocationInfo[0].PresentAllocation = resource->hKMAllocation;
        cb.AllocationInfo[0].SubResourceIndex = subresource;
    }
    if (pD->presentLockInit)
        EnterCriticalSection(&pD->kmCtxLock);
    TR_LOG("MPO: PresentCb begin enabled=%u allocation=%u context=%p",
           enabled ? 1u : 0u,
           enabled ? (unsigned)resource->hKMAllocation : 0u,
           pD->hKMContext);
    hr = pD->pfnPresentMpoCb(pD->hRTDevice.handle, &cb);
    TR_LOG("MPO: PresentCb end enabled=%u allocation=%u hr=0x%08lx",
           enabled ? 1u : 0u,
           enabled ? (unsigned)resource->hKMAllocation : 0u,
           (unsigned long)hr);
    if (pD->presentLockInit)
        LeaveCriticalSection(&pD->kmCtxLock);
Done:
    InterlockedDecrement(&pD->presentInFlight);
    return hr;
}

static HRESULT
tritonSubmitMpo(PTRITON_DEVICE pD, PTRITON_RESOURCE resource,
                UINT subresource, BOOL enabled, void *context)
{
    int stage = 0;
    HRESULT hr = tritonSubmitMpoNow(pD, resource, subresource, enabled,
                                    context, &stage);

    tritonFdLogPresent(enabled ? "PresentMpo" : "PresentMpo-off", 0u,
                       enabled ? resource : NULL, NULL, stage, hr);
    return hr;
}

static HRESULT APIENTRY
tritonDxgiPresentMultiplaneOverlay(DXGI_DDI_ARG_PRESENTMULTIPLANEOVERLAY *args)
{
    TRITON_DDI_GUARD((args ? (const void *)(UINT_PTR)args->hDevice : NULL), return E_FAIL);
    TRITON_DDI_PROGRESS();
    FD_FIRST_CALL("call: PresentMultiplaneOverlay");
    DXGI_DDI_PRESENT_MULTIPLANE_OVERLAY *plane;
    PTRITON_RESOURCE resource;

    TR_LOG("DXGI DDI: DxgiPresentMultiplaneOverlay");
    if (args == NULL || args->VidPnSourceId != 0u)
        return E_INVALIDARG;
    if (args->PresentPlaneCount == 0u)
        return tritonSubmitMpo(
            (PTRITON_DEVICE)(uintptr_t)args->hDevice,
            NULL, 0u, FALSE, args->pDXGIContext);
    if (args->PresentPlaneCount != 1u || args->pPresentPlanes == NULL)
        return E_INVALIDARG;
    plane = &args->pPresentPlanes[0];
    if (plane->LayerIndex != 0u)
        return E_INVALIDARG;
    if (!plane->Enabled)
        return tritonSubmitMpo(
            (PTRITON_DEVICE)(uintptr_t)args->hDevice,
            NULL, 0u, FALSE, args->pDXGIContext);
    resource = (PTRITON_RESOURCE)(uintptr_t)plane->hResource;
    if (resource == NULL || plane->PlaneAttributes.Flags != 0u ||
        plane->PlaneAttributes.Rotation != DXGI_DDI_MODE_ROTATION_IDENTITY ||
        plane->PlaneAttributes.Blend != DXGI_DDI_MULTIPLANE_OVERLAY_BLEND_OPAQUE ||
        plane->PlaneAttributes.VideoFrameFormat !=
            DXGI_DDI_MULIIPLANE_OVERLAY_VIDEO_FRAME_FORMAT_PROGRESSIVE ||
        plane->PlaneAttributes.YCbCrFlags != 0u ||
        plane->PlaneAttributes.StereoFormat !=
            DXGI_DDI_MULTIPLANE_OVERLAY_STEREO_FORMAT_MONO ||
        !tritonMpoRectMatchesResource(
            &plane->PlaneAttributes.SrcRect, resource) ||
        !tritonMpoRectMatchesResource(
            &plane->PlaneAttributes.DstRect, resource) ||
        !tritonMpoRectMatchesResource(
            &plane->PlaneAttributes.ClipRect, resource)) {
        return E_INVALIDARG;
    }
    return tritonSubmitMpo(
        (PTRITON_DEVICE)(uintptr_t)args->hDevice, resource,
        plane->SubResourceIndex, TRUE, args->pDXGIContext);
}

static HRESULT APIENTRY
tritonDxgiPresentMultiplaneOverlay1(
    DXGI_DDI_ARG_PRESENTMULTIPLANEOVERLAY1 *args)
{
    TRITON_DDI_GUARD((args ? (const void *)(UINT_PTR)args->hDevice : NULL), return E_FAIL);
    TRITON_DDI_PROGRESS();
    FD_FIRST_CALL("call: PresentMultiplaneOverlay1");
    DXGI_DDI_PRESENT_MULTIPLANE_OVERLAY1 *plane;
    PTRITON_RESOURCE resource;

    TR_LOG("DXGI DDI: DxgiPresentMultiplaneOverlay1");
    if (args == NULL || args->VidPnSourceId != 0u)
        return E_INVALIDARG;
    if (args->PresentPlaneCount == 0u)
        return tritonSubmitMpo(
            (PTRITON_DEVICE)(uintptr_t)args->hDevice,
            NULL, 0u, FALSE, args->pDXGIContext);
    if (args->PresentPlaneCount != 1u || args->pPresentPlanes == NULL)
        return E_INVALIDARG;
    plane = &args->pPresentPlanes[0];
    if (plane->LayerIndex != 0u)
        return E_INVALIDARG;
    if (!plane->Enabled)
        return tritonSubmitMpo(
            (PTRITON_DEVICE)(uintptr_t)args->hDevice,
            NULL, 0u, FALSE, args->pDXGIContext);
    resource = (PTRITON_RESOURCE)(uintptr_t)plane->hResource;
    if (resource == NULL || plane->PlaneAttributes.Flags != 0u ||
        plane->PlaneAttributes.Rotation != DXGI_DDI_MODE_ROTATION_IDENTITY ||
        plane->PlaneAttributes.Blend != DXGI_DDI_MULTIPLANE_OVERLAY_BLEND_OPAQUE ||
        plane->PlaneAttributes.VideoFrameFormat !=
            DXGI_DDI_MULIIPLANE_OVERLAY_VIDEO_FRAME_FORMAT_PROGRESSIVE ||
        plane->PlaneAttributes.ColorSpace !=
            D3DDDI_COLOR_SPACE_RGB_FULL_G22_NONE_P709 ||
        plane->PlaneAttributes.StereoFormat !=
            DXGI_DDI_MULTIPLANE_OVERLAY_STEREO_FORMAT_MONO ||
        !tritonMpoRectMatchesResource(
            &plane->PlaneAttributes.SrcRect, resource) ||
        !tritonMpoRectMatchesResource(
            &plane->PlaneAttributes.DstRect, resource) ||
        !tritonMpoRectMatchesResource(
            &plane->PlaneAttributes.ClipRect, resource)) {
        return E_INVALIDARG;
    }
    return tritonSubmitMpo(
        (PTRITON_DEVICE)(uintptr_t)args->hDevice, resource,
        plane->SubResourceIndex, TRUE, args->pDXGIContext);
}

static void
tritonFillDxgi14(DXGI1_4_DDI_BASE_FUNCTIONS *p)
{
    memset(p, 0, sizeof(*p));
    p->pfnPresent = tritonDxgiPresent;
    p->pfnGetGammaCaps = tritonDxgiGetGammaCaps;
    p->pfnSetDisplayMode = tritonDxgiSetDisplayMode;
    p->pfnSetResourcePriority = tritonDxgiSetResourcePriority;
    p->pfnQueryResourceResidency = tritonDxgiQueryResourceResidency;
    p->pfnRotateResourceIdentities = tritonDxgiRotateResourceIdentities;
    p->pfnBlt = tritonDxgiBlt;
    p->pfnResolveSharedResource = tritonDxgiResolveSharedResource;
    p->pfnBlt1 = tritonDxgiBlt1;
    p->pfnOfferResources = tritonDxgiOfferResources;
    p->pfnReclaimResources = tritonDxgiReclaimResources;
    p->pfnGetMultiplaneOverlayCaps = tritonDxgiGetMultiplaneOverlayCaps;
    p->pfnGetMultiplaneOverlayGroupCaps =
        tritonDxgiGetMultiplaneOverlayGroupCaps;
    p->pfnPresentMultiplaneOverlay = tritonDxgiPresentMultiplaneOverlay;
    p->pfnPresent1 = tritonDxgiPresent1;
    p->pfnCheckPresentDurationSupport = tritonDxgiCheckPresentDurationSupport;
    p->pfnTrimResidencySet = tritonDxgiTrimResidencySet;
    p->pfnCheckMultiplaneOverlayColorSpaceSupport =
        tritonDxgiCheckMultiplaneOverlayColorSpaceSupport;
    p->pfnPresentMultiplaneOverlay1 = tritonDxgiPresentMultiplaneOverlay1;
}

static void
tritonFillDxgi15(DXGI1_5_DDI_BASE_FUNCTIONS *p)
{
    memset(p, 0, sizeof(*p));
    p->pfnPresent = tritonDxgiPresent;
    p->pfnGetGammaCaps = tritonDxgiGetGammaCaps;
    p->pfnSetDisplayMode = tritonDxgiSetDisplayMode;
    p->pfnSetResourcePriority = tritonDxgiSetResourcePriority;
    p->pfnQueryResourceResidency = tritonDxgiQueryResourceResidency;
    p->pfnRotateResourceIdentities = tritonDxgiRotateResourceIdentities;
    p->pfnBlt = tritonDxgiBlt;
    p->pfnResolveSharedResource = tritonDxgiResolveSharedResource;
    p->pfnBlt1 = tritonDxgiBlt1;
    /* NOTE slot 10: DXGI1_5 takes OfferResources1, not OfferResources. */
    p->pfnOfferResources1 = tritonDxgiOfferResources1;
    p->pfnReclaimResources = tritonDxgiReclaimResources;
    p->pfnGetMultiplaneOverlayCaps = tritonDxgiGetMultiplaneOverlayCaps;
    p->pfnGetMultiplaneOverlayGroupCaps =
        tritonDxgiGetMultiplaneOverlayGroupCaps;
    p->pfnPresentMultiplaneOverlay = tritonDxgiPresentMultiplaneOverlay;
    p->pfnPresent1 = tritonDxgiPresent1;
    p->pfnCheckPresentDurationSupport = tritonDxgiCheckPresentDurationSupport;
    p->pfnTrimResidencySet = tritonDxgiTrimResidencySet;
    p->pfnCheckMultiplaneOverlayColorSpaceSupport =
        tritonDxgiCheckMultiplaneOverlayColorSpaceSupport;
    p->pfnPresentMultiplaneOverlay1 = tritonDxgiPresentMultiplaneOverlay1;
    p->pfnReclaimResources1 = tritonDxgiReclaimResources1;
}

void
tritonInstallDXGIFuncs(PTRITON_DEVICE pD,
                       const D3D10DDIARG_CREATEDEVICE *args)
{
    TR_LOG("DXGI install: args=%p base=%p iface=0x%08x ver=0x%08x",
           (void *)args,
           args ? (void *)args->DXGIBaseDDI.pDXGIDDIBaseFunctions : NULL,
           args ? args->Interface : 0u, args ? args->Version : 0u);
    if (args == NULL || args->DXGIBaseDDI.pDXGIDDIBaseFunctions == NULL)
        return;
    if (pD != NULL && args->DXGIBaseDDI.pDXGIBaseCallbacks != NULL) {
        pD->pfnPresentCb = args->DXGIBaseDDI.pDXGIBaseCallbacks->pfnPresentCb;
        pD->pfnPresentMpoCb =
            args->DXGIBaseDDI.pDXGIBaseCallbacks
                ->pfnPresentMultiplaneOverlayCb;
    }

    if (IS_DXGI1_5_BASE_FUNCTIONS(args->Interface, args->Version)) {
        TR_LOG("DXGI table: 1_5 (iface=0x%08x ver=0x%08x)",
               args->Interface, args->Version);
        tritonFillDxgi15(args->DXGIBaseDDI.pDXGIDDIBaseFunctions6);
    } else if (IS_DXGI1_4_BASE_FUNCTIONS(args->Interface, args->Version)) {
        TR_LOG("DXGI table: 1_4 (iface=0x%08x ver=0x%08x)",
               args->Interface, args->Version);
        tritonFillDxgi14(args->DXGIBaseDDI.pDXGIDDIBaseFunctions5);
    } else if (IS_DXGI1_3_BASE_FUNCTIONS(args->Interface, args->Version)) {
        TR_LOG("DXGI table: 1_3 (iface=0x%08x ver=0x%08x)",
               args->Interface, args->Version);
        tritonFillDxgi13(args->DXGIBaseDDI.pDXGIDDIBaseFunctions4);
    }
    else if (IS_DXGI1_2_BASE_FUNCTIONS(args->Interface, args->Version))
        tritonFillDxgi12(args->DXGIBaseDDI.pDXGIDDIBaseFunctions3);
    else if (IS_DXGI1_1_BASE_FUNCTIONS(args->Interface, args->Version))
        tritonFillDxgi11(args->DXGIBaseDDI.pDXGIDDIBaseFunctions2);
    else
        tritonFillDxgiBase(args->DXGIBaseDDI.pDXGIDDIBaseFunctions);
}
