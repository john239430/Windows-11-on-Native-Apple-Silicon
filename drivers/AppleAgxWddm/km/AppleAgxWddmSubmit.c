/* SPDX-License-Identifier: MIT */
#include "AppleAgxWddmSubmitInternal.h"

static NTSTATUS AgxwSubmitCommandVirtualInner(
    CONST HANDLE hAdapter,
    CONST DXGKARG_SUBMITCOMMANDVIRTUAL *pSubmitCommand,
    BOOLEAN NonBlockingShadowGate);
static NTSTATUS AgxwSubmitCommandVirtualAdmitted(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const DXGKARG_SUBMITCOMMANDVIRTUAL *Submit,
    ULONG AdmissionEpoch,
    BOOLEAN NonBlockingShadowGate);
static VOID AgxwSubmitFenceDependencyFree(
    PAGXW_FENCE_DEPENDENCY_SUBMIT Record);
static VOID AgxwSubmitFenceDependencyFaultAccepted(
    PAGXW_ADAPTER Adapter, UINT SubmissionFenceId);

static NTSTATUS AgxwSubmitSchedulerPacket(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const DXGKARG_SUBMITCOMMANDVIRTUAL *Submit,
    _Out_ BOOLEAN *Handled)
{
    AGXW_SUBMIT_CONTEXT_VIEW view;
    BOOLEAN pure_paging;
    BOOLEAN fault;
    NTSTATUS status;

    if (Handled != NULL)
        *Handled = FALSE;
    if (Adapter == NULL || Submit == NULL || Handled == NULL)
        return STATUS_INVALID_PARAMETER;
    if (!Submit->Flags.Paging && !Submit->Flags.ContextSwitch)
        return STATUS_SUCCESS;
    *Handled = TRUE;
    if (KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;
    pure_paging = Submit->Flags.Paging &&
                  !Submit->Flags.ContextSwitch;
    if (pure_paging) {
        /*
         * Paging packets are scheduler-owned.  In particular, dxgmms2 is
         * free to carry incidental command flags (for example
         * NullRendering) in addition to Paging.  Requiring Flags.Value to
         * equal a locally reconstructed one-bit value turns a valid paging
         * packet into a silent no-op: the public DDI must still return
         * SUCCESS, but no DMA_COMPLETED is queued and the paging-queue fence
         * can never advance.  The operation was already validated and
         * completed by BuildPagingBuffer, so only the semantic discriminator
         * matters here.
         */
    } else if (Submit->Flags.ContextSwitch) {
        if (Submit->hContext == NULL)
            return STATUS_INVALID_PARAMETER;
        if (Submit->DmaBufferSize != 0u)
            return STATUS_INVALID_PARAMETER;
    } else if (Submit->DmaBufferSize <= sizeof(struct agxw_dma_header) ||
               Submit->DmaBufferSize >
                   AGXW_MAX_CMDBUF_BYTES +
                       sizeof(struct agxw_dma_header) ||
               Submit->DmaBufferVirtualAddress == 0u) {
        return STATUS_INVALID_PARAMETER;
    }
    /* Dxgmms2 submits the CPU-completed WDDM2 paging token through the
     * virtual DDI, not the legacy SubmitCommand callback. No GPU context or
     * command fetch is involved: retain the scheduler fence and let the DPC
     * report it terminal. Do not reject incidental buffer/private fields;
     * dxgkrnl owns their exact shape and BuildPagingBuffer already validated
     * and completed the operation. */
    if (pure_paging) {
        /* VA-interlock triage census: every scheduler paging packet and its
         * fence, so a missing packet after a zero-page UPDATE_PAGE_TABLE is
         * distinguishable from a packet whose completion never delivered. */
        if (AgxwDiagnosticsCountersEnabled(Adapter)) {
            (void)InterlockedIncrement(&Adapter->VaDiagPagingVirtCount);
            (void)InterlockedExchange(
                &Adapter->VaDiagPagingVirtLastFence,
                (LONG)Submit->SubmissionFenceId);
            /* VaDiagDirty is what schedules the registry flush of the whole
             * AgxwVa* census.  Leaving it set with diagnostics off would keep
             * paying for ~40 ZwSetValueKey calls per context create. */
            (void)InterlockedExchange(&Adapter->VaDiagDirty, 1);
        }
        (void)InterlockedIncrement(&Adapter->SubmissionPublicationInFlight);
        /* An unexpected node/engine on a CPU-completed paging token is NOT a
         * GPU fault.
         *
         * Reporting DXGK_INTERRUPT_DMA_FAULTED obliges dxgkrnl to reset the
         * adapter, so answering "I did not recognise this packet shape" with a
         * fault is a mandatory, self-inflicted TDR.  Measured 2026-08-19 with
         * driver 0.1.580: completion_fault_reports 2, first fault fence 91
         * reason FAULT_TRANSPORT, while every work queue was drained, every
         * submission notified, and tdr_fence_census_outstanding was 0 --
         * nothing was hung.  query_engine_status_count 0 confirms dxgkrnl
         * never even asked whether the engine was responsive; it did not need
         * to, because this driver had already declared a fault.
         *
         * BuildPagingBuffer already performed the operation on the CPU, so the
         * packet IS complete regardless of which node dxgkrnl labelled it
         * with, and this driver exposes exactly one node.  Report it complete
         * and count the shape instead.  The same lesson as the comment above:
         * dxgkrnl owns the packet's exact shape, not this driver. */
        fault = FALSE;
        if ((Submit->NodeOrdinal != AGXW_NODE_3D ||
             Submit->EngineOrdinal != 0u) &&
            AgxwDiagnosticsCountersEnabled(Adapter)) {
            (void)InterlockedIncrement(
                &Adapter->PagingUnexpectedNodeCount);
            (void)InterlockedExchange(
                &Adapter->PagingUnexpectedNodeLast,
                (LONG)Submit->NodeOrdinal);
            (void)InterlockedExchange(
                &Adapter->PagingUnexpectedEngineLast,
                (LONG)Submit->EngineOrdinal);
        }
        status = AgxwCompletionEnqueuePagingFence(
            Adapter, Submit->SubmissionFenceId, fault) ?
                 STATUS_SUCCESS : STATUS_DEVICE_BUSY;
        if (AgxwCompletionPublicationRelease(Adapter) < 0) {
            (void)InterlockedExchange(
                &Adapter->SubmissionPublicationInFlight, 0);
            AgxwSubmitNotePoison(Adapter, 11);
            status = STATUS_DEVICE_HARDWARE_ERROR;
        }
        return status;
    }

    RtlZeroMemory(&view, sizeof(view));
    KeEnterCriticalRegion();
    ExAcquirePushLockExclusive(&Adapter->DeviceLock);
    if (InterlockedCompareExchange(&Adapter->PagingPoisoned, 0, 0) != 0 ||
        InterlockedCompareExchange(
            &Adapter->CompletionPoisoned, 0, 0) != 0 ||
        InterlockedCompareExchange(&Adapter->MailboxPoisoned, 0, 0) != 0 ||
        Adapter->Stopping || !Adapter->Started ||
        !Adapter->HardwarePrepared || !Adapter->FirmwareBooted ||
        !Adapter->ContextBackendInstalled) {
        status = STATUS_DEVICE_NOT_READY;
        goto unlock;
    }
    status = AgxwResolveSubmitContextLocked(
        Submit->hContext, Adapter, &view);
    if (!NT_SUCCESS(status)) {
        PAGXW_CONTEXT context = (PAGXW_CONTEXT)Submit->hContext;

        if (Submit->Flags.ContextSwitch && context != NULL &&
            context->Magic == AGXW_CONTEXT_MAGIC &&
            context->Adapter == Adapter && context->InternalContext &&
            context->Device != NULL &&
            context->Device->Magic == AGXW_DEVICE_MAGIC &&
            context->Device->Adapter == Adapter &&
            !context->Device->SystemDevice) {
            status = STATUS_SUCCESS;
        }
    }
    if (!NT_SUCCESS(status))
        goto unlock;
    (void)InterlockedIncrement(&Adapter->SubmissionPublicationInFlight);
    /* Context-switch packets contain no GPU DMA and retire at the scheduler
     * boundary.  Nonpaging resubmissions never reach this branch: the public
     * DDI clears only their scheduler marker and executes the original DMA
     * through normal materialization/publication. */
    fault = FALSE;
    status = AgxwCompletionEnqueueImmediateFence(
        Adapter, Submit->SubmissionFenceId, fault) ?
             STATUS_SUCCESS : STATUS_DEVICE_BUSY;
    if (AgxwCompletionPublicationRelease(Adapter) < 0) {
        (void)InterlockedExchange(
            &Adapter->SubmissionPublicationInFlight, 0);
        AgxwSubmitNotePoison(Adapter, 12);
        status = STATUS_DEVICE_HARDWARE_ERROR;
    }
unlock:
    ExReleasePushLockExclusive(&Adapter->DeviceLock);
    KeLeaveCriticalRegion();
    return status;
}

static BOOLEAN AgxwSubmitCddPrivateRecordValid(
    _In_ const AGXW_CDD_DMA_PRIVATE *Record)
{
    if (Record == NULL || Record->Magic != AGXW_CDD_DMA_MAGIC ||
        Record->Version != AGXW_CDD_DMA_VERSION ||
        Record->StructSize != sizeof(*Record) ||
        (Record->Flags != AGXW_CDD_DMA_FLAG_BLT &&
         Record->Flags != AGXW_CDD_DMA_FLAG_COLOR_FILL) ||
        Record->RectCount == 0u ||
        Record->RectCount > AGXW_CDD_PRESENT_MAX_RECTS ||
        Record->DestinationAllocation == NULL ||
        (Record->Flags == AGXW_CDD_DMA_FLAG_BLT &&
         Record->SourceAllocation == NULL) ||
        (Record->Flags == AGXW_CDD_DMA_FLAG_COLOR_FILL &&
         Record->SourceAllocation != NULL)) {
        return FALSE;
    }
    return TRUE;
}

static BOOLEAN AgxwSubmitCddContextValid(
    _In_ PAGXW_ADAPTER Adapter, _In_ PAGXW_CONTEXT Context)
{
    return Adapter != NULL && Context != NULL &&
           Context->Magic == AGXW_CONTEXT_MAGIC &&
           Context->Adapter == Adapter && Context->InternalContext &&
           Context->GdiContext && Context->Device != NULL &&
           Context->Device->Magic == AGXW_DEVICE_MAGIC &&
           Context->Device->Adapter == Adapter &&
           Context->Device->GdiDevice;
}

static NTSTATUS AgxwSubmitCddPresentPacket(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const DXGKARG_SUBMITCOMMANDVIRTUAL *Submit,
    _Out_ BOOLEAN *Handled)
{
    PAGXW_CONTEXT context;
    PAGXW_CDD_DMA_PRIVATE record;
    AGXW_DISPLAY_ALLOCATION_VIEW destination_view;
    BOOLEAN execute_record = FALSE;
    BOOLEAN rollover_packet = FALSE;
    BOOLEAN record_packet = FALSE;
    BOOLEAN record_terminal = FALSE;
    BOOLEAN failure_recorded = FALSE;
    BOOLEAN referenced = FALSE;
    BOOLEAN diagnostic = FALSE;
    NTSTATUS status;
    NTSTATUS execute_status = STATUS_INVALID_PARAMETER;

    if (Handled != NULL)
        *Handled = FALSE;
    if (Adapter == NULL || Submit == NULL || Handled == NULL ||
        !Submit->Flags.Present)
        return STATUS_INVALID_PARAMETER;
    context = (PAGXW_CONTEXT)Submit->hContext;
    if (!AgxwSubmitCddContextValid(Adapter, context))
        return STATUS_INVALID_PARAMETER;
    *Handled = TRUE;

    /* A failed Present build leaves the current GDI DMA pool empty. Dxgmms2
     * still submits that zero-length rollover token before retrying Present
     * with a fresh buffer. It is scheduler-owned work with no GPU access and
     * must retire normally; returning INVALID_PARAMETER here is an immediate
     * VIDEO_SCHEDULER_INTERNAL_ERROR (0x119/arg1=2). */
    /* CLASSIFY BY THE RECORD, NOT BY THE DMA LENGTH.
     *
     * The rollover test used to run FIRST and keyed purely on
     * DmaBufferSize == 0, before the private record was ever examined -- and
     * it is the ONLY exit in this function that touches neither the executed
     * counter nor the failure counter.  A CPU-only CDD present legitimately
     * carries a zero-length DMA buffer (DXGKARG_SUBMITCOMMANDVIRTUAL has only
     * DmaBufferVirtualAddress and DmaBufferSize; there are no GPU commands to
     * describe), so every such present was swallowed in complete silence.
     *
     * MEASURED 0.1.596/0.1.597 on a live desktop: CDD_PRESENT entry=8 blt=8
     * accepted=8 with executed=0 AND failures=0, copy=0/0, and every content
     * counter still at its RtlZeroMemory value because the samplers live
     * inside the copy loop that never ran.  LEGACY_SUBMIT entries=0 proved the
     * packets arrive here on the virtual path rather than the legacy one.  The
     * user-visible symptom was a desktop that rendered in patches: the blts
     * that happened to carry a marker-sized buffer executed, the rest -- the
     * majority -- were dropped.
     *
     * A rollover token is DEFINED by carrying no executable record, so test
     * for that instead.  The State CAS below is already one-shot, so a token
     * that reuses a stale private buffer cannot re-run a finished blt. */
    if (KeGetCurrentIrql() == PASSIVE_LEVEL &&
               (Submit->Flags.Value &
                ~(UINT32_C(0x2) | UINT32_C(0x80))) == 0u &&
               Submit->NodeOrdinal == AGXW_NODE_3D &&
               Submit->EngineOrdinal == 0u &&
               (Submit->DmaBufferSize == sizeof(AGXW_CDD_DMA_MARKER) ||
                Submit->DmaBufferSize == 0u) &&
               (Submit->DmaBufferUmdPrivateDataSize == 0u ||
                Submit->DmaBufferUmdPrivateDataSize ==
                    sizeof(AGXW_CDD_DMA_PRIVATE)) &&
               Submit->DmaBufferPrivateDataSize ==
                   sizeof(AGXW_CDD_DMA_PRIVATE) &&
               Submit->pDmaBufferPrivateData != NULL) {
        record_packet = TRUE;
        record = (PAGXW_CDD_DMA_PRIVATE)
            Submit->pDmaBufferPrivateData;
        if (AgxwSubmitCddPrivateRecordValid(record)) {
            LONG state = InterlockedCompareExchange(
                &record->State, 0, 0);
            NTSTATUS record_status = (NTSTATUS)InterlockedCompareExchange(
                &record->Status, 0, 0);

            if (state == AGXW_CDD_DMA_STATE_PATCHED &&
                NT_SUCCESS(record_status)) {
                record_terminal = TRUE;
            } else if (state == AGXW_CDD_DMA_STATE_BUILT &&
                       record_status == STATUS_PENDING &&
                       InterlockedCompareExchange(
                           &record->State, AGXW_CDD_DMA_STATE_FAILED,
                           AGXW_CDD_DMA_STATE_BUILT) ==
                           AGXW_CDD_DMA_STATE_BUILT) {
                /* Windows uses this bounded copy as a transition after it
                 * withdraws a direct primary.  The executor now preflights
                 * the shape, uses a small number of large aperture batches,
                 * and drops work that exceeds its mapping or time budget;
                 * admit the packet so Windows can establish the next direct
                 * presentation chain without reviving the per-row path. */
                execute_record = TRUE;
            }
        }
        /* Nothing executable in it: this really is the zero-length rollover
         * token dxgmms2 emits after a failed Present build.  Retire it exactly
         * as before -- returning INVALID_PARAMETER here is an immediate
         * VIDEO_SCHEDULER_INTERNAL_ERROR (0x119/arg1=2). */
        if (!record_terminal && !execute_record && !failure_recorded &&
            Submit->DmaBufferSize == 0u) {
            record_packet = FALSE;
            rollover_packet = TRUE;
        }
    } else if (KeGetCurrentIrql() == PASSIVE_LEVEL &&
               Submit->Flags.Value == UINT32_C(0x2) &&
               Submit->NodeOrdinal == AGXW_NODE_3D &&
               Submit->EngineOrdinal == 0u &&
               Submit->DmaBufferSize == 0u) {
        /* Rollover token whose private area is absent or the wrong size, so
         * the record branch above could not have looked at it. */
        rollover_packet = TRUE;
    }

    RtlZeroMemory(&destination_view, sizeof(destination_view));
    if (execute_record) {
        BOOLEAN color_fill =
            record->Flags == AGXW_CDD_DMA_FLAG_COLOR_FILL;

        /* The virtual GDI submission is the first callback after VidMm's
         * explicit Present residency boundary.  It has no patch list.  Run
         * the bounded CPU operation before publishing the scheduler fence;
         * Memory.c uses only pre-existing complete fallback records and never
         * allocates or maps at this boundary. */
        diagnostic = InterlockedCompareExchange(
                         &Adapter->DisplayScanoutMode, 0, 0) ==
                     AGXW_DISPLAY_SCANOUT_UNAVAILABLE;
        /* Reference the destination in EVERY scanout mode.  In
         * bridge/runtime-native mode DWM composes into a honeykrisp-owned
         * primary that was never joined to a scanout donor, so DCP keeps
         * scanning the inherited framebuffer and every executed CDD blit lands
         * in pages the panel never reads (measured 0.1.348: executed=71/71
         * failures=0, refresh=0, SCANOUT_CONTENT byte_or=0x00).
         *
         * The donor join fails upstream of this file: the BO's shared-handle
         * export is refused, so it is never tagged AGXW_ALLOC_SCANOUT_DONOR
         * and ADOPT never latches.  See agx_d3dkmt_bo_export_external(); do not
         * try to fix the symptom here. */
        /* Canonical CPU producers must finish before any DCP read lease.
         * QueueFlipForBlt acquires the real lease after successful execution. */
        if (!Adapter->G17PrimaryWriteContract)
            referenced = AgxwReferenceDisplayAllocation(
                Adapter, record->DestinationAllocation, &destination_view);
        if (!referenced && !Adapter->G17PrimaryWriteContract) {
            /* 0xD1A0.... tags a display-reference refusal so it can never be
             * confused with a real NTSTATUS from the copy.  Describing the
             * refusal is itself a walk of the display allocation tables, so it
             * does not run at all with diagnostics off. */
            if (AgxwDiagnosticsCountersEnabled(Adapter)) {
                (VOID)InterlockedExchange(
                    &Adapter->CddPresentDiagnosticRefreshStatus,
                    (LONG)(0xD1A00000u |
                           (AgxwDescribeDisplayAllocationRefusal(
                                Adapter, record->DestinationAllocation) &
                            0xFFFFu)));
            }
            if (diagnostic)
                execute_status = STATUS_INVALID_HANDLE;
        }
        if (Adapter->G17PrimaryWriteContract || !diagnostic || referenced) {
            struct agxw_dma_copy_source cdd_source;
            AGXW_SUBMIT_READ_CONTEXT cdd_read_context;
            const struct agxw_dma_copy_source *cdd_copy_source = NULL;

            /* The CDD blit source is addressed by GPU VA, so give the executor
             * a reader for this context's page tables.  Only the GDI device's
             * VM can translate it. */
            RtlZeroMemory(&cdd_source, sizeof(cdd_source));
            RtlZeroMemory(&cdd_read_context, sizeof(cdd_read_context));
            if (!color_fill && record->SourceVirtualAddress != 0u &&
                context->Device != NULL &&
                (AgxwUsesAgx3Backend(Adapter) || Adapter->ResourceInventory.ranges[
                    NTASI_AGX_RESOURCE_TTBS].start != 0u)) {
                cdd_read_context.Adapter = Adapter;
                cdd_read_context.VmId = context->Device->VmId;
                cdd_source.read64 = AgxwUsesAgx3Backend(Adapter)
                    ? AgxwSubmitG17Read64 : AgxwSubmitRead64;
                cdd_source.read = AgxwSubmitReadPhysical;
                cdd_source.context = &cdd_read_context;
                cdd_source.ttbat_physical =
                    Adapter->ResourceInventory.ranges[
                        NTASI_AGX_RESOURCE_TTBS].start;
                cdd_source.vm_id = context->Device->VmId;
                cdd_copy_source = &cdd_source;

                /*
                 * WHICH ADDRESS SPACE HOLDS THE COMPOSED PIXELS?
                 *
                 * The blit resolves its source purely by GPU VA in this
                 * context's VM -- there is no patch list on the GDI
                 * submission -- and that read SUCCEEDS every time (65/65,
                 * status 0) while returning byte-zero, which is precisely what
                 * translating a valid VA in the WRONG address space looks
                 * like.  Rather than assume, walk the same VA through every
                 * live VM once and record which ones translate it and which
                 * ones hold non-zero bytes.  Read-only, bounded to the first
                 * few blits, and it either names the correct VM or proves the
                 * pixels are in none of them.
                 */
                if (!AgxwUsesAgx3Backend(Adapter) &&
                    AgxwDiagnosticsCaptureEnabled(Adapter) &&
                    InterlockedIncrement(&Adapter->CddVmSweepCount) <= 4) {
                    struct agxw_dma_copy_source sweep = cdd_source;
                    AGXW_SUBMIT_READ_CONTEXT sweep_context = cdd_read_context;
                    uint32_t vm;

                    sweep.context = &sweep_context;
                    for (vm = 0u; vm < AGXW_VM_MAX_USER_CONTEXTS && vm < 32u;
                         vm++) {
                        UCHAR probe[64];
                        uint64_t failure = 0u;
                        ULONG probe_or = 0u;
                        SIZE_T i;

                        sweep_context.VmId = vm;
                        sweep.vm_id = vm;
                        RtlZeroMemory(probe, sizeof(probe));
                        if (agxw_dma_copy_from_gpu(
                                &sweep, record->SourceVirtualAddress, probe,
                                sizeof(probe), &failure) != AGXW_DMA_COPY_OK)
                            continue;
                        (VOID)InterlockedOr(
                            &Adapter->CddVmTranslateMask, (LONG)(1u << vm));
                        for (i = 0u; i < sizeof(probe); i++)
                            probe_or |= probe[i];
                        if (probe_or != 0u)
                            (VOID)InterlockedOr(
                                &Adapter->CddVmContentMask, (LONG)(1u << vm));
                    }
                    (VOID)InterlockedExchange(
                        &Adapter->CddVmSweepUsedVm,
                        (LONG)context->Device->VmId);
                }
            }
            if (cdd_copy_source != NULL) {
                /* CDD authors this surface with the CPU, and the VA route
                 * reads PHYSICAL memory -- which bypasses dirty write-back
                 * cache lines exactly as AgxwSubmitReadPhysical warns. Without
                 * this the copy succeeds and returns stale/blank bytes. Same
                 * drain the render submit path performs, and for the same
                 * reason. */
                if (AgxwSubmitCddIpiDrainEnabled(Adapter)) {
                    (VOID)KeIpiGenericCall(
                        AgxwSubmitDrainCpuWriteBuffersIpi, 0u);
                }
                KeMemoryBarrier();
            }
            {
                uint64_t source_local = color_fill ? 0u : record->SourceApertureOffset;
                uint64_t dest_local = record->DestinationApertureOffset;

                if (AgxwG17LocalPoolReady(Adapter) && context->Device != NULL &&
                    context->Device->KmdProcess != NULL) {
                    if (!color_fill && source_local == 0u &&
                        record->SourceVirtualAddress != 0u) {
                        (VOID)AgxwMemoryResolveLocalVirtualBase(
                            Adapter, context->Device->KmdProcess,
                            record->SourceAllocation,
                            record->SourceVirtualAddress, &source_local);
                    }
                    if (dest_local == 0u &&
                        record->DestinationVirtualAddress != 0u) {
                        (VOID)AgxwMemoryResolveLocalVirtualBase(
                            Adapter, context->Device->KmdProcess,
                            record->DestinationAllocation,
                            record->DestinationVirtualAddress, &dest_local);
                    }
                }
                execute_status = AgxwExecuteCddPresentWithLocal(
                    Adapter, color_fill ? NULL : record->SourceAllocation,
                    source_local,
                    record->DestinationAllocation,
                    dest_local, record->DestinationRects,
                    record->RectCount, &record->SourceRect,
                    &record->DestinationRect, record->Color, color_fill,
                    color_fill ? 0u : record->SourceVirtualAddress,
                    cdd_copy_source, &destination_view);
            }
            if (Adapter->G17PrimaryWriteContract)
                referenced = destination_view.Allocation != NULL;
        }
        if (NT_SUCCESS(execute_status) && referenced) {
            /* Drain again BEFORE reading the destination back.  The drain
             * above exists so the blit's SOURCE read does not miss dirty
             * write-back lines; the publish below has exactly the same hazard
             * on the DESTINATION, which AgxwExecuteCddPresent just wrote with
             * the CPU.  Without this the framebuffer copy reads partially
             * visible bytes and drops rows: measured 0.1.358 on the boot
             * spinner, a solid arc came out with blank rows at y=1532..1534,
             * 1539, 1544 and 1550 -- roughly every fifth row missing -- which
             * is the "torn / blank lines in between" the panel shows. */
            /* Same knob as the source drain above.  The destination was
             * written by THIS thread and the copy helper already issues
             * KeFlushIoBuffers over the destination MDL, so the broadcast is
             * redundant for visibility on a coherent interconnect; it is kept
             * only as an opt-in for the torn-row case it was added for. */
            if (AgxwSubmitCddIpiDrainEnabled(Adapter)) {
                (VOID)KeIpiGenericCall(
                    AgxwSubmitDrainCpuWriteBuffersIpi, 0u);
            }
            KeMemoryBarrier();
            if (AgxwDiagnosticsCountersEnabled(Adapter)) {
                (VOID)InterlockedIncrement(
                    &Adapter->CddPresentDiagnosticRefreshCount);
            }
            /* Full-frame publish.  A dirty-rect publish is NOT possible
             * through this helper: AgxwCopyApertureAllocationToBufferLocked
             * resolves the aperture range itself and its NOT_FOUND fallback
             * only engages when the supplied offset is ZERO, so every
             * sub-range call fails at stage 2 with 0xc0000225 regardless of
             * alignment (measured 0.1.361 sub-row 324B, 0.1.362 whole-row
             * 1016064B, 0.1.363 page-aligned 1019904B -- all successes=0).
             * Shrinking the copy would not have fixed the tearing anyway: this
             * writes into the buffer DCP is scanning at 60 Hz, so the CPU-copy
             * path tears by construction.  The real fix is a real flip. */
            /* No CPU publish, ever.  DCP scans the primary's own pages; the
             * only thing the full-frame copy into the inherited framebuffer
             * ever did for a scanned surface was move 23,756,544 bytes into
             * memory nothing displays, and for the surface DCP *is* scanning
             * it wrote underneath an active 60 Hz scanout -- which is why the
             * pre-DWM boot spinner came out in bands with torn rows.  The
             * flip queued below is the publish. */
            execute_status = STATUS_SUCCESS;
            if (AgxwDiagnosticsCountersEnabled(Adapter)) {
                (VOID)InterlockedIncrement(
                    &Adapter->DisplayCompatCopySkippedCount);
                (VOID)InterlockedExchange(
                    &Adapter->CddPresentDiagnosticRefreshStatus,
                    (LONG)execute_status);
            }
        }
        if (NT_SUCCESS(execute_status) && (!Adapter->G17PrimaryWriteContract || referenced)) {
            /* A standard primary-to-shadow copy has no display lease and
             * must not publish its CPU-readable destination to DCP.
             * The comment above is right that "the real fix is a real flip",
             * and this is where to ask for one.  A blt present does not change
             * the primary address, so dxgkrnl calls
             * DxgkDdiSetVidPnSourceAddress only at mode set (measured
             * DISPLAY_SCANOUT presents=2/2 against CDD_PRESENT executed=69)
             * and DCP never re-reads the primary.  Queue a flip of the SAME
             * allocation: the flip worker's GetOrMapSurface hits the surface
             * cache, and that path already refreshes a fallback-backed
             * scanout surface before re-presenting.  Advisory -- it never
             * fails the present. */
            PHYSICAL_ADDRESS flip_address;

            flip_address.QuadPart =
                (LONGLONG)record->DestinationApertureOffset;
            NTSTATUS flip_status = AgxwDisplayQueueFlipForBlt(
                Adapter, record->DestinationAllocation, flip_address);
            if (Adapter->G17PrimaryWriteContract)
                execute_status = flip_status;
        }
        if (referenced) {
            AgxwDereferenceDisplayAllocation(
                Adapter, destination_view.Allocation);
        }
        if (NT_SUCCESS(execute_status)) {
            if (AgxwDiagnosticsCountersEnabled(Adapter)) {
                (VOID)InterlockedIncrement(
                    &Adapter->CddPresentPacketExecutedCount);
            }
            (VOID)InterlockedExchange(
                &record->State, AGXW_CDD_DMA_STATE_PATCHED);
            record_terminal = TRUE;
        } else {
            if (AgxwDiagnosticsCountersEnabled(Adapter)) {
                (VOID)InterlockedIncrement(
                    &Adapter->CddPresentFailureCount);
            }
            (VOID)InterlockedExchange(
                &record->State, AGXW_CDD_DMA_STATE_FAILED);
            failure_recorded = TRUE;
        }
        /* record->Status is the shared terminal the runtime reads: functional,
         * never gated.  CddPresentLastStatus is the adapter's census copy. */
        (VOID)InterlockedExchange(
            &record->Status, (LONG)execute_status);
        if (AgxwDiagnosticsCountersEnabled(Adapter)) {
            (VOID)InterlockedExchange(
                &Adapter->CddPresentLastStatus, (LONG)execute_status);
        }
    }

    /* This packet is a bounded CPU copy/fill request; no GPU command buffer
     * is submitted. A malformed record or a failed compatibility copy is a
     * dropped frame, not evidence of a GPU MMU/engine fault. Preserve the
     * private-record terminal where its header is recognizable, retain the
     * adapter failure census for every rejected shape, and always retire the
     * scheduler packet with a normal DMA_COMPLETED terminal. The .303 live
     * WDDM2 shape carries the same 0x460-byte record in both private-size
     * fields, while older source-backed paths report zero UMD-private bytes. */
    if (!rollover_packet && !record_terminal && !failure_recorded) {
        execute_status = STATUS_INVALID_PARAMETER;
        if (record_packet && record->Magic == AGXW_CDD_DMA_MAGIC &&
            record->Version == AGXW_CDD_DMA_VERSION &&
            record->StructSize == sizeof(*record)) {
            (VOID)InterlockedExchange(
                &record->State, AGXW_CDD_DMA_STATE_FAILED);
            (VOID)InterlockedExchange(
                &record->Status, (LONG)execute_status);
        }
        (VOID)InterlockedIncrement(&Adapter->CddPresentFailureCount);
        (VOID)InterlockedExchange(
            &Adapter->CddPresentLastStatus, (LONG)execute_status);
    }

    /* The Present allocation references retain the GDI context through this
     * callback. Revalidate its adapter/device ownership under DeviceLock and
     * publish exactly one asynchronous scheduler terminal. CPU-only record
     * failures retire normally; only inability to own/queue that terminal is
     * poisonous. No accepted Present can leak an error status across
     * SubmitCommandVirtual's bugcheck-fatal boundary. */
    KeEnterCriticalRegion();
    ExAcquirePushLockExclusive(&Adapter->DeviceLock);
    if (!AgxwSubmitCddContextValid(Adapter, context)) {
        status = STATUS_INVALID_HANDLE;
        goto unlock;
    }
    (void)InterlockedIncrement(&Adapter->SubmissionPublicationInFlight);
    status = AgxwCompletionEnqueueImmediateFence(
        Adapter, Submit->SubmissionFenceId, FALSE) ?
             STATUS_SUCCESS : STATUS_DEVICE_BUSY;
    if (AgxwCompletionPublicationRelease(Adapter) < 0) {
        (void)InterlockedExchange(
            &Adapter->SubmissionPublicationInFlight, 0);
        AgxwSubmitNotePoison(Adapter, 13);
        status = STATUS_DEVICE_HARDWARE_ERROR;
    }
unlock:
    ExReleasePushLockExclusive(&Adapter->DeviceLock);
    KeLeaveCriticalRegion();
    return status;
}

/* C2 (FAILURE-MODES-user-present-path.md): a present packet that is not a
 * valid system GDI context's (the CDD handler keeps those) and neither Paging
 * nor ContextSwitch (the scheduler handler's): agxw_submit_user_present_classify.
 * Nothing in it is executed: our Present writes no DMA bytes, and bytes that
 * are there anyway are counted, not run. Its fence is queued with the other
 * CPU-completed fences, whose drain holds it behind every older G17 fence and
 * whose notify never reports it twice (Completion.c, the legacy drain and
 * AgxwCompletionSynchronizedNotify): never before GPU work that may still be
 * writing memory. G17 backends only: that hold exists only there. Handled
 * means the caller returns success; a status other than success here means
 * the fence could not be queued and the caller poisons the adapter. */
static NTSTATUS AgxwSubmitUserPresentPacket(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const DXGKARG_SUBMITCOMMANDVIRTUAL *Submit,
    _Out_ BOOLEAN *Handled)
{
    PAGXW_CONTEXT context;
    uint32_t kind;
    NTSTATUS status;

    if (Handled != NULL)
        *Handled = FALSE;
    if (Adapter == NULL || Submit == NULL || Handled == NULL ||
        !AgxwUsesAgx3Backend(Adapter))
        return STATUS_SUCCESS;
    context = (PAGXW_CONTEXT)Submit->hContext;
    kind = agxw_submit_user_present_classify(
        (uint32_t)Submit->Flags.Value,
        AgxwSubmitCddContextValid(Adapter, context) ? 1 : 0,
        (uint64_t)Submit->DmaBufferSize);
    if (kind == AGXW_USER_PRESENT_NOT_OURS)
        return STATUS_SUCCESS;
    *Handled = TRUE;

    /* Execute user-context Blt presents (DXGI_SWAP_EFFECT_DISCARD / SEQUENTIAL
     * into DWM's window redirection surface) before retiring the scheduler
     * fence. Reject RedirectedPresent packets, validate the context, verify and
     * consume the single-use kernel auth table entry created by AgxwPresent,
     * and wait for any older held G17 render fences before the CPU copy.
     * Transient copy failures still retire the fence cleanly so
     * SubmitCommandVirtual never triggers 0x119. */
    if (KeGetCurrentIrql() == PASSIVE_LEVEL &&
        Submit->Flags.Present &&
        !Submit->Flags.RedirectedPresent &&
        !Submit->Flags.Flip &&
        !Submit->Flags.FlipWithNoWait &&
        context != NULL &&
        context->Magic == AGXW_CONTEXT_MAGIC &&
        context->Adapter == Adapter &&
        context->Device != NULL &&
        context->Device->Magic == AGXW_DEVICE_MAGIC &&
        context->Device->Adapter == Adapter &&
        !context->Device->SystemDevice &&
        Submit->pDmaBufferPrivateData != NULL &&
        Submit->DmaBufferPrivateDataSize >= sizeof(AGXW_CDD_DMA_PRIVATE)) {
        PAGXW_CDD_DMA_PRIVATE blt_record =
            (PAGXW_CDD_DMA_PRIVATE)Submit->pDmaBufferPrivateData;
        if (blt_record->Magic == AGXW_USER_BLT_DMA_MAGIC &&
            blt_record->Version == AGXW_CDD_DMA_VERSION &&
            blt_record->StructSize == sizeof(*blt_record) &&
            (blt_record->Flags & AGXW_CDD_DMA_FLAG_BLT) != 0u &&
            blt_record->Color != 0u &&
            blt_record->RectCount != 0u &&
            blt_record->RectCount <= AGXW_CDD_PRESENT_MAX_RECTS &&
            blt_record->SourceAllocation != NULL &&
            blt_record->DestinationAllocation != NULL) {
            BOOLEAN authenticated = FALSE;

            KeEnterCriticalRegion();
            ExAcquirePushLockExclusive(&Adapter->DeviceLock);
            for (ULONG idx = 0u; idx < AGXW_USER_BLT_AUTH_SLOTS; idx++) {
                struct _AGXW_USER_BLT_AUTH_ENTRY *e =
                    &Adapter->UserBltAuthSlots[idx];
                if (e->InUse &&
                    e->Token == blt_record->Color &&
                    e->ContextHandle == (HANDLE)context &&
                    e->SourceAllocation == blt_record->SourceAllocation &&
                    e->DestinationAllocation == blt_record->DestinationAllocation &&
                    e->SourceApertureOffset == blt_record->SourceApertureOffset &&
                    e->DestinationApertureOffset ==
                        blt_record->DestinationApertureOffset &&
                    e->SourceVirtualAddress == blt_record->SourceVirtualAddress &&
                    e->DestinationVirtualAddress ==
                        blt_record->DestinationVirtualAddress &&
                    e->Flags == blt_record->Flags) {
                    e->InUse = FALSE;
                    authenticated = TRUE;
                    break;
                }
            }
            ExReleasePushLockExclusive(&Adapter->DeviceLock);
            KeLeaveCriticalRegion();

            if (authenticated &&
                InterlockedCompareExchange(
                    &blt_record->State, AGXW_CDD_DMA_STATE_FAILED,
                    AGXW_CDD_DMA_STATE_BUILT) == AGXW_CDD_DMA_STATE_BUILT) {
                HANDLE kmd_proc = context->Device->KmdProcess;
                uint32_t vm_id = context->Device->VmId;
                ULONGLONG wait_deadline =
                    KeQueryInterruptTime() + 20000000ULL; /* 2 s cap */
                NTSTATUS blt_status;

                /* Drain older held G17 GPU work before CPU-reading source /
                 * CPU-writing destination so the Blt never races GPU writes.
                 * Use AgxwG17RenderWaitFenceClear so replay on CompletionThread
                 * (via PreemptHeldSubmitList) services G17 directly instead of
                 * self-deadlocking for 2 s, and off-worker callers sleep on
                 * WorkRetiredEvent instead of busy-spinning. */
                AgxwG17RenderWaitFenceClear(
                    Adapter, Submit->SubmissionFenceId, wait_deadline);

                blt_status = AgxwExecuteUserBltPresent(
                    Adapter, kmd_proc, vm_id, blt_record);
                (VOID)InterlockedExchange(&blt_record->Status, (LONG)blt_status);
                (VOID)InterlockedExchange(
                    &blt_record->State,
                    NT_SUCCESS(blt_status) ? AGXW_CDD_DMA_STATE_PATCHED
                                           : AGXW_CDD_DMA_STATE_FAILED);
            }
        }
    }

    KeEnterCriticalRegion();
    ExAcquirePushLockExclusive(&Adapter->DeviceLock);
    (void)InterlockedIncrement(&Adapter->SubmissionPublicationInFlight);
    status = AgxwCompletionEnqueueImmediateFence(
        Adapter, Submit->SubmissionFenceId, FALSE) ?
             STATUS_SUCCESS : STATUS_DEVICE_BUSY;
    if (AgxwCompletionPublicationRelease(Adapter) < 0) {
        (void)InterlockedExchange(
            &Adapter->SubmissionPublicationInFlight, 0);
        AgxwSubmitNotePoison(Adapter, 13);
        status = STATUS_DEVICE_HARDWARE_ERROR;
    }
    AgxwG17RenderJournalPresentPacket(
        Adapter, (LONG)status,
        ((ULONG)Submit->Flags.Value & 0xffffu) | (kind << 16) |
            (context != NULL ? (1u << 24) : 0u),
        ((ULONGLONG)Submit->SubmissionFenceId << 32) |
            ((ULONGLONG)(Submit->DmaBufferSize > 0xffffu ? 0xffffu : Submit->DmaBufferSize)
             << 16) |
            (ULONGLONG)(Submit->DmaBufferUmdPrivateDataSize > 0xffffu
                            ? 0xffffu
                            : Submit->DmaBufferUmdPrivateDataSize));
    ExReleasePushLockExclusive(&Adapter->DeviceLock);
    KeLeaveCriticalRegion();
    return status;
}

_Use_decl_annotations_
BOOLEAN AgxwSubmitDrainGateAcquire(PAGXW_ADAPTER Adapter)
{
    if (Adapter == NULL || InterlockedCompareExchange(
            &Adapter->SubmitStopping, 0, 0) != 0 ||
        !AgxwTdrSubmitAdmissionOpen(Adapter))
        return FALSE;
    (void)InterlockedIncrement(&Adapter->SubmitInFlight);
    /* Pair the pre-increment test with stop's publish-then-drain sequence. */
    if (InterlockedCompareExchange(
            &Adapter->SubmitStopping, 0, 0) != 0 ||
        !AgxwTdrSubmitAdmissionOpen(Adapter)) {
        (void)InterlockedDecrement(&Adapter->SubmitInFlight);
        return FALSE;
    }
    return TRUE;
}

_Use_decl_annotations_
VOID AgxwSubmitDrainGateRelease(PAGXW_ADAPTER Adapter)
{
    if (Adapter != NULL)
        (void)InterlockedDecrement(&Adapter->SubmitInFlight);
}

_Use_decl_annotations_
ULONG AgxwSubmitPreemptAdmissionClose(PAGXW_ADAPTER Adapter)
{
    LONG64 observed;

    if (Adapter == NULL)
        return 0u;
    for (;;) {
        ULONGLONG next;

        observed = InterlockedCompareExchange64(
            &Adapter->PreemptAdmissionRundown, 0, 0);
        next = agxw_preempt_admission_close((ULONGLONG)observed);
        if (InterlockedCompareExchange64(
                &Adapter->PreemptAdmissionRundown, (LONG64)next,
                observed) == observed) {
            (void)InterlockedIncrement(
                &Adapter->PreemptAdmissionCloseCount);
            KeMemoryBarrier();
            return agxw_preempt_admission_epoch(next);
        }
    }
}

_Use_decl_annotations_
BOOLEAN AgxwSubmitPreemptAdmissionAcquire(
    PAGXW_ADAPTER Adapter, ULONG *Epoch)
{
    LONG64 observed;

    if (Epoch != NULL)
        *Epoch = 0u;
    if (Adapter == NULL || Epoch == NULL)
        return FALSE;
    for (;;) {
        ULONGLONG desired;

        observed = InterlockedCompareExchange64(
            &Adapter->PreemptAdmissionRundown, 0, 0);
        desired = agxw_preempt_admission_acquire((ULONGLONG)observed);
        if (InterlockedCompareExchange64(
                &Adapter->PreemptAdmissionRundown, (LONG64)desired,
                observed) != observed)
            continue;
        *Epoch = agxw_preempt_admission_epoch((ULONGLONG)observed);
        if (!agxw_preempt_admission_is_closed((ULONGLONG)observed)) {
            (void)InterlockedIncrement(
                &Adapter->PreemptAdmissionAcquireCount);
            return TRUE;
        }
        return FALSE;
    }
}

static VOID AgxwSubmitPreemptAdmissionReleaseInternal(
    PAGXW_ADAPTER Adapter, BOOLEAN WakeOnZero)
{
    LONG64 observed;

    if (Adapter == NULL)
        return;
    for (;;) {
        ULONGLONG desired;

        observed = InterlockedCompareExchange64(
            &Adapter->PreemptAdmissionRundown, 0, 0);
        if (agxw_preempt_admission_references((ULONGLONG)observed) == 0u) {
            (void)InterlockedIncrement(
                &Adapter->PreemptTransactionInvariantFailures);
            return;
        }
        desired = agxw_preempt_admission_release((ULONGLONG)observed);
        if (InterlockedCompareExchange64(
                &Adapter->PreemptAdmissionRundown, (LONG64)desired,
                observed) != observed)
            continue;
        if (WakeOnZero &&
            agxw_preempt_admission_references(desired) == 0u &&
            agxw_preempt_admission_is_closed(desired)) {
            (void)InterlockedIncrement(
                &Adapter->PreemptAdmissionReleaseWakeCount);
            (void)AgxwCompletionKickSchedulerWorker(Adapter);
        }
        return;
    }
}

_Use_decl_annotations_
VOID AgxwSubmitPreemptAdmissionRelease(PAGXW_ADAPTER Adapter)
{
    AgxwSubmitPreemptAdmissionReleaseInternal(Adapter, TRUE);
}

static VOID AgxwSubmitPreemptAdmissionReleaseNoWake(
    PAGXW_ADAPTER Adapter)
{
    AgxwSubmitPreemptAdmissionReleaseInternal(Adapter, FALSE);
}

_Use_decl_annotations_
ULONG AgxwSubmitPreemptAdmissionReferenceCount(PAGXW_ADAPTER Adapter)
{
    LONG64 state;

    if (Adapter == NULL)
        return 0u;
    state = InterlockedCompareExchange64(
        &Adapter->PreemptAdmissionRundown, 0, 0);
    return agxw_preempt_admission_references((ULONGLONG)state);
}

_Use_decl_annotations_
BOOLEAN AgxwSubmitPreemptAdmissionIsClosed(PAGXW_ADAPTER Adapter)
{
    LONG64 state;

    if (Adapter == NULL)
        return FALSE;
    state = InterlockedCompareExchange64(
        &Adapter->PreemptAdmissionRundown, 0, 0);
    return agxw_preempt_admission_is_closed((ULONGLONG)state) ? TRUE : FALSE;
}

_Use_decl_annotations_
BOOLEAN AgxwSubmitPreemptAdmissionReopen(
    PAGXW_ADAPTER Adapter, ULONG BoundaryEpoch)
{
    LONG64 observed;

    if (Adapter == NULL)
        return FALSE;
    observed = InterlockedCompareExchange64(
        &Adapter->PreemptAdmissionRundown, 0, 0);
    for (;;) {
        ULONGLONG state = (ULONGLONG)observed;
        ULONGLONG desired;

        if (!agxw_preempt_admission_can_reopen(
                state, BoundaryEpoch,
                InterlockedCompareExchange(
                    &Adapter->PreemptHeldSubmitCount, 0, 0) == 0))
            return FALSE;
        desired = agxw_preempt_admission_reopen(state);
        observed = InterlockedCompareExchange64(
            &Adapter->PreemptAdmissionRundown, (LONG64)desired,
            observed);
        if ((ULONGLONG)observed == state) {
            (void)InterlockedIncrement(
                &Adapter->PreemptTransactionReopenCount);
            KeMemoryBarrier();
            (void)AgxwCompletionKickSchedulerWorker(Adapter);
            return TRUE;
        }
    }
}

_Use_decl_annotations_
VOID AgxwSubmitFenceDependencyInitialize(PAGXW_ADAPTER Adapter)
{
    if (Adapter == NULL)
        return;
    KeInitializeSpinLock(&Adapter->FenceDependencyLock);
    InitializeListHead(&Adapter->FenceDependencyList);
    InitializeListHead(&Adapter->PreemptHeldSubmitList);
    (void)InterlockedExchange(&Adapter->FenceDependencyPendingCount, 0);
    (void)InterlockedExchange(&Adapter->FenceDependencyPumpGeneration, 0);
    (void)InterlockedExchange(&Adapter->PreemptHeldSubmitCount, 0);
    (void)InterlockedExchange64(&Adapter->PreemptAdmissionRundown, 0);
}

_Use_decl_annotations_
BOOLEAN AgxwSubmitFenceDependencyContextIdle(
    PAGXW_ADAPTER Adapter, PAGXW_CONTEXT Context)
{
    KIRQL old_irql;
    BOOLEAN idle;

    if (Adapter == NULL || Context == NULL)
        return FALSE;
    KeAcquireSpinLock(&Adapter->FenceDependencyLock, &old_irql);
    idle = Context->FenceDependencyHead == NULL &&
           Context->FenceDependencyTail == NULL &&
           !Context->FenceDependencyActive;
    KeReleaseSpinLock(&Adapter->FenceDependencyLock, old_irql);
    return idle;
}

static BOOLEAN AgxwSubmitIsOrderedPacket(
    const DXGKARG_SUBMITCOMMANDVIRTUAL *Submit)
{
    const struct agxw_submit_private *private_data;

    if (Submit == NULL || Submit->Flags.Value != 0u ||
        Submit->pDmaBufferPrivateData == NULL ||
        Submit->DmaBufferUmdPrivateDataSize <
            sizeof(struct agxw_submit_private))
        return FALSE;
    private_data = (const struct agxw_submit_private *)
        Submit->pDmaBufferPrivateData;
    return private_data->version == AGXW_SUBMIT_PRIVATE_VERSION_V3 ||
           private_data->version == AGXW_SUBMIT_PRIVATE_VERSION_V4 ||
           private_data->version == AGXW_SUBMIT_PRIVATE_VERSION_V5 ||
           private_data->version == AGXW_SUBMIT_PRIVATE_VERSION_V6;
}

static NTSTATUS AgxwSubmitFenceDependencyResolveContext(
    PAGXW_ADAPTER Adapter,
    const DXGKARG_SUBMITCOMMANDVIRTUAL *Submit,
    PAGXW_CONTEXT *Context)
{
    AGXW_SUBMIT_CONTEXT_VIEW view;
    PAGXW_CONTEXT context;
    NTSTATUS status;

    if (Context != NULL)
        *Context = NULL;
    if (Adapter == NULL || Submit == NULL || Context == NULL)
        return STATUS_INVALID_PARAMETER;
    status = AgxwSubmitArgumentsValidate(Adapter, Submit);
    if (!NT_SUCCESS(status) || agxw_submit_private_validate(
            (const struct agxw_submit_private *)
                Submit->pDmaBufferPrivateData,
            Submit->DmaBufferUmdPrivateDataSize) != 0)
        return STATUS_INVALID_PARAMETER;
    context = (PAGXW_CONTEXT)Submit->hContext;
    RtlZeroMemory(&view, sizeof(view));
    KeEnterCriticalRegion();
    ExAcquirePushLockExclusive(&Adapter->DeviceLock);
    status = AgxwResolveSubmitContextLocked(
        Submit->hContext, Adapter, &view);
    if (NT_SUCCESS(status) &&
        (context->Magic != AGXW_CONTEXT_MAGIC ||
         context->Adapter != Adapter || context->SystemContext ||
         context->InternalContext))
        status = STATUS_INVALID_HANDLE;
    ExReleasePushLockExclusive(&Adapter->DeviceLock);
    KeLeaveCriticalRegion();
    if (NT_SUCCESS(status))
        *Context = context;
    return status;
}

static int AgxwSubmitFenceDependencyRead(
    void *Context, uint64_t GpuVa, uint64_t *Value)
{
    PAGXW_SUBMIT_FENCE_READ_CONTEXT context =
        (PAGXW_SUBMIT_FENCE_READ_CONTEXT)Context;
    uint64_t failure_va = 0u;
    NTSTATUS status;

    if (context == NULL || context->Adapter == NULL || Value == NULL)
        return -1;
    /* CPU signals must be gathered into a fallback shadow before it is read;
     * a GPU-dirty shadow is already authoritative and the gather helper leaves
     * it untouched.  Direct leaves receive the matching DMA cache clean. */
    status = AgxwSubmitApplyShadowRangeLocked(
        context->Adapter, &context->Source, GpuVa, sizeof(*Value),
        AGXW_SUBMIT_SHADOW_SYNC_TO_GPU);
    if (!NT_SUCCESS(status))
        return -1;
    return agxw_dma_copy_from_gpu(
               &context->Source, GpuVa, Value, sizeof(*Value),
               &failure_va) == AGXW_DMA_COPY_OK ? 0 : -1;
}

static int AgxwSubmitFenceDependencyEvaluate(
    PAGXW_ADAPTER Adapter,
    const DXGKARG_SUBMITCOMMANDVIRTUAL *Submit)
{
    AGXW_SUBMIT_FENCE_READ_CONTEXT read_context;
    AGXW_SUBMIT_CONTEXT_VIEW view;
    NTSTATUS status;
    int result;

    if (Adapter == NULL || Submit == NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL)
        return AGXW_SUBMIT_FENCE_ERR_ARGUMENT;
    RtlZeroMemory(&read_context, sizeof(read_context));
    RtlZeroMemory(&view, sizeof(view));
    KeEnterCriticalRegion();
    ExAcquirePushLockExclusive(&Adapter->DeviceLock);
    if (Adapter->Stopping || !Adapter->Started ||
        !Adapter->HardwarePrepared || !Adapter->FirmwareBooted ||
        !Adapter->ResourceContractValid ||
        !Adapter->ContextBackendInstalled ||
        Adapter->ResourceInventory.ranges[
            NTASI_AGX_RESOURCE_TTBS].start == 0u) {
        result = AGXW_SUBMIT_FENCE_ERR_READ;
        goto unlock;
    }
    status = AgxwResolveSubmitContextLocked(
        Submit->hContext, Adapter, &view);
    if (!NT_SUCCESS(status)) {
        result = AGXW_SUBMIT_FENCE_ERR_READ;
        goto unlock;
    }
    read_context.Adapter = Adapter;
    read_context.Physical.Adapter = Adapter;
    read_context.Physical.VmId = view.VmId;
    read_context.Source.read64 = AgxwSubmitRead64;
    read_context.Source.read = AgxwSubmitReadPhysical;
    read_context.Source.context = &read_context.Physical;
    read_context.Source.ttbat_physical =
        Adapter->ResourceInventory.ranges[
            NTASI_AGX_RESOURCE_TTBS].start;
    read_context.Source.vm_id = view.VmId;
    result = agxw_submit_fence_waits_ready(
        (const struct agxw_submit_private *)
            Submit->pDmaBufferPrivateData,
        Submit->DmaBufferUmdPrivateDataSize,
        AgxwSubmitFenceDependencyRead, &read_context);
unlock:
    ExReleasePushLockExclusive(&Adapter->DeviceLock);
    KeLeaveCriticalRegion();
    return result;
}

static PAGXW_FENCE_DEPENDENCY_SUBMIT
AgxwSubmitFenceDependencyAllocate(
    PAGXW_CONTEXT Context,
    const DXGKARG_SUBMITCOMMANDVIRTUAL *Submit,
    ULONG AdmissionEpoch)
{
    const SIZE_T prefix = FIELD_OFFSET(
        AGXW_FENCE_DEPENDENCY_SUBMIT, PrivateData);
    SIZE_T size;
    PAGXW_FENCE_DEPENDENCY_SUBMIT record;

    if (Context == NULL || Submit == NULL ||
        Submit->pDmaBufferPrivateData == NULL ||
        (SIZE_T)Submit->DmaBufferPrivateDataSize > SIZE_MAX - prefix)
        return NULL;
    size = prefix + (SIZE_T)Submit->DmaBufferPrivateDataSize;
    record = (PAGXW_FENCE_DEPENDENCY_SUBMIT)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, size, AGXW_SUBMIT_FENCE_QUEUE_TAG);
    if (record == NULL)
        return NULL;
    RtlZeroMemory(record, prefix);
    InitializeListHead(&record->AdapterLink);
    record->Context = Context;
    record->Submit = *Submit;
    record->AdmissionEpoch = AdmissionEpoch;
    RtlCopyMemory(
        record->PrivateData, Submit->pDmaBufferPrivateData,
        Submit->DmaBufferPrivateDataSize);
    record->Submit.pDmaBufferPrivateData = record->PrivateData;
    return record;
}

