/* SPDX-License-Identifier: MIT */
/*
 * Windows platform binding for the shared ASC/RTKit runtime and the
 * AGX-specific UAT transport. Resource discovery owns the MMIO pointers and
 * context-0 TTBR1 mapping; this file owns only typed MMIO access, 16-KiB DMA
 * backing, deterministic kernel-DVA reservation, and transactional UAT calls.
 */

#include "agxkmd.h"

#define AGXKMD_KERNEL_ALLOCATION_POOL_TAG 'ARGA' /* dynamic backing record */
#define AGXKMD_KERNEL_PA_POOL_TAG 'PRGA'         /* 16-KiB physical pages */
#define AGXKMD_KERNEL_ALLOCATION_RETRIES 16u
#define AGXKMD_RTKIT_POLL_LIMIT 200000u          /* 200 ms at 1 us/service */

/*
 * Keep every ASC access inside the resource that was validated during
 * PrepareHardware. A stale callback or a malformed register offset must
 * become a transport failure/empty read, never an access through a pointer
 * that happens to be adjacent to the mapped aperture. This is intentionally
 * local to the Windows binding; Asahi's asc-core receives already-bounded
 * platform resources from Linux's devm_ioremap_resource path.
 */
static PUCHAR
AgxkmdMappedAddress(PUCHAR Base, SIZE_T Length, SIZE_T Offset, SIZE_T Width)
{
    if (Base == NULL || Width == 0 || Offset > Length ||
        Width > Length - Offset)
        return NULL;
    return Base + Offset;
}

static uint32_t
AgxkmdAscCpuRead32(void *Opaque, uint32_t Offset)
{
    PAGXKMD_DEVICE_CONTEXT dev = (PAGXKMD_DEVICE_CONTEXT)Opaque;
    volatile ULONG *reg;

    if (dev == NULL)
        return 0;
    reg = (volatile ULONG *)AgxkmdMappedAddress(
        dev->AscCpuBase, dev->AscCpuLength, (SIZE_T)Offset,
        sizeof(ULONG));
    if (reg == NULL)
        return 0;
    return READ_REGISTER_ULONG(reg);
}

static void
AgxkmdAscCpuWrite32(void *Opaque, uint32_t Offset, uint32_t Value)
{
    PAGXKMD_DEVICE_CONTEXT dev = (PAGXKMD_DEVICE_CONTEXT)Opaque;
    volatile ULONG *reg;

    if (dev == NULL)
        return;
    reg = (volatile ULONG *)AgxkmdMappedAddress(
        dev->AscCpuBase, dev->AscCpuLength, (SIZE_T)Offset,
        sizeof(ULONG));
    if (reg == NULL)
        return;
    WRITE_REGISTER_ULONG(reg, Value);
}

/*
 * I2A replay window.
 *
 * The mailbox interrupt is serviced by a DIRQL ISR that lifts raw messages
 * off the hardware I2A FIFO (the only way to deassert that level line) and a
 * PASSIVE_LEVEL work item that does the RTKit/Event work. So that the shared
 * AppleRtkit runtime can stay completely unmodified, the work item opens a
 * one-message replay window and these two accessors answer the RECEIVE side
 * of the ASC contract from that window instead of from MMIO:
 *
 *   ntasi_asc_receive() reads I2A_CONTROL (empty?), then I2A_RECV0
 *   (payload), then I2A_RECV1 (endpoint) -- AppleAscCore.c.
 *
 * Only those three offsets are redirected. A2I_CONTROL, A2I_SEND0/1 and every
 * CPU-control register still go straight to the hardware, so replies the
 * runtime sends while consuming a replayed message reach the real mailbox.
 * With the window closed (MailboxReplayActive == FALSE) both functions are
 * exactly the plain MMIO accessors they were, which is what the synchronous
 * boot-time poll in firmware.c still uses.
 */
static BOOLEAN
AgxkmdAscReplayActive(PAGXKMD_DEVICE_CONTEXT Dev)
{
    return Dev != NULL && Dev->MailboxReplayActive && Dev->AscHw != NULL;
}

