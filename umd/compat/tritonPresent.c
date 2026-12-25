/* SPDX-License-Identifier: MIT
 *
 * Aurora present-seam implementation.  See compat/tritonPresent.h.
 */

#include "tritonPresent.h"
#include "tritonFirstDraw.h"
#include "tritonKif.h"
#include "triton_log.h"
#include "agxw_contract.h"

/* The USC window base the Vulkan driver gives its own VA-interlock context on
 * 42-bit VA AGX adapters (G15C / G17G+): dev->shader_base, chosen from the chip
 * identity. The unified kernel profile admits only a 4 GiB aligned window from
 * its driver base up and outside the driver range; AGXW_VM_USER_START is
 * refused there. */
/* drivers/AppleAgxWddm/core/agxw_agreement.h, section 3. */
#define TRITON_42BIT_USC_EXEC_BASE AGXW_42BIT_USC_EXEC_BASE

/* usc_exec_base for the present context, from the kernel's own adapter
 * identity, asked the way the Vulkan driver's bridge asks it (the adapter's
 * QueryAdapterInfoCb with struct agxw_adapter_identity). G15+ -> the 42-bit VA
 * window above; anything else, or no usable answer -> AGXW_VM_USER_START (G14). */
static uint64_t
tritonPresentUscBase(PTRITON_DEVICE pD)
{
    static LONG logged;
    struct agxw_adapter_identity identity;
    D3DDDICB_QUERYADAPTERINFO query;
    HRESULT hr = E_FAIL;
    BOOL valid;

    memset(&identity, 0, sizeof(identity));
    memset(&query, 0, sizeof(query));
    query.pPrivateDriverData = &identity;
    query.PrivateDriverDataSize = sizeof(identity);
    if (pD->pAdapter != NULL && pD->pAdapter->query_adapter_info != NULL &&
        pD->pAdapter->hRTAdapter.handle != NULL)
        hr = pD->pAdapter->query_adapter_info(pD->pAdapter->hRTAdapter.handle,
                                              &query);
    valid = SUCCEEDED(hr) && identity.magic == AGXW_ADAPTER_IDENTITY_MAGIC &&
            identity.version == AGXW_ADAPTER_IDENTITY_VERSION &&
            identity.struct_size == sizeof(identity);
    if (InterlockedIncrement(&logged) <= 3)
        tritonFdLog("present-context: identity hr=0x%08lx valid=%u "
                    "chip=0x%04x G%u%c rev=0x%02x", (unsigned long)hr,
                    valid ? 1u : 0u, identity.chip_id, identity.gpu_generation,
                    identity.gpu_variant >= 0x20u &&
                            identity.gpu_variant < 0x7fu
                        ? (char)identity.gpu_variant : '?',
                    identity.gpu_revision);
    return valid && identity.gpu_generation >= 15u ? TRITON_42BIT_USC_EXEC_BASE
                                                   : AGXW_VM_USER_START;
}

unsigned
tritonAdapterGpuGeneration(PTRITON_ADAPTER pAdapter)
{
    struct agxw_adapter_identity identity;
    D3DDDICB_QUERYADAPTERINFO query;

    if (pAdapter == NULL || pAdapter->query_adapter_info == NULL ||
        pAdapter->hRTAdapter.handle == NULL)
        return 0u;
    memset(&identity, 0, sizeof(identity));
    memset(&query, 0, sizeof(query));
    query.pPrivateDriverData = &identity;
    query.PrivateDriverDataSize = sizeof(identity);
    if (FAILED(pAdapter->query_adapter_info(pAdapter->hRTAdapter.handle,
                                            &query)) ||
        identity.magic != AGXW_ADAPTER_IDENTITY_MAGIC ||
        identity.version != AGXW_ADAPTER_IDENTITY_VERSION ||
        identity.struct_size != sizeof(identity))
        return 0u;
    return identity.gpu_generation;
}

void
tritonPresentLookIdentity(PTRITON_DEVICE pD)
{
    static LONG once;

    if (pD != NULL && InterlockedExchange(&once, 1) == 0)
        tritonFdLog("present-context (look-only): base would be 0x%llx",
                    (unsigned long long)tritonPresentUscBase(pD));
}

void
tritonPresentEnsureKernelContext(PTRITON_DEVICE pD)
{
    static LONG attempts;
    D3DDDICB_CREATECONTEXTVIRTUAL cc;
    struct agxw_context_private private_data;
    HRESULT hr;

    if (pD == NULL || pD->hKMContext != NULL)
        return;                         /* idempotent */
    if (pD->KTCallbacks.pfnCreateContextVirtualCb == NULL)
        return;

    /* Taken under the HCONTEXT-domain lock for the same reason the teardown
     * in the DDI layer is: the runtime requires that nothing else drive
     * pfnPresentCb on this handle while it is being created or destroyed. */
    if (pD->presentLockInit)
        EnterCriticalSection(&pD->kmCtxLock);

    if (pD->hKMContext == NULL) {       /* re-check under the lock */
        memset(&cc, 0, sizeof cc);
        memset(&private_data, 0, sizeof(private_data));
        private_data.version = AGXW_CONTEXT_PRIVATE_VERSION;
        private_data.struct_size = sizeof(private_data);
        private_data.priority = AGXW_PRIORITY_MEDIUM;
        private_data.flags = AGXW_CONTEXT_PRIVATE_FLAG_VA_INTERLOCK;
        private_data.usc_exec_base = tritonPresentUscBase(pD);
        /* Present itself has no AGX command queue.  A VM-only virtual context
         * supplies the scheduler HCONTEXT without allocating another firmware
         * WorkQueue or pretending the empty flip packet executes GPU work. */
        cc.NodeOrdinal = 0u;
        cc.EngineAffinity = 1u;
        cc.pPrivateDriverData = &private_data;
        cc.PrivateDriverDataSize = sizeof(private_data);

        hr = pD->KTCallbacks.pfnCreateContextVirtualCb(pD->hRTDevice.handle,
                                                       &cc);
        if (InterlockedIncrement(&attempts) <= 3 || SUCCEEDED(hr))
            tritonFdLog("present-context: create usc_exec_base=0x%llx hr=0x%08lx "
                        "%s hContext=%p", (unsigned long long)private_data.usc_exec_base,
                        (unsigned long)hr, SUCCEEDED(hr) ? "created" : "REFUSED",
                        SUCCEEDED(hr) ? (void *)cc.hContext : NULL);
        if (SUCCEEDED(hr)) {
            pD->hKMContext = cc.hContext;
            TR_LOG("present: VM-only kernel context created lazily (node 0)");
        } else {
            /* Leave hKMContext NULL: the DDI layer treats that as "present
             * unavailable, rendering still works", which is the correct
             * degradation and is why this is not fatal. */
            TR_LOG("present: pfnCreateContextCb failed; present disabled");
        }
    }

    if (pD->presentLockInit)
        LeaveCriticalSection(&pD->kmCtxLock);

    /* KIF probe, STANDARD mode: this call site is proven safe for kernel-
     * object creation on hardware (the present context above), runs once per
     * process, and only when the kif-probe.on gate file exists.  Outside the
     * kmCtxLock: the probe touches none of the present state. */
    tritonKifMaybeProbeStandard(pD);
}