static PAGXW_PREEMPT_HELD_SUBMIT AgxwSubmitPreemptHeldAllocate(
    PAGXW_ADAPTER Adapter,
    const DXGKARG_SUBMITCOMMANDVIRTUAL *Submit, ULONG AdmissionEpoch)
{
    const SIZE_T prefix = FIELD_OFFSET(
        AGXW_PREEMPT_HELD_SUBMIT, PrivateData);
    SIZE_T size;
    PAGXW_PREEMPT_HELD_SUBMIT record;

    if (Adapter == NULL || Submit == NULL ||
        (Submit->DmaBufferPrivateDataSize != 0u &&
         Submit->pDmaBufferPrivateData == NULL) ||
        Submit->DmaBufferPrivateDataSize >
            Adapter->ContextInfoTemplate.DmaBufferPrivateDataSize ||
        (SIZE_T)Submit->DmaBufferPrivateDataSize > SIZE_MAX - prefix)
        return NULL;
    size = prefix + (SIZE_T)Submit->DmaBufferPrivateDataSize;
    record = (PAGXW_PREEMPT_HELD_SUBMIT)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, size, AGXW_SUBMIT_PREEMPT_HOLD_TAG);
    if (record == NULL)
        return NULL;
    RtlZeroMemory(record, prefix);
    InitializeListHead(&record->AdapterLink);
    record->Submit = *Submit;
    record->AdmissionEpoch = AdmissionEpoch;
    if (Submit->DmaBufferPrivateDataSize != 0u) {
        RtlCopyMemory(
            record->PrivateData, Submit->pDmaBufferPrivateData,
            Submit->DmaBufferPrivateDataSize);
        record->Submit.pDmaBufferPrivateData = record->PrivateData;
    } else {
        record->Submit.pDmaBufferPrivateData = NULL;
    }
    return record;
}