static uint32_t
AgxkmdAscMailboxRead32(void *Opaque, uint32_t Offset)
{
    PAGXKMD_DEVICE_CONTEXT dev = (PAGXKMD_DEVICE_CONTEXT)Opaque;
    volatile ULONG *reg;

    if (dev == NULL)
        return 0;
    reg = (volatile ULONG *)AgxkmdMappedAddress(
        dev->AscMailboxBase, dev->AscMailboxLength, (SIZE_T)Offset,
        sizeof(ULONG));
    if (reg == NULL)
        return 0;
    if (AgxkmdAscReplayActive(dev) && Offset == dev->AscHw->i2a_control)
        return dev->MailboxReplayConsumed ? NTASI_ASC_MBOX_CONTROL_EMPTY : 0u;
    return READ_REGISTER_ULONG(reg);
}

static uint64_t
AgxkmdAscMailboxRead64(void *Opaque, uint32_t Offset)
{
    PAGXKMD_DEVICE_CONTEXT dev = (PAGXKMD_DEVICE_CONTEXT)Opaque;
    volatile ULONG64 *reg;

    if (dev == NULL)
        return 0;
    reg = (volatile ULONG64 *)AgxkmdMappedAddress(
        dev->AscMailboxBase, dev->AscMailboxLength, (SIZE_T)Offset,
        sizeof(ULONG64));
    if (reg == NULL)
        return 0;
    if (AgxkmdAscReplayActive(dev) && !dev->MailboxReplayConsumed) {
        if (Offset == dev->AscHw->i2a_recv0)
            return dev->MailboxReplayMessage.payload;
        if (Offset == dev->AscHw->i2a_recv1) {
            /* RECV1 is the second and last read of one message; closing the
             * window here makes a second receive in the same service call
             * report an empty FIFO, exactly as the hardware would. */
            dev->MailboxReplayConsumed = TRUE;
            return (uint64_t)dev->MailboxReplayMessage.endpoint;
        }
    }
    return READ_REGISTER_ULONG64(reg);
}

static void
AgxkmdAscMailboxWrite64(void *Opaque, uint32_t Offset, uint64_t Value)
{
    PAGXKMD_DEVICE_CONTEXT dev = (PAGXKMD_DEVICE_CONTEXT)Opaque;
    volatile ULONG64 *reg;

    if (dev == NULL)
        return;
    reg = (volatile ULONG64 *)AgxkmdMappedAddress(
        dev->AscMailboxBase, dev->AscMailboxLength, (SIZE_T)Offset,
        sizeof(ULONG64));
    if (reg == NULL)
        return;
    WRITE_REGISTER_ULONG64(reg, Value);
}

static void
AgxkmdRtkitBarrier(void *Opaque)
{
    UNREFERENCED_PARAMETER(Opaque);
    KeMemoryBarrier();
}

static void
AgxkmdRtkitServicePause(void *Opaque)
{
    UNREFERENCED_PARAMETER(Opaque);
    KeStallExecutionProcessor(1);
}

static uint32_t
AgxkmdPmgrRead32ForTelemetry(PAGXKMD_DEVICE_CONTEXT Dev, SIZE_T Offset)
{
    volatile ULONG *reg;

    if (Dev == NULL)
        return 0;
    reg = (volatile ULONG *)AgxkmdMappedAddress(
        Dev->PmgrBase, Dev->PmgrLength, Offset, sizeof(ULONG));
    if (reg == NULL)
        return 0;
    return READ_REGISTER_ULONG(reg);
}

