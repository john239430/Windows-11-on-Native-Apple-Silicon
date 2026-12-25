/* SPDX-License-Identifier: MIT */
/*
 * NO SEH ON THE DDI PATHS.
 *
 * These buffers are marshalled into kernel memory by dxgkrnl before the DDI is
 * entered -- the same reasoning this driver already records for escape private
 * data -- so the __try/__except that used to wrap them guarded against a fault
 * that cannot arrive through a well-formed DDI call.
 *
 * They were not free, though.  A fault anywhere under one of these frames put
 * the machine into an unrecoverable exception-dispatch recursion:
 * RtlDispatchException -> __C_specific_handler -> RtlUnwindEx -> RtlRaiseStatus
 * -> RtlDispatchException, repeating until the kernel stack was exhausted and
 * KiKernelStackException bugchecked.  Captured on hardware repeatedly on
 * 2026-08-17, always with the GPU running: the unwind through these frames
 * fails and re-raises into the very handler it is unwinding to.
 *
 * Without the handler, a genuine fault reports itself honestly -- with a
 * faulting address and a stack that names the code -- instead of destroying
 * the evidence and the machine.  Validation is unchanged; only the swallow is
 * gone.
 */
/* SPDX-License-Identifier: MIT */
/*
 * Classic WDDM Render/Present compatibility boundaries.
 *
 * Honeykrisp's WDDM 2 path submits GPU-VA DMA buffers directly through
 * D3DKMTSubmitCommand -> DxgkDdiSubmitCommandVirtual.  DxgkDdiRender remains
 * useful for a conventional UMD: like UTM's working miniport, it performs a
 * bounded command-to-DMA translation and no hardware mutation.  The later
 * SubmitCommandVirtual path owns all queue, firmware, and scheduler state.
 *
 * Present uses the WDDM redirected-present ownership model.  The UMD renders
 * through an NT-shared Honeykrisp image that aliases this exact dxgkrnl
 * allocation, so no KMD copy command is required: DWM consumes the shared
 * allocation after the scheduler retires the empty Present packet.
 */

#include "AppleAgxWddm.h"

#include "agxw_render.h"
#include "agxw_submit.h"

#define AGXW_RENDER_PREFLIGHT_TAG 'PRGA'
#define AGXW_CDD_REJECT_NONE 0u
#define AGXW_CDD_REJECT_SYSTEM_CONTEXT 1u
#define AGXW_CDD_REJECT_DEVICE 2u
#define AGXW_CDD_REJECT_GDI_DEVICE 3u
#define AGXW_CDD_REJECT_ALLOCATION_LIST 4u
#define AGXW_CDD_REJECT_FLAGS 5u
#define AGXW_CDD_REJECT_DESTINATION 6u
#define AGXW_CDD_REJECT_SOURCE 7u
#define AGXW_CDD_REJECT_DMA_BUFFER 8u
#define AGXW_CDD_REJECT_PRIVATE_BUFFER 9u
#define AGXW_CDD_REJECT_PATCH_LIST 10u

#define AGXW_CDD_ALLOCATION_PRESENT UINT32_C(0x80000000)
#define AGXW_CDD_ALLOCATION_SEGMENT_MASK UINT32_C(0x0000ffff)

static NTSTATUS AgxwRenderContextReady(_In_ HANDLE hContext)
{
    PAGXW_CONTEXT context = (PAGXW_CONTEXT)hContext;
    PAGXW_ADAPTER adapter;
    AGXW_SUBMIT_CONTEXT_VIEW view;
    NTSTATUS status;

    if (context == NULL || context->Magic != AGXW_CONTEXT_MAGIC ||
        context->Adapter == NULL || context->SystemContext ||
        context->InternalContext)
        return STATUS_INVALID_PARAMETER;
    adapter = context->Adapter;
    KeEnterCriticalRegion();
    ExAcquirePushLockExclusive(&adapter->DeviceLock);
    status = AgxwResolveSubmitContextLocked(hContext, adapter, &view);
    ExReleasePushLockExclusive(&adapter->DeviceLock);
    KeLeaveCriticalRegion();
    return NT_SUCCESS(status) ? STATUS_SUCCESS : STATUS_INVALID_PARAMETER;
}