static VOID AgxwSubmitPreemptHeldFree(PAGXW_PREEMPT_HELD_SUBMIT Record)
{
    SIZE_T size;

    if (Record == NULL)
        return;
    size = FIELD_OFFSET(AGXW_PREEMPT_HELD_SUBMIT, PrivateData) +
           (SIZE_T)Record->Submit.DmaBufferPrivateDataSize;
    RtlZeroMemory(Record, size);
    ExFreePoolWithTag(Record, AGXW_SUBMIT_PREEMPT_HOLD_TAG);
}

static BOOLEAN AgxwSubmitPreemptHeldEnqueue(
    PAGXW_ADAPTER Adapter, PAGXW_PREEMPT_HELD_SUBMIT Record)
{
    KIRQL old_irql;
    BOOLEAN queued = FALSE;

    if (Adapter == NULL || Record == NULL)
        return FALSE;
    KeAcquireSpinLock(&Adapter->FenceDependencyLock, &old_irql);
    if (!Adapter->Stopping && !Adapter->PnpRetainedStop &&
        Adapter->Started && InterlockedCompareExchange(
            &Adapter->PreemptHeldSubmitCount, 0, 0) <
            (LONG)AGXW_SUBMIT_PREEMPT_HOLD_CAPACITY) {
        InsertTailList(
            &Adapter->PreemptHeldSubmitList, &Record->AdapterLink);
        (void)InterlockedIncrement(&Adapter->PreemptHeldSubmitCount);
        (void)InterlockedIncrement(&Adapter->PreemptAdmissionHeldCount);
        queued = TRUE;
    }
    KeReleaseSpinLock(&Adapter->FenceDependencyLock, old_irql);
    if (queued)
        (void)AgxwCompletionKickSchedulerWorker(Adapter);
    return queued;
}

static VOID AgxwSubmitPreemptHeldRequeueHead(
    PAGXW_ADAPTER Adapter, PAGXW_PREEMPT_HELD_SUBMIT Record)
{
    KIRQL old_irql;

    if (Adapter == NULL || Record == NULL)
        return;
    KeAcquireSpinLock(&Adapter->FenceDependencyLock, &old_irql);
    InsertHeadList(
        &Adapter->PreemptHeldSubmitList, &Record->AdapterLink);
    (void)InterlockedIncrement(&Adapter->PreemptHeldSubmitCount);
    KeReleaseSpinLock(&Adapter->FenceDependencyLock, old_irql);
}

_Use_decl_annotations_
BOOLEAN AgxwSubmitPreemptBoundaryDetach(
    PAGXW_ADAPTER Adapter, ULONG BoundaryEpoch)
{
    LIST_ENTRY discarded_dependencies;
    LIST_ENTRY discarded_held;
    PLIST_ENTRY link;
    KIRQL old_irql;
    BOOLEAN exact = TRUE;

    if (Adapter == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL ||
        AgxwSubmitPreemptAdmissionReferenceCount(Adapter) != 0u)
        return FALSE;
    InitializeListHead(&discarded_dependencies);
    InitializeListHead(&discarded_held);
    KeAcquireSpinLock(&Adapter->FenceDependencyLock, &old_irql);
    link = Adapter->FenceDependencyList.Flink;
    while (link != &Adapter->FenceDependencyList) {
        PAGXW_FENCE_DEPENDENCY_SUBMIT record = CONTAINING_RECORD(
            link, AGXW_FENCE_DEPENDENCY_SUBMIT, AdapterLink);
        PLIST_ENTRY next = link->Flink;
        PAGXW_CONTEXT context = record->Context;

        if (agxw_preempt_epoch_before(
                record->AdmissionEpoch, BoundaryEpoch)) {
            if (context == NULL || context->Magic != AGXW_CONTEXT_MAGIC ||
                context->Adapter != Adapter ||
                context->FenceDependencyHead != record ||
                context->FenceDependencyActive) {
                exact = FALSE;
                break;
            }
            RemoveEntryList(&record->AdapterLink);
            context->FenceDependencyHead = record->ContextNext;
            if (record->ContextNext == NULL)
                context->FenceDependencyTail = NULL;
            record->ContextNext = NULL;
            InsertTailList(
                &discarded_dependencies, &record->AdapterLink);
            (void)InterlockedDecrement(
                &Adapter->FenceDependencyPendingCount);
        }
        link = next;
    }
    if (exact) {
        link = Adapter->PreemptHeldSubmitList.Flink;
        while (link != &Adapter->PreemptHeldSubmitList) {
            PAGXW_PREEMPT_HELD_SUBMIT record = CONTAINING_RECORD(
                link, AGXW_PREEMPT_HELD_SUBMIT, AdapterLink);
            PLIST_ENTRY next = link->Flink;

            if (agxw_preempt_epoch_before(
                    record->AdmissionEpoch, BoundaryEpoch)) {
                RemoveEntryList(&record->AdapterLink);
                InsertTailList(&discarded_held, &record->AdapterLink);
                (void)InterlockedDecrement(
                    &Adapter->PreemptHeldSubmitCount);
            }
            link = next;
        }
    }
    KeReleaseSpinLock(&Adapter->FenceDependencyLock, old_irql);

    while (!IsListEmpty(&discarded_dependencies)) {
        PAGXW_FENCE_DEPENDENCY_SUBMIT record = CONTAINING_RECORD(
            RemoveHeadList(&discarded_dependencies),
            AGXW_FENCE_DEPENDENCY_SUBMIT, AdapterLink);

        (void)InterlockedIncrement(
            &Adapter->PreemptBoundaryDependencyDiscardCount);
        AgxwSubmitFenceDependencyFree(record);
    }
    while (!IsListEmpty(&discarded_held)) {
        PAGXW_PREEMPT_HELD_SUBMIT record = CONTAINING_RECORD(
            RemoveHeadList(&discarded_held),
            AGXW_PREEMPT_HELD_SUBMIT, AdapterLink);

        (void)InterlockedIncrement(
            &Adapter->PreemptBoundaryHeldDiscardCount);
        AgxwSubmitPreemptHeldFree(record);
    }
    if (!exact)
        (void)InterlockedIncrement(
            &Adapter->PreemptTransactionInvariantFailures);
    return exact;
}