NTSTATUS
AgxkmdKernelPagesAllocate(SIZE_T Size, BOOLEAN Cached,
                           PAGXKMD_KERNEL_ALLOCATION Allocation)
{
    PHYSICAL_ADDRESS low;
    PHYSICAL_ADDRESS high;
    PHYSICAL_ADDRESS skip;
    PPFN_NUMBER pfns;
    MEMORY_CACHING_TYPE cacheType;
    SIZE_T windowsPagesPerUatPage;
    SIZE_T pageCount;

    if (Allocation == NULL || Size == 0 || Size > MAXULONG ||
        (Size & (NTASI_AGX_UAT_PAGE_SIZE - 1u)) != 0 ||
        PAGE_SIZE > NTASI_AGX_UAT_PAGE_SIZE ||
        (NTASI_AGX_UAT_PAGE_SIZE % PAGE_SIZE) != 0)
        return STATUS_INVALID_PARAMETER;
    RtlZeroMemory(Allocation, sizeof(*Allocation));

    pageCount = Size / NTASI_AGX_UAT_PAGE_SIZE;
    if (pageCount > MAXSIZE_T / sizeof(*Allocation->PhysicalPages))
        return STATUS_INTEGER_OVERFLOW;
    Allocation->PhysicalPages = (uint64_t *)ExAllocatePool2(
        POOL_FLAG_NON_PAGED,
        pageCount * sizeof(*Allocation->PhysicalPages),
        AGXKMD_KERNEL_PA_POOL_TAG);
    if (Allocation->PhysicalPages == NULL)
        goto fail;

    low.QuadPart = 0;
    high.QuadPart = 0x0000ffffffffffffull;
    /* Asahi's shmem allocator gives the GPU one physically contiguous
     * 16-KiB page at a time, not one physically contiguous span for an
     * entire channel. Ask Windows for the same contract explicitly: with
     * REQUIRE_CONTIGUOUS_CHUNKS, SkipBytes is the chunk size and each
     * returned 16-KiB UAT page is aligned and physically contiguous. */
    skip.QuadPart = NTASI_AGX_UAT_PAGE_SIZE;
    cacheType = Cached ? MmCached : MmNonCached;
    windowsPagesPerUatPage = NTASI_AGX_UAT_PAGE_SIZE / PAGE_SIZE;
    for (uint32_t attempt = 0;
         attempt < AGXKMD_KERNEL_ALLOCATION_RETRIES; attempt++) {
        BOOLEAN allValid = TRUE;

        /* The allocation flag above is the OS-level guarantee. Keep the
         * explicit PFN validation below as a defense-in-depth check before
         * any page is published to the AGX UAT. */
        Allocation->Mdl = MmAllocatePagesForMdlEx(
            low, high, skip, Size, cacheType,
            MM_ALLOCATE_FULLY_REQUIRED |
                MM_ALLOCATE_REQUIRE_CONTIGUOUS_CHUNKS);
        if (Allocation->Mdl == NULL)
            continue;
        if (MmGetMdlByteCount(Allocation->Mdl) < Size) {
            allValid = FALSE;
        } else {
            pfns = MmGetMdlPfnArray(Allocation->Mdl);
            for (SIZE_T page = 0; page < pageCount; page++) {
                SIZE_T firstIndex = page * windowsPagesPerUatPage;
                uint64_t firstPa =
                    ((uint64_t)pfns[firstIndex]) << PAGE_SHIFT;
                BOOLEAN valid =
                    (firstPa & (NTASI_AGX_UAT_PAGE_SIZE - 1u)) == 0 &&
                    (firstPa >> 48) == 0;

                for (SIZE_T subpage = 1;
                     valid && subpage < windowsPagesPerUatPage; subpage++) {
                    uint64_t pa =
                        ((uint64_t)pfns[firstIndex + subpage]) << PAGE_SHIFT;
                    if (pa != firstPa + subpage * PAGE_SIZE)
                        valid = FALSE;
                }
                if (!valid) {
                    allValid = FALSE;
                    break;
                }
                Allocation->PhysicalPages[page] = firstPa;
            }
        }
        if (allValid)
            break;
        MmFreePagesFromMdl(Allocation->Mdl);
        ExFreePool(Allocation->Mdl);
        Allocation->Mdl = NULL;
    }
    if (Allocation->Mdl == NULL)
        goto fail;

    Allocation->CpuAddress = MmMapLockedPagesSpecifyCache(
        Allocation->Mdl, KernelMode, cacheType, NULL, FALSE,
        NormalPagePriority | MdlMappingNoExecute);
    if (Allocation->CpuAddress == NULL)
        goto fail;
    RtlZeroMemory(Allocation->CpuAddress, Size);
    Allocation->PageCount = pageCount;
    Allocation->Size = Size;
    Allocation->CacheType = cacheType;
    return STATUS_SUCCESS;

fail:
    AgxkmdKernelPagesRelease(Allocation);
    return STATUS_INSUFFICIENT_RESOURCES;
}

VOID
AgxkmdKernelPagesRelease(PAGXKMD_KERNEL_ALLOCATION Allocation)
{
    if (Allocation == NULL)
        return;
    if (Allocation->CpuAddress != NULL && Allocation->Mdl != NULL)
        MmUnmapLockedPages(Allocation->CpuAddress, Allocation->Mdl);
    if (Allocation->Mdl != NULL) {
        MmFreePagesFromMdl(Allocation->Mdl);
        ExFreePool(Allocation->Mdl);
    }
    if (Allocation->PhysicalPages != NULL)
        ExFreePoolWithTag(Allocation->PhysicalPages,
                          AGXKMD_KERNEL_PA_POOL_TAG);
    RtlZeroMemory(Allocation, sizeof(*Allocation));
}