_Use_decl_annotations_
NTSTATUS AgxwRender(HANDLE hContext, DXGKARG_RENDER *pRender)
{
    struct agxw_submit_preflight *preflight = NULL;
    struct agxw_render_build_result built;
    struct agxw_submit_private private_record;
    NTSTATUS status;
    int result;

    if (pRender == NULL || pRender->pCommand == NULL ||
        pRender->pDmaBuffer == NULL ||
        pRender->pDmaBufferPrivateData == NULL ||
        pRender->CommandLength == 0u ||
        pRender->CommandLength > AGXW_MAX_CMDBUF_BYTES ||
        pRender->MultipassOffset != 0u ||
        /* Was != 0u. Now that present-capable contexts advertise a real
         * allocation list, a legal DxgkDdiRender on one of them can arrive
         * with a non-zero size and the old predicate would hard-refuse it.
         * The UMD submits through SubmitCommandVirtual with GPU VAs and never
         * populates the list, so anything OVER our advertised capacity is
         * still a contract violation and still refused. */
        pRender->AllocationListSize > AGXW_PRESENT_ALLOCATION_LIST_SIZE ||
        pRender->PatchLocationListInSize != 0u ||
        pRender->PatchLocationListOutSize != 0u) {
        return STATUS_INVALID_PARAMETER;
    }
    status = AgxwRenderContextReady(hContext);
    if (!NT_SUCCESS(status))
        return status;
    if (pRender->DmaSize <
        sizeof(struct agxw_dma_header) + pRender->CommandLength) {
        pRender->MultipassOffset = 0u;
        return STATUS_GRAPHICS_INSUFFICIENT_DMA_BUFFER;
    }
    if (pRender->DmaBufferPrivateDataSize < sizeof(private_record))
        return STATUS_INVALID_PARAMETER;

    preflight = (struct agxw_submit_preflight *)ExAllocatePool2(
        POOL_FLAG_PAGED, sizeof(*preflight), AGXW_RENDER_PREFLIGHT_TAG);
    if (preflight == NULL)
        return STATUS_NO_MEMORY;
    RtlZeroMemory(&private_record, sizeof(private_record));
    private_record.version = AGXW_SUBMIT_PRIVATE_VERSION_V2;
    private_record.struct_size = (uint32_t)sizeof(private_record);

    {
        result = agxw_submit_preflight_build(
            (const uint8_t *)pRender->pCommand, pRender->CommandLength,
            &private_record, (uint32_t)sizeof(private_record), false, false,
            preflight);
        if (result != AGXW_SUBMIT_OK) {
            status = STATUS_INVALID_USER_BUFFER;
        } else {
            result = agxw_render_build(
                pRender->pCommand, pRender->CommandLength,
                pRender->pDmaBuffer, pRender->DmaSize,
                pRender->pDmaBufferPrivateData,
                pRender->DmaBufferPrivateDataSize, &built);
            if (result == AGXW_RENDER_BUILD_OK) {
                pRender->pDmaBuffer =
                    (uint8_t *)pRender->pDmaBuffer + built.dma_bytes;
                pRender->pDmaBufferPrivateData =
                    (uint8_t *)pRender->pDmaBufferPrivateData +
                    built.private_bytes;
                status = STATUS_SUCCESS;
            } else if (result == AGXW_RENDER_BUILD_ERR_DMA_SPACE) {
                pRender->MultipassOffset = 0u;
                status = STATUS_GRAPHICS_INSUFFICIENT_DMA_BUFFER;
            } else {
                status = STATUS_INVALID_PARAMETER;
            }
        }
    }
    RtlZeroMemory(preflight, sizeof(*preflight));
    ExFreePoolWithTag(preflight, AGXW_RENDER_PREFLIGHT_TAG);
    return status;
}

static VOID AgxwCddPublishPresentVirtualAddresses(
    PAGXW_ADAPTER Adapter, uint64_t SourceVa, uint64_t DestinationVa)
{
    if (Adapter == NULL)
        return;
    (VOID)InterlockedExchange(
        &Adapter->CddSourceVaLow, (LONG)(uint32_t)SourceVa);
    (VOID)InterlockedExchange(
        &Adapter->CddSourceVaHigh, (LONG)(uint32_t)(SourceVa >> 32));
    (VOID)InterlockedExchange(
        &Adapter->CddDestinationVaLow, (LONG)(uint32_t)DestinationVa);
    (VOID)InterlockedExchange(
        &Adapter->CddDestinationVaHigh,
        (LONG)(uint32_t)(DestinationVa >> 32));
}

_Use_decl_annotations_
static VOID AgxwFlipPresentReject(PAGXW_ADAPTER Adapter, ULONG Reason)
{
    if (Adapter == NULL)
        return;
    (VOID)InterlockedIncrement(&Adapter->FlipPresentRejectCount);
    /* Last-wins: an initializer-style "first reason" latch would pin whichever
     * gate fired once at startup and hide the one refusing every frame. */
    (VOID)InterlockedExchange(&Adapter->FlipPresentLastRejectReason,
                              (LONG)Reason);
}

/* C1 (FAILURE-MODES-user-present-path.md): every exit of the flip branch is
 * journalled (AGXW_G17_DDI_PRESENT, the first 16 calls; layout in
 * agxw_agx3_boot.h). PASSIVE, after DeviceLock is released. Returns Status. */