_Use_decl_annotations_
BOOLEAN AgxwSubmitDeferredResetDiscard(PAGXW_ADAPTER Adapter)
{
    if (Adapter == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL ||
        AgxwSubmitPreemptAdmissionReferenceCount(Adapter) != 0u)
        return FALSE;

    for (;;) {
        PAGXW_FENCE_DEPENDENCY_SUBMIT dependency = NULL;
        PAGXW_PREEMPT_HELD_SUBMIT held = NULL;
        PLIST_ENTRY link;
        KIRQL old_irql;

        KeAcquireSpinLock(&Adapter->FenceDependencyLock, &old_irql);
        for (link = Adapter->FenceDependencyList.Flink;
             link != &Adapter->FenceDependencyList; link = link->Flink) {
            PAGXW_FENCE_DEPENDENCY_SUBMIT candidate = CONTAINING_RECORD(
                link, AGXW_FENCE_DEPENDENCY_SUBMIT, AdapterLink);

            if (candidate->Context != NULL &&
                candidate->Context->FenceDependencyHead == candidate &&
                !candidate->Context->FenceDependencyActive) {
                dependency = candidate;
                RemoveEntryList(&dependency->AdapterLink);
                dependency->Context->FenceDependencyHead =
                    dependency->ContextNext;
                if (dependency->ContextNext == NULL)
                    dependency->Context->FenceDependencyTail = NULL;
                dependency->ContextNext = NULL;
                (void)InterlockedDecrement(
                    &Adapter->FenceDependencyPendingCount);
                break;
            }
        }
        if (dependency == NULL && InterlockedCompareExchange(
                &Adapter->FenceDependencyPendingCount, 0, 0) == 0 &&
            !IsListEmpty(&Adapter->PreemptHeldSubmitList)) {
            held = CONTAINING_RECORD(
                RemoveHeadList(&Adapter->PreemptHeldSubmitList),
                AGXW_PREEMPT_HELD_SUBMIT, AdapterLink);
            (void)InterlockedDecrement(&Adapter->PreemptHeldSubmitCount);
        }
        KeReleaseSpinLock(&Adapter->FenceDependencyLock, old_irql);
        if (dependency != NULL) {
            AgxwSubmitFenceDependencyFree(dependency);
            continue;
        }
        if (held != NULL) {
            AgxwSubmitPreemptHeldFree(held);
            continue;
        }
        return InterlockedCompareExchange(
                   &Adapter->FenceDependencyPendingCount, 0, 0) == 0 &&
               InterlockedCompareExchange(
                   &Adapter->PreemptHeldSubmitCount, 0, 0) == 0;
    }
}

_Use_decl_annotations_
ULONG AgxwSubmitPreemptHeldPump(PAGXW_ADAPTER Adapter)
{
    PAGXW_PREEMPT_HELD_SUBMIT record = NULL;
    KIRQL old_irql;
    ULONG transaction_epoch;
    ULONG epoch;
    NTSTATUS status;

    if (Adapter == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL ||
        InterlockedCompareExchange(
            &Adapter->PreemptTransactionState, 0, 0) !=
                AGXW_PREEMPT_TRANSACTION_REPLAYING ||
        !AgxwSubmitDrainGateAcquire(Adapter))
        return 0u;
    transaction_epoch = (ULONG)InterlockedCompareExchange(
        &Adapter->PreemptTransactionEpoch, 0, 0);
    if (!AgxwSubmitPreemptAdmissionAcquire(Adapter, &epoch)) {
        if (epoch != transaction_epoch) {
            /* A newer close won after the prior FIFO became empty.  Its DDI
             * enqueue owns the next boundary; do not replay its held work
             * under the completed epoch. */
            AgxwSubmitPreemptAdmissionReleaseNoWake(Adapter);
            (void)InterlockedExchange(
                &Adapter->PreemptTransactionState,
                AGXW_PREEMPT_TRANSACTION_DRAINING);
            AgxwSubmitDrainGateRelease(Adapter);
            return 0u;
        }
    } else {
        /* REPLAYING is an admission-closed phase.  Observing open means the
         * state machine reopened before its held FIFO was staged. */
        AgxwSubmitPreemptAdmissionReleaseNoWake(Adapter);
        (void)InterlockedIncrement(
            &Adapter->PreemptTransactionInvariantFailures);
        (void)InterlockedExchange(&Adapter->CompletionPoisoned, 1);
        AgxwSubmitDrainGateRelease(Adapter);
        return 0u;
    }
    KeAcquireSpinLock(&Adapter->FenceDependencyLock, &old_irql);
    if (!IsListEmpty(&Adapter->PreemptHeldSubmitList)) {
        record = CONTAINING_RECORD(
            RemoveHeadList(&Adapter->PreemptHeldSubmitList),
            AGXW_PREEMPT_HELD_SUBMIT, AdapterLink);
        (void)InterlockedDecrement(&Adapter->PreemptHeldSubmitCount);
    }
    KeReleaseSpinLock(&Adapter->FenceDependencyLock, old_irql);
    if (record == NULL) {
        AgxwSubmitPreemptAdmissionReleaseNoWake(Adapter);
        if (AgxwSubmitPreemptAdmissionReopen(
                Adapter, transaction_epoch)) {
            (void)InterlockedExchange(
                &Adapter->PreemptTransactionState,
                AGXW_PREEMPT_TRANSACTION_DRAINING);
        }
        AgxwSubmitDrainGateRelease(Adapter);
        return 0u;
    }
    if (record->AdmissionEpoch != transaction_epoch) {
        ULONG record_epoch = record->AdmissionEpoch;

        AgxwSubmitPreemptHeldRequeueHead(Adapter, record);
        record = NULL;
        if (agxw_preempt_epoch_before(
                transaction_epoch, record_epoch)) {
            /* A newer preempt closed while this replay owner held its old
             * epoch reference.  Hand the untouched record to that boundary. */
            (void)InterlockedExchange(
                &Adapter->PreemptTransactionState,
                AGXW_PREEMPT_TRANSACTION_DRAINING);
        } else {
            (void)InterlockedIncrement(
                &Adapter->PreemptTransactionInvariantFailures);
            (void)InterlockedExchange(&Adapter->CompletionPoisoned, 1);
        }
    } else {
        status = AgxwSubmitCommandVirtualAdmitted(
            Adapter, &record->Submit, transaction_epoch, TRUE);
        if (status == STATUS_RETRY) {
            /* The completion worker thread cannot sleep on the shadow gate
             * because only this thread drains the completion that releases it.
             * Requeue at the head and resume once the gate frees. */
            AgxwSubmitPreemptHeldRequeueHead(Adapter, record);
            record = NULL;
            AgxwSubmitPreemptAdmissionReleaseNoWake(Adapter);
            AgxwSubmitDrainGateRelease(Adapter);
            if (InterlockedCompareExchange(
                    &Adapter->AllocationShadowSubmissionOwned, 0, 0) == 0)
                (void)AgxwCompletionKickSchedulerWorker(Adapter);
            return 0u;
        }
        if (!NT_SUCCESS(status))
            AgxwSubmitFenceDependencyFaultAccepted(
                Adapter, record->Submit.SubmissionFenceId);
    }
    if (record != NULL)
        AgxwSubmitPreemptHeldFree(record);
    AgxwSubmitPreemptAdmissionReleaseNoWake(Adapter);
    if (record != NULL && InterlockedCompareExchange(
            &Adapter->PreemptHeldSubmitCount, 0, 0) == 0 &&
        AgxwSubmitPreemptAdmissionReopen(
            Adapter, transaction_epoch)) {
        (void)InterlockedExchange(
            &Adapter->PreemptTransactionState,
            AGXW_PREEMPT_TRANSACTION_DRAINING);
    }
    AgxwSubmitDrainGateRelease(Adapter);
    if (InterlockedCompareExchange(
            &Adapter->PreemptHeldSubmitCount, 0, 0) > 0)
        (void)AgxwCompletionKickSchedulerWorker(Adapter);
    return 1u;
}

static VOID AgxwSubmitFenceDependencyFree(
    PAGXW_FENCE_DEPENDENCY_SUBMIT Record)
{
    SIZE_T size;

    if (Record == NULL)
        return;
    size = FIELD_OFFSET(AGXW_FENCE_DEPENDENCY_SUBMIT, PrivateData) +
           (SIZE_T)Record->Submit.DmaBufferPrivateDataSize;
    RtlZeroMemory(Record, size);
    ExFreePoolWithTag(Record, AGXW_SUBMIT_FENCE_QUEUE_TAG);
}

static BOOLEAN AgxwSubmitFenceDependencyClaimFast(
    PAGXW_ADAPTER Adapter, PAGXW_CONTEXT Context)
{
    KIRQL old_irql;
    BOOLEAN claimed = FALSE;

    KeAcquireSpinLock(&Adapter->FenceDependencyLock, &old_irql);
    if (Context->Magic == AGXW_CONTEXT_MAGIC &&
        Context->Adapter == Adapter &&
        Context->FenceDependencyHead == NULL &&
        !Context->FenceDependencyActive) {
        Context->FenceDependencyActive = TRUE;
        claimed = TRUE;
    }
    KeReleaseSpinLock(&Adapter->FenceDependencyLock, old_irql);
    return claimed;
}

static VOID AgxwSubmitFenceDependencyReleaseActive(
    PAGXW_ADAPTER Adapter, PAGXW_CONTEXT Context)
{
    KIRQL old_irql;

    KeAcquireSpinLock(&Adapter->FenceDependencyLock, &old_irql);
    if (Context->Magic == AGXW_CONTEXT_MAGIC && Context->Adapter == Adapter)
        Context->FenceDependencyActive = FALSE;
    KeReleaseSpinLock(&Adapter->FenceDependencyLock, old_irql);
}

static BOOLEAN AgxwSubmitFenceDependencyEnqueue(
    PAGXW_ADAPTER Adapter, PAGXW_FENCE_DEPENDENCY_SUBMIT Record,
    BOOLEAN AtContextHead, BOOLEAN ReleaseActive)
{
    PAGXW_CONTEXT context;
    KIRQL old_irql;
    BOOLEAN queued = FALSE;

    if (Adapter == NULL || Record == NULL || Record->Context == NULL)
        return FALSE;
    context = Record->Context;
    KeAcquireSpinLock(&Adapter->FenceDependencyLock, &old_irql);
    if (context->Magic == AGXW_CONTEXT_MAGIC &&
        context->Adapter == Adapter) {
        if (AtContextHead) {
            Record->ContextNext = context->FenceDependencyHead;
            context->FenceDependencyHead = Record;
            if (context->FenceDependencyTail == NULL)
                context->FenceDependencyTail = Record;
            InsertHeadList(&Adapter->FenceDependencyList,
                           &Record->AdapterLink);
        } else {
            Record->ContextNext = NULL;
            if (context->FenceDependencyTail != NULL)
                context->FenceDependencyTail->ContextNext = Record;
            else
                context->FenceDependencyHead = Record;
            context->FenceDependencyTail = Record;
            InsertTailList(&Adapter->FenceDependencyList,
                           &Record->AdapterLink);
        }
        if (ReleaseActive)
            context->FenceDependencyActive = FALSE;
        (void)InterlockedIncrement(
            &Adapter->FenceDependencyPendingCount);
        queued = TRUE;
    }
    KeReleaseSpinLock(&Adapter->FenceDependencyLock, old_irql);
    if (queued)
        (void)AgxwCompletionKickFenceDependencies(Adapter);
    return queued;
}

static VOID AgxwSubmitFenceDependencyFaultAccepted(
    PAGXW_ADAPTER Adapter, UINT SubmissionFenceId)
{
    (void)InterlockedIncrement(&Adapter->FenceDependencyFaultCount);
    if (!AgxwCompletionEnqueueImmediateFence(
            Adapter, SubmissionFenceId, TRUE)) {
        AgxwSubmitNotePoison(Adapter, 26);
        (void)InterlockedExchange(&Adapter->CompletionPoisoned, 1);
    }
}

_Use_decl_annotations_
ULONG AgxwSubmitFenceDependencyPump(PAGXW_ADAPTER Adapter)
{
    const ULONG budget = AGXW_MAX_FENCE_DEPENDENCIES_PER_SUBMIT;
    LONG generation;
    ULONG processed = 0u;

    if (Adapter == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL ||
        InterlockedCompareExchange(
            &Adapter->FenceDependencyPendingCount, 0, 0) <= 0 ||
        AgxwSubmitPreemptAdmissionIsClosed(Adapter) ||
        !AgxwSubmitDrainGateAcquire(Adapter))
        return 0u;
    (void)InterlockedIncrement(&Adapter->FenceDependencyPumpCount);
    generation = InterlockedIncrement(
        &Adapter->FenceDependencyPumpGeneration);
    if (generation == 0)
        generation = InterlockedIncrement(
            &Adapter->FenceDependencyPumpGeneration);

    while (processed < budget) {
        PAGXW_FENCE_DEPENDENCY_SUBMIT record = NULL;
        PLIST_ENTRY link;
        KIRQL old_irql;
        ULONG admission_epoch;
        int gate;
        BOOLEAN removed = FALSE;

        if (!AgxwSubmitPreemptAdmissionAcquire(
                Adapter, &admission_epoch)) {
            AgxwSubmitPreemptAdmissionReleaseNoWake(Adapter);
            break;
        }
        KeAcquireSpinLock(&Adapter->FenceDependencyLock, &old_irql);
        for (link = Adapter->FenceDependencyList.Flink;
             link != &Adapter->FenceDependencyList; link = link->Flink) {
            PAGXW_FENCE_DEPENDENCY_SUBMIT candidate = CONTAINING_RECORD(
                link, AGXW_FENCE_DEPENDENCY_SUBMIT, AdapterLink);
            PAGXW_CONTEXT context = candidate->Context;

            if (context != NULL &&
                context->Magic == AGXW_CONTEXT_MAGIC &&
                context->Adapter == Adapter &&
                context->FenceDependencyHead == candidate &&
                !context->FenceDependencyActive &&
                candidate->ProbeGeneration != generation) {
                context->FenceDependencyActive = TRUE;
                candidate->ProbeGeneration = generation;
                record = candidate;
                break;
            }
        }
        KeReleaseSpinLock(&Adapter->FenceDependencyLock, old_irql);
        if (record == NULL) {
            AgxwSubmitPreemptAdmissionRelease(Adapter);
            break;
        }
        if (record->AdmissionEpoch != admission_epoch) {
            AgxwSubmitFenceDependencyReleaseActive(
                Adapter, record->Context);
            AgxwSubmitPreemptAdmissionRelease(Adapter);
            (void)InterlockedIncrement(
                &Adapter->PreemptTransactionInvariantFailures);
            (void)InterlockedExchange(
                &Adapter->CompletionPoisoned, 1);
            break;
        }

        gate = AgxwSubmitFenceDependencyEvaluate(
            Adapter, &record->Submit);
        if (gate == AGXW_SUBMIT_FENCE_PENDING) {
            (void)InterlockedIncrement(
                &Adapter->FenceDependencyWaitCount);
            AgxwSubmitFenceDependencyReleaseActive(
                Adapter, record->Context);
            AgxwSubmitPreemptAdmissionRelease(Adapter);
            continue;
        }

        KeAcquireSpinLock(&Adapter->FenceDependencyLock, &old_irql);
        if (record->Context != NULL &&
            record->Context->Magic == AGXW_CONTEXT_MAGIC &&
            record->Context->Adapter == Adapter &&
            record->Context->FenceDependencyHead == record &&
            record->Context->FenceDependencyActive) {
            RemoveEntryList(&record->AdapterLink);
            record->Context->FenceDependencyHead = record->ContextNext;
            if (record->ContextNext == NULL)
                record->Context->FenceDependencyTail = NULL;
            record->ContextNext = NULL;
            (void)InterlockedDecrement(
                &Adapter->FenceDependencyPendingCount);
            removed = TRUE;
        }
        KeReleaseSpinLock(&Adapter->FenceDependencyLock, old_irql);
        if (!removed) {
            AgxwSubmitFenceDependencyReleaseActive(
                Adapter, record->Context);
            AgxwSubmitPreemptAdmissionRelease(Adapter);
            break;
        }

        if (gate == AGXW_SUBMIT_FENCE_READY) {
            NTSTATUS status = AgxwSubmitCommandVirtualInner(
                Adapter, &record->Submit, TRUE);

            if (status == STATUS_RETRY) {
                /* Do not deadlock the completion worker waiting on the shadow
                 * gate; put the record back at the head and return so the
                 * worker can drain the completion that releases the gate. */
                if (!AgxwSubmitFenceDependencyEnqueue(
                        Adapter, record, TRUE, TRUE)) {
                    AgxwSubmitFenceDependencyFaultAccepted(
                        Adapter, record->Submit.SubmissionFenceId);
                    AgxwSubmitFenceDependencyReleaseActive(
                        Adapter, record->Context);
                    AgxwSubmitFenceDependencyFree(record);
                }
                AgxwSubmitPreemptAdmissionRelease(Adapter);
                if (InterlockedCompareExchange(
                        &Adapter->AllocationShadowSubmissionOwned, 0, 0) == 0)
                    (void)AgxwCompletionKickSchedulerWorker(Adapter);
                break;
            }
            if (!NT_SUCCESS(status))
                AgxwSubmitFenceDependencyFaultAccepted(
                    Adapter, record->Submit.SubmissionFenceId);
            else
                (void)InterlockedIncrement(
                    &Adapter->FenceDependencyReadyCount);
        } else {
            AgxwSubmitFenceDependencyFaultAccepted(
                Adapter, record->Submit.SubmissionFenceId);
        }
        AgxwSubmitFenceDependencyReleaseActive(Adapter, record->Context);
        AgxwSubmitFenceDependencyFree(record);
        AgxwSubmitPreemptAdmissionRelease(Adapter);
        processed++;
    }
    AgxwSubmitDrainGateRelease(Adapter);
    return processed;
}

