/* SPDX-License-Identifier: MIT */
/*
 * DxgkDdiCreateContext / DestroyContext.
 *
 * The portable transaction includes parent-VM ownership and generation-safe
 * handles. The platform queue backend installs its complete persistent
 * QueueInfo/ring/Event graph and exact GPU-VA DXGK_CONTEXTINFO only after a
 * successful full hardware start.
 */

#include "AppleAgxWddm.h"
#include "agxw_agx3_boot.h"

#define AGXW_CONTEXT_POOL_TAG 'CXGA'
/* Linux Asahi gives a DeviceControl command one second to retire. Spend the
 * budget in one-millisecond lock-free slices so a firmware TIMEOUT can enter
 * the completion path and resume the halted GPU. Stage B 3f: bounded by
 * AGXW_KMD_CONTEXT_DESTROY_MS (4 s, under TdrDdiDelay) on the interrupt clock
 * instead of 1000 counted slices. */
#define AGXW_CONTEXT_DESTROY_RETRY_100NS (-10000LL)
#define AGXW_CONTEXT_GDI_FLAG (1u << 1)
#define AGXW_CONTEXT_VIRTUAL_ADDRESSING_FLAG (1u << 2)
#define AGXW_CONTEXT_GDI_ALLOWED_FLAGS \
    (AGXW_CONTEXT_GDI_FLAG | AGXW_CONTEXT_VIRTUAL_ADDRESSING_FLAG)

static VOID AgxwContextLock(_In_ PAGXW_ADAPTER Adapter)
{
    KeEnterCriticalRegion();
    ExAcquirePushLockExclusive(&Adapter->DeviceLock);
}

static VOID AgxwContextUnlock(_In_ PAGXW_ADAPTER Adapter)
{
    ExReleasePushLockExclusive(&Adapter->DeviceLock);
    KeLeaveCriticalRegion();
}

static VOID AgxwTraceCreateContext(
    _In_opt_ PAGXW_ADAPTER Adapter, UINT32 Detail, NTSTATUS Status,
    _In_opt_ const DXGKARG_CREATECONTEXT *Args)
{
    enum agxw_diagnostics_persistence_reason reason =
        NT_SUCCESS(Status) ? AGXW_DIAG_PERSIST_SUCCESS
                           : AGXW_DIAG_PERSIST_FAILURE;

    /* VA-interlock triage census: cumulative per-shape counters that,
     * unlike the single AgxwAdmissionTrace record below, cannot be
     * overwritten into ambiguity by later create traffic.  A kernel-owned
     * shape is either SystemContext-flagged or NULL-private with zero
     * flags; its exact triple is latched so a refused paging-companion
     * create is identifiable in one boot.  DxgkDdiCreateContext is
     * PASSIVE and every call site sits outside AgxwContextLock. */
    if (Adapter != NULL) {
        BOOLEAN kernel_shape =
            Args != NULL &&
            (Args->Flags.SystemContext || Args->Flags.GdiContext ||
             ((Args->Flags.Value &
               ~AGXW_CONTEXT_VIRTUAL_ADDRESSING_FLAG) == 0u &&
              Args->pPrivateDriverData == NULL &&
              Args->PrivateDriverDataSize == 0u));

        if (Detail == 0u) {
            (VOID)InterlockedIncrement(&Adapter->VaDiagCcTotal);
        }
        if (kernel_shape) {
            (VOID)InterlockedExchange(
                &Adapter->VaDiagCcLastKernelFlags,
                (LONG)Args->Flags.Value);
            (VOID)InterlockedExchange(
                &Adapter->VaDiagCcLastKernelNode,
                (LONG)Args->NodeOrdinal);
            (VOID)InterlockedExchange(
                &Adapter->VaDiagCcLastKernelPrivSize,
                (LONG)Args->PrivateDriverDataSize);
        }
        switch (Detail) {
        case 0u:
            break;
        case 0x80000001u:
            (VOID)InterlockedIncrement(&Adapter->VaDiagCcSystemAdmit);
            break;
        case 0x80000002u:
            (VOID)InterlockedIncrement(&Adapter->VaDiagCcNullAdmit);
            break;
        case 0x80000000u:
            (VOID)InterlockedIncrement(&Adapter->VaDiagCcUserAdmit);
            break;
        case 3u:
        case 4u:
        case 5u:
            (VOID)InterlockedIncrement(&Adapter->VaDiagCcSystemRefuse);
            break;
        case 6u:
        case 7u:
        case 8u:
            if (kernel_shape)
                (VOID)InterlockedIncrement(&Adapter->VaDiagCcNullRefuse);
            else
                (VOID)InterlockedIncrement(&Adapter->VaDiagCcOtherRefuse);
            break;
        default:
            (VOID)InterlockedIncrement(&Adapter->VaDiagCcOtherRefuse);
            break;
        }
        if (Detail != 0u) {
            (VOID)InterlockedExchange(&Adapter->VaDiagDirty, 1);
            AgxwVaDiagFlushIfDirty(Adapter, reason);
        }
    }
    AgxwWriteAdmissionTrace(
        Adapter,
        AGXW_ADMISSION_CREATE_CONTEXT, Detail, Status,
        Args != NULL ? Args->Flags.Value : UINT32_MAX,
        Args != NULL ? Args->NodeOrdinal : UINT32_MAX,
        Args != NULL ? Args->PrivateDriverDataSize : UINT32_MAX,
        reason);
}

static BOOLEAN AgxwContextDeviceReady(_In_ PAGXW_DEVICE Device)
{
    PAGXW_ADAPTER adapter;

    if (Device == NULL || Device->Magic != AGXW_DEVICE_MAGIC ||
        Device->Adapter == NULL ||
        (!Device->SystemDevice && Device->VmId == 0u)) {
        return FALSE;
    }
    adapter = Device->Adapter;
    if (Device->SystemDevice) {
        /* BuildPagingBuffer is deliberately usable after PagingPoisoned is
         * latched; its system context must have the same recovery property. */
        return !adapter->Stopping && adapter->Started &&
               adapter->HardwarePrepared && adapter->FirmwareBooted &&
               (adapter->HardwareState.started != 0u ||
                AgxwUsesAgx3Backend(adapter)) &&
               adapter->StartPolicy.create_devices != 0u &&
               adapter->Uat != NULL;
    }
    return !adapter->Stopping && adapter->Started &&
           adapter->HardwarePrepared && adapter->FirmwareBooted &&
           InterlockedCompareExchange(
               &adapter->PagingPoisoned, 0, 0) == 0 &&
           (adapter->HardwareState.started != 0u ||
            AgxwUsesAgx3Backend(adapter)) &&
           adapter->StartPolicy.create_devices != 0u &&
           adapter->Uat != NULL;
}