static NTSTATUS AgxwFlipPresentFinish(PAGXW_ADAPTER Adapter, const DXGKARG_PRESENT *Present,
                                      NTSTATUS Status, ULONG Reject,
                                      const struct agxw_allocation_plan *Plan)
{
    ULONG where = (Present->Flags.Value & 0x3fffu) | ((Reject & 0xffu) << 16);
    ULONGLONG pages = 0u;

    if (Plan != NULL) {
        where |= (Plan->shareable ? (1u << 24) : 0u) | (Plan->primary ? (1u << 25) : 0u) |
                 (Plan->direct_scanout ? (1u << 26) : 0u) |
                 (Plan->cpu_visible ? (1u << 27) : 0u) | (1u << 28);
        pages = Plan->allocation_size >> 12;
        if (pages > 0xffffffffu)
            pages = 0xffffffffu;
        /* L3 (FAILURE-MODES-user-present-path-2.md): the source's class and
         * whether it can hold the scanout. A record only; the caps are read
         * without DeviceLock (two 32-bit fields, set at start and mode set). */
        if (AgxwAllocationPlanStandardPrimary(Plan))
            where |= 1u << 30;
        if (Adapter->DisplayScanoutCaps.stride != 0u && Adapter->DisplayScanoutCaps.height != 0u &&
            Plan->allocation_size >= (uint64_t)Adapter->DisplayScanoutCaps.stride *
                                         Adapter->DisplayScanoutCaps.height)
            where |= 1u << 31;
    }
    if (Adapter->J813FirstDrawLift)
        where |= 1u << 29;
    AgxwG17RenderJournalPresentCall(
        Adapter, (LONG)Status, where,
        (pages << 32) | ((ULONGLONG)(Present->DmaSize > 0xffffu ? 0xffffu : Present->DmaSize) << 16) |
            (ULONGLONG)(Present->DmaBufferPrivateDataSize > 0xffffu
                            ? 0xffffu
                            : Present->DmaBufferPrivateDataSize));
    return Status;
}