_Use_decl_annotations_
BOOLEAN AgxwSubmitFenceDependencyAbort(PAGXW_ADAPTER Adapter)
{
    if (Adapter == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return FALSE;

    for (;;) {
        PAGXW_FENCE_DEPENDENCY_SUBMIT record = NULL;
        PAGXW_PREEMPT_HELD_SUBMIT held = NULL;
        PLIST_ENTRY link;
        KIRQL old_irql;

        KeAcquireSpinLock(&Adapter->FenceDependencyLock, &old_irql);
        for (link = Adapter->FenceDependencyList.Flink;
             link != &Adapter->FenceDependencyList; link = link->Flink) {
            PAGXW_FENCE_DEPENDENCY_SUBMIT candidate = CONTAINING_RECORD(
                link, AGXW_FENCE_DEPENDENCY_SUBMIT, AdapterLink);

            if (candidate->Context != NULL &&
                candidate->Context->FenceDependencyHead == candidate &&
                !candidate->Context->FenceDependencyActive) {
                record = candidate;
                RemoveEntryList(&record->AdapterLink);
                record->Context->FenceDependencyHead = record->ContextNext;
                if (record->ContextNext == NULL)
                    record->Context->FenceDependencyTail = NULL;
                record->ContextNext = NULL;
                (void)InterlockedDecrement(
                    &Adapter->FenceDependencyPendingCount);
                break;
            }
        }
        if (record == NULL && InterlockedCompareExchange(
                &Adapter->FenceDependencyPendingCount, 0, 0) == 0 &&
            !IsListEmpty(&Adapter->PreemptHeldSubmitList)) {
            held = CONTAINING_RECORD(
                RemoveHeadList(&Adapter->PreemptHeldSubmitList),
                AGXW_PREEMPT_HELD_SUBMIT, AdapterLink);
            (void)InterlockedDecrement(
                &Adapter->PreemptHeldSubmitCount);
        }
        KeReleaseSpinLock(&Adapter->FenceDependencyLock, old_irql);
        if (record == NULL && held == NULL)
            return InterlockedCompareExchange(
                       &Adapter->FenceDependencyPendingCount, 0, 0) == 0 &&
                   InterlockedCompareExchange(
                       &Adapter->PreemptHeldSubmitCount, 0, 0) == 0;

        if (held != NULL) {
            if (!AgxwCompletionEnqueueImmediateFence(
                    Adapter, held->Submit.SubmissionFenceId, TRUE)) {
                (void)AgxwCompletionRetryLegacyNotification(Adapter);
                if (!AgxwCompletionEnqueueImmediateFence(
                        Adapter, held->Submit.SubmissionFenceId, TRUE)) {
                    AgxwSubmitPreemptHeldRequeueHead(Adapter, held);
                    return FALSE;
                }
            }
            (void)InterlockedIncrement(
                &Adapter->FenceDependencyFaultCount);
            (void)AgxwCompletionRetryLegacyNotification(Adapter);
            AgxwSubmitPreemptHeldFree(held);
            continue;
        }

        if (!AgxwCompletionEnqueueImmediateFence(
                Adapter, record->Submit.SubmissionFenceId, TRUE)) {
            (void)AgxwCompletionRetryLegacyNotification(Adapter);
            if (!AgxwCompletionEnqueueImmediateFence(
                    Adapter, record->Submit.SubmissionFenceId, TRUE)) {
                /* Preserve ownership and ordering if dxgkrnl's terminal FIFO
                 * cannot accept the fault yet; the caller can retry stop. */
                (void)AgxwSubmitFenceDependencyEnqueue(
                    Adapter, record, TRUE, FALSE);
                return FALSE;
            }
        }
        (void)InterlockedIncrement(&Adapter->FenceDependencyFaultCount);
        (void)AgxwCompletionRetryLegacyNotification(Adapter);
        AgxwSubmitFenceDependencyFree(record);
    }
}

/* Synchronize every GPU-readable input exactly once, after the last possible
 * DeviceLock drop and before materialization can make firmware work visible.
 *
 * The fallback write gate used to force a second copy of this entire block:
 * the DDI synchronized before preparing backing, dropped DeviceLock to wait,
 * then synchronized again. A matched 0.1.788 Start run recorded 376 broad
 * syncs for 249 queue-backed submissions; the 127 surplus calls matched the
 * gated path exactly and moved about 29 GB. Retention still happens before the
 * wait so paging can be detected and rebuilt, but cache ownership is published
 * only here, against the final live mappings.
 *
 * One direct-flush publisher spans every range for v3/v4. For v5, the complete
 * clean vector is the sole publisher. Derived bytes covered by its exact
 * locked-epoch proof need no second walk. Uncovered bytes retain the normal
 * direct-registry validation and shadow lookup/copy fallback.
 * The run is finished on every exit before the caller can publish or kick
 * firmware; a partially staged failure is therefore never silently dropped. */
/* Initial pipeline, descriptor and command uploads can originate on
 * different CPUs. Drain all writers before the first CDM reads, including
 * the v6 direct path. Later kicks retain normal per-submit publication. */
static ULONG_PTR AgxwDrainInitialComputeWrites(ULONG_PTR Context)
{
    UNREFERENCED_PARAMETER(Context);
    __dsb(_ARM64_BARRIER_SY);
    return 0u;
}

static NTSTATUS AgxwSubmitSyncAllInputsForGpuLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const struct agxw_dma_copy_source *Source,
    _In_ const AGXW_SUBMIT_CONTEXT_VIEW *View,
    _In_ const struct agxw_submit_private *Private,
    _In_ const struct ntasi_agx_submit_plan *Plan,
    _In_ const AGXW_SUBMIT_BACKING *Backing,
    _Inout_ LONG *FailureStage,
    _Out_ uint64_t *FailureVa)
{
    struct agxw_submit_clean_set_proof clean_set_proof = {0};
    const struct agxw_submit_resolution_cache *cache;
    AGXW_DIRECT_FLUSH_RUN flush_run;
    LARGE_INTEGER source_start;
    uint64_t shadow_epoch = 0u;
    enum agxw_submit_input_sync_mode derived_sync_mode;
    BOOLEAN clean_set_all_mapped = FALSE;
    NTSTATUS status;
    NTSTATUS flush_status;
    NTSTATUS epoch_status;

    if (Adapter == NULL || Source == NULL || View == NULL ||
        Private == NULL || Plan == NULL || Backing == NULL ||
        FailureStage == NULL ||
        FailureVa == NULL || Adapter->SubmitDirectFlushRun != NULL) {
        return STATUS_INVALID_PARAMETER;
    }

    if (Adapter->Identity.gpu_generation == 13u &&
        Private->version == AGXW_SUBMIT_PRIVATE_VERSION_V6 &&
        AgxwSkipDirectFlush(Adapter) &&
        InterlockedCompareExchange(&Adapter->AllocationNonPrimaryShadowPagesByVm[0], 0, 0) == 0 &&
        Source->vm_id > 0u && Source->vm_id < AGXW_VM_CONTEXT_COUNT &&
        InterlockedCompareExchange(&Adapter->AllocationNonPrimaryShadowPagesByVm[Source->vm_id], 0, 0) == 0) {
        KeMemoryBarrier();
        AgxwSubmitDiagCapturePlanLocked(Adapter, Source, View, Plan);
        return STATUS_SUCCESS;
    }

    *FailureStage = 1000;
    status = AgxwBeginAllocationShadowCopyEpochLocked(
        Adapter, &shadow_epoch);
    if (!NT_SUCCESS(status))
        return status;

    AgxwDirectFlushRunBegin(Adapter, &flush_run, FALSE);
    flush_run.HostWritesReleased =
        agxw_submit_private_host_writes_released(Private) ? TRUE : FALSE;
    Adapter->SubmitDirectFlushRun = &flush_run;
    derived_sync_mode =
        agxw_submit_private_derived_sync_mode(Private);

    *FailureStage = 1001;
    source_start = AgxwPerfCounterStart(Adapter);
    status = AgxwSubmitSyncDeclaredReadSetLocked(
        Adapter, Source, Private, Backing, &clean_set_all_mapped);
    AgxwFinalSyncPerfStop(
        Adapter, AGXW_FINAL_SYNC_PERF_DECLARED, source_start);
    cache = Adapter->SubmitActiveResolutionCache;
    if (NT_SUCCESS(status) && cache != NULL) {
        (void)agxw_submit_clean_set_proof_arm(
            &clean_set_proof, Private, cache->vm_identity,
            cache->mapping_generation, Source->ttbat_physical,
            Source->vm_id, clean_set_all_mapped ? 1 : 0);
    }
    if (NT_SUCCESS(status)) {
        *FailureStage = 1002;
        source_start = AgxwPerfCounterStart(Adapter);
        status = AgxwSubmitSyncPlanForGpuLocked(
            Adapter, Source, View, Plan, derived_sync_mode,
            &clean_set_proof,
            FailureStage, FailureVa);
        AgxwFinalSyncPerfStop(
            Adapter, AGXW_FINAL_SYNC_PERF_PLAN, source_start);
    }

    /* KMD parses indirect executable records below. Those reads must observe
     * the same bytes this clean/plan pass promises to AGX. Finishing only
     * after validation let a WC executable read as its old zero contents, so
     * the valid all-zero guard rejected the submit at stage 1104. Publish the
     * already-collected batch here without another walk, then detach it. A
     * v5 derived range covered by the clean proof is already visible; every
     * uncovered or legacy range takes its local publish-before-read path. */
    source_start = AgxwPerfCounterStart(Adapter);
    flush_status = AgxwDirectFlushRunFinish(Adapter, &flush_run);
    if (NT_SUCCESS(status) && NT_SUCCESS(flush_status) &&
        Adapter->ShadowCopyInQueueCount != 0u) {
        flush_status = AgxwFlushShadowCopyInQueueLocked(Adapter);
    }
    AgxwFinalSyncPerfStop(
        Adapter, AGXW_FINAL_SYNC_PERF_DIRECT_PUBLISH, source_start);
    Adapter->SubmitDirectFlushRun = NULL;
    if (NT_SUCCESS(status) && !NT_SUCCESS(flush_status)) {
        *FailureStage = 1007;
        status = flush_status;
    }
    if (NT_SUCCESS(status)) {
        AGXW_DIRECT_FLUSH_RUN exec_flush_run;
        NTSTATUS exec_flush_status;

        AgxwDirectFlushRunBegin(Adapter, &exec_flush_run, FALSE);
        exec_flush_run.HostWritesReleased = flush_run.HostWritesReleased;
        Adapter->SubmitDirectFlushRun = &exec_flush_run;

        *FailureStage = 1003;
        source_start = AgxwPerfCounterStart(Adapter);
        status = AgxwSubmitSyncComputeExecutablesLocked(
            Adapter, Source, View, Plan, derived_sync_mode,
            &clean_set_proof, FailureVa);
        AgxwFinalSyncPerfStop(
            Adapter, AGXW_FINAL_SYNC_PERF_COMPUTE_EXECUTABLES,
            source_start);
        if (NT_SUCCESS(status)) {
            *FailureStage = 1004;
            source_start = AgxwPerfCounterStart(Adapter);
            status = AgxwSubmitSyncRenderMetaExecutablesLocked(
                Adapter, Source, View, Plan, derived_sync_mode,
                &clean_set_proof, FailureStage, FailureVa);
            AgxwFinalSyncPerfStop(
                Adapter, AGXW_FINAL_SYNC_PERF_RENDER_EXECUTABLES,
                source_start);
        }
        exec_flush_status = AgxwDirectFlushRunFinish(Adapter, &exec_flush_run);
        Adapter->SubmitDirectFlushRun = NULL;
        if (NT_SUCCESS(status) && !NT_SUCCESS(exec_flush_status)) {
            *FailureStage = 1007;
            status = exec_flush_status;
        }
    }

    epoch_status = AgxwEndAllocationShadowCopyEpochLocked(
        Adapter, shadow_epoch);
    if (NT_SUCCESS(status) && !NT_SUCCESS(epoch_status)) {
        *FailureStage = 1006;
        status = epoch_status;
    }

    AgxwSubmitDiagCapturePlanLocked(Adapter, Source, View, Plan);
    return status;
}

/* DeviceLock held: the adapter-state refusals of the submit path, a poisoned
 * adapter and the stop gate (taken out of AgxwSubmitCommandVirtualInner
 * unchanged, so the fence model runs them; FAILURE-MODES-178-fence.md F24). */
static NTSTATUS AgxwSubmitAdapterAdmitsLocked(PAGXW_ADAPTER adapter)
{
    if (InterlockedCompareExchange(&adapter->PagingPoisoned, 0, 0) != 0)
        return STATUS_DEVICE_HARDWARE_ERROR;
    if (InterlockedCompareExchange(
            &adapter->CompletionPoisoned, 0, 0) != 0 ||
        InterlockedCompareExchange(
            &adapter->MailboxPoisoned, 0, 0) != 0)
        return STATUS_DEVICE_HARDWARE_ERROR;
    if (adapter->Stopping || !adapter->Started ||
        !adapter->HardwarePrepared || !adapter->FirmwareBooted ||
        (!adapter->ResourceContractValid && !AgxwUsesAgx3Backend(adapter)) ||
        !adapter->ContextBackendInstalled)
        return STATUS_DEVICE_NOT_READY;
    return STATUS_SUCCESS;
}

/*
 * The real DDI body.  Reached only through AgxwSubmitCommandVirtual below,
 * which holds the drain gate for its entire duration.
 */
