/* SPDX-License-Identifier: MIT
 *
 * Aurora substitution for Neptune's tritonPresent.h.
 *
 * WHY THIS FILE IS OURS AND NOT VENDORED
 * --------------------------------------
 * Upstream's tritonPresent.h does not go through tritonSharedBridge.h at all:
 * it includes <virtio/virtio-gpu/wddm_hw.h> directly and types a VIOGPU escape
 * into its own API, because in Neptune a presentable resource IS a virtio-gpu
 * blob that the host scans out.  That is a memory model, not a wire format, so
 * it is the one part of the present seam that cannot be re-pointed at another
 * transport (umd/README.md SS10.1).
 *
 * What DOES transfer is the WDDM wiring, and it is reproduced exactly:
 * pfnCreateContextVirtualCb for a VM-only kernel context, pfnPresentCb against that context
 * and a D3DKMT allocation handle, torn down under the same lock discipline.
 *
 * MEASURED: the vendored DDI layer (umd/vendor/triton/, 6,752 lines)
 * references this seam through exactly ONE symbol --
 * tritonPresentEnsureKernelContext -- and contains zero VIOGPU references.
 * That is the empirical form of the portability claim in SS10.2.
 */

#ifndef TRITON_PRESENT_H_INCLUDED
#define TRITON_PRESENT_H_INCLUDED

#include "triton.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Create the present kernel context on demand.
 *
 * DELIBERATELY LAZY, and this is not a style choice.  Creating the kernel
 * virtual context inside CreateDevice makes the runtime reject or retry the adapter:
 * runtimes probe-create a device during adapter evaluation, and a kernel
 * context appearing during that probe is treated as a failure.  Upstream
 * documents the same constraint and pays the same price for it; inheriting the
 * knowledge is worth more than the code.
 *
 * Idempotent.  On failure pD->hKMContext stays NULL, which the DDI layer
 * already treats as "present unavailable, rendering still works" -- so a
 * missing kernel context degrades presentation rather than breaking the
 * device. */
void tritonPresentEnsureKernelContext(PTRITON_DEVICE pD);
/* First draw, LOOK ONLY: run and log the adapter-identity query once per
 * process (the same query the Vulkan driver's bridge makes per device);
 * creates nothing. */
void tritonPresentLookIdentity(PTRITON_DEVICE pD);
/* The kernel identity's gpu_generation for this adapter, 0 when the adapter
 * gives no valid identity. */
unsigned tritonAdapterGpuGeneration(PTRITON_ADAPTER pAdapter);

/* Deliberately absent, and the absence is the substitution:
 *
 *   tritonPresentEnsureRuntimeCtx() -- issues VIOGPU_CTX_INIT so the KMD's
 *   context has a virtio context for RESOURCE_CREATE_BLOB / CTX_ATTACH_RESOURCE.
 *   Aurora has no virtio context.  Allocations reach the GPU through
 *   D3DKMTCreateAllocation to AppleAgxWddm, which needs no per-device
 *   handshake, so there is nothing to initialise.
 *
 *   tritonPresentEscape(pD, VIOGPU_ESCAPE *) -- Aurora's escapes are the two
 *   defined by drivers/AppleAgxWddm/core/agxw_contract.h (GET_PARAMS,
 *   GET_TIME) and carry AGXW_ESCAPE_HEADER, not VIOGPU_ESCAPE.  A present path
 *   has no reason to escape at all once allocations are ordinary WDDM
 *   allocations.
 */

#ifdef __cplusplus
}
#endif

#endif /* TRITON_PRESENT_H_INCLUDED */