static int
AgxkmdRtkitAllocatePages(
    void *Opaque, uint8_t Endpoint, size_t Size, size_t Alignment,
    struct ntasi_agx_rtkit_page_allocation *Allocation)
{
    PAGXKMD_KERNEL_ALLOCATION record;
    NTSTATUS status;

    UNREFERENCED_PARAMETER(Opaque);
    UNREFERENCED_PARAMETER(Endpoint);
    if (Allocation == NULL ||
        Alignment != NTASI_AGX_UAT_PAGE_SIZE)
        return -1;
    RtlZeroMemory(Allocation, sizeof(*Allocation));
    record = (PAGXKMD_KERNEL_ALLOCATION)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, sizeof(*record),
        AGXKMD_KERNEL_ALLOCATION_POOL_TAG);
    if (record == NULL)
        return -1;
    RtlZeroMemory(record, sizeof(*record));
    status = AgxkmdKernelPagesAllocate(Size, FALSE, record);
    if (!NT_SUCCESS(status)) {
        ExFreePoolWithTag(record, AGXKMD_KERNEL_ALLOCATION_POOL_TAG);
        return -1;
    }
    Allocation->cpu_address = (uint8_t *)record->CpuAddress;
    Allocation->size = record->Size;
    Allocation->physical_pages = record->PhysicalPages;
    Allocation->page_count = record->PageCount;
    Allocation->cookie = record;
    return 0;
}

static void
AgxkmdRtkitReleasePages(
    void *Opaque, uint8_t Endpoint,
    struct ntasi_agx_rtkit_page_allocation *Allocation)
{
    PAGXKMD_KERNEL_ALLOCATION record;

    UNREFERENCED_PARAMETER(Opaque);
    UNREFERENCED_PARAMETER(Endpoint);
    if (Allocation == NULL || Allocation->cookie == NULL)
        return;
    record = (PAGXKMD_KERNEL_ALLOCATION)Allocation->cookie;
    AgxkmdKernelPagesRelease(record);
    ExFreePoolWithTag(record, AGXKMD_KERNEL_ALLOCATION_POOL_TAG);
    RtlZeroMemory(Allocation, sizeof(*Allocation));
}

static int
AgxkmdRtkitMapPages(void *Opaque, uint8_t Endpoint,
                     const uint64_t *PhysicalPages, size_t PageCount,
                     size_t Size, uint64_t *DeviceAddress)
{
    PAGXKMD_DEVICE_CONTEXT dev = (PAGXKMD_DEVICE_CONTEXT)Opaque;
    uint64_t address;
    int rc;
    NTSTATUS status;

    UNREFERENCED_PARAMETER(Endpoint);
    if (dev == NULL || PhysicalPages == NULL || DeviceAddress == NULL ||
        PageCount == 0 || PageCount > MAXSIZE_T / NTASI_AGX_UAT_PAGE_SIZE ||
        Size != PageCount * NTASI_AGX_UAT_PAGE_SIZE)
        return -1;
    WdfSpinLockAcquire(dev->RtkitDvaLock);
    rc = ntasi_agx_rtkit_dva_reserve(&dev->RtkitDvaAllocator, Size,
                                      &address);
    WdfSpinLockRelease(dev->RtkitDvaLock);
    if (rc != NTASI_AGX_RTKIT_TRANSPORT_OK)
        return -1;
    status = AgxkmdUatKernelMapPages(
        dev, address, PhysicalPages, PageCount,
        AgxkmdUatKernelFwSharedRw);
    if (!NT_SUCCESS(status)) {
        WdfSpinLockAcquire(dev->RtkitDvaLock);
        (VOID)ntasi_agx_rtkit_dva_release(&dev->RtkitDvaAllocator, address,
                                          Size);
        WdfSpinLockRelease(dev->RtkitDvaLock);
        return -1;
    }
    *DeviceAddress = address;
    return 0;
}