_Use_decl_annotations_
static NTSTATUS AgxwSubmitCommandVirtualInner(
    CONST HANDLE hAdapter,
    CONST DXGKARG_SUBMITCOMMANDVIRTUAL *pSubmitCommand,
    BOOLEAN NonBlockingShadowGate)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)hAdapter;
    BOOLEAN scratch_owned = FALSE;
    struct agxw_submit_preflight *preflight = NULL;
    struct ntasi_agx_submission_memory_plan *memory = NULL;
    struct agxw_submit_transaction *transaction = NULL;
    PAGXW_SUBMIT_PUBLICATION publication = NULL;
    PAGXW_SUBMIT_BACKING backing = NULL;
    PAGXW_DEVICE device = NULL;
    uint8_t *cmdbuf = NULL;
    SIZE_T cmdbuf_capacity;
    AGXW_SUBMIT_CONTEXT_VIEW view;
    struct agxw_dma_copy_source source;
    AGXW_SUBMIT_RESOLUTION_EPOCH resolution_epoch = {0};
    struct agxw_submit_resolution_storage *resolution_storage = NULL;
    AGXW_SUBMIT_READ_CONTEXT read_context;
    struct agxw_dma_header header;
    const struct agxw_submit_private *submit_private = NULL;
    struct ntasi_agx_submission_memory_options memory_options;
    uint32_t reserve_command_count[NTASI_AGX_QUEUE_PIPE_COUNT];
    uint32_t scene_slot[NTASI_AGX_SUBMIT_MAX_HW_COMMANDS];
    bool prior_events[2] = { false, false };
    uint64_t failure_va = 0u;
    uint64_t diag_plan_failure_va = 0u;
    uint64_t scene_mask = 0u;
    uint64_t rebind_mask = 0u;
    uint64_t actual_init_mask = 0u;
    uint32_t required_tvb_blocks = 0u;
    uint32_t first_render = UINT32_MAX;
    UINT owner_slot = NTASI_AGX_SUBMISSION_OWNER_NO_SLOT;
    BOOLEAN backing_prepared = FALSE;
    BOOLEAN backing_published = FALSE;
    BOOLEAN backing_attached = FALSE;
    BOOLEAN owner_registered = FALSE;
    BOOLEAN owner_armed = FALSE;
    BOOLEAN queue_armed = FALSE;
    BOOLEAN queue_published = FALSE;
    BOOLEAN owner_published = FALSE;
    BOOLEAN visibility_irreversible = FALSE;
    BOOLEAN publication_in_flight = FALSE;
    BOOLEAN ddi_success = FALSE;
    BOOLEAN wake_g17_ta = FALSE;
    BOOLEAN scheduler_packet = FALSE;
    BOOLEAN has_render = FALSE;
    BOOLEAN scenes_transferred = FALSE;
    BOOLEAN fallback_gate_acquired = FALSE;
    BOOLEAN fallback_gate_fault = FALSE;
    BOOLEAN need_init_buffer = FALSE;
    BOOLEAN tvb_grew = FALSE;
    BOOLEAN perf_measure = FALSE;
    BOOLEAN perf_lock_held = FALSE;
    struct agxw_perf_scope perf_scope = { 0 };
    LARGE_INTEGER perf_start;
    LARGE_INTEGER perf_end;
    LARGE_INTEGER perf_lock_hold_start;
    LARGE_INTEGER perf_lock_hold_end;
    LARGE_INTEGER backing_stage_start;
    LONG diag_stage = 1;
    uint32_t diag_vm_id = UINT32_MAX;
    uint32_t diag_owner_pid = 0u;
    NTSTATUS status;
    int result;

    AgxwSubmitDiagDdiEnter(adapter, pSubmitCommand);
    status = AgxwSubmitCddPresentPacket(
        adapter, pSubmitCommand, &scheduler_packet);
    if (scheduler_packet) {
        if (!NT_SUCCESS(status) && adapter != NULL) {
            AgxwSubmitNotePoison(adapter, 14);
            (void)InterlockedExchange(&adapter->CompletionPoisoned, 1);
            (void)InterlockedExchange(&adapter->MailboxPoisoned, 1);
        }
        AgxwSubmitDiagDdiFinish(
            adapter, pSubmitCommand, UINT32_MAX, 0u, 0u, 101, status);
        return STATUS_SUCCESS;
    }
    /* C2: a user-context present packet. Taken means success: any other
     * status here would be 0x119/arg1=2. A fence that could not be queued
     * poisons the adapter for the TDR that follows. */
    status = AgxwSubmitUserPresentPacket(
        adapter, pSubmitCommand, &scheduler_packet);
    if (scheduler_packet) {
        if (!NT_SUCCESS(status) && adapter != NULL) {
            AgxwSubmitNotePoison(adapter, 27);
            (void)InterlockedExchange(&adapter->CompletionPoisoned, 1);
            (void)InterlockedExchange(&adapter->MailboxPoisoned, 1);
        }
        AgxwSubmitDiagDdiFinish(
            adapter, pSubmitCommand, UINT32_MAX, 0u, 0u, 102, status);
        return STATUS_SUCCESS;
    }
    status = AgxwSubmitSchedulerPacket(
        adapter, pSubmitCommand, &scheduler_packet);
    if (scheduler_packet) {
        /* Any error status escaping an accepted scheduler packet is bugcheck
         * 0x119/arg1=2. Retain a legal terminal whenever possible; if a fixed
         * ledger invariant failed, poison for TDR recovery but never leak the
         * internal status back across this no-fail scheduler boundary. */
        if (!NT_SUCCESS(status) && adapter != NULL) {
            AgxwSubmitNotePoison(adapter, 15);
            (void)InterlockedExchange(&adapter->MailboxPoisoned, 1);
        }
        if (pSubmitCommand == NULL || !pSubmitCommand->Flags.Paging)
            AgxwSubmitDiagDdiFinish(
                adapter, pSubmitCommand, UINT32_MAX, 0u, 0u, 2, status);
        return STATUS_SUCCESS;
    }
    status = AgxwSubmitArgumentsValidate(adapter, pSubmitCommand);
    if (!NT_SUCCESS(status)) {
        if (AgxwUsesAgx3Backend(adapter) && pSubmitCommand != NULL) {
            AgxwG17RenderJournal(
                adapter, AGXW_G17_DDI_SUBMIT, AGXW_G17_REASON_ARGUMENT, status,
                ((ULONG)pSubmitCommand->Flags.Value & 0xffffu) |
                    ((ULONG)(pSubmitCommand->NodeOrdinal & 0xffu) << 16) |
                    ((pSubmitCommand->pDmaBufferPrivateData != NULL ? 1u : 0u) << 24) |
                    ((pSubmitCommand->hContext != NULL ? 1u : 0u) << 25),
                ((ULONGLONG)pSubmitCommand->SubmissionFenceId << 32) |
                    ((ULONGLONG)(pSubmitCommand->DmaBufferSize > 0xffffu
                                     ? 0xffffu
                                     : pSubmitCommand->DmaBufferSize)
                     << 16) |
                    (ULONGLONG)(pSubmitCommand->DmaBufferUmdPrivateDataSize > 0xffffu
                                    ? 0xffffu
                                    : pSubmitCommand->DmaBufferUmdPrivateDataSize));
        }
        AgxwSubmitDiagDdiFinish(
            adapter, pSubmitCommand, UINT32_MAX, 0u, 0u, 3, status);
        return STATUS_INVALID_PARAMETER;
    }
    perf_measure = AgxwDiagnosticsCountersEnabled(adapter);
    perf_start.QuadPart = perf_measure ?
        KeQueryPerformanceCounter(NULL).QuadPart : 0;
    perf_end.QuadPart = 0;
    perf_lock_hold_start.QuadPart = 0;
    perf_lock_hold_end.QuadPart = 0;
    backing_stage_start.QuadPart = -1;
    if (perf_measure && perf_start.QuadPart >= 0) {
        (void)agxw_perf_scope_begin(
            &perf_scope, (uint64_t)perf_start.QuadPart,
            AGXW_SUBMIT_PERF_PHASE_SETUP);
    }
    diag_stage = 4;
    cmdbuf_capacity = pSubmitCommand->DmaBufferSize -
                      sizeof(struct agxw_dma_header);
    {
        const BOOLEAN is_g17 = AgxwUsesAgx3Backend(adapter);

        /* Claim the preallocated scratch if it is free and large enough,
         * otherwise allocate exactly as before. On G17 only cmdbuf is used;
         * skip zeroing/allocating the ~150 KiB of G14-only preflight/memory/
         * transaction/publication buffers on every submit. */
        if (adapter->SubmitScratchCmdbuf != NULL &&
            cmdbuf_capacity <= adapter->SubmitScratchCmdbufBytes &&
            InterlockedCompareExchange(&adapter->SubmitScratchInUse, 1, 0) == 0) {
            scratch_owned = TRUE;
            cmdbuf = (uint8_t *)adapter->SubmitScratchCmdbuf;
            /* cmdbuf is NOT pre-zeroed: agxw_dma_fetch_command_profile enforces
             * sizeof(header) + header.cmdbuf_size == DmaBufferSize (so
             * header.cmdbuf_size == cmdbuf_capacity) and overwrites the entire
             * span before any consumer reads it. */
            if (!is_g17) {
                preflight = (struct agxw_submit_preflight *)
                    adapter->SubmitScratchPreflight;
                memory = (struct ntasi_agx_submission_memory_plan *)
                    adapter->SubmitScratchMemoryPlan;
                transaction = (struct agxw_submit_transaction *)
                    adapter->SubmitScratchTransaction;
                publication =
                    (PAGXW_SUBMIT_PUBLICATION)adapter->SubmitScratchPublication;
                resolution_storage = adapter->SubmitResolutionScratch != NULL
                                         ? &adapter->SubmitResolutionScratch->resolution
                                         : NULL;
                RtlZeroMemory(preflight, sizeof(*preflight));
                RtlZeroMemory(memory, sizeof(*memory));
                RtlZeroMemory(transaction, sizeof(*transaction));
                RtlZeroMemory(publication, sizeof(*publication));
            }
            (void)InterlockedIncrement64(&adapter->SubmitScratchHitCount);
        } else {
            (void)InterlockedIncrement64(&adapter->SubmitScratchMissCount);
            cmdbuf = (uint8_t *)ExAllocatePool2(
                POOL_FLAG_NON_PAGED, cmdbuf_capacity, AGXW_SUBMIT_CMDBUF_TAG);
            if (!is_g17) {
                preflight = (struct agxw_submit_preflight *)ExAllocatePool2(
                    POOL_FLAG_PAGED, sizeof(*preflight), AGXW_SUBMIT_PREFLIGHT_TAG);
                memory = (struct ntasi_agx_submission_memory_plan *)ExAllocatePool2(
                    POOL_FLAG_PAGED, sizeof(*memory), AGXW_SUBMIT_MEMORY_TAG);
                transaction = (struct agxw_submit_transaction *)ExAllocatePool2(
                    POOL_FLAG_NON_PAGED, sizeof(*transaction),
                    AGXW_SUBMIT_TRANSACTION_TAG);
                publication = (PAGXW_SUBMIT_PUBLICATION)ExAllocatePool2(
                    POOL_FLAG_NON_PAGED, sizeof(*publication),
                    AGXW_SUBMIT_PUBLICATION_TAG);
            }
        }
        if (cmdbuf == NULL ||
            (!is_g17 && (preflight == NULL || memory == NULL ||
                         transaction == NULL || publication == NULL))) {
            status = STATUS_INSUFFICIENT_RESOURCES;
            if (is_g17)
                AgxwG17RenderJournal(adapter, AGXW_G17_DDI_SUBMIT, AGXW_G17_REASON_ARGUMENT,
                                     status, (0x24u << 24), pSubmitCommand->SubmissionFenceId);
            goto out;
        }
    }
    diag_stage = 5;

    RtlZeroMemory(&view, sizeof(view));
    RtlZeroMemory(&source, sizeof(source));
    RtlZeroMemory(&read_context, sizeof(read_context));
    RtlZeroMemory(&header, sizeof(header));
    RtlZeroMemory(&memory_options, sizeof(memory_options));
    RtlZeroMemory(reserve_command_count, sizeof(reserve_command_count));
    /* transaction and publication are NOT re-zeroed here: ExAllocatePool2
     * zeroes on allocation by contract, and they were allocated a few lines
     * above. That was about 48 KiB of redundant memset per submit. */
    {
        uint32_t index;

        for (index = 0u; index < NTASI_AGX_SUBMIT_MAX_HW_COMMANDS; index++)
            scene_slot[index] = UINT32_MAX;
    }

    KeEnterCriticalRegion();
    (void)AgxwSubmitPerfTransition(
        adapter, &perf_scope,
        AGXW_SUBMIT_PERF_PHASE_DEVICE_LOCK_WAIT);
    ExAcquirePushLockExclusive(&adapter->DeviceLock);
    perf_lock_hold_start = AgxwSubmitPerfTransition(
        adapter, &perf_scope, AGXW_SUBMIT_PERF_PHASE_PREFLIGHT_PLAN);
    perf_lock_held = perf_scope.active != 0u ? TRUE : FALSE;
    diag_stage = 6;
    status = AgxwSubmitAdapterAdmitsLocked(adapter);
    if (!NT_SUCCESS(status)) {
        if (AgxwUsesAgx3Backend(adapter))
            AgxwG17RenderJournal(adapter, AGXW_G17_DDI_SUBMIT, AGXW_G17_REASON_ARGUMENT,
                                 status, (0x25u << 24), pSubmitCommand->SubmissionFenceId);
        goto unlock;
    }
    if (AgxwUsesAgx3Backend(adapter)) {
        /* J813 G17 render-only adapter: none of the G14 stages below apply. */
        BOOLEAN arm_poll = FALSE;

        diag_stage = 50;
        status = AgxwSubmitG17Locked(
            adapter, pSubmitCommand, cmdbuf, cmdbuf_capacity,
            &diag_vm_id, &arm_poll, &wake_g17_ta);
        if (NT_SUCCESS(status)) {
            ddi_success = TRUE;
            /* When wake_g17_ta is set, the dedicated completion thread wakes
             * immediately to poll TA and arms the fallback timer itself on
             * timeout; skip redundant ExSetTimer churn on every submit. */
            if (arm_poll && !wake_g17_ta) {
                (void)AgxwCompletionArmPoll(adapter);
            }
        }
        goto unlock;
    }
    status = AgxwResolveSubmitContextLocked(
        pSubmitCommand->hContext, adapter, &view);
    if (!NT_SUCCESS(status))
        goto unlock;
    diag_vm_id = view.VmId;
    device = adapter->UserDevices[view.VmId];
    if (device != NULL && device->Magic == AGXW_DEVICE_MAGIC &&
        device->Adapter == adapter) {
        diag_owner_pid = (uint32_t)(ULONG_PTR)AgxwProcessOwnerPidLocked(
            adapter, device->KmdProcess);
    }
    diag_stage = 7;
    if (adapter->ResourceInventory.ranges[
            NTASI_AGX_RESOURCE_TTBS].start == 0u ||
        adapter->ResourceInventory.ranges[
            NTASI_AGX_RESOURCE_TTBS].length <
            NTASI_AGX_RESOURCE_PAGE_SIZE) {
        status = STATUS_DEVICE_CONFIGURATION_ERROR;
        goto unlock;
    }
    /* Match Asahi's submission model: an in-flight fragment/compute event is
     * a firmware dependency, not a CPU admission fence. Snapshot it while
     * DeviceLock freezes the queue ledger, then keep that same lock through
     * plan construction and ntasi_agx_queue_prepare below. The prepared record
     * prevents release_idle_slots() from releasing the snapshotted source slot
     * while backing preparation temporarily drops DeviceLock. Thus an active
     * source becomes the byte-exact firmware barrier Honeykrisp requested,
     * while an already idle source contributes no barrier, without sleeping
     * the submit thread for the preceding GPU job to retire. */
    status = AgxwQueueQueryPriorEventsLocked(
        adapter, view.ContextId, view.QueueGeneration, prior_events);
    if (!NT_SUCCESS(status))
        goto unlock;
    source.read64 = AgxwSubmitRead64;
    source.read = AgxwSubmitReadPhysical;
    read_context.Adapter = adapter;
    read_context.VmId = view.VmId;
    source.context = &read_context;
    source.ttbat_physical = adapter->ResourceInventory.ranges[
        NTASI_AGX_RESOURCE_TTBS].start;
    source.vm_id = view.VmId;
    submit_private = (const struct agxw_submit_private *)
        pSubmitCommand->pDmaBufferPrivateData;
    /* Honeykrisp writes the DMA buffer before the same system barrier that
     * releases its complete v5 clean set. Attach that proof to this early
     * gather too: WC staging otherwise takes the legacy all-core publisher
     * before the later submit-wide run can see the contract. The predicate
     * fails closed for every legacy, foreign, or malformed declaration. */
    {
        AGXW_DIRECT_FLUSH_RUN dma_flush_run;
        NTSTATUS dma_flush_status;

        AgxwDirectFlushRunBeginAccounted(
            adapter, &dma_flush_run, FALSE,
            AgxwDirectFlushAccountingNone);
        dma_flush_run.HostWritesReleased =
            agxw_submit_private_host_writes_released(submit_private)
                ? TRUE
                : FALSE;
        status = AgxwSubmitApplyShadowRangePolicyLocked(
            adapter, &source,
            (uint64_t)pSubmitCommand->DmaBufferVirtualAddress,
            (uint64_t)pSubmitCommand->DmaBufferSize,
            AGXW_SUBMIT_SHADOW_SYNC_TO_GPU,
            AGXW_SUBMIT_INPUT_SYNC_PUBLISH,
            FALSE, NULL, NULL, &dma_flush_run);
        dma_flush_status =
            AgxwDirectFlushRunFinish(adapter, &dma_flush_run);
        if (NT_SUCCESS(status))
            status = dma_flush_status;
    }
    KeMemoryBarrier();
    /* First synchronize only the DMA range selected by this context's live
     * UAT. The old adapter-global pass copied every allocation from every
     * process and was both the dominant DWM cost and a coherency violation. */
    if (!NT_SUCCESS(status))
        goto unlock;
    /* Segment-0 Aperture WC command rings must not use MmCopyMemory's
     * MmCached alias on ARM64 without post-read cache invalidation. */
    read_context.PhysicalCoherent = FALSE;
    diag_stage = 8;
    AgxwSubmitDiagCaptureDmaPathLocked(
        adapter, &source,
        (uint64_t)pSubmitCommand->DmaBufferVirtualAddress);
    result = agxw_dma_fetch_command_profile(
        AgxwHardwareProfile(adapter),
        &source, (uint64_t)pSubmitCommand->DmaBufferVirtualAddress,
        pSubmitCommand->DmaBufferSize, cmdbuf, cmdbuf_capacity,
        &header, &failure_va);
    if (AgxwDiagnosticsCountersEnabled(adapter)) {
        (void)InterlockedExchange(
            &adapter->SubmitDiagDmaFetchStatus, (LONG)result);
        AgxwSubmitDiagStore64(
            &adapter->SubmitDiagDmaFailureVaLow,
            &adapter->SubmitDiagDmaFailureVaHigh, failure_va);
    }
    status = AgxwSubmitDmaStatus(result);
    if (!NT_SUCCESS(status))
        goto unlock;
    diag_stage = 9;

    result = agxw_submit_preflight_build(
        cmdbuf, header.cmdbuf_size,
        (const struct agxw_submit_private *)
            pSubmitCommand->pDmaBufferPrivateData,
        pSubmitCommand->DmaBufferUmdPrivateDataSize,
        prior_events[0], prior_events[1], preflight);
    if (result != AGXW_SUBMIT_OK) {
        status = STATUS_INVALID_PARAMETER;
        goto unlock;
    }
    diag_stage = 10;
    {

        /* Version 2 makes attachments an explicit complete GPU write set.
         * An older/incomplete UMD remains legal while every UAT leaf is
         * direct.  If any fallback-shadow page exists, however, an unknown
         * shader device-address store could make fence-visible source bytes
         * stale.
         *
         * That risk is real, but faulting is the wrong answer to it.
         * Reporting DXGK_INTERRUPT_DMA_FAULTED obliges dxgkrnl to reset the
         * whole adapter, and this is where the desktop actually dies:
         * measured 2026-08-19 (driver 0.1.582) write_set_fault_count 2 ==
         * completion_fault_reports 2, first fault fence 111 reason
         * FAULT_TRANSPORT, with every work queue drained, every submission
         * notified, tdr_fence_census_outstanding 0 and
         * query_engine_status_count 0.  Nothing was hung; dxgkrnl never even
         * asked whether the engine was responsive, because this driver had
         * declared a fault.  Adapter reset -> FirmwareBooted cleared -> DWM's
         * CreateDevice refused -> DWM exits.
         *
         * It also fires precisely when the CDD source shadow is incompletely
         * provisioned (that is what puts AllocationFallbackInUse != 0 -- see
         * the 766-of-5808-page prefix), so the provisioning gap and the dead
         * desktop are the same bug seen from two ends.
         *
         * Trade it honestly: completing the packet risks stale source bytes
         * in one submission, i.e. a visual artifact.  Faulting it guarantees
         * an adapter reset and no desktop at all.  Complete, and count, so a
         * real incidence stays visible rather than becoming invisible. */
        if (((submit_private->flags &
              AGXW_SUBMIT_WRITE_SET_COMPLETE) == 0u ||
             (submit_private->version != AGXW_SUBMIT_PRIVATE_VERSION_V3 &&
              submit_private->version != AGXW_SUBMIT_PRIVATE_VERSION_V4 &&
              submit_private->version != AGXW_SUBMIT_PRIVATE_VERSION_V5 &&
              submit_private->version != AGXW_SUBMIT_PRIVATE_VERSION_V6) ||
             (submit_private->flags &
              AGXW_SUBMIT_READ_SET_COMPLETE) == 0u ||
             (submit_private->version == AGXW_SUBMIT_PRIVATE_VERSION_V5 &&
              (submit_private->flags &
               AGXW_SUBMIT_CLEAN_SET_COMPLETE) == 0u)) &&
            adapter->Identity.gpu_generation != 13u &&
            InterlockedCompareExchange(
                &adapter->AllocationFallbackInUse, 0, 0) != 0) {
            if (AgxwDiagnosticsCountersEnabled(adapter)) {
                (void)InterlockedIncrement(&adapter->WriteSetFaultCount);
                (void)InterlockedExchange(
                    &adapter->WriteSetFaultLastFlags,
                    (LONG)submit_private->flags);
            }
            if (!AgxwCompletionEnqueueImmediateFence(
                    adapter, pSubmitCommand->SubmissionFenceId, FALSE)) {
                AgxwSubmitNotePoison(adapter, 23);
            }
            ddi_success = TRUE;
            status = STATUS_SUCCESS;
            goto unlock;
        }
    }
    /* Shed prior-submission barriers whose source has provably already
     * terminated BEFORE building the memory plan and copying
     * reserve_command_count. Eliding after memory-plan construction left
     * memory->commands[i].explicit_barrier_mask and reserve_command_count
     * stale, causing every elided submission to fail materialization at
     * diag_stage 24 (STATUS_DEVICE_CONFIGURATION_ERROR). */
    AgxwQueueElideRedundantPriorBarriersLocked(
        adapter, view.ContextId, view.QueueGeneration, &preflight->plan);
    has_render = AgxwSubmitPlanContainsRender(&preflight->plan);
    memory_options.gpu_generation = adapter->Identity.gpu_generation;
    memory_options.measured_clusters = AGXW_T6020_CLUSTER_COUNT;
    /* Both clustered and non-clustered diagnostic builds consumed the full
     * fragment ring without a terminal.  Restore the ordinary measured T6020
     * topology so the rolling TDR record diagnoses the WDDM scene/lifetime
     * boundary without carrying a disproven serializer override. */
    /* TPC is persistent render-only backing. A compute-only submission made
     * after a render still sees a nonzero queue TPC, but must not carry it in
     * its per-submission memory plan: there is no Scene and therefore no TPC
     * binding to prepare. Feeding that retained size into the compute plan
     * made BackingPrepare reject the valid render-to-compute copy before
     * materialization at its final_tpc_size/SceneMask invariant. */
    memory_options.existing_tpc_size = has_render ?
        AgxwQueueTpcCurrentSizeLocked(
            adapter, view.ContextId, view.QueueGeneration) : 0u;
    result = ntasi_agx_submission_memory_plan_build(
        &preflight->plan, &memory_options, memory);
    if (result != NTASI_AGX_SUBMISSION_MEMORY_OK) {
        status = STATUS_INVALID_PARAMETER;
        goto unlock;
    }
    RtlCopyMemory(
        reserve_command_count, preflight->plan.command_count,
        sizeof(reserve_command_count));
    if (has_render) {
        uint32_t index;

        if (preflight->plan.optional_vertex_init_count == 0u) {
            status = STATUS_DEVICE_CONFIGURATION_ERROR;
            goto unlock;
        }
        for (index = 0u; index < memory->command_count; index++) {
            if (preflight->plan.commands[index].cmd_type !=
                NTASI_KMD_UAPI_CMD_RENDER)
                continue;
            if (first_render == UINT32_MAX)
                first_render = index;
            if (memory->commands[index].tile_info.min_tvb_blocks >
                required_tvb_blocks)
                required_tvb_blocks =
                    memory->commands[index].tile_info.min_tvb_blocks;
        }
        if (first_render == UINT32_MAX || required_tvb_blocks == 0u) {
            status = STATUS_DEVICE_CONFIGURATION_ERROR;
            goto unlock;
        }
        diag_stage = 11;
        status = AgxwQueuePredictInitBufferLocked(
            adapter, view.ContextId, view.QueueGeneration,
            required_tvb_blocks, &need_init_buffer);
        if (!NT_SUCCESS(status))
            goto unlock;
#if AGXW_DEBUG_SUPPRESS_INIT_BUFFER
        need_init_buffer = FALSE;
#endif
        memory_options.init_buffer_prediction_valid = 1u;
        memory_options.init_buffer_predicted = need_init_buffer ? 1u : 0u;
        if (need_init_buffer) {
            if (reserve_command_count[0] == UINT32_MAX) {
                status = STATUS_INTEGER_OVERFLOW;
                goto unlock;
            }
            reserve_command_count[0]++;
        }
    } else {
        if (preflight->plan.optional_vertex_init_count != 0u) {
            status = STATUS_DEVICE_CONFIGURATION_ERROR;
            goto unlock;
        }
        memory_options.init_buffer_prediction_valid = 1u;
    }

    device = adapter->UserDevices[view.VmId];
    if (device == NULL || device->Magic != AGXW_DEVICE_MAGIC ||
        device->Adapter != adapter || device->SystemDevice ||
        device->VmId != view.VmId) {
        status = STATUS_INVALID_HANDLE;
        goto unlock;
    }
    (void)InterlockedIncrement(&adapter->SubmissionPublicationInFlight);
    publication_in_flight = TRUE;
    diag_stage = 12;
    status = AgxwQueueSubmitTransactionReserveLocked(
        adapter, &view, &preflight->plan, reserve_command_count,
        transaction);
    if (!NT_SUCCESS(status))
        goto unlock;
    if (has_render) {
        uint32_t index;
        uint64_t predicted_mask = need_init_buffer ?
            (UINT64_C(1) << first_render) : 0u;

        diag_stage = 13;
        status = AgxwQueueEnsureTvbForRenderLocked(
            adapter, view.ContextId, view.QueueGeneration,
            required_tvb_blocks, &tvb_grew);
        if (!NT_SUCCESS(status))
            goto unlock;
        if (tvb_grew)
            actual_init_mask |= UINT64_C(1) << first_render;
        for (index = 0u;
             index < preflight->plan.hardware_command_count; index++) {
            BOOLEAN rebind = FALSE;
            uint64_t bit = UINT64_C(1) << index;

            if (preflight->plan.commands[index].cmd_type !=
                NTASI_KMD_UAPI_CMD_RENDER)
                continue;
            diag_stage = 14;
            status = AgxwQueueSceneBeginLocked(
                adapter, view.ContextId, view.QueueGeneration,
                &scene_slot[index], &rebind);
            if (!NT_SUCCESS(status))
                goto unlock;
            scene_mask |= bit;
            if (rebind) {
                rebind_mask |= bit;
                actual_init_mask |= bit;
            }
        }
#if AGXW_DEBUG_SUPPRESS_INIT_BUFFER
        actual_init_mask = 0u;
#endif
        if (actual_init_mask != predicted_mask) {
            status = STATUS_INVALID_DEVICE_STATE;
            goto unlock;
        }
        memory_options.init_buffer_mask = actual_init_mask;
        result = ntasi_agx_submission_memory_plan_build(
            &preflight->plan, &memory_options, memory);
        if (result != NTASI_AGX_SUBMISSION_MEMORY_OK ||
            memory->final_tpc_size == 0u) {
            status = STATUS_DEVICE_CONFIGURATION_ERROR;
            goto unlock;
        }
        /* TVB growth updates the queue-retained block count. Refresh the view
         * before materialization so its resource snapshot is the live one. */
        status = AgxwResolveSubmitContextLocked(
            pSubmitCommand->hContext, adapter, &view);
        if (!NT_SUCCESS(status))
            goto unlock;
    }
    diag_stage = 15;
    (void)AgxwSubmitPerfTransition(
        adapter, &perf_scope,
        AGXW_SUBMIT_PERF_PHASE_BACKING_RETENTION);
    status = AgxwQueueSubmitBackingPrepareLocked(
        adapter, device, &view, memory, transaction, scene_slot,
        scene_mask, rebind_mask, &backing);
    if (!NT_SUCCESS(status))
        goto unlock;
    backing_prepared = TRUE;
    scenes_transferred = TRUE;
    scene_mask = 0u;
    rebind_mask = 0u;
    status = AgxwSubmitResolutionBeginLocked(
        adapter, device, &source, resolution_storage,
        &resolution_epoch);
    if (!NT_SUCCESS(status))
        goto unlock;
    diag_stage = 16;
    status = AgxwSubmitRetainDeclaredReadSetLocked(
        adapter, device, &source, submit_private, backing,
        &resolution_epoch.WalkCache, &resolution_epoch.Cache);
    if (!NT_SUCCESS(status))
        goto unlock;
    diag_stage = 17;
    status = AgxwSubmitRetainAttachmentsWritebackLocked(
        adapter, device, &source, &preflight->plan, backing,
        &resolution_epoch.WalkCache, &resolution_epoch.Cache);
    if (!NT_SUCCESS(status))
        goto unlock;
    status = AgxwSubmitRetainPrimaryWritesV6Locked(
        adapter, device, &source, submit_private, backing,
        &resolution_epoch.WalkCache, &resolution_epoch.Cache);
    if (!NT_SUCCESS(status))
        goto unlock;
    AgxwSubmitCountAttachmentWriteSet(adapter, &preflight->plan);
    if (!AgxwQueueSubmitBackingHasWritebackLocked(backing)) {
        /* The expected 64-KiB/direct-coalesce path does not touch the
         * fallback serialization event and retains normal queue depth. */
        if (AgxwDiagnosticsCountersEnabled(adapter)) {
            (VOID)InterlockedIncrement(
                &adapter->AllocationShadowGateBypassCount);
        }
    } else if (AgxwTryAcquireAllocationShadowSubmission(adapter)) {
        /* Fast path: the shadow writeback gate is uncontended, so claim it
         * without dropping DeviceLock or discarding the VA resolution cache. */
        fallback_gate_acquired = TRUE;
    } else if (NonBlockingShadowGate) {
        /* Never sleep on the completion worker thread: only that thread drains
         * the completion that releases AllocationShadowSubmissionOwned. */
        diag_stage = 18;
        status = STATUS_RETRY;
        goto unlock;
    } else {
        LARGE_INTEGER perf_lock_hold_end;

        /* Only fragmented native-shadow outputs serialize. Completion needs
         * DeviceLock to copy out and signal this event, so never wait while
         * holding it. The callback is already required to run at PASSIVE. */
        perf_lock_hold_end = AgxwSubmitPerfTransition(
            adapter, &perf_scope,
            AGXW_SUBMIT_PERF_PHASE_SHADOW_GATE_WAIT);
        AgxwSubmitResolutionEndLocked(adapter, &resolution_epoch);
        ExReleasePushLockExclusive(&adapter->DeviceLock);
        KeLeaveCriticalRegion();
        if (perf_lock_held) {
            AgxwPerfRecordQpcInterval(
                &adapter->SubmitPerfDeviceLockHoldSegments,
                &adapter->SubmitPerfDeviceLockHoldTicks,
                perf_lock_hold_start, perf_lock_hold_end);
            perf_lock_held = FALSE;
        }
        diag_stage = 18;
        status = AgxwAcquireAllocationShadowSubmission(adapter);
        KeEnterCriticalRegion();
        (void)AgxwSubmitPerfTransition(
            adapter, &perf_scope,
            AGXW_SUBMIT_PERF_PHASE_DEVICE_LOCK_REACQUIRE_WAIT);
        ExAcquirePushLockExclusive(&adapter->DeviceLock);
        if (AgxwDiagnosticsCountersEnabled(adapter)) {
            (VOID)InterlockedIncrement64(
                &adapter->SubmitVaCacheLockRestarts);
        }
        perf_lock_hold_start = AgxwSubmitPerfTransition(
            adapter, &perf_scope,
            AGXW_SUBMIT_PERF_PHASE_BACKING_RETENTION);
        perf_lock_held = perf_scope.active != 0u ? TRUE : FALSE;
        if (!NT_SUCCESS(status)) {
            if (!AgxwShadowGateAborted(adapter))
                fallback_gate_fault = TRUE;
            goto unlock;
        }
        fallback_gate_acquired = TRUE;
        diag_stage = 19;
        backing_stage_start = AgxwPerfCounterStart(adapter);
        status = AgxwQueueSubmitBackingValidateWritebackLocked(
            adapter, backing);
        if (NT_SUCCESS(status))
            status = AgxwQueueSubmitBackingValidateReadsLocked(
                adapter, backing);
        AgxwSubmitBackingPerfStop(
            adapter, AGXW_SUBMIT_BACKING_PERF_VALIDATION,
            backing_stage_start);
        if (status == STATUS_RETRY) {
            /* Paging replaced a clean fallback leaf while the lock was
             * dropped. Rebuild the full exact vector from the live VM before
             * any heap/token/firmware publication. */
            backing_stage_start = AgxwPerfCounterStart(adapter);
            status = AgxwQueueSubmitBackingResetWritebackLocked(
                adapter, backing);
            if (NT_SUCCESS(status))
                status = AgxwQueueSubmitBackingResetReadsLocked(
                    adapter, backing);
            if (NT_SUCCESS(status))
                status = AgxwResolveSubmitContextLocked(
                    pSubmitCommand->hContext, adapter, &view);
            AgxwSubmitBackingPerfStop(
                adapter, AGXW_SUBMIT_BACKING_PERF_REBUILD,
                backing_stage_start);
            if (NT_SUCCESS(status)) {
                read_context.VmId = view.VmId;
                source.vm_id = view.VmId;
                device = adapter->UserDevices[view.VmId];
                if (device == NULL || device->Magic != AGXW_DEVICE_MAGIC ||
                    device->Adapter != adapter || device->SystemDevice ||
                    device->VmId != view.VmId) {
                    status = STATUS_INVALID_HANDLE;
                } else {
                    if (AgxwDiagnosticsCountersEnabled(adapter)) {
                        (VOID)InterlockedIncrement64(
                            &adapter->SubmitResolutionCacheEpochRestarts);
                    }
                    status = AgxwSubmitResolutionBeginLocked(
                        adapter, device, &source, resolution_storage,
                        &resolution_epoch);
                }
                diag_stage = 20;
                if (NT_SUCCESS(status)) {
                    status = AgxwSubmitRetainDeclaredReadSetLocked(
                        adapter, device, &source, submit_private, backing,
                        &resolution_epoch.WalkCache,
                        &resolution_epoch.Cache);
                }
                if (NT_SUCCESS(status))
                    status = AgxwSubmitRetainAttachmentsWritebackLocked(
                        adapter, device, &source, &preflight->plan, backing,
                        &resolution_epoch.WalkCache,
                        &resolution_epoch.Cache);
                if (NT_SUCCESS(status))
                    status = AgxwSubmitRetainPrimaryWritesV6Locked(
                        adapter, device, &source, submit_private, backing,
                        &resolution_epoch.WalkCache,
                        &resolution_epoch.Cache);
            }
        }
        if (!NT_SUCCESS(status)) {
            fallback_gate_fault = TRUE;
            goto unlock;
        }
        if (!AgxwQueueSubmitBackingHasWritebackLocked(backing)) {
            AgxwReleaseAllocationShadowSubmission(adapter);
            fallback_gate_acquired = FALSE;
            if (AgxwDiagnosticsCountersEnabled(adapter)) {
                (VOID)InterlockedIncrement(
                    &adapter->AllocationShadowGateBypassCount);
            }
        }
        if (adapter->SubmitActiveResolutionCache == NULL) {
            status = AgxwSubmitResolutionBeginLocked(
                adapter, device, &source, resolution_storage,
                &resolution_epoch);
            if (!NT_SUCCESS(status)) {
                fallback_gate_fault = TRUE;
                goto unlock;
            }
        }
    }
    /* This is the sole broad synchronization boundary. It runs after every
     * possible DeviceLock drop and mapping-generation rebuild. The fragmented
     * write gate, when needed, remains owned across this block. */
    if (adapter->SubmitActiveResolutionCache != &resolution_epoch.Cache ||
        adapter->SubmitActiveUatWalkCache != &resolution_epoch.WalkCache) {
        status = STATUS_INVALID_DEVICE_STATE;
        if (fallback_gate_acquired)
            fallback_gate_fault = TRUE;
        goto unlock;
    }
    (void)AgxwSubmitPerfTransition(
        adapter, &perf_scope, AGXW_SUBMIT_PERF_PHASE_FINAL_SYNC);
    if (agxw_queue_drain_cold_compute(
            adapter->Identity.gpu_generation,
            transaction->reservation.new_pipe_mask)) {
        (VOID)KeIpiGenericCall(AgxwDrainInitialComputeWrites, 0u);
    }
    status = AgxwSubmitSyncAllInputsForGpuLocked(
        adapter, &source, &view, submit_private, &preflight->plan, backing,
        &diag_stage, &diag_plan_failure_va);
    if (!NT_SUCCESS(status)) {
        if (fallback_gate_acquired)
            fallback_gate_fault = TRUE;
        goto unlock;
    }
    (void)AgxwSubmitPerfTransition(
        adapter, &perf_scope,
        AGXW_SUBMIT_PERF_PHASE_MATERIALIZATION);
    if (AgxwQueueSubmitBackingHasWritebackLocked(backing)) {
        diag_stage = 23;
        if (!fallback_gate_acquired) {
            status = STATUS_INVALID_DEVICE_STATE;
            fallback_gate_fault = TRUE;
            goto unlock;
        }
        status = AgxwQueueSubmitBackingClaimWritebackGateLocked(
            adapter, backing);
        if (!NT_SUCCESS(status)) {
            fallback_gate_fault = TRUE;
            goto unlock;
        }
        fallback_gate_acquired = FALSE;
    }
    diag_stage = 24;
    transaction->materialize_diag.read_clock = perf_measure ?
        AgxwSubmitMaterializeClock : NULL;
    transaction->materialize_diag.clock_context = NULL;
    {
        LARGE_INTEGER core_start;
        LARGE_INTEGER core_end;

        core_start.QuadPart = perf_measure ?
            KeQueryPerformanceCounter(NULL).QuadPart : 0;
        status = AgxwQueueSubmitTransactionMaterializeLocked(
            adapter, &view, &preflight->plan, memory, backing,
            transaction);
        core_end.QuadPart = perf_measure ?
            KeQueryPerformanceCounter(NULL).QuadPart : 0;
        if (perf_measure) {
            (VOID)InterlockedIncrement64(&adapter->MaterializeCoreCalls);
            if (core_end.QuadPart >= core_start.QuadPart) {
                AgxwSubmitPerfAdd64(
                    &adapter->MaterializeCoreTicks,
                    (uint64_t)(core_end.QuadPart - core_start.QuadPart));
            }
            AgxwSubmitPerfAdd64(
                &adapter->MaterializeValidateTicks,
                transaction->materialize_diag.validate_ticks);
            AgxwSubmitPerfAdd64(
                &adapter->MaterializeDryRunTicks,
                transaction->materialize_diag.dry_run_ticks);
            AgxwSubmitPerfAdd64(
                &adapter->MaterializeGlobalClearTicks,
                transaction->materialize_diag.global_clear_ticks);
            AgxwSubmitPerfAdd64(
                &adapter->MaterializeVmClearTicks,
                transaction->materialize_diag.vm_clear_ticks);
            AgxwSubmitPerfAdd64(
                &adapter->MaterializeWriteRunTicks,
                transaction->materialize_diag.write_run_ticks);
            AgxwSubmitPerfAdd64(
                &adapter->MaterializeGlobalClearBytes,
                transaction->materialize_diag.global_clear_bytes);
            AgxwSubmitPerfAdd64(
                &adapter->MaterializeVmClearBytes,
                transaction->materialize_diag.vm_clear_bytes);
        }
    }
    if (!NT_SUCCESS(status))
        goto unlock;
    {
        LARGE_INTEGER capture_start;
        LARGE_INTEGER capture_end;

        capture_start.QuadPart = perf_measure ?
            KeQueryPerformanceCounter(NULL).QuadPart : 0;
        AgxwSubmitDiagCaptureComputeMaterializedLocked(
            adapter, &source, &view, &preflight->plan, backing,
            transaction);
        AgxwSubmitDiagCaptureRenderMaterializedLocked(
            adapter, &source, &view, &preflight->plan, memory, backing,
            transaction, pSubmitCommand->SubmissionFenceId,
            memory_options.init_buffer_prediction_valid,
            memory_options.init_buffer_predicted, actual_init_mask);
        capture_end.QuadPart = perf_measure ?
            KeQueryPerformanceCounter(NULL).QuadPart : 0;
        if (perf_measure) {
            (VOID)InterlockedIncrement64(
                &adapter->MaterializeCaptureCalls);
            if (capture_end.QuadPart >= capture_start.QuadPart) {
                AgxwSubmitPerfAdd64(
                    &adapter->MaterializeCaptureTicks,
                    (uint64_t)(capture_end.QuadPart -
                               capture_start.QuadPart));
            }
        }
    }
    if (AgxwDiagnosticsCountersEnabled(adapter)) {
        uint32_t index;

        for (index = 0u;
             index < preflight->plan.hardware_command_count; index++) {
            if (preflight->plan.commands[index].cmd_type !=
                NTASI_KMD_UAPI_CMD_COMPUTE)
                continue;
            AgxwSubmitDiagStore64(
                &adapter->SubmitDiagWorkDvaLow,
                &adapter->SubmitDiagWorkDvaHigh,
                transaction->materialized.commands[index].work_dva[0]);
            break;
        }
        (void)InterlockedExchange(
            &adapter->SubmitDiagComputeRingCount,
            (LONG)transaction->materialized.ring_count[2]);
        (void)InterlockedExchange(
            &adapter->SubmitDiagTargetStamp,
            (LONG)transaction->reservation.target_stamp[2]);
        (void)InterlockedExchange(&adapter->SubmitDiagPhase, 2);
    }
    (void)AgxwSubmitPerfTransition(
        adapter, &perf_scope, AGXW_SUBMIT_PERF_PHASE_PUBLICATION);
    diag_stage = 25;
    status = AgxwQueueSubmitBackingPublishLocked(adapter, backing);
    if (!NT_SUCCESS(status))
        goto unlock;
    backing_published = TRUE;
    /* On first use the firmware follows both global queue pointers and
     * process-local command pointers. Cover mappings installed between
     * queue creation and this first kick, including a late-created CDM
     * pipe on an existing render queue. Warm pipes keep the usual path. */
    if (adapter->Identity.gpu_generation == AGXW_T6000_GPU_GENERATION &&
        transaction->reservation.new_pipe_mask != 0u)
        AgxwUatInvalidateGlobalMappings();
    diag_stage = 26;
    status = AgxwQueueSubmitBackingAttachTokenLocked(
        adapter, backing, transaction);
    if (!NT_SUCCESS(status))
        goto unlock;
    backing_attached = TRUE;
    diag_stage = 27;
    status = AgxwCompletionOwnerRegisterLocked(
        adapter, &transaction->reservation,
        pSubmitCommand->SubmissionFenceId, &owner_slot);
    if (!NT_SUCCESS(status))
        goto unlock;
    owner_registered = TRUE;
    diag_stage = 28;
    status = AgxwQueueSubmitTransactionArmLocked(
        adapter, transaction, pSubmitCommand->SubmissionFenceId,
        TRUE, TRUE);
    if (!NT_SUCCESS(status))
        goto unlock;
    queue_armed = TRUE;
    diag_stage = 29;
    status = AgxwCompletionOwnerArmLocked(
        adapter, owner_slot, &transaction->reservation);
    if (!NT_SUCCESS(status))
        goto unlock;
    owner_armed = TRUE;

    /* One operation owns pending_submissions++ and KickFW. A full mailbox is
     * provably pre-write and can be retried without incrementing twice. */
    {
        ULONGLONG deadline = KeQueryInterruptTime() +
                             AGXW_SUBMIT_ASC_RETRY_BUDGET_100NS;
        LARGE_INTEGER retry_delay;

        retry_delay.QuadPart = -AGXW_SUBMIT_ASC_RETRY_DELAY_100NS;
        status = STATUS_IO_TIMEOUT;
        for (;;) {
            diag_stage = 30;
            status = AgxwQueueSubmitBackingOperationAcquireLocked(
                adapter, backing);
            if (status != STATUS_IO_TIMEOUT)
                break;
            if (adapter->Stopping ||
                InterlockedCompareExchange(
                    &adapter->MailboxPoisoned, 0, 0) != 0)
                break;
            if (KeQueryInterruptTime() >= deadline)
                break;
            AgxwSubmitDelayCounted(
                adapter, &retry_delay,
                &adapter->SubmitPerfTransportWaitTicks,
                &adapter->SubmitPerfTransportWaitSleeps, NULL);
        }
        if (!NT_SUCCESS(status))
            goto unlock;
    }

    diag_stage = 31;
    status = AgxwSubmitPublicationPrepareLocked(
        adapter, &view, transaction, owner_slot, publication);
    if (!NT_SUCCESS(status))
        goto unlock;
    {
        ULONGLONG deadline = KeQueryInterruptTime() +
                             AGXW_SUBMIT_ASC_RETRY_BUDGET_100NS;
        LARGE_INTEGER retry_delay;
        BOOLEAN committed = FALSE;
        BOOLEAN terminal_faulted = FALSE;

        retry_delay.QuadPart = -AGXW_SUBMIT_ASC_RETRY_DELAY_100NS;
        status = STATUS_IO_TIMEOUT;
        for (;;) {
            BOOLEAN irreversible = FALSE;

            if (AgxwDiagnosticsCountersEnabled(adapter))
                (void)InterlockedIncrement(&adapter->SubmitTransportAttempts);
            diag_stage = 32;
            status = AgxwSubmitPublicationTransportOnceLocked(
                publication, &irreversible, &committed);
            if (AgxwDiagnosticsCountersEnabled(adapter)) {
                (void)InterlockedExchange(
                    &adapter->SubmitTransportStatus, (LONG)status);
                (void)InterlockedExchange(
                    &adapter->SubmitTransportCommitted, committed ? 1 : 0);
                (void)InterlockedExchange(
                    &adapter->SubmitTransportIrreversible,
                    irreversible ? 1 : 0);
            }
            if (irreversible && !visibility_irreversible) {
                NTSTATUS publish_status;

                visibility_irreversible = TRUE;
                /* These two allocation-free state transitions were fully
                 * prevalidated while DeviceLock excluded completion. Make
                 * the scheduler fence durable before ancillary metadata
                 * consumption, so any later invariant failure can be
                 * terminalized through the ordinary scheduler-fault route. */
                publish_status =
                    AgxwQueueSubmitBackingMarkWritebackDirtyLocked(
                        adapter, backing);
                if (NT_SUCCESS(publish_status))
                    publish_status =
                        AgxwQueueSubmitTransactionPublishLocked(
                            adapter, transaction, TRUE, TRUE, TRUE);
                if (NT_SUCCESS(publish_status)) {
                    queue_published = TRUE;
                    queue_armed = FALSE;
                    publish_status = AgxwCompletionOwnerPublishLocked(
                        adapter, owner_slot,
                        transaction->reservation.token);
                }
                if (NT_SUCCESS(publish_status)) {
                    owner_published = TRUE;
                    publish_status = AgxwQueueMarkFirmwareObserved(
                        adapter, view.ContextId,
                        view.QueueGeneration);
                }
                if (NT_SUCCESS(publish_status))
                    publish_status = AgxwSubmitPublicationConsumeLocked(
                        publication);
                if (AgxwDiagnosticsCountersEnabled(adapter)) {
                    (void)InterlockedExchange(
                        &adapter->SubmitPublishStatus, (LONG)publish_status);
                }
                if (!NT_SUCCESS(publish_status)) {
                    NTSTATUS terminal_status = STATUS_SUCCESS;

                    /* No INVALID_PARAMETER is legal after firmware could
                     * observe work. If normal queue publication failed, turn
                     * the still-armed exact record into a retained terminal
                     * outcome; if it succeeded, fail that published record.
                     * In both cases owner publication gives dxgkrnl exactly
                     * one fault notification and backing stays token-owned. */
                    if (!owner_published) {
                        terminal_status = AgxwCompletionOwnerPublishLocked(
                            adapter, owner_slot,
                            transaction->reservation.token);
                        if (NT_SUCCESS(terminal_status))
                            owner_published = TRUE;
                    }
                    if (!queue_published &&
                        NT_SUCCESS(terminal_status)) {
                        terminal_status =
                            AgxwQueueSubmitTransactionFailIrreversibleLocked(
                                adapter, transaction,
                                NTASI_AGX_QUEUE_FAULT_TRANSPORT);
                        if (NT_SUCCESS(terminal_status)) {
                            queue_published = TRUE;
                            queue_armed = FALSE;
                        }
                    }
                    if (queue_published && owner_published &&
                        AgxwQueueCompletionFailAllLocked(
                            adapter, NTASI_AGX_QUEUE_FAULT_TRANSPORT) ==
                            AGXW_COMPLETION_OK) {
                        terminal_faulted = TRUE;
                        if (AgxwDiagnosticsCountersEnabled(adapter)) {
                            (void)InterlockedExchange(
                                &adapter->SubmitTerminalFaulted, 1);
                        }
                        ddi_success = TRUE;
                        status = STATUS_SUCCESS;
                    } else {
                        /* This is memory/state corruption after an accepted
                         * send. Retain every owner and force adapter fail-stop;
                         * returning INVALID_PARAMETER would be even worse and
                         * would orphan a scheduler packet the KMD accepted. */
                        AgxwSubmitNotePoison(adapter, 16);
                        (void)InterlockedExchange(
                            &adapter->MailboxPoisoned, 1);
                        ddi_success = TRUE;
                        status = STATUS_SUCCESS;
                    }
                    break;
                }
            }
            if (committed || status != STATUS_IO_TIMEOUT)
                break;
            if (adapter->Stopping ||
                InterlockedCompareExchange(
                    &adapter->MailboxPoisoned, 0, 0) != 0)
                break;
            if (KeQueryInterruptTime() >= deadline)
                break;
            AgxwSubmitDelayCounted(
                adapter, &retry_delay,
                &adapter->SubmitPerfTransportWaitTicks,
                &adapter->SubmitPerfTransportWaitSleeps, NULL);
        }
        if (terminal_faulted) {
            ddi_success = TRUE;
            status = STATUS_SUCCESS;
        } else if (committed && queue_published && owner_published) {
            ddi_success = TRUE;
            status = STATUS_SUCCESS;
        } else if (visibility_irreversible && queue_published &&
                   owner_published &&
                   AgxwQueueCompletionFailAllLocked(
                       adapter, NTASI_AGX_QUEUE_FAULT_TRANSPORT) ==
                       AGXW_COMPLETION_OK) {
            /* Some pipe send was accepted or could have been accepted. The
             * KMD must own the scheduler packet and complete it faulted; a
             * public INVALID_PARAMETER would orphan firmware-visible work. */
            if (AgxwDiagnosticsCountersEnabled(adapter)) {
                (void)InterlockedExchange(
                    &adapter->SubmitTerminalFaulted, 1);
            }
            ddi_success = TRUE;
            status = STATUS_SUCCESS;
        } else if (!visibility_irreversible) {
            goto unlock;
        }
    }