static BOOLEAN AgxwContextPlatformReady(_In_ PAGXW_ADAPTER Adapter)
{
    const DXGK_CONTEXTINFO *info;

    if (Adapter == NULL || !Adapter->ContextBackendInstalled ||
        !agxw_context_backend_is_ready(&Adapter->ContextBackend)) {
        return FALSE;
    }
    info = &Adapter->ContextInfoTemplate;

    /* A materializer must install this template deliberately. These checks
     * pin the v0.1 GPU-VA model: aperture-backed DMA, no allocation/patch
     * lists, and no KMD patch pass. Guessing zeros here would let a logical
     * queue escape before dxgkrnl can supply a usable command buffer. */
    return info->DmaBufferSize >= sizeof(struct agxw_dma_header) &&
           info->DmaBufferSegmentSet != 0u &&
           info->DmaBufferPrivateDataSize >=
               sizeof(struct agxw_submit_private) &&
           info->AllocationListSize == 0u &&
           info->PatchLocationListSize == 0u &&
           info->Reserved == 0u && info->Caps.NoPatchingRequired != 0u &&
           info->Caps.Reserved == 0u && info->PagingCompanionNodeId == 0u;
}

static VOID AgxwFillLightweightContextInfo(
    _Out_ DXGK_CONTEXTINFO *ContextInfo)
{
    RtlZeroMemory(ContextInfo, sizeof(*ContextInfo));
    /* Current WDDM 2 VidMm paths expect every context DMA pool to own a real
     * segment allocation, including kernel-created system and ordinary
     * contexts.  Segment zero selects the legacy contiguous system-memory
     * pool, whose missing VidMm allocation can later fault the CDD/system
     * context pool.  Use the same aperture-backed, 64-KiB-page-compatible
     * shape already required by the GDI context. */
    ContextInfo->DmaBufferSize = (UINT)AGXW_WDDM_LARGE_PAGE_SIZE;
    ContextInfo->DmaBufferSegmentSet = AGXW_APERTURE_SEGMENT_SET;
    /* BuildPagingBuffer recognizes a fresh paging packet from the WDDM-
     * guaranteed 4-KiB alignment of its first available DMA byte.  Paging
     * therefore needs no private packet state. */
    ContextInfo->DmaBufferPrivateDataSize = 0u;
    ContextInfo->Caps.NoPatchingRequired = 1u;
    ContextInfo->PagingCompanionNodeId = AGXW_NODE_3D;
}

static NTSTATUS AgxwContextStatusToNtStatus(int Result,
                                            int32_t BackendStatus)
{
    switch (Result) {
    case AGXW_CONTEXT_OK:
        return STATUS_SUCCESS;
    case AGXW_CONTEXT_ERR_ARGUMENT:
        return STATUS_INVALID_PARAMETER;
    case AGXW_CONTEXT_ERR_BACKEND_UNAVAILABLE:
        return STATUS_NOT_SUPPORTED;
    case AGXW_CONTEXT_ERR_CAPACITY:
        return STATUS_INSUFFICIENT_RESOURCES;
    case AGXW_CONTEXT_ERR_NOT_FOUND:
    case AGXW_CONTEXT_ERR_STALE:
        return STATUS_INVALID_HANDLE;
    case AGXW_CONTEXT_ERR_BUSY:
        return STATUS_DEVICE_BUSY;
    case AGXW_CONTEXT_ERR_BACKEND:
        if (!NT_SUCCESS((NTSTATUS)BackendStatus)) {
            return (NTSTATUS)BackendStatus;
        }
        return STATUS_UNSUCCESSFUL;
    case AGXW_CONTEXT_ERR_STATE:
    default:
        return STATUS_INVALID_DEVICE_STATE;
    }
}

static VOID AgxwTraceDestroyContextResult(
    PAGXW_ADAPTER Adapter, int Result, int32_t BackendStatus,
    NTSTATUS Status)
{
    if (Adapter == NULL)
        return;
    (VOID)InterlockedExchange(
        &Adapter->ContextDestroyLastResult, (LONG)Result);
    (VOID)InterlockedExchange(
        &Adapter->ContextDestroyLastBackendStatus, (LONG)BackendStatus);
    (VOID)InterlockedExchange(
        &Adapter->ContextDestroyLastStatus, (LONG)Status);
    if (NT_SUCCESS(Status))
        (VOID)InterlockedIncrement(&Adapter->ContextDestroySuccessCount);
    else
        (VOID)InterlockedIncrement(&Adapter->ContextDestroyFailureCount);
}

/*
 * DxgkDdiCreateContext has an exact three-status public ABI: SUCCESS,
 * NO_MEMORY, or GRAPHICS_DRIVER_MISMATCH.  In particular, returning a normal
 * kernel readiness/error status is not a truthful refusal -- it escapes the
 * documented dxgkrnl contract.  Internal context/backend errors remain useful
 * to DestroyContext and diagnostics, but the create boundary must classify
 * resource exhaustion separately from an unusable KMD/UMD contract.
 */
static NTSTATUS AgxwCreateContextStatusToNtStatus(int Result,
                                                  int32_t BackendStatus)
{
    if (Result == AGXW_CONTEXT_OK)
        return STATUS_SUCCESS;
    if (Result == AGXW_CONTEXT_ERR_CAPACITY ||
        (Result == AGXW_CONTEXT_ERR_BACKEND &&
         ((NTSTATUS)BackendStatus == STATUS_NO_MEMORY ||
          (NTSTATUS)BackendStatus == STATUS_INSUFFICIENT_RESOURCES)))
        return STATUS_NO_MEMORY;
    return STATUS_GRAPHICS_DRIVER_MISMATCH;
}

static BOOLEAN AgxwContextDestroyRetryable(int Result,
                                            int32_t BackendStatus)
{
    if (Result == AGXW_CONTEXT_ERR_BUSY)
        return TRUE;
    if (Result != AGXW_CONTEXT_ERR_BACKEND)
        return FALSE;
    return (NTSTATUS)BackendStatus == STATUS_DEVICE_BUSY ||
           (NTSTATUS)BackendStatus == STATUS_RETRY ||
           (NTSTATUS)BackendStatus == STATUS_IO_TIMEOUT ||
           (NTSTATUS)BackendStatus == STATUS_INSUFFICIENT_RESOURCES;
}