static int
AgxkmdRtkitUnmapPages(void *Opaque, uint8_t Endpoint,
                       uint64_t DeviceAddress, size_t Size)
{
    PAGXKMD_DEVICE_CONTEXT dev = (PAGXKMD_DEVICE_CONTEXT)Opaque;
    SIZE_T pageCount;
    NTSTATUS status;
    int rc;

    UNREFERENCED_PARAMETER(Endpoint);
    if (dev == NULL || Size == 0 ||
        (Size & (NTASI_AGX_UAT_PAGE_SIZE - 1u)) != 0)
        return -1;
    pageCount = Size / NTASI_AGX_UAT_PAGE_SIZE;
    status = AgxkmdUatKernelUnmapPages(dev, DeviceAddress, pageCount);
    if (!NT_SUCCESS(status))
        return -1;
    WdfSpinLockAcquire(dev->RtkitDvaLock);
    rc = ntasi_agx_rtkit_dva_release(&dev->RtkitDvaAllocator,
                                      DeviceAddress, Size);
    WdfSpinLockRelease(dev->RtkitDvaLock);
    if (rc != NTASI_AGX_RTKIT_TRANSPORT_OK) {
        /* The UAT mapping is already gone; returning failure would make the
         * transport retain pages for a mapping that no longer exists. Keep
         * the safe physical-lifetime result and expose the allocator leak. */
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                   "AppleAgxGpu: RTKit DVA release invariant failed: %d\n",
                   rc);
    }
    return 0;
}

static void
AgxkmdRtkitCrashed(
    void *Opaque, const struct ntasi_rtkit_shared_buffer *Crashlog)
{
    PAGXKMD_DEVICE_CONTEXT dev = (PAGXKMD_DEVICE_CONTEXT)Opaque;

    if (dev != NULL)
        dev->FirmwareBooted = FALSE;
    DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
               "AppleAgxGpu: GPU RTKit firmware crash (crashlog=%p size=%llu)\n",
               Crashlog != NULL ? Crashlog->cpu_address : NULL,
               Crashlog != NULL ? (unsigned long long)Crashlog->size : 0ull);
}

static NTSTATUS
AgxkmdRtkitValidateResources(PAGXKMD_DEVICE_CONTEXT Dev)
{
    uint32_t mailboxLast;

    if (Dev == NULL)
        return STATUS_INVALID_PARAMETER;
    if (!Dev->HardwarePresent || Dev->AscCpuBase == NULL ||
        Dev->AscMailboxBase == NULL || Dev->AscHw == NULL ||
        Dev->AscCpuLength < NTASI_ASC_CPU_CONTROL + sizeof(uint32_t) ||
        Dev->AscCpuLength <
            (SIZE_T)NTASI_AGX_T6020_MAILBOX_OFFSET +
                (SIZE_T)NTASI_AGX_T6020_MAILBOX_SIZE)
        return STATUS_DEVICE_NOT_READY;
    mailboxLast = Dev->AscHw->i2a_recv1;
    if (Dev->AscHw->a2i_send1 > mailboxLast)
        mailboxLast = Dev->AscHw->a2i_send1;
    if (Dev->AscMailboxLength < (SIZE_T)mailboxLast + sizeof(uint64_t))
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    return STATUS_SUCCESS;
}