NTSTATUS AgxwPresent(HANDLE hContext, DXGKARG_PRESENT *pPresent)
{
    PAGXW_CONTEXT context = (PAGXW_CONTEXT)hContext;
    PAGXW_ADAPTER adapter;
    struct agxw_context_slot slot;
    struct agxw_allocation_plan source_plan;
    HANDLE source_allocation;
    BOOLEAN ready = FALSE;
    BOOLEAN plan_read = FALSE;
    ULONG reject = AGXW_FLIP_REJECT_NONE;

    if (context == NULL || context->Magic != AGXW_CONTEXT_MAGIC ||
        context->Adapter == NULL || pPresent == NULL)
        return STATUS_INVALID_PARAMETER;
    adapter = context->Adapter;

    /* dxgkrnl's dedicated GDI context carries CDD's shadow-to-primary BLTs
     * and fills.  SetVidPnSourceAddress selects the section-backed primary
     * only at topology/flip transitions; rejecting these ongoing Present
     * packets leaves that correctly selected primary permanently black. */
    if (context->InternalContext && context->GdiContext) {
        RECT destination_rects[AGXW_CDD_PRESENT_MAX_RECTS];
        AGXW_CDD_DMA_PRIVATE private_record;
        AGXW_CDD_DMA_MARKER marker;
        HANDLE source_allocation = NULL;
        HANDLE destination_allocation = NULL;
        UINT total_rects;
        UINT first_rect;
        UINT rect_count;
        BOOLEAN color_fill;
        ULONG context_shape;
        ULONG source_shape = 0u;
        ULONG destination_shape = 0u;
        ULONG reject_reason = AGXW_CDD_REJECT_NONE;
        NTSTATUS status;

        (VOID)InterlockedIncrement(&adapter->CddPresentEntryCount);
        color_fill = pPresent->Flags.ColorFill ? TRUE : FALSE;
        if (pPresent->Flags.Blt)
            (VOID)InterlockedIncrement(&adapter->CddPresentBltCount);
        if (color_fill)
            (VOID)InterlockedIncrement(
                &adapter->CddPresentColorFillCount);
        context_shape = context->SystemContext ? UINT32_C(0x1) : 0u;
        if (context->Device != NULL) {
            context_shape |= UINT32_C(0x2);
            if (context->Device->Magic == AGXW_DEVICE_MAGIC)
                context_shape |= UINT32_C(0x4);
            if (context->Device->Adapter == adapter)
                context_shape |= UINT32_C(0x8);
            if (context->Device->GdiDevice)
                context_shape |= UINT32_C(0x10);
        }
        if (pPresent->pAllocationInfo != NULL) {
            DXGK_PRESENTALLOCATIONINFO *source_entry =
                &pPresent->pAllocationInfo[DXGK_PRESENT_SOURCE_INDEX];
            DXGK_PRESENTALLOCATIONINFO *destination_entry =
                &pPresent->pAllocationInfo[DXGK_PRESENT_DESTINATION_INDEX];

            if (source_entry->hDeviceSpecificAllocation != NULL)
                source_shape |= AGXW_CDD_ALLOCATION_PRESENT;
            source_shape |= source_entry->SegmentId &
                            AGXW_CDD_ALLOCATION_SEGMENT_MASK;
            if (destination_entry->hDeviceSpecificAllocation != NULL)
                destination_shape |= AGXW_CDD_ALLOCATION_PRESENT;
            destination_shape |= destination_entry->SegmentId &
                                 AGXW_CDD_ALLOCATION_SEGMENT_MASK;
        }
        (VOID)InterlockedExchange(&adapter->CddPresentLastFlags,
                                  (LONG)pPresent->Flags.Value);
        (VOID)InterlockedExchange(&adapter->CddPresentLastContextFlags,
                                  (LONG)context_shape);
        (VOID)InterlockedExchange(&adapter->CddPresentLastSourceShape,
                                  (LONG)source_shape);
        (VOID)InterlockedExchange(&adapter->CddPresentLastDestinationShape,
                                  (LONG)destination_shape);
        (VOID)InterlockedExchange(&adapter->CddPresentLastNumSrcAllocations,
                                  (LONG)pPresent->NumSrcAllocations);
        (VOID)InterlockedExchange(&adapter->CddPresentLastNumDstAllocations,
                                  (LONG)pPresent->NumDstAllocations);
        (VOID)InterlockedExchange(&adapter->CddPresentLastSubRectCount,
                                  (LONG)pPresent->SubRectCnt);
        (VOID)InterlockedExchange(&adapter->CddPresentLastMultipassOffset,
                                  (LONG)pPresent->MultipassOffset);

        if (context->SystemContext) {
            reject_reason = AGXW_CDD_REJECT_SYSTEM_CONTEXT;
        } else if (context->Device == NULL ||
                   context->Device->Magic != AGXW_DEVICE_MAGIC ||
                   context->Device->Adapter != adapter) {
            reject_reason = AGXW_CDD_REJECT_DEVICE;
        } else if (!context->Device->GdiDevice) {
            reject_reason = AGXW_CDD_REJECT_GDI_DEVICE;
        } else if (pPresent->pAllocationInfo == NULL) {
            reject_reason = AGXW_CDD_REJECT_ALLOCATION_LIST;
        } else if (pPresent->Flags.Value != UINT32_C(0x00000001) &&
                   pPresent->Flags.Value != UINT32_C(0x00000002)) {
            reject_reason = AGXW_CDD_REJECT_FLAGS;
        } else if ((destination_shape & AGXW_CDD_ALLOCATION_PRESENT) == 0u) {
            reject_reason = AGXW_CDD_REJECT_DESTINATION;
        } else if (!color_fill &&
                   (source_shape & AGXW_CDD_ALLOCATION_PRESENT) == 0u) {
            reject_reason = AGXW_CDD_REJECT_SOURCE;
        }
        (VOID)InterlockedExchange(&adapter->CddPresentLastRejectReason,
                                  (LONG)reject_reason);
        if (reject_reason != AGXW_CDD_REJECT_NONE) {
            status = STATUS_INVALID_PARAMETER;
            goto cdd_fail;
        }
        source_allocation =
            pPresent->pAllocationInfo[DXGK_PRESENT_SOURCE_INDEX]
                .hDeviceSpecificAllocation;
        destination_allocation =
            pPresent->pAllocationInfo[DXGK_PRESENT_DESTINATION_INDEX]
                .hDeviceSpecificAllocation;
        total_rects = pPresent->SubRectCnt != 0u
                          ? pPresent->SubRectCnt : 1u;
        first_rect = pPresent->MultipassOffset;
        if (first_rect >= total_rects ||
            (pPresent->SubRectCnt != 0u &&
             pPresent->pDstSubRects == NULL) ||
            (pPresent->SubRectCnt == 0u && first_rect != 0u)) {
            status = STATUS_INVALID_PARAMETER;
            goto cdd_fail;
        }
        rect_count = total_rects - first_rect;
        if (rect_count > AGXW_CDD_PRESENT_MAX_RECTS)
            rect_count = AGXW_CDD_PRESENT_MAX_RECTS;
        {
            if (pPresent->SubRectCnt != 0u) {
                RtlCopyMemory(
                    destination_rects,
                    &pPresent->pDstSubRects[first_rect],
                    (SIZE_T)rect_count * sizeof(destination_rects[0]));
            } else {
                destination_rects[0] = pPresent->DstRect;
            }
        }
        if (pPresent->pDmaBuffer == NULL ||
            pPresent->DmaSize < sizeof(marker)) {
            reject_reason = AGXW_CDD_REJECT_DMA_BUFFER;
        } else if (pPresent->pDmaBufferPrivateData == NULL ||
                   pPresent->DmaBufferPrivateDataSize <
                       sizeof(private_record)) {
            reject_reason = AGXW_CDD_REJECT_PRIVATE_BUFFER;
        }
        (VOID)InterlockedExchange(&adapter->CddPresentLastRejectReason,
                                  (LONG)reject_reason);
        if (reject_reason != AGXW_CDD_REJECT_NONE) {
            pPresent->MultipassOffset = first_rect;
            status = STATUS_GRAPHICS_INSUFFICIENT_DMA_BUFFER;
            goto cdd_fail;
        }

        /* Build first, publish last. A short output buffer therefore cannot
         * leave a half-formed scheduler packet or allocation reference. */
        RtlZeroMemory(&private_record, sizeof(private_record));
        private_record.Magic = AGXW_CDD_DMA_MAGIC;
        private_record.Version = AGXW_CDD_DMA_VERSION;
        private_record.StructSize = (ULONG)sizeof(private_record);
        private_record.Flags = color_fill
                                   ? AGXW_CDD_DMA_FLAG_COLOR_FILL
                                   : AGXW_CDD_DMA_FLAG_BLT;
        private_record.SourceAllocation =
            color_fill ? NULL : source_allocation;
        private_record.DestinationAllocation = destination_allocation;
        private_record.RectCount = rect_count;
        private_record.Color = pPresent->Color;
        private_record.SourceRect = pPresent->SrcRect;
        private_record.DestinationRect = pPresent->DstRect;
        /* GpuMmu addresses: the only handle dxgkrnl gives us on surfaces it
         * never placed in a segment.  Carried per packet rather than read at
         * execute time, because the allocation info array belongs to this
         * Present call. */
        private_record.SourceVirtualAddress =
            color_fill
                ? 0u
                : (uint64_t)pPresent
                      ->pAllocationInfo[DXGK_PRESENT_SOURCE_INDEX]
                      .AllocationVirtualAddress;
        private_record.DestinationVirtualAddress =
            (uint64_t)pPresent
                ->pAllocationInfo[DXGK_PRESENT_DESTINATION_INDEX]
                .AllocationVirtualAddress;
        /* Option A: carry Local Segment 2 physical address (BaseAddress+Offset)
         * when CDD presents a shadow surface resident in Local Segment 2. */
        if (!color_fill &&
            pPresent->pAllocationInfo[DXGK_PRESENT_SOURCE_INDEX].SegmentId ==
                AGXW_SEGMENT_LOCAL &&
            pPresent->pAllocationInfo[DXGK_PRESENT_SOURCE_INDEX]
                    .PhysicalAddress.QuadPart > 0) {
            private_record.SourceApertureOffset =
                (uint64_t)pPresent->pAllocationInfo[DXGK_PRESENT_SOURCE_INDEX]
                    .PhysicalAddress.QuadPart;
        }
        if (pPresent->pAllocationInfo[DXGK_PRESENT_DESTINATION_INDEX]
                    .SegmentId == AGXW_SEGMENT_LOCAL &&
            pPresent->pAllocationInfo[DXGK_PRESENT_DESTINATION_INDEX]
                    .PhysicalAddress.QuadPart > 0) {
            private_record.DestinationApertureOffset =
                (uint64_t)pPresent
                    ->pAllocationInfo[DXGK_PRESENT_DESTINATION_INDEX]
                    .PhysicalAddress.QuadPart;
        }
        AgxwCddPublishPresentVirtualAddresses(
            adapter, private_record.SourceVirtualAddress,
            private_record.DestinationVirtualAddress);
        RtlCopyMemory(
            private_record.DestinationRects, destination_rects,
            (SIZE_T)rect_count * sizeof(destination_rects[0]));
        private_record.State = AGXW_CDD_DMA_STATE_BUILT;
        private_record.Status = STATUS_PENDING;

        RtlZeroMemory(&marker, sizeof(marker));
        marker.Magic = AGXW_CDD_DMA_MAGIC;
        marker.Version = AGXW_CDD_DMA_VERSION;
        marker.StructSize = (ULONG)sizeof(marker);
        marker.Flags = private_record.Flags;

        RtlCopyMemory(pPresent->pDmaBuffer, &marker, sizeof(marker));
        RtlCopyMemory(
            pPresent->pDmaBufferPrivateData, &private_record,
            sizeof(private_record));
        pPresent->pDmaBuffer =
            (PUCHAR)pPresent->pDmaBuffer + sizeof(marker);
        pPresent->pDmaBufferPrivateData =
            (PUCHAR)pPresent->pDmaBufferPrivateData +
            sizeof(private_record);
        (VOID)InterlockedIncrement(
            &adapter->CddPresentPacketAcceptedCount);
        if (rect_count < total_rects - first_rect) {
            pPresent->MultipassOffset = first_rect + rect_count;
            (VOID)InterlockedExchange(
                &adapter->CddPresentLastStatus,
                (LONG)STATUS_GRAPHICS_INSUFFICIENT_DMA_BUFFER);
            return STATUS_GRAPHICS_INSUFFICIENT_DMA_BUFFER;
        }
        (VOID)InterlockedExchange(
            &adapter->CddPresentLastStatus, (LONG)STATUS_SUCCESS);
        return STATUS_SUCCESS;

cdd_fail:
        (VOID)InterlockedIncrement(&adapter->CddPresentFailureCount);
        (VOID)InterlockedExchange(
            &adapter->CddPresentLastStatus, (LONG)status);
        return status;
    }

    (VOID)InterlockedIncrement(&adapter->FlipPresentEntryCount);
    if (context->SystemContext || context->InternalContext ||
        pPresent->pAllocationInfo == NULL) {
        AgxwFlipPresentReject(adapter, AGXW_FLIP_REJECT_CONTEXT_KIND);
        return AgxwFlipPresentFinish(adapter, pPresent, STATUS_INVALID_PARAMETER,
                                     AGXW_FLIP_REJECT_CONTEXT_KIND, NULL);
    }
    if (!pPresent->Flags.Flip && !pPresent->Flags.RedirectedFlip &&
        !pPresent->Flags.Blt) {
        AgxwFlipPresentReject(adapter, AGXW_FLIP_REJECT_NOT_FLIP);
        return AgxwFlipPresentFinish(adapter, pPresent, STATUS_INVALID_PARAMETER,
                                     AGXW_FLIP_REJECT_NOT_FLIP, NULL);
    }
    if ((pPresent->Flags.Value & ~(UINT32_C(0x0000200d))) != 0u) {
        AgxwFlipPresentReject(adapter, AGXW_FLIP_REJECT_FLAGS);
        return AgxwFlipPresentFinish(adapter, pPresent, STATUS_INVALID_PARAMETER,
                                     AGXW_FLIP_REJECT_FLAGS, NULL);
    }
    /* WDDM 2.0 RedirectedFlip passes a 0-based pAllocationInfo[0..NumSrcAllocations-1]
     * array, whereas legacy Flip/Blt uses 1-based DXGK_PRESENT_SOURCE_INDEX (1).
     * Reading index 1 on a 1-element RedirectedFlip array walks past the buffer. */
    if (pPresent->Flags.RedirectedFlip) {
        if (pPresent->NumSrcAllocations == 0u) {
            AgxwFlipPresentReject(adapter, AGXW_FLIP_REJECT_NO_SOURCE);
            return AgxwFlipPresentFinish(adapter, pPresent,
                                         STATUS_INVALID_PARAMETER,
                                         AGXW_FLIP_REJECT_NO_SOURCE, NULL);
        }
        source_allocation =
            pPresent->pAllocationInfo[0].hDeviceSpecificAllocation;
    } else {
        source_allocation =
            pPresent->pAllocationInfo[DXGK_PRESENT_SOURCE_INDEX]
                .hDeviceSpecificAllocation;
    }
    if (source_allocation == NULL) {
        AgxwFlipPresentReject(adapter, AGXW_FLIP_REJECT_NO_SOURCE);
        return AgxwFlipPresentFinish(adapter, pPresent, STATUS_INVALID_PARAMETER,
                                     AGXW_FLIP_REJECT_NO_SOURCE, NULL);
    }

    KeEnterCriticalRegion();
    ExAcquirePushLockExclusive(&adapter->DeviceLock);
    /* Same predicate, evaluated in stages so the refusal names itself. */
    if (!(context->Magic == AGXW_CONTEXT_MAGIC &&
          context->Adapter == adapter && context->Device != NULL &&
          context->Device->Magic == AGXW_DEVICE_MAGIC &&
          context->Device->Adapter == adapter &&
          !context->Device->SystemDevice && context->ContextId != 0u &&
          context->Generation != 0u)) {
        reject = AGXW_FLIP_REJECT_CONTEXT_STATE;
    } else if (!(!adapter->Stopping && adapter->Started &&
                 adapter->HardwarePrepared && adapter->FirmwareBooted &&
                 InterlockedCompareExchange(
                     &adapter->PagingPoisoned, 0, 0) == 0)) {
        reject = AGXW_FLIP_REJECT_ADAPTER_STATE;
    } else if (!(agxw_context_lookup(&adapter->ContextTable,
                                     context->ContextId, context->Generation,
                                     &slot) == AGXW_CONTEXT_OK &&
                 slot.description.vm_id == context->Device->VmId &&
                 slot.description.private_flags ==
                     AGXW_CONTEXT_PRIVATE_FLAG_VA_INTERLOCK)) {
        reject = AGXW_FLIP_REJECT_CONTEXT_TABLE;
    } else if (!AgxwGetAllocationPagingPlan(adapter, source_allocation,
                                            &source_plan)) {
        reject = AGXW_FLIP_REJECT_PAGING_PLAN;
    } else if (source_plan.shareable == 0u) {
        plan_read = TRUE;
        reject = AGXW_FLIP_REJECT_NOT_SHAREABLE;
    } else {
        plan_read = TRUE;
        ready = TRUE;
    }
    ExReleasePushLockExclusive(&adapter->DeviceLock);
    KeLeaveCriticalRegion();
    /* First-draw experiment (FAILURE-MODES-user-present-path.md P7): on the
     * J813 unified owner a user flip is accepted only under the lift; its
     * packet is the user-present handler's (AppleAgxWddmSubmit.c). */
    if (ready && AgxwIsUnifiedOwner(adapter) && !adapter->J813FirstDrawLift) {
        ready = FALSE;
        reject = AGXW_FLIP_REJECT_NOT_LIFTED;
    }
    if (!ready) {
        AgxwFlipPresentReject(adapter, reject);
        return AgxwFlipPresentFinish(adapter, pPresent, STATUS_GRAPHICS_CANNOTCOLORCONVERT,
                                     reject, plan_read ? &source_plan : NULL);
    }
    (VOID)InterlockedIncrement(&adapter->FlipPresentReadyCount);

    /* Legacy windowed Blt-model swapchains (DXGI_SWAP_EFFECT_DISCARD /
     * SEQUENTIAL) arrive on a user VA_INTERLOCK present context with
     * Flags.Blt=1 and dxgkrnl-resolved DWM window redirection surface at
     * pAllocationInfo[DXGK_PRESENT_DESTINATION_INDEX]. Package a bounded
     * user-BLT record into pDmaBufferPrivateData so SubmitCommandVirtual
     * copies source -> destination (with RGBA<->BGRA swizzle if needed)
     * instead of leaving the redirection surface black. */
    if (!pPresent->Flags.RedirectedFlip && pPresent->Flags.Blt) {
        DXGK_PRESENTALLOCATIONINFO *src_entry =
            &pPresent->pAllocationInfo[DXGK_PRESENT_SOURCE_INDEX];
        DXGK_PRESENTALLOCATIONINFO *dst_entry =
            &pPresent->pAllocationInfo[DXGK_PRESENT_DESTINATION_INDEX];
        HANDLE destination_allocation = dst_entry->hDeviceSpecificAllocation;

        if (destination_allocation != NULL &&
            destination_allocation != source_allocation) {
            RECT destination_rects[AGXW_CDD_PRESENT_MAX_RECTS];
            AGXW_CDD_DMA_PRIVATE private_record;
            AGXW_CDD_DMA_MARKER marker;
            UINT total_rects;
            UINT first_rect;
            UINT rect_count;

            total_rects = pPresent->SubRectCnt != 0u ? pPresent->SubRectCnt : 1u;
            first_rect = pPresent->MultipassOffset;
            if (first_rect >= total_rects ||
                (pPresent->SubRectCnt != 0u && pPresent->pDstSubRects == NULL) ||
                (pPresent->SubRectCnt == 0u && first_rect != 0u)) {
                return AgxwFlipPresentFinish(
                    adapter, pPresent, STATUS_INVALID_PARAMETER,
                    AGXW_FLIP_REJECT_NONE, &source_plan);
            }
            rect_count = total_rects - first_rect;
            if (rect_count > AGXW_CDD_PRESENT_MAX_RECTS)
                rect_count = AGXW_CDD_PRESENT_MAX_RECTS;

            if (pPresent->pDmaBuffer == NULL ||
                pPresent->DmaSize < sizeof(marker) ||
                pPresent->pDmaBufferPrivateData == NULL ||
                pPresent->DmaBufferPrivateDataSize < sizeof(private_record)) {
                pPresent->MultipassOffset = first_rect;
                return AgxwFlipPresentFinish(
                    adapter, pPresent, STATUS_GRAPHICS_INSUFFICIENT_DMA_BUFFER,
                    AGXW_FLIP_REJECT_NONE, &source_plan);
            }

            if (pPresent->SubRectCnt != 0u) {
                RtlCopyMemory(
                    destination_rects,
                    &pPresent->pDstSubRects[first_rect],
                    (SIZE_T)rect_count * sizeof(destination_rects[0]));
            } else {
                destination_rects[0] = pPresent->DstRect;
            }

            RtlZeroMemory(&private_record, sizeof(private_record));
            private_record.Magic = AGXW_USER_BLT_DMA_MAGIC;
            private_record.Version = AGXW_CDD_DMA_VERSION;
            private_record.StructSize = (ULONG)sizeof(private_record);
            private_record.Flags = AGXW_CDD_DMA_FLAG_BLT;
            private_record.SourceAllocation = source_allocation;
            private_record.DestinationAllocation = destination_allocation;
            private_record.RectCount = rect_count;
            private_record.SourceRect = pPresent->SrcRect;
            private_record.DestinationRect = pPresent->DstRect;
            private_record.SourceVirtualAddress =
                (uint64_t)src_entry->AllocationVirtualAddress;
            private_record.DestinationVirtualAddress =
                (uint64_t)dst_entry->AllocationVirtualAddress;
            if (src_entry->SegmentId == AGXW_SEGMENT_LOCAL &&
                src_entry->PhysicalAddress.QuadPart > 0) {
                private_record.Flags |= AGXW_USER_BLT_FLAG_SRC_LOCAL;
                private_record.SourceApertureOffset =
                    (uint64_t)src_entry->PhysicalAddress.QuadPart;
            } else if (src_entry->SegmentId == AGXW_SEGMENT_APERTURE &&
                       src_entry->PhysicalAddress.QuadPart >= 0) {
                private_record.Flags |= AGXW_USER_BLT_FLAG_SRC_APERTURE;
                private_record.SourceApertureOffset =
                    (uint64_t)src_entry->PhysicalAddress.QuadPart;
            }
            if (dst_entry->SegmentId == AGXW_SEGMENT_LOCAL &&
                dst_entry->PhysicalAddress.QuadPart > 0) {
                private_record.Flags |= AGXW_USER_BLT_FLAG_DST_LOCAL;
                private_record.DestinationApertureOffset =
                    (uint64_t)dst_entry->PhysicalAddress.QuadPart;
            } else if (dst_entry->SegmentId == AGXW_SEGMENT_APERTURE &&
                       dst_entry->PhysicalAddress.QuadPart >= 0) {
                private_record.Flags |= AGXW_USER_BLT_FLAG_DST_APERTURE;
                private_record.DestinationApertureOffset =
                    (uint64_t)dst_entry->PhysicalAddress.QuadPart;
            }
            RtlCopyMemory(
                private_record.DestinationRects, destination_rects,
                (SIZE_T)rect_count * sizeof(destination_rects[0]));
            private_record.State = AGXW_CDD_DMA_STATE_BUILT;
            private_record.Status = STATUS_PENDING;

            /* Record the KMD-validated Blt metadata in the adapter's kernel-only
             * authentication table and embed a single-use token in Color so
             * SubmitCommandVirtual cannot execute forged UMD private data. */
            KeEnterCriticalRegion();
            ExAcquirePushLockExclusive(&adapter->DeviceLock);
            {
                ULONG seq = ++adapter->UserBltAuthNextSeq;
                ULONG token = seq ^ (ULONG)adapter->UserBltAuthSecret ^
                              (ULONG)(adapter->UserBltAuthSecret >> 32);
                struct _AGXW_USER_BLT_AUTH_ENTRY *slot_entry;
                if (token == 0u)
                    token = 1u;
                slot_entry = &adapter->UserBltAuthSlots[
                    seq % AGXW_USER_BLT_AUTH_SLOTS];
                slot_entry->InUse = TRUE;
                slot_entry->Token = token;
                slot_entry->ContextHandle = (HANDLE)context;
                slot_entry->SourceAllocation = private_record.SourceAllocation;
                slot_entry->DestinationAllocation =
                    private_record.DestinationAllocation;
                slot_entry->SourceApertureOffset =
                    private_record.SourceApertureOffset;
                slot_entry->DestinationApertureOffset =
                    private_record.DestinationApertureOffset;
                slot_entry->SourceVirtualAddress =
                    private_record.SourceVirtualAddress;
                slot_entry->DestinationVirtualAddress =
                    private_record.DestinationVirtualAddress;
                slot_entry->Flags = private_record.Flags;
                private_record.Color = token;
            }
            ExReleasePushLockExclusive(&adapter->DeviceLock);
            KeLeaveCriticalRegion();

            RtlZeroMemory(&marker, sizeof(marker));
            marker.Magic = AGXW_USER_BLT_DMA_MAGIC;
            marker.Version = AGXW_CDD_DMA_VERSION;
            marker.StructSize = (ULONG)sizeof(marker);
            marker.Flags = private_record.Flags;
            marker.SourceApertureOffset = private_record.SourceApertureOffset;
            marker.DestinationApertureOffset = private_record.DestinationApertureOffset;

            RtlCopyMemory(pPresent->pDmaBuffer, &marker, sizeof(marker));
            RtlCopyMemory(pPresent->pDmaBufferPrivateData, &private_record,
                          sizeof(private_record));
            pPresent->pDmaBuffer =
                (PUCHAR)pPresent->pDmaBuffer + sizeof(marker);
            pPresent->pDmaBufferPrivateData =
                (PUCHAR)pPresent->pDmaBufferPrivateData + sizeof(private_record);

            if (rect_count < total_rects - first_rect) {
                pPresent->MultipassOffset = first_rect + rect_count;
                return AgxwFlipPresentFinish(
                    adapter, pPresent, STATUS_GRAPHICS_INSUFFICIENT_DMA_BUFFER,
                    AGXW_FLIP_REJECT_NONE, &source_plan);
            }
            return AgxwFlipPresentFinish(
                adapter, pPresent, STATUS_SUCCESS, AGXW_FLIP_REJECT_NONE,
                &source_plan);
        }
    }

    /* DMA buffers are recycled. This packet is intentionally empty, so erase
     * its private area instead of letting SubmitCommand observe stale state
     * from an older Render or Blt packet. */
    if (pPresent->pDmaBufferPrivateData != NULL &&
        pPresent->DmaBufferPrivateDataSize != 0u) {
        RtlZeroMemory(pPresent->pDmaBufferPrivateData,
                      pPresent->DmaBufferPrivateDataSize);
    }
    return AgxwFlipPresentFinish(adapter, pPresent, STATUS_SUCCESS, AGXW_FLIP_REJECT_NONE,
                                 &source_plan);
}
