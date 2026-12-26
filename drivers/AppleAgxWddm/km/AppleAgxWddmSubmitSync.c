/* SPDX-License-Identifier: MIT */
#include "AppleAgxWddmSubmitInternal.h"

/*
 * VidMm can back one logical 64-KiB allocation with fragmented 4-KiB pages.
 * Those pages are CPU-mapped write-combined by the UMD, while AGX consumes a
 * driver-owned native 16-KiB shadow. KeFlushIoBuffers on the shadow alias is
 * the per-range cache operation, but it does not by itself prove that a write
 * combining buffer still owned by another processor has drained. Broadcast
 * the architectural write-buffer barrier once before any exact source gather.
 *
 * This is intentionally once per submission, never once per native page, and
 * is skipped entirely for the normal direct-only allocation path.
 */
ULONG_PTR AgxwSubmitDrainCpuWriteBuffersIpi(ULONG_PTR Context)
{
    UNREFERENCED_PARAMETER(Context);
    KeFlushWriteBuffer();
    KeMemoryBarrier();
    return 0u;
}

static NTSTATUS AgxwSubmitPublicationStatus(int Result)
{
    switch (Result) {
    case NTASI_AGX_PUBLICATION_COORDINATOR_OK:
        return STATUS_SUCCESS;
    case NTASI_AGX_PUBLICATION_COORDINATOR_ERR_ARGUMENT:
        return STATUS_INVALID_PARAMETER;
    case NTASI_AGX_PUBLICATION_COORDINATOR_ERR_OWNER:
    case NTASI_AGX_PUBLICATION_COORDINATOR_ERR_STATE:
    case NTASI_AGX_PUBLICATION_COORDINATOR_ERR_STALE:
        return STATUS_INVALID_DEVICE_STATE;
    case NTASI_AGX_PUBLICATION_COORDINATOR_ERR_PLATFORM:
    case NTASI_AGX_PUBLICATION_COORDINATOR_ERR_ROLLBACK:
    case NTASI_AGX_PUBLICATION_COORDINATOR_ERR_TRANSPORT:
    case NTASI_AGX_PUBLICATION_COORDINATOR_ERR_RING:
    case NTASI_AGX_PUBLICATION_COORDINATOR_ERR_CHANNEL:
    default:
        return STATUS_DEVICE_HARDWARE_ERROR;
    }
}

static int AgxwSubmitPublicationBoundary(
    void *Context, enum ntasi_agx_publication_boundary Boundary,
    uint8_t PipeMask)
{
    PAGXW_SUBMIT_PUBLICATION runtime =
        (PAGXW_SUBMIT_PUBLICATION)Context;
    NTSTATUS status;

    if (runtime == NULL || runtime->Adapter == NULL ||
        runtime->Submit == NULL)
        return -1;
    status = AgxwQueuePublicationBoundaryLocked(
        runtime->Adapter, runtime->Submit, Boundary, PipeMask);
    return NT_SUCCESS(status) ? 0 : -1;
}

static enum ntasi_agx_transport_send_result AgxwSubmitPublicationSend(
    void *Context, uint8_t Endpoint, uint64_t Message)
{
    PAGXW_SUBMIT_PUBLICATION runtime =
        (PAGXW_SUBMIT_PUBLICATION)Context;
    struct ntasi_asc_transport one_attempt;
    struct ntasi_asc_message message;
    int result;

    if (runtime == NULL || runtime->Adapter == NULL ||
        Endpoint != NTASI_AGX_EP_DOORBELL)
        return NTASI_AGX_TRANSPORT_SEND_UNKNOWN;
    if (!runtime->Adapter->FirmwareBooted ||
        !runtime->Adapter->InitdataPublished ||
        !runtime->Adapter->RtkitInitialized ||
        !runtime->Adapter->AscCpuStarted ||
        !ntasi_asc_cpu_running(&runtime->Adapter->AscTransport))
        return NTASI_AGX_TRANSPORT_SEND_UNKNOWN;
    one_attempt = runtime->Adapter->AscTransport;
    one_attempt.poll_limit = 1u;
    message.endpoint = Endpoint;
    message.payload = Message;
    result = ntasi_asc_send(&one_attempt, &message);
    return ntasi_agx_transport_classify_apple_asc_send_result(result);
}

static NTSTATUS AgxwSubmitPublicationChannels(
    _In_ PAGXW_ADAPTER Adapter, uint32_t Priority, uint8_t PipeMask,
    _Out_writes_(NTASI_AGX_QUEUE_PIPE_COUNT)
        struct ntasi_agx_pipe_channel_live *Channels)
{
    struct ntasi_agx_initdata_g14x_v13_5_channel_layout layout;
    PAGXW_INITDATA_ALLOCATION private_record;
    PAGXW_INITDATA_ALLOCATION shared_record;
    uint32_t pipe;
    int result;

    if (Adapter == NULL || Channels == NULL ||
        Priority >= NTASI_AGX_CHANNEL_PUBLISH_PRIORITY_COUNT ||
        PipeMask == 0u ||
        (PipeMask & ~NTASI_AGX_QUEUE_PIPE_ALL_BITS) != 0u ||
        !Adapter->InitdataGraphReady || !Adapter->InitdataPublished ||
        !Adapter->FirmwareBooted)
        return STATUS_INVALID_PARAMETER;
    RtlZeroMemory(
        Channels,
        sizeof(*Channels) * NTASI_AGX_QUEUE_PIPE_COUNT);
    result = ntasi_agx_initdata_g14x_v13_5_channel_layout_make(&layout);
    if (result != NTASI_AGX_INITDATA_G14X_V13_5_OK)
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    private_record = &Adapter->InitdataAllocations[
        NTASI_AGX_INITDATA_ALLOC_CHANNEL_PRIVATE];
    shared_record = &Adapter->InitdataAllocations[
        NTASI_AGX_INITDATA_ALLOC_CHANNEL_SHARED];
    if (!private_record->PrimaryMapped || !shared_record->PrimaryMapped ||
        private_record->Backing.CpuAddress == NULL ||
        private_record->Backing.Mdl == NULL ||
        shared_record->Backing.CpuAddress == NULL ||
        private_record->PrimaryDva == 0u ||
        shared_record->PrimaryDva == 0u)
        return STATUS_INVALID_DEVICE_STATE;
    for (pipe = 0u; pipe < NTASI_AGX_QUEUE_PIPE_COUNT; pipe++) {
        const struct ntasi_agx_initdata_channel_layout_entry *channel;
        uint32_t channel_index;

        if ((PipeMask & (1u << pipe)) == 0u)
            continue;
        channel_index = Priority * NTASI_AGX_QUEUE_PIPE_COUNT + pipe;
        if (channel_index > NTASI_AGX_INITDATA_CHAN_CL3)
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        channel = &layout.channels[channel_index];
        if (channel->ring_access !=
                NTASI_AGX_INITDATA_CHANNEL_RING_PRIVATE ||
            channel->ring_offset > private_record->Backing.Size ||
            channel->ring_size >
                private_record->Backing.Size - channel->ring_offset ||
            channel->state_offset > shared_record->Backing.Size ||
            channel->state_size >
                shared_record->Backing.Size - channel->state_offset ||
            private_record->PrimaryDva >
                UINT64_MAX - channel->ring_offset ||
            shared_record->PrimaryDva >
                UINT64_MAX - channel->state_offset)
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        Channels[pipe].channel = channel_index;
        Channels[pipe].ring.data =
            (uint8_t *)private_record->Backing.CpuAddress +
            channel->ring_offset;
        Channels[pipe].ring.size = channel->ring_size;
        Channels[pipe].ring.dva =
            private_record->PrimaryDva + channel->ring_offset;
        Channels[pipe].state.data =
            (uint8_t *)shared_record->Backing.CpuAddress +
            channel->state_offset;
        Channels[pipe].state.size = channel->state_size;
        Channels[pipe].state.dva =
            shared_record->PrimaryDva + channel->state_offset;
    }
    return STATUS_SUCCESS;
}

NTSTATUS AgxwSubmitPublicationPrepareLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const AGXW_SUBMIT_CONTEXT_VIEW *View,
    _Inout_ struct agxw_submit_transaction *Transaction,
    UINT OwnerSlot,
    _Inout_ PAGXW_SUBMIT_PUBLICATION Runtime)
{
    struct ntasi_agx_publication_platform platform;
    uint32_t pipe;
    int result;
    NTSTATUS status;

    if (Adapter == NULL || View == NULL || Transaction == NULL ||
        Runtime == NULL || Transaction->state !=
            AGXW_SUBMIT_TRANSACTION_ARMED)
        return STATUS_INVALID_PARAMETER;
    RtlZeroMemory(Runtime, sizeof(*Runtime));
    Runtime->Adapter = Adapter;
    Runtime->Submit = Transaction;
    Runtime->Rings = View->Rings;
    Runtime->Priority = (uint8_t)View->Priority;
    status = AgxwCompletionOwnerLiveLocked(
        Adapter, OwnerSlot, &Transaction->reservation, &Runtime->Owner);
    if (!NT_SUCCESS(status))
        return status;
    status = AgxwSubmitPublicationChannels(
        Adapter, View->Priority, Transaction->reservation.pipe_mask,
        Runtime->Channels);
    if (!NT_SUCCESS(status))
        return status;
    for (pipe = 0u; pipe < NTASI_AGX_QUEUE_PIPE_COUNT; pipe++) {
        struct ntasi_agx_run_cmdqueue_publication *publication =
            &Runtime->Publications[pipe];

        if ((Transaction->reservation.pipe_mask & (1u << pipe)) == 0u)
            continue;
        publication->token = Transaction->reservation.token;
        publication->queue_id = Transaction->reservation.queue_id;
        publication->queue_generation =
            Transaction->reservation.queue_generation;
        publication->pipe = (uint8_t)pipe;
        publication->priority = (uint8_t)View->Priority;
        publication->cmdqueue_dva = View->Queue.pipes[pipe].queue_info;
        publication->head = Transaction->reservation.end_wptr[pipe];
        publication->event_number =
            Transaction->reservation.event_slot[pipe];
        publication->new_queue =
            (Transaction->reservation.new_pipe_mask & (1u << pipe)) != 0u;
    }
    result = ntasi_agx_publication_coordinator_prepare(
        &ntasi_agx_ver_g14x, &Transaction->shadow, &Runtime->Rings,
        Runtime->Publications, Runtime->Channels, &Runtime->Owner,
        &Runtime->Coordinator, &Runtime->CoordinatorScratch);
    if (result != NTASI_AGX_PUBLICATION_COORDINATOR_OK)
        return AgxwSubmitPublicationStatus(result);
    Runtime->Prepared = TRUE;
    RtlZeroMemory(&platform, sizeof(platform));
    platform.context = Runtime;
    platform.boundary = AgxwSubmitPublicationBoundary;
    result = ntasi_agx_publication_coordinator_stage(
        &ntasi_agx_ver_g14x, &Transaction->shadow, &Runtime->Rings,
        Runtime->Publications, Runtime->Channels, &Runtime->Owner,
        &platform, &Runtime->Coordinator);
    if (result != NTASI_AGX_PUBLICATION_COORDINATOR_OK) {
        if (ntasi_agx_publication_coordinator_abort(
                &Runtime->Owner, &Runtime->Coordinator) ==
            NTASI_AGX_PUBLICATION_COORDINATOR_OK)
            Runtime->Prepared = FALSE;
        return AgxwSubmitPublicationStatus(result);
    }
    Runtime->Staged = TRUE;
    if (Transaction->materialized.render_count != 0u) {
        status = AgxwQueuePublicationBufferCounterLocked(
            Adapter, Transaction, &Runtime->BufferCounterData,
            &Runtime->BufferCounterSize);
        if (!NT_SUCCESS(status))
            return status;
        ntasi_agx_buffer_counter_txn_init(&Runtime->BufferCounter);
        result = ntasi_agx_buffer_counter_stage(
            Runtime->BufferCounterData, Runtime->BufferCounterSize,
            Transaction->materialized.render_count,
            &Runtime->BufferCounter);
        if (result != NTASI_AGX_BUFFER_BACKING_OK)
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        Runtime->BufferCounterStaged = TRUE;
        status = AgxwQueuePublicationBufferCounterFlushLocked(
            Adapter, Transaction);
        if (!NT_SUCCESS(status))
            return status;
    }
    status = AgxwQueuePublicationThresholdLocked(
        Adapter, Transaction, &Runtime->ThresholdData,
        &Runtime->ThresholdSize);
    if (!NT_SUCCESS(status))
        return status;
    ntasi_agx_notifier_threshold_txn_init(&Runtime->Threshold);
    result = ntasi_agx_notifier_threshold_raise(
        Runtime->ThresholdData, Runtime->ThresholdSize,
        Transaction->materialized.notification_count,
        &Runtime->Threshold);
    if (result != NTASI_AGX_NOTIFIER_THRESHOLD_OK)
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    Runtime->ThresholdRaised = TRUE;
    KeMemoryBarrier();
    return STATUS_SUCCESS;
}

NTSTATUS AgxwSubmitPublicationRollbackLocked(
    _Inout_ PAGXW_SUBMIT_PUBLICATION Runtime)
{
    struct ntasi_agx_publication_platform platform;
    int result;

    if (Runtime == NULL || Runtime->Adapter == NULL ||
        Runtime->Submit == NULL || Runtime->Consumed)
        return STATUS_INVALID_PARAMETER;
    if (Runtime->ThresholdRaised) {
        result = ntasi_agx_notifier_threshold_restore(
            Runtime->ThresholdData, Runtime->ThresholdSize,
            &Runtime->Threshold);
        if (result != NTASI_AGX_NOTIFIER_THRESHOLD_OK)
            return STATUS_DEVICE_HARDWARE_ERROR;
        Runtime->ThresholdRaised = FALSE;
        KeMemoryBarrier();
    }
    if (Runtime->BufferCounterStaged) {
        result = ntasi_agx_buffer_counter_rollback(
            Runtime->BufferCounterData, Runtime->BufferCounterSize,
            &Runtime->BufferCounter);
        if (result != NTASI_AGX_BUFFER_BACKING_OK)
            return STATUS_DEVICE_HARDWARE_ERROR;
        Runtime->BufferCounterStaged = FALSE;
        if (!NT_SUCCESS(AgxwQueuePublicationBufferCounterFlushLocked(
                Runtime->Adapter, Runtime->Submit)))
            return STATUS_DEVICE_HARDWARE_ERROR;
    }
    RtlZeroMemory(&platform, sizeof(platform));
    platform.context = Runtime;
    platform.boundary = AgxwSubmitPublicationBoundary;
    if (Runtime->Staged) {
        result = ntasi_agx_publication_coordinator_rollback(
            &ntasi_agx_ver_g14x, &Runtime->Submit->shadow,
            &Runtime->Rings, Runtime->Publications, Runtime->Channels,
            &Runtime->Owner, &platform, &Runtime->Coordinator);
        if (result != NTASI_AGX_PUBLICATION_COORDINATOR_OK)
            return AgxwSubmitPublicationStatus(result);
        Runtime->Staged = FALSE;
    }
    if (Runtime->Prepared) {
        result = ntasi_agx_publication_coordinator_abort(
            &Runtime->Owner, &Runtime->Coordinator);
        if (result != NTASI_AGX_PUBLICATION_COORDINATOR_OK)
            return AgxwSubmitPublicationStatus(result);
        Runtime->Prepared = FALSE;
    }
    if (Runtime->TransportPrepared) {
        result = ntasi_agx_transport_abort(
            &Runtime->TransportIdentity, &Runtime->Transport);
        if (result != NTASI_AGX_TRANSPORT_OK)
            return STATUS_DEVICE_HARDWARE_ERROR;
        Runtime->TransportPrepared = FALSE;
    }
    return STATUS_SUCCESS;
}

NTSTATUS AgxwSubmitPublicationTransportOnceLocked(
    _Inout_ PAGXW_SUBMIT_PUBLICATION Runtime,
    _Out_ BOOLEAN *Irreversible,
    _Out_ BOOLEAN *Committed)
{
    struct ntasi_agx_transport_platform platform;
    int result;

    if (Irreversible != NULL)
        *Irreversible = FALSE;
    if (Committed != NULL)
        *Committed = FALSE;
    if (Runtime == NULL || Runtime->Adapter == NULL ||
        Runtime->Submit == NULL || Irreversible == NULL ||
        Committed == NULL ||
        ((!Runtime->Prepared || !Runtime->Staged) && !Runtime->Consumed))
        return STATUS_INVALID_PARAMETER;
    if (!Runtime->TransportPrepared) {
        RtlZeroMemory(
            &Runtime->TransportIdentity,
            sizeof(Runtime->TransportIdentity));
        Runtime->TransportIdentity.token =
            Runtime->Submit->reservation.token;
        Runtime->TransportIdentity.queue_id =
            Runtime->Submit->reservation.queue_id;
        Runtime->TransportIdentity.queue_generation =
            Runtime->Submit->reservation.queue_generation;
        Runtime->TransportIdentity.pipe_mask =
            Runtime->Submit->reservation.pipe_mask;
        Runtime->TransportIdentity.priority = Runtime->Priority;
        result = ntasi_agx_transport_prepare(
            &Runtime->TransportIdentity, &Runtime->Transport);
        if (result != NTASI_AGX_TRANSPORT_OK)
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        Runtime->TransportPrepared = TRUE;
    }
    RtlZeroMemory(&platform, sizeof(platform));
    platform.context = Runtime;
    platform.send = AgxwSubmitPublicationSend;
    result = ntasi_agx_transport_commit(
        &Runtime->TransportIdentity, &platform, &Runtime->Transport);
    *Irreversible = ntasi_agx_transport_is_irreversible(
        &Runtime->TransportIdentity, &Runtime->Transport) ? TRUE : FALSE;
    if (*Irreversible && Runtime->BufferCounterStaged) {
        if (ntasi_agx_buffer_counter_commit(&Runtime->BufferCounter) !=
            NTASI_AGX_BUFFER_BACKING_OK)
            return STATUS_DEVICE_HARDWARE_ERROR;
        Runtime->BufferCounterStaged = FALSE;
        Runtime->BufferCounterCommitted = TRUE;
    }
    if (result == NTASI_AGX_TRANSPORT_OK) {
        *Committed = TRUE;
        return STATUS_SUCCESS;
    }
    if (ntasi_agx_transport_can_rollback(
            &Runtime->TransportIdentity, &Runtime->Transport))
        return STATUS_IO_TIMEOUT;
    if (result == NTASI_AGX_TRANSPORT_ERR_PLATFORM && *Irreversible)
        return STATUS_IO_TIMEOUT;
    return STATUS_DEVICE_HARDWARE_ERROR;
}

NTSTATUS AgxwSubmitPublicationConsumeLocked(
    _Inout_ PAGXW_SUBMIT_PUBLICATION Runtime)
{
    int result;

    if (Runtime == NULL || Runtime->Submit == NULL ||
        !Runtime->Prepared || !Runtime->Staged ||
        Runtime->Consumed ||
        (Runtime->Submit->materialized.render_count != 0u &&
         !Runtime->BufferCounterCommitted) ||
        !ntasi_agx_transport_is_irreversible(
            &Runtime->TransportIdentity, &Runtime->Transport))
        return STATUS_INVALID_PARAMETER;
    result = ntasi_agx_publication_coordinator_consume_irreversible(
        &Runtime->Owner, &Runtime->TransportIdentity, &Runtime->Transport,
        &Runtime->Coordinator, &Runtime->CoordinatorScratch);
    if (result != NTASI_AGX_PUBLICATION_COORDINATOR_OK)
        return AgxwSubmitPublicationStatus(result);
    Runtime->Prepared = FALSE;
    Runtime->Staged = FALSE;
    Runtime->Consumed = TRUE;
    return STATUS_SUCCESS;
}

static int AgxwSubmitResolveRetainedPhysical(
    void *Context, uint64_t PhysicalAddress, void *Destination, size_t Size)
{
    PAGXW_SUBMIT_READ_CONTEXT context =
        (PAGXW_SUBMIT_READ_CONTEXT)Context;
    uint64_t cpu_cookie = 0u;

    if (context == NULL || context->Adapter == NULL || Destination == NULL ||
        Size == 0u ||
        (!AgxwResolveUserUatCpuSpanLocked(
             context->Adapter, context->VmId, PhysicalAddress,
             (SIZE_T)Size, &cpu_cookie) &&
         !AgxwResolveGpuReadbackCpuSpanLocked(
             context->Adapter, PhysicalAddress, (SIZE_T)Size,
             &cpu_cookie))) {
        return -1;
    }
    KeMemoryBarrier();
    RtlCopyMemory(Destination, (const void *)(ULONG_PTR)cpu_cookie, Size);
    KeMemoryBarrier();
    return 0;
}

/*
 * Broadcast IPIs on the present path, made optional.
 *
 * Every CDD present issues KeIpiGenericCall to drain CPU write buffers on all
 * ten cores.  At 60Hz that is a continuous stream of all-core rendezvous
 * through the AIC Fast-IPI emulation -- the same per-line mask and IRQL
 * bookkeeping whose races this project has already recorded as bugcheck 0xC8,
 * and the same call an earlier IPI_WATCHDOG (0x1DB) was traced to.
 *
 * Measured 2026-08-17: with the GPU devnode stopped this machine runs
 * indefinitely; with the GPU running and compositing it dies with
 * IRQL_UNEXPECTED_VALUE (0xC8, all parameters zero) in about eighty seconds.
 * The present path is the only thing that broadcasts at that rate.
 *
 * AgxwCddIpiDrain in the devnode's driver key controls it: 1 keeps the
 * historical behaviour, 0 (the default) skips the broadcast.  Skipping can
 * only cost freshness of a source the copy already reads as entirely zero, so
 * nothing observable is traded away while the stability question is open.
 */
static volatile LONG AgxwCddIpiDrainState = 0;

BOOLEAN AgxwSubmitCddIpiDrainEnabled(PAGXW_ADAPTER Adapter)
{
    LONG cached = InterlockedCompareExchange(&AgxwCddIpiDrainState, 0, 0);

    if (cached == 0) {
        ULONG value = 0;

        cached = (Adapter != NULL &&
                  AgxwReadDriverKeyDword(Adapter->PhysicalDeviceObject,
                                         L"AgxwCddIpiDrain", &value) &&
                  value != 0u)
                     ? 1
                     : -1;
        (VOID)InterlockedExchange(&AgxwCddIpiDrainState, cached);
    }
    return cached > 0;
}

int AgxwSubmitReadPhysical(
    void *Context, uint64_t PhysicalAddress, void *Destination, size_t Size)
{
    typedef struct _AGXW_SUBMIT_READ_MDL {
        MDL Mdl;
        PFN_NUMBER Pfn[NTASI_AGX_UAT_PAGE_SIZE / PAGE_SIZE];
    } AGXW_SUBMIT_READ_MDL;
    AGXW_SUBMIT_READ_MDL read_mdl;
    PMDL mdl = &read_mdl.Mdl;
    const uint64_t page_mask = PAGE_SIZE - 1u;
    uint64_t page_base;
    SIZE_T page_offset;
    SIZE_T span;
    ULONG page_count;
    ULONG page;
    PPFN_NUMBER pfns;
    PVOID mapped_address;

    if (AgxwSubmitResolveRetainedPhysical(
            Context, PhysicalAddress, Destination, Size) == 0) {
        return 0;
    }
    /*
     * A SubmitCommandVirtual DMA buffer is a VidMm-owned system-memory
     * allocation.  Its GPU mapping is present in the process UAT, but unlike
     * imported page tables and KMD-owned submission backing it has no durable
     * aperture MDL/CPU alias.  The UAT walk has already authenticated the
     * exact physical span and GPU read permission before this callback is
     * reached.  A physical MmCopyMemory alias bypasses dirty write-back cache
     * lines in the UMD's persistent Lock2 mapping and therefore cannot be an
     * admission oracle on UMA.  Build a bounded cached alias for the already
     * authenticated PFNs instead, matching the CPU view AGX coherently owns.
     *
     * Keep table reads on AgxwSubmitResolveRetainedPhysical below.  Only the
     * translated DMA payload is allowed through this fallback.
     */
    if (Context == NULL || Destination == NULL || Size == 0u ||
        KeGetCurrentIrql() > APC_LEVEL || PhysicalAddress == 0u ||
        PhysicalAddress >= AGXW_SUBMIT_PHYSICAL_ADDRESS_LIMIT ||
        (uint64_t)Size >
            AGXW_SUBMIT_PHYSICAL_ADDRESS_LIMIT - PhysicalAddress) {
        return -1;
    }
    /* Invariant S8 (FAILURE-MODES-J813-GPU-POOL.md): Local Segment 2
     * (BackingPoolPartition) is a non-PFN reserved carveout mapped strictly
     * write-combined (MmWriteCombined) in EL0 and CDD. Never let MmCopyMemory
     * fail through to an MmCached alias on ARM64, which would leave clean
     * cacheable lines in L1/L2 that subsequent EL0 WC writes bypass and
     * corrupt future DMA command reads on slot reuse. */
    {
        PAGXW_ADAPTER adapter =
            ((PAGXW_SUBMIT_READ_CONTEXT)Context)->Adapter;
        /* G13 also places WC command rings in VidMm local memory, but
         * it never has an AGX3 session. Match the mapping used by Lock2
         * and CDD, including when the same DMA slot is recycled. */
        if (adapter != NULL &&
            (AgxwG17LocalPoolReady(adapter) ||
             (AgxwHardwareProfile(adapter)->id == AGXW_PROFILE_T6000_G13 &&
              InterlockedCompareExchange(&adapter->BackingPoolReady, 0, 0) != 0)) &&
            adapter->BackingPoolPartition.vidmm_local_size != 0u &&
            PhysicalAddress >= adapter->BackingPoolPartition.vidmm_local_base &&
            PhysicalAddress - adapter->BackingPoolPartition.vidmm_local_base <
                adapter->BackingPoolPartition.vidmm_local_size) {
            PHYSICAL_ADDRESS mapping_physical;
            SIZE_T local_offset = (SIZE_T)(PhysicalAddress & page_mask);
            SIZE_T local_bytes;
            PVOID io_mapped;

            if ((uint64_t)Size > adapter->BackingPoolPartition.vidmm_local_size -
                    (PhysicalAddress - adapter->BackingPoolPartition.vidmm_local_base) ||
                Size > SIZE_MAX - local_offset)
                return -1;
            local_bytes = (local_offset + Size + PAGE_SIZE - 1u) & ~(SIZE_T)page_mask;
            if (local_bytes == 0u || local_bytes > NTASI_AGX_UAT_PAGE_SIZE)
                return -1;
            mapping_physical.QuadPart = (LONGLONG)(PhysicalAddress & ~page_mask);
            io_mapped = MmMapIoSpaceEx(
                mapping_physical, local_bytes,
                PAGE_READONLY | PAGE_WRITECOMBINE);
            if (io_mapped == NULL)
                return -1;
            KeMemoryBarrier();
            RtlCopyMemory(Destination, (const uint8_t *)io_mapped + local_offset, Size);
            KeMemoryBarrier();
            MmUnmapIoSpace(io_mapped, local_bytes);
            return 0;
        }
    }
    /* Fast path when the caller has already proven the DMA range coherent in
     * RAM (WC writes released via dsb sy, or WB lines cleaned via
     * KeFlushIoBuffers): MmCopyMemory uses a private per-CPU mapping without
     * global System-PTE allocation or cross-CPU MmUnmapLockedPages TLB IPIs. */
    if (((PAGXW_SUBMIT_READ_CONTEXT)Context)->PhysicalCoherent) {
        MM_COPY_ADDRESS copy_addr;
        SIZE_T copied = 0u;
        copy_addr.PhysicalAddress.QuadPart = (LONGLONG)PhysicalAddress;
        if (NT_SUCCESS(MmCopyMemory(
                Destination, copy_addr, Size,
                MM_COPY_MEMORY_PHYSICAL, &copied)) &&
            copied == Size) {
            return 0;
        }
    }
    page_offset = (SIZE_T)(PhysicalAddress & page_mask);
    if (Size > SIZE_MAX - page_offset)
        return -1;
    span = page_offset + Size;
    page_count = (ULONG)((span + PAGE_SIZE - 1u) >> PAGE_SHIFT);
    if (page_count == 0u ||
        page_count > NTASI_AGX_UAT_PAGE_SIZE / PAGE_SIZE)
        return -1;
    page_base = PhysicalAddress & ~page_mask;
    RtlZeroMemory(&read_mdl, sizeof(read_mdl));
    MmInitializeMdl(mdl, NULL, (SIZE_T)page_count * PAGE_SIZE);
    pfns = MmGetMdlPfnArray(mdl);
    if (pfns == NULL)
        return -1;
    for (page = 0u; page < page_count; page++) {
        pfns[page] = (PFN_NUMBER)(
            (page_base + (uint64_t)page * PAGE_SIZE) >> PAGE_SHIFT);
    }
    mdl->MdlFlags |= MDL_PAGES_LOCKED;
    mapped_address = MmMapLockedPagesSpecifyCache(
        mdl, KernelMode, MmCached, NULL, FALSE,
        NormalPagePriority | MdlMappingNoExecute);
    if (mapped_address == NULL)
        return -1;
    KeFlushIoBuffers(mdl, TRUE, TRUE);
    KeMemoryBarrier();
    RtlCopyMemory(
        Destination,
        (const uint8_t *)mapped_address + page_offset,
        Size);
    KeMemoryBarrier();
    KeFlushIoBuffers(mdl, TRUE, TRUE);
    MmUnmapLockedPages(mapped_address, mdl);
    return 0;
}

int AgxwSubmitRead64(
    void *Context, uint64_t PhysicalAddress, uint64_t *Value)
{
    PAGXW_SUBMIT_READ_CONTEXT context =
        (PAGXW_SUBMIT_READ_CONTEXT)Context;
    PAGXW_ADAPTER adapter = context != NULL ? context->Adapter : NULL;
    const struct ntasi_agx_resource_range *ttbs;
    uint64_t offset;

    /* TTBS is firmware-reserved DRAM mapped through the validated _CRS
     * aperture. Descendant tables are read only through mapper/table-shadow
     * CPU cookies retained under DeviceLock; arbitrary physical remapping is
     * neither necessary nor safe during a concurrent VidMm lifetime. */
    if (adapter != NULL && Value != NULL &&
        adapter->ApertureBases[NTASI_AGX_RESOURCE_TTBS] != NULL) {
        ttbs = &adapter->ResourceInventory.ranges[
            NTASI_AGX_RESOURCE_TTBS];
        if (ttbs->start != 0u && PhysicalAddress >= ttbs->start) {
            offset = PhysicalAddress - ttbs->start;
            if (offset <= ttbs->length &&
                sizeof(*Value) <= ttbs->length - offset) {
                KeMemoryBarrier();
                RtlCopyMemory(
                    Value,
                    (const uint8_t *)adapter->ApertureBases[
                        NTASI_AGX_RESOURCE_TTBS] + (SIZE_T)offset,
                    sizeof(*Value));
                KeMemoryBarrier();
                return 0;
            }
        }
    }
    return AgxwSubmitResolveRetainedPhysical(
        Context, PhysicalAddress, Value, sizeof(*Value));
}

NTSTATUS AgxwSubmitDmaStatus(int Result)
{
    switch (Result) {
    case AGXW_DMA_COPY_OK:
        return STATUS_SUCCESS;
    case AGXW_DMA_COPY_ERR_ARGUMENT:
    case AGXW_DMA_COPY_ERR_RANGE:
    case AGXW_DMA_COPY_ERR_HEADER:
        return STATUS_INVALID_PARAMETER;
    case AGXW_DMA_COPY_ERR_PERMISSION:
        return STATUS_ACCESS_DENIED;
    case AGXW_DMA_COPY_ERR_TRANSLATION:
        return STATUS_INVALID_ADDRESS;
    case AGXW_DMA_COPY_ERR_READ:
    default:
        return STATUS_DEVICE_DATA_ERROR;
    }
}

/* G17 render: TTBAT[ctx] lives in the boot session's TTBS region; every table
 * below it is a retained VidMm twin (or a G17 device table), read through the
 * same retained-alias reader the G14 path uses. */
int AgxwSubmitG17Read64(
    void *Context, uint64_t PhysicalAddress, uint64_t *Value)
{
    PAGXW_SUBMIT_READ_CONTEXT context = (PAGXW_SUBMIT_READ_CONTEXT)Context;

    if (context == NULL || context->Adapter == NULL || Value == NULL)
        return -1;
    if (AgxwG17RenderVmTtbsRead64(
            context->Adapter, context->VmId, PhysicalAddress, Value) == 0)
        return 0;
    return AgxwSubmitResolveRetainedPhysical(
        Context, PhysicalAddress, Value, sizeof(*Value));
}

/* DeviceLock held, PASSIVE. Resolve the G17 context, fetch the ADM1 DMA
 * buffer through the VM's published TTBAT slot with the J813 geometry, and
 * hand the drm_asahi command to the VM's job (AppleAgxWddmUnifiedRender.c). This
 * runs before every G14 stage of SubmitCommandVirtual, in particular before
 * the incomplete-write-set short-circuit. */
NTSTATUS AgxwSubmitG17Locked(
    PAGXW_ADAPTER Adapter, const DXGKARG_SUBMITCOMMANDVIRTUAL *Submit,
    uint8_t *Cmdbuf, SIZE_T CmdbufCapacity, uint32_t *DiagVmId,
    BOOLEAN *ArmPoll, BOOLEAN *WakeTaWatch)
{
    AGXW_SUBMIT_READ_CONTEXT read_context;
    struct agxw_dma_copy_source source;
    struct agxw_dma_header header;
    PAGXW_CONTEXT context = NULL;
    uint64_t failure_va = 0u;
    uint64_t ttbat = 0u;
    uint32_t vm_id = 0u;
    uint32_t g17_context = 0u;
    NTSTATUS status;
    int result;

    *ArmPoll = FALSE;
    status = AgxwG17RenderResolveContextLocked(
        Adapter, Submit->hContext, &context, &vm_id);
    if (!NT_SUCCESS(status)) {
        AgxwG17RenderJournal(Adapter, AGXW_G17_DDI_SUBMIT,
                             AGXW_G17_REASON_CONTEXT, status, 0u,
                             Submit->SubmissionFenceId);
        return status;
    }
    *DiagVmId = vm_id;
    /* 0.19.17.0: a process whose paging updates were dropped never reaches
     * the GPU again (FAILURE-MODES-singlepage.md D4); journaled there. */
    status = AgxwG17RenderBindsDroppedLocked(
        Adapter, context, vm_id, Submit->SubmissionFenceId);
    if (!NT_SUCCESS(status))
        return status;
    if (agxw_profile_submit_private_validate(
            AgxwHardwareProfile(Adapter),
            (const struct agxw_submit_private *)Submit->pDmaBufferPrivateData,
            Submit->DmaBufferUmdPrivateDataSize) != 0) {
        AgxwG17RenderJournal(Adapter, AGXW_G17_DDI_SUBMIT,
                             AGXW_G17_REASON_PRIVATE_DATA,
                             STATUS_INVALID_PARAMETER, vm_id,
                             Submit->DmaBufferUmdPrivateDataSize);
        return STATUS_INVALID_PARAMETER;
    }
    if (!AgxwG17RenderVmWalkLocked(Adapter, vm_id, &g17_context, &ttbat)) {
        AgxwG17RenderJournal(Adapter, AGXW_G17_DDI_SUBMIT,
                             AGXW_G17_REASON_VM_NOT_PUBLISHED,
                             STATUS_INVALID_DEVICE_STATE, vm_id,
                             Submit->SubmissionFenceId);
        return STATUS_INVALID_DEVICE_STATE;
    }
    /* Do not open/modify a job under an unadvertised write-ownership ABI.
     * J715's render-only start (G17OffscreenV6) takes v6 beside v1/v3/v5:
     * the profile check above took the record whole, its write vector
     * included (no primary exists on that start; G5b). */
    if (!Adapter->G17OffscreenV6 &&
        Adapter->G17PrimaryWriteContract !=
        (((const struct agxw_submit_private *)Submit->pDmaBufferPrivateData)->version ==
            AGXW_SUBMIT_PRIVATE_VERSION_V6)) {
        /* First-draw experiment: the refusal is journalled (sampled). */
        if (Adapter->J813FirstDrawLift)
            AgxwG17RenderJournalVersionRefused(
                Adapter, STATUS_NOT_SUPPORTED, AGXW_UNIFIED_FD_SITE_DISPATCH,
                ((const struct agxw_submit_private *)Submit->pDmaBufferPrivateData)->version);
        return STATUS_NOT_SUPPORTED;
    }
    RtlZeroMemory(&read_context, sizeof(read_context));
    RtlZeroMemory(&source, sizeof(source));
    RtlZeroMemory(&header, sizeof(header));
    read_context.Adapter = Adapter;
    read_context.VmId = vm_id;
    /* Wave 3: match AgxwG17rReadPhysical — DMA command buffers are coherent on
     * G17 UMA so MmCopyMemory(MM_COPY_MEMORY_PHYSICAL) avoids System-PTE alloc
     * and cross-CPU TLB shootdown IPIs, while keeping MmMapLockedPagesSpecifyCache
     * as fallback if MmCopyMemory ever fails. */
    KeMemoryBarrier();
    read_context.PhysicalCoherent = TRUE;
    source.read64 = AgxwSubmitG17Read64;
    source.read = AgxwSubmitReadPhysical;
    source.context = &read_context;
    source.ttbat_physical = ttbat;
    source.vm_id = g17_context;
    /* Sync any shadowed 16 KiB UMA slab covering the DMA command buffer before
     * reading AGXW_DMA_HEADER / command payloads from physical memory. Share a
     * single copy epoch across DMA-buffer sync, control-stream/CpuAuth sync,
     * and AgxwPrimaryWritesAcquireLocked so shadowed pages are copied at most
     * once per submission instead of 2-3 times with repeated TLB shootdowns. */
    {
        uint64_t submit_shadow_epoch = 0u;
        BOOLEAN owns_shadow_epoch = FALSE;
        if (AgxwG17RenderHasLiveShadowSlabs(Adapter) &&
            Adapter->AllocationShadowActiveCopyEpoch == 0u) {
            status = AgxwBeginAllocationShadowCopyEpochLocked(
                Adapter, &submit_shadow_epoch);
            if (!NT_SUCCESS(status))
                return status;
            owns_shadow_epoch = TRUE;
        }
        if (AgxwG17RenderHasLiveShadowSlabs(Adapter)) {
            status = AgxwSyncNonPrimaryShadowRangeForGpuLocked(
                Adapter, vm_id, (uint64_t)Submit->DmaBufferVirtualAddress,
                (uint64_t)Submit->DmaBufferSize);
            if (NT_SUCCESS(status) && Adapter->ShadowCopyInQueueCount != 0u)
                status = AgxwFlushShadowCopyInQueueLocked(Adapter);
            if (!NT_SUCCESS(status)) {
                AgxwDiscardShadowCopyInQueueLocked(Adapter);
                if (owns_shadow_epoch)
                    (VOID)AgxwEndAllocationShadowCopyEpochLocked(
                        Adapter, submit_shadow_epoch);
                return status;
            }
        }
        result = agxw_dma_fetch_command_profile(
            AgxwHardwareProfile(Adapter), &source,
            (uint64_t)Submit->DmaBufferVirtualAddress, Submit->DmaBufferSize,
            Cmdbuf, CmdbufCapacity, &header, &failure_va);
        status = AgxwSubmitDmaStatus(result);
        if (!NT_SUCCESS(status)) {
            AgxwDiscardShadowCopyInQueueLocked(Adapter);
            if (owns_shadow_epoch)
                (VOID)AgxwEndAllocationShadowCopyEpochLocked(
                    Adapter, submit_shadow_epoch);
            AgxwG17RenderJournal(Adapter, AGXW_G17_DDI_SUBMIT,
                                 AGXW_G17_REASON_DMA_FETCH, result,
                                 vm_id | (g17_context << 8),
                                 failure_va != 0u
                                     ? failure_va
                                     : (uint64_t)Submit->DmaBufferVirtualAddress);
            return status;
        }
        status = AgxwG17RenderSubmitLocked(
            Adapter, context, vm_id, Cmdbuf, header.cmdbuf_size,
            (const struct agxw_submit_private *)Submit->pDmaBufferPrivateData,
            Submit->DmaBufferUmdPrivateDataSize,
            Submit->SubmissionFenceId, ArmPoll, WakeTaWatch);
        if (!NT_SUCCESS(status))
            AgxwDiscardShadowCopyInQueueLocked(Adapter);
        if (owns_shadow_epoch) {
            NTSTATUS epoch_status = AgxwEndAllocationShadowCopyEpochLocked(
                Adapter, submit_shadow_epoch);
            if (NT_SUCCESS(status) && !NT_SUCCESS(epoch_status))
                status = epoch_status;
        }
        return status;
    }
}

NTSTATUS AgxwSubmitArgumentsValidate(
    PAGXW_ADAPTER Adapter,
    const DXGKARG_SUBMITCOMMANDVIRTUAL *Submit)
{
    uint64_t total;

    if (Adapter == NULL || Submit == NULL || Submit->hContext == NULL ||
        Submit->pDmaBufferPrivateData == NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;
    if (Submit->NodeOrdinal != AGXW_NODE_3D ||
        Submit->EngineOrdinal != 0u || Submit->Flags.Value != 0u)
        return STATUS_INVALID_PARAMETER;
    if (Submit->DmaBufferSize <= sizeof(struct agxw_dma_header) ||
        Submit->DmaBufferSize >
            AGXW_MAX_CMDBUF_BYTES + sizeof(struct agxw_dma_header) ||
        Submit->DmaBufferVirtualAddress == 0u)
        return STATUS_INVALID_PARAMETER;
    if (Submit->DmaBufferUmdPrivateDataSize <
            sizeof(struct agxw_submit_private) ||
        Submit->DmaBufferUmdPrivateDataSize >
            Adapter->ContextInfoTemplate.DmaBufferPrivateDataSize ||
        Submit->DmaBufferPrivateDataSize <
            Submit->DmaBufferUmdPrivateDataSize ||
        Submit->DmaBufferPrivateDataSize >
            Adapter->ContextInfoTemplate.DmaBufferPrivateDataSize)
        return STATUS_INVALID_PARAMETER;
    {
        const struct agxw_submit_private *p = Submit->pDmaBufferPrivateData;
        /* G17OffscreenV6 (J715's render-only start): v6 for offscreen work,
         * checked whole by the profile in AgxwSubmitG17Locked. */
        if (p->version == AGXW_SUBMIT_PRIVATE_VERSION_V6 &&
            Adapter->Identity.gpu_generation != 13u &&
            !Adapter->G17OffscreenV6 &&
            (!Adapter->G17PrimaryWriteContract ||
             !agxw_profile_is_unified(AgxwHardwareProfile(Adapter))))
            return STATUS_NOT_SUPPORTED;
        if (Adapter->G17PrimaryWriteContract &&
            p->version != AGXW_SUBMIT_PRIVATE_VERSION_V6) {
            /* First-draw experiment: a UMD sending another version is
             * visible in the journal (sampled), not only in the event log. */
            if (Adapter->J813FirstDrawLift)
                AgxwG17RenderJournalVersionRefused(
                    Adapter, STATUS_REVISION_MISMATCH,
                    AGXW_UNIFIED_FD_SITE_VALIDATE, p->version);
            return STATUS_REVISION_MISMATCH;
        }
    }
    total = (uint64_t)Submit->DmaBufferVirtualAddress +
            (uint64_t)Submit->DmaBufferSize;
    if (total < (uint64_t)Submit->DmaBufferVirtualAddress)
        return STATUS_INTEGER_OVERFLOW;
    return STATUS_SUCCESS;
}

BOOLEAN AgxwSubmitPlanContainsRender(
    const struct ntasi_agx_submit_plan *Plan)
{
    uint32_t index;

    for (index = 0u; index < Plan->hardware_command_count; index++) {
        if (Plan->commands[index].cmd_type ==
            NTASI_KMD_UAPI_CMD_RENDER)
            return TRUE;
    }
    return FALSE;
}

/*
 * DeviceLock-held on entry and return.  Wait before building the immutable
 * submit plan, not after it.  The .243 hardware run proved why: the prior
 * compute retired while the old post-plan wait had DeviceLock dropped, so its
 * Event slot was released but the already-built render plan still contained
 * an index-zero CDM barrier.  Materialization then correctly rejected that
 * stale slot with STATUS_DEVICE_CONFIGURATION_ERROR and DWM stayed black.
 *
 * Give the completion worker a bounded DeviceLock-free window, re-resolve the
 * exact context after every drop, and re-query the queue's prior-event state.
 * Preflight consumes only that final lock-consistent snapshot.  A source
 * still executing at the deadline retains its byte-exact firmware barrier;
 * a retired source never leaves a stale barrier referring to a freed slot.
 */
VOID AgxwSubmitScratchRelease(PAGXW_ADAPTER Adapter)
{
    if (Adapter == NULL)
        return;
    /* Only ever released at teardown, where no submission can be in flight. */
    if (Adapter->SubmitScratchCmdbuf != NULL) {
        ExFreePoolWithTag(Adapter->SubmitScratchCmdbuf,
                          AGXW_SUBMIT_CMDBUF_TAG);
        Adapter->SubmitScratchCmdbuf = NULL;
    }
    if (Adapter->SubmitScratchPreflight != NULL) {
        ExFreePoolWithTag(Adapter->SubmitScratchPreflight,
                          AGXW_SUBMIT_PREFLIGHT_TAG);
        Adapter->SubmitScratchPreflight = NULL;
    }
    if (Adapter->SubmitScratchMemoryPlan != NULL) {
        ExFreePoolWithTag(Adapter->SubmitScratchMemoryPlan,
                          AGXW_SUBMIT_MEMORY_TAG);
        Adapter->SubmitScratchMemoryPlan = NULL;
    }
    if (Adapter->SubmitScratchTransaction != NULL) {
        ExFreePoolWithTag(Adapter->SubmitScratchTransaction,
                          AGXW_SUBMIT_TRANSACTION_TAG);
        Adapter->SubmitScratchTransaction = NULL;
    }
    if (Adapter->SubmitScratchPublication != NULL) {
        ExFreePoolWithTag(Adapter->SubmitScratchPublication,
                          AGXW_SUBMIT_PUBLICATION_TAG);
        Adapter->SubmitScratchPublication = NULL;
    }
    if (Adapter->SubmitResolutionScratch != NULL) {
        if (Adapter->SubmitResolutionScratch->owner_storage != NULL) {
            RtlZeroMemory(
                Adapter->SubmitResolutionScratch->owner_storage,
                sizeof(*Adapter->SubmitResolutionScratch->owner_storage));
            ExFreePoolWithTag(
                Adapter->SubmitResolutionScratch->owner_storage,
                AGXW_SUBMIT_OWNER_TAG);
            Adapter->SubmitResolutionScratch->owner_storage = NULL;
        }
        RtlZeroMemory(
            Adapter->SubmitResolutionScratch,
            sizeof(*Adapter->SubmitResolutionScratch));
        ExFreePoolWithTag(
            Adapter->SubmitResolutionScratch,
            AGXW_SUBMIT_RESOLUTION_TAG);
        Adapter->SubmitResolutionScratch = NULL;
    }
    Adapter->SubmitScratchCmdbufBytes = 0u;
    (VOID)InterlockedExchange(&Adapter->SubmitScratchInUse, 0);
}

/* One reusable set of the five per-submission buffers. Allocation failure is
 * not fatal: a NULL member simply leaves every submission on the original pool
 * path. */
VOID AgxwSubmitScratchProvision(PAGXW_ADAPTER Adapter)
{
    if (Adapter == NULL)
        return;
    Adapter->SubmitScratchCmdbufBytes = (SIZE_T)AGXW_WDDM_LARGE_PAGE_SIZE;
    Adapter->SubmitScratchCmdbuf = ExAllocatePool2(
        POOL_FLAG_NON_PAGED, Adapter->SubmitScratchCmdbufBytes,
        AGXW_SUBMIT_CMDBUF_TAG);
    Adapter->SubmitScratchPreflight = ExAllocatePool2(
        POOL_FLAG_PAGED, sizeof(struct agxw_submit_preflight),
        AGXW_SUBMIT_PREFLIGHT_TAG);
    Adapter->SubmitScratchMemoryPlan = ExAllocatePool2(
        POOL_FLAG_PAGED, sizeof(struct ntasi_agx_submission_memory_plan),
        AGXW_SUBMIT_MEMORY_TAG);
    Adapter->SubmitScratchTransaction = ExAllocatePool2(
        POOL_FLAG_NON_PAGED, sizeof(struct agxw_submit_transaction),
        AGXW_SUBMIT_TRANSACTION_TAG);
    Adapter->SubmitScratchPublication = ExAllocatePool2(
        POOL_FLAG_NON_PAGED, sizeof(AGXW_SUBMIT_PUBLICATION),
        AGXW_SUBMIT_PUBLICATION_TAG);
    if (Adapter->SubmitScratchCmdbuf == NULL ||
        Adapter->SubmitScratchPreflight == NULL ||
        Adapter->SubmitScratchMemoryPlan == NULL ||
        Adapter->SubmitScratchTransaction == NULL ||
        Adapter->SubmitScratchPublication == NULL) {
        AgxwSubmitScratchRelease(Adapter);
        return;
    }
    /* Optional optimization storage. Its absence does not withdraw the five
     * established scratch buffers or change submission behavior. */
    Adapter->SubmitResolutionScratch =
        (struct agxw_submit_resolution_scratch *)ExAllocatePool2(
            POOL_FLAG_PAGED, sizeof(*Adapter->SubmitResolutionScratch),
            AGXW_SUBMIT_RESOLUTION_TAG);
    if (Adapter->SubmitResolutionScratch != NULL) {
        /* Stamps make per-submit reset O(1), but the first epoch still needs
         * a known-empty table. Pool contents are not implicitly zeroed. */
        agxw_submit_resolution_storage_reset(
            &Adapter->SubmitResolutionScratch->resolution);
        /* Ownership reuse is independently optional. A failure here keeps
         * the established VA translation cache fully enabled. Owner slots do
         * not need a bulk reset: publishing a current-stamp VA clears its
         * corresponding owner slot before that slot can be observed. */
        Adapter->SubmitResolutionScratch->owner_storage =
            (struct agxw_submit_owner_storage *)ExAllocatePool2(
                POOL_FLAG_PAGED,
                sizeof(*Adapter->SubmitResolutionScratch->owner_storage),
                AGXW_SUBMIT_OWNER_TAG);
    }
}


/* Every blocking wait in the submit DDI goes through here.
 *
 * SUBMIT_PERF ticks is QPC wall-clock over the whole DDI, so a 1 ms
 * KeDelayExecutionThread is indistinguishable in it from 1 ms of real work.
 * That made "the driver computes too much" and "the driver waits on the
 * previous submit" the same number, and they have completely different fixes.
 * Count the sleeps and their elapsed time separately. */
VOID AgxwSubmitDelayCounted(
    _Inout_ PAGXW_ADAPTER Adapter, _In_ PLARGE_INTEGER Delay,
    _Inout_ volatile LONG64 *Ticks, _Inout_ volatile LONG64 *Sleeps,
    _In_opt_ PKEVENT Event)
{
    LARGE_INTEGER start;
    BOOLEAN measure = Adapter != NULL &&
                      AgxwDiagnosticsCountersEnabled(Adapter);

    start.QuadPart = measure ? KeQueryPerformanceCounter(NULL).QuadPart : 0;
    /* With an event, wake on the completion itself and use Delay only as the
     * upper bound. KeDelayExecutionThread rounds a 1 ms request up to system
     * timer granularity -- measured 8.15 ms -- so a pure sleep here waits on a
     * timer to notice a retirement the firmware doorbell interrupt already
     * delivered. Callers that sleep while HOLDING DeviceLock must pass NULL:
     * the signaller needs that same lock, so waiting on the event there would
     * deadlock rather than merely stall. */
    if (Event != NULL)
        (void)KeWaitForSingleObject(
            Event, Executive, KernelMode, FALSE, Delay);
    else
        (void)KeDelayExecutionThread(KernelMode, FALSE, Delay);
    if (!measure)
        return;
    {
        LARGE_INTEGER end = KeQueryPerformanceCounter(NULL);

        if (end.QuadPart >= start.QuadPart)
            (void)InterlockedExchangeAdd64(Ticks, end.QuadPart - start.QuadPart);
    }
    (void)InterlockedIncrement64(Sleeps);
}

/* Poisoning completion is how a submit failure becomes a WHOLE-ADAPTER
 * failure: the next mailbox drain sees CompletionPoisoned and answers
 * STATUS_DEVICE_HARDWARE_ERROR, which used to mark the firmware down and turn
 * every CreateAllocation into STATUS_INVALID_PARAMETER (measured 119 refusals
 * and a black desktop from ONE stage-15 backing-prepare failure).  There are
 * sixteen places in this file that set that latch and not one of them recorded
 * which, so POISON_SITE read 0 and the first mover was unknowable.  Record it,
 * first-wins, using site codes above the AGXW_POISON_SITE_* range owned by
 * AppleAgxWddmCompletion.c so the two never collide. */
VOID AgxwSubmitNotePoison(PAGXW_ADAPTER Adapter, LONG Site)
{
    /* The site is forensics only -- CompletionPoisoned is the flag that
     * actually changes behaviour, and it is set by the caller regardless. */
    if (Adapter == NULL || !AgxwDiagnosticsCountersEnabled(Adapter))
        return;
    (void)InterlockedCompareExchange(
        &Adapter->CompletionPoisonSite, Site, 0);
}

/* ---------------------------------------------------------------------------
 * The runtime diagnostics gate
 *
 * Everything below named AgxwSubmitDiagCapture* is per-submission forensics,
 * and it is not free.  A single submission walks the UAT for the CDM stream,
 * the USC exec base, up to twenty render blocks and the compute pipeline/code
 * pages, then copies 124 compute words and roughly 250 render words out of GPU
 * memory -- every array preceded by its own page walk and physical read.  On
 * the DWM/D3D11 hot path that dominates DxgkDdiSubmitCommandVirtual.
 *
 * AgxwDiagnosticsLevel in the devnode driver key (see AGXW_DIAG_LEVEL_* in
 * agxw_contract.h) now selects how much of it runs, snapshotted once at
 * StartDevice and tested here with a plain volatile load. The default is OFF;
 * a full capture must be requested explicitly for one diagnostic boot.
 *
 * NOTHING in this file is unconditional.  AGXW_DIAG_LEVEL_OFF means exactly
 * that: not a walk, not a copy, not a single InterlockedIncrement of a
 * counter.  Level 1 keeps only the stores that are already-in-a-register
 * scalars (entry/failure counts, plan facts, transport status) for a machine
 * that still wants to know submissions are arriving; level 0 gives that up
 * too.  Counters that this driver READS to decide what to do -- SubmitInFlight,
 * SubmissionPublicationInFlight, the poison latches, Started/Stopping,
 * AllocationFallbackInUse -- are control state, not diagnostics, and are
 * deliberately untouched by the gate.
 * ------------------------------------------------------------------------- */

/* Byte spans of the AGXW_ADAPTER ranges owned exclusively by the capture
 * family.  Pinned: a field inserted into any of them that is NOT capture-owned
 * would otherwise be silently stamped "not captured" by the seed below. */
#define AGXW_DIAG_SPAN(First, Limit)                                        \
    ((SIZE_T)(FIELD_OFFSET(AGXW_ADAPTER, Limit) -                           \
              FIELD_OFFSET(AGXW_ADAPTER, First)))

_Static_assert(
    AGXW_DIAG_SPAN(SubmitDiagVmId, SubmitDiagWorkDvaLow) == 108u,
    "plan capture span");
_Static_assert(
    AGXW_DIAG_SPAN(SubmitDiagDmaVmId, SubmitTransportAttempts) == 92u,
    "dma path capture span");
_Static_assert(
    AGXW_DIAG_SPAN(SubmitComputeHelperBinary, SubmitRenderGeneration) == 808u,
    "compute capture span");
_Static_assert(
    AGXW_DIAG_SPAN(SubmitRenderGeneration, SubmitBarrierElisionAttemptCount) ==
        4760u,
    "render capture span");

/* Say "never measured", once.
 *
 * A gated boot must not leave zeroes where a measurement used to be: a zero
 * walk status reads as NTASI_AGX_UAT_OK and a zero captured word reads as an
 * observed zero, and this project has already lost time to exactly that
 * confusion.  Stamp every capture-owned range with AGXW_DIAG_NOT_CAPTURED_BYTE
 * the first time a capture is refused, then never again -- so the cost is one
 * InterlockedCompareExchange per submission, not one memset.
 *
 * DeviceLock is held by every caller. */
static VOID AgxwSubmitDiagSeedNotCapturedLocked(
    _Inout_opt_ PAGXW_ADAPTER Adapter)
{
    if (Adapter == NULL)
        return;
    if (InterlockedCompareExchange(
            &Adapter->SubmitDiagNotCapturedSeeded, 1, 0) != 0)
        return;
    RtlFillMemory(
        (PVOID)(ULONG_PTR)&Adapter->SubmitDiagVmId,
        AGXW_DIAG_SPAN(SubmitDiagVmId, SubmitDiagWorkDvaLow),
        AGXW_DIAG_NOT_CAPTURED_BYTE);
    RtlFillMemory(
        (PVOID)(ULONG_PTR)&Adapter->SubmitDiagDmaVmId,
        AGXW_DIAG_SPAN(SubmitDiagDmaVmId, SubmitTransportAttempts),
        AGXW_DIAG_NOT_CAPTURED_BYTE);
    RtlFillMemory(
        (PVOID)(ULONG_PTR)&Adapter->SubmitComputeHelperBinary,
        AGXW_DIAG_SPAN(SubmitComputeHelperBinary, SubmitRenderGeneration),
        AGXW_DIAG_NOT_CAPTURED_BYTE);
    RtlFillMemory(
        (PVOID)(ULONG_PTR)&Adapter->SubmitRenderGeneration,
        AGXW_DIAG_SPAN(SubmitRenderGeneration,
                       SubmitBarrierElisionAttemptCount),
        AGXW_DIAG_NOT_CAPTURED_BYTE);
    KeMemoryBarrier();
}

/* May the expensive capture family run?  On the first refusal this also
 * stamps the "not captured" sentinel, so a caller never has to remember to. */
static BOOLEAN AgxwSubmitDiagCaptureAllowed(_Inout_opt_ PAGXW_ADAPTER Adapter)
{
    if (Adapter == NULL)
        return FALSE;
    if (AgxwDiagnosticsCaptureEnabled(Adapter))
        return TRUE;
    AgxwSubmitDiagSeedNotCapturedLocked(Adapter);
    return FALSE;
}

VOID AgxwSubmitDiagStore64(
    _Out_ volatile LONG *Low, _Out_ volatile LONG *High, uint64_t Value)
{
    (void)InterlockedExchange(Low, (LONG)(uint32_t)Value);
    (void)InterlockedExchange(High, (LONG)(uint32_t)(Value >> 32));
}

static LONG AgxwSubmitDiagRecordFullscreenRender(
    _Inout_ PAGXW_ADAPTER Adapter, uint32_t SubmitGeneration,
    uint32_t Width, uint32_t Height, uint64_t TargetDva,
    uint64_t TargetPa, int WalkStatus)
{
    LONG serial;
    struct agxw_fullscreen_render_event *event;

    serial = InterlockedIncrement(&Adapter->FullscreenRenderEventCount);
    if (serial <= 0) {
        (void)InterlockedExchange(&Adapter->FullscreenRenderEventCount, 1);
        serial = 1;
    }
    event = &Adapter->FullscreenRenderEvents[
        ((uint32_t)serial - 1u) % AGXW_SCANOUT_EVENT_RING_COUNT];
    RtlZeroMemory(event, sizeof(*event));
    event->submit_generation = SubmitGeneration;
    event->width = Width;
    event->height = Height;
    event->target_dva_low = (uint32_t)TargetDva;
    event->target_dva_high = (uint32_t)(TargetDva >> 32);
    event->target_pa_low = (uint32_t)TargetPa;
    event->target_pa_high = (uint32_t)(TargetPa >> 32);
    event->walk_status = WalkStatus;
    KeMemoryBarrier();
    (void)InterlockedExchange((volatile LONG *)&event->serial, serial);
    return serial;
}

/* Name the GPU VA that failed a submission-validation UAT walk.  Sticky-first:
 * the earliest rejection explains the cause, and later ones are usually the
 * same range re-declared by the next frame. */
static VOID AgxwSubmitDiagNoteWalkFailure(
    _Inout_opt_ PAGXW_ADAPTER Adapter, uint32_t Site, uint32_t VmId,
    uint64_t GpuVa)
{
    if (Adapter == NULL || !AgxwDiagnosticsCountersEnabled(Adapter))
        return;
    if (InterlockedCompareExchange(
            &Adapter->SubmitDiagWalkFailSite, (LONG)Site, 0) != 0)
        return;
    (void)InterlockedExchange(&Adapter->SubmitDiagWalkFailVm, (LONG)VmId);
    AgxwSubmitDiagStore64(
        &Adapter->SubmitDiagWalkFailVaLow,
        &Adapter->SubmitDiagWalkFailVaHigh, GpuVa);
}

VOID AgxwSubmitDiagDdiEnter(
    _Inout_opt_ PAGXW_ADAPTER Adapter,
    _In_opt_ const DXGKARG_SUBMITCOMMANDVIRTUAL *Submit)
{
    uint64_t context = 0u;
    uint64_t dma_va = 0u;

    if (Adapter == NULL || !AgxwDiagnosticsCountersEnabled(Adapter) ||
        (Submit != NULL && Submit->Flags.Paging))
        return;
    (void)InterlockedIncrement(&Adapter->SubmitDiagDdiEntryCount);
    (void)InterlockedExchange(&Adapter->SubmitDiagDdiStage, 1);
    (void)InterlockedExchange(
        &Adapter->SubmitDiagDdiStatus, (LONG)STATUS_PENDING);
    if (Submit != NULL) {
        context = AGXW_DIAG_NO_POINTER(Submit->hContext); /* K1 */
        dma_va = (uint64_t)Submit->DmaBufferVirtualAddress;
        (void)InterlockedExchange(
            &Adapter->SubmitDiagDdiFlags, (LONG)Submit->Flags.Value);
        (void)InterlockedExchange(
            &Adapter->SubmitDiagDdiNode, (LONG)Submit->NodeOrdinal);
        (void)InterlockedExchange(
            &Adapter->SubmitDiagDdiEngine, (LONG)Submit->EngineOrdinal);
        (void)InterlockedExchange(
            &Adapter->SubmitDiagDdiDmaSize, (LONG)Submit->DmaBufferSize);
        (void)InterlockedExchange(
            &Adapter->SubmitDiagDdiUmdPrivateSize,
            (LONG)Submit->DmaBufferUmdPrivateDataSize);
        (void)InterlockedExchange(
            &Adapter->SubmitDiagDdiPrivateSize,
            (LONG)Submit->DmaBufferPrivateDataSize);
    }
    AgxwSubmitDiagStore64(
        &Adapter->SubmitDiagDdiVaLow,
        &Adapter->SubmitDiagDdiVaHigh, dma_va);
    AgxwSubmitDiagStore64(
        &Adapter->SubmitDiagDdiContextLow,
        &Adapter->SubmitDiagDdiContextHigh, context);
}

VOID AgxwSubmitDiagDdiFinish(
    _Inout_opt_ PAGXW_ADAPTER Adapter,
    _In_opt_ const DXGKARG_SUBMITCOMMANDVIRTUAL *Submit,
    uint32_t VmId, uint32_t OwnerPid, uint64_t PlanVa,
    LONG Stage, NTSTATUS Status)
{
    /* A zero entry count means this callback is completing a paging packet;
     * leave the sticky user-submit record untouched.  It is also what a gated
     * DdiEnter leaves behind, so the level test below is belt and braces. */
    if (Adapter == NULL || !AgxwDiagnosticsCountersEnabled(Adapter) ||
        InterlockedCompareExchange(
            &Adapter->SubmitDiagDdiEntryCount, 0, 0) == 0)
        return;
    (void)InterlockedExchange(&Adapter->SubmitDiagDdiStatus, (LONG)Status);
    KeMemoryBarrier();
    (void)InterlockedExchange(&Adapter->SubmitDiagDdiStage, Stage);
    if (NT_SUCCESS(Status)) {
        (void)InterlockedExchange(
            &Adapter->SubmitDiagDdiLastSuccessEntry,
            InterlockedCompareExchange(
                &Adapter->SubmitDiagDdiEntryCount, 0, 0));
        return;
    }
    /* Latch the FIRST failure separately: a submit path that starts failing
     * and never recovers is indistinguishable from a single late failure when
     * only the last one is kept, and the two have opposite diagnoses. */
    if (InterlockedIncrement(&Adapter->SubmitDiagDdiFailureCount) == 1) {
        uint64_t context = Submit != NULL ?
            AGXW_DIAG_NO_POINTER(Submit->hContext) : 0u; /* K1 */
        uint64_t fence = Submit != NULL ?
            (uint64_t)Submit->SubmissionFenceId : 0u;

        (void)InterlockedExchange(
            &Adapter->SubmitDiagDdiFirstFailureStatus, (LONG)Status);
        (void)InterlockedExchange(
            &Adapter->SubmitDiagDdiFirstFailureEntry,
            InterlockedCompareExchange(
                &Adapter->SubmitDiagDdiEntryCount, 0, 0));
        (void)InterlockedExchange(
            &Adapter->SubmitDiagDdiFirstFailurePid,
            (LONG)(ULONG_PTR)PsGetCurrentProcessId());
        AgxwSubmitDiagStore64(
            &Adapter->SubmitDiagDdiFirstFailureContextLow,
            &Adapter->SubmitDiagDdiFirstFailureContextHigh, context);
        AgxwSubmitDiagStore64(
            &Adapter->SubmitDiagDdiFirstFailureFenceLow,
            &Adapter->SubmitDiagDdiFirstFailureFenceHigh, fence);
        (void)InterlockedExchange(
            &Adapter->SubmitDiagDdiFirstFailureVm, (LONG)VmId);
        (void)InterlockedExchange(
            &Adapter->SubmitDiagDdiFirstFailureOwnerPid, (LONG)OwnerPid);
        AgxwSubmitDiagStore64(
            &Adapter->SubmitDiagDdiFirstFailurePlanVaLow,
            &Adapter->SubmitDiagDdiFirstFailurePlanVaHigh, PlanVa);
        KeMemoryBarrier();
        (void)InterlockedExchange(
            &Adapter->SubmitDiagDdiFirstFailureStage, Stage);
    }
}

VOID AgxwSubmitDiagCaptureDmaPathLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const struct agxw_dma_copy_source *Source,
    uint64_t DmaVa)
{
    struct ntasi_agx_uat_pt_ops ops;
    struct ntasi_agx_uat_path_snapshot snapshot;
    uint64_t ttbr[2] = {0u, 0u};
    uint64_t physical = 0u;
    uint64_t leaf = 0u;
    int walk_status;
    int path_status = NTASI_AGX_UAT_ERR_READ;
    uint32_t index;

    if (Adapter == NULL || Source == NULL)
        return;
    /* Wholly expensive: two TTBAT reads, a full path snapshot and a UAT walk,
     * for a record nothing but the diagnostics blob consumes. */
    if (!AgxwSubmitDiagCaptureAllowed(Adapter))
        return;
    RtlZeroMemory(&ops, sizeof(ops));
    RtlZeroMemory(&snapshot, sizeof(snapshot));
    (void)InterlockedExchange(
        &Adapter->SubmitDiagDmaVmId, (LONG)Source->vm_id);
    (void)InterlockedExchange(
        &Adapter->SubmitDiagDmaFetchStatus, AGXW_DMA_COPY_ERR_ARGUMENT);
    AgxwSubmitDiagStore64(
        &Adapter->SubmitDiagDmaFailureVaLow,
        &Adapter->SubmitDiagDmaFailureVaHigh, DmaVa);

    if (Source->read64(
            Source->context,
            Source->ttbat_physical + ntasi_agx_uat_ttbat_off(
                Source->vm_id, NTASI_AGX_UAT_TTBR0),
            &ttbr[0]) == 0 &&
        Source->read64(
            Source->context,
            Source->ttbat_physical + ntasi_agx_uat_ttbat_off(
                Source->vm_id, NTASI_AGX_UAT_TTBR1),
            &ttbr[1]) == 0) {
        ops.read64 = Source->read64;
        path_status = ntasi_agx_uat_snapshot_path(
            &ntasi_agx_uat_params_g13g14, &ops, Source->context,
            ttbr, DmaVa, &snapshot);
    }
    AgxwSubmitDiagStore64(
        &Adapter->SubmitDiagDmaTtbr0Low,
        &Adapter->SubmitDiagDmaTtbr0High, ttbr[0]);
    AgxwSubmitDiagStore64(
        &Adapter->SubmitDiagDmaTtbr1Low,
        &Adapter->SubmitDiagDmaTtbr1High, ttbr[1]);
    (void)InterlockedExchange(
        &Adapter->SubmitDiagDmaPathStatus, (LONG)path_status);
    (void)InterlockedExchange(
        &Adapter->SubmitDiagDmaPathCount, (LONG)snapshot.entry_count);
    for (index = 0u; index < 3u; index++) {
        AgxwSubmitDiagStore64(
            &Adapter->SubmitDiagDmaPathPaLow[index],
            &Adapter->SubmitDiagDmaPathPaHigh[index],
            snapshot.entries[index].pa);
        AgxwSubmitDiagStore64(
            &Adapter->SubmitDiagDmaPathValueLow[index],
            &Adapter->SubmitDiagDmaPathValueHigh[index],
            snapshot.entries[index].value);
    }

    walk_status = ntasi_agx_uat_walk(
        &ntasi_agx_uat_params_g13g14, Source->read64,
        Source->context, Source->ttbat_physical, Source->vm_id,
        DmaVa, &physical, &leaf);
    (void)InterlockedExchange(
        &Adapter->SubmitDiagDmaWalkStatus, (LONG)walk_status);
}

VOID AgxwSubmitDiagCapturePlanLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const struct agxw_dma_copy_source *Source,
    _In_ const AGXW_SUBMIT_CONTEXT_VIEW *View,
    _In_ const struct ntasi_agx_submit_plan *Plan)
{
    uint32_t index;
    uint32_t pipe_mask = 0u;
    uint64_t cdm_base = 0u;
    uint64_t cdm_end = 0u;
    uint64_t physical = 0u;
    uint64_t leaf = 0u;
    uint32_t words[4] = {0u, 0u, 0u, 0u};
    int walk_status = NTASI_AGX_UAT_ERR_ARGUMENT;
    BOOLEAN capture;

    if (Adapter == NULL || Source == NULL || View == NULL || Plan == NULL)
        return;
    capture = AgxwDiagnosticsCaptureEnabled(Adapter);
    if (!AgxwDiagnosticsCountersEnabled(Adapter)) {
        AgxwSubmitDiagSeedNotCapturedLocked(Adapter);
        return;
    }
    /* The per-submission RESET half of the transport/publish record.  Its
     * other half (the real status, committed and terminal-fault stores near
     * the end of the DDI) is gated on the same cached level, because reset and
     * record must never be gated apart: SubmitTerminalFaulted would otherwise
     * turn from "this submission faulted" into "some submission faulted, once,
     * at an unknown time". */
    (void)InterlockedExchange(&Adapter->SubmitDiagWorkDvaLow, 0);
    (void)InterlockedExchange(&Adapter->SubmitDiagWorkDvaHigh, 0);
    (void)InterlockedExchange(&Adapter->SubmitDiagComputeRingCount, 0);
    (void)InterlockedExchange(&Adapter->SubmitDiagTargetStamp, 0);
    (void)InterlockedExchange(&Adapter->SubmitTransportAttempts, 0);
    (void)InterlockedExchange(
        &Adapter->SubmitTransportStatus, (LONG)STATUS_PENDING);
    (void)InterlockedExchange(&Adapter->SubmitTransportCommitted, 0);
    (void)InterlockedExchange(&Adapter->SubmitTransportIrreversible, 0);
    (void)InterlockedExchange(&Adapter->SubmitTerminalFaulted, 0);
    (void)InterlockedExchange(
        &Adapter->SubmitPublishStatus, (LONG)STATUS_PENDING);
    if (!capture) {
        /* Seed BEFORE the free scalars below, so the one-shot stamp can never
         * overwrite a value this call is about to publish. */
        AgxwSubmitDiagSeedNotCapturedLocked(Adapter);
    }
    (void)InterlockedExchange(&Adapter->SubmitDiagPhase, 0);
    (void)InterlockedExchange(
        &Adapter->SubmitDiagVmId, (LONG)View->VmId);
    (void)InterlockedExchange(
        &Adapter->SubmitDiagQueueId, (LONG)View->ContextId);
    (void)InterlockedExchange(
        &Adapter->SubmitDiagHardwareCommandCount,
        (LONG)Plan->hardware_command_count);
    (void)InterlockedExchange(
        &Adapter->SubmitDiagNotificationCount,
        (LONG)Plan->notification_count);
    for (index = 0u; index < 3u; index++) {
        (void)InterlockedExchange(
            &Adapter->SubmitDiagCommandCount[index],
            (LONG)Plan->command_count[index]);
        (void)InterlockedExchange(
            &Adapter->SubmitDiagEventCount[index],
            (LONG)Plan->event_count[index]);
        if (Plan->command_count[index] != 0u)
            pipe_mask |= 1u << index;
    }
    (void)InterlockedExchange(
        &Adapter->SubmitDiagPipeMask, (LONG)pipe_mask);
    for (index = 0u; index < Plan->hardware_command_count; index++) {
        if (Plan->commands[index].cmd_type ==
            NTASI_KMD_UAPI_CMD_COMPUTE) {
            cdm_base =
                Plan->commands[index].payload.compute.cdm_ctrl_stream_base;
            cdm_end =
                Plan->commands[index].payload.compute.cdm_ctrl_stream_end;
            break;
        }
    }
    AgxwSubmitDiagStore64(
        &Adapter->SubmitDiagCdmBaseLow,
        &Adapter->SubmitDiagCdmBaseHigh, cdm_base);
    AgxwSubmitDiagStore64(
        &Adapter->SubmitDiagCdmEndLow,
        &Adapter->SubmitDiagCdmEndHigh, cdm_end);
    if (!capture) {
        /* Level 1 stops here.  Everything above was already in a register;
         * everything below walks the UAT, reads physical memory, or clears a
         * multi-word capture array that is now stamped "not captured". */
        (void)InterlockedIncrement(&Adapter->SubmitDiagGeneration);
        (void)InterlockedExchange(&Adapter->SubmitDiagPhase, 1);
        return;
    }
    (void)InterlockedExchange(&Adapter->SubmitDiagCdmPhysicalLow, 0);
    (void)InterlockedExchange(&Adapter->SubmitDiagCdmPhysicalHigh, 0);
    if (cdm_base != 0u) {
        walk_status = ntasi_agx_uat_walk(
            &ntasi_agx_uat_params_g13g14, Source->read64,
            Source->context, Source->ttbat_physical, Source->vm_id,
            cdm_base, &physical, &leaf);
        if (walk_status == NTASI_AGX_UAT_OK) {
            AgxwSubmitDiagStore64(
                &Adapter->SubmitDiagCdmPhysicalLow,
                &Adapter->SubmitDiagCdmPhysicalHigh, physical);
            (void)agxw_dma_copy_from_gpu(
                Source, cdm_base, words, sizeof(words), NULL);
        }
    }
    (void)InterlockedExchange(
        &Adapter->SubmitDiagCdmWalkStatus, (LONG)walk_status);
    for (index = 0u; index < 4u; index++)
        (void)InterlockedExchange(
            &Adapter->SubmitDiagCdmWord[index], (LONG)words[index]);

    AgxwSubmitDiagStore64(
        &Adapter->SubmitDiagUscBaseLow,
        &Adapter->SubmitDiagUscBaseHigh, View->UscExecBase);
    physical = 0u;
    leaf = 0u;
    walk_status = ntasi_agx_uat_walk(
        &ntasi_agx_uat_params_g13g14, Source->read64,
        Source->context, Source->ttbat_physical, Source->vm_id,
        View->UscExecBase, &physical, &leaf);
    (void)InterlockedExchange(
        &Adapter->SubmitDiagUscWalkStatus, (LONG)walk_status);
    AgxwSubmitDiagStore64(
        &Adapter->SubmitDiagUscPhysicalLow,
        &Adapter->SubmitDiagUscPhysicalHigh,
        walk_status == NTASI_AGX_UAT_OK ? physical : 0u);
    (void)InterlockedExchange(&Adapter->SubmitComputeHelperBinary, 0);
    (void)InterlockedExchange(&Adapter->SubmitComputeHelperCfg, 0);
    (void)InterlockedExchange(&Adapter->SubmitComputeSamplerCount, 0);
    (void)InterlockedExchange(&Adapter->SubmitComputeHelperDataLow, 0);
    (void)InterlockedExchange(&Adapter->SubmitComputeHelperDataHigh, 0);
    (void)InterlockedExchange(&Adapter->SubmitComputeSamplerHeapLow, 0);
    (void)InterlockedExchange(&Adapter->SubmitComputeSamplerHeapHigh, 0);
    (void)InterlockedExchange(&Adapter->SubmitComputeShaderDvaLow, 0);
    (void)InterlockedExchange(&Adapter->SubmitComputeShaderDvaHigh, 0);
    for (index = 0u; index < AGXW_COMPUTE_DIAG_POINTER_COUNT; index++) {
        (void)InterlockedExchange(
            &Adapter->SubmitComputePointerDvaLow[index], 0);
        (void)InterlockedExchange(
            &Adapter->SubmitComputePointerDvaHigh[index], 0);
        (void)InterlockedExchange(
            &Adapter->SubmitComputePointerWalkStatus[index],
            NTASI_AGX_UAT_ERR_ARGUMENT);
        (void)InterlockedExchange(
            &Adapter->SubmitComputePointerPhysicalLow[index], 0);
        (void)InterlockedExchange(
            &Adapter->SubmitComputePointerPhysicalHigh[index], 0);
    }
    for (index = 0u; index < AGXW_COMPUTE_DIAG_WORK_HEAD_WORDS; index++)
        (void)InterlockedExchange(
            &Adapter->SubmitComputeWorkHead[index], 0);
    for (index = 0u; index < AGXW_COMPUTE_DIAG_WORK_TAIL_WORDS; index++)
        (void)InterlockedExchange(
            &Adapter->SubmitComputeWorkTail[index], 0);
    for (index = 0u; index < AGXW_COMPUTE_DIAG_WORK_META_WORDS; index++)
        (void)InterlockedExchange(
            &Adapter->SubmitComputeWorkMeta[index], 0);
    for (index = 0u; index < AGXW_COMPUTE_DIAG_MICRO_HEAD_WORDS; index++)
        (void)InterlockedExchange(
            &Adapter->SubmitComputeMicroHead[index], 0);
    (void)InterlockedIncrement(&Adapter->SubmitDiagGeneration);
    (void)InterlockedExchange(&Adapter->SubmitDiagPhase, 1);
}

static VOID AgxwSubmitDiagCopyWords(
    _Out_writes_(WordCount) volatile LONG *Destination,
    _In_ const struct ntasi_agx_submission_binding *Binding,
    SIZE_T Offset, uint32_t WordCount)
{
    uint32_t index;
    uint64_t byte_count = (uint64_t)WordCount * sizeof(uint32_t);

    if (Destination == NULL || Binding == NULL ||
        Binding->cpu_address == 0u || Offset > Binding->size ||
        byte_count > Binding->size - Offset)
        return;
    for (index = 0u; index < WordCount; index++) {
        uint32_t word;

        RtlCopyMemory(
            &word,
            (const uint8_t *)(uintptr_t)Binding->cpu_address + Offset +
                (SIZE_T)index * sizeof(word),
            sizeof(word));
        (void)InterlockedExchange(&Destination[index], (LONG)word);
    }
}

static uint32_t AgxwSubmitDiagUscShaderOffsetN(
    _In_reads_(WordCount) const uint32_t *Words, SIZE_T WordCount);
static uint32_t AgxwSubmitDiagUscShaderOffset(
    _In_reads_(AGXW_RENDER_DIAG_BLOCK_WORDS) const uint32_t *Words);
static uint64_t AgxwSubmitDiagUscTextureBuffer(
    _In_reads_(AGXW_RENDER_DIAG_BLOCK_WORDS) const uint32_t *Words);
static uint64_t AgxwSubmitDiagUscTextureRangeN(
    _In_reads_(WordCount) const uint32_t *Words, SIZE_T WordCount,
    _Out_ uint32_t *Count);
static uint64_t AgxwSubmitDiagUscTextureRange(
    _In_reads_(AGXW_RENDER_DIAG_BLOCK_WORDS) const uint32_t *Words,
    _Out_ uint32_t *Count);
static VOID AgxwSubmitDiagCaptureRenderBlock(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const struct agxw_dma_copy_source *Source,
    uint32_t BlockIndex, uint64_t Dva, uint32_t DeclaredWords,
    _Out_writes_opt_(AGXW_RENDER_DIAG_BLOCK_WORDS) uint32_t *CapturedWords);
static VOID AgxwSubmitDiagCaptureShadowCompareLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const struct agxw_dma_copy_source *Source,
    uint64_t Dva);

VOID AgxwSubmitDiagCaptureComputeMaterializedLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const struct agxw_dma_copy_source *Source,
    _In_ const AGXW_SUBMIT_CONTEXT_VIEW *View,
    _In_ const struct ntasi_agx_submit_plan *Plan,
    _In_ const AGXW_SUBMIT_BACKING *Backing,
    _In_ const struct agxw_submit_transaction *Transaction)
{
    struct ntasi_agx_submission_binding work;
    struct ntasi_agx_submission_binding micro;
    struct ntasi_agx_submission_binding timestamps;
    struct ntasi_agx_submission_binding preempt;
    struct ntasi_agx_event_slot_addresses event;
    const struct ntasi_agx_submission_binding_set *bindings;
    const struct ntasi_agx_submit_hw_command *command = NULL;
    uint64_t pointer[AGXW_COMPUTE_DIAG_POINTER_COUNT];
    uint64_t shader = 0u;
    uint64_t code_dva = 0u;
    uint64_t code_physical = 0u;
    uint64_t code_leaf = 0u;
    uint32_t pipeline_words[AGXW_COMPUTE_DIAG_PIPELINE_WORDS];
    uint32_t code_words[AGXW_COMPUTE_DIAG_CODE_WORDS];
    uint32_t observed_shader_offset = 0u;
    uint32_t code_offset = 0u;
    uint32_t code_nonzero = 0u;
    uint32_t command_index = 0u;
    uint32_t index;
    int pipeline_copy_status = AGXW_DMA_COPY_ERR_ARGUMENT;
    int code_walk_status = NTASI_AGX_UAT_ERR_ARGUMENT;
    int code_copy_status = AGXW_DMA_COPY_ERR_ARGUMENT;

    if (Adapter == NULL || Source == NULL || View == NULL || Plan == NULL ||
        Backing == NULL || Transaction == NULL)
        return;
    /* 124 words of compute capture, each array preceded by a page walk and a
     * physical read.  Nothing in the submission path consumes any of it. */
    if (!AgxwSubmitDiagCaptureAllowed(Adapter))
        return;
    for (index = 0u; index < Plan->hardware_command_count; index++) {
        if (Plan->commands[index].cmd_type == NTASI_KMD_UAPI_CMD_COMPUTE) {
            command = &Plan->commands[index];
            command_index = index;
            break;
        }
    }
    if (command == NULL)
        return;
    RtlZeroMemory(pipeline_words, sizeof(pipeline_words));
    RtlZeroMemory(code_words, sizeof(code_words));
    bindings = AgxwQueueSubmitBackingBindingsLocked(Backing);
    if (bindings == NULL ||
        ntasi_agx_submission_binding_find(
            bindings, (uint16_t)command_index,
            NTASI_AGX_MEMORY_COMPUTE_WORK, &work) !=
            NTASI_AGX_SUBMISSION_BINDINGS_OK ||
        ntasi_agx_submission_binding_find(
            bindings, (uint16_t)command_index,
            NTASI_AGX_MEMORY_COMPUTE_MICROSEQ, &micro) !=
            NTASI_AGX_SUBMISSION_BINDINGS_OK ||
        ntasi_agx_submission_binding_find(
            bindings, (uint16_t)command_index,
            NTASI_AGX_MEMORY_COMPUTE_TIMESTAMPS, &timestamps) !=
            NTASI_AGX_SUBMISSION_BINDINGS_OK ||
        ntasi_agx_submission_binding_find(
            bindings, (uint16_t)command_index,
            NTASI_AGX_MEMORY_COMPUTE_PREEMPT, &preempt) !=
            NTASI_AGX_SUBMISSION_BINDINGS_OK ||
        ntasi_agx_event_slot_query(
            &View->Events, Transaction->reservation.event_slot[2],
            &event) != NTASI_AGX_EVENT_BACKING_OK)
        return;

    /* helper.binary is an optional scratch helper, not the main executable.
     * The CDM stream carries the shader offset in its second word; this is
     * the same source-pinned address derivation used by AppleAgxGpu and the
     * Honeykrisp linked-executable readback. CapturePlan ran first under the
     * same DeviceLock and stored these GPU-read bytes atomically. */
    observed_shader_offset = (uint32_t)InterlockedCompareExchange(
        &Adapter->SubmitDiagCdmWord[1], 0, 0);
    if (observed_shader_offset != 0u &&
        View->UscExecBase <= UINT64_MAX - observed_shader_offset)
        shader = View->UscExecBase + observed_shader_offset;
    (void)InterlockedExchange(
        &Adapter->SubmitComputeHelperBinary,
        (LONG)command->payload.compute.helper.binary);
    (void)InterlockedExchange(
        &Adapter->SubmitComputeHelperCfg,
        (LONG)command->payload.compute.helper.cfg);
    (void)InterlockedExchange(
        &Adapter->SubmitComputeSamplerCount,
        (LONG)command->payload.compute.sampler_count);
    AgxwSubmitDiagStore64(
        &Adapter->SubmitComputeHelperDataLow,
        &Adapter->SubmitComputeHelperDataHigh,
        command->payload.compute.helper.data);
    AgxwSubmitDiagStore64(
        &Adapter->SubmitComputeSamplerHeapLow,
        &Adapter->SubmitComputeSamplerHeapHigh,
        command->payload.compute.sampler_heap);
    AgxwSubmitDiagStore64(
        &Adapter->SubmitComputeShaderDvaLow,
        &Adapter->SubmitComputeShaderDvaHigh, shader);

    pointer[0] = work.dva;
    pointer[1] = micro.dva;
    pointer[2] = View->Queue.notifier;
    pointer[3] = View->Queue.pipes[2].queue_info;
    pointer[4] = Adapter->InitdataAddresses.stats_comp;
    pointer[5] = preempt.dva;
    pointer[6] = timestamps.dva;
    pointer[7] = event.driver_stamp_dva;
    pointer[8] = event.firmware_stamp_dva;
    pointer[9] = shader;
    pointer[10] = command->payload.compute.helper.data;
    pointer[11] = command->payload.compute.sampler_heap;
    for (index = 0u; index < AGXW_COMPUTE_DIAG_POINTER_COUNT; index++) {
        uint64_t physical = 0u;
        uint64_t leaf = 0u;
        int walk_status = NTASI_AGX_UAT_ERR_ARGUMENT;

        if (pointer[index] != 0u)
            walk_status = ntasi_agx_uat_walk(
                &ntasi_agx_uat_params_g13g14, Source->read64,
                Source->context, Source->ttbat_physical, Source->vm_id,
                pointer[index], &physical, &leaf);
        AgxwSubmitDiagStore64(
            &Adapter->SubmitComputePointerDvaLow[index],
            &Adapter->SubmitComputePointerDvaHigh[index], pointer[index]);
        (void)InterlockedExchange(
            &Adapter->SubmitComputePointerWalkStatus[index],
            (LONG)walk_status);
        AgxwSubmitDiagStore64(
            &Adapter->SubmitComputePointerPhysicalLow[index],
            &Adapter->SubmitComputePointerPhysicalHigh[index],
            walk_status == NTASI_AGX_UAT_OK ? physical : 0u);
    }
    if (shader != 0u) {
        pipeline_copy_status = agxw_dma_copy_from_gpu(
            Source, shader, pipeline_words, sizeof(pipeline_words), NULL);
        if (pipeline_copy_status == AGXW_DMA_COPY_OK)
            code_offset = AgxwSubmitDiagUscShaderOffset(pipeline_words);
    }
    if (code_offset != 0u &&
        View->UscExecBase <= UINT64_MAX - code_offset) {
        code_dva = View->UscExecBase + code_offset;
        code_walk_status = ntasi_agx_uat_walk(
            &ntasi_agx_uat_params_g13g14, Source->read64,
            Source->context, Source->ttbat_physical, Source->vm_id,
            code_dva, &code_physical, &code_leaf);
        code_copy_status = agxw_dma_copy_from_gpu(
            Source, code_dva, code_words, sizeof(code_words), NULL);
        if (code_copy_status == AGXW_DMA_COPY_OK) {
            for (index = 0u; index < AGXW_COMPUTE_DIAG_CODE_WORDS;
                 index++) {
                if (code_words[index] != 0u)
                    code_nonzero++;
            }
        }
    }
    (void)InterlockedExchange(
        &Adapter->SubmitComputePipelineCopyStatus,
        (LONG)pipeline_copy_status);
    for (index = 0u; index < AGXW_COMPUTE_DIAG_PIPELINE_WORDS; index++)
        (void)InterlockedExchange(
            &Adapter->SubmitComputePipelineWord[index],
            (LONG)pipeline_words[index]);
    (void)InterlockedExchange(
        &Adapter->SubmitComputeCodeOffset, (LONG)code_offset);
    AgxwSubmitDiagStore64(
        &Adapter->SubmitComputeCodeDvaLow,
        &Adapter->SubmitComputeCodeDvaHigh, code_dva);
    (void)InterlockedExchange(
        &Adapter->SubmitComputeCodeWalkStatus, (LONG)code_walk_status);
    AgxwSubmitDiagStore64(
        &Adapter->SubmitComputeCodePhysicalLow,
        &Adapter->SubmitComputeCodePhysicalHigh,
        code_walk_status == NTASI_AGX_UAT_OK ? code_physical : 0u);
    (void)InterlockedExchange(
        &Adapter->SubmitComputeCodeCopyStatus, (LONG)code_copy_status);
    (void)InterlockedExchange(
        &Adapter->SubmitComputeCodeNonzeroWords, (LONG)code_nonzero);
    for (index = 0u; index < AGXW_COMPUTE_DIAG_CODE_WORDS; index++)
        (void)InterlockedExchange(
            &Adapter->SubmitComputeCodeWord[index], (LONG)code_words[index]);
    AgxwSubmitDiagCopyWords(
        Adapter->SubmitComputeWorkHead, &work, 0u,
        AGXW_COMPUTE_DIAG_WORK_HEAD_WORDS);
    AgxwSubmitDiagCopyWords(
        Adapter->SubmitComputeWorkTail, &work,
        NTASI_AGX_G14X_CP_REGISTERS_ADDR,
        AGXW_COMPUTE_DIAG_WORK_TAIL_WORDS);
    AgxwSubmitDiagCopyWords(
        Adapter->SubmitComputeWorkMeta, &work,
        NTASI_AGX_G14X_CP_JOB_META,
        AGXW_COMPUTE_DIAG_WORK_META_WORDS);
    AgxwSubmitDiagCopyWords(
        Adapter->SubmitComputeMicroHead, &micro, 0u,
        AGXW_COMPUTE_DIAG_MICRO_HEAD_WORDS);
}

static NTSTATUS AgxwSubmitResolvePageLocked(
    PAGXW_ADAPTER Adapter,
    const struct agxw_dma_copy_source *Source,
    struct ntasi_agx_uat_walk_cache *FallbackWalkCache,
    uint64_t GpuVa,
    struct agxw_submit_va_resolution *Resolution,
    struct agxw_submit_resolution_token *Token,
    int *WalkStatus, uint64_t *Physical, uint64_t *Leaf);

static NTSTATUS AgxwSubmitDirectClassifyCachedLocked(
    PAGXW_ADAPTER Adapter,
    const struct agxw_dma_copy_source *Source,
    uint64_t GpuVa,
    const struct agxw_submit_va_resolution *Resolution,
    const struct agxw_submit_resolution_token *Token,
    enum agxw_direct_cache_class *CacheClass);

/* DeviceLock is held. Walk the exact queue VM first, then use the translated
 * native leaf as the allocation-shadow identity. This is deliberately not an
 * adapter allocation scan: DWM commonly has dozens of live allocations from
 * several processes, and copying all of them on every submission both moved
 * gigabytes and allowed unrelated GPU output to be copied over CPU pages. */
NTSTATUS AgxwSubmitApplyShadowRangePolicyLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const struct agxw_dma_copy_source *Source,
    uint64_t GpuVa, uint64_t Length,
    enum agxw_submit_shadow_action Action,
    enum agxw_submit_input_sync_mode SyncMode,
    BOOLEAN SkipUnmapped,
    _Inout_opt_ uint64_t *UnmappedPages,
    _Inout_opt_ struct agxw_submit_shadow_perf *Perf,
    _Inout_opt_ PAGXW_DIRECT_FLUSH_RUN FlushRun)
{
    const uint64_t page_mask = NTASI_AGX_UAT_PAGE_SIZE - 1u;
    struct ntasi_agx_uat_walk_cache walk_cache;
    /* Open run of consecutive shadow pages awaiting one batched copy. */
    AGXW_ALLOCATION *run_owner = NULL;
    SIZE_T run_first = 0u;
    SIZE_T run_pages = 0u;
    uint64_t first;
    uint64_t end;
    uint64_t current;

    /* A 64-KiB VidMm leaf names source UMA directly, but the measured
     * fragmented 4-KiB fallback names an allocation-owned native shadow.
     * Walk only the submitted VM range and refresh/mark a shadow when the
     * resolved physical page belongs to one. STATUS_NOT_FOUND means the page
     * has no representational shadow. The direct-binding registry must then
     * authenticate its allocation and CPU cache class. Handleless or stale
     * leaves fail closed. The adapter-global gather remains disabled. */
    if (Adapter == NULL || Source == NULL || Length == 0u ||
        GpuVa > UINT64_MAX - Length ||
        (SyncMode != AGXW_SUBMIT_INPUT_SYNC_PUBLISH &&
         SyncMode != AGXW_SUBMIT_INPUT_SYNC_VALIDATE_ONLY) ||
        (SyncMode == AGXW_SUBMIT_INPUT_SYNC_VALIDATE_ONLY &&
         Action != AGXW_SUBMIT_SHADOW_SYNC_TO_GPU))
        return STATUS_INVALID_PARAMETER;
    end = GpuVa + Length;
    if (GpuVa < AGXW_VM_USER_START || end > AGXW_VM_USER_END ||
        (GpuVa < AGXW_VM_KERNEL_CARVEOUT_BASE +
                     AGXW_VM_KERNEL_CARVEOUT_SIZE &&
         AGXW_VM_KERNEL_CARVEOUT_BASE < end))
        return STATUS_ACCESS_VIOLATION;
    first = GpuVa & ~page_mask;
    /* One walk cache for the whole range.
     *
     * Every page in this range resolves through the same TTBAT, L1 and L2
     * entries until it crosses an L3 window, so the uncached walk was paying
     * four physical reads per page to re-derive three constants. Measured on a
     * live desktop: 9,909 pages walked per submit across 135 ranges, so about
     * 39,600 reads where roughly 10,000 will do.
     *
     * This caches the L3 table base only. Every page still reads its own leaf
     * entry, so nothing about the result is inferred, and the cache is
     * keyed by exact context, TTBAT base and L3 window. DeviceLock is held
     * across the whole read-set sync, which is what makes the tables stable
     * for its lifetime. */
    RtlZeroMemory(&walk_cache, sizeof(walk_cache));
    {
    PAGXW_DEVICE rrc_dev =
        (FlushRun != NULL &&
         Action == AGXW_SUBMIT_SHADOW_SYNC_TO_GPU &&
         SyncMode == AGXW_SUBMIT_INPUT_SYNC_PUBLISH)
            ? (PAGXW_DEVICE)FlushRun->ReadRangeCertDevice
            : NULL;
    uint64_t wc_run_start = 0u;
    uint64_t wc_run_pages = 0u;
    uint64_t aligned_end = (end + page_mask) & ~page_mask;

    for (current = first; current < end;) {
        struct agxw_submit_va_resolution resolution;
        if (rrc_dev != NULL && run_pages == 0u && wc_run_pages == 0u &&
            aligned_end > current) {
            uint64_t skip_bytes = 0u;
            uint64_t skip_pages = 0u;
            NTSTATUS skip_status =
                AgxwUserUatReadRangeCertificateReplayPrefixLocked(
                    rrc_dev, current, aligned_end - current, FlushRun,
                    &skip_bytes, &skip_pages);
            if (NT_SUCCESS(skip_status) && skip_bytes != 0u) {
                if (Perf != NULL) {
                    Perf->pages += skip_pages;
                    Perf->direct_pages += skip_pages;
                    Perf->write_combined_pages += skip_pages;
                }
                if (AgxwDiagnosticsCountersEnabled(Adapter)) {
                    (VOID)InterlockedIncrement64(
                        &Adapter->ReadRangeCertificateHits);
                    (VOID)InterlockedExchangeAdd64(
                        &Adapter->ReadRangeCertificateHitPages,
                        (LONG64)skip_pages);
                }
                if (current > UINT64_MAX - skip_bytes)
                    return STATUS_INTEGER_OVERFLOW;
                current += skip_bytes;
                continue;
            }
            if (skip_status != STATUS_NOT_FOUND)
                rrc_dev = NULL;
        }
        struct agxw_submit_resolution_token token;
        uint64_t physical = 0u;
        uint64_t leaf = 0u;
        NTSTATUS status;
        int walk_status;

        status = AgxwSubmitResolvePageLocked(
            Adapter, Source, &walk_cache, current, &resolution, &token,
            &walk_status, &physical, &leaf);
        if (!NT_SUCCESS(status))
            return status;

        if (walk_status == NTASI_AGX_UAT_ERR_UNMAPPED && SkipUnmapped) {
            if (rrc_dev != NULL && wc_run_pages >= 4u) {
                struct agxw_submit_read_range sub = {
                    wc_run_start, wc_run_pages * NTASI_AGX_UAT_PAGE_SIZE
                };
                BOOLEAN ins = FALSE;
                (VOID)AgxwUserUatReadRangeCertificatePublishRangeLocked(
                    rrc_dev, &sub, wc_run_pages, &ins);
            }
            wc_run_pages = 0u;
            if (UnmappedPages != NULL && *UnmappedPages != UINT64_MAX)
                (*UnmappedPages)++;
            if (Perf != NULL) {
                Perf->pages++;
                Perf->unmapped_pages++;
                AgxwSubmitSignatureAdd(
                    &Perf->backing_signature_a,
                    &Perf->backing_signature_b,
                    current, UINT64_MAX);
            }
            if (AgxwDiagnosticsCountersEnabled(Adapter)) {
                (VOID)InterlockedIncrement(
                    &Adapter->SubmitDiagAdvisoryUnmappedCount);
            }
            if (current > UINT64_MAX - NTASI_AGX_UAT_PAGE_SIZE)
                return STATUS_INTEGER_OVERFLOW;
            current += NTASI_AGX_UAT_PAGE_SIZE;
            continue;
        }
        if (walk_status != NTASI_AGX_UAT_OK) {
            AgxwSubmitDiagNoteWalkFailure(
                Adapter, AGXW_SUBMIT_WALK_SITE_SHADOW_SYNC, Source->vm_id, current);
            return STATUS_CONFLICTING_ADDRESSES;
        }
        if ((ntasi_agx_uat_perm_gpu(leaf) & NTASI_AGX_UAT_PERM_R) == 0u)
            return STATUS_ACCESS_DENIED;
        if (Perf != NULL) {
            Perf->pages++;
            AgxwSubmitSignatureAdd(
                &Perf->backing_signature_a,
                &Perf->backing_signature_b,
                current ^ leaf, physical & ~page_mask);
        }
        /* A complete v5 clean vector already transferred ownership for every
         * CPU-dirty input. Derived plan and executable passes must still prove
         * that a leaf is the exact live direct binding before omitting its
         * second publication. A registry miss is not such proof: shadow leaves
         * are deliberately absent from the direct registry, so they retain the
         * full allocation-shadow lookup and source-to-shadow fallback below.
         * Stale and conflicting direct identities remain hard failures. */
        if (SyncMode == AGXW_SUBMIT_INPUT_SYNC_VALIDATE_ONLY) {
            enum agxw_direct_cache_class cache_class =
                AGXW_DIRECT_CACHE_UNKNOWN;
            enum agxw_submit_direct_probe_result direct_probe;
            enum agxw_submit_input_page_action page_action;

            status = AgxwSubmitDirectClassifyCachedLocked(
                Adapter, Source, current, &resolution, &token,
                &cache_class);
            direct_probe = NT_SUCCESS(status)
                               ? AGXW_SUBMIT_DIRECT_PROBE_MATCH
                               : status == STATUS_NOT_FOUND
                                     ? AGXW_SUBMIT_DIRECT_PROBE_MISSING
                                     : AGXW_SUBMIT_DIRECT_PROBE_INVALID;
            page_action = agxw_submit_derived_page_action(
                SyncMode, direct_probe);
            if (page_action == AGXW_SUBMIT_INPUT_PAGE_VALIDATED) {
                if (run_pages != 0u) {
                    status = AgxwSyncAllocationShadowRunForGpuLocked(
                        Adapter, run_owner, run_first, run_pages);
                    run_owner = NULL;
                    run_pages = 0u;
                    if (!NT_SUCCESS(status))
                        return status;
                }
                if (Perf != NULL)
                    Perf->direct_pages++;
                if (current > UINT64_MAX - NTASI_AGX_UAT_PAGE_SIZE)
                    return STATUS_INTEGER_OVERFLOW;
                current += NTASI_AGX_UAT_PAGE_SIZE;
                continue;
            }
            if (page_action != AGXW_SUBMIT_INPUT_PAGE_SHADOW_FALLBACK)
                return status;
        }
        if (Action == AGXW_SUBMIT_SHADOW_SYNC_TO_GPU) {
            AGXW_ALLOCATION *owner = NULL;
            SIZE_T owner_page = 0u;

            /* Group consecutive pages of one allocation and copy the group
             * through a SINGLE mapping.
             *
             * Page-at-a-time was costing a map and an unmap per 16 KiB, and
             * MmUnmapReservedMapping is a multi-CPU TLB shootdown. Measured
             * on a live desktop, this sync touches ~2,237 shadow pages per
             * submit, so that was ~2,237 shootdowns per submit, each IPI-ing
             * every processor. Runs are flushed as soon as the allocation or
             * the page index stops being consecutive, so nothing is deferred
             * past the point the per-page path would have done it. */
            status = AgxwLookupAllocationShadowPhysicalCachedLocked(
                Adapter, physical, Adapter->SubmitActiveResolutionCache,
                &resolution, &token, &owner, &owner_page);
            if (NT_SUCCESS(status)) {
                if (rrc_dev != NULL &&
                    Adapter->Identity.gpu_generation == 13u &&
                    AgxwAllocationOwnsCanonicalBacking(owner)) {
                    if (run_pages != 0u) {
                        status = AgxwSyncAllocationShadowRunForGpuLocked(
                            Adapter, run_owner, run_first, run_pages);
                        run_owner = NULL;
                        run_pages = 0u;
                        if (!NT_SUCCESS(status))
                            return status;
                    }
                    if (wc_run_pages == 0u)
                        wc_run_start = current;
                    wc_run_pages++;
                    if (Perf != NULL)
                        Perf->shadow_pages++;
                    if (current > UINT64_MAX - NTASI_AGX_UAT_PAGE_SIZE)
                        return STATUS_INTEGER_OVERFLOW;
                    current += NTASI_AGX_UAT_PAGE_SIZE;
                    continue;
                }
                if (rrc_dev != NULL && wc_run_pages >= 4u) {
                    struct agxw_submit_read_range sub = {
                        wc_run_start, wc_run_pages * NTASI_AGX_UAT_PAGE_SIZE
                    };
                    BOOLEAN ins = FALSE;
                    (VOID)AgxwUserUatReadRangeCertificatePublishRangeLocked(
                        rrc_dev, &sub, wc_run_pages, &ins);
                }
                wc_run_pages = 0u;
                if (run_owner == owner &&
                    run_pages != 0u &&
                    owner_page == run_first + run_pages) {
                    run_pages++;
                } else {
                    if (run_pages != 0u) {
                        status = AgxwSyncAllocationShadowRunForGpuLocked(
                            Adapter, run_owner, run_first, run_pages);
                        if (!NT_SUCCESS(status))
                            return status;
                    }
                    run_owner = owner;
                    run_first = owner_page;
                    run_pages = 1u;
                }
                if (Perf != NULL)
                    Perf->shadow_pages++;
                if (current > UINT64_MAX - NTASI_AGX_UAT_PAGE_SIZE)
                    return STATUS_INTEGER_OVERFLOW;
                current += NTASI_AGX_UAT_PAGE_SIZE;
                continue;
            }
            /* Not a shadow page: close any open run before classifying it. */
            if (run_pages != 0u) {
                NTSTATUS run_status =
                    AgxwSyncAllocationShadowRunForGpuLocked(
                        Adapter, run_owner, run_first, run_pages);

                run_owner = NULL;
                run_pages = 0u;
                if (!NT_SUCCESS(run_status))
                    return run_status;
            }
        } else {
            status = AgxwMarkAllocationShadowPhysicalGpuDirtyLocked(
                Adapter, physical);
        }
        if (status == STATUS_NOT_FOUND) {
            enum agxw_direct_cache_class cache_class =
                AGXW_DIRECT_CACHE_UNKNOWN;

            if (Perf != NULL)
                Perf->direct_pages++;
            /* A shadow miss proves only that this is a direct leaf. Cache
             * maintenance is legal only after the committed binding registry
             * authenticates process generation, exact VA, physical page and
             * allocation cache class. Unknown and stale identities block the
             * submit. They never fall through to an MmCached PFN alias. */
            status = AgxwSubmitDirectClassifyCachedLocked(
                Adapter, Source, current, &resolution, &token,
                &cache_class);
            if (!NT_SUCCESS(status))
                return status;
            if (Perf != NULL) {
                if (cache_class == AGXW_DIRECT_CACHE_WRITECOMBINED)
                    Perf->write_combined_pages++;
                else if (cache_class == AGXW_DIRECT_CACHE_WRITEBACK)
                    Perf->writeback_pages++;
                else
                    return STATUS_INVALID_DEVICE_STATE;
            }
            /* With a staged run the clean is deferred to the end of the walk,
             * which costs one mapping per run instead of one per page.  No GPU
             * work can start in between: DeviceLock is held across the whole
             * read-set sync and the firmware is not kicked until well after
             * it returns. */
            /* Prefer the submit-scoped run when this caller brought none:
             * the plan and attachment passes run inside the same submit as
             * the declared read set, under the same DeviceLock, and cleaning
             * one page at a time there costs a TLB shootdown per page. */
            if (FlushRun == NULL)
                FlushRun = Adapter->SubmitDirectFlushRun;
            if (FlushRun == NULL) {
                /* Every production wrapper owns a run. Refuse a WC page here
                 * because a per-page cached fallback would violate its CPU
                 * mapping class. The WB fallback remains exact. */
                status = cache_class == AGXW_DIRECT_CACHE_WRITEBACK
                             ? AgxwFlushDirectPhysicalForDeviceLocked(
                                   Adapter, physical & ~page_mask,
                                   Action ==
                                       AGXW_SUBMIT_SHADOW_MARK_GPU_DIRTY)
                             : STATUS_INVALID_DEVICE_STATE;
            } else if (cache_class ==
                       AGXW_DIRECT_CACHE_WRITECOMBINED) {
                if (rrc_dev != NULL) {
                    if (wc_run_pages == 0u)
                        wc_run_start = current;
                    wc_run_pages++;
                }
                status = AgxwDirectFlushRunAddWriteCombined(
                    Adapter, FlushRun, physical & ~page_mask);
                if (NT_SUCCESS(status) &&
                    FlushRun->WcCertificateDevice != NULL) {
                    BOOLEAN inserted = FALSE;
                    NTSTATUS certificate_status =
                        AgxwUserUatWcCertificatePublishPageLocked(
                            (PAGXW_DEVICE)
                                FlushRun->WcCertificateDevice,
                            current, physical & ~page_mask,
                            &inserted);

                    if (NT_SUCCESS(certificate_status)) {
                        if (inserted)
                            FlushRun->WcCertificatePublished = TRUE;
                    } else {
                        /* Cache population is optional. This page already
                         * completed the exact UAT, ownership and cache-class
                         * checks, so disable capture and keep that result. */
                        FlushRun->WcCertificatePublishFailed = TRUE;
                        FlushRun->WcCertificateDevice = NULL;
                    }
                }
            } else {
                if (AgxwSkipDirectFlush(Adapter)) {
                    if (rrc_dev != NULL &&
                        Adapter->Identity.gpu_generation == 13u) {
                        if (wc_run_pages == 0u)
                            wc_run_start = current;
                        wc_run_pages++;
                    } else {
                        if (rrc_dev != NULL && wc_run_pages >= 4u) {
                            struct agxw_submit_read_range sub = {
                                wc_run_start,
                                wc_run_pages * NTASI_AGX_UAT_PAGE_SIZE
                            };
                            BOOLEAN ins = FALSE;
                            (VOID)AgxwUserUatReadRangeCertificatePublishRangeLocked(
                                rrc_dev, &sub, wc_run_pages, &ins);
                        }
                        wc_run_pages = 0u;
                    }
                    status = STATUS_SUCCESS;
                } else {
                    if (rrc_dev != NULL && wc_run_pages >= 4u) {
                        struct agxw_submit_read_range sub = {
                            wc_run_start, wc_run_pages * NTASI_AGX_UAT_PAGE_SIZE
                        };
                        BOOLEAN ins = FALSE;
                        (VOID)AgxwUserUatReadRangeCertificatePublishRangeLocked(
                            rrc_dev, &sub, wc_run_pages, &ins);
                    }
                    wc_run_pages = 0u;
                    status = AgxwDirectFlushRunAdd(
                        Adapter, FlushRun, physical & ~page_mask);
                }
            }
        } else if (NT_SUCCESS(status) && Perf != NULL) {
            Perf->shadow_pages++;
        }
        if (!NT_SUCCESS(status))
            return status;
        if (current > UINT64_MAX - NTASI_AGX_UAT_PAGE_SIZE)
            return STATUS_INTEGER_OVERFLOW;
        current += NTASI_AGX_UAT_PAGE_SIZE;
    }
    if (rrc_dev != NULL && wc_run_pages >= 4u) {
        struct agxw_submit_read_range sub = {
            wc_run_start, wc_run_pages * NTASI_AGX_UAT_PAGE_SIZE
        };
        BOOLEAN ins = FALSE;
        (VOID)AgxwUserUatReadRangeCertificatePublishRangeLocked(
            rrc_dev, &sub, wc_run_pages, &ins);
    }
    }
    /* Flush the run the range ended on. Error paths above return without
     * flushing on purpose: they fail the whole submit, so pages they did not
     * sync are pages no GPU work will read. */
    if (run_pages != 0u) {
        NTSTATUS run_status = AgxwSyncAllocationShadowRunForGpuLocked(
            Adapter, run_owner, run_first, run_pages);

        if (!NT_SUCCESS(run_status))
            return run_status;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS AgxwSubmitApplyInputRangeLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const struct agxw_dma_copy_source *Source,
    uint64_t GpuVa, uint64_t Length,
    enum agxw_submit_shadow_action Action,
    enum agxw_submit_input_sync_mode SyncMode);

NTSTATUS AgxwSubmitApplyShadowRangeLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const struct agxw_dma_copy_source *Source,
    uint64_t GpuVa, uint64_t Length,
    enum agxw_submit_shadow_action Action)
{
    return AgxwSubmitApplyInputRangeLocked(
        Adapter, Source, GpuVa, Length, Action,
        AGXW_SUBMIT_INPUT_SYNC_PUBLISH);
}

static NTSTATUS AgxwSubmitApplyInputRangeLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const struct agxw_dma_copy_source *Source,
    uint64_t GpuVa, uint64_t Length,
    enum agxw_submit_shadow_action Action,
    enum agxw_submit_input_sync_mode SyncMode)
{
    AGXW_DIRECT_FLUSH_RUN local_flush_run;
    PAGXW_DIRECT_FLUSH_RUN flush_run;
    NTSTATUS status;
    NTSTATUS flush_status;

    if (Adapter == NULL)
        return STATUS_INVALID_PARAMETER;
    flush_run = Adapter->SubmitDirectFlushRun;
    if (flush_run != NULL) {
        return AgxwSubmitApplyShadowRangePolicyLocked(
            Adapter, Source, GpuVa, Length, Action,
            SyncMode, FALSE, NULL, NULL, flush_run);
    }
    AgxwDirectFlushRunBeginAccounted(
        Adapter, &local_flush_run,
        Action == AGXW_SUBMIT_SHADOW_MARK_GPU_DIRTY,
        AgxwDirectFlushAccountingNone);
    status = AgxwSubmitApplyShadowRangePolicyLocked(
        Adapter, Source, GpuVa, Length, Action,
        SyncMode, FALSE, NULL, NULL, &local_flush_run);
    /* Finish on failure too. Nothing reaches firmware, but every page already
     * accepted by the synchronization phase keeps its promised publication. */
    flush_status = AgxwDirectFlushRunFinish(
        Adapter, &local_flush_run);
    return NT_SUCCESS(status) ? flush_status : status;
}

/* The complete v5 clean pass already walked, permission-checked and published
 * every page in its vector. A derived range covered by that vector and the
 * same locked VM epoch needs only bounded containment validation. Anything
 * uncovered or stale takes the unchanged exact page path. */
static NTSTATUS AgxwSubmitApplyDerivedInputRangeLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const struct agxw_dma_copy_source *Source,
    uint64_t GpuVa, uint64_t Length,
    enum agxw_submit_shadow_action Action,
    enum agxw_submit_input_sync_mode SyncMode,
    _In_opt_ const struct agxw_submit_clean_set_proof *CleanSetProof)
{
    const struct agxw_submit_resolution_cache *cache;

    if (Adapter == NULL || Source == NULL)
        return STATUS_INVALID_PARAMETER;
    cache = Adapter->SubmitActiveResolutionCache;
    if (SyncMode == AGXW_SUBMIT_INPUT_SYNC_VALIDATE_ONLY &&
        Action == AGXW_SUBMIT_SHADOW_SYNC_TO_GPU && cache != NULL &&
        agxw_submit_clean_set_proof_covers(
            CleanSetProof,
            CleanSetProof != NULL ? CleanSetProof->submit : NULL,
            cache->vm_identity, cache->mapping_generation,
            Source->ttbat_physical, Source->vm_id, GpuVa, Length))
        return STATUS_SUCCESS;
    return AgxwSubmitApplyInputRangeLocked(
        Adapter, Source, GpuVa, Length, Action, SyncMode);
}

/* The declared read set is a WHOLE-DEVICE advisory set: the UMD walks its
 * entire BO table and names every live BO, because the KMD needs it to decide
 * which CPU-written shadows to sync.  It is NOT the set of addresses the GPU
 * will fetch -- that comes from the plan, which is validated strictly above.
 *
 * A range in that set whose pages are not mapped in the submitting VM cannot
 * have been read by the GPU, so there is nothing to sync and nothing unsafe
 * about it.  Rejecting the whole submission for one such range is what made
 * SubmitCommandVirtual answer STATUS_CONFLICTING_ADDRESSES and silently drop
 * frames: measured 5 rejections in 37 submits, all naming the USC exec-window
 * base (0x1100000000) -- an address the context contract explicitly documents
 * as "the upper-half register window base, not itself a GPU fetch address".
 *
 * Skip the unmapped page, count it, and carry on with the rest of the range.
 */
static NTSTATUS AgxwSubmitApplyAdvisoryShadowRangeLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const struct agxw_dma_copy_source *Source,
    uint64_t GpuVa, uint64_t Length,
    enum agxw_submit_shadow_action Action,
    _Inout_opt_ uint64_t *UnmappedPages,
    _Inout_opt_ struct agxw_submit_shadow_perf *Perf,
    _Inout_opt_ PAGXW_DIRECT_FLUSH_RUN FlushRun)
{
    return AgxwSubmitApplyShadowRangePolicyLocked(
        Adapter, Source, GpuVa, Length, Action,
        AGXW_SUBMIT_INPUT_SYNC_PUBLISH, TRUE, UnmappedPages, Perf, FlushRun);
}

/* Shadow-sync a range derived from the USC exec window.
 *
 * View->UscExecBase is 0x1100000000, which the context contract documents as
 * "the upper-half register window base, not itself a GPU fetch address".
 * Offsets from it are frequently mapped, but not always, and a range that is
 * NOT mapped in the submitting VM cannot be fetched by the GPU either -- so
 * there is nothing to sync to it and nothing unsafe about skipping it.  This
 * is the same reasoning that already governs the advisory read set above.
 *
 * Rejecting the submission instead is not a small error.  Measured
 * 2026-08-19 with driver 0.1.575: one submission in 107 walked a USC address
 * while it was unmapped (submit_usc_walk_status = -5 ERR_UNMAPPED, walk site
 * SHADOW_SYNC, vm 3, va 0x11xxxxxxxx), SubmitCommandVirtual returned
 * STATUS_CONFLICTING_ADDRESSES at DDI stage 10, and that stranded the DMA
 * buffer's scheduler fence.  dxgkrnl TDR'd it 2s later, recovery could not
 * halt the firmware (poll_count 100000), FirmwareBooted was cleared, and DWM
 * exited because CreateDevice was then refused -- while every GPU work queue
 * was drained (doneptr == rptr == wptr) and the firmware had posted a normal
 * completion FLAG.  One skipped diagnostic sync took down the desktop.
 *
 * `Skipped` reports the unmapped case.  A caller that intended to READ the
 * range afterwards must stop when it is set: there is nothing mapped to read.
 * Every other failure still propagates unchanged. */
static NTSTATUS AgxwSubmitApplyUscShadowRangeLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const struct agxw_dma_copy_source *Source,
    uint64_t GpuVa, uint64_t Length,
    enum agxw_submit_shadow_action Action,
    enum agxw_submit_input_sync_mode SyncMode,
    _In_opt_ const struct agxw_submit_clean_set_proof *CleanSetProof,
    _Out_ BOOLEAN *Skipped)
{
    uint64_t done = 0u;
    NTSTATUS status;

    *Skipped = FALSE;
    if (Length == 0u)
        return STATUS_SUCCESS;
    if (GpuVa > UINT64_MAX - (Length - 1u))
        return STATUS_INTEGER_OVERFLOW;
    while (done < Length) {
        uint64_t va = GpuVa + done;
        uint64_t chunk = NTASI_AGX_UAT_PAGE_SIZE -
            (va & (NTASI_AGX_UAT_PAGE_SIZE - 1u));

        if (chunk > Length - done)
            chunk = Length - done;
        status = AgxwSubmitApplyDerivedInputRangeLocked(
            Adapter, Source, va, chunk, Action, SyncMode, CleanSetProof);
        if (status == STATUS_CONFLICTING_ADDRESSES) {
            if (AgxwDiagnosticsCountersEnabled(Adapter)) {
                (VOID)InterlockedIncrement(
                    &Adapter->SubmitDiagAdvisoryUnmappedCount);
            }
            if (done == 0u)
                *Skipped = TRUE;
            return STATUS_SUCCESS;
        }
        if (!NT_SUCCESS(status))
            return status;
        done += chunk;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS AgxwSubmitApplyOptionalShadowRangeLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const struct agxw_dma_copy_source *Source,
    uint64_t GpuVa, uint64_t Length,
    enum agxw_submit_shadow_action Action,
    enum agxw_submit_input_sync_mode SyncMode,
    _In_opt_ const struct agxw_submit_clean_set_proof *CleanSetProof)
{
    if (GpuVa == 0u)
        return STATUS_SUCCESS;
    return AgxwSubmitApplyDerivedInputRangeLocked(
        Adapter, Source, GpuVa, Length, Action, SyncMode, CleanSetProof);
}

static NTSTATUS AgxwSubmitApplyAttachmentSetLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const struct agxw_dma_copy_source *Source,
    _In_ const struct ntasi_agx_submit_attachment_set *Set,
    enum agxw_submit_shadow_action Action,
    enum agxw_submit_input_sync_mode SyncMode,
    _In_opt_ const struct agxw_submit_clean_set_proof *CleanSetProof,
    uint32_t CommandIndex, uint32_t SetIndex,
    _Out_ LONG *FailureStage, _Out_ uint64_t *FailureVa)
{
    uint32_t index;

    if (Set == NULL || Set->count > NTASI_AGX_SUBMIT_MAX_ATTACHMENTS ||
        FailureStage == NULL || FailureVa == NULL)
        return STATUS_INVALID_PARAMETER;
    for (index = 0u; index < Set->count; index++) {
        uint64_t length = (uint64_t)Set->items[index].cache_lines << 7;
        NTSTATUS status;

        if (length == 0u)
            continue;
        *FailureStage = (LONG)(1200u + CommandIndex * 100u +
                               SetIndex * 20u + index);
        *FailureVa = Set->items[index].address;
        status = AgxwSubmitApplyDerivedInputRangeLocked(
            Adapter, Source, Set->items[index].address, length,
            Action, SyncMode, CleanSetProof);
        if (!NT_SUCCESS(status))
            return status;
    }
    return STATUS_SUCCESS;
}

/* Validate every GPU input named by this parsed submit. Attachments remain the
 * authoritative complete BO set; the direct command fields below cover
 * control streams and firmware-read tables even if userspace omitted a
 * redundant attachment record. SyncMode publishes v3/v4 inputs. For strict
 * v5, clean-derived bytes use the earlier exact publication proof. Every
 * uncovered byte keeps its mapping, permission and provenance checks. */
NTSTATUS AgxwSubmitSyncPlanForGpuLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const struct agxw_dma_copy_source *Source,
    _In_ const AGXW_SUBMIT_CONTEXT_VIEW *View,
    _In_ const struct ntasi_agx_submit_plan *Plan,
    enum agxw_submit_input_sync_mode SyncMode,
    _In_opt_ const struct agxw_submit_clean_set_proof *CleanSetProof,
    _Out_ LONG *FailureStage, _Out_ uint64_t *FailureVa)
{
    uint32_t index;

    if (View == NULL || Plan == NULL || FailureStage == NULL ||
        FailureVa == NULL)
        return STATUS_INVALID_PARAMETER;
    for (index = 0u; index < Plan->hardware_command_count; index++) {
        const struct ntasi_agx_submit_hw_command *command =
            &Plan->commands[index];
        uint32_t set_index;

        for (set_index = 0u; set_index < 2u; set_index++) {
            NTSTATUS status = AgxwSubmitApplyAttachmentSetLocked(
                Adapter, Source, &command->attachments[set_index],
                AGXW_SUBMIT_SHADOW_SYNC_TO_GPU, SyncMode,
                CleanSetProof,
                index, set_index,
                FailureStage, FailureVa);
            if (!NT_SUCCESS(status))
                return status;
        }
        if (command->cmd_type == NTASI_KMD_UAPI_CMD_COMPUTE) {
            const struct ntasi_kmd_uapi_cmd_compute *compute =
                &command->payload.compute;
            uint64_t stream_length;
            NTSTATUS status;

            if (compute->cdm_ctrl_stream_end <=
                compute->cdm_ctrl_stream_base)
                return STATUS_INVALID_PARAMETER;
            stream_length = compute->cdm_ctrl_stream_end -
                            compute->cdm_ctrl_stream_base;
            *FailureStage = (LONG)(1300u + index * 100u + 1u);
            *FailureVa = compute->cdm_ctrl_stream_base;
            status = AgxwSubmitApplyDerivedInputRangeLocked(
                Adapter, Source, compute->cdm_ctrl_stream_base,
                stream_length, AGXW_SUBMIT_SHADOW_SYNC_TO_GPU, SyncMode,
                CleanSetProof);
            if (!NT_SUCCESS(status))
                return status;
            *FailureStage = (LONG)(1300u + index * 100u + 2u);
            *FailureVa = compute->sampler_heap;
            status = AgxwSubmitApplyOptionalShadowRangeLocked(
                Adapter, Source, compute->sampler_heap,
                NTASI_AGX_UAT_PAGE_SIZE,
                AGXW_SUBMIT_SHADOW_SYNC_TO_GPU, SyncMode, CleanSetProof);
            if (!NT_SUCCESS(status))
                return status;
            *FailureStage = (LONG)(1300u + index * 100u + 3u);
            *FailureVa = compute->helper.data;
            status = AgxwSubmitApplyOptionalShadowRangeLocked(
                Adapter, Source, compute->helper.data,
                NTASI_AGX_UAT_PAGE_SIZE,
                AGXW_SUBMIT_SHADOW_SYNC_TO_GPU, SyncMode, CleanSetProof);
            if (!NT_SUCCESS(status))
                return status;
            if (compute->helper.binary != 0u) {
                uint64_t helper;

                if (View->UscExecBase >
                    UINT64_MAX - compute->helper.binary)
                    return STATUS_INTEGER_OVERFLOW;
                BOOLEAN helper_skipped;

                helper = View->UscExecBase + compute->helper.binary;
                *FailureStage = (LONG)(1300u + index * 100u + 4u);
                *FailureVa = helper;
                status = AgxwSubmitApplyUscShadowRangeLocked(
                    Adapter, Source, helper, NTASI_AGX_UAT_PAGE_SIZE,
                    AGXW_SUBMIT_SHADOW_SYNC_TO_GPU, SyncMode,
                    CleanSetProof,
                    &helper_skipped);
                if (!NT_SUCCESS(status))
                    return status;
            }
        } else if (command->cmd_type == NTASI_KMD_UAPI_CMD_RENDER) {
            const struct ntasi_kmd_uapi_cmd_render *render =
                &command->payload.render;
            const struct {
                uint64_t Address;
                uint64_t Length;
            } ranges[] = {
                { render->vdm_ctrl_stream_base, NTASI_AGX_UAT_PAGE_SIZE },
                { render->vertex_helper.data, NTASI_AGX_UAT_PAGE_SIZE },
                { render->fragment_helper.data, NTASI_AGX_UAT_PAGE_SIZE },
                { render->isp_scissor_base,
                  AGXW_SUBMIT_SCISSOR_DESCRIPTOR_SIZE },
                { render->isp_dbias_base,
                  AGXW_SUBMIT_DEPTH_BIAS_DESCRIPTOR_SIZE },
                { render->isp_oclqry_base, NTASI_AGX_UAT_PAGE_SIZE },
                { render->depth.base, NTASI_AGX_UAT_PAGE_SIZE },
                { render->depth.comp_base, NTASI_AGX_UAT_PAGE_SIZE },
                { render->stencil.base, NTASI_AGX_UAT_PAGE_SIZE },
                { render->stencil.comp_base, NTASI_AGX_UAT_PAGE_SIZE },
                { render->sampler_heap, NTASI_AGX_UAT_PAGE_SIZE },
            };
            const uint32_t usc_offsets[] = {
                render->vertex_helper.binary,
                render->fragment_helper.binary,
                render->bg.usc,
                render->eot.usc,
                render->partial_bg.usc,
                render->partial_eot.usc,
            };
            uint32_t address_index;

            for (address_index = 0u;
                 address_index < RTL_NUMBER_OF(ranges);
                 address_index++) {
                NTSTATUS status;

                *FailureStage = (LONG)(1400u + index * 100u +
                                       address_index);
                *FailureVa = ranges[address_index].Address;
                status =
                    AgxwSubmitApplyOptionalShadowRangeLocked(
                        Adapter, Source, ranges[address_index].Address,
                        ranges[address_index].Length,
                        AGXW_SUBMIT_SHADOW_SYNC_TO_GPU, SyncMode,
                        CleanSetProof);
                if (!NT_SUCCESS(status))
                    return status;
            }
            for (address_index = 0u;
                 address_index < RTL_NUMBER_OF(usc_offsets);
                 address_index++) {
                uint64_t usc;
                NTSTATUS status;

                if (usc_offsets[address_index] == 0u)
                    continue;
                if (View->UscExecBase >
                    UINT64_MAX - usc_offsets[address_index])
                    return STATUS_INTEGER_OVERFLOW;
                BOOLEAN usc_skipped;

                usc = View->UscExecBase + usc_offsets[address_index];
                *FailureStage = (LONG)(1500u + index * 100u +
                                       address_index);
                *FailureVa = usc;
                status = AgxwSubmitApplyUscShadowRangeLocked(
                    Adapter, Source, usc, NTASI_AGX_UAT_PAGE_SIZE,
                    AGXW_SUBMIT_SHADOW_SYNC_TO_GPU, SyncMode,
                    CleanSetProof,
                    &usc_skipped);
                if (!NT_SUCCESS(status))
                    return status;
            }
        } else {
            return STATUS_INVALID_PARAMETER;
        }
    }
    return STATUS_SUCCESS;
}

static VOID AgxwSubmitExecFingerprint(
    _In_reads_(WordCount) const uint32_t *Words, uint32_t WordCount,
    _Out_ uint32_t *NonzeroWords, _Out_ uint32_t *FirstNonzeroWord,
    _Out_ uint32_t *Hash);

static NTSTATUS AgxwSubmitReadUscWindowLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const struct agxw_dma_copy_source *Source,
    uint64_t GpuVa, _Out_writes_bytes_(Bytes) uint32_t *Words, SIZE_T Bytes,
    enum agxw_submit_input_sync_mode SyncMode,
    _In_opt_ const struct agxw_submit_clean_set_proof *CleanSetProof,
    _Out_ SIZE_T *WordCount, _Out_opt_ int *CopyStatus);

static __declspec(noinline) VOID
AgxwSubmitDiagCaptureComputeExecFailureLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const struct agxw_dma_copy_source *Source,
    _In_opt_ const struct agxw_submit_clean_set_proof *CleanSetProof,
    enum agxw_submit_input_sync_mode SyncMode, uint32_t CommandIndex,
    enum agxw_submit_compute_exec_failure_boundary Boundary,
    NTSTATUS FailureStatus, uint64_t CdmCursor, uint64_t CdmEnd,
    uint64_t PipelineVa, uint64_t CodeVa, uint32_t CdmBlockType,
    uint32_t CodeOffset, int CdmCopyStatus, int PipelineCopyStatus,
    int CodeCopyStatus);

/* The main compute executable is indirect: a CDM launch's second word names a
 * USC pipeline, and its USC Shader record names the linked code BO. A legal
 * Honeykrisp stream can start with one or more 4-byte CDM barriers, notably
 * the query-pool helper paths. Locate the first launch instead of treating the
 * byte at stream + 4 as a pipeline unconditionally. */
NTSTATUS AgxwSubmitSyncComputeExecutablesLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const struct agxw_dma_copy_source *Source,
    _In_ const AGXW_SUBMIT_CONTEXT_VIEW *View,
    _In_ const struct ntasi_agx_submit_plan *Plan,
    enum agxw_submit_input_sync_mode SyncMode,
    _In_opt_ const struct agxw_submit_clean_set_proof *CleanSetProof,
    _Out_ uint64_t *FailureVa)
{
    uint32_t index;

    for (index = 0u; index < Plan->hardware_command_count; index++) {
        const struct ntasi_agx_submit_hw_command *command =
            &Plan->commands[index];
        uint32_t cdm_words[2] = {0u, 0u};
        uint32_t pipeline_words[AGXW_COMPUTE_DIAG_PIPELINE_WORDS];
        uint32_t code_words[AGXW_COMPUTE_DIAG_CODE_WORDS];
        uint64_t cdm_cursor;
        uint64_t cdm_end;
        uint64_t pipeline = 0u;
        uint64_t code = 0u;
        uint32_t cdm_block_type = UINT32_MAX;
        uint32_t code_offset = 0u;
        uint32_t word;
        uint32_t failure_range;
        int cdm_copy_status = AGXW_DMA_COPY_ERR_ARGUMENT;
        int pipeline_copy_status = AGXW_DMA_COPY_ERR_ARGUMENT;
        int code_copy_status = AGXW_DMA_COPY_ERR_ARGUMENT;
        BOOLEAN has_pipeline = FALSE;
        BOOLEAN nonzero = FALSE;
        enum agxw_submit_compute_exec_failure_boundary boundary =
            AGXW_SUBMIT_COMPUTE_EXEC_BOUNDARY_UNATTRIBUTED;
        NTSTATUS status = STATUS_SUCCESS;

        if (command->cmd_type != NTASI_KMD_UAPI_CMD_COMPUTE)
            continue;
        cdm_cursor = command->payload.compute.cdm_ctrl_stream_base;
        cdm_end = command->payload.compute.cdm_ctrl_stream_end;
        while (cdm_cursor < cdm_end) {
            uint64_t remaining = cdm_end - cdm_cursor;

            if (remaining < sizeof(cdm_words[0])) {
                boundary =
                    AGXW_SUBMIT_COMPUTE_EXEC_BOUNDARY_CDM_HEAD_TRUNCATED;
                status = STATUS_INVALID_IMAGE_FORMAT;
                goto capture_failure;
            }
            cdm_copy_status = agxw_dma_copy_from_gpu(
                Source, cdm_cursor, cdm_words,
                sizeof(cdm_words[0]), NULL);
            if (cdm_copy_status != AGXW_DMA_COPY_OK) {
                boundary = AGXW_SUBMIT_COMPUTE_EXEC_BOUNDARY_CDM_HEAD_READ;
                status = STATUS_INVALID_IMAGE_FORMAT;
                goto capture_failure;
            }
            cdm_block_type = cdm_words[0] >> 29;
            if (cdm_block_type == 3u) { /* CDM Barrier */
                cdm_cursor += sizeof(cdm_words[0]);
                continue;
            }
            if (cdm_block_type == 2u || /* CDM Stream Terminate */
                cdm_block_type == 4u || /* CDM Stream Return */
                cdm_block_type == 1u) { /* CDM Stream Link */
                break;
            }
            if (cdm_block_type != 0u) { /* CDM Launch */
                boundary = AGXW_SUBMIT_COMPUTE_EXEC_BOUNDARY_CDM_BLOCK_TYPE;
                status = STATUS_INVALID_IMAGE_FORMAT;
                goto capture_failure;
            }
            if (remaining < sizeof(cdm_words)) {
                boundary =
                    AGXW_SUBMIT_COMPUTE_EXEC_BOUNDARY_CDM_LAUNCH_TRUNCATED;
                status = STATUS_INVALID_IMAGE_FORMAT;
                goto capture_failure;
            }
            cdm_copy_status = agxw_dma_copy_from_gpu(
                Source, cdm_cursor, cdm_words, sizeof(cdm_words), NULL);
            if (cdm_copy_status != AGXW_DMA_COPY_OK) {
                boundary = AGXW_SUBMIT_COMPUTE_EXEC_BOUNDARY_CDM_LAUNCH_READ;
                status = STATUS_INVALID_IMAGE_FORMAT;
                goto capture_failure;
            }
            if (cdm_words[1] == 0u) {
                boundary =
                    AGXW_SUBMIT_COMPUTE_EXEC_BOUNDARY_PIPELINE_OFFSET_ZERO;
                status = STATUS_INVALID_IMAGE_FORMAT;
                goto capture_failure;
            }
            if (View->UscExecBase > UINT64_MAX - cdm_words[1]) {
                boundary =
                    AGXW_SUBMIT_COMPUTE_EXEC_BOUNDARY_PIPELINE_OFFSET_OVERFLOW;
                status = STATUS_INVALID_IMAGE_FORMAT;
                goto capture_failure;
            }
            has_pipeline = TRUE;
            break;
        }
        if (!has_pipeline)
            continue;
        pipeline = View->UscExecBase + cdm_words[1];
        {
            SIZE_T pipeline_count = 0u;
            SIZE_T code_count = 0u;

            status = AgxwSubmitReadUscWindowLocked(
                Adapter, Source, pipeline, pipeline_words,
                sizeof(pipeline_words), SyncMode, CleanSetProof,
                &pipeline_count, &pipeline_copy_status);
            if (!NT_SUCCESS(status)) {
                boundary = pipeline_copy_status != AGXW_DMA_COPY_OK
                    ? AGXW_SUBMIT_COMPUTE_EXEC_BOUNDARY_PIPELINE_READ
                    : AGXW_SUBMIT_COMPUTE_EXEC_BOUNDARY_PIPELINE_SYNC;
                goto capture_failure;
            }
            if (pipeline_count == 0u)
                continue; /* Advisory miss applies only to this command. */
            code_offset = AgxwSubmitDiagUscShaderOffsetN(
                pipeline_words, pipeline_count);
            if (code_offset == 0u) {
                boundary = AGXW_SUBMIT_COMPUTE_EXEC_BOUNDARY_CODE_OFFSET_ZERO;
                status = STATUS_INVALID_IMAGE_FORMAT;
                goto capture_failure;
            }
            if (View->UscExecBase > UINT64_MAX - code_offset) {
                boundary =
                    AGXW_SUBMIT_COMPUTE_EXEC_BOUNDARY_CODE_OFFSET_OVERFLOW;
                status = STATUS_INVALID_IMAGE_FORMAT;
                goto capture_failure;
            }
            code = View->UscExecBase + code_offset;
            status = AgxwSubmitReadUscWindowLocked(
                Adapter, Source, code, code_words, sizeof(code_words),
                SyncMode, CleanSetProof, &code_count, &code_copy_status);
            if (!NT_SUCCESS(status)) {
                boundary = code_copy_status != AGXW_DMA_COPY_OK
                    ? AGXW_SUBMIT_COMPUTE_EXEC_BOUNDARY_CODE_READ
                    : AGXW_SUBMIT_COMPUTE_EXEC_BOUNDARY_CODE_SYNC;
                goto capture_failure;
            }
            if (code_count == 0u)
                continue; /* Advisory miss applies only to this command. */
            for (word = 0u; word < code_count; word++) {
                if (code_words[word] != 0u) {
                    nonzero = TRUE;
                    break;
                }
            }
        }
        if (!nonzero) {
            boundary = AGXW_SUBMIT_COMPUTE_EXEC_BOUNDARY_CODE_ALL_ZERO;
            status = STATUS_INVALID_IMAGE_FORMAT;
            goto capture_failure;
        }
        continue;

capture_failure:
        failure_range = agxw_submit_compute_exec_failure_range(boundary);
        if (failure_range == AGXW_SUBMIT_COMPUTE_EXEC_RANGE_CDM)
            *FailureVa = cdm_cursor;
        else if (failure_range == AGXW_SUBMIT_COMPUTE_EXEC_RANGE_PIPELINE)
            *FailureVa = pipeline;
        else if (failure_range == AGXW_SUBMIT_COMPUTE_EXEC_RANGE_CODE)
            *FailureVa = code;
        AgxwSubmitDiagCaptureComputeExecFailureLocked(
            Adapter, Source, CleanSetProof, SyncMode, index, boundary,
            status, cdm_cursor, cdm_end, pipeline, code, cdm_block_type,
            code_offset, cdm_copy_status, pipeline_copy_status,
            code_copy_status);
        return status;
    }
    return STATUS_SUCCESS;
}

/* Render BG/EOT programs are indirect twice: the render command names a USC
 * control stream and that stream names a separate executable page.  EOT (and
 * commonly BG) also names a separate PBE/texture descriptor array.  Flushing
 * only the control-stream page leaves late CPU-generated meta-shader bytes in
 * the CPU cache; the measured failure presented valid GPU mappings but 128
 * zero executable bytes and firmware consumed the fragment ring forever.
 *
 * Follow this fixed, bounded graph before publication. Publish mode reduces
 * each range to exact native 16-KiB leaves for cache maintenance or fallback
 * copy. Validate-only mode still parses the graph. Ranges outside the proven
 * v5 clean vector retain their exact leaf and provenance walks. */
static VOID AgxwSubmitExecFingerprint(
    _In_reads_(WordCount) const uint32_t *Words, uint32_t WordCount,
    _Out_ uint32_t *NonzeroWords, _Out_ uint32_t *FirstNonzeroWord,
    _Out_ uint32_t *Hash)
{
    const uint8_t *bytes = (const uint8_t *)Words;
    uint32_t nonzero = 0u;
    uint32_t first = UINT32_MAX;
    uint32_t hash = UINT32_C(2166136261);
    uint32_t index;

    for (index = 0u; index < WordCount; index++) {
        if (Words[index] != 0u) {
            nonzero++;
            if (first == UINT32_MAX)
                first = index;
        }
    }
    for (index = 0u; index < WordCount * sizeof(uint32_t); index++) {
        hash ^= bytes[index];
        hash *= UINT32_C(16777619);
    }
    *NonzeroWords = nonzero;
    *FirstNonzeroWord = first;
    *Hash = hash;
}

/* Record the first exact stage-1003 return without changing it.  Every
 * boundary gets a bounded reread and current provenance for its three-link
 * CDM -> USC pipeline -> code chain.  The all-zero code boundary alone forces
 * one exact publish/reread, matching v141.  SubmitDirectFlushRun has already
 * been finished and detached before this parser runs, so the PUBLISH call
 * creates and finishes its own local WC run before the post-copy. */
static __declspec(noinline) VOID
AgxwSubmitDiagCaptureComputeExecFailureLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const struct agxw_dma_copy_source *Source,
    _In_opt_ const struct agxw_submit_clean_set_proof *CleanSetProof,
    enum agxw_submit_input_sync_mode SyncMode, uint32_t CommandIndex,
    enum agxw_submit_compute_exec_failure_boundary Boundary,
    NTSTATUS FailureStatus, uint64_t CdmCursor, uint64_t CdmEnd,
    uint64_t PipelineVa, uint64_t CodeVa, uint32_t CdmBlockType,
    uint32_t CodeOffset, int CdmCopyStatus, int PipelineCopyStatus,
    int CodeCopyStatus)
{
    const uint64_t page_mask = NTASI_AGX_UAT_PAGE_SIZE - 1u;
    const uint64_t range_va[AGXW_COMPUTE_EXEC_FAILURE_RANGE_COUNT] = {
        CdmCursor, PipelineVa, CodeVa};
    const uint64_t range_length[AGXW_COMPUTE_EXEC_FAILURE_RANGE_COUNT] = {
        sizeof(uint32_t) * 2u,
        AGXW_COMPUTE_DIAG_PIPELINE_WORDS * sizeof(uint32_t),
        AGXW_COMPUTE_DIAG_CODE_WORDS * sizeof(uint32_t)};
    struct agxw_submit_exec_failure_evidence evidence = {0};
    struct ntasi_agx_uat_walk_cache walk_cache;
    struct agxw_submit_resolution_cache *cache;
    PAGXW_DEVICE device = NULL;
    uint32_t cdm_words[2];
    uint32_t pipeline_words[AGXW_COMPUTE_DIAG_PIPELINE_WORDS];
    uint32_t code_words[AGXW_COMPUTE_DIAG_CODE_WORDS];
    uint32_t source_words[AGXW_COMPUTE_DIAG_CODE_WORDS];
    uint32_t shadow_words[AGXW_COMPUTE_DIAG_CODE_WORDS];
    uint32_t post_words[AGXW_COMPUTE_DIAG_CODE_WORDS];
    uint64_t range_physical[AGXW_COMPUTE_EXEC_FAILURE_RANGE_COUNT];
    uint64_t range_leaf[AGXW_COMPUTE_EXEC_FAILURE_RANGE_COUNT];
    int range_walk[AGXW_COMPUTE_EXEC_FAILURE_RANGE_COUNT];
    NTSTATUS range_shadow[AGXW_COMPUTE_EXEC_FAILURE_RANGE_COUNT];
    NTSTATUS range_direct[AGXW_COMPUTE_EXEC_FAILURE_RANGE_COUNT];
    enum agxw_direct_cache_class range_cache[
        AGXW_COMPUTE_EXEC_FAILURE_RANGE_COUNT];
    uint32_t range_clean[AGXW_COMPUTE_EXEC_FAILURE_RANGE_COUNT];
    uint64_t shadow_source_physical = 0u;
    uint64_t direct_generation = 0u;
    uint32_t source_nonzero = 0u;
    uint32_t shadow_nonzero = 0u;
    uint32_t post_nonzero = 0u;
    uint32_t ignored_first = UINT32_MAX;
    uint32_t post_first = UINT32_MAX;
    uint32_t source_hash = 0u;
    uint32_t shadow_hash = 0u;
    uint32_t post_hash = 0u;
    uint32_t zero_attribution = AGXW_SUBMIT_EXEC_BOUNDARY_UNATTRIBUTED;
    uint32_t index;
    int cdm_snapshot_status = AGXW_DMA_COPY_ERR_ARGUMENT;
    int pipeline_snapshot_status = AGXW_DMA_COPY_ERR_ARGUMENT;
    int code_snapshot_status = AGXW_DMA_COPY_ERR_ARGUMENT;
    int post_copy_status = AGXW_DMA_COPY_ERR_ARGUMENT;
    NTSTATUS shadow_capture_status = STATUS_INVALID_PARAMETER;
    NTSTATUS republish_status = STATUS_NOT_SUPPORTED;
    BOOLEAN skipped = FALSE;

    if (Adapter == NULL || Source == NULL ||
        !AgxwDiagnosticsCountersEnabled(Adapter))
        return;
    if (InterlockedCompareExchange(
            &Adapter->SubmitComputeExecFailureCount, 0, 0) != 0) {
        (void)InterlockedIncrement(&Adapter->SubmitComputeExecFailureCount);
        return;
    }

    RtlZeroMemory(&walk_cache, sizeof(walk_cache));
    RtlZeroMemory(cdm_words, sizeof(cdm_words));
    RtlZeroMemory(pipeline_words, sizeof(pipeline_words));
    RtlZeroMemory(code_words, sizeof(code_words));
    RtlZeroMemory(source_words, sizeof(source_words));
    RtlZeroMemory(shadow_words, sizeof(shadow_words));
    RtlZeroMemory(post_words, sizeof(post_words));
    for (index = 0u; index < AGXW_COMPUTE_EXEC_FAILURE_RANGE_COUNT;
         index++) {
        range_physical[index] = 0u;
        range_leaf[index] = 0u;
        range_walk[index] = NTASI_AGX_UAT_ERR_ARGUMENT;
        range_shadow[index] = STATUS_INVALID_PARAMETER;
        range_direct[index] = STATUS_NOT_FOUND;
        range_cache[index] = AGXW_DIRECT_CACHE_UNKNOWN;
        range_clean[index] = 0u;
    }

    if (CdmCursor < CdmEnd && CdmEnd - CdmCursor >= sizeof(uint32_t)) {
        SIZE_T cdm_bytes = CdmEnd - CdmCursor >= sizeof(cdm_words)
                               ? sizeof(cdm_words)
                               : sizeof(uint32_t);

        cdm_snapshot_status = agxw_dma_copy_from_gpu(
            Source, CdmCursor, cdm_words, cdm_bytes, NULL);
    }
    if (PipelineVa != 0u)
        pipeline_snapshot_status = agxw_dma_copy_from_gpu(
            Source, PipelineVa, pipeline_words, sizeof(pipeline_words),
            NULL);
    if (CodeVa != 0u)
        code_snapshot_status = agxw_dma_copy_from_gpu(
            Source, CodeVa, code_words, sizeof(code_words), NULL);

    cache = Adapter->SubmitActiveResolutionCache;
    for (index = 0u; index < AGXW_COMPUTE_EXEC_FAILURE_RANGE_COUNT;
         index++) {
        struct agxw_submit_va_resolution resolution;
        struct agxw_submit_resolution_token token;
        AGXW_ALLOCATION *shadow_owner = NULL;
        SIZE_T shadow_page = 0u;
        uint64_t physical = 0u;
        NTSTATUS resolve_status;

        if (range_va[index] == 0u)
            continue;
        range_clean[index] =
            cache != NULL && agxw_submit_clean_set_proof_covers(
                CleanSetProof,
                CleanSetProof != NULL ? CleanSetProof->submit : NULL,
                cache->vm_identity, cache->mapping_generation,
                Source->ttbat_physical, Source->vm_id,
                range_va[index], range_length[index]);
        resolve_status = AgxwSubmitResolvePageLocked(
            Adapter, Source, &walk_cache, range_va[index] & ~page_mask,
            &resolution, &token, &range_walk[index], &physical,
            &range_leaf[index]);
        if (!NT_SUCCESS(resolve_status) ||
            range_walk[index] != NTASI_AGX_UAT_OK)
            continue;
        range_physical[index] = physical + (range_va[index] & page_mask);
        range_shadow[index] =
            AgxwLookupAllocationShadowPhysicalCachedLocked(
                Adapter, physical, cache, &resolution, &token,
                &shadow_owner, &shadow_page);
        if (NT_SUCCESS(range_shadow[index]) &&
            index == AGXW_SUBMIT_COMPUTE_EXEC_RANGE_CODE) {
            shadow_capture_status =
                AgxwCaptureAllocationShadowSourceForDiagnosticsLocked(
                    Adapter, range_physical[index], source_words,
                    shadow_words, sizeof(source_words),
                    &shadow_source_physical);
        } else if (range_shadow[index] == STATUS_NOT_FOUND) {
            range_direct[index] = AgxwSubmitDirectClassifyCachedLocked(
                Adapter, Source, range_va[index] & ~page_mask,
                &resolution, &token, &range_cache[index]);
        }
        AGXW_UNUSED(shadow_owner);
        AGXW_UNUSED(shadow_page);
    }

    AgxwSubmitExecFingerprint(
        source_words, RTL_NUMBER_OF(source_words), &source_nonzero,
        &ignored_first, &source_hash);
    AgxwSubmitExecFingerprint(
        shadow_words, RTL_NUMBER_OF(shadow_words), &shadow_nonzero,
        &ignored_first, &shadow_hash);

    if (agxw_submit_compute_exec_failure_republishes(Boundary)) {
        republish_status = AgxwSubmitApplyUscShadowRangeLocked(
            Adapter, Source, CodeVa, sizeof(post_words),
            AGXW_SUBMIT_SHADOW_SYNC_TO_GPU,
            AGXW_SUBMIT_INPUT_SYNC_PUBLISH, NULL, &skipped);
        if (NT_SUCCESS(republish_status) && skipped)
            republish_status = STATUS_CONFLICTING_ADDRESSES;
        post_copy_status = agxw_dma_copy_from_gpu(
            Source, CodeVa, post_words, sizeof(post_words), NULL);
        AgxwSubmitExecFingerprint(
            post_words, RTL_NUMBER_OF(post_words), &post_nonzero,
            &post_first, &post_hash);

        evidence.mapping_live =
            range_walk[AGXW_SUBMIT_COMPUTE_EXEC_RANGE_CDM] ==
                NTASI_AGX_UAT_OK &&
            range_walk[AGXW_SUBMIT_COMPUTE_EXEC_RANGE_PIPELINE] ==
                NTASI_AGX_UAT_OK &&
            range_walk[AGXW_SUBMIT_COMPUTE_EXEC_RANGE_CODE] ==
                NTASI_AGX_UAT_OK;
        evidence.shadow_owner =
            NT_SUCCESS(range_shadow[AGXW_SUBMIT_COMPUTE_EXEC_RANGE_CODE])
                ? 1u : 0u;
        evidence.owner_valid =
            evidence.shadow_owner != 0u ||
            NT_SUCCESS(range_direct[AGXW_SUBMIT_COMPUTE_EXEC_RANGE_CODE]);
        evidence.clean_code_covered =
            range_clean[AGXW_SUBMIT_COMPUTE_EXEC_RANGE_CODE] != 0u;
        evidence.source_nonzero = source_nonzero != 0u;
        evidence.shadow_nonzero = shadow_nonzero != 0u;
        evidence.republish_succeeded =
            NT_SUCCESS(republish_status) ? 1u : 0u;
        evidence.post_nonzero =
            post_copy_status == AGXW_DMA_COPY_OK && post_nonzero != 0u;
        evidence.validate_only =
            SyncMode == AGXW_SUBMIT_INPUT_SYNC_VALIDATE_ONLY ? 1u : 0u;
        if (evidence.shadow_owner == 0u ||
            NT_SUCCESS(shadow_capture_status))
            zero_attribution =
                agxw_submit_exec_failure_classify(&evidence);
    }

    if (Source->vm_id != 0u && Source->vm_id < AGXW_VM_CONTEXT_COUNT)
        device = Adapter->UserDevices[Source->vm_id];
    if (device != NULL && device->Magic == AGXW_DEVICE_MAGIC &&
        device->Adapter == Adapter && device->KmdProcess != NULL) {
        direct_generation = AgxwDirectBindingMutationGenerationLocked(
            Adapter, device->KmdProcess);
    }

#define AGXW_STORE_COMPUTE_EXEC32(Field, Value) \
    (void)InterlockedExchange(&Adapter->Field, (LONG)(Value))
#define AGXW_STORE_COMPUTE_EXEC64(Field, Value) \
    (void)InterlockedExchange64(&Adapter->Field, (LONG64)(Value))
    AGXW_STORE_COMPUTE_EXEC32(SubmitComputeExecFailureBoundary, Boundary);
    AGXW_STORE_COMPUTE_EXEC32(SubmitComputeExecFailureStatus, FailureStatus);
    AGXW_STORE_COMPUTE_EXEC32(
        SubmitComputeExecFailureCommandIndex, CommandIndex);
    AGXW_STORE_COMPUTE_EXEC32(SubmitComputeExecFailureSyncMode, SyncMode);
    AGXW_STORE_COMPUTE_EXEC32(
        SubmitComputeExecFailureCdmBlockType, CdmBlockType);
    AGXW_STORE_COMPUTE_EXEC32(
        SubmitComputeExecFailureCodeOffset, CodeOffset);
    AGXW_STORE_COMPUTE_EXEC32(
        SubmitComputeExecFailureZeroAttribution, zero_attribution);
    AGXW_STORE_COMPUTE_EXEC32(
        SubmitComputeExecFailureCdmCopyStatus, CdmCopyStatus);
    AGXW_STORE_COMPUTE_EXEC32(
        SubmitComputeExecFailurePipelineCopyStatus, PipelineCopyStatus);
    AGXW_STORE_COMPUTE_EXEC32(
        SubmitComputeExecFailureCodeCopyStatus, CodeCopyStatus);
    AGXW_STORE_COMPUTE_EXEC32(
        SubmitComputeExecFailureCdmSnapshotStatus, cdm_snapshot_status);
    AGXW_STORE_COMPUTE_EXEC32(
        SubmitComputeExecFailurePipelineSnapshotStatus,
        pipeline_snapshot_status);
    AGXW_STORE_COMPUTE_EXEC32(
        SubmitComputeExecFailureCodeSnapshotStatus, code_snapshot_status);
    AGXW_STORE_COMPUTE_EXEC32(
        SubmitComputeExecFailureShadowCaptureStatus,
        shadow_capture_status);
    AGXW_STORE_COMPUTE_EXEC32(
        SubmitComputeExecFailureRepublishStatus, republish_status);
    AGXW_STORE_COMPUTE_EXEC32(
        SubmitComputeExecFailurePostCopyStatus, post_copy_status);
    AGXW_STORE_COMPUTE_EXEC32(
        SubmitComputeExecFailureSourceNonzeroWords, source_nonzero);
    AGXW_STORE_COMPUTE_EXEC32(
        SubmitComputeExecFailureShadowNonzeroWords, shadow_nonzero);
    AGXW_STORE_COMPUTE_EXEC32(
        SubmitComputeExecFailurePostNonzeroWords, post_nonzero);
    AGXW_STORE_COMPUTE_EXEC32(
        SubmitComputeExecFailureSourceHash, source_hash);
    AGXW_STORE_COMPUTE_EXEC32(
        SubmitComputeExecFailureShadowHash, shadow_hash);
    AGXW_STORE_COMPUTE_EXEC32(
        SubmitComputeExecFailurePostHash, post_hash);
    AGXW_STORE_COMPUTE_EXEC32(
        SubmitComputeExecFailurePostFirstNonzeroWord, post_first);
    AGXW_STORE_COMPUTE_EXEC64(
        SubmitComputeExecFailureCdmCursor, CdmCursor);
    AGXW_STORE_COMPUTE_EXEC64(SubmitComputeExecFailureCdmEnd, CdmEnd);
    AGXW_STORE_COMPUTE_EXEC64(
        SubmitComputeExecFailureShadowSourcePhysical,
        shadow_source_physical);
    AGXW_STORE_COMPUTE_EXEC64(
        SubmitComputeExecFailureMappingGeneration,
        cache != NULL ? cache->mapping_generation : 0u);
    AGXW_STORE_COMPUTE_EXEC64(
        SubmitComputeExecFailureDirectBindingGeneration,
        direct_generation);
    AGXW_STORE_COMPUTE_EXEC64(
        SubmitComputeExecFailurePfnConflictGeneration,
        AgxwDirectBindingPfnConflictGenerationLocked(Adapter));
    AGXW_STORE_COMPUTE_EXEC64(
        SubmitComputeExecFailureShadowGeneration,
        Adapter->AllocationShadowLookupGeneration);
    for (index = 0u; index < AGXW_COMPUTE_EXEC_FAILURE_RANGE_COUNT;
         index++) {
        AGXW_STORE_COMPUTE_EXEC64(
            SubmitComputeExecFailureRangeVa[index], range_va[index]);
        AGXW_STORE_COMPUTE_EXEC64(
            SubmitComputeExecFailureRangePhysical[index],
            range_physical[index]);
        AGXW_STORE_COMPUTE_EXEC64(
            SubmitComputeExecFailureRangeLeaf[index], range_leaf[index]);
        AGXW_STORE_COMPUTE_EXEC32(
            SubmitComputeExecFailureRangeWalkStatus[index],
            range_walk[index]);
        AGXW_STORE_COMPUTE_EXEC32(
            SubmitComputeExecFailureRangeShadowStatus[index],
            range_shadow[index]);
        AGXW_STORE_COMPUTE_EXEC32(
            SubmitComputeExecFailureRangeDirectStatus[index],
            range_direct[index]);
        AGXW_STORE_COMPUTE_EXEC32(
            SubmitComputeExecFailureRangeCacheClass[index],
            range_cache[index]);
        AGXW_STORE_COMPUTE_EXEC32(
            SubmitComputeExecFailureRangeCleanCovered[index],
            range_clean[index]);
    }
    for (index = 0u; index < RTL_NUMBER_OF(cdm_words); index++)
        AGXW_STORE_COMPUTE_EXEC32(
            SubmitComputeExecFailureCdmWords[index], cdm_words[index]);
    for (index = 0u; index < RTL_NUMBER_OF(pipeline_words); index++)
        AGXW_STORE_COMPUTE_EXEC32(
            SubmitComputeExecFailurePipelineWords[index],
            pipeline_words[index]);
    for (index = 0u; index < RTL_NUMBER_OF(code_words); index++) {
        AGXW_STORE_COMPUTE_EXEC32(
            SubmitComputeExecFailureCodeWords[index], code_words[index]);
        AGXW_STORE_COMPUTE_EXEC32(
            SubmitComputeExecFailurePostWords[index], post_words[index]);
    }
#undef AGXW_STORE_COMPUTE_EXEC64
#undef AGXW_STORE_COMPUTE_EXEC32
    KeMemoryBarrier();
    (void)InterlockedExchange(&Adapter->SubmitComputeExecFailureCount, 1);
}

/* Preserve the original all-zero rejection, but use that rare path to answer
 * the question the rolling render capture cannot: did the exact live backing
 * become nonzero after one forced publication under the same DeviceLock and VM
 * generation?  A nonzero reread proves publication; a zero reread with a live
 * owner leaves the producer-versus-plan question open instead of guessing. */
static VOID AgxwSubmitDiagCaptureExecFailureLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const struct agxw_dma_copy_source *Source,
    _In_ const struct agxw_submit_clean_set_proof *CleanSetProof,
    enum agxw_submit_input_sync_mode SyncMode,
    uint32_t CommandIndex, uint32_t PipelineIndex,
    uint64_t PipelineVa, uint64_t CodeVa)
{
    const uint64_t page_mask = NTASI_AGX_UAT_PAGE_SIZE - 1u;
    struct agxw_submit_exec_failure_evidence evidence = {0};
    struct agxw_submit_va_resolution pipeline_resolution;
    struct agxw_submit_va_resolution code_resolution;
    struct agxw_submit_resolution_token pipeline_token;
    struct agxw_submit_resolution_token code_token;
    struct ntasi_agx_uat_walk_cache walk_cache;
    struct agxw_submit_resolution_cache *cache;
    AGXW_ALLOCATION *shadow_owner = NULL;
    SIZE_T shadow_page = 0u;
    PAGXW_DEVICE device = NULL;
    enum agxw_direct_cache_class cache_class = AGXW_DIRECT_CACHE_UNKNOWN;
    uint32_t source_words[AGXW_RENDER_DIAG_BLOCK_WORDS];
    uint32_t shadow_words[AGXW_RENDER_DIAG_BLOCK_WORDS];
    uint32_t post_words[AGXW_RENDER_DIAG_BLOCK_WORDS];
    uint32_t source_nonzero = 0u;
    uint32_t shadow_nonzero = 0u;
    uint32_t post_nonzero = 0u;
    uint32_t ignored_first = UINT32_MAX;
    uint32_t post_first = UINT32_MAX;
    uint32_t source_hash = 0u;
    uint32_t shadow_hash = 0u;
    uint32_t post_hash = 0u;
    uint64_t pipeline_physical = 0u;
    uint64_t pipeline_leaf = 0u;
    uint64_t code_physical = 0u;
    uint64_t code_leaf = 0u;
    uint64_t shadow_source_physical = 0u;
    uint64_t direct_generation = 0u;
    int pipeline_walk = NTASI_AGX_UAT_ERR_ARGUMENT;
    int code_walk = NTASI_AGX_UAT_ERR_ARGUMENT;
    int post_copy_status = AGXW_DMA_COPY_ERR_ARGUMENT;
    NTSTATUS pipeline_status;
    NTSTATUS code_status;
    NTSTATUS shadow_status = STATUS_INVALID_PARAMETER;
    NTSTATUS direct_status = STATUS_NOT_FOUND;
    NTSTATUS republish_status;
    BOOLEAN skipped = FALSE;

    if (Adapter == NULL || Source == NULL ||
        !AgxwDiagnosticsCountersEnabled(Adapter))
        return;
    /* DeviceLock serializes writers. Keep Count zero until the first record is
     * complete so a concurrent diagnostics read sees either absent or whole. */
    if (InterlockedCompareExchange(
            &Adapter->SubmitExecFailureCount, 0, 0) != 0) {
        (void)InterlockedIncrement(&Adapter->SubmitExecFailureCount);
        return;
    }

    RtlZeroMemory(&walk_cache, sizeof(walk_cache));
    RtlZeroMemory(source_words, sizeof(source_words));
    RtlZeroMemory(shadow_words, sizeof(shadow_words));
    RtlZeroMemory(post_words, sizeof(post_words));
    pipeline_status = AgxwSubmitResolvePageLocked(
        Adapter, Source, &walk_cache, PipelineVa & ~page_mask,
        &pipeline_resolution, &pipeline_token, &pipeline_walk,
        &pipeline_physical, &pipeline_leaf);
    code_status = AgxwSubmitResolvePageLocked(
        Adapter, Source, &walk_cache, CodeVa & ~page_mask,
        &code_resolution, &code_token, &code_walk,
        &code_physical, &code_leaf);
    if (NT_SUCCESS(code_status) && code_walk == NTASI_AGX_UAT_OK) {
        shadow_status = AgxwLookupAllocationShadowPhysicalCachedLocked(
            Adapter, code_physical, Adapter->SubmitActiveResolutionCache,
            &code_resolution, &code_token, &shadow_owner, &shadow_page);
        if (NT_SUCCESS(shadow_status)) {
            shadow_status =
                AgxwCaptureAllocationShadowSourceForDiagnosticsLocked(
                    Adapter,
                    code_physical + (CodeVa & page_mask),
                    source_words, shadow_words, sizeof(source_words),
                    &shadow_source_physical);
        } else if (shadow_status == STATUS_NOT_FOUND) {
            direct_status = AgxwSubmitDirectClassifyCachedLocked(
                Adapter, Source, CodeVa & ~page_mask,
                &code_resolution, &code_token, &cache_class);
        }
    }

    AgxwSubmitExecFingerprint(
        source_words, RTL_NUMBER_OF(source_words), &source_nonzero,
        &ignored_first, &source_hash);
    AgxwSubmitExecFingerprint(
        shadow_words, RTL_NUMBER_OF(shadow_words), &shadow_nonzero,
        &ignored_first, &shadow_hash);

    republish_status = AgxwSubmitApplyUscShadowRangeLocked(
        Adapter, Source, CodeVa, sizeof(post_words),
        AGXW_SUBMIT_SHADOW_SYNC_TO_GPU, AGXW_SUBMIT_INPUT_SYNC_PUBLISH,
        NULL, &skipped);
    if (NT_SUCCESS(republish_status) && skipped)
        republish_status = STATUS_CONFLICTING_ADDRESSES;
    post_copy_status = agxw_dma_copy_from_gpu(
        Source, CodeVa, post_words, sizeof(post_words), NULL);
    AgxwSubmitExecFingerprint(
        post_words, RTL_NUMBER_OF(post_words), &post_nonzero,
        &post_first, &post_hash);

    cache = Adapter->SubmitActiveResolutionCache;
    if (Source->vm_id != 0u && Source->vm_id < AGXW_VM_CONTEXT_COUNT)
        device = Adapter->UserDevices[Source->vm_id];
    if (device != NULL && device->Magic == AGXW_DEVICE_MAGIC &&
        device->Adapter == Adapter && device->KmdProcess != NULL) {
        direct_generation = AgxwDirectBindingMutationGenerationLocked(
            Adapter, device->KmdProcess);
    }
    evidence.mapping_live =
        NT_SUCCESS(pipeline_status) && NT_SUCCESS(code_status) &&
        pipeline_walk == NTASI_AGX_UAT_OK && code_walk == NTASI_AGX_UAT_OK;
    evidence.shadow_owner = NT_SUCCESS(shadow_status) ? 1u : 0u;
    evidence.owner_valid =
        evidence.shadow_owner != 0u || NT_SUCCESS(direct_status);
    evidence.clean_code_covered =
        cache != NULL &&
        agxw_submit_clean_set_proof_covers(
            CleanSetProof,
            CleanSetProof != NULL ? CleanSetProof->submit : NULL,
            cache->vm_identity, cache->mapping_generation,
            Source->ttbat_physical, Source->vm_id,
            CodeVa, sizeof(post_words));
    evidence.source_nonzero = source_nonzero != 0u;
    evidence.shadow_nonzero = shadow_nonzero != 0u;
    evidence.republish_succeeded = NT_SUCCESS(republish_status) ? 1u : 0u;
    evidence.post_nonzero =
        post_copy_status == AGXW_DMA_COPY_OK && post_nonzero != 0u;
    evidence.validate_only =
        SyncMode == AGXW_SUBMIT_INPUT_SYNC_VALIDATE_ONLY ? 1u : 0u;

#define AGXW_STORE_EXEC32(Field, Value) \
    (void)InterlockedExchange(&Adapter->Field, (LONG)(Value))
#define AGXW_STORE_EXEC64(Field, Value) \
    (void)InterlockedExchange64(&Adapter->Field, (LONG64)(Value))
    AGXW_STORE_EXEC32(
        SubmitExecFailureBoundary,
        agxw_submit_exec_failure_classify(&evidence));
    AGXW_STORE_EXEC32(SubmitExecFailureCommandIndex, CommandIndex);
    AGXW_STORE_EXEC32(SubmitExecFailurePipelineIndex, PipelineIndex);
    AGXW_STORE_EXEC32(SubmitExecFailureSyncMode, SyncMode);
    AGXW_STORE_EXEC32(
        SubmitExecFailureCleanPipelineCovered,
        cache != NULL && agxw_submit_clean_set_proof_covers(
            CleanSetProof,
            CleanSetProof != NULL ? CleanSetProof->submit : NULL,
            cache->vm_identity, cache->mapping_generation,
            Source->ttbat_physical, Source->vm_id,
            PipelineVa, AGXW_RENDER_DIAG_BLOCK_WORDS * sizeof(uint32_t)));
    AGXW_STORE_EXEC32(
        SubmitExecFailureCleanCodeCovered, evidence.clean_code_covered);
    AGXW_STORE_EXEC32(SubmitExecFailurePipelineWalkStatus, pipeline_walk);
    AGXW_STORE_EXEC32(SubmitExecFailureCodeWalkStatus, code_walk);
    AGXW_STORE_EXEC32(SubmitExecFailureRepublishStatus, republish_status);
    AGXW_STORE_EXEC32(SubmitExecFailurePostCopyStatus, post_copy_status);
    AGXW_STORE_EXEC32(SubmitExecFailureShadowStatus, shadow_status);
    AGXW_STORE_EXEC32(SubmitExecFailureDirectStatus, direct_status);
    AGXW_STORE_EXEC32(SubmitExecFailureDirectCacheClass, cache_class);
    AGXW_STORE_EXEC32(SubmitExecFailureSourceNonzeroWords, source_nonzero);
    AGXW_STORE_EXEC32(SubmitExecFailureShadowNonzeroWords, shadow_nonzero);
    AGXW_STORE_EXEC32(SubmitExecFailurePostNonzeroWords, post_nonzero);
    AGXW_STORE_EXEC32(SubmitExecFailurePostFirstNonzeroWord, post_first);
    AGXW_STORE_EXEC32(SubmitExecFailurePostHash, post_hash);
    AGXW_STORE_EXEC32(SubmitExecFailureSourceHash, source_hash);
    AGXW_STORE_EXEC32(SubmitExecFailureShadowHash, shadow_hash);
    AGXW_STORE_EXEC64(SubmitExecFailurePipelineVa, PipelineVa);
    AGXW_STORE_EXEC64(SubmitExecFailureCodeVa, CodeVa);
    AGXW_STORE_EXEC64(
        SubmitExecFailurePipelinePhysical,
        pipeline_walk == NTASI_AGX_UAT_OK
            ? pipeline_physical + (PipelineVa & page_mask) : 0u);
    AGXW_STORE_EXEC64(SubmitExecFailurePipelineLeaf, pipeline_leaf);
    AGXW_STORE_EXEC64(
        SubmitExecFailureCodePhysical,
        code_walk == NTASI_AGX_UAT_OK
            ? code_physical + (CodeVa & page_mask) : 0u);
    AGXW_STORE_EXEC64(SubmitExecFailureCodeLeaf, code_leaf);
    AGXW_STORE_EXEC64(
        SubmitExecFailureShadowSourcePhysical, shadow_source_physical);
    AGXW_STORE_EXEC64(
        SubmitExecFailureMappingGeneration,
        cache != NULL ? cache->mapping_generation : 0u);
    AGXW_STORE_EXEC64(
        SubmitExecFailureDirectBindingGeneration, direct_generation);
    AGXW_STORE_EXEC64(
        SubmitExecFailurePfnConflictGeneration,
        AgxwDirectBindingPfnConflictGenerationLocked(Adapter));
    AGXW_STORE_EXEC64(
        SubmitExecFailureShadowGeneration,
        Adapter->AllocationShadowLookupGeneration);
#undef AGXW_STORE_EXEC64
#undef AGXW_STORE_EXEC32
    KeMemoryBarrier();
    (void)InterlockedExchange(&Adapter->SubmitExecFailureCount, 1);
}

/* These windows are upper bounds, not allocation lengths. Sync each mapped
 * page before reading it. Keep a valid prefix when optional lookahead is
 * unmapped, and never expose bytes from a failed DMA copy to the parser. */
static NTSTATUS AgxwSubmitReadUscWindowLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const struct agxw_dma_copy_source *Source,
    uint64_t GpuVa, _Out_writes_bytes_(Bytes) uint32_t *Words, SIZE_T Bytes,
    enum agxw_submit_input_sync_mode SyncMode,
    _In_opt_ const struct agxw_submit_clean_set_proof *CleanSetProof,
    _Out_ SIZE_T *WordCount, _Out_opt_ int *CopyStatus)
{
    SIZE_T done = 0u;

    *WordCount = 0u;
    if (CopyStatus != NULL)
        *CopyStatus = AGXW_DMA_COPY_OK;
    if (Bytes == 0u || GpuVa > UINT64_MAX - (Bytes - 1u))
        return STATUS_INTEGER_OVERFLOW;
    RtlZeroMemory(Words, Bytes);
    while (done < Bytes) {
        uint64_t va = GpuVa + done;
        SIZE_T chunk = (SIZE_T)(NTASI_AGX_UAT_PAGE_SIZE -
            (va & (NTASI_AGX_UAT_PAGE_SIZE - 1u)));
        int copy_result;
        BOOLEAN skipped = FALSE;
        NTSTATUS status;

        if (chunk > Bytes - done)
            chunk = Bytes - done;
        status = AgxwSubmitApplyUscShadowRangeLocked(
            Adapter, Source, va, chunk, AGXW_SUBMIT_SHADOW_SYNC_TO_GPU,
            SyncMode, CleanSetProof, &skipped);
        if (!NT_SUCCESS(status))
            return status;
        if (skipped)
            break;
        copy_result = agxw_dma_copy_from_gpu(
            Source, va, (uint8_t *)Words + done, chunk, NULL);
        if (copy_result != AGXW_DMA_COPY_OK) {
            RtlZeroMemory((uint8_t *)Words + done, chunk);
            /* Compute requires the first mapped word. A missing lookahead
             * page never invalidates a successfully read prefix. */
            if (done == 0u && CopyStatus != NULL) {
                *CopyStatus = copy_result;
                return STATUS_INVALID_IMAGE_FORMAT;
            }
            if (AgxwDiagnosticsCountersEnabled(Adapter)) {
                (VOID)InterlockedIncrement(
                    &Adapter->SubmitDiagAdvisoryUnmappedCount);
            }
            break;
        }
        done += chunk;
    }
    *WordCount = done / sizeof(*Words);
    return STATUS_SUCCESS;
}

static NTSTATUS AgxwSubmitSyncOneRenderMetaPipelineLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const struct agxw_dma_copy_source *Source,
    _In_ const AGXW_SUBMIT_CONTEXT_VIEW *View,
    uint32_t RawPipelineOffset, uint32_t CommandIndex,
    uint32_t PipelineIndex,
    enum agxw_submit_input_sync_mode SyncMode,
    _In_opt_ const struct agxw_submit_clean_set_proof *CleanSetProof,
    _Out_ uint32_t *FailureReason, _Out_ uint64_t *FailureVa)
{
    uint32_t pipeline_words[128];
    uint32_t code_words[AGXW_RENDER_DIAG_BLOCK_WORDS];
    uint32_t pipeline_offset = RawPipelineOffset & ~UINT32_C(7);
    uint32_t code_offset;
    uint32_t descriptor_count = 0u;
    uint64_t pipeline;
    uint64_t code;
    uint64_t descriptor;
    uint64_t descriptor_length;
    uint32_t index;
    BOOLEAN code_nonzero = FALSE;
    SIZE_T pipeline_count, code_count;
    NTSTATUS status;

    AGXW_UNUSED(CommandIndex);
    if (FailureReason == NULL || FailureVa == NULL)
        return STATUS_INVALID_PARAMETER;
    *FailureReason = 0u;
    *FailureVa = 0u;
    if (pipeline_offset == 0u)
        return STATUS_SUCCESS;
    if (Adapter == NULL || Source == NULL || View == NULL ||
        View->UscExecBase > UINT64_MAX - pipeline_offset)
        return STATUS_INVALID_PARAMETER;
    pipeline = View->UscExecBase + pipeline_offset;
    *FailureVa = pipeline;
    status = AgxwSubmitReadUscWindowLocked(
        Adapter, Source, pipeline, pipeline_words, sizeof(pipeline_words),
        SyncMode, CleanSetProof, &pipeline_count, NULL);
    if (!NT_SUCCESS(status)) {
        *FailureReason = 1u;
        return status;
    }
    if (pipeline_count == 0u)
        return STATUS_SUCCESS;
    if (PipelineIndex < 2u && pipeline_count >= AGXW_RENDER_DIAG_BLOCK_WORDS) {
        AgxwSubmitDiagCaptureRenderBlock(
            Adapter, Source, 13u + PipelineIndex, pipeline,
            AGXW_RENDER_DIAG_BLOCK_WORDS, NULL);
    }
    code_offset = AgxwSubmitDiagUscShaderOffsetN(pipeline_words, pipeline_count);
    if (code_offset == 0u ||
        View->UscExecBase > UINT64_MAX - code_offset) {
        /* Advisory shadow-sync parse miss (e.g. unused/no-op/zeroed meta
         * pipeline or longer control stream): the pipeline words themselves
         * were already synced above. Never reject the submission with
         * STATUS_INVALID_IMAGE_FORMAT, which on fence-dependent submits
         * fires DXGK_INTERRUPT_DMA_FAULTED and forces an adapter TDR. */
        if (AgxwDiagnosticsCountersEnabled(Adapter)) {
            (VOID)InterlockedIncrement(
                &Adapter->SubmitDiagAdvisoryUnmappedCount);
        }
        return STATUS_SUCCESS;
    }
    code = View->UscExecBase + code_offset;
    *FailureVa = code;
    status = AgxwSubmitReadUscWindowLocked(
        Adapter, Source, code, code_words, sizeof(code_words),
        SyncMode, CleanSetProof, &code_count, NULL);
    if (!NT_SUCCESS(status)) {
        *FailureReason = 3u;
        return status;
    }
    if (code_count == 0u)
        return STATUS_SUCCESS;
    if (PipelineIndex < 2u && code_count >= AGXW_RENDER_DIAG_BLOCK_WORDS) {
        AgxwSubmitDiagCaptureRenderBlock(
            Adapter, Source, 15u + PipelineIndex, code,
            AGXW_RENDER_DIAG_BLOCK_WORDS, NULL);
        if (PipelineIndex == 0u)
            AgxwSubmitDiagCaptureShadowCompareLocked(
                Adapter, Source, code);
    }
    for (index = 0u; index < code_count; index++) {
        if (code_words[index] != 0u) {
            code_nonzero = TRUE;
            break;
        }
    }
    if (!code_nonzero) {
        AgxwSubmitDiagCaptureExecFailureLocked(
            Adapter, Source, CleanSetProof, SyncMode,
            CommandIndex, PipelineIndex, pipeline, code);
        if (AgxwDiagnosticsCountersEnabled(Adapter)) {
            (VOID)InterlockedIncrement(
                &Adapter->SubmitDiagAdvisoryUnmappedCount);
        }
        return STATUS_SUCCESS;
    }

    descriptor = AgxwSubmitDiagUscTextureRangeN(
        pipeline_words, pipeline_count, &descriptor_count);
    if (descriptor_count == 0u || descriptor == 0u)
        return STATUS_SUCCESS;
    descriptor_length =
        (uint64_t)descriptor_count * 6u * sizeof(uint32_t);
    *FailureVa = descriptor;
    status = AgxwSubmitApplyDerivedInputRangeLocked(
        Adapter, Source, descriptor, descriptor_length,
        AGXW_SUBMIT_SHADOW_SYNC_TO_GPU, SyncMode, CleanSetProof);
    if (!NT_SUCCESS(status)) {
        *FailureReason = 5u;
        return status;
    }
    return STATUS_SUCCESS;
}

NTSTATUS AgxwSubmitSyncRenderMetaExecutablesLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const struct agxw_dma_copy_source *Source,
    _In_ const AGXW_SUBMIT_CONTEXT_VIEW *View,
    _In_ const struct ntasi_agx_submit_plan *Plan,
    enum agxw_submit_input_sync_mode SyncMode,
    _In_opt_ const struct agxw_submit_clean_set_proof *CleanSetProof,
    _Out_opt_ LONG *FailureStage, _Out_opt_ uint64_t *FailureVa)
{
    uint32_t command_index;

    if (Adapter == NULL || Source == NULL || View == NULL || Plan == NULL)
        return STATUS_INVALID_PARAMETER;
    for (command_index = 0u;
         command_index < Plan->hardware_command_count; command_index++) {
        const struct ntasi_agx_submit_hw_command *command =
            &Plan->commands[command_index];
        uint32_t offsets[4];
        uint32_t index;

        if (command->cmd_type != NTASI_KMD_UAPI_CMD_RENDER)
            continue;
        offsets[0] = command->payload.render.bg.usc;
        offsets[1] = command->payload.render.eot.usc;
        offsets[2] = command->payload.render.partial_bg.usc;
        offsets[3] = command->payload.render.partial_eot.usc;
        for (index = 0u; index < RTL_NUMBER_OF(offsets); index++) {
            uint32_t failure_reason = 0u;
            uint64_t failure_va = 0u;
            NTSTATUS status = AgxwSubmitSyncOneRenderMetaPipelineLocked(
                Adapter, Source, View, offsets[index], command_index, index,
                SyncMode, CleanSetProof, &failure_reason, &failure_va);

            if (!NT_SUCCESS(status)) {
                if (FailureStage != NULL) {
                    *FailureStage = (LONG)(1100u + command_index * 100u +
                                           index * 10u + failure_reason);
                }
                if (FailureVa != NULL)
                    *FailureVa = failure_va;
                return status;
            }
        }
    }
    return STATUS_SUCCESS;
}

VOID AgxwSubmitResolutionInvalidateLocked(
    _Inout_ PAGXW_ADAPTER Adapter)
{
    if (Adapter == NULL)
        return;
    (VOID)InterlockedIncrement64(&Adapter->SubmitResolutionScratchEpoch);
    if (Adapter->SubmitResolutionScratch != NULL &&
        KeGetCurrentIrql() <= APC_LEVEL) {
        Adapter->SubmitResolutionScratch->cached_valid = 0u;
        Adapter->SubmitResolutionScratch->cached_count = 0u;
        Adapter->SubmitResolutionScratch->cached_stamp = 0u;
    }
}

/* A submit resolution epoch owns no mapping lifetime. DeviceLock is its exact
 * lifetime: every lock drop ends it, and every reacquire starts a fresh epoch
 * only after the context has been validated or resolved again. */
NTSTATUS AgxwSubmitResolutionBeginLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ PAGXW_DEVICE Device,
    _In_ const struct agxw_dma_copy_source *Source,
    _Inout_opt_ struct agxw_submit_resolution_storage *Storage,
    _Out_ PAGXW_SUBMIT_RESOLUTION_EPOCH Epoch)
{
    uintptr_t vm_identity = 0u;
    uint64_t mapping_generation = 0u;
    LONG64 next_stamp;
    NTSTATUS status;

    if (Adapter == NULL || Device == NULL || Source == NULL || Epoch == NULL ||
        Source->ttbat_physical == 0u || Source->vm_id == 0u ||
        Device->VmId != Source->vm_id ||
        Adapter->SubmitActiveResolutionCache != NULL ||
        Adapter->SubmitActiveUatWalkCache != NULL)
        return STATUS_INVALID_PARAMETER;
    RtlZeroMemory(Epoch, sizeof(*Epoch));
    status = AgxwUserUatSubmitEpochLocked(
        Device, &vm_identity, &mapping_generation);
    if (!NT_SUCCESS(status))
        return status;
    if (Storage != NULL) {
        struct agxw_submit_resolution_scratch *scratch =
            Adapter->SubmitResolutionScratch;
        struct agxw_submit_owner_storage *owner_storage =
            scratch != NULL ? scratch->owner_storage : NULL;
        struct agxw_submit_publication_authority current_authority;
        BOOLEAN reuse_cached = FALSE;

        RtlZeroMemory(&current_authority, sizeof(current_authority));
        current_authority.vm_identity = vm_identity;
        current_authority.mapping_generation = mapping_generation;
        current_authority.direct_binding_generation =
            AgxwDirectBindingMutationGenerationLocked(
                Adapter, Device->KmdProcess);
        current_authority.pfn_conflict_generation =
            AgxwDirectBindingPfnConflictGenerationLocked(Adapter);
        current_authority.shadow_lookup_generation =
            Adapter->AllocationShadowLookupGeneration;

        if (scratch != NULL &&
            &scratch->resolution == Storage &&
            scratch->cached_valid != 0u &&
            scratch->cached_stamp != 0u &&
            scratch->cached_stamp ==
                (uint64_t)Adapter->SubmitResolutionScratchEpoch &&
            scratch->cached_vm_id == Source->vm_id &&
            scratch->cached_ttbat_physical == Source->ttbat_physical &&
            scratch->cached_count <
                (AGXW_SUBMIT_RESOLUTION_LOAD_LIMIT * 3u) / 4u &&
            agxw_submit_publication_authority_matches(
                &scratch->cached_authority,
                &current_authority) == AGXW_SUBMIT_RESOLUTION_HIT) {
            next_stamp = (LONG64)scratch->cached_stamp;
            reuse_cached = TRUE;
        } else {
            next_stamp = InterlockedIncrement64(
                &Adapter->SubmitResolutionScratchEpoch);
            if (next_stamp <= 0) {
                agxw_submit_resolution_storage_reset(Storage);
                (VOID)InterlockedExchange64(
                    &Adapter->SubmitResolutionScratchEpoch, 1);
                next_stamp = 1;
            }
            if (scratch != NULL && &scratch->resolution == Storage) {
                scratch->cached_valid = 1u;
                scratch->cached_count = 0u;
                scratch->cached_vm_id = Source->vm_id;
                scratch->cached_ttbat_physical = Source->ttbat_physical;
                scratch->cached_stamp = (uint64_t)next_stamp;
                scratch->cached_authority = current_authority;
            }
        }
        if (agxw_submit_resolution_cache_begin(
                &Epoch->Cache, Storage, owner_storage,
                (uint64_t)next_stamp,
                vm_identity, mapping_generation, Source->ttbat_physical,
                Source->vm_id) != AGXW_SUBMIT_RESOLUTION_HIT) {
            if (scratch != NULL && &scratch->resolution == Storage)
                scratch->cached_valid = 0u;
            return STATUS_INVALID_DEVICE_STATE;
        }
        if (reuse_cached) {
            Epoch->Cache.count = scratch->cached_count;
            Epoch->Cache.occupancy_high_water = scratch->cached_count;
        }
    } else {
        Epoch->Cache.vm_identity = vm_identity;
        Epoch->Cache.mapping_generation = mapping_generation;
        Epoch->Cache.ttbat_physical = Source->ttbat_physical;
        Epoch->Cache.vm_id = Source->vm_id;
    }
    Adapter->SubmitActiveResolutionCache = &Epoch->Cache;
    Adapter->SubmitActiveUatWalkCache = &Epoch->WalkCache;
    if (AgxwDiagnosticsCountersEnabled(Adapter)) {
        (VOID)InterlockedIncrement64(
            &Adapter->SubmitVaCacheEpochStarts);
    }
    return STATUS_SUCCESS;
}

VOID AgxwSubmitResolutionEndLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _Inout_ PAGXW_SUBMIT_RESOLUTION_EPOCH Epoch)
{
    struct agxw_submit_resolution_cache *cache;

    if (Adapter == NULL || Epoch == NULL ||
        Adapter->SubmitActiveResolutionCache != &Epoch->Cache ||
        Adapter->SubmitActiveUatWalkCache != &Epoch->WalkCache)
        return;
    cache = &Epoch->Cache;
    if (Adapter->SubmitResolutionScratch != NULL &&
        &Adapter->SubmitResolutionScratch->resolution == cache->storage &&
        Adapter->SubmitResolutionScratch->cached_valid != 0u &&
        Adapter->SubmitResolutionScratch->cached_stamp == cache->stamp) {
        Adapter->SubmitResolutionScratch->cached_count = cache->count;
    }
    Adapter->SubmitActiveResolutionCache = NULL;
    Adapter->SubmitActiveUatWalkCache = NULL;
    if (AgxwDiagnosticsCountersEnabled(Adapter)) {
#define AGXW_ADD_VA_STAT(Target, Value) \
        (VOID)InterlockedExchangeAdd64(&(Adapter->Target), (LONG64)(Value))
        AGXW_ADD_VA_STAT(SubmitUatWalkCacheHits, Epoch->WalkCache.hits);
        AGXW_ADD_VA_STAT(SubmitUatWalkCacheMisses, Epoch->WalkCache.misses);
        AGXW_ADD_VA_STAT(SubmitVaCacheHits, cache->translation_hits);
        AGXW_ADD_VA_STAT(SubmitVaCacheMisses, cache->translation_misses);
        AGXW_ADD_VA_STAT(SubmitVaCacheBypasses, cache->translation_bypasses);
        AGXW_ADD_VA_STAT(SubmitVaCachePublishes, cache->translation_publishes);
        AGXW_ADD_VA_STAT(
            SubmitVaCacheLookupProbes, cache->translation_lookup_probes);
        AGXW_ADD_VA_STAT(
            SubmitVaCachePublishProbes, cache->translation_publish_probes);
        AGXW_ADD_VA_STAT(
            SubmitVaCacheLookupProbeExhaustions,
            cache->lookup_probe_exhaustions);
        AGXW_ADD_VA_STAT(
            SubmitVaCachePublishProbeExhaustions,
            cache->publish_probe_exhaustions);
        AGXW_ADD_VA_STAT(
            SubmitVaCacheLoadRejects, cache->load_cap_rejects);
        AGXW_ADD_VA_STAT(
            SubmitVaCacheCachedUnmappedHits, cache->cached_unmapped_hits);
        AGXW_ADD_VA_STAT(SubmitVaCacheExactWalks, cache->exact_walks);
        AGXW_ADD_VA_STAT(
            SubmitVaCacheDirectClassHits, cache->direct_class_hits);
        AGXW_ADD_VA_STAT(
            SubmitVaCacheDirectClassMisses, cache->direct_class_misses);
        AGXW_ADD_VA_STAT(
            SubmitVaCacheDirectClassBypasses,
            cache->direct_class_bypasses);
        AGXW_ADD_VA_STAT(
            SubmitVaCacheDirectClassPublishes,
            cache->direct_class_publishes);
        AGXW_ADD_VA_STAT(
            SubmitVaCacheDirectClassSlotValidations,
            cache->direct_class_slot_validations);
        AGXW_ADD_VA_STAT(
            SubmitVaCacheExactClassifies, cache->exact_classifies);
        AGXW_ADD_VA_STAT(
            SubmitOwnershipCacheHits, cache->owner_hits);
        AGXW_ADD_VA_STAT(
            SubmitOwnershipCacheMisses, cache->owner_misses);
        AGXW_ADD_VA_STAT(
            SubmitOwnershipCacheStale, cache->owner_stale);
        AGXW_ADD_VA_STAT(
            SubmitOwnershipCacheOverflows, cache->owner_bypasses);
        AGXW_ADD_VA_STAT(
            SubmitResolutionCacheBypassPages, cache->owner_bypasses);
#undef AGXW_ADD_VA_STAT
        AgxwSubmitPerfMaximum64(
            &Adapter->SubmitVaCacheMaxProbe,
            cache->translation_max_probe);
        AgxwSubmitPerfMaximum64(
            &Adapter->SubmitVaCacheOccupancyHighWater,
            cache->occupancy_high_water);
        (VOID)InterlockedIncrement64(&Adapter->SubmitVaCacheEpochEnds);
    }
    agxw_submit_resolution_cache_end(cache);
    RtlZeroMemory(&Epoch->WalkCache, sizeof(Epoch->WalkCache));
}

static NTSTATUS AgxwSubmitResolvePageLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const struct agxw_dma_copy_source *Source,
    _Inout_ struct ntasi_agx_uat_walk_cache *FallbackWalkCache,
    uint64_t GpuVa,
    _Out_ struct agxw_submit_va_resolution *Resolution,
    _Out_ struct agxw_submit_resolution_token *Token,
    _Out_ int *WalkStatus,
    _Out_ uint64_t *Physical,
    _Out_ uint64_t *Leaf)
{
    struct agxw_submit_resolution_cache *cache;
    struct ntasi_agx_uat_walk_cache *walk_cache;
    int cache_result;

    if (Resolution != NULL)
        RtlZeroMemory(Resolution, sizeof(*Resolution));
    if (Token != NULL)
        RtlZeroMemory(Token, sizeof(*Token));
    if (WalkStatus != NULL)
        *WalkStatus = NTASI_AGX_UAT_ERR_ARGUMENT;
    if (Physical != NULL)
        *Physical = 0u;
    if (Leaf != NULL)
        *Leaf = 0u;
    if (Adapter == NULL || Source == NULL || FallbackWalkCache == NULL ||
        Resolution == NULL || Token == NULL || WalkStatus == NULL ||
        Physical == NULL || Leaf == NULL ||
        (GpuVa & (NTASI_AGX_UAT_PAGE_SIZE - 1u)) != 0u)
        return STATUS_INVALID_PARAMETER;
    cache = Adapter->SubmitActiveResolutionCache;
    walk_cache = Adapter->SubmitActiveUatWalkCache != NULL
                     ? Adapter->SubmitActiveUatWalkCache
                     : FallbackWalkCache;
    if (cache != NULL && cache->storage != NULL) {
        cache_result = agxw_submit_resolution_lookup(
            cache, cache->vm_identity, cache->mapping_generation,
            Source->ttbat_physical, Source->vm_id, GpuVa,
            Resolution, Token);
        if (cache_result == AGXW_SUBMIT_RESOLUTION_HIT) {
            *WalkStatus = Resolution->walk_status;
            *Physical = Resolution->physical;
            *Leaf = Resolution->leaf;
            return STATUS_SUCCESS;
        }
        if (cache_result != AGXW_SUBMIT_RESOLUTION_MISS)
            return cache_result == AGXW_SUBMIT_RESOLUTION_ERR_STALE
                       ? STATUS_RETRY
                       : STATUS_INVALID_DEVICE_STATE;
    } else if (cache != NULL) {
        cache->translation_bypasses++;
    }
    if (cache != NULL)
        cache->exact_walks++;
    *WalkStatus = ntasi_agx_uat_walk_cached(
        &ntasi_agx_uat_params_g13g14, Source->read64,
        Source->context, Source->ttbat_physical, Source->vm_id,
        GpuVa, walk_cache, Physical, Leaf);
    Resolution->gpu_va = GpuVa;
    Resolution->physical = *Physical;
    Resolution->leaf = *Leaf;
    Resolution->walk_status = *WalkStatus;
    Resolution->direct_cache_class = AGXW_DIRECT_CACHE_UNKNOWN;
    if (cache != NULL && cache->storage != NULL && Token->valid != 0u &&
        Token->insertion_reserved != 0u &&
        (*WalkStatus == NTASI_AGX_UAT_OK ||
         *WalkStatus == NTASI_AGX_UAT_ERR_UNMAPPED)) {
        cache_result = agxw_submit_resolution_publish(
            cache, Resolution, Token);
        if (cache_result == AGXW_SUBMIT_RESOLUTION_ERR_STALE)
            return STATUS_RETRY;
        if (cache_result == AGXW_SUBMIT_RESOLUTION_ERR_ARGUMENT)
            return STATUS_INVALID_DEVICE_STATE;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS AgxwSubmitDirectClassifyCachedLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const struct agxw_dma_copy_source *Source,
    uint64_t GpuVa,
    _In_ const struct agxw_submit_va_resolution *Resolution,
    _In_ const struct agxw_submit_resolution_token *Token,
    _Out_ enum agxw_direct_cache_class *CacheClass)
{
    struct agxw_submit_resolution_cache *cache;
    NTSTATUS status;
    int cache_result;

    if (Adapter == NULL || Source == NULL || Resolution == NULL ||
        Token == NULL || CacheClass == NULL ||
        Resolution->walk_status != NTASI_AGX_UAT_OK)
        return STATUS_INVALID_PARAMETER;
    *CacheClass = AGXW_DIRECT_CACHE_UNKNOWN;
    cache = Adapter->SubmitActiveResolutionCache;
    if (cache != NULL && cache->storage != NULL && Token->valid != 0u) {
        cache_result = agxw_submit_resolution_lookup_direct_class(
            cache, Resolution, Token, CacheClass);
        if (cache_result == AGXW_SUBMIT_RESOLUTION_HIT)
            return STATUS_SUCCESS;
        if (cache_result != AGXW_SUBMIT_RESOLUTION_MISS)
            return cache_result == AGXW_SUBMIT_RESOLUTION_ERR_STALE
                       ? STATUS_RETRY
                       : STATUS_INVALID_DEVICE_STATE;
    } else if (cache != NULL) {
        cache->direct_class_bypasses++;
    }
    if (cache != NULL)
        cache->exact_classifies++;
    status = AgxwDirectBindingClassifyLocked(
        Adapter, Source->vm_id, GpuVa, Resolution->physical,
        CacheClass);
    if (NT_SUCCESS(status) && cache != NULL && cache->storage != NULL &&
        Token->valid != 0u) {
        cache_result = agxw_submit_resolution_publish_direct_class(
            cache, Resolution, Token, *CacheClass);
        if (cache_result == AGXW_SUBMIT_RESOLUTION_ERR_STALE)
            return STATUS_RETRY;
        if (cache_result == AGXW_SUBMIT_RESOLUTION_ERR_ARGUMENT)
            return STATUS_INVALID_DEVICE_STATE;
    }
    return status;
}

static NTSTATUS AgxwSubmitRetainWritebackRangeLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const struct agxw_dma_copy_source *Source,
    _Inout_ PAGXW_SUBMIT_BACKING Backing,
    uint64_t GpuVa, uint64_t Length,
    _Inout_ struct ntasi_agx_uat_walk_cache *WalkCache,
    _Inout_opt_ struct agxw_submit_resolution_cache *ResolutionCache,
    _Inout_opt_ uint64_t *VisitedPages)
{
    const uint64_t page_mask = NTASI_AGX_UAT_PAGE_SIZE - 1u;
    uint64_t end;
    uint64_t current;

    if (Adapter == NULL || Source == NULL || Backing == NULL ||
        WalkCache == NULL ||
        Length == 0u || GpuVa > UINT64_MAX - Length)
        return STATUS_INVALID_PARAMETER;
    end = GpuVa + Length;
    if (GpuVa < AGXW_VM_USER_START || end > AGXW_VM_USER_END ||
        (GpuVa < AGXW_VM_KERNEL_CARVEOUT_BASE +
                     AGXW_VM_KERNEL_CARVEOUT_SIZE &&
         AGXW_VM_KERNEL_CARVEOUT_BASE < end))
        return STATUS_ACCESS_VIOLATION;
    /* The caller owns one cache for the complete locked retention phase.
     * Keeping it across attachment ranges avoids re-reading TTBAT/L1/L2 at
     * every short-range boundary. The cached walker still reads the live leaf
     * for every page and keys each borrowed base by exact VM/L3 window. */
    current = GpuVa & ~page_mask;
    while (current < end) {
        struct agxw_submit_va_resolution resolution;
        struct agxw_submit_resolution_token token;
        uint64_t physical = 0u;
        uint64_t leaf = 0u;
        NTSTATUS status;
        int walk_status;

        status = AgxwSubmitResolvePageLocked(
            Adapter, Source, WalkCache, current, &resolution, &token,
            &walk_status, &physical, &leaf);
        if (!NT_SUCCESS(status))
            return status;

        if (VisitedPages != NULL)
            (*VisitedPages)++;

        if (walk_status != NTASI_AGX_UAT_OK) {
            AgxwSubmitDiagNoteWalkFailure(
                Adapter, AGXW_SUBMIT_WALK_SITE_RETAIN_WRITE, Source->vm_id, current);
            return STATUS_CONFLICTING_ADDRESSES;
        }
        /* Attachment records are the GPU write set. A readable mapping is
         * insufficient proof that firmware may modify it; reject the packet
         * before publication unless the live leaf grants GPU write access. */
        if ((ntasi_agx_uat_perm_gpu(leaf) & NTASI_AGX_UAT_PERM_W) == 0u)
            return STATUS_ACCESS_DENIED;
        status = AgxwQueueSubmitBackingRetainWritebackPhysicalCachedLocked(
            Adapter, Backing, physical, ResolutionCache,
            &resolution, &token);
        if (!NT_SUCCESS(status))
            return status;
        if (current > UINT64_MAX - NTASI_AGX_UAT_PAGE_SIZE)
            return STATUS_INTEGER_OVERFLOW;
        current += NTASI_AGX_UAT_PAGE_SIZE;
    }
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS AgxwSubmitRetainPrimaryWritesV6Locked(
    PAGXW_ADAPTER Adapter,
    PAGXW_DEVICE Device,
    const struct agxw_dma_copy_source *Source,
    const struct agxw_submit_private *Private,
    PAGXW_SUBMIT_BACKING Backing,
    struct ntasi_agx_uat_walk_cache *WalkCache,
    struct agxw_submit_resolution_cache *ResolutionCache)
{
    const struct agxw_submit_read_range *ranges;
    const uint64_t page_mask = (uint64_t)(NTASI_AGX_UAT_PAGE_SIZE - 1u);
    enum agxw_read_range_certificate_match match =
        AGXW_READ_RANGE_CERTIFICATE_INVALID;
    BOOLEAN certificate_ready;
    PAGXW_ALLOCATION pinned = NULL;
    uint32_t count = 0u;
    uint32_t index;

    if (Adapter == NULL || Device == NULL || Source == NULL ||
        Private == NULL || Backing == NULL || WalkCache == NULL)
        return STATUS_INVALID_PARAMETER;
    if (Private->version != AGXW_SUBMIT_PRIVATE_VERSION_V6)
        return STATUS_SUCCESS;
    ranges = agxw_submit_private_primary_writes(Private, &count);
    if (count == 0u)
        return STATUS_SUCCESS;
    if (ranges == NULL || Device->Adapter != Adapter ||
        Device->VmId != Source->vm_id)
        return STATUS_INVALID_PARAMETER;
    /* A retained read snapshot can bypass certificate preparation. Revalidate
     * the mapping, shadow and binding generations before using a direct proof. */
    certificate_ready = NT_SUCCESS(
        AgxwUserUatReadRangeCertificatePrepareLocked(
            Device, Source->ttbat_physical, &match));
    for (index = 0u; index < count; index++) {
        uint64_t current;
        uint64_t last_page;

        if (ranges[index].length == 0u)
            continue;
        if (ranges[index].gpu_va > UINT64_MAX - (ranges[index].length - 1u))
            return STATUS_INTEGER_OVERFLOW;
        /* If the whole range is already certified all-direct-WC in this VM's
         * ReadRangeCertificate table, it contains zero shadow or DirectScanout
         * shadow pages; skip walking thousands of non-shadow pages. */
        if (certificate_ready) {
            uint64_t proved_pages = 0u;
            if (NT_SUCCESS(AgxwUserUatReadRangeCertificateProveDirectRangeLocked(
                    Device, &ranges[index], &proved_pages)) &&
                proved_pages != 0u) {
                continue;
            }
        }
        current = ranges[index].gpu_va & ~page_mask;
        last_page =
            (ranges[index].gpu_va + ranges[index].length - 1u) & ~page_mask;
        /* Equal endpoint owners cannot prove the interior of a GPU VA
         * interval. Resolve every leaf, but reuse a pinned canonical owner
         * without taking and dropping another pair of references per page. */
        for (;;) {
            struct agxw_submit_va_resolution resolution;
            struct agxw_submit_resolution_token token;
            uint64_t physical = 0u;
            uint64_t leaf = 0u;
            int walk_status = NTASI_AGX_UAT_OK;
            NTSTATUS status = AgxwSubmitResolvePageLocked(
                Adapter, Source, WalkCache, current,
                &resolution, &token, &walk_status, &physical, &leaf);
            if (!NT_SUCCESS(status))
                return status;
            if (walk_status == NTASI_AGX_UAT_OK) {
                BOOLEAN is_canonical = FALSE;
                if (pinned != NULL) {
                    PAGXW_ALLOCATION owner = NULL;
                    SIZE_T page_index = 0u;

                    status = AgxwLookupAllocationShadowPhysicalCachedLocked(
                        Adapter, physical, ResolutionCache, &resolution,
                        &token, &owner, &page_index);
                    if (status != STATUS_NOT_FOUND && !NT_SUCCESS(status))
                        return status;
                    is_canonical = NT_SUCCESS(status) && owner == pinned;
                }
                if (!is_canonical) {
                    PAGXW_ALLOCATION allocation = NULL;

                    status = AgxwQueueSubmitBackingRetainPrimaryWritePhysicalExLocked(
                        Adapter, Backing, physical, &is_canonical,
                        &allocation, NULL);
                    if (!NT_SUCCESS(status))
                        return status;
                    pinned = is_canonical ? allocation : NULL;
                }
                if (!is_canonical &&
                    (ntasi_agx_uat_perm_gpu(leaf) & NTASI_AGX_UAT_PERM_W) != 0u) {
                    status =
                        AgxwQueueSubmitBackingRetainWritebackPhysicalCachedLocked(
                            Adapter, Backing, physical, ResolutionCache,
                            &resolution, &token);
                    if (!NT_SUCCESS(status))
                        return status;
                }
            }
            if (current == last_page)
                break;
            if (current > UINT64_MAX - NTASI_AGX_UAT_PAGE_SIZE)
                return STATUS_INTEGER_OVERFLOW;
            current += NTASI_AGX_UAT_PAGE_SIZE;
        }
    }
    return STATUS_SUCCESS;
}

NTSTATUS AgxwSubmitRetainAttachmentsWritebackLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ PAGXW_DEVICE Device,
    _In_ const struct agxw_dma_copy_source *Source,
    _In_ const struct ntasi_agx_submit_plan *Plan,
    _Inout_ PAGXW_SUBMIT_BACKING Backing,
    _Inout_ struct ntasi_agx_uat_walk_cache *WalkCache,
    _Inout_opt_ struct agxw_submit_resolution_cache *ResolutionCache)
{
    LARGE_INTEGER start;
    BOOLEAN measure;
    uint64_t visited_pages = 0u;
    uint32_t command_index;
    NTSTATUS result = STATUS_SUCCESS;

    if (Adapter == NULL || Device == NULL || Source == NULL || Plan == NULL ||
        Backing == NULL || WalkCache == NULL)
        return STATUS_INVALID_PARAMETER;
    if (ResolutionCache != NULL &&
        !AgxwUserUatSubmitEpochCurrentLocked(
            Device, ResolutionCache->vm_identity,
            ResolutionCache->mapping_generation)) {
        if (AgxwDiagnosticsCountersEnabled(Adapter)) {
            (VOID)InterlockedIncrement64(
                &Adapter->SubmitResolutionCacheEpochStale);
        }
        return STATUS_RETRY;
    }
    measure = AgxwDiagnosticsCountersEnabled(Adapter);
    start.QuadPart = measure ? KeQueryPerformanceCounter(NULL).QuadPart : 0;

    for (command_index = 0u;
         command_index < Plan->hardware_command_count; command_index++) {
        uint32_t set_index;

        for (set_index = 0u; set_index < 2u; set_index++) {
            const struct ntasi_agx_submit_attachment_set *set =
                &Plan->commands[command_index].attachments[set_index];
            uint32_t attachment_index;

            /* drm_asahi_attachment is explicitly the shader write set; its
             * flags are MBZ, not an unspecified access mode. Conservatively
             * retain every named page until this token completes. */
            if (set->count > NTASI_AGX_SUBMIT_MAX_ATTACHMENTS) {
                result = STATUS_INVALID_PARAMETER;
                goto finish;
            }
            for (attachment_index = 0u;
                 attachment_index < set->count; attachment_index++) {
                uint64_t length =
                    (uint64_t)set->items[attachment_index].cache_lines << 7;
                NTSTATUS status;

                if (length == 0u)
                    continue;
                status = AgxwSubmitRetainWritebackRangeLocked(
                    Adapter, Source, Backing,
                    set->items[attachment_index].address, length,
                    WalkCache, ResolutionCache,
                    measure ? &visited_pages : NULL);
                if (!NT_SUCCESS(status)) {
                    result = status;
                    goto finish;
                }
            }
        }
    }
finish:
    if (measure) {
        LARGE_INTEGER end = KeQueryPerformanceCounter(NULL);

        (void)InterlockedIncrement64(&Adapter->SubmitPerfWriteRetainCalls);
        (void)InterlockedExchangeAdd64(
            &Adapter->SubmitPerfWriteRetainPages, (LONG64)visited_pages);
        if (end.QuadPart >= start.QuadPart) {
            (void)InterlockedExchangeAdd64(
                &Adapter->SubmitPerfWriteRetainTicks,
                end.QuadPart - start.QuadPart);
        }
        AgxwPerfRecordQpcInterval(
            &Adapter->SubmitBackingStageCalls[
                AGXW_SUBMIT_BACKING_PERF_WRITE_RETENTION],
            &Adapter->SubmitBackingStageTicks[
                AGXW_SUBMIT_BACKING_PERF_WRITE_RETENTION],
            start, end);
    }
    return result;
}

static VOID AgxwSubmitObserveReadSetReuseLocked(
    _Inout_ PAGXW_ADAPTER Adapter, uint32_t VmId,
    uint64_t LogicalSignatureA, uint64_t LogicalSignatureB,
    uint32_t RangeCount, uint64_t Bytes,
    _In_ const struct agxw_submit_shadow_perf *Perf)
{
    uint64_t bit;
    BOOLEAN primed;

    if (Adapter == NULL || Perf == NULL || VmId >= AGXW_VM_CONTEXT_COUNT)
        return;
    bit = UINT64_C(1) << VmId;
    primed = (Adapter->SubmitReadSetValidVmMask & bit) != 0u;
    (void)InterlockedIncrement64(&Adapter->SubmitReadSetReuseSamples);
    if (!primed) {
        (void)InterlockedIncrement64(&Adapter->SubmitReadSetReusePrimed);
        Adapter->SubmitReadSetLogicalStreak[VmId] = 0u;
    } else if (
        Adapter->SubmitReadSetLastLogicalSignatureA[VmId] ==
                LogicalSignatureA &&
        Adapter->SubmitReadSetLastLogicalSignatureB[VmId] ==
                LogicalSignatureB) {
        uint32_t streak = Adapter->SubmitReadSetLogicalStreak[VmId];

        if (streak != UINT32_MAX)
            streak++;
        Adapter->SubmitReadSetLogicalStreak[VmId] = streak;
        (void)InterlockedIncrement64(&Adapter->SubmitReadSetLogicalMatches);
        (void)InterlockedExchangeAdd64(
            &Adapter->SubmitReadSetRepeatedRanges, (LONG64)RangeCount);
        (void)InterlockedExchangeAdd64(
            &Adapter->SubmitReadSetRepeatedPages, (LONG64)Perf->pages);
        (void)InterlockedExchangeAdd64(
            &Adapter->SubmitReadSetRepeatedDirectPages,
            (LONG64)Perf->direct_pages);
        (void)InterlockedExchangeAdd64(
            &Adapter->SubmitReadSetRepeatedShadowPages,
            (LONG64)Perf->shadow_pages);
        (void)InterlockedExchangeAdd64(
            &Adapter->SubmitReadSetRepeatedBytes, (LONG64)Bytes);
        AgxwSubmitPerfMaximum64(
            &Adapter->SubmitReadSetMaxLogicalStreak, streak);

        if (Adapter->SubmitReadSetLastBackingSignatureA[VmId] ==
                    Perf->backing_signature_a &&
            Adapter->SubmitReadSetLastBackingSignatureB[VmId] ==
                    Perf->backing_signature_b) {
            (void)InterlockedIncrement64(
                &Adapter->SubmitReadSetBackingMatches);
            (void)InterlockedExchangeAdd64(
                &Adapter->SubmitReadSetStableBackingPages,
                (LONG64)Perf->pages);
            (void)InterlockedExchangeAdd64(
                &Adapter->SubmitReadSetStableBackingDirectPages,
                (LONG64)Perf->direct_pages);
            (void)InterlockedExchangeAdd64(
                &Adapter->SubmitReadSetStableBackingShadowPages,
                (LONG64)Perf->shadow_pages);
        } else {
            (void)InterlockedIncrement64(
                &Adapter->SubmitReadSetBackingChanges);
        }
    } else {
        (void)InterlockedIncrement64(&Adapter->SubmitReadSetLogicalChanges);
        Adapter->SubmitReadSetLogicalStreak[VmId] = 0u;
    }

    Adapter->SubmitReadSetLastLogicalSignatureA[VmId] = LogicalSignatureA;
    Adapter->SubmitReadSetLastLogicalSignatureB[VmId] = LogicalSignatureB;
    Adapter->SubmitReadSetLastBackingSignatureA[VmId] =
        Perf->backing_signature_a;
    Adapter->SubmitReadSetLastBackingSignatureB[VmId] =
        Perf->backing_signature_b;
    Adapter->SubmitReadSetValidVmMask |= bit;
}

NTSTATUS AgxwSubmitSyncDeclaredReadSetLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const struct agxw_dma_copy_source *Source,
    _In_ const struct agxw_submit_private *Private,
    _In_ const AGXW_SUBMIT_BACKING *Backing,
    _Out_ BOOLEAN *AllPagesMapped)
{
    const struct agxw_submit_read_range *ranges;
    struct agxw_submit_shadow_perf perf;
    AGXW_SUBMIT_PUBLICATION_VIEW publication_view;
    AGXW_DIRECT_FLUSH_RUN local_flush_run;
    PAGXW_DIRECT_FLUSH_RUN flush_run;
    PAGXW_DEVICE device = NULL;
    enum agxw_wc_binding_certificate_match certificate_match =
        AGXW_WC_CERTIFICATE_INVALID;
    enum agxw_read_range_certificate_match range_certificate_match =
        AGXW_READ_RANGE_CERTIFICATE_INVALID;
    BOOLEAN certificate_enabled;
    BOOLEAN certificate_ready = FALSE;
    BOOLEAN certificate_any_hit = FALSE;
    BOOLEAN range_certificate_ready = FALSE;
    BOOLEAN range_certificate_any_hit = FALSE;
    BOOLEAN range_certificate_all_hit = TRUE;
    BOOLEAN publication_prepare_attempted = FALSE;
    BOOLEAN publication_ready = FALSE;
    BOOLEAN owns_flush_run;
    LARGE_INTEGER start;
    BOOLEAN measure;
    uint64_t bytes = 0u;
    uint64_t range_hit_pages = 0u;
    uint32_t range_hits = 0u;
    uint32_t range_lookups = 0u;
    uint64_t unmapped_pages = 0u;
    uint64_t logical_signature_a;
    uint64_t logical_signature_b;
    uint32_t read_range_count;
    uint32_t index;
    NTSTATUS result = STATUS_SUCCESS;

    if (AllPagesMapped != NULL)
        *AllPagesMapped = FALSE;
    if (Adapter == NULL || Source == NULL || Private == NULL ||
        Backing == NULL || AllPagesMapped == NULL)
        return STATUS_INVALID_PARAMETER;
    if (Private->version != AGXW_SUBMIT_PRIVATE_VERSION_V3 &&
        Private->version != AGXW_SUBMIT_PRIVATE_VERSION_V4 &&
        Private->version != AGXW_SUBMIT_PRIVATE_VERSION_V5 &&
        Private->version != AGXW_SUBMIT_PRIVATE_VERSION_V6)
        return STATUS_SUCCESS;
    if (Private->version == AGXW_SUBMIT_PRIVATE_VERSION_V5) {
        read_range_count = agxw_submit_private_clean_range_count(Private);
        ranges = agxw_submit_private_clean_ranges(Private);
    } else {
        read_range_count = agxw_submit_private_read_range_count(Private);
        ranges = agxw_submit_private_read_ranges(Private);
    }
    if ((Private->flags & AGXW_SUBMIT_READ_SET_COMPLETE) == 0u ||
        (Private->version == AGXW_SUBMIT_PRIVATE_VERSION_V5 &&
         (Private->flags & AGXW_SUBMIT_CLEAN_SET_COMPLETE) == 0u) ||
        read_range_count > AGXW_MAX_READ_RANGES_PER_SUBMIT ||
        (read_range_count != 0u && ranges == NULL))
        return STATUS_INVALID_PARAMETER;
    measure = AgxwDiagnosticsCountersEnabled(Adapter);
    RtlZeroMemory(&perf, sizeof(perf));
    RtlZeroMemory(&publication_view, sizeof(publication_view));
    logical_signature_a = UINT64_C(0x243f6a8885a308d3) ^
        ((uint64_t)Source->vm_id << 32) ^ read_range_count;
    logical_signature_b = UINT64_C(0x13198a2e03707344) ^
        ((uint64_t)read_range_count << 32) ^ Source->vm_id;
    perf.backing_signature_a = UINT64_C(0xa4093822299f31d0) ^
        ((uint64_t)Source->vm_id << 32);
    perf.backing_signature_b = UINT64_C(0x082efa98ec4e6c89) ^
        Source->vm_id;
    /* Join the submit-wide publisher when the caller owns one. Otherwise keep
     * the standalone contract used by diagnostics and compatibility callers.
     * One publisher spans declared, plan, and executable inputs, so a tail
     * from one class is not mapped and torn down merely because the next
     * class begins. */
    flush_run = Adapter->SubmitDirectFlushRun;
    owns_flush_run = flush_run == NULL;
    if (owns_flush_run) {
        AgxwDirectFlushRunBegin(Adapter, &local_flush_run, FALSE);
        flush_run = &local_flush_run;
    }
    start.QuadPart = measure ? KeQueryPerformanceCounter(NULL).QuadPart : 0;

    /* Range bytes are a small, exact key. Compute their logical accounting
     * before the certificate lookup so a hit preserves the old diagnostics
     * without touching any leaf or direct-binding slot. */
    for (index = 0u; index < read_range_count; index++) {
        if (measure) {
            AgxwSubmitSignatureAdd(
                &logical_signature_a, &logical_signature_b,
                ranges[index].gpu_va, ranges[index].length);
        }
        if ((uint64_t)MAXLONGLONG - bytes < ranges[index].length)
            bytes = (uint64_t)MAXLONGLONG;
        else
            bytes += ranges[index].length;
    }

    if (Source->vm_id != 0u && Source->vm_id < AGXW_VM_CONTEXT_COUNT)
        device = Adapter->UserDevices[Source->vm_id];
    certificate_enabled =
        (((Private->version == AGXW_SUBMIT_PRIVATE_VERSION_V5 ||
           Private->version == AGXW_SUBMIT_PRIVATE_VERSION_V6) &&
          agxw_submit_private_host_writes_released(Private)) ||
         (Adapter->Identity.gpu_generation == 13u &&
          (Private->version == AGXW_SUBMIT_PRIVATE_VERSION_V3 ||
           Private->version == AGXW_SUBMIT_PRIVATE_VERSION_V6))) &&
        read_range_count != 0u && device != NULL &&
        device->Magic == AGXW_DEVICE_MAGIC && device->Adapter == Adapter &&
        device->VmId == Source->vm_id && device->KmdProcess != NULL &&
        flush_run->PageCount == 0u && flush_run->CandidatePages == 0u &&
        flush_run->UniquePages == 0u && flush_run->DuplicatePages == 0u &&
        flush_run->OverflowPages == 0u &&
        flush_run->WriteCombinedPages == 0u;
    if (certificate_enabled) {
        NTSTATUS prepare_status;

        if (measure)
            (VOID)InterlockedIncrement64(
                &Adapter->WcBindingCertificateLookups);
        prepare_status = AgxwUserUatWcCertificatePrepareLocked(
            device, &certificate_match);
        certificate_ready = NT_SUCCESS(prepare_status);
        if (measure && certificate_ready) {
            if (certificate_match == AGXW_WC_CERTIFICATE_UAT_CHANGED ||
                certificate_match == AGXW_WC_CERTIFICATE_PROCESS_CHANGED) {
                (VOID)InterlockedIncrement64(
                    &Adapter->WcBindingCertificateUatEpochMisses);
            } else if (certificate_match ==
                       AGXW_WC_CERTIFICATE_BINDING_CHANGED) {
                (VOID)InterlockedIncrement64(
                    &Adapter->WcBindingCertificateBindingEpochMisses);
            }
        }
        if (!certificate_ready && measure)
            (VOID)InterlockedIncrement64(
                &Adapter->WcBindingCertificatePublishFailures);
    }
    if (certificate_enabled) {
        /* The RANGE certificate is the O(1) layer above the per-page WC
         * certificate: same binding authority plus the adapter-wide shadow
         * publish generation. Its prepare failing never blocks the submit;
         * every range then simply takes the layers below. */
        NTSTATUS range_prepare_status =
            AgxwUserUatReadRangeCertificatePrepareLocked(
                device, Source->ttbat_physical,
                &range_certificate_match);

        range_certificate_ready = NT_SUCCESS(range_prepare_status);
        if (measure && range_certificate_ready &&
            range_certificate_match ==
                AGXW_READ_RANGE_CERTIFICATE_SHADOW_CHANGED) {
            (VOID)InterlockedIncrement64(
                &Adapter->ReadRangeCertificateShadowEpochMisses);
        }
        if (!range_certificate_ready && measure)
            (VOID)InterlockedIncrement64(
                &Adapter->ReadRangeCertificatePublishFailures);
    }

    for (index = 0u; index < read_range_count; index++) {
        AGXW_DIRECT_RANGE_PUBLICATION publication;
        uint64_t pages_before = perf.pages;
        uint64_t direct_before = perf.direct_pages;
        uint64_t shadow_before = perf.shadow_pages;
        uint64_t unmapped_before = perf.unmapped_pages;
        uint64_t writeback_before = perf.writeback_pages;
        uint64_t write_combined_before = perf.write_combined_pages;
        ULONG staged_before = flush_run->PageCount;
        BOOLEAN publication_hit = FALSE;

        if (range_certificate_ready) {
            uint64_t range_pages = 0u;
            NTSTATUS range_status =
                AgxwUserUatReadRangeCertificateReplayRangeLocked(
                    device, &ranges[index], flush_run, &range_pages);

            if (measure)
                range_lookups++;
            if (NT_SUCCESS(range_status)) {
                /* The whole range replays in O(1): the census outcome was
                 * all-WC-direct and every authority that could change it is
                 * pinned by the key. Account exactly what the walk would
                 * have accounted; the run's one local publication barrier
                 * still covers these pages. */
                perf.pages += range_pages;
                perf.direct_pages += range_pages;
                perf.write_combined_pages += range_pages;
                range_certificate_any_hit = TRUE;
                if (measure) {
                    /* Deterministic per-range contribution keeps the reuse
                     * observer's backing signature stable across two warm
                     * submits, which is what it is measuring. */
                    AgxwSubmitSignatureAdd(
                        &perf.backing_signature_a,
                        &perf.backing_signature_b,
                        ranges[index].gpu_va ^ range_pages,
                        ranges[index].length);
                    range_hits++;
                    range_hit_pages += range_pages;
                }
                continue;
            }
            range_certificate_all_hit = FALSE;
            if (range_status != STATUS_NOT_FOUND) {
                /* Table integrity failed; it was already invalidated.
                 * Certification is over for this submit, the exact walk
                 * is not. */
                range_certificate_ready = FALSE;
                if (measure)
                    (VOID)InterlockedIncrement64(
                        &Adapter->ReadRangeCertificateStaleDrops);
            } else if (measure) {
                (VOID)InterlockedIncrement64(
                    &Adapter->ReadRangeCertificateMisses);
            }
        } else {
            range_certificate_all_hit = FALSE;
        }

        /* After a shadow publish retired the range table, the per-page WC
         * replay must sit out one submit: it does not consult the shadow
         * map, so only the exact census can prove the new shadow owner is
         * not inside these ranges -- and only the census can republish
         * range entries under the new shadow generation. */
        if (certificate_ready &&
            !(range_certificate_ready &&
              range_certificate_match ==
                  AGXW_READ_RANGE_CERTIFICATE_SHADOW_CHANGED)) {
            uint64_t replay_pages = 0u;
            NTSTATUS replay_status =
                AgxwUserUatWcCertificateReplayRangeLocked(
                    device, &ranges[index], flush_run,
                    &replay_pages);

            if (NT_SUCCESS(replay_status)) {
                perf.pages += replay_pages;
                perf.direct_pages += replay_pages;
                perf.write_combined_pages += replay_pages;
                certificate_any_hit = TRUE;
                if (measure) {
                    (VOID)InterlockedIncrement64(
                        &Adapter->WcBindingCertificateHitRanges);
                    (VOID)InterlockedExchangeAdd64(
                        &Adapter->WcBindingCertificateHitPages,
                        (LONG64)replay_pages);
                }
                continue;
            }
            if (measure) {
                (VOID)InterlockedIncrement64(
                    &Adapter->WcBindingCertificateRangeMisses);
                if (replay_status != STATUS_NOT_FOUND)
                    (VOID)InterlockedIncrement64(
                        &Adapter->WcBindingCertificatePublishFailures);
            }
            if (replay_status != STATUS_NOT_FOUND)
                certificate_ready = FALSE;
        }

        if (certificate_ready)
            flush_run->WcCertificateDevice = device;
        if ((Private->version == AGXW_SUBMIT_PRIVATE_VERSION_V5 ||
             Private->version == AGXW_SUBMIT_PRIVATE_VERSION_V6) &&
            agxw_submit_private_host_writes_released(Private)) {
            NTSTATUS publication_status = STATUS_NOT_FOUND;

            if (!publication_prepare_attempted) {
                publication_status =
                    AgxwQueueSubmitBackingPreparePublicationLocked(
                        Adapter, Backing, &publication_view);
                publication_prepare_attempted = TRUE;
                publication_ready = NT_SUCCESS(publication_status);
                if (!publication_ready &&
                    publication_status != STATUS_NOT_FOUND) {
                    flush_run->WcCertificateDevice = NULL;
                    result = publication_status;
                    break;
                }
            }
            if (publication_ready) {
                publication_status =
                    AgxwQueueSubmitPublicationStageRangeLocked(
                        Adapter, &publication_view,
                        ranges[index].gpu_va, ranges[index].length,
                        flush_run, &publication);
            }

            if (NT_SUCCESS(publication_status)) {
                perf.pages += publication.Pages;
                perf.direct_pages += publication.Pages;
                perf.writeback_pages += publication.WritebackPages;
                perf.write_combined_pages +=
                    publication.WriteCombinedPages;
                publication_hit = TRUE;
                if (measure) {
                    AgxwSubmitSignatureAdd(
                        &perf.backing_signature_a,
                        &perf.backing_signature_b,
                        ranges[index].gpu_va ^ publication.Pages,
                        ranges[index].length);
                }
            } else if (publication_status != STATUS_NOT_FOUND) {
                flush_run->WcCertificateDevice = NULL;
                result = publication_status;
                break;
            }
        }
        if (!publication_hit) {
            flush_run->ReadRangeCertDevice =
                range_certificate_ready ? device : NULL;
            NTSTATUS status = AgxwSubmitApplyAdvisoryShadowRangeLocked(
                Adapter, Source, ranges[index].gpu_va,
                ranges[index].length, AGXW_SUBMIT_SHADOW_SYNC_TO_GPU,
                &unmapped_pages, &perf, flush_run);

            flush_run->ReadRangeCertDevice = NULL;
            flush_run->WcCertificateDevice = NULL;
            if (!NT_SUCCESS(status)) {
                result = status;
                break;
            }
        }

        if (certificate_ready || range_certificate_ready) {
            BOOLEAN counters_monotonic =
                perf.pages >= pages_before &&
                perf.direct_pages >= direct_before &&
                perf.shadow_pages >= shadow_before &&
                perf.unmapped_pages >= unmapped_before &&
                perf.writeback_pages >= writeback_before &&
                perf.write_combined_pages >= write_combined_before;

            BOOLEAN eligible = counters_monotonic &&
                flush_run->PageCount == staged_before &&
                agxw_wc_binding_certificate_pages_eligible(
                    perf.pages - pages_before,
                    perf.direct_pages - direct_before,
                    perf.shadow_pages - shadow_before,
                    perf.unmapped_pages - unmapped_before,
                    perf.writeback_pages - writeback_before,
                    perf.write_combined_pages - write_combined_before);

            if (!eligible && measure && certificate_ready) {
                (VOID)InterlockedIncrement64(
                    &Adapter->WcBindingCertificateEligibilityRejects);
            }
            if (eligible && range_certificate_ready) {
                /* The exact census just proved this whole range all-WC
                 * direct under the current key snapshot; keep that proof
                 * so the next warm submit replays it in O(1). Publication
                 * is optional: failing it keeps the walk's result. */
                BOOLEAN range_inserted = FALSE;
                NTSTATUS range_publish_status =
                    AgxwUserUatReadRangeCertificatePublishRangeLocked(
                        device, &ranges[index],
                        perf.pages - pages_before, &range_inserted);

                if (NT_SUCCESS(range_publish_status)) {
                    if (measure && range_inserted) {
                        (VOID)InterlockedIncrement64(
                            &Adapter->ReadRangeCertificatePublishes);
                        AgxwSubmitPerfMaximum64(
                            &Adapter->
                                ReadRangeCertificateOccupancyHighWater,
                            AgxwUserUatReadRangeCertificateOccupancyLocked(
                                device));
                    }
                } else {
                    if (range_publish_status == STATUS_DATA_ERROR)
                        range_certificate_ready = FALSE;
                    if (measure)
                        (VOID)InterlockedIncrement64(
                            &Adapter->
                                ReadRangeCertificatePublishFailures);
                }
            }
        }
    }
    flush_run->WcCertificateDevice = NULL;
    if (measure && certificate_enabled) {
        /* Publish telemetry once per submit, also on partial failure. */
        if (range_lookups != 0u)
            (VOID)InterlockedExchangeAdd64(
                &Adapter->ReadRangeCertificateLookups, (LONG64)range_lookups);
        if (range_certificate_any_hit) {
            (VOID)InterlockedExchangeAdd64(
                &Adapter->ReadRangeCertificateHits, (LONG64)range_hits);
            (VOID)InterlockedExchangeAdd64(
                &Adapter->ReadRangeCertificateHitPages, (LONG64)range_hit_pages);
            (VOID)InterlockedIncrement64(
                &Adapter->ReadRangeCertificateSubmitHits);
            if (range_certificate_all_hit)
                (VOID)InterlockedIncrement64(
                    &Adapter->ReadRangeCertificateFullSubmitHits);
        }
        if (certificate_any_hit)
            (VOID)InterlockedIncrement64(
                &Adapter->WcBindingCertificateHits);
        else
            (VOID)InterlockedIncrement64(
                &Adapter->WcBindingCertificateMisses);
        if (flush_run->WcCertificatePublished)
            (VOID)InterlockedIncrement64(
                &Adapter->WcBindingCertificatePublishes);
        if (flush_run->WcCertificatePublishFailed)
            (VOID)InterlockedIncrement64(
                &Adapter->WcBindingCertificatePublishFailures);
    }
    /* Publish the tail even on failure: pages already staged were cleaned for
     * the device by contract, and leaving them unpublished would silently drop
     * maintenance the walk promised. */
    if (owns_flush_run) {
        NTSTATUS flush_status =
            AgxwDirectFlushRunFinish(Adapter, flush_run);

        if (NT_SUCCESS(result) && !NT_SUCCESS(flush_status))
            result = flush_status;
    }
    if (NT_SUCCESS(result))
        *AllPagesMapped = unmapped_pages == 0u;
    if (measure) {
        LARGE_INTEGER end = KeQueryPerformanceCounter(NULL);

        (void)InterlockedIncrement64(&Adapter->SubmitPerfReadSetCalls);
        (void)InterlockedExchangeAdd64(
            &Adapter->SubmitPerfReadSetRanges, read_range_count);
        (void)InterlockedExchangeAdd64(
            &Adapter->SubmitPerfReadSetBytes, (LONG64)bytes);
        (void)InterlockedExchangeAdd64(
            &Adapter->SubmitPerfReadSetPages, (LONG64)perf.pages);
        (void)InterlockedExchangeAdd64(
            &Adapter->SubmitPerfReadSetShadowPages,
            (LONG64)perf.shadow_pages);
        (void)InterlockedExchangeAdd64(
            &Adapter->SubmitPerfReadSetDirectPages,
            (LONG64)perf.direct_pages);
        (void)InterlockedExchangeAdd64(
            &Adapter->SubmitPerfReadSetUnmappedPages,
            (LONG64)perf.unmapped_pages);
        if (end.QuadPart >= start.QuadPart) {
            (void)InterlockedExchangeAdd64(
                &Adapter->SubmitPerfReadSetTicks,
                end.QuadPart - start.QuadPart);
        }
        if (NT_SUCCESS(result)) {
            AgxwSubmitObserveReadSetReuseLocked(
                Adapter, Source->vm_id,
                logical_signature_a, logical_signature_b,
                read_range_count, bytes, &perf);
        }
    }
    return result;
}

static NTSTATUS AgxwSubmitRetainReadRangeLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const struct agxw_dma_copy_source *Source,
    _Inout_ PAGXW_SUBMIT_BACKING Backing,
    uint64_t GpuVa, uint64_t Length,
    _Inout_ struct ntasi_agx_uat_walk_cache *WalkCache,
    _Inout_opt_ uint64_t *VisitedPages)
{
    const uint64_t page_mask = NTASI_AGX_UAT_PAGE_SIZE - 1u;
    uint64_t end;
    uint64_t current;

    if (Adapter == NULL || Source == NULL || Backing == NULL ||
        WalkCache == NULL ||
        Length == 0u || GpuVa > UINT64_MAX - Length)
        return STATUS_INVALID_PARAMETER;
    end = GpuVa + Length;
    if (GpuVa < AGXW_VM_USER_START || end > AGXW_VM_USER_END ||
        (GpuVa < AGXW_VM_KERNEL_CARVEOUT_BASE +
                     AGXW_VM_KERNEL_CARVEOUT_SIZE &&
         AGXW_VM_KERNEL_CARVEOUT_BASE < end))
        return STATUS_ACCESS_VIOLATION;
    current = GpuVa & ~page_mask;
    while (current < end) {
        struct agxw_submit_va_resolution resolution;
        struct agxw_submit_resolution_token token;
        uint64_t physical = 0u;
        uint64_t leaf = 0u;
        NTSTATUS status;
        int walk_status;

        status = AgxwSubmitResolvePageLocked(
            Adapter, Source, WalkCache, current, &resolution, &token,
            &walk_status, &physical, &leaf);
        if (!NT_SUCCESS(status))
            return status;

        if (VisitedPages != NULL)
            (*VisitedPages)++;

        if (walk_status == NTASI_AGX_UAT_ERR_UNMAPPED) {
            /* The UMD read declaration is a conservative whole-device
             * coherency census, not the command's validated fetch set.  A BO
             * may be retired after that census and before this callback.  We
             * hold DeviceLock here, so an unmapped leaf is a stable snapshot:
             * there is no page for firmware to read and no lifetime to retain.
             * Keep walking because a stale range can straddle other mappings.
             * Command-stream and attachment addresses remain fail-closed in
             * their strict validators. */
            if (AgxwDiagnosticsCountersEnabled(Adapter)) {
                (VOID)InterlockedIncrement(
                    &Adapter->SubmitDiagAdvisoryUnmappedCount);
            }
            if (current > UINT64_MAX - NTASI_AGX_UAT_PAGE_SIZE)
                return STATUS_INTEGER_OVERFLOW;
            current += NTASI_AGX_UAT_PAGE_SIZE;
            continue;
        }
        if (walk_status != NTASI_AGX_UAT_OK) {
            AgxwSubmitDiagNoteWalkFailure(
                Adapter, AGXW_SUBMIT_WALK_SITE_RETAIN_READ, Source->vm_id, current);
            return STATUS_CONFLICTING_ADDRESSES;
        }
        if ((ntasi_agx_uat_perm_gpu(leaf) & NTASI_AGX_UAT_PERM_R) == 0u)
            return STATUS_ACCESS_DENIED;
        status = AgxwQueueSubmitBackingRetainReadPhysicalLocked(
            Adapter, Backing, physical);
        if (!NT_SUCCESS(status))
            return status;
        if (current > UINT64_MAX - NTASI_AGX_UAT_PAGE_SIZE)
            return STATUS_INTEGER_OVERFLOW;
        current += NTASI_AGX_UAT_PAGE_SIZE;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS AgxwSubmitBuildReadSnapshotRangeLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const struct agxw_dma_copy_source *Source,
    _Inout_ PAGXW_READ_RETENTION_SNAPSHOT Snapshot,
    uint64_t GpuVa, uint64_t Length,
    _Inout_ struct ntasi_agx_uat_walk_cache *WalkCache)
{
    const uint64_t page_mask = NTASI_AGX_UAT_PAGE_SIZE - 1u;
    uint64_t end;
    uint64_t current;

    if (Adapter == NULL || Source == NULL || Snapshot == NULL ||
        WalkCache == NULL ||
        Length == 0u || GpuVa > UINT64_MAX - Length)
        return STATUS_INVALID_PARAMETER;
    end = GpuVa + Length;
    if (GpuVa < AGXW_VM_USER_START || end > AGXW_VM_USER_END ||
        (GpuVa < AGXW_VM_KERNEL_CARVEOUT_BASE +
                     AGXW_VM_KERNEL_CARVEOUT_SIZE &&
         AGXW_VM_KERNEL_CARVEOUT_BASE < end))
        return STATUS_ACCESS_VIOLATION;
    current = GpuVa & ~page_mask;
    while (current < end) {
        struct agxw_submit_va_resolution resolution;
        struct agxw_submit_resolution_token token;
        uint64_t physical = 0u;
        uint64_t leaf = 0u;
        NTSTATUS resolve_status;
        int walk_status;

        resolve_status = AgxwSubmitResolvePageLocked(
            Adapter, Source, WalkCache, current, &resolution, &token,
            &walk_status, &physical, &leaf);
        if (!NT_SUCCESS(resolve_status))
            return resolve_status;

        AgxwReadRetentionSnapshotNoteVisitedPageLocked(Snapshot);
        if (walk_status == NTASI_AGX_UAT_ERR_UNMAPPED) {
            if (AgxwDiagnosticsCountersEnabled(Adapter)) {
                (VOID)InterlockedIncrement(
                    &Adapter->SubmitDiagAdvisoryUnmappedCount);
            }
        } else if (walk_status != NTASI_AGX_UAT_OK) {
            AgxwSubmitDiagNoteWalkFailure(
                Adapter, AGXW_SUBMIT_WALK_SITE_RETAIN_READ,
                Source->vm_id, current);
            return STATUS_CONFLICTING_ADDRESSES;
        } else {
            NTSTATUS status;
            BOOLEAN retained_new = FALSE;
            BOOLEAN shadow_owned = FALSE;

            if ((ntasi_agx_uat_perm_gpu(leaf) &
                 NTASI_AGX_UAT_PERM_R) == 0u)
                return STATUS_ACCESS_DENIED;
            status = AgxwReadRetentionSnapshotVisitPhysicalCachedLocked(
                Adapter, Snapshot, physical,
                Adapter->SubmitActiveResolutionCache,
                &resolution, &token, &retained_new, &shadow_owned);
            if (!NT_SUCCESS(status))
                return status;
            if (!shadow_owned &&
                AgxwReadRetentionSnapshotPublicationPlanBuildingLocked(
                    Snapshot)) {
                enum agxw_direct_cache_class cache_class =
                    AGXW_DIRECT_CACHE_UNKNOWN;
                NTSTATUS plan_status =
                    AgxwSubmitDirectClassifyCachedLocked(
                        Adapter, Source, current, &resolution, &token,
                        &cache_class);

                if (NT_SUCCESS(plan_status)) {
                    plan_status =
                        AgxwReadRetentionSnapshotRecordDirectPageLocked(
                            Snapshot, current,
                            physical & ~page_mask, cache_class);
                }
                if (!NT_SUCCESS(plan_status)) {
                    /* The plan is optional. Exact final sync retains the same
                     * failure semantics if provenance cannot be captured. */
                    AgxwReadRetentionSnapshotAbandonPublicationPlanLocked(
                        Snapshot);
                }
            }
            if (retained_new && AgxwDiagnosticsCountersEnabled(Adapter)) {
                (VOID)InterlockedIncrement64(
                    &Adapter->SubmitPerfReadRetainRefs);
            }
        }
        if (current > UINT64_MAX - NTASI_AGX_UAT_PAGE_SIZE)
            return STATUS_INTEGER_OVERFLOW;
        current += NTASI_AGX_UAT_PAGE_SIZE;
    }
    return STATUS_SUCCESS;
}

NTSTATUS AgxwSubmitRetainDeclaredReadSetLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _Inout_ PAGXW_DEVICE Device,
    _In_ const struct agxw_dma_copy_source *Source,
    _In_ const struct agxw_submit_private *Private,
    _Inout_ PAGXW_SUBMIT_BACKING Backing,
    _Inout_ struct ntasi_agx_uat_walk_cache *WalkCache,
    _Inout_opt_ struct agxw_submit_resolution_cache *ResolutionCache)
{
    const struct agxw_submit_read_range *ranges;
    PAGXW_READ_RETENTION_SNAPSHOT snapshot = NULL;
    LARGE_INTEGER start;
    BOOLEAN measure;
    uint64_t visited_pages = 0u;
    uintptr_t vm_identity = 0u;
    uint64_t mapping_generation = 0u;
    uint32_t read_range_count;
    uint32_t index;
    NTSTATUS result = STATUS_SUCCESS;
    NTSTATUS lookup_status;
    BOOLEAN legacy_fallback = FALSE;
    BOOLEAN range_certificate_ready = FALSE;
    BOOLEAN snapshot_active = FALSE;

    if (Adapter == NULL || Device == NULL || Source == NULL ||
        Device->Adapter != Adapter || Device->VmId != Source->vm_id ||
        Private == NULL || Backing == NULL || WalkCache == NULL)
        return STATUS_INVALID_PARAMETER;
    if (Private->version != AGXW_SUBMIT_PRIVATE_VERSION_V3 &&
        Private->version != AGXW_SUBMIT_PRIVATE_VERSION_V4 &&
        Private->version != AGXW_SUBMIT_PRIVATE_VERSION_V5 &&
        Private->version != AGXW_SUBMIT_PRIVATE_VERSION_V6)
        return STATUS_SUCCESS;
    if (ResolutionCache != NULL &&
        !AgxwUserUatSubmitEpochCurrentLocked(
            Device, ResolutionCache->vm_identity,
            ResolutionCache->mapping_generation)) {
        if (AgxwDiagnosticsCountersEnabled(Adapter)) {
            (VOID)InterlockedIncrement64(
                &Adapter->SubmitResolutionCacheEpochStale);
        }
        return STATUS_RETRY;
    }
    read_range_count = agxw_submit_private_read_range_count(Private);
    ranges = agxw_submit_private_read_ranges(Private);
    measure = AgxwDiagnosticsCountersEnabled(Adapter);
    /* A direct first page does not exclude a primary later in the range.
     * Use the generation-keyed snapshot or the complete retention walk. */
    start.QuadPart = measure ? KeQueryPerformanceCounter(NULL).QuadPart : 0;
    if (measure)
        (VOID)InterlockedIncrement64(
            &Adapter->ReadRetentionCacheLookups);
    lookup_status = AgxwUserUatReadRetentionLookupLocked(
        Device, ranges, read_range_count, &vm_identity,
        &mapping_generation, &snapshot);
    if (ResolutionCache != NULL &&
        (NT_SUCCESS(lookup_status) || lookup_status == STATUS_NOT_FOUND) &&
        (vm_identity != ResolutionCache->vm_identity ||
         mapping_generation != ResolutionCache->mapping_generation)) {
        if (snapshot != NULL)
            AgxwReadRetentionSnapshotReleaseLocked(Adapter, snapshot);
        if (measure) {
            (VOID)InterlockedIncrement64(
                &Adapter->SubmitResolutionCacheEpochStale);
        }
        result = STATUS_RETRY;
        goto finish;
    }
    if (NT_SUCCESS(lookup_status)) {
        result = AgxwReadRetentionSnapshotAcquireSubmissionLocked(
            Adapter, snapshot);
        snapshot_active = NT_SUCCESS(result) ? TRUE : FALSE;
        if (NT_SUCCESS(result)) {
            result = AgxwQueueSubmitBackingAdoptReadSnapshotLocked(
                Backing, snapshot);
        }
        if (!NT_SUCCESS(result)) {
            if (snapshot != NULL) {
                if (snapshot_active) {
                    (VOID)AgxwReadRetentionSnapshotReleaseSubmissionLocked(
                        Adapter, snapshot);
                }
                AgxwReadRetentionSnapshotReleaseLocked(Adapter, snapshot);
            }
            if (measure) {
                (VOID)InterlockedIncrement64(
                    &Adapter->ReadRetentionCacheAcquireFailures);
            }
            goto finish;
        }
        snapshot_active = FALSE;
        if (measure) {
            (VOID)InterlockedIncrement64(
                &Adapter->ReadRetentionCacheHits);
            (VOID)InterlockedExchangeAdd64(
                &Adapter->ReadRetentionCacheHitRanges,
                (LONG64)read_range_count);
            (VOID)InterlockedExchangeAdd64(
                &Adapter->ReadRetentionCacheHitPages,
                (LONG64)AgxwReadRetentionSnapshotVisitedPagesLocked(
                    snapshot));
            (VOID)InterlockedExchangeAdd64(
                &Adapter->ReadRetentionCacheHitAllocations,
                (LONG64)AgxwReadRetentionSnapshotAllocationCountLocked(
                    snapshot));
        }
        snapshot = NULL;
        goto finish;
    }
    if (lookup_status != STATUS_NOT_FOUND) {
        result = lookup_status;
        goto finish;
    }
    if (measure)
        (VOID)InterlockedIncrement64(
            &Adapter->ReadRetentionCacheMisses);
    result = AgxwReadRetentionSnapshotCreateLocked(
        Adapter, vm_identity, mapping_generation,
        ranges, read_range_count, &snapshot);
    if (result == STATUS_INSUFFICIENT_RESOURCES) {
        legacy_fallback = TRUE;
    } else if (NT_SUCCESS(result)) {
        if (Private->version == AGXW_SUBMIT_PRIVATE_VERSION_V5 ||
            Private->version == AGXW_SUBMIT_PRIVATE_VERSION_V6) {
            NTSTATUS plan_status =
                AgxwReadRetentionSnapshotBeginPublicationPlanLocked(
                    snapshot,
                    AgxwDirectBindingMutationGenerationLocked(
                        Adapter, Device->KmdProcess),
                    AgxwDirectBindingPfnConflictGenerationLocked(Adapter),
                    Adapter->AllocationShadowLookupGeneration);

            /* Capture is optional. Allocation pressure, missing provenance,
             * or an oversized vector leaves retention intact and final sync
             * on its unchanged exact path. */
            AGXW_UNUSED(plan_status);
        }
        if (((((Private->version == AGXW_SUBMIT_PRIVATE_VERSION_V5 &&
                (Private->flags & AGXW_SUBMIT_CLEAN_SET_COMPLETE) != 0u) ||
               (Private->version == AGXW_SUBMIT_PRIVATE_VERSION_V6 &&
                (Private->flags & AGXW_SUBMIT_PRIMARY_WRITE_SET_COMPLETE) != 0u)) &&
              agxw_submit_private_host_writes_released(Private)) ||
             (Adapter->Identity.gpu_generation == 13u &&
              (Private->version == AGXW_SUBMIT_PRIVATE_VERSION_V3 ||
               Private->version == AGXW_SUBMIT_PRIVATE_VERSION_V6))) &&
            (Private->flags & AGXW_SUBMIT_READ_SET_COMPLETE) != 0u &&
            read_range_count != 0u) {
            enum agxw_read_range_certificate_match match_reason =
                AGXW_READ_RANGE_CERTIFICATE_INVALID;

            range_certificate_ready = NT_SUCCESS(
                AgxwUserUatReadRangeCertificatePrepareLocked(
                    Device, Source->ttbat_physical, &match_reason));
        }
        if (measure)
            (VOID)InterlockedIncrement64(
                &Adapter->ReadRetentionCacheBuilds);
        for (index = 0u; index < read_range_count; index++) {
            if (range_certificate_ready) {
                uint64_t certified_pages = 0u;
                NTSTATUS certificate_status =
                    AgxwUserUatReadRangeCertificateProveDirectRangeLocked(
                        Device, &ranges[index], &certified_pages);

                if (measure) {
                    (VOID)InterlockedIncrement64(
                        &Adapter->
                            ReadRetentionRangeCertificateLookups);
                }
                if (NT_SUCCESS(certificate_status)) {
                    result =
                        AgxwReadRetentionSnapshotBindShadowGenerationLocked(
                            snapshot,
                            Adapter->AllocationShadowLookupGeneration);
                    if (!NT_SUCCESS(result))
                        break;
                    AgxwReadRetentionSnapshotNoteVisitedPagesLocked(
                        snapshot, certified_pages);
                    if (measure) {
                        (VOID)InterlockedIncrement64(
                            &Adapter->
                                ReadRetentionRangeCertificateHits);
                        (VOID)InterlockedExchangeAdd64(
                            &Adapter->
                                ReadRetentionRangeCertificateHitPages,
                            (LONG64)certified_pages);
                    }
                    continue;
                }
                if (certificate_status == STATUS_NOT_FOUND) {
                    if (measure) {
                        (VOID)InterlockedIncrement64(
                            &Adapter->
                                ReadRetentionRangeCertificateMisses);
                    }
                } else {
                    range_certificate_ready = FALSE;
                    if (measure) {
                        (VOID)InterlockedIncrement64(
                            &Adapter->
                                ReadRetentionRangeCertificateStaleDrops);
                    }
                }
            }
            result = AgxwSubmitBuildReadSnapshotRangeLocked(
                Adapter, Source, snapshot, ranges[index].gpu_va,
                ranges[index].length, WalkCache);
            if (!NT_SUCCESS(result))
                break;
        }
        if (NT_SUCCESS(result) &&
            AgxwReadRetentionSnapshotPublicationPlanBuildingLocked(
                snapshot)) {
            NTSTATUS seal_status =
                AgxwReadRetentionSnapshotSealPublicationPlanLocked(
                    snapshot);

            if (!NT_SUCCESS(seal_status))
                AgxwReadRetentionSnapshotAbandonPublicationPlanLocked(
                    snapshot);
        }
        if (result == STATUS_INSUFFICIENT_RESOURCES) {
            legacy_fallback = TRUE;
        } else if (NT_SUCCESS(result)) {
            result = AgxwReadRetentionSnapshotAcquireSubmissionLocked(
                Adapter, snapshot);
            snapshot_active = NT_SUCCESS(result) ? TRUE : FALSE;
            if (NT_SUCCESS(result)) {
                result = AgxwUserUatReadRetentionPublishLocked(
                    Device, snapshot, ranges, read_range_count);
            }
            if (NT_SUCCESS(result)) {
                result = AgxwQueueSubmitBackingAdoptReadSnapshotLocked(
                    Backing, snapshot);
            }
            if (NT_SUCCESS(result)) {
                visited_pages =
                    AgxwReadRetentionSnapshotVisitedPagesLocked(snapshot);
                if (measure) {
                    (VOID)InterlockedIncrement64(
                        &Adapter->ReadRetentionCachePublishes);
                }
                snapshot = NULL;
                snapshot_active = FALSE;
                goto finish;
            }
        }
    }
    if (snapshot != NULL) {
        if (snapshot_active) {
            if (AgxwReadRetentionSnapshotReleaseSubmissionLocked(
                    Adapter, snapshot) != STATUS_SUCCESS) {
                result = STATUS_INVALID_DEVICE_STATE;
                goto finish;
            }
            snapshot_active = FALSE;
        }
        AgxwReadRetentionSnapshotReleaseLocked(Adapter, snapshot);
        snapshot = NULL;
    }
    if (!legacy_fallback) {
        if (measure)
            (VOID)InterlockedIncrement64(
                &Adapter->ReadRetentionCacheBuildFailures);
        goto finish;
    }
    result = STATUS_SUCCESS;
    if (measure)
        (VOID)InterlockedIncrement64(
            &Adapter->ReadRetentionCacheLegacyFallbacks);
    for (index = 0u; index < read_range_count; index++) {
        NTSTATUS status = AgxwSubmitRetainReadRangeLocked(
            Adapter, Source, Backing, ranges[index].gpu_va,
            ranges[index].length, WalkCache,
            measure ? &visited_pages : NULL);

        if (!NT_SUCCESS(status)) {
            result = status;
            break;
        }
    }
finish:
    if (measure) {
        LARGE_INTEGER end = KeQueryPerformanceCounter(NULL);

        (void)InterlockedIncrement64(&Adapter->SubmitPerfReadRetainCalls);
        (void)InterlockedExchangeAdd64(
            &Adapter->SubmitPerfReadRetainPages, (LONG64)visited_pages);
        if (end.QuadPart >= start.QuadPart) {
            (void)InterlockedExchangeAdd64(
                &Adapter->SubmitPerfReadRetainTicks,
                end.QuadPart - start.QuadPart);
        }
        AgxwPerfRecordQpcInterval(
            &Adapter->SubmitBackingStageCalls[
                AGXW_SUBMIT_BACKING_PERF_READ_RETENTION],
            &Adapter->SubmitBackingStageTicks[
                AGXW_SUBMIT_BACKING_PERF_READ_RETENTION],
            start, end);
    }
    return result;
}

VOID AgxwSubmitCountAttachmentWriteSet(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const struct ntasi_agx_submit_plan *Plan)
{
    LONG64 count = 0;
    LONG64 bytes = 0;
    uint32_t command_index;

    if (Adapter == NULL || Plan == NULL)
        return;
    for (command_index = 0u;
         command_index < Plan->hardware_command_count; command_index++) {
        uint32_t set_index;

        for (set_index = 0u; set_index < 2u; set_index++) {
            const struct ntasi_agx_submit_attachment_set *set =
                &Plan->commands[command_index].attachments[set_index];
            uint32_t index;

            for (index = 0u; index < set->count; index++) {
                uint64_t length =
                    (uint64_t)set->items[index].cache_lines << 7;

                if (count != MAXLONGLONG)
                    count++;
                if (length <= (uint64_t)(MAXLONGLONG - bytes))
                    bytes += (LONG64)length;
                else
                    bytes = MAXLONGLONG;
            }
        }
    }
    if (!AgxwDiagnosticsCountersEnabled(Adapter))
        return;
    (VOID)InterlockedExchangeAdd64(
        &Adapter->AllocationShadowAttachmentCount, count);
    (VOID)InterlockedExchangeAdd64(
        &Adapter->AllocationShadowAttachmentBytes, bytes);
}

static uint32_t AgxwSubmitDiagFirstNonzero(
    _In_ const struct ntasi_agx_submission_binding *Binding)
{
    const uint8_t *bytes;
    uint64_t index;

    if (Binding == NULL || Binding->cpu_address == 0u || Binding->size == 0u)
        return UINT32_MAX - 1u;
    bytes = (const uint8_t *)(uintptr_t)Binding->cpu_address;
    for (index = 0u; index < Binding->size && index <= UINT32_MAX; index++) {
        if (bytes[index] != 0u)
            return (uint32_t)index;
    }
    return UINT32_MAX;
}

static VOID AgxwSubmitDiagCaptureRenderBlock(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const struct agxw_dma_copy_source *Source,
    uint32_t BlockIndex, uint64_t Dva, uint32_t DeclaredWords,
    _Out_writes_opt_(AGXW_RENDER_DIAG_BLOCK_WORDS) uint32_t *CapturedWords)
{
    uint32_t words[AGXW_RENDER_DIAG_BLOCK_WORDS];
    uint64_t physical = 0u;
    uint64_t leaf = 0u;
    uint32_t index;
    int walk_status = NTASI_AGX_UAT_ERR_ARGUMENT;
    int copy_status = AGXW_DMA_COPY_ERR_ARGUMENT;

    if (Adapter == NULL || Source == NULL ||
        BlockIndex >= AGXW_RENDER_DIAG_BLOCK_COUNT)
        return;
    /* One UAT walk plus a 32-word GPU read per block, and the render paths ask
     * for up to twenty of them per submission.  CapturedWords is diagnostics-
     * only at every call site, so refusing here changes nothing functional --
     * but zero it anyway rather than hand a caller an uninitialised array. */
    if (!AgxwSubmitDiagCaptureAllowed(Adapter)) {
        if (CapturedWords != NULL)
            RtlZeroMemory(CapturedWords, sizeof(words));
        return;
    }
    RtlZeroMemory(words, sizeof(words));
    if (Dva != 0u) {
        walk_status = ntasi_agx_uat_walk(
            &ntasi_agx_uat_params_g13g14, Source->read64,
            Source->context, Source->ttbat_physical, Source->vm_id,
            Dva, &physical, &leaf);
        copy_status = agxw_dma_copy_from_gpu(
            Source, Dva, words, sizeof(words), NULL);
    }
    AgxwSubmitDiagStore64(
        &Adapter->SubmitRenderBlockDvaLow[BlockIndex],
        &Adapter->SubmitRenderBlockDvaHigh[BlockIndex], Dva);
    (void)InterlockedExchange(
        &Adapter->SubmitRenderBlockWalkStatus[BlockIndex],
        (LONG)walk_status);
    AgxwSubmitDiagStore64(
        &Adapter->SubmitRenderBlockPhysicalLow[BlockIndex],
        &Adapter->SubmitRenderBlockPhysicalHigh[BlockIndex],
        walk_status == NTASI_AGX_UAT_OK ? physical : 0u);
    AgxwSubmitDiagStore64(
        &Adapter->SubmitRenderBlockLeafLow[BlockIndex],
        &Adapter->SubmitRenderBlockLeafHigh[BlockIndex],
        walk_status == NTASI_AGX_UAT_OK ? leaf : 0u);
    (void)InterlockedExchange(
        &Adapter->SubmitRenderBlockCopyStatus[BlockIndex],
        (LONG)copy_status);
    (void)InterlockedExchange(
        &Adapter->SubmitRenderBlockDeclaredWords[BlockIndex],
        (LONG)DeclaredWords);
    for (index = 0u; index < AGXW_RENDER_DIAG_BLOCK_WORDS; index++)
        (void)InterlockedExchange(
            &Adapter->SubmitRenderBlockWord[BlockIndex][index],
            (LONG)words[index]);
    if (CapturedWords != NULL)
        RtlCopyMemory(CapturedWords, words, sizeof(words));
}

/* Slot 19 was reserved for exactly this kind of bounded pre-publication
 * discriminator. Its first 16 words are the VidMm source alias and its last
 * 16 words are the native fallback CPU backing at the same byte offset. */
static VOID AgxwSubmitDiagCaptureShadowCompareLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const struct agxw_dma_copy_source *Source,
    uint64_t Dva)
{
    uint32_t words[AGXW_RENDER_DIAG_BLOCK_WORDS];
    uint64_t physical = 0u;
    uint64_t leaf = 0u;
    uint64_t source_physical = 0u;
    uint32_t index;
    int walk_status = NTASI_AGX_UAT_ERR_ARGUMENT;
    NTSTATUS copy_status = STATUS_INVALID_PARAMETER;

    if (Adapter == NULL || Source == NULL)
        return;
    /* A UAT walk plus two 16-word reads (VidMm alias and native shadow). */
    if (!AgxwSubmitDiagCaptureAllowed(Adapter))
        return;
    RtlZeroMemory(words, sizeof(words));
    if (Dva != 0u) {
        walk_status = ntasi_agx_uat_walk(
            &ntasi_agx_uat_params_g13g14, Source->read64,
            Source->context, Source->ttbat_physical, Source->vm_id,
            Dva, &physical, &leaf);
        if (walk_status == NTASI_AGX_UAT_OK) {
            copy_status =
                AgxwCaptureAllocationShadowSourceForDiagnosticsLocked(
                    Adapter, physical, words, &words[16],
                    16u * sizeof(uint32_t), &source_physical);
        }
    }
    AgxwSubmitDiagStore64(
        &Adapter->SubmitRenderBlockDvaLow[19],
        &Adapter->SubmitRenderBlockDvaHigh[19], Dva);
    (void)InterlockedExchange(
        &Adapter->SubmitRenderBlockWalkStatus[19], (LONG)walk_status);
    AgxwSubmitDiagStore64(
        &Adapter->SubmitRenderBlockPhysicalLow[19],
        &Adapter->SubmitRenderBlockPhysicalHigh[19], source_physical);
    AgxwSubmitDiagStore64(
        &Adapter->SubmitRenderBlockLeafLow[19],
        &Adapter->SubmitRenderBlockLeafHigh[19],
        walk_status == NTASI_AGX_UAT_OK ? leaf : 0u);
    (void)InterlockedExchange(
        &Adapter->SubmitRenderBlockCopyStatus[19], (LONG)copy_status);
    (void)InterlockedExchange(
        &Adapter->SubmitRenderBlockDeclaredWords[19],
        AGXW_RENDER_DIAG_BLOCK_WORDS);
    for (index = 0u; index < AGXW_RENDER_DIAG_BLOCK_WORDS; index++) {
        (void)InterlockedExchange(
            &Adapter->SubmitRenderBlockWord[19][index],
            (LONG)words[index]);
    }
}

static uint32_t AgxwSubmitDiagUscShaderOffsetN(
    _In_reads_(WordCount) const uint32_t *Words, SIZE_T WordCount)
{
    const uint8_t *bytes;
    const SIZE_T byte_count = WordCount * sizeof(uint32_t);
    SIZE_T offset = 0u;

    if (Words == NULL || WordCount == 0u)
        return 0u;
    bytes = (const uint8_t *)Words;
    while (offset < byte_count) {
        SIZE_T command_size;

        switch (bytes[offset]) {
        case 0x0d: /* USC Shader, 48 bits; code is the trailing u32. */
            if (byte_count - offset >= 6u) {
                uint32_t code;

                RtlCopyMemory(&code, bytes + offset + 2u, sizeof(code));
                return code;
            }
            return 0u;
        case 0x1d: /* Uniform */
        case 0x3d: /* Uniform high */
        case 0x9d: /* Sampler */
        case 0xdd: /* Texture */
        case 0x38: /* Preshader */
            command_size = 8u;
            break;
        case 0x4d: /* Shared */
        case 0x8d: /* Registers */
        case 0x58: /* Fragment properties */
            command_size = 4u;
            break;
        case 0x88: /* No preshader */
            command_size = 2u;
            break;
        default:
            return 0u;
        }
        if (command_size > byte_count - offset)
            return 0u;
        offset += command_size;
    }
    return 0u;
}

static uint32_t AgxwSubmitDiagUscShaderOffset(
    _In_reads_(AGXW_RENDER_DIAG_BLOCK_WORDS) const uint32_t *Words)
{
    return AgxwSubmitDiagUscShaderOffsetN(Words, AGXW_RENDER_DIAG_BLOCK_WORDS);
}

static uint32_t AgxwSubmitDiagUscUniformBuffers(
    _In_reads_(AGXW_RENDER_DIAG_BLOCK_WORDS) const uint32_t *Words,
    _Out_writes_(2) uint64_t Buffer[2])
{
    const uint8_t *bytes;
    const SIZE_T byte_count = AGXW_RENDER_DIAG_BLOCK_WORDS * sizeof(uint32_t);
    SIZE_T offset = 0u;
    uint32_t count = 0u;

    if (Words == NULL || Buffer == NULL)
        return 0u;
    Buffer[0] = 0u;
    Buffer[1] = 0u;
    bytes = (const uint8_t *)Words;
    while (offset < byte_count) {
        SIZE_T command_size;

        switch (bytes[offset]) {
        case 0x1d: /* Uniform */
        case 0x3d: /* Uniform high */
            command_size = 8u;
            if (command_size <= byte_count - offset && count < 2u) {
                uint64_t raw;

                RtlCopyMemory(&raw, bytes + offset, sizeof(raw));
                Buffer[count++] =
                    ((raw >> 26) & ((UINT64_C(1) << 38) - 1u)) << 2;
            }
            break;
        case 0x9d: /* Sampler */
        case 0xdd: /* Texture */
        case 0x38: /* Preshader */
            command_size = 8u;
            break;
        case 0x4d: /* Shared */
        case 0x8d: /* Registers */
        case 0x58: /* Fragment properties */
            command_size = 4u;
            break;
        case 0x88: /* No preshader */
            command_size = 2u;
            break;
        case 0x0d: /* Shader terminates the control stream. */
            return count;
        default:
            return count;
        }
        if (command_size > byte_count - offset)
            return count;
        offset += command_size;
    }
    return count;
}

static uint64_t AgxwSubmitDiagUscTextureBuffer(
    _In_reads_(AGXW_RENDER_DIAG_BLOCK_WORDS) const uint32_t *Words)
{
    uint32_t count = 0u;

    return AgxwSubmitDiagUscTextureRange(Words, &count);
}

static uint64_t AgxwSubmitDiagUscTextureRangeN(
    _In_reads_(WordCount) const uint32_t *Words, SIZE_T WordCount,
    _Out_ uint32_t *Count)
{
    const uint8_t *bytes;
    const SIZE_T byte_count = WordCount * sizeof(uint32_t);
    SIZE_T offset = 0u;

    if (Count == NULL)
        return 0u;
    *Count = 0u;
    if (Words == NULL || WordCount == 0u)
        return 0u;
    bytes = (const uint8_t *)Words;
    while (offset < byte_count) {
        SIZE_T command_size;

        switch (bytes[offset]) {
        case 0xdd: /* Texture/PBE descriptor array. */
            command_size = 8u;
            if (command_size <= byte_count - offset) {
                uint64_t raw;

                RtlCopyMemory(&raw, bytes + offset, sizeof(raw));
                *Count = (uint32_t)((raw >> 20) & UINT64_C(0x7f));
                return ((raw >> 27) &
                        ((UINT64_C(1) << 36) - UINT64_C(1))) << 3;
            }
            return 0u;
        case 0x1d: /* Uniform */
        case 0x3d: /* Uniform high */
        case 0x9d: /* Sampler */
        case 0x38: /* Preshader */
            command_size = 8u;
            break;
        case 0x4d: /* Shared */
        case 0x8d: /* Registers */
        case 0x58: /* Fragment properties */
            command_size = 4u;
            break;
        case 0x88: /* No preshader */
            command_size = 2u;
            break;
        case 0x0d: /* Shader terminates the control stream. */
        default:
            return 0u;
        }
        if (command_size > byte_count - offset)
            return 0u;
        offset += command_size;
    }
    return 0u;
}

static uint64_t AgxwSubmitDiagUscTextureRange(
    _In_reads_(AGXW_RENDER_DIAG_BLOCK_WORDS) const uint32_t *Words,
    _Out_ uint32_t *Count)
{
    return AgxwSubmitDiagUscTextureRangeN(
        Words, AGXW_RENDER_DIAG_BLOCK_WORDS, Count);
}

static uint64_t AgxwSubmitDiagPbeTarget(
    _In_reads_(AGXW_RENDER_DIAG_BLOCK_WORDS) const uint32_t *Words)
{
    uint64_t raw;

    if (Words == NULL)
        return 0u;
    RtlCopyMemory(&raw, (const uint8_t *)Words + 8u, sizeof(raw));
    return (raw & ((UINT64_C(1) << 36) - UINT64_C(1))) << 4;
}

static uint32_t AgxwSubmitDiagFragmentPipelineOffset(
    _In_reads_(AGXW_RENDER_DIAG_BLOCK_WORDS) const uint32_t *Words)
{
    uint32_t header;
    uint32_t at = 1u;
    uint32_t bit;

    if (Words == NULL)
        return 0u;
    header = Words[0];
    for (bit = 0u; bit <= 8u; bit++) {
        if ((header & (UINT32_C(1) << bit)) != 0u)
            at++;
    }
    if ((header & (UINT32_C(1) << 10)) != 0u)
        at += 2u;
    if ((header & (UINT32_C(1) << 11)) != 0u)
        at += 1u + 6u * (((header >> 12) & 0xfu) + 1u);
    for (bit = 16u; bit <= 22u; bit++) {
        if (bit != 20u && (header & (UINT32_C(1) << bit)) != 0u)
            at++;
    }
    if ((header & (UINT32_C(1) << 23)) == 0u ||
        at + 1u >= AGXW_RENDER_DIAG_BLOCK_WORDS)
        return 0u;
    return Words[at + 1u] & ~UINT32_C(0x3f);
}

static uint32_t AgxwSubmitDiagFragmentCfBindingsOffset(
    _In_reads_(AGXW_RENDER_DIAG_BLOCK_WORDS) const uint32_t *Words)
{
    uint32_t header;
    uint32_t at = 1u;
    uint32_t bit;

    if (Words == NULL)
        return 0u;
    header = Words[0];
    for (bit = 0u; bit <= 8u; bit++) {
        if ((header & (UINT32_C(1) << bit)) != 0u)
            at++;
    }
    if ((header & (UINT32_C(1) << 10)) != 0u)
        at += 2u;
    if ((header & (UINT32_C(1) << 11)) != 0u)
        at += 1u + 6u * (((header >> 12) & 0xfu) + 1u);
    for (bit = 16u; bit <= 22u; bit++) {
        if (bit != 20u && (header & (UINT32_C(1) << bit)) != 0u)
            at++;
    }
    if ((header & (UINT32_C(1) << 23)) == 0u ||
        at + 2u >= AGXW_RENDER_DIAG_BLOCK_WORDS)
        return 0u;
    return Words[at + 2u] & ~UINT32_C(0x3);
}

static uint32_t AgxwSubmitDiagStampAdvance(uint32_t Stamp, uint32_t Count)
{
    while (Count-- != 0u)
        Stamp = ntasi_agx_stamp_next(Stamp);
    return Stamp;
}

static uint32_t AgxwSubmitDiagRenderRingRole(
    _In_ const struct ntasi_agx_submission_binding_set *Bindings,
    uint16_t CommandIndex, uint64_t Dva)
{
    static const uint16_t roles[] = {
        NTASI_AGX_MEMORY_EXPLICIT_VDM_BARRIER,
        NTASI_AGX_MEMORY_EXPLICIT_CDM_BARRIER,
        NTASI_AGX_MEMORY_INIT_BUFFER,
        NTASI_AGX_MEMORY_VERTEX_WORK,
    };
    struct ntasi_agx_submission_binding binding;
    uint32_t index;

    if (Bindings == NULL || Dva == 0u)
        return 0u;
    for (index = 0u; index < ARRAYSIZE(roles); index++) {
        RtlZeroMemory(&binding, sizeof(binding));
        if (ntasi_agx_submission_binding_find(
                Bindings, CommandIndex, roles[index], &binding) ==
                NTASI_AGX_SUBMISSION_BINDINGS_OK &&
            binding.dva == Dva)
            return roles[index];
    }
    return 0u;
}

static VOID AgxwSubmitDiagCaptureRenderTopologyLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const struct ntasi_agx_submit_plan *Plan,
    _In_ const struct ntasi_agx_submission_memory_plan *Memory,
    _In_ const struct ntasi_agx_submission_binding_set *Bindings,
    _In_ const struct agxw_submit_transaction *Transaction,
    uint32_t CommandIndex, uint64_t SchedulerFence,
    uint32_t InitPredictionValid, uint32_t InitPredicted,
    uint64_t ActualInitMask)
{
    const struct ntasi_agx_submit_hw_command *command;
    uint32_t index;

    if (Adapter == NULL || Plan == NULL || Memory == NULL ||
        Bindings == NULL || Transaction == NULL ||
        CommandIndex >= Plan->hardware_command_count ||
        CommandIndex >= Memory->command_count)
        return;
    command = &Plan->commands[CommandIndex];
    (void)InterlockedExchange(
        &Adapter->SubmitRenderPlanCommandIndex, (LONG)CommandIndex);
    (void)InterlockedExchange(
        &Adapter->SubmitRenderPlanExplicitBarrierMask,
        (LONG)command->explicit_barrier_mask);
    for (index = 0u; index < AGXW_RENDER_DIAG_BARRIER_KIND_COUNT; index++) {
        uint32_t source_pipe = index == 0u ? 1u : 2u;
        uint32_t source_slot = NTASI_AGX_QUEUE_NO_SLOT;
        uint32_t source_target = 0u;
        uint32_t driver_stamp = 0u;
        uint32_t firmware_stamp = 0u;
        NTSTATUS stamp_status = STATUS_NOT_FOUND;

        (void)InterlockedExchange(
            &Adapter->SubmitRenderPlanExplicitBarrierIndex[index],
            (LONG)command->explicit_barrier_index[index]);
        (void)InterlockedExchange(
            &Adapter->SubmitRenderBarrierSourceOwnerQueue[index],
            (LONG)Transaction->reservation.queue_id);
        (void)InterlockedExchange(
            &Adapter->SubmitRenderBarrierSourceOwnerGeneration[index],
            (LONG)Transaction->reservation.queue_generation);
        (void)InterlockedExchange(
            &Adapter->SubmitRenderBarrierSourcePipe[index],
            (LONG)source_pipe);
        if ((command->explicit_barrier_mask & (1u << index)) != 0u) {
            uint16_t source_index =
                command->explicit_barrier_index[index];

            if (source_index == 0u) {
                if (Transaction->reservation.prior_event_valid[index]) {
                    source_slot =
                        Transaction->reservation.prior_event_slot[index];
                    source_target =
                        Transaction->reservation.prior_event_stamp[index];
                }
            } else {
                source_slot =
                    Transaction->reservation.event_slot[source_pipe];
                source_target = AgxwSubmitDiagStampAdvance(
                    Transaction->reservation.start_stamp[source_pipe],
                    source_index);
            }
            if (source_slot < NTASI_AGX_EVENT_SLOT_COUNT) {
                stamp_status = AgxwQueueDiagReadEventStampPairLocked(
                    Adapter, source_slot, &driver_stamp, &firmware_stamp);
            } else {
                stamp_status = STATUS_DEVICE_CONFIGURATION_ERROR;
            }
        }
        (void)InterlockedExchange(
            &Adapter->SubmitRenderBarrierSourceSlot[index],
            (LONG)source_slot);
        (void)InterlockedExchange(
            &Adapter->SubmitRenderBarrierSourceTargetStamp[index],
            (LONG)source_target);
        (void)InterlockedExchange(
            &Adapter->SubmitRenderBarrierSourceStampStatus[index],
            (LONG)stamp_status);
        (void)InterlockedExchange(
            &Adapter->SubmitRenderBarrierSourceDriverStamp[index],
            (LONG)driver_stamp);
        (void)InterlockedExchange(
            &Adapter->SubmitRenderBarrierSourceFirmwareStamp[index],
            (LONG)firmware_stamp);
        (void)InterlockedExchange(
            &Adapter->SubmitRenderBarrierDestinationPipe[index],
            (LONG)(((command->explicit_barrier_mask & (1u << index)) != 0u) ?
                0u : UINT32_MAX));
        (void)InterlockedExchange(
            &Adapter->SubmitRenderBarrierDestinationSlot[index],
            (LONG)(((command->explicit_barrier_mask & (1u << index)) != 0u) ?
                Transaction->reservation.event_slot[0] :
                NTASI_AGX_QUEUE_NO_SLOT));
        (void)InterlockedExchange(
            &Adapter->SubmitRenderBarrierDestinationStartStamp[index],
            (LONG)Transaction->reservation.start_stamp[0]);
        (void)InterlockedExchange(
            &Adapter->SubmitRenderBarrierDestinationTargetStamp[index],
            (LONG)Transaction->reservation.target_stamp[0]);
        (void)InterlockedExchange(
            &Adapter->SubmitRenderBarrierDestinationBarrierStamp[index],
            (LONG)Transaction->materialized.commands[CommandIndex].stamp[0]);
    }
    (void)InterlockedExchange(
        &Adapter->SubmitRenderInitPredictionValid,
        (LONG)InitPredictionValid);
    (void)InterlockedExchange(
        &Adapter->SubmitRenderInitPredicted, (LONG)InitPredicted);
    AgxwSubmitDiagStore64(
        &Adapter->SubmitRenderInitActualMaskLow,
        &Adapter->SubmitRenderInitActualMaskHigh, ActualInitMask);
    (void)InterlockedExchange(
        &Adapter->SubmitRenderInitEmitted,
        Memory->commands[CommandIndex].emit_init_buffer ? 1 : 0);
    for (index = 0u; index < NTASI_AGX_QUEUE_PIPE_COUNT; index++) {
        (void)InterlockedExchange(
            &Adapter->SubmitRenderReservedRingCount[index],
            (LONG)Transaction->reservation.command_count[index]);
        (void)InterlockedExchange(
            &Adapter->SubmitRenderMaterializedRingCount[index],
            (LONG)Transaction->materialized.ring_count[index]);
    }
    for (index = 0u;
         index < AGXW_RENDER_DIAG_VERTEX_RING_HEAD_COUNT; index++) {
        uint64_t dva = index < Transaction->materialized.ring_count[0] ?
            Transaction->materialized.ring_dva[0][index] : 0u;

        (void)InterlockedExchange(
            &Adapter->SubmitRenderVertexRingRole[index],
            (LONG)AgxwSubmitDiagRenderRingRole(
                Bindings, (uint16_t)CommandIndex, dva));
        AgxwSubmitDiagStore64(
            &Adapter->SubmitRenderVertexRingDvaLow[index],
            &Adapter->SubmitRenderVertexRingDvaHigh[index], dva);
    }
    AgxwSubmitDiagStore64(
        &Adapter->SubmitRenderSchedulerFenceLow,
        &Adapter->SubmitRenderSchedulerFenceHigh, SchedulerFence);
}

VOID AgxwSubmitDiagCaptureRenderMaterializedLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const struct agxw_dma_copy_source *Source,
    _In_ const AGXW_SUBMIT_CONTEXT_VIEW *View,
    _In_ const struct ntasi_agx_submit_plan *Plan,
    _In_ const struct ntasi_agx_submission_memory_plan *Memory,
    _Inout_ PAGXW_SUBMIT_BACKING Backing,
    _In_ const struct agxw_submit_transaction *Transaction,
    uint64_t SchedulerFence, uint32_t InitPredictionValid,
    uint32_t InitPredicted, uint64_t ActualInitMask)
{
    static const uint16_t zero_role[AGXW_RENDER_DIAG_ZERO_ROLE_COUNT] = {
        NTASI_AGX_MEMORY_CONTROL_WORD,
        NTASI_AGX_MEMORY_USER_BUFFER,
        NTASI_AGX_MEMORY_TVB_TILEMAP,
        NTASI_AGX_MEMORY_TVB_HEAPMETA,
        NTASI_AGX_MEMORY_RENDER_PREEMPT,
        NTASI_AGX_MEMORY_CLUSTER_TILEMAPS,
        NTASI_AGX_MEMORY_CLUSTER_META,
    };
    struct ntasi_agx_submission_binding vertex_work;
    struct ntasi_agx_submission_binding fragment_work;
    struct ntasi_agx_submission_binding vertex_micro;
    struct ntasi_agx_submission_binding fragment_micro;
    struct ntasi_agx_submission_binding scene;
    struct ntasi_agx_submission_binding tilemap;
    struct ntasi_agx_submission_binding heapmeta;
    struct ntasi_agx_submission_binding preempt;
    struct ntasi_agx_submission_binding binding;
    const struct ntasi_agx_submission_binding_set *bindings;
    const struct ntasi_kmd_uapi_cmd_render *render = NULL;
    const struct ntasi_agx_submission_command_memory *command_memory = NULL;
    uint64_t pointer[AGXW_RENDER_DIAG_POINTER_COUNT];
    uint64_t pipeline_dva = 0u;
    uint64_t fragment_pipeline_dva = 0u;
    uint64_t ppp_dva[3] = { 0u, 0u, 0u };
    uint32_t ppp_words[3] = { 0u, 0u, 0u };
    uint32_t pipeline_word[AGXW_RENDER_DIAG_BLOCK_WORDS];
    uint32_t bg_pipeline_word[AGXW_RENDER_DIAG_BLOCK_WORDS];
    uint32_t eot_pipeline_word[AGXW_RENDER_DIAG_BLOCK_WORDS];
    uint32_t fragment_pipeline_word[AGXW_RENDER_DIAG_BLOCK_WORDS];
    uint32_t ppp2_word[AGXW_RENDER_DIAG_BLOCK_WORDS];
    uint32_t eot_pbe_word[AGXW_RENDER_DIAG_BLOCK_WORDS];
    uint32_t vdm_word[AGXW_RENDER_DIAG_VDM_WORDS];
    uint64_t vertex_uniform[2] = { 0u, 0u };
    uint64_t fragment_uniform[2] = { 0u, 0u };
    uint32_t command_index = 0u;
    uint32_t index;
    int copy_status;

    if (Adapter == NULL || Source == NULL || View == NULL || Plan == NULL ||
        Memory == NULL || Backing == NULL || Transaction == NULL)
        return;
    /* The single most expensive capture in the driver: ~250 words across the
     * VDM stream, six pipeline/PBE roles and both work/micro heads, plus the
     * render topology tail.  Gating this also gates every nested
     * AgxwSubmitDiagCaptureRenderBlock and the topology record. */
    if (!AgxwSubmitDiagCaptureAllowed(Adapter))
        return;
    for (index = 0u; index < Plan->hardware_command_count; index++) {
        if (Plan->commands[index].cmd_type == NTASI_KMD_UAPI_CMD_RENDER) {
            command_index = index;
            render = &Plan->commands[index].payload.render;
            break;
        }
    }
    if (render == NULL || command_index >= Memory->command_count)
        return;
    command_memory = &Memory->commands[command_index];
    bindings = AgxwQueueSubmitBackingBindingsLocked(Backing);
    if (bindings == NULL)
        return;

    RtlZeroMemory(&vertex_work, sizeof(vertex_work));
    RtlZeroMemory(&fragment_work, sizeof(fragment_work));
    RtlZeroMemory(&vertex_micro, sizeof(vertex_micro));
    RtlZeroMemory(&fragment_micro, sizeof(fragment_micro));
    RtlZeroMemory(&scene, sizeof(scene));
    RtlZeroMemory(&tilemap, sizeof(tilemap));
    RtlZeroMemory(&heapmeta, sizeof(heapmeta));
    RtlZeroMemory(&preempt, sizeof(preempt));
    if (ntasi_agx_submission_binding_find(
            bindings, (uint16_t)command_index,
            NTASI_AGX_MEMORY_VERTEX_WORK, &vertex_work) !=
            NTASI_AGX_SUBMISSION_BINDINGS_OK ||
        ntasi_agx_submission_binding_find(
            bindings, (uint16_t)command_index,
            NTASI_AGX_MEMORY_FRAGMENT_WORK, &fragment_work) !=
            NTASI_AGX_SUBMISSION_BINDINGS_OK ||
        ntasi_agx_submission_binding_find(
            bindings, (uint16_t)command_index,
            NTASI_AGX_MEMORY_VERTEX_MICROSEQ, &vertex_micro) !=
            NTASI_AGX_SUBMISSION_BINDINGS_OK ||
        ntasi_agx_submission_binding_find(
            bindings, (uint16_t)command_index,
            NTASI_AGX_MEMORY_FRAGMENT_MICROSEQ, &fragment_micro) !=
            NTASI_AGX_SUBMISSION_BINDINGS_OK ||
        ntasi_agx_submission_binding_find(
            bindings, (uint16_t)command_index,
            NTASI_AGX_MEMORY_SCENE, &scene) !=
            NTASI_AGX_SUBMISSION_BINDINGS_OK ||
        ntasi_agx_submission_binding_find(
            bindings, (uint16_t)command_index,
            NTASI_AGX_MEMORY_TVB_TILEMAP, &tilemap) !=
            NTASI_AGX_SUBMISSION_BINDINGS_OK ||
        ntasi_agx_submission_binding_find(
            bindings, (uint16_t)command_index,
            NTASI_AGX_MEMORY_TVB_HEAPMETA, &heapmeta) !=
            NTASI_AGX_SUBMISSION_BINDINGS_OK ||
        ntasi_agx_submission_binding_find(
            bindings, (uint16_t)command_index,
            NTASI_AGX_MEMORY_RENDER_PREEMPT, &preempt) !=
            NTASI_AGX_SUBMISSION_BINDINGS_OK)
        return;

    /* This used to be a first-render-only record.  That made every desktop
     * TDR after the first frame opaque: retained restart rebuilt the queue
     * store before a debugger could recover the failing work item.  Publish
     * zero while replacing the complete record, then publish the exact
     * rolling submit generation last.  DeviceLock serializes writers; a
     * crash therefore preserves either a complete latest render or the
     * explicit zero/incomplete sentinel. */
    (void)InterlockedExchange(&Adapter->SubmitRenderGeneration, 0);
    KeMemoryBarrier();

    (void)InterlockedExchange(
        &Adapter->SubmitRenderVmId, (LONG)View->VmId);
    (void)InterlockedExchange(
        &Adapter->SubmitRenderQueueId, (LONG)View->ContextId);
    (void)InterlockedExchange(
        &Adapter->SubmitRenderPipeMask,
        (LONG)Transaction->reservation.pipe_mask);
    for (index = 0u; index < 3u; index++) {
        (void)InterlockedExchange(
            &Adapter->SubmitRenderEventSlot[index],
            (LONG)Transaction->reservation.event_slot[index]);
        (void)InterlockedExchange(
            &Adapter->SubmitRenderStartStamp[index],
            (LONG)Transaction->reservation.start_stamp[index]);
        (void)InterlockedExchange(
            &Adapter->SubmitRenderTargetStamp[index],
            (LONG)Transaction->reservation.target_stamp[index]);
    }
    (void)InterlockedExchange(
        &Adapter->SubmitRenderFlags, (LONG)render->flags);
    (void)InterlockedExchange(
        &Adapter->SubmitRenderIspZlsPixels,
        (LONG)render->isp_zls_pixels);
    AgxwSubmitDiagStore64(
        &Adapter->SubmitRenderVdmBaseLow,
        &Adapter->SubmitRenderVdmBaseHigh,
        render->vdm_ctrl_stream_base);
    (void)InterlockedExchange(
        &Adapter->SubmitRenderVertexHelperBinary,
        (LONG)render->vertex_helper.binary);
    (void)InterlockedExchange(
        &Adapter->SubmitRenderVertexHelperCfg,
        (LONG)render->vertex_helper.cfg);
    AgxwSubmitDiagStore64(
        &Adapter->SubmitRenderVertexHelperDataLow,
        &Adapter->SubmitRenderVertexHelperDataHigh,
        render->vertex_helper.data);
    (void)InterlockedExchange(
        &Adapter->SubmitRenderFragmentHelperBinary,
        (LONG)render->fragment_helper.binary);
    (void)InterlockedExchange(
        &Adapter->SubmitRenderFragmentHelperCfg,
        (LONG)render->fragment_helper.cfg);
    AgxwSubmitDiagStore64(
        &Adapter->SubmitRenderFragmentHelperDataLow,
        &Adapter->SubmitRenderFragmentHelperDataHigh,
        render->fragment_helper.data);
    (void)InterlockedExchange(
        &Adapter->SubmitRenderBgUsc, (LONG)render->bg.usc);
    (void)InterlockedExchange(
        &Adapter->SubmitRenderBgRsrcSpec, (LONG)render->bg.rsrc_spec);
    (void)InterlockedExchange(
        &Adapter->SubmitRenderEotUsc, (LONG)render->eot.usc);
    (void)InterlockedExchange(
        &Adapter->SubmitRenderEotRsrcSpec, (LONG)render->eot.rsrc_spec);
    (void)InterlockedExchange(
        &Adapter->SubmitRenderPartialBgUsc,
        (LONG)render->partial_bg.usc);
    (void)InterlockedExchange(
        &Adapter->SubmitRenderPartialBgRsrcSpec,
        (LONG)render->partial_bg.rsrc_spec);
    (void)InterlockedExchange(
        &Adapter->SubmitRenderPartialEotUsc,
        (LONG)render->partial_eot.usc);
    (void)InterlockedExchange(
        &Adapter->SubmitRenderPartialEotRsrcSpec,
        (LONG)render->partial_eot.rsrc_spec);
    AgxwSubmitDiagStore64(
        &Adapter->SubmitRenderDepthBaseLow,
        &Adapter->SubmitRenderDepthBaseHigh, render->depth.base);
    (void)InterlockedExchange(
        &Adapter->SubmitRenderDepthStride, (LONG)render->depth.stride);
    AgxwSubmitDiagStore64(
        &Adapter->SubmitRenderStencilBaseLow,
        &Adapter->SubmitRenderStencilBaseHigh, render->stencil.base);
    (void)InterlockedExchange(
        &Adapter->SubmitRenderStencilStride, (LONG)render->stencil.stride);
    AgxwSubmitDiagStore64(
        &Adapter->SubmitRenderZlsCtrlLow,
        &Adapter->SubmitRenderZlsCtrlHigh, render->zls_ctrl);
    (void)InterlockedExchange(
        &Adapter->SubmitRenderWidthPx, (LONG)render->width_px);
    (void)InterlockedExchange(
        &Adapter->SubmitRenderHeightPx, (LONG)render->height_px);
    (void)InterlockedExchange(
        &Adapter->SubmitRenderLayers, (LONG)render->layers);
    (void)InterlockedExchange(
        &Adapter->SubmitRenderSamples, (LONG)render->samples);
    (void)InterlockedExchange(
        &Adapter->SubmitRenderSampleSizeB, (LONG)render->sample_size_B);
    AgxwSubmitDiagStore64(
        &Adapter->SubmitRenderUscBaseLow,
        &Adapter->SubmitRenderUscBaseHigh, View->UscExecBase);
    (void)InterlockedExchange(
        &Adapter->SubmitRenderTvbBlockCount,
        (LONG)View->Buffer.tvb_block_count);
    (void)InterlockedExchange(
        &Adapter->SubmitRenderClustering,
        command_memory->tile_info.clustering ? 1 : 0);
    (void)InterlockedExchange(
        &Adapter->SubmitRenderTileCount,
        (LONG)command_memory->tile_info.tiles);
    (void)InterlockedExchange(
        &Adapter->SubmitRenderTilesX,
        (LONG)command_memory->tile_info.tiles_x);
    (void)InterlockedExchange(
        &Adapter->SubmitRenderTilesY,
        (LONG)command_memory->tile_info.tiles_y);

    pointer[0] = render->vdm_ctrl_stream_base;
    pointer[1] = View->UscExecBase + render->vertex_helper.binary;
    pointer[2] = View->UscExecBase + render->fragment_helper.binary;
    pointer[3] = View->UscExecBase + (render->bg.usc & ~UINT32_C(7));
    pointer[4] = View->UscExecBase + (render->eot.usc & ~UINT32_C(7));
    pointer[5] = View->UscExecBase +
                 (render->partial_bg.usc & ~UINT32_C(7));
    pointer[6] = View->UscExecBase +
                 (render->partial_eot.usc & ~UINT32_C(7));
    pointer[7] = render->vertex_helper.data;
    pointer[8] = render->fragment_helper.data;
    pointer[9] = render->sampler_heap;
    pointer[10] = render->depth.base;
    pointer[11] = render->stencil.base;
    pointer[12] = scene.dva;
    pointer[13] = tilemap.dva;
    pointer[14] = heapmeta.dva;
    pointer[15] = preempt.dva;
    for (index = 0u; index < AGXW_RENDER_DIAG_POINTER_COUNT; index++) {
        uint64_t physical = 0u;
        uint64_t leaf = 0u;
        int walk_status = NTASI_AGX_UAT_ERR_ARGUMENT;

        if (pointer[index] != 0u)
            walk_status = ntasi_agx_uat_walk(
                &ntasi_agx_uat_params_g13g14, Source->read64,
                Source->context, Source->ttbat_physical, Source->vm_id,
                pointer[index], &physical, &leaf);
        AgxwSubmitDiagStore64(
            &Adapter->SubmitRenderPointerDvaLow[index],
            &Adapter->SubmitRenderPointerDvaHigh[index], pointer[index]);
        (void)InterlockedExchange(
            &Adapter->SubmitRenderPointerWalkStatus[index],
            (LONG)walk_status);
        AgxwSubmitDiagStore64(
            &Adapter->SubmitRenderPointerPhysicalLow[index],
            &Adapter->SubmitRenderPointerPhysicalHigh[index],
            walk_status == NTASI_AGX_UAT_OK ? physical : 0u);
    }

    RtlZeroMemory(vdm_word, sizeof(vdm_word));
    copy_status = agxw_dma_copy_from_gpu(
        Source, render->vdm_ctrl_stream_base,
        vdm_word, sizeof(vdm_word), NULL);
    (void)InterlockedExchange(
        &Adapter->SubmitRenderVdmCopyStatus, (LONG)copy_status);
    for (index = 0u; index < AGXW_RENDER_DIAG_VDM_WORDS; index++)
        (void)InterlockedExchange(
            &Adapter->SubmitRenderVdmWord[index], (LONG)vdm_word[index]);
    if (copy_status == AGXW_DMA_COPY_OK) {
        uint32_t ppp_count = 0u;

        for (index = 0u; index < AGXW_RENDER_DIAG_VDM_WORDS; index++) {
            uint32_t header = vdm_word[index];

            if ((header >> 29) == 2u && (header & (1u << 2)) != 0u) {
                uint32_t at = index + 1u;
                uint32_t payload_words = 0u;
                uint64_t offset;

                if ((header & (1u << 0)) != 0u) {
                    at++;
                    payload_words++;
                }
                if ((header & (1u << 1)) != 0u) {
                    at++;
                    payload_words++;
                }
                if (at < AGXW_RENDER_DIAG_VDM_WORDS) {
                    offset = (uint64_t)(vdm_word[at] & ~UINT32_C(0x3f));
                    if (offset != 0u && View->UscExecBase <= UINT64_MAX - offset)
                        pipeline_dva = View->UscExecBase + offset;
                }
                if ((header & (1u << 2)) != 0u)
                    payload_words++;
                if ((header & (1u << 3)) != 0u)
                    payload_words++;
                if ((header & (1u << 4)) != 0u)
                    payload_words++;
                if ((header & (1u << 5)) != 0u)
                    payload_words++;
                if ((header & (1u << 7)) != 0u)
                    payload_words++;
                if (payload_words < AGXW_RENDER_DIAG_VDM_WORDS - index)
                    index += payload_words;
                continue;
            }
            if ((header >> 29) == 0u &&
                ((header >> 8) & 0xffu) != 0u &&
                index + 1u < AGXW_RENDER_DIAG_VDM_WORDS &&
                ppp_count < 3u) {
                ppp_dva[ppp_count] =
                    ((uint64_t)(header & 0xffu) << 32) |
                    (uint64_t)vdm_word[index + 1u];
                ppp_words[ppp_count] = (header >> 8) & 0xffu;
                ppp_count++;
                index++;
            }
        }
    }
    AgxwSubmitDiagCaptureRenderBlock(
        Adapter, Source, 0u, pipeline_dva,
        AGXW_RENDER_DIAG_BLOCK_WORDS, pipeline_word);
    AgxwSubmitDiagCaptureRenderBlock(
        Adapter, Source, 1u,
        View->UscExecBase +
            (uint64_t)(render->bg.usc & ~UINT32_C(7)),
        AGXW_RENDER_DIAG_BLOCK_WORDS, bg_pipeline_word);
    AgxwSubmitDiagCaptureRenderBlock(
        Adapter, Source, 2u,
        View->UscExecBase +
            (uint64_t)(render->eot.usc & ~UINT32_C(7)),
        AGXW_RENDER_DIAG_BLOCK_WORDS, eot_pipeline_word);
    for (index = 0u; index < 3u; index++)
        AgxwSubmitDiagCaptureRenderBlock(
            Adapter, Source, 3u + index, ppp_dva[index], ppp_words[index],
            index == 2u ? ppp2_word : NULL);
    {
        uint32_t offset = AgxwSubmitDiagUscShaderOffset(pipeline_word);
        uint64_t dva = 0u;

        (void)AgxwSubmitDiagUscUniformBuffers(
            pipeline_word, vertex_uniform);
        if (offset != 0u && View->UscExecBase <= UINT64_MAX - offset)
            dva = View->UscExecBase + offset;
        AgxwSubmitDiagCaptureRenderBlock(
            Adapter, Source, 6u, dva, AGXW_RENDER_DIAG_BLOCK_WORDS, NULL);
    }
    {
        uint32_t offset = AgxwSubmitDiagFragmentPipelineOffset(ppp2_word);

        if (offset != 0u && View->UscExecBase <= UINT64_MAX - offset)
            fragment_pipeline_dva = View->UscExecBase + offset;
        AgxwSubmitDiagCaptureRenderBlock(
            Adapter, Source, 7u, fragment_pipeline_dva,
            AGXW_RENDER_DIAG_BLOCK_WORDS, fragment_pipeline_word);
        (void)AgxwSubmitDiagUscUniformBuffers(
            fragment_pipeline_word, fragment_uniform);
        offset = AgxwSubmitDiagUscShaderOffset(fragment_pipeline_word);
        fragment_pipeline_dva = 0u;
        if (offset != 0u && View->UscExecBase <= UINT64_MAX - offset)
            fragment_pipeline_dva = View->UscExecBase + offset;
        AgxwSubmitDiagCaptureRenderBlock(
            Adapter, Source, 8u, fragment_pipeline_dva,
            AGXW_RENDER_DIAG_BLOCK_WORDS, NULL);
    }
    {
        uint64_t root_push = 0u;
        uint64_t cf_bindings = 0u;
        uint32_t offset;

        /* Mesa's current hk_root_descriptor_table push region is at +488;
         * this read-only diagnostic follows the exact UMD layout to prove the
         * vkcube MVP reached GPU-visible memory.  It is not a KMD ABI. */
        if (vertex_uniform[0] != 0u &&
            vertex_uniform[0] <= UINT64_MAX - UINT64_C(488))
            root_push = vertex_uniform[0] + UINT64_C(488);
        AgxwSubmitDiagCaptureRenderBlock(
            Adapter, Source, 9u, root_push,
            AGXW_RENDER_DIAG_BLOCK_WORDS, NULL);
        AgxwSubmitDiagCaptureRenderBlock(
            Adapter, Source, 10u, vertex_uniform[1],
            AGXW_RENDER_DIAG_BLOCK_WORDS, NULL);
        AgxwSubmitDiagCaptureRenderBlock(
            Adapter, Source, 11u, fragment_uniform[1],
            AGXW_RENDER_DIAG_BLOCK_WORDS, NULL);
        offset = AgxwSubmitDiagFragmentCfBindingsOffset(ppp2_word);
        if (offset != 0u && View->UscExecBase <= UINT64_MAX - offset)
            cf_bindings = View->UscExecBase + offset;
        AgxwSubmitDiagCaptureRenderBlock(
            Adapter, Source, 12u, cf_bindings,
            AGXW_RENDER_DIAG_BLOCK_WORDS, NULL);
    }
    {
        uint32_t bg_shader_offset =
            AgxwSubmitDiagUscShaderOffset(bg_pipeline_word);
        uint32_t eot_shader_offset =
            AgxwSubmitDiagUscShaderOffset(eot_pipeline_word);
        uint64_t bg_shader_dva = 0u;
        uint64_t eot_shader_dva = 0u;
        uint64_t eot_pbe_dva =
            AgxwSubmitDiagUscTextureBuffer(eot_pipeline_word);
        uint64_t eot_pbe_target;

        /* Slots 13..18 are deliberately pre-publication state.  The post-
         * completion summary has dedicated fields and must not overwrite the
         * only evidence available when a fragment job hangs before retiring. */
        AgxwSubmitDiagCaptureRenderBlock(
            Adapter, Source, 13u,
            View->UscExecBase +
                (uint64_t)(render->bg.usc & ~UINT32_C(7)),
            AGXW_RENDER_DIAG_BLOCK_WORDS, NULL);
        AgxwSubmitDiagCaptureRenderBlock(
            Adapter, Source, 14u,
            View->UscExecBase +
                (uint64_t)(render->eot.usc & ~UINT32_C(7)),
            AGXW_RENDER_DIAG_BLOCK_WORDS, NULL);
        if (bg_shader_offset != 0u &&
            View->UscExecBase <= UINT64_MAX - bg_shader_offset)
            bg_shader_dva = View->UscExecBase + bg_shader_offset;
        if (eot_shader_offset != 0u &&
            View->UscExecBase <= UINT64_MAX - eot_shader_offset)
            eot_shader_dva = View->UscExecBase + eot_shader_offset;
        AgxwSubmitDiagCaptureRenderBlock(
            Adapter, Source, 15u, bg_shader_dva,
            AGXW_RENDER_DIAG_BLOCK_WORDS, NULL);
        AgxwSubmitDiagCaptureRenderBlock(
            Adapter, Source, 16u, eot_shader_dva,
            AGXW_RENDER_DIAG_BLOCK_WORDS, NULL);
        AgxwSubmitDiagCaptureRenderBlock(
            Adapter, Source, 17u, eot_pbe_dva, 6u, eot_pbe_word);
        eot_pbe_target = AgxwSubmitDiagPbeTarget(eot_pbe_word);
        AgxwSubmitDiagCaptureRenderBlock(
            Adapter, Source, 18u, eot_pbe_target,
            AGXW_RENDER_DIAG_BLOCK_WORDS, NULL);
        if (Adapter->DisplayScanoutCaps.width != 0u &&
            Adapter->DisplayScanoutCaps.height != 0u &&
            render->width_px >= Adapter->DisplayScanoutCaps.width &&
            render->width_px <= Adapter->DisplayScanoutCaps.width + 64u &&
            render->height_px >= Adapter->DisplayScanoutCaps.height &&
            render->height_px <= Adapter->DisplayScanoutCaps.height + 64u) {
            uint64_t target_physical = 0u;
            uint64_t target_leaf = 0u;
            int target_walk = NTASI_AGX_UAT_ERR_ARGUMENT;

            if (eot_pbe_target != 0u) {
                target_walk = ntasi_agx_uat_walk(
                    &ntasi_agx_uat_params_g13g14, Source->read64,
                    Source->context, Source->ttbat_physical, Source->vm_id,
                    eot_pbe_target, &target_physical, &target_leaf);
            }
            AGXW_UNUSED(target_leaf);
            (void)InterlockedIncrement(&Adapter->FullscreenRenderCount);
            (void)InterlockedExchange(
                &Adapter->FullscreenRenderGeneration,
                InterlockedCompareExchange(
                    &Adapter->SubmitDiagGeneration, 0, 0));
            (void)InterlockedExchange(
                &Adapter->FullscreenRenderWidth, (LONG)render->width_px);
            (void)InterlockedExchange(
                &Adapter->FullscreenRenderHeight, (LONG)render->height_px);
            AgxwSubmitDiagStore64(
                &Adapter->FullscreenRenderTargetDvaLow,
                &Adapter->FullscreenRenderTargetDvaHigh,
                eot_pbe_target);
            AgxwSubmitDiagStore64(
                &Adapter->FullscreenRenderTargetPaLow,
                &Adapter->FullscreenRenderTargetPaHigh,
                target_walk == NTASI_AGX_UAT_OK ? target_physical : 0u);
            (void)InterlockedExchange(
                &Adapter->FullscreenRenderTargetWalkStatus,
                (LONG)target_walk);
            {
                LONG render_serial = AgxwSubmitDiagRecordFullscreenRender(
                    Adapter,
                    (uint32_t)InterlockedCompareExchange(
                        &Adapter->SubmitDiagGeneration, 0, 0),
                    render->width_px, render->height_px, eot_pbe_target,
                    target_walk == NTASI_AGX_UAT_OK ? target_physical : 0u,
                    target_walk);

                if (target_walk == NTASI_AGX_UAT_OK) {
                    AgxwQueueSubmitBackingSetFullscreenDiagnosticLocked(
                        Backing, (uint32_t)render_serial, target_physical);
                }
            }
        }
    }
    {
        const struct ntasi_agx_submit_attachment_set *fragment_set =
            &Plan->commands[command_index].attachments[1];
        uint32_t words[AGXW_RENDER_DIAG_ATTACHMENT_WORDS];
        uint64_t dva = 0u;
        uint64_t physical = 0u;
        uint64_t leaf = 0u;
        uint32_t cache_lines = 0u;
        uint32_t attributes = 0u;
        int walk_status = NTASI_AGX_UAT_ERR_ARGUMENT;
        int attachment_copy_status = AGXW_DMA_COPY_ERR_ARGUMENT;

        RtlZeroMemory(words, sizeof(words));
        if (fragment_set->count != 0u) {
            dva = fragment_set->items[0].address;
            cache_lines = fragment_set->items[0].cache_lines;
            attributes =
                (uint32_t)fragment_set->items[0].unk_c |
                ((uint32_t)fragment_set->items[0].unk_e << 16);
            if (dva != 0u) {
                walk_status = ntasi_agx_uat_walk(
                    &ntasi_agx_uat_params_g13g14, Source->read64,
                    Source->context, Source->ttbat_physical, Source->vm_id,
                    dva, &physical, &leaf);
                attachment_copy_status = agxw_dma_copy_from_gpu(
                    Source, dva, words, sizeof(words), NULL);
            }
        }
        (void)InterlockedExchange(
            &Adapter->SubmitRenderFragmentAttachmentCount,
            (LONG)fragment_set->count);
        AgxwSubmitDiagStore64(
            &Adapter->SubmitRenderFragmentAttachmentDvaLow,
            &Adapter->SubmitRenderFragmentAttachmentDvaHigh, dva);
        (void)InterlockedExchange(
            &Adapter->SubmitRenderFragmentAttachmentCacheLines,
            (LONG)cache_lines);
        (void)InterlockedExchange(
            &Adapter->SubmitRenderFragmentAttachmentFlags,
            (LONG)attributes);
        (void)InterlockedExchange(
            &Adapter->SubmitRenderFragmentAttachmentWalkStatus,
            (LONG)walk_status);
        AgxwSubmitDiagStore64(
            &Adapter->SubmitRenderFragmentAttachmentPhysicalLow,
            &Adapter->SubmitRenderFragmentAttachmentPhysicalHigh,
            walk_status == NTASI_AGX_UAT_OK ? physical : 0u);
        AgxwSubmitDiagStore64(
            &Adapter->SubmitRenderFragmentAttachmentLeafLow,
            &Adapter->SubmitRenderFragmentAttachmentLeafHigh,
            walk_status == NTASI_AGX_UAT_OK ? leaf : 0u);
        (void)InterlockedExchange(
            &Adapter->SubmitRenderFragmentAttachmentCopyStatus,
            (LONG)attachment_copy_status);
        for (index = 0u; index < AGXW_RENDER_DIAG_ATTACHMENT_WORDS;
             index++) {
            (void)InterlockedExchange(
                &Adapter->SubmitRenderFragmentAttachmentWord[index],
                (LONG)words[index]);
        }
    }
    for (index = 0u; index < AGXW_RENDER_DIAG_ZERO_ROLE_COUNT; index++) {
        uint32_t first_nonzero = UINT32_MAX - 1u;

        RtlZeroMemory(&binding, sizeof(binding));
        if (ntasi_agx_submission_binding_find(
                bindings, (uint16_t)command_index, zero_role[index],
                &binding) == NTASI_AGX_SUBMISSION_BINDINGS_OK)
            first_nonzero = AgxwSubmitDiagFirstNonzero(&binding);
        (void)InterlockedExchange(
            &Adapter->SubmitRenderZeroFirstNonzero[index],
            (LONG)first_nonzero);
    }
    AgxwSubmitDiagStore64(
        &Adapter->SubmitRenderVertexWorkDvaLow,
        &Adapter->SubmitRenderVertexWorkDvaHigh, vertex_work.dva);
    AgxwSubmitDiagStore64(
        &Adapter->SubmitRenderFragmentWorkDvaLow,
        &Adapter->SubmitRenderFragmentWorkDvaHigh, fragment_work.dva);
    AgxwSubmitDiagStore64(
        &Adapter->SubmitRenderTdrFragmentMicroDvaLow,
        &Adapter->SubmitRenderTdrFragmentMicroDvaHigh,
        fragment_micro.dva);
    (void)InterlockedExchange(&Adapter->SubmitRenderTdrGeneration, 0);
    (void)InterlockedExchange(
        &Adapter->SubmitRenderTdrProgressStatus, (LONG)STATUS_PENDING);
    (void)InterlockedExchange(
        &Adapter->SubmitRenderTdrFragmentWorkCopyStatus,
        AGXW_DMA_COPY_ERR_ARGUMENT);
    (void)InterlockedExchange(
        &Adapter->SubmitRenderTdrFragmentAttachmentCopyStatus,
        AGXW_DMA_COPY_ERR_ARGUMENT);
    (void)InterlockedExchange(
        &Adapter->SubmitRenderTdrFragmentCountCopyStatus,
        AGXW_DMA_COPY_ERR_ARGUMENT);
    (void)InterlockedExchange(
        &Adapter->SubmitRenderTdrFragmentFinalizeCopyStatus,
        AGXW_DMA_COPY_ERR_ARGUMENT);
    AgxwSubmitDiagCopyWords(
        Adapter->SubmitRenderVertexWorkHead, &vertex_work, 0u,
        AGXW_RENDER_DIAG_WORK_HEAD_WORDS);
    AgxwSubmitDiagCopyWords(
        Adapter->SubmitRenderFragmentWorkHead, &fragment_work, 0u,
        AGXW_RENDER_DIAG_WORK_HEAD_WORDS);
    AgxwSubmitDiagCopyWords(
        Adapter->SubmitRenderVertexMicroHead, &vertex_micro, 0u,
        AGXW_RENDER_DIAG_MICRO_HEAD_WORDS);
    AgxwSubmitDiagCopyWords(
        Adapter->SubmitRenderFragmentMicroHead, &fragment_micro, 0u,
        AGXW_RENDER_DIAG_MICRO_HEAD_WORDS);
    AgxwSubmitDiagCaptureRenderTopologyLocked(
        Adapter, Plan, Memory, bindings, Transaction, command_index,
        SchedulerFence, InitPredictionValid, InitPredicted, ActualInitMask);
    KeMemoryBarrier();
    {
        LONG generation = InterlockedCompareExchange(
            &Adapter->SubmitDiagGeneration, 0, 0);

        (void)InterlockedExchange(
            &Adapter->SubmitRenderGeneration,
            generation > 0 ? generation : 1);
    }
}

static NTSTATUS AgxwSubmitCaptureLastRenderTdrCoreLocked(
    PAGXW_ADAPTER Adapter, BOOLEAN FirmwareHaltProven)
{
    uint32_t work_tail[AGXW_RENDER_TDR_FRAGMENT_WORK_TAIL_WORDS];
    uint32_t attachment[AGXW_RENDER_TDR_FRAGMENT_ATTACHMENT_WORDS];
    uint32_t attachment_count = 0u;
    uint32_t finalize_has_attachments = 0u;
    uint64_t work_dva;
    uint64_t micro_dva;
    LONG generation;
    uint32_t vm_id;
    uint32_t index;
    NTSTATUS progress_status;
    int work_status = AGXW_DMA_COPY_ERR_ARGUMENT;
    int attachment_status = AGXW_DMA_COPY_ERR_ARGUMENT;
    int count_status = AGXW_DMA_COPY_ERR_ARGUMENT;
    int finalize_status = AGXW_DMA_COPY_ERR_ARGUMENT;

    if (Adapter == NULL)
        return STATUS_INVALID_PARAMETER;
    /* TDR-time forensics: four physical GPU reads of firmware-owned work
     * bytes.  Not on the hot path, but it is still diagnostics, and OFF means
     * off.  It also reads SubmitRender* fields the seed has already stamped
     * "not captured", so running it below FULL would only record the
     * sentinel. */
    if (!AgxwSubmitDiagCaptureAllowed(Adapter))
        return STATUS_SUCCESS;
    if (InterlockedCompareExchange(
            &Adapter->SubmitRenderTdrGeneration, 0, 0) != 0)
        return STATUS_SUCCESS;
    /* Firmware-owned work bytes are stable only after the bounded recovery
     * halt handshake or physical ASC STOP.  Do not turn an early Reset entry
     * into a racy context-0 read merely to collect diagnostics. */
    if (!FirmwareHaltProven &&
        InterlockedCompareExchange(
            &Adapter->TdrFirmwareHalted, 0, 0) == 0 &&
        InterlockedCompareExchange(
            &Adapter->TdrDmaQuiesced, 0, 0) == 0)
        return STATUS_DEVICE_BUSY;
    generation = InterlockedCompareExchange(
        &Adapter->SubmitRenderGeneration, 0, 0);
    vm_id = (uint32_t)InterlockedCompareExchange(
        &Adapter->SubmitRenderVmId, 0, 0);
    work_dva =
        (uint64_t)(uint32_t)InterlockedCompareExchange(
            &Adapter->SubmitRenderFragmentWorkDvaLow, 0, 0) |
        ((uint64_t)(uint32_t)InterlockedCompareExchange(
            &Adapter->SubmitRenderFragmentWorkDvaHigh, 0, 0) << 32);
    micro_dva =
        (uint64_t)(uint32_t)InterlockedCompareExchange(
            &Adapter->SubmitRenderTdrFragmentMicroDvaLow, 0, 0) |
        ((uint64_t)(uint32_t)InterlockedCompareExchange(
            &Adapter->SubmitRenderTdrFragmentMicroDvaHigh, 0, 0) << 32);
    if (generation <= 0 || vm_id == 0u ||
        vm_id >= AGXW_VM_CONTEXT_COUNT || work_dva == 0u ||
        micro_dva == 0u)
        return STATUS_NOT_FOUND;

    (void)InterlockedExchange(&Adapter->SubmitRenderTdrGeneration, 0);
    /* Freeze what this capture is about to read, and how much ledger there is
     * to read it from.  Without both, a NOT_RETAINED/RANGE result cannot be
     * attributed: the separate SubmitRenderFragmentWorkDva* pair belongs to
     * the most recent render and keeps moving after the capture. */
    (void)InterlockedExchange(
        &Adapter->SubmitRenderTdrFragmentWorkDvaLow, (LONG)(uint32_t)work_dva);
    (void)InterlockedExchange(
        &Adapter->SubmitRenderTdrFragmentWorkDvaHigh,
        (LONG)(uint32_t)(work_dva >> 32));
    (void)InterlockedExchange(
        &Adapter->SubmitRenderTdrRetainedBackingCount,
        (LONG)AgxwQueueCountRetainedSubmissionsLocked(Adapter));
    RtlZeroMemory(work_tail, sizeof(work_tail));
    RtlZeroMemory(attachment, sizeof(attachment));

    progress_status = AgxwQueueCaptureCompletionProgressLocked(
        Adapter, NULL);
    if (work_dva <= UINT64_MAX -
            AGXW_RENDER_TDR_FRAGMENT_WORK_TAIL_OFFSET) {
        work_status = AgxwQueueCopyRetainedSubmissionRangeLocked(
            Adapter, NTASI_AGX_MEMORY_FRAGMENT_WORK,
            work_dva + AGXW_RENDER_TDR_FRAGMENT_WORK_TAIL_OFFSET,
            work_tail, sizeof(work_tail));
    }
    if (micro_dva <= UINT64_MAX - UINT64_C(0x9c)) {
        attachment_status = AgxwQueueCopyRetainedSubmissionRangeLocked(
            Adapter, NTASI_AGX_MEMORY_FRAGMENT_MICROSEQ,
            micro_dva + UINT64_C(0x9c), attachment,
            sizeof(attachment));
    }
    if (micro_dva <= UINT64_MAX - UINT64_C(0x19c)) {
        count_status = AgxwQueueCopyRetainedSubmissionRangeLocked(
            Adapter, NTASI_AGX_MEMORY_FRAGMENT_MICROSEQ,
            micro_dva + UINT64_C(0x19c), &attachment_count,
            sizeof(attachment_count));
    }
    if (micro_dva <= UINT64_MAX - UINT64_C(0x258)) {
        finalize_status = AgxwQueueCopyRetainedSubmissionRangeLocked(
            Adapter, NTASI_AGX_MEMORY_FRAGMENT_MICROSEQ,
            micro_dva + UINT64_C(0x258),
            &finalize_has_attachments,
            sizeof(finalize_has_attachments));
    }

    (void)InterlockedExchange(
        &Adapter->SubmitRenderTdrProgressStatus, (LONG)progress_status);
    (void)InterlockedExchange(
        &Adapter->SubmitRenderTdrFragmentWorkCopyStatus,
        (LONG)work_status);
    for (index = 0u;
         index < AGXW_RENDER_TDR_FRAGMENT_WORK_TAIL_WORDS; index++) {
        (void)InterlockedExchange(
            &Adapter->SubmitRenderTdrFragmentWorkTail[index],
            (LONG)work_tail[index]);
    }
    (void)InterlockedExchange(
        &Adapter->SubmitRenderTdrFragmentAttachmentCopyStatus,
        (LONG)attachment_status);
    for (index = 0u;
         index < AGXW_RENDER_TDR_FRAGMENT_ATTACHMENT_WORDS; index++) {
        (void)InterlockedExchange(
            &Adapter->SubmitRenderTdrFragmentAttachmentWord[index],
            (LONG)attachment[index]);
    }
    (void)InterlockedExchange(
        &Adapter->SubmitRenderTdrFragmentCountCopyStatus,
        (LONG)count_status);
    (void)InterlockedExchange(
        &Adapter->SubmitRenderTdrFragmentCount,
        (LONG)attachment_count);
    (void)InterlockedExchange(
        &Adapter->SubmitRenderTdrFragmentFinalizeCopyStatus,
        (LONG)finalize_status);
    (void)InterlockedExchange(
        &Adapter->SubmitRenderTdrFragmentFinalizeHasAttachments,
        (LONG)finalize_has_attachments);
    KeMemoryBarrier();
    (void)InterlockedExchange(
        &Adapter->SubmitRenderTdrGeneration, generation);

    if (!NT_SUCCESS(progress_status))
        return progress_status;
    if (work_status != AGXW_DMA_COPY_OK ||
        attachment_status != AGXW_DMA_COPY_OK ||
        count_status != AGXW_DMA_COPY_OK ||
        finalize_status != AGXW_DMA_COPY_OK)
        return STATUS_DATA_ERROR;
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS AgxwSubmitCaptureLastRenderTdrLocked(PAGXW_ADAPTER Adapter)
{
    return AgxwSubmitCaptureLastRenderTdrCoreLocked(Adapter, FALSE);
}

_Use_decl_annotations_
NTSTATUS AgxwSubmitCaptureLastRenderFirmwareHaltedLocked(
    PAGXW_ADAPTER Adapter)
{
    return AgxwSubmitCaptureLastRenderTdrCoreLocked(Adapter, TRUE);
}

NTSTATUS AgxwSubmitScenesRollbackLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const AGXW_SUBMIT_CONTEXT_VIEW *View,
    _Inout_updates_(NTASI_AGX_SUBMIT_MAX_HW_COMMANDS)
        uint32_t SceneSlot[NTASI_AGX_SUBMIT_MAX_HW_COMMANDS],
    _Inout_ uint64_t *SceneMask,
    _Inout_ uint64_t *RebindMask)
{
    uint32_t index;
    NTSTATUS status;

    if (Adapter == NULL || View == NULL || SceneSlot == NULL ||
        SceneMask == NULL || RebindMask == NULL)
        return STATUS_INVALID_PARAMETER;
    for (index = 0u; index < NTASI_AGX_SUBMIT_MAX_HW_COMMANDS; index++) {
        uint64_t bit = UINT64_C(1) << index;

        if ((*SceneMask & bit) == 0u)
            continue;
        status = AgxwQueueSceneCompleteLocked(
            Adapter, View->ContextId, View->QueueGeneration,
            SceneSlot[index]);
        if (!NT_SUCCESS(status))
            return status;
        *SceneMask &= ~bit;
        SceneSlot[index] = UINT32_MAX;
    }
    if (*RebindMask != 0u) {
        status = AgxwQueueSceneInvalidateLocked(
            Adapter, View->ContextId, View->QueueGeneration);
        if (!NT_SUCCESS(status))
            return status;
        *RebindMask = 0u;
    }
    return STATUS_SUCCESS;
}