NTSTATUS
AgxkmdRtkitPlatformStartAsc(PAGXKMD_DEVICE_CONTEXT Dev)
{
    static const struct ntasi_asc_ops ascOps = {
        AgxkmdAscCpuRead32,
        AgxkmdAscCpuWrite32,
        AgxkmdAscMailboxRead32,
        AgxkmdAscMailboxRead64,
        AgxkmdAscMailboxWrite64,
        AgxkmdRtkitBarrier,
        AgxkmdRtkitBarrier,
        AgxkmdRtkitServicePause,
        NULL, /* mailbox_read_pair: postoffice (ASC v8) transports only */
        NULL, /* mailbox_write_pair */
    };
    NTSTATUS status = AgxkmdRtkitValidateResources(Dev);
    int rc;

    if (!NT_SUCCESS(status))
        return status;
    if (Dev->AscCpuStarted || Dev->RtkitInitialized)
        return STATUS_INVALID_DEVICE_STATE;
    rc = ntasi_asc_init_variant(&Dev->AscTransport, &ascOps, Dev->AscHw,
                                Dev, AGXKMD_RTKIT_POLL_LIMIT);
    if (rc != NTASI_ASC_OK)
        return STATUS_DEVICE_CONFIGURATION_ERROR;

    /*
     * THE RELEASE BOUNDARY, RECORDED WITHOUT CHANGING IT.
     *
     * The cap-13 J414s failure accepts CPU_CONTROL.RUN but never emits an
     * RTKit HELLO. The old record sampled only after the 200 ms handshake
     * budget and therefore could not say what state Windows inherited, or
     * whether GFX moved at the write itself. Keep these loads immediately
     * adjacent to the Asahi-shaped RMW below: no delay, retry, reset, FIFO
     * drain, or decision depends on their values.
     */
    Dev->StartTelemetry.asc_start_cpu_control_before =
        AgxkmdAscCpuRead32(Dev, NTASI_ASC_CPU_CONTROL);
    Dev->StartTelemetry.asc_start_cpu_status_before =
        AgxkmdAscCpuRead32(Dev, NTASI_ASC_CPU_STATUS);
    Dev->StartTelemetry.asc_start_a2i_control_before =
        AgxkmdAscMailboxRead32(Dev, Dev->AscHw->a2i_control);
    Dev->StartTelemetry.asc_start_i2a_control_before =
        AgxkmdAscMailboxRead32(Dev, Dev->AscHw->i2a_control);
    Dev->StartTelemetry.asc_start_pmgr_gpx =
        AgxkmdPmgrRead32ForTelemetry(
            Dev, (SIZE_T)NTASI_AGX_T6020_PMGR_GPX_PS_OFFSET);
    Dev->StartTelemetry.asc_start_pmgr_afr =
        AgxkmdPmgrRead32ForTelemetry(
            Dev, (SIZE_T)NTASI_AGX_T6020_PMGR_AFR_PS_OFFSET);
    Dev->StartTelemetry.asc_start_pmgr_gfx =
        AgxkmdPmgrRead32ForTelemetry(
            Dev, (SIZE_T)NTASI_AGX_T6020_PMGR_GFX_PS_OFFSET);
    /* macOS's driver writes SGX+0xd14000 = 0x70001 (read first, then write)
     * immediately before starting gfx-asc -- measured in its MMIO trace, and
     * reproduced by m1n1's python AGX stack in poke_sgx() on every start.
     * Neither m1n1's C boot path nor this driver ever did it. Semantics
     * unknown; candidates are a geometry/tiler frontend enable, which fits a
     * TA that accepts work and never executes while compute runs fine. */
    if (Dev->SgxBase != NULL &&
        Dev->SgxLength >= 0xd14000u + sizeof(ULONG)) {
        (VOID)READ_REGISTER_ULONG(
            (volatile ULONG *)(Dev->SgxBase + 0xd14000u));
        WRITE_REGISTER_ULONG(
            (volatile ULONG *)(Dev->SgxBase + 0xd14000u), 0x70001u);
    }
    ntasi_asc_cpu_start(&Dev->AscTransport);
    Dev->StartTelemetry.asc_start_cpu_control_after =
        AgxkmdAscCpuRead32(Dev, NTASI_ASC_CPU_CONTROL);
    Dev->StartTelemetry.asc_start_cpu_status_after =
        AgxkmdAscCpuRead32(Dev, NTASI_ASC_CPU_STATUS);
    Dev->StartTelemetry.asc_start_a2i_control_after =
        AgxkmdAscMailboxRead32(Dev, Dev->AscHw->a2i_control);
    Dev->StartTelemetry.asc_start_i2a_control_after =
        AgxkmdAscMailboxRead32(Dev, Dev->AscHw->i2a_control);
    /* Start is a posted CPU-control MMIO write. Record ownership before any
     * later UAT/RTKit operation can fail, then read back the start bit. */
    Dev->AscCpuStarted = TRUE;
    if (!ntasi_asc_cpu_running(&Dev->AscTransport)) {
        /* A posted START may not be observable from the first read. Issue a
         * real STOP and clear ownership only after the stop readback. */
        ntasi_asc_cpu_stop(&Dev->AscTransport);
        if (!ntasi_asc_cpu_running(&Dev->AscTransport)) {
            Dev->AscCpuStarted = FALSE;
            RtlZeroMemory(&Dev->AscTransport,
                          sizeof(Dev->AscTransport));
        }
        return STATUS_DEVICE_HARDWARE_ERROR;
    }
    return STATUS_SUCCESS;
}