unlock:
    AgxwSubmitResolutionEndLocked(adapter, &resolution_epoch);
    perf_lock_hold_end.QuadPart = 0;
    (void)AgxwSubmitPerfTransition(
        adapter, &perf_scope, AGXW_SUBMIT_PERF_PHASE_CLEANUP);
    if (ddi_success && queue_published && owner_published &&
        AgxwDiagnosticsCountersEnabled(adapter))
        (void)InterlockedExchange(&adapter->SubmitDiagPhase, 3);
    if (!ddi_success && !visibility_irreversible) {
        NTSTATUS cleanup;

        if (publication != NULL && publication->Adapter != NULL &&
            (publication->Prepared || publication->Staged ||
             publication->ThresholdRaised ||
             publication->TransportPrepared)) {
            cleanup = AgxwSubmitPublicationRollbackLocked(publication);
            if (!NT_SUCCESS(cleanup))
                AgxwSubmitNotePoison(adapter, 17);
        }
        if (owner_armed) {
            cleanup = AgxwCompletionOwnerUnarmLocked(
                adapter, owner_slot, transaction->reservation.token);
            if (NT_SUCCESS(cleanup))
                owner_armed = FALSE;
            else
                AgxwSubmitNotePoison(adapter, 18);
        }
        if (transaction != NULL &&
            (transaction->state == AGXW_SUBMIT_TRANSACTION_RESERVED ||
             transaction->state == AGXW_SUBMIT_TRANSACTION_PREPARED ||
             transaction->state == AGXW_SUBMIT_TRANSACTION_ARMED)) {
            cleanup = AgxwQueueSubmitTransactionAbortLocked(
                adapter, transaction, FALSE);
            if (NT_SUCCESS(cleanup))
                queue_armed = FALSE;
            else
                AgxwSubmitNotePoison(adapter, 19);
        }
        if (!scenes_transferred &&
            (scene_mask != 0u || rebind_mask != 0u)) {
            cleanup = AgxwSubmitScenesRollbackLocked(
                adapter, &view, scene_slot, &scene_mask, &rebind_mask);
            if (!NT_SUCCESS(cleanup))
                AgxwSubmitNotePoison(adapter, 20);
        }
        if (owner_registered && !owner_armed) {
            cleanup = AgxwCompletionOwnerAbortLocked(
                adapter, owner_slot, transaction->reservation.token);
            if (NT_SUCCESS(cleanup))
                owner_registered = FALSE;
            else
                AgxwSubmitNotePoison(adapter, 21);
        }
        if (backing_attached) {
            cleanup = AgxwQueueSubmitBackingRetireTokenLocked(
                adapter, transaction->reservation.token);
            if (NT_SUCCESS(cleanup)) {
                backing_attached = FALSE;
                backing = NULL;
            }
        } else if (backing_published) {
            cleanup = AgxwQueueSubmitBackingRetireLocked(
                adapter, backing);
            if (NT_SUCCESS(cleanup))
                backing = NULL;
        } else if (backing_prepared) {
            cleanup = AgxwQueueSubmitBackingAbortLocked(
                adapter, backing);
            if (NT_SUCCESS(cleanup))
                backing = NULL;
        }
        if (fallback_gate_acquired) {
            AgxwReleaseAllocationShadowSubmission(adapter);
            fallback_gate_acquired = FALSE;
        }
        if (fallback_gate_fault) {
            /* A valid scheduler packet may not expose a gate timeout/busy:
             * SubmitCommandVirtual permits only SUCCESS or malformed-input
             * INVALID_PARAMETER. Retain an asynchronous legal terminal and
             * let TDR/reset own the prior token if the gate timed out. */
            if (AgxwDiagnosticsCountersEnabled(adapter))
                (void)InterlockedIncrement(&adapter->GateFaultCount);
            if (!AgxwCompletionEnqueueImmediateFence(
                    adapter, pSubmitCommand->SubmissionFenceId, TRUE)) {
                AgxwSubmitNotePoison(adapter, 24);
            }
            ddi_success = TRUE;
            status = STATUS_SUCCESS;
        }
    }
    /* This counter owns only the executing DeviceLock-held publication
     * section, never a retained queue record. Persistent ledgers (and their
     * fail-stop policy) retain any state an incomplete rollback leaves behind;
     * keeping this transient owner raised after its stack and scratch are gone
     * deadlocks both the queued preempt wake and TDR abandonment. */
    if (publication_in_flight) {
        if (AgxwCompletionPublicationRelease(adapter) < 0) {
            (void)InterlockedExchange(
                &adapter->SubmissionPublicationInFlight, 0);
            AgxwSubmitNotePoison(adapter, 22);
        }
        publication_in_flight = FALSE;
    }
    if (perf_lock_held) {
        perf_lock_hold_end = KeQueryPerformanceCounter(NULL);
        perf_lock_held = FALSE;
    }
    ExReleasePushLockExclusive(&adapter->DeviceLock);
    KeLeaveCriticalRegion();
    if (wake_g17_ta)
        (void)AgxwCompletionWakeFromG17Irq(adapter);
    if (perf_lock_hold_end.QuadPart != 0) {
        AgxwPerfRecordQpcInterval(
            &adapter->SubmitPerfDeviceLockHoldSegments,
            &adapter->SubmitPerfDeviceLockHoldTicks,
            perf_lock_hold_start, perf_lock_hold_end);
    }