_Use_decl_annotations_
NTSTATUS AgxwCreateContext(HANDLE hDevice,
                           DXGKARG_CREATECONTEXT *pCreateContext)
{
    PAGXW_DEVICE device = (PAGXW_DEVICE)hDevice;
    PAGXW_ADAPTER adapter;
    PAGXW_CONTEXT context;
    const struct agxw_context_private *private_data;
    struct agxw_context_description description;
    DXGK_CONTEXTINFO context_info;
    HANDLE runtime_handle;
    uint32_t context_id;
    uint32_t generation;
    int32_t backend_status;
    int result;

    AgxwTraceCreateContext(
        device != NULL ? device->Adapter : NULL, 0u, STATUS_PENDING,
        pCreateContext);

    if (device == NULL || pCreateContext == NULL) {
        AgxwTraceCreateContext(
            device != NULL ? device->Adapter : NULL, 1u,
            STATUS_GRAPHICS_DRIVER_MISMATCH, pCreateContext);
        return STATUS_GRAPHICS_DRIVER_MISMATCH;
    }
    if (!AgxwContextDeviceReady(device)) {
        AgxwTraceCreateContext(device->Adapter, 2u,
                               STATUS_GRAPHICS_DRIVER_MISMATCH,
                               pCreateContext);
        return STATUS_GRAPHICS_DRIVER_MISMATCH;
    }
    adapter = device->Adapter;
    if (pCreateContext->Flags.SystemContext) {
        /* Dxgkrnl owns two SystemContext shapes: the adapter-global paging
         * context on its system paging device, and the paging context it
         * dedicates to a rendering context the first time
         * D3DKMTUpdateGpuVirtualAddress targets that context (MSDN,
         * D3DKMTUpdateGpuVirtualAddress remarks: "the page table updates are
         * executed on a paging context, dedicated to the rendering context
         * specified", which then signals the caller's monitored fence to
         * FenceValue+1).  The dedicated companion arrives on the ORDINARY
         * user device that owns the rendering context.  Refusing it does not
         * fail the thunk -- VidMm parks the deferred VA update forever and
         * the fence never advances, which strands every UpdateGpuVA
         * interlock (Honeykrisp device open) in an unsignaled CPU wait.
         * Admit the exact kernel-owned shape on both device classes. */
        if ((pCreateContext->Flags.Value &
             ~(0x1u | AGXW_CONTEXT_VIRTUAL_ADDRESSING_FLAG)) != 0u ||
            pCreateContext->NodeOrdinal >= AGXW_NODE_COUNT ||
            pCreateContext->EngineAffinity != 1u ||
            pCreateContext->pPrivateDriverData != NULL ||
            pCreateContext->PrivateDriverDataSize != 0u) {
            AgxwTraceCreateContext(adapter, 3u,
                                   STATUS_GRAPHICS_DRIVER_MISMATCH,
                                   pCreateContext);
            return STATUS_GRAPHICS_DRIVER_MISMATCH;
        }
        context = (PAGXW_CONTEXT)ExAllocatePool2(
            POOL_FLAG_NON_PAGED, sizeof(*context), AGXW_CONTEXT_POOL_TAG);
        if (context == NULL) {
            AgxwTraceCreateContext(adapter, 4u, STATUS_NO_MEMORY,
                                   pCreateContext);
            return STATUS_NO_MEMORY;
        }
        RtlZeroMemory(context, sizeof(*context));
        runtime_handle = pCreateContext->hContext != NULL
                             ? pCreateContext->hContext
                             : (HANDLE)context;

        AgxwContextLock(adapter);
        if (!AgxwContextDeviceReady(device) ||
            device->SystemContextCount == MAXULONG ||
            !AgxwProcessPagingDmaContextReferenceLocked(
                adapter, device->KmdProcess)) {
            AgxwContextUnlock(adapter);
            ExFreePoolWithTag(context, AGXW_CONTEXT_POOL_TAG);
            AgxwTraceCreateContext(adapter, 5u,
                                   STATUS_GRAPHICS_DRIVER_MISMATCH,
                                   pCreateContext);
            return STATUS_GRAPHICS_DRIVER_MISMATCH;
        }
        context->Magic = AGXW_CONTEXT_MAGIC;
        context->Adapter = adapter;
        context->Device = device;
        context->RuntimeHandle = runtime_handle;
        context->SystemContext = TRUE;
        context->NodeOrdinal = pCreateContext->NodeOrdinal;
        context->IsVideoNodeContext =
            (pCreateContext->NodeOrdinal != AGXW_NODE_3D) ? TRUE : FALSE;
        device->SystemContextCount++;
        /* Register this SystemContext so BuildPagingBuffer can classify its
         * hSystemContext without dereferencing it.  The UpdateGpuVirtualAddress
         * companion lives on the ordinary user device (!SystemDevice) and must
         * token every paging op; the adapter-global paging context lives on the
         * system paging device and keeps the aligned-start rule. */
        AgxwPagingRegisterSystemContextLocked(
            adapter, context, device->SystemDevice ? FALSE : TRUE);
        AgxwContextUnlock(adapter);

        /* CPU-virtual paging writes every descriptor synchronously. The
         * system context therefore needs no UMD queue, allocation list, patch
         * list, or private submit record. A minimal aperture-backed DMA pool
         * is retained for dxgkrnl's WDDM 2 context bookkeeping. */
        AgxwFillLightweightContextInfo(&pCreateContext->ContextInfo);
        pCreateContext->hContext = context;
        AgxwTraceCreateContext(adapter, 0x80000001u, STATUS_SUCCESS,
                               pCreateContext);
        return STATUS_SUCCESS;
    }
    /* Lightweight virtual contexts on auxiliary nodes (Nodes 1..4: Video Decode,
     * Video Encode, Copy, Video Processing).  Never allocate AGX 3D firmware
     * queues or consume AGX queue slots; track lifetime through
     * Device->InternalContextCount so SetRootPageTable and DestroyDevice stay
     * invariant-safe. */
    if (!device->SystemDevice &&
        AgxwNodeIsAuxiliary(pCreateContext->NodeOrdinal)) {
        if (pCreateContext->EngineAffinity != 1u ||
            (pCreateContext->Flags.Value &
             ~AGXW_CONTEXT_VIRTUAL_ADDRESSING_FLAG) != 0u) {
            AgxwTraceCreateContext(adapter, 10u,
                                   STATUS_GRAPHICS_DRIVER_MISMATCH,
                                   pCreateContext);
            return STATUS_GRAPHICS_DRIVER_MISMATCH;
        }
        context = (PAGXW_CONTEXT)ExAllocatePool2(
            POOL_FLAG_NON_PAGED, sizeof(*context), AGXW_CONTEXT_POOL_TAG);
        if (context == NULL) {
            AgxwTraceCreateContext(adapter, 6u, STATUS_NO_MEMORY,
                                   pCreateContext);
            return STATUS_NO_MEMORY;
        }
        RtlZeroMemory(context, sizeof(*context));
        runtime_handle = pCreateContext->hContext != NULL
                             ? pCreateContext->hContext
                             : (HANDLE)context;

        AgxwContextLock(adapter);
        if (!AgxwContextDeviceReady(device) || device->SystemDevice ||
            device->InternalContextCount == MAXULONG ||
            !AgxwProcessPagingDmaContextReferenceLocked(
                adapter, device->KmdProcess)) {
            AgxwContextUnlock(adapter);
            ExFreePoolWithTag(context, AGXW_CONTEXT_POOL_TAG);
            AgxwTraceCreateContext(adapter, 7u,
                                   STATUS_GRAPHICS_DRIVER_MISMATCH,
                                   pCreateContext);
            return STATUS_GRAPHICS_DRIVER_MISMATCH;
        }
        context->Magic = AGXW_CONTEXT_MAGIC;
        context->Adapter = adapter;
        context->Device = device;
        context->RuntimeHandle = runtime_handle;
        context->InternalContext = TRUE;
        context->IsVideoNodeContext = TRUE;
        context->NodeOrdinal = pCreateContext->NodeOrdinal;
        device->InternalContextCount++;
        AgxwContextUnlock(adapter);

        AgxwFillLightweightContextInfo(&pCreateContext->ContextInfo);
        pCreateContext->ContextInfo.DmaBufferPrivateDataSize = 256u;
        pCreateContext->ContextInfo.PagingCompanionNodeId = AGXW_NODE_3D;
        pCreateContext->hContext = context;
        AgxwTraceCreateContext(adapter, 0x80000002u, STATUS_SUCCESS,
                               pCreateContext);
        return STATUS_SUCCESS;
    }
    /* Dxgkrnl creates NULL-private scheduling contexts on ordinary render
     * devices without a UMD (observed on system-process-owned devices,
     * app-owned bookkeeping, and indirect-display render companions).
     * Applying a display topology creates the same lightweight context on
     * its dedicated GdiDevice. WDDM 2 sets VirtualAddressing on these
     * kernel-owned lightweight contexts just as it does on SystemContext
     * and GdiContext, and none supplies the private ABI required by a user
     * queue. Admit the exact ordinary zero/VirtualAddressing shape or a GDI
     * shape containing only those two documented bits; user contexts still
     * require the versioned private ABI and VirtualAddressing-only flag
     * below. */
    if (!device->SystemDevice &&
        ((pCreateContext->Flags.Value &
          ~AGXW_CONTEXT_VIRTUAL_ADDRESSING_FLAG) == 0u ||
         (device->GdiDevice && pCreateContext->Flags.GdiContext &&
          (pCreateContext->Flags.Value &
           ~AGXW_CONTEXT_GDI_ALLOWED_FLAGS) == 0u)) &&
        pCreateContext->NodeOrdinal == AGXW_NODE_3D &&
        pCreateContext->EngineAffinity == 1u &&
        pCreateContext->pPrivateDriverData == NULL &&
        pCreateContext->PrivateDriverDataSize == 0u) {
        context = (PAGXW_CONTEXT)ExAllocatePool2(
            POOL_FLAG_NON_PAGED, sizeof(*context), AGXW_CONTEXT_POOL_TAG);
        if (context == NULL) {
            AgxwTraceCreateContext(adapter, 6u, STATUS_NO_MEMORY,
                                   pCreateContext);
            return STATUS_NO_MEMORY;
        }
        RtlZeroMemory(context, sizeof(*context));
        runtime_handle = pCreateContext->hContext != NULL
                             ? pCreateContext->hContext
                             : (HANDLE)context;

        AgxwContextLock(adapter);
        if (!AgxwContextDeviceReady(device) || device->SystemDevice ||
            device->InternalContextCount == MAXULONG ||
            (pCreateContext->Flags.GdiContext &&
             (device->KmdProcess == NULL ||
              adapter->GdiInternalContextCount == MAXULONG ||
              (adapter->GdiInternalContextCount != 0u &&
               adapter->GdiKmdProcess != device->KmdProcess))) ||
            !AgxwProcessPagingDmaContextReferenceLocked(
                adapter, device->KmdProcess)) {
            AgxwContextUnlock(adapter);
            ExFreePoolWithTag(context, AGXW_CONTEXT_POOL_TAG);
            AgxwTraceCreateContext(adapter, 7u,
                                   STATUS_GRAPHICS_DRIVER_MISMATCH,
                                   pCreateContext);
            return STATUS_GRAPHICS_DRIVER_MISMATCH;
        }
        context->Magic = AGXW_CONTEXT_MAGIC;
        context->Adapter = adapter;
        context->Device = device;
        context->RuntimeHandle = runtime_handle;
        context->InternalContext = TRUE;
        context->GdiContext =
            pCreateContext->Flags.GdiContext ? TRUE : FALSE;
        device->InternalContextCount++;
        if (context->GdiContext) {
            if (adapter->GdiInternalContextCount == 0u) {
                adapter->GdiKmdProcess = device->KmdProcess;
            }
            adapter->GdiInternalContextCount++;
        }
        AgxwContextUnlock(adapter);

        AgxwFillLightweightContextInfo(&pCreateContext->ContextInfo);
        if (pCreateContext->Flags.GdiContext) {
            /* The WDDM GDI context ABI requires this exact allocation-list
             * capacity and a GPU-visible DMA buffer.  dxgmms2's GDI/VA
             * DMA-pool path dereferences the VidMm allocation that is absent
             * when DmaBufferSegmentSet is zero.  Microsoft reference drivers
             * likewise place every GDI DMA buffer in their GPU-visible
             * segment, independent of the VirtualAddressing flag. */
            pCreateContext->ContextInfo.AllocationListSize =
                DXGK_ALLOCATION_LIST_SIZE_GDICONTEXT;
            pCreateContext->ContextInfo.PatchLocationListSize = 0u;
            pCreateContext->ContextInfo.DmaBufferSegmentSet =
                AGXW_APERTURE_SEGMENT_SET;
            /* The aperture advertises Use64KBPages. dxgmms2 passes this size
             * as both size and alignment when it creates the privileged GDI
             * DMA pool; a 16-KiB request produced four arbitrary 4-KiB PFNs
             * that no AGX 16-KiB leaf can represent. */
            pCreateContext->ContextInfo.DmaBufferSize =
                (UINT)AGXW_WDDM_LARGE_PAGE_SIZE;
            /* WDDM 2 virtual GDI Present retains its allocation-info array
             * for parameter and primary synchronization, but it does not
             * provide a patch-location list.  Execute the bounded CDD record
             * at SubmitCommandVirtual, after VidMm has made the Present
             * allocations resident.  Keep the allocation-list capacity for
             * dxgkrnl's 16 source slots plus destination slot. */
            pCreateContext->ContextInfo.DmaBufferPrivateDataSize =
                (UINT)sizeof(AGXW_CDD_DMA_PRIVATE);
            pCreateContext->ContextInfo.Caps.NoPatchingRequired = 1u;
            pCreateContext->ContextInfo.PagingCompanionNodeId =
                AGXW_NODE_3D;
        }
        pCreateContext->hContext = context;
        AgxwTraceCreateContext(adapter, 0x80000002u, STATUS_SUCCESS,
                               pCreateContext);
        return STATUS_SUCCESS;
    }
    if (device->SystemDevice || pCreateContext->pPrivateDriverData == NULL) {
        AgxwTraceCreateContext(adapter, 8u,
                               STATUS_GRAPHICS_DRIVER_MISMATCH,
                               pCreateContext);
        return STATUS_GRAPHICS_DRIVER_MISMATCH;
    }
    if (!AgxwContextPlatformReady(adapter)) {
        AgxwTraceCreateContext(adapter, 9u,
                               STATUS_GRAPHICS_DRIVER_MISMATCH,
                               pCreateContext);
        return STATUS_GRAPHICS_DRIVER_MISMATCH;
    }
    if (pCreateContext->NodeOrdinal != AGXW_NODE_3D ||
        pCreateContext->EngineAffinity != 1u ||
        pCreateContext->Flags.Value !=
            AGXW_CONTEXT_VIRTUAL_ADDRESSING_FLAG) {
        AgxwTraceCreateContext(adapter, 10u,
                               STATUS_GRAPHICS_DRIVER_MISMATCH,
                               pCreateContext);
        return STATUS_GRAPHICS_DRIVER_MISMATCH;
    }
    private_data = (const struct agxw_context_private *)
        pCreateContext->pPrivateDriverData;
    /* G17 render: the J813 USC window (0x100_0000_0000 + 4 GiB) lies above
     * the 39-bit G14 user window; validate against the profile instead. */
    if ((AgxwUsesAgx3Backend(adapter)
             ? agxw_profile_context_private_validate(
                   AgxwHardwareProfile(adapter), private_data,
                   pCreateContext->PrivateDriverDataSize)
             : agxw_context_private_validate(
                   private_data, pCreateContext->PrivateDriverDataSize,
                   0u, 0u)) != 0) {
        /* Security fix 4: never read past PrivateDriverDataSize; a short
         * blob journals its size instead of a field it does not contain. */
        if (AgxwUsesAgx3Backend(adapter))
            AgxwG17RenderJournal(
                adapter, AGXW_G17_DDI_CREATE_CONTEXT,
                AGXW_G17_REASON_PRIVATE_DATA,
                STATUS_GRAPHICS_DRIVER_MISMATCH, device->VmId,
                agxw_profile_context_private_detail(
                    private_data, pCreateContext->PrivateDriverDataSize));
        AgxwTraceCreateContext(adapter, 11u,
                               STATUS_GRAPHICS_DRIVER_MISMATCH,
                               pCreateContext);
        return STATUS_GRAPHICS_DRIVER_MISMATCH;
    }

    context = (PAGXW_CONTEXT)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, sizeof(*context), AGXW_CONTEXT_POOL_TAG);
    if (context == NULL) {
        AgxwTraceCreateContext(adapter, 12u, STATUS_NO_MEMORY,
                               pCreateContext);
        return STATUS_NO_MEMORY;
    }
    RtlZeroMemory(context, sizeof(*context));
    runtime_handle = pCreateContext->hContext != NULL
                         ? pCreateContext->hContext
                         : (HANDLE)context;

    RtlZeroMemory(&description, sizeof(description));
    description.runtime_context_cookie =
        (uint64_t)(ULONG_PTR)runtime_handle;
    description.usc_exec_base = private_data->usc_exec_base;
    if (AgxwUsesAgx3Backend(adapter)) {
        /* agxw_context_description_valid (core/agxw_context.c) admits only a
         * 39-bit user page. 42-bit profiles (J813/J516c) keep their shader
         * window above 2^39 and carry full shader VAs per command, so store a
         * legal 39-bit placeholder there. 39-bit J313 (G13G) needs the real
         * validated usc_exec_base (e.g. 0x11_0000_0000) for TA/ISP/CP jobs. */
        AgxwG17RenderJournal(
            adapter, AGXW_G17_DDI_CREATE_CONTEXT, AGXW_G17_REASON_OK,
            STATUS_SUCCESS, device->VmId,
            agxw_profile_context_private_detail(
                private_data, pCreateContext->PrivateDriverDataSize));
        if (agxw_profile_is_42bit(AgxwHardwareProfile(adapter)) ||
            description.usc_exec_base == 0u) {
            description.usc_exec_base = AGXW_VM_USER_START;
        }
    }
    description.vm_id = device->VmId;
    description.node_ordinal = pCreateContext->NodeOrdinal;
    description.engine_affinity = pCreateContext->EngineAffinity;
    description.create_flags = pCreateContext->Flags.Value;
    description.priority = private_data->priority;
    description.private_flags = private_data->flags;

    AgxwContextLock(adapter);
    /* StopDevice, DestroyDevice, and future backend installation share this
     * lock. Recheck every externally-owned predicate at the commit point. */
    if (!AgxwContextDeviceReady(device)) {
        AgxwContextUnlock(adapter);
        ExFreePoolWithTag(context, AGXW_CONTEXT_POOL_TAG);
        AgxwTraceCreateContext(adapter, 13u,
                               STATUS_GRAPHICS_DRIVER_MISMATCH,
                               pCreateContext);
        return STATUS_GRAPHICS_DRIVER_MISMATCH;
    }
    if (!AgxwContextPlatformReady(adapter)) {
        AgxwContextUnlock(adapter);
        ExFreePoolWithTag(context, AGXW_CONTEXT_POOL_TAG);
        AgxwTraceCreateContext(adapter, 14u,
                               STATUS_GRAPHICS_DRIVER_MISMATCH,
                               pCreateContext);
        return STATUS_GRAPHICS_DRIVER_MISMATCH;
    }
    /* usc_exec_base is the upper-half register window base, not itself a GPU
     * fetch address. The backend proves ownership of this exact VM/ASID here;
     * SubmitCommandVirtual must validate every derived shader address and BO
     * binding against that VM when it materializes commands. */
    result = agxw_context_create(
        &adapter->ContextTable, &adapter->VmTable,
        &adapter->ContextBackend, &description, &context_id, &generation,
        &backend_status);
    if (result == AGXW_CONTEXT_OK) {
        context->Magic = AGXW_CONTEXT_MAGIC;
        context->Adapter = adapter;
        context->Device = device;
        context->RuntimeHandle = runtime_handle;
        context->ContextId = context_id;
        context->Generation = generation;
        if ((private_data->flags &
             AGXW_CONTEXT_PRIVATE_FLAG_VA_INTERLOCK) != 0u) {
            AgxwFillLightweightContextInfo(&context_info);
            /* A PRESENT CONTEXT NEEDS AN ALLOCATION LIST.
             *
             * AgxwFillLightweightContextInfo leaves AllocationListSize 0,
             * which is right for the kernel-owned paging/bookkeeping contexts
             * it was written for and WRONG here: this is the context the UMD
             * creates specifically to carry pfnPresentCb
             * (umd/compat/tritonPresent.c, used as cb.hContext in
             * umd/compat/tritonDxgi.c), and it is the context AgxwPresent's
             * flip branch validates and then indexes pAllocationInfo on
             * (AppleAgxWddmRender.c ~421 and ~444).
             *
             * dxgkrnl passes a present's source and destination through
             * DXGKARG_PRESENT::pAllocationInfo, a union member over THIS list,
             * at indices DXGK_PRESENT_SOURCE_INDEX (1) and
             * DXGK_PRESENT_DESTINATION_INDEX (2). A capacity of 0 leaves it
             * nowhere to put them, so it never forms a present packet on any
             * UMD context and DxgkDdiPresent is never entered. Measured:
             * FLIP_PRESENT entry=0 on every boot ever recorded, while the
             * internal GDI context below -- the only context in this driver
             * with a real allocation list -- is the only one DxgkDdiPresent
             * has ever run on (CDD_PRESENT executed 54/54 on 0.1.325).
             *
             * This does not change the render path: the UMD submits through
             * SubmitCommandVirtual with GPU VAs and never populates the list. */
            context_info.AllocationListSize =
                AGXW_PRESENT_ALLOCATION_LIST_SIZE;
            /* Carry AGXW_CDD_DMA_PRIVATE (AGXW_USER_BLT_DMA_MAGIC) from
             * DxgkDdiPresent(Flags.Blt=1) to SubmitCommandVirtual so legacy
             * windowed Blt-model swapchains (DXGI_SWAP_EFFECT_DISCARD /
             * SEQUENTIAL) copy into DWM's redirection surface. */
            context_info.DmaBufferPrivateDataSize =
                (UINT)sizeof(AGXW_CDD_DMA_PRIVATE);
        } else {
            RtlCopyMemory(&context_info, &adapter->ContextInfoTemplate,
                          sizeof(context_info));
        }
    }
    AgxwContextUnlock(adapter);
    if (result != AGXW_CONTEXT_OK) {
        NTSTATUS status =
            AgxwCreateContextStatusToNtStatus(result, backend_status);

        ExFreePoolWithTag(context, AGXW_CONTEXT_POOL_TAG);
        AgxwTraceCreateContext(adapter, 15u, status, pCreateContext);
        return status;
    }

    RtlCopyMemory(&pCreateContext->ContextInfo, &context_info,
                  sizeof(pCreateContext->ContextInfo));
    pCreateContext->hContext = context;
    AgxwTraceCreateContext(adapter, 0x80000000u, STATUS_SUCCESS,
                           pCreateContext);
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS AgxwDestroyContext(HANDLE hContext)
{
    PAGXW_CONTEXT context = (PAGXW_CONTEXT)hContext;
    PAGXW_ADAPTER adapter;
    int32_t backend_status;
    struct agxw_kmd_wait wait;
    int result;

    if (context == NULL || context->Magic != AGXW_CONTEXT_MAGIC ||
        context->Adapter == NULL || context->Device == NULL ||
        context->Device->Magic != AGXW_DEVICE_MAGIC ||
        context->Device->Adapter != context->Adapter) {
        return STATUS_INVALID_HANDLE;
    }
    adapter = context->Adapter;
    /* Immediately retire any parked Video Decode / Video Encode DMA slots
     * owned by this context so process exit or crash can never hang a node. */
    if (context->IsVideoNodeContext) {
        AgxwVideoNodeCompleteForContext(adapter, context, context->NodeOrdinal);
    }
    /* Dxgkrnl normally retains a context until all accepted scheduler fences
     * complete.  Keep that lifetime rule explicit for v4 D3D12 placement
     * waits: a malformed teardown sequence must not free the per-context FIFO
     * anchor while the dependency pump still owns a deep-copied submit. */
    if (!AgxwSubmitFenceDependencyContextIdle(adapter, context))
        return STATUS_DEVICE_BUSY;

    if (context->SystemContext) {
        AgxwContextLock(adapter);
        /* SystemContext lives on the system paging device OR, as dxgkrnl's
         * dedicated UpdateGpuVA paging companion, on an ordinary user
         * device; both are counted in the owning device's
         * SystemContextCount and leak-checked by DestroyDevice. */
        if (context->Magic != AGXW_CONTEXT_MAGIC ||
            context->Device->Magic != AGXW_DEVICE_MAGIC ||
            context->Device->SystemContextCount == 0u ||
            !AgxwProcessPagingDmaContextDereferenceLocked(
                adapter, context->Device->KmdProcess)) {
            AgxwContextUnlock(adapter);
            return STATUS_INVALID_HANDLE;
        }
        context->Device->SystemContextCount--;
        AgxwPagingUnregisterSystemContextLocked(adapter, context);
        context->Magic = 0u;
        context->Adapter = NULL;
        context->Device = NULL;
        AgxwContextUnlock(adapter);
        ExFreePoolWithTag(context, AGXW_CONTEXT_POOL_TAG);
        return STATUS_SUCCESS;
    }
    if (context->InternalContext) {
        AgxwContextLock(adapter);
        if (context->Magic != AGXW_CONTEXT_MAGIC ||
            context->Device->Magic != AGXW_DEVICE_MAGIC ||
            context->Device->SystemDevice ||
            context->Device->InternalContextCount == 0u ||
            (context->GdiContext &&
             (adapter->GdiInternalContextCount == 0u ||
              adapter->GdiKmdProcess !=
                  context->Device->KmdProcess)) ||
            !AgxwProcessPagingDmaContextDereferenceLocked(
                adapter, context->Device->KmdProcess)) {
            AgxwContextUnlock(adapter);
            return STATUS_INVALID_HANDLE;
        }
        context->Device->InternalContextCount--;
        if (context->GdiContext) {
            adapter->GdiInternalContextCount--;
            if (adapter->GdiInternalContextCount == 0u) {
                adapter->GdiKmdProcess = NULL;
            }
        }
        context->Magic = 0u;
        context->Adapter = NULL;
        context->Device = NULL;
        AgxwContextUnlock(adapter);
        ExFreePoolWithTag(context, AGXW_CONTEXT_POOL_TAG);
        return STATUS_SUCCESS;
    }
    if (context->ContextId == 0u || context->Generation == 0u) {
        return STATUS_INVALID_HANDLE;
    }

    (VOID)InterlockedIncrement(&adapter->ContextDestroyEntryCount);

    /* Dxgkrnl can wake the UMD as soon as NotifyInterrupt accepts
     * DMA_COMPLETED, while the completion worker still has to commit the
     * terminal owner and retire its token-owned backing under DeviceLock.
     * DestroyContext is the sole teardown callback for this handle; returning
     * DEVICE_BUSY from that narrow post-notify window strands the context, VM
     * and ASID permanently.  Drain/retry only the core's explicitly
     * retry-safe states, never hold DeviceLock while waiting, and retain the
     * existing fail-closed result after the bounded PASSIVE deadline. */
    result = AGXW_CONTEXT_ERR_BUSY;
    backend_status = STATUS_DEVICE_BUSY;
    AgxwKmdWaitBegin(&wait, AGXW_KMD_WAIT_CONTEXT_DESTROY, AGXW_KMD_CONTEXT_DESTROY_MS, 1u);
    for (;;) {
        BOOLEAN retryable;
        AgxwContextLock(adapter);
        result = agxw_context_destroy(
            &adapter->ContextTable, &adapter->VmTable,
            &adapter->ContextBackend, context->ContextId,
            context->Generation, &backend_status);
        retryable = AgxwContextDestroyRetryable(result, backend_status);
        if (retryable && AgxwUsesAgx3Backend(adapter))
            AgxwG17RenderPrepareIdleWaitLocked(adapter);
        AgxwContextUnlock(adapter);
        if (!retryable) {
            if (result == AGXW_CONTEXT_OK)
                AgxwKmdWaitDone(adapter, &wait);
            break;
        }
        if (KeGetCurrentIrql() != PASSIVE_LEVEL)
            break;
        (VOID)AgxwCompletionDrainApplicationRing(adapter);
        /* No sleep after the last attempt: the deadline is checked first. */
        if (AgxwKmdWaitExpired(adapter, &wait))
            break;
        if (AgxwUsesAgx3Backend(adapter)) {
            AgxwG17RenderWaitIdleEvent(adapter, AGXW_CONTEXT_DESTROY_RETRY_100NS);
        } else {
            LARGE_INTEGER delay;

            delay.QuadPart = AGXW_CONTEXT_DESTROY_RETRY_100NS;
            if (!NT_SUCCESS(KeDelayExecutionThread(
                    KernelMode, FALSE, &delay)))
                break;
        }
    }
    if (result != AGXW_CONTEXT_OK) {
        NTSTATUS status =
            AgxwContextStatusToNtStatus(result, backend_status);

        AgxwTraceDestroyContextResult(
            adapter, result, backend_status, status);
        return status;
    }

    context->Magic = 0u;
    ExFreePoolWithTag(context, AGXW_CONTEXT_POOL_TAG);
    AgxwTraceDestroyContextResult(
        adapter, result, backend_status, STATUS_SUCCESS);
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
BOOLEAN AgxwResolveContextVmId(HANDLE hContext, PAGXW_ADAPTER Adapter,
                               uint32_t *VmId)
{
    PAGXW_CONTEXT context = (PAGXW_CONTEXT)hContext;
    struct agxw_context_slot slot;
    BOOLEAN valid = FALSE;

    if (VmId != NULL) {
        *VmId = 0u;
    }
    if (context == NULL || Adapter == NULL || VmId == NULL ||
        context->Magic != AGXW_CONTEXT_MAGIC ||
        context->Adapter != Adapter || context->Device == NULL ||
        context->SystemContext || context->InternalContext ||
        context->Device->Magic != AGXW_DEVICE_MAGIC ||
        context->Device->Adapter != Adapter || context->ContextId == 0u ||
        context->Generation == 0u) {
        return FALSE;
    }

    AgxwContextLock(Adapter);
    /* Generation validation prevents a stale wrapper from resolving through
     * a recycled logical slot. The VM id is copied only from the live core
     * record and must agree with the owning WDDM device. */
    if (context->Magic == AGXW_CONTEXT_MAGIC &&
        context->Adapter == Adapter && context->Device != NULL &&
        context->Device->Magic == AGXW_DEVICE_MAGIC &&
        context->Device->Adapter == Adapter &&
        agxw_context_lookup(&Adapter->ContextTable, context->ContextId,
                            context->Generation, &slot) == AGXW_CONTEXT_OK &&
        slot.description.vm_id == context->Device->VmId) {
        *VmId = slot.description.vm_id;
        valid = TRUE;
    }
    AgxwContextUnlock(Adapter);
    return valid;
}

_Use_decl_annotations_
BOOLEAN AgxwResolveSetRootContextLocked(
    HANDLE hContext, PAGXW_ADAPTER Adapter, uint32_t *VmId,
    UINT *ContextKind, PAGXW_DEVICE *Device, UINT *Detail)
{
    PAGXW_CONTEXT context = (PAGXW_CONTEXT)hContext;
    PAGXW_DEVICE device;
    struct agxw_context_slot context_slot;
    struct agxw_set_root_context_shape shape;
    struct agxw_vm_slot vm_slot;
    UINT paging_context_class;
    UINT kind;
    UINT observed_kind;

    if (VmId != NULL)
        *VmId = 0u;
    if (ContextKind != NULL)
        *ContextKind = AGXW_SET_ROOT_CONTEXT_NONE;
    if (Device != NULL)
        *Device = NULL;
    if (Detail != NULL)
        *Detail = AGXW_SET_ROOT_DETAIL_CONTEXT_WRAPPER;
    if (context == NULL || Adapter == NULL || VmId == NULL ||
        ContextKind == NULL || Device == NULL || Detail == NULL ||
        context->Magic != AGXW_CONTEXT_MAGIC ||
        context->Adapter != Adapter || context->Device == NULL) {
        return FALSE;
    }
    device = context->Device;
    if (device->Magic != AGXW_DEVICE_MAGIC ||
        device->Adapter != Adapter) {
        *Detail = AGXW_SET_ROOT_DETAIL_CONTEXT_DEVICE;
        return FALSE;
    }
    *Device = device;
    paging_context_class = AGXW_SET_ROOT_SYSTEM_CONTEXT_UNKNOWN;
    if (context->SystemContext)
        paging_context_class =
            AgxwPagingClassifySystemContextLocked(Adapter, context);
    RtlZeroMemory(&shape, sizeof(shape));
    shape.context_id = context->ContextId;
    shape.generation = context->Generation;
    shape.system_context_count = device->SystemContextCount;
    shape.internal_context_count = device->InternalContextCount;
    shape.vm_id = device->VmId;
    shape.system_context = context->SystemContext ? 1u : 0u;
    shape.internal_context = context->InternalContext ? 1u : 0u;
    shape.gdi_context = context->GdiContext ? 1u : 0u;
    shape.system_device = device->SystemDevice ? 1u : 0u;
    shape.gdi_device = device->GdiDevice ? 1u : 0u;
    shape.gdi_identity_matches =
        device->KmdProcess != NULL &&
        Adapter->GdiInternalContextCount != 0u &&
        Adapter->GdiKmdProcess == device->KmdProcess ? 1u : 0u;
    shape.system_registry_class = (uint8_t)paging_context_class;
    observed_kind = context->SystemContext
                        ? (device->SystemDevice
                               ? AGXW_SET_ROOT_CONTEXT_SYSTEM_ROOTLESS
                               : AGXW_SET_ROOT_CONTEXT_SYSTEM_COMPANION)
                        : (context->InternalContext
                               ? (context->GdiContext
                                      ? AGXW_SET_ROOT_CONTEXT_GDI_INTERNAL
                                      : AGXW_SET_ROOT_CONTEXT_INTERNAL)
                               : AGXW_SET_ROOT_CONTEXT_USER);
    *ContextKind = observed_kind;
    kind = agxw_set_root_context_kind_classify(&shape);
    if (kind == AGXW_SET_ROOT_CONTEXT_NONE) {
        if (context->SystemContext &&
            (paging_context_class ==
                 AGXW_SET_ROOT_SYSTEM_CONTEXT_UNKNOWN ||
             (device->SystemDevice && paging_context_class !=
                 AGXW_SET_ROOT_SYSTEM_CONTEXT_GLOBAL) ||
             (!device->SystemDevice && paging_context_class !=
                 AGXW_SET_ROOT_SYSTEM_CONTEXT_COMPANION))) {
            *Detail = AGXW_SET_ROOT_DETAIL_CONTEXT_REGISTRY;
        } else if (context->GdiContext && context->InternalContext) {
            *Detail = AGXW_SET_ROOT_DETAIL_CONTEXT_GDI_IDENTITY;
        } else {
            *Detail = AGXW_SET_ROOT_DETAIL_CONTEXT_SHAPE;
        }
        return FALSE;
    }
    *ContextKind = kind;
    if (kind == AGXW_SET_ROOT_CONTEXT_SYSTEM_ROOTLESS) {
        return TRUE;
    }
    if (kind == AGXW_SET_ROOT_CONTEXT_USER &&
        (agxw_context_lookup(
             &Adapter->ContextTable, context->ContextId,
             context->Generation, &context_slot) != AGXW_CONTEXT_OK ||
         context_slot.description.vm_id != device->VmId)) {
        *Detail = AGXW_SET_ROOT_DETAIL_CONTEXT_SHAPE;
        return FALSE;
    }

    if (device->VmId == 0u ||
        device->VmId >= AGXW_VM_CONTEXT_COUNT ||
        Adapter->UserDevices[device->VmId] != device ||
        agxw_vm_lookup(&Adapter->VmTable, device->VmId, &vm_slot) !=
            AGXW_VM_OK) {
        *Detail = AGXW_SET_ROOT_DETAIL_CONTEXT_VM;
        return FALSE;
    }
    if (device->KmdProcess == NULL ||
        vm_slot.description.process_cookie !=
            (uint64_t)(ULONG_PTR)device->KmdProcess ||
        vm_slot.description.pasid != device->Pasid) {
        *Detail = AGXW_SET_ROOT_DETAIL_CONTEXT_VM_IDENTITY;
        return FALSE;
    }
    *VmId = device->VmId;
    *ContextKind = kind;
    *Detail = AGXW_SET_ROOT_DETAIL_NONE;
    return TRUE;
}

_Use_decl_annotations_
NTSTATUS AgxwResolveSubmitContextLocked(
    HANDLE hContext, PAGXW_ADAPTER Adapter,
    PAGXW_SUBMIT_CONTEXT_VIEW View)
{
    PAGXW_CONTEXT context = (PAGXW_CONTEXT)hContext;
    struct agxw_context_slot slot;

    if (View != NULL)
        RtlZeroMemory(View, sizeof(*View));
    if (context == NULL || Adapter == NULL || View == NULL ||
        context->Magic != AGXW_CONTEXT_MAGIC ||
        context->Adapter != Adapter || context->Device == NULL ||
        context->SystemContext || context->InternalContext ||
        context->Device->Magic != AGXW_DEVICE_MAGIC ||
        context->Device->Adapter != Adapter || context->ContextId == 0u ||
        context->Generation == 0u)
        return STATUS_INVALID_HANDLE;
    if (InterlockedCompareExchange(&Adapter->PagingPoisoned, 0, 0) != 0)
        return STATUS_DEVICE_HARDWARE_ERROR;
    if (!Adapter->ContextBackendInstalled || Adapter->Stopping ||
        !Adapter->Started || !Adapter->HardwarePrepared ||
        !Adapter->FirmwareBooted)
        return STATUS_DEVICE_NOT_READY;
    if (agxw_context_lookup(
            &Adapter->ContextTable, context->ContextId,
            context->Generation, &slot) != AGXW_CONTEXT_OK ||
        slot.description.vm_id != context->Device->VmId ||
        (slot.description.private_flags &
         AGXW_CONTEXT_PRIVATE_FLAG_VA_INTERLOCK) != 0u ||
        slot.backend_cookie == 0u || slot.backend_cookie > UINT32_MAX)
        return STATUS_INVALID_HANDLE;
    return AgxwQueueResolveSubmitViewLocked(
        Adapter, context->ContextId, (uint32_t)slot.backend_cookie,
        slot.description.vm_id, context->Generation,
        slot.description.priority, slot.description.usc_exec_base, View);
}