NTSTATUS
AgxkmdRtkitPlatformInitialize(PAGXKMD_DEVICE_CONTEXT Dev)
{
    static const struct ntasi_agx_rtkit_transport_ops transportOps = {
        AgxkmdRtkitAllocatePages,
        AgxkmdRtkitReleasePages,
        AgxkmdRtkitMapPages,
        AgxkmdRtkitUnmapPages,
        AgxkmdRtkitCrashed,
    };
    NTSTATUS status;
    int rc;

    status = AgxkmdRtkitValidateResources(Dev);
    if (!NT_SUCCESS(status))
        return status;
    if (Dev->RtkitInitialized)
        return STATUS_SUCCESS;
    if (!Dev->AscCpuStarted || !Dev->KernelUatReady)
        return STATUS_DEVICE_NOT_READY;

    WdfSpinLockAcquire(Dev->RtkitDvaLock);
    ntasi_agx_rtkit_dva_allocator_init(&Dev->RtkitDvaAllocator);
    WdfSpinLockRelease(Dev->RtkitDvaLock);
    /* StartAsc initialized this exact transport before asserting the CPU
     * start bit. Do not overwrite it here: on an RTKit-init failure it is
     * the only handle that can stop the already-running coprocessor. */
    rc = ntasi_agx_rtkit_transport_init(
        &Dev->RtkitTransport, &Dev->AscTransport, &transportOps, Dev,
        AGXKMD_RTKIT_POLL_LIMIT);
    if (rc != NTASI_AGX_RTKIT_TRANSPORT_OK)
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    /* The GPU ASC was released exactly once while GFX was forced ACTIVE,
     * before this RTKit transport was constructed. This is Asahi's GPU
     * ownership boundary: wait for firmware HELLO without touching
     * CPU_CONTROL again and without sending IOP INIT first. WAKE is only for
     * a previously booted RTKit peer and is wrong here; on J414s 0.8.18 it
     * tried to enqueue INIT into the inherited full A2I FIFO. */
    Dev->RtkitTransport.rtkit.boot_mode =
        NTASI_RTKIT_BOOT_MODE_ALREADY_RELEASED;
    Dev->RtkitInitialized = TRUE;
    return STATUS_SUCCESS;
}

NTSTATUS
AgxkmdRtkitPlatformShutdown(PAGXKMD_DEVICE_CONTEXT Dev, BOOLEAN Sleep)
{
    NTSTATUS stopStatus = STATUS_SUCCESS;
    int rc;

    if (Dev == NULL)
        return STATUS_INVALID_PARAMETER;

    rc = NTASI_AGX_RTKIT_TRANSPORT_OK;
    if (Dev->RtkitInitialized) {
        rc = Sleep ? ntasi_agx_rtkit_transport_sleep(&Dev->RtkitTransport)
                   : ntasi_agx_rtkit_transport_quiesce(
                         &Dev->RtkitTransport);
    }

    /* A failed management handshake must not strand firmware-owned DMA
     * mappings. Stopping and reading back the ASC CPU is the independent
     * quiescence proof; only then may transport buffers be reclaimed. */
    if (Dev->AscCpuStarted) {
        ntasi_asc_cpu_stop(&Dev->AscTransport);
        if (ntasi_asc_cpu_running(&Dev->AscTransport))
            stopStatus = STATUS_DEVICE_HARDWARE_ERROR;
        else
            Dev->AscCpuStarted = FALSE;
    }
    if (!NT_SUCCESS(stopStatus))
        return stopStatus;

    if (Dev->RtkitInitialized &&
        rc != NTASI_AGX_RTKIT_TRANSPORT_OK) {
        (VOID)ntasi_agx_rtkit_transport_mark_firmware_quiesced(
            &Dev->RtkitTransport);
        rc = ntasi_agx_rtkit_transport_retry_release(
            &Dev->RtkitTransport);
        if (rc == NTASI_AGX_RTKIT_TRANSPORT_OK)
            rc = ntasi_agx_rtkit_transport_release(
                &Dev->RtkitTransport);
        if (rc != NTASI_AGX_RTKIT_TRANSPORT_OK)
            return STATUS_DEVICE_PROTOCOL_ERROR;
    }

    RtlZeroMemory(&Dev->RtkitTransport, sizeof(Dev->RtkitTransport));
    RtlZeroMemory(&Dev->AscTransport, sizeof(Dev->AscTransport));
    if (Dev->RtkitInitialized) {
        WdfSpinLockAcquire(Dev->RtkitDvaLock);
        ntasi_agx_rtkit_dva_allocator_init(&Dev->RtkitDvaAllocator);
        WdfSpinLockRelease(Dev->RtkitDvaLock);
    }
    Dev->RtkitInitialized = FALSE;
    return STATUS_SUCCESS;
}