out:
    if (AgxwUsesAgx3Backend(adapter))
        AgxwG17RenderFlushJournalDeferred(adapter);
    if (perf_scope.active != 0u &&
        perf_scope.active_phase != AGXW_SUBMIT_PERF_PHASE_CLEANUP) {
        (void)AgxwSubmitPerfTransition(
            adapter, &perf_scope, AGXW_SUBMIT_PERF_PHASE_CLEANUP);
    }
    /* Scrub before free with RtlZeroMemory, not RtlSecureZeroMemory.
     *
     * These five buffers total roughly 210 KiB per submit (64 KiB cmdbuf plus
     * the preflight, memory-plan, transaction and publication structures), and
     * the secure variant lowers to a byte-at-a-time volatile loop on this
     * target -- measured and disassembled by this driver in
     * AgxwBackingPoolLeaseLocked. Paying that on every submission is the single
     * most expensive thing left on the teardown path.
     *
     * Nothing is weakened. Every consumer in this driver takes its pool memory
     * from ExAllocatePool2, which zeroes on allocation by contract, so the
     * scrub already protects nothing the allocator does not guarantee; it is
     * kept purely as hygiene against a legacy non-zeroing allocator elsewhere
     * in the system, and hygiene does not justify an order of magnitude. */
    if (scratch_owned) {
        /* Released, not freed, and deliberately NOT scrubbed here: the next
         * claimant zeroes what it takes, so scrubbing now would zero the same
         * 210 KiB twice per submission. Nothing outside this DDI can observe
         * the buffers between release and the next claim. */
        KeMemoryBarrier();
        (void)InterlockedExchange(&adapter->SubmitScratchInUse, 0);
    } else {
        if (publication != NULL) {
            RtlZeroMemory(publication, sizeof(*publication));
            ExFreePoolWithTag(publication, AGXW_SUBMIT_PUBLICATION_TAG);
        }
        if (transaction != NULL) {
            RtlZeroMemory(transaction, sizeof(*transaction));
            ExFreePoolWithTag(transaction, AGXW_SUBMIT_TRANSACTION_TAG);
        }
        if (memory != NULL) {
            RtlZeroMemory(memory, sizeof(*memory));
            ExFreePoolWithTag(memory, AGXW_SUBMIT_MEMORY_TAG);
        }
        if (preflight != NULL) {
            RtlZeroMemory(preflight, sizeof(*preflight));
            ExFreePoolWithTag(preflight, AGXW_SUBMIT_PREFLIGHT_TAG);
        }
        if (cmdbuf != NULL) {
            RtlZeroMemory(cmdbuf, cmdbuf_capacity);
            ExFreePoolWithTag(cmdbuf, AGXW_SUBMIT_CMDBUF_TAG);
        }
    }
    if (perf_measure) {
        perf_end = AgxwSubmitPerfFinish(adapter, &perf_scope);
        if (perf_end.QuadPart == 0)
            perf_end = KeQueryPerformanceCounter(NULL);
        (void)InterlockedIncrement64(&adapter->SubmitPerfCalls);
        if (perf_end.QuadPart >= perf_start.QuadPart) {
            (void)InterlockedExchangeAdd64(
                &adapter->SubmitPerfTicks,
                perf_end.QuadPart - perf_start.QuadPart);
        }
    }
    if (ddi_success)
    {
        /* Open the submit -> terminal-completion interval. Stamped here, on the
         * successful DDI return, because that is the moment the work becomes
         * the GPU's and a waiting producer starts blocking on it. Closed in
         * AgxwCompletionNoteTerminalLatency when the matching fence retires. */
        if (perf_measure && pSubmitCommand != NULL) {
            const ULONG latency_slot =
                (ULONG)pSubmitCommand->SubmissionFenceId &
                (AGXW_SUBMIT_LATENCY_SLOTS - 1u);

            (void)InterlockedExchange64(
                &adapter->SubmitLatencyStampQpc[latency_slot],
                perf_end.QuadPart != 0 ? perf_end.QuadPart
                                       : KeQueryPerformanceCounter(NULL)
                                             .QuadPart);
            /* Publish the fence last: the reader validates on it, so a torn
             * pair can only fail to match, never match the wrong stamp. */
            (void)InterlockedExchange(
                &adapter->SubmitLatencyStampFence[latency_slot],
                (LONG)pSubmitCommand->SubmissionFenceId);
        }
        AgxwSubmitDiagDdiFinish(
            adapter, pSubmitCommand, diag_vm_id, diag_owner_pid,
            0u, 100, STATUS_SUCCESS);
        return STATUS_SUCCESS;
    }
    if (NonBlockingShadowGate && status == STATUS_RETRY &&
        !visibility_irreversible) {
        if (adapter != NULL && AgxwDiagnosticsCountersEnabled(adapter)) {
            (void)InterlockedExchange(
                &adapter->SubmitDiagDdiStatus, (LONG)STATUS_RETRY);
            (void)InterlockedExchange(
                &adapter->SubmitDiagDdiStage, diag_stage);
        }
        return STATUS_RETRY;
    }
    AgxwSubmitDiagDdiFinish(
        adapter, pSubmitCommand, diag_vm_id, diag_owner_pid,
        diag_plan_failure_va, diag_stage, status);
    return STATUS_INVALID_PARAMETER;
}

/*
 * Stopping the device must not tear state down underneath a submit that is
 * already running.
 *
 * A PnP stop of a live GPU -- which is what a hot driver redeploy performs --
 * arrives while DWM is still submitting.  Measured: the machine bugchecked
 * IRQL_UNEXPECTED_VALUE (0xC8) with an interrupt taken inside this very
 * function, AppleAgxWddm.sys+0x53df8, resolved to AgxwSubmitCommandVirtual.
 * A deliberate stop of an idle adapter survived the same sequence, so the
 * distinguishing factor is submits in flight across the teardown.
 *
 * This is the gate half: once stop has begun, new virtual submits are refused
 * with STATUS_INVALID_PARAMETER, the DDI's only contract-legal rejection.
 * A submit or dependency-pump pass that got in first keeps the counter raised
 * until it returns. AgxwStopDevice waits on that counter before releasing
 * anything.
 *
 * Every supported userspace packet enters the same per-context ordering gate.
 * A v3 packet has no placement dependencies and evaluates READY, but it must
 * still queue behind an older deferred v4 packet instead of bypassing it.  A
 * packet takes the direct path only when its context has no older deferred or
 * active packet and its own wait prefix is ready.  Otherwise this exact
 * callback deep-copies only the bounded private record, queues it in the WDDM
 * context ordering domain, and returns SUCCESS without blocking the runtime.
 * The DMA GPUVA remains scheduler-owned until its SubmissionFenceId completes.
 */
_Use_decl_annotations_
static NTSTATUS AgxwSubmitCommandVirtualAdmitted(
    PAGXW_ADAPTER adapter,
    const DXGKARG_SUBMITCOMMANDVIRTUAL *pSubmitCommand,
    ULONG AdmissionEpoch,
    BOOLEAN NonBlockingShadowGate)
{
    PAGXW_CONTEXT context = NULL;
    NTSTATUS status;

    /* G17 render: no G14 queue, so no placement-fence dependency ordering. */
    if (!AgxwUsesAgx3Backend(adapter) &&
        AgxwSubmitIsOrderedPacket(pSubmitCommand) &&
        NT_SUCCESS(AgxwSubmitFenceDependencyResolveContext(
            adapter, pSubmitCommand, &context))) {
        if (!AgxwSubmitFenceDependencyClaimFast(adapter, context)) {
            PAGXW_FENCE_DEPENDENCY_SUBMIT record =
                AgxwSubmitFenceDependencyAllocate(
                    context, pSubmitCommand, AdmissionEpoch);

            if (record != NULL && AgxwSubmitFenceDependencyEnqueue(
                    adapter, record, FALSE, FALSE)) {
                status = STATUS_SUCCESS;
            } else {
                AgxwSubmitFenceDependencyFree(record);
                status = STATUS_INVALID_PARAMETER;
            }
            return status;
        }

        switch (AgxwSubmitFenceDependencyEvaluate(
                    adapter, pSubmitCommand)) {
        case AGXW_SUBMIT_FENCE_READY:
            status = AgxwSubmitCommandVirtualInner(
                adapter, pSubmitCommand, NonBlockingShadowGate);
            AgxwSubmitFenceDependencyReleaseActive(adapter, context);
            if (status != STATUS_RETRY)
                (void)AgxwCompletionKickFenceDependencies(adapter);
            break;
        case AGXW_SUBMIT_FENCE_PENDING:
        {
            PAGXW_FENCE_DEPENDENCY_SUBMIT record =
                AgxwSubmitFenceDependencyAllocate(
                    context, pSubmitCommand, AdmissionEpoch);

            if (record != NULL && AgxwSubmitFenceDependencyEnqueue(
                    adapter, record, TRUE, TRUE)) {
                status = STATUS_SUCCESS;
            } else {
                AgxwSubmitFenceDependencyFree(record);
                AgxwSubmitFenceDependencyReleaseActive(adapter, context);
                (void)AgxwCompletionKickFenceDependencies(adapter);
                status = STATUS_INVALID_PARAMETER;
            }
            break;
        }
        default:
            AgxwSubmitFenceDependencyReleaseActive(adapter, context);
            (void)AgxwCompletionKickFenceDependencies(adapter);
            status = STATUS_INVALID_PARAMETER;
            break;
        }
    } else {
        status = AgxwSubmitCommandVirtualInner(
            adapter, pSubmitCommand, NonBlockingShadowGate);
    }
    return status;
}

/* 178-fence (FAILURE-MODES-178-fence.md): the DDI's one answer, at every
 * exit below. Microsoft's page for DxgkDdiSubmitCommandVirtual allows
 * STATUS_SUCCESS and STATUS_INVALID_PARAMETER only; any other value is a
 * bugcheck. For the refusal the OS counts the SubmissionFenceId completed
 * after every earlier packet, and the driver's notion follows it
 * (AgxwCompletionRefuseFence), whichever exit refused: the lift off, a
 * marked process, a poisoned adapter, the stop gate, the TDR drain gate, a
 * held record not queued, or any other. */
static NTSTATUS AgxwSubmitVirtualAnswer(
    PAGXW_ADAPTER Adapter, const DXGKARG_SUBMITCOMMANDVIRTUAL *Submit,
    LONG64 Predecessor, NTSTATUS Status)
{
    if (Status == STATUS_SUCCESS)
        return STATUS_SUCCESS;
    AgxwCompletionRefuseFence(Adapter, Submit->SubmissionFenceId, Predecessor);
    return STATUS_INVALID_PARAMETER;
}

_Use_decl_annotations_
NTSTATUS AgxwSubmitCommandVirtual(
    CONST HANDLE hAdapter,
    CONST DXGKARG_SUBMITCOMMANDVIRTUAL *pSubmitCommand)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)hAdapter;
    DXGKARG_SUBMITCOMMANDVIRTUAL normalized_submit;
    const DXGKARG_SUBMITCOMMANDVIRTUAL *submit = pSubmitCommand;
    ULONG admission_epoch;
    LONG64 predecessor;
    NTSTATUS status;

    if (adapter == NULL || pSubmitCommand == NULL)
        return STATUS_INVALID_PARAMETER;
    if (AgxwNodeIsAuxiliary(pSubmitCommand->NodeOrdinal)) {
        return AgxwVideoNodeSubmitVirtual(adapter, pSubmitCommand);
    }
    /* 178-fence: the fence's predecessor, taken before any exit. */
    predecessor = AgxwCompletionNoteSubmitFence(
        adapter, pSubmitCommand->SubmissionFenceId);
    /* Boot 2, F1 (FAILURE-MODES-boot2-fence.md R1-R8): a fence older than one
     * that already entered either submit DDI, and not a flagged resubmission,
     * is refused before anything runs, so no refused fence can count while it
     * runs. It counts once that newer fence is reported: covered, never early. */
    if (AgxwCompletionSubmitOutOfOrder(
            adapter, pSubmitCommand->SubmissionFenceId, predecessor,
            pSubmitCommand->Flags.Resubmission ? TRUE : FALSE)) {
        if (AgxwUsesAgx3Backend(adapter))
            AgxwG17RenderJournal(adapter, AGXW_G17_DDI_SUBMIT, AGXW_G17_REASON_ARGUMENT,
                                 STATUS_INVALID_PARAMETER, (0x21u << 24) | ((ULONG)pSubmitCommand->Flags.Value & 0xffffu),
                                 ((ULONGLONG)predecessor << 32) | pSubmitCommand->SubmissionFenceId);
        return AgxwSubmitVirtualAnswer(
            adapter, pSubmitCommand, predecessor, STATUS_INVALID_PARAMETER);
    }
    /* DxgkDdiSubmitCommandVirtual accepts only success or invalid parameter.
     * A TDR closes the drain gate before dxgkrnl stops every racing submit;
     * reject that unaccepted packet through the DDI's ordered error path. */
    if (!AgxwSubmitDrainGateAcquire(adapter)) {
        /* C3: count a present packet refused here; the answer is unchanged. */
        if ((pSubmitCommand->Flags.Value &
             (AGXW_SUBMIT_FLAG_PRESENT | AGXW_SUBMIT_FLAG_REDIRECTED_PRESENT |
              AGXW_SUBMIT_FLAG_FLIP | AGXW_SUBMIT_FLAG_FLIP_WITH_NO_WAIT)) != 0u)
            AgxwG17RenderJournalPresentDrainRefused(
                adapter, (ULONG)pSubmitCommand->Flags.Value,
                (ULONG)pSubmitCommand->SubmissionFenceId);
        /* Paging and context-switch packets are scheduler-owned: returning
         * STATUS_INVALID_PARAMETER while TDR/stop closes the drain gate causes
         * an immediate 0x119 (arg1=2, 0xC000000D) bugcheck in dxgmms2. Match
         * AgxwSubmitCommand() and return STATUS_SUCCESS. */
        if (pSubmitCommand->Flags.Paging || pSubmitCommand->Flags.ContextSwitch) {
            return STATUS_SUCCESS;
        }
        if (AgxwUsesAgx3Backend(adapter))
            AgxwG17RenderJournal(adapter, AGXW_G17_DDI_SUBMIT, AGXW_G17_REASON_ARGUMENT,
                                 STATUS_INVALID_PARAMETER, (0x22u << 24) | ((ULONG)pSubmitCommand->Flags.Value & 0xffffu),
                                 ((ULONGLONG)predecessor << 32) | pSubmitCommand->SubmissionFenceId);
        return AgxwSubmitVirtualAnswer(
            adapter, pSubmitCommand, predecessor, STATUS_INVALID_PARAMETER);
    }
    if (agxw_submit_resubmission_requires_execution(
            pSubmitCommand->Flags.Paging ? true : false,
            pSubmitCommand->Flags.ContextSwitch ? true : false,
            pSubmitCommand->Flags.Resubmission ? true : false)) {
        normalized_submit = *pSubmitCommand;
        normalized_submit.Flags.Resubmission = 0;
        submit = &normalized_submit;
        if (AgxwDiagnosticsCountersEnabled(adapter)) {
            (void)InterlockedIncrement(
                &adapter->ResubmissionCompletedCount);
            (void)InterlockedExchange(
                &adapter->ResubmissionLastFence,
                (LONG)pSubmitCommand->SubmissionFenceId);
        }
    }
    if (!AgxwSubmitPreemptAdmissionAcquire(
            adapter, &admission_epoch)) {
        PAGXW_PREEMPT_HELD_SUBMIT record =
            AgxwSubmitPreemptHeldAllocate(
                adapter, submit, admission_epoch);

        if (record != NULL && AgxwSubmitPreemptHeldEnqueue(
                adapter, record)) {
            status = STATUS_SUCCESS;
        } else {
            AgxwSubmitPreemptHeldFree(record);
            (void)InterlockedIncrement(
                &adapter->PreemptTransactionInvariantFailures);
            status = STATUS_INVALID_PARAMETER;
        }
        AgxwSubmitPreemptAdmissionReleaseNoWake(adapter);
        AgxwSubmitDrainGateRelease(adapter);
        return AgxwSubmitVirtualAnswer(
            adapter, pSubmitCommand, predecessor, status);
    }

    status = AgxwSubmitCommandVirtualAdmitted(
        adapter, submit, admission_epoch, FALSE);
    if (status == STATUS_INVALID_PARAMETER &&
        adapter->Identity.gpu_generation == 13u &&
        !AgxwUsesAgx3Backend(adapter) &&
        !AgxwSubmitIsOrderedPacket(submit) &&
        !submit->Flags.Paging && !submit->Flags.ContextSwitch &&
        AgxwCompletionEnqueueImmediateFence(
            adapter, submit->SubmissionFenceId, FALSE))
        status = STATUS_SUCCESS;
    AgxwSubmitPreemptAdmissionRelease(adapter);
    AgxwSubmitDrainGateRelease(adapter);
    return AgxwSubmitVirtualAnswer(
        adapter, pSubmitCommand, predecessor, status);
}
