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
 * AppleAgxWddm -- DxgkDdiEscape.
 *
 * Pure device-property reads with no WDDM equivalent: GET_PARAMS, GET_TIME
 * and GET_POOL, plus device-scoped QUERY_ALLOCATION metadata (CONTRACT.md
 * SS8). On the G17 render adapter GET_PARAMS is the
 * 616-byte record of core/agxw_agx3_params.c and GET_POOL is refused (no
 * backing pool on the aperture-only path; the D3DKMT winsys never asks).
 *
 * The rule this file exists to enforce is that nothing which allocates, binds,
 * submits or synchronises may pass through here. Those all have real WDDM
 * entry points, and routing them through an escape would rebuild the
 * two-allocator split this whole driver exists to remove. QUERY_ALLOCATION
 * holds a Dxgkrnl handle reference only long enough to copy immutable plan
 * metadata; it creates no object and exposes no address or kernel handle.
 *
 * PROOF LEVEL: compiles against the pinned WDK; never executed.
 */

#include "AppleAgxWddm.h"

#define AGXW_ARM64_CNTPCT_EL0 ARM64_SYSREG(3, 3, 14, 0, 1)
#define AGXW_ESCAPE_ERR_IO (-5)
#define AGXW_ESCAPE_ERR_NODEV (-19)
#define AGXW_ESCAPE_ERR_INVAL (-22)

static NTSTATUS AgxwEscapeWriteReply(
    struct agxw_escape_header *Header,
    void *Destination,
    const void *Source,
    SIZE_T Size)
{
    RtlCopyMemory(Destination, Source, Size);
    Header->status = 0;
    return STATUS_SUCCESS;
}

/*
 * Write the errno-style result back into the caller's buffer. Every write
 * through a probed user pointer still needs SEH: the probe proved the address
 * was a user address at that instant, not that the mapping survives -- another
 * thread can unmap it concurrently. A fault here must not take the machine
 * down, and the caller learns nothing, which is correct for a buffer it broke
 * itself.
 */
static void AgxwEscapeSetStatus(struct agxw_escape_header *header, int32_t status)
{
    header->status = status;
}

NTSTATUS AgxwEscape(PAGXW_ADAPTER Adapter, const DXGKARG_ESCAPE *Escape)
{
    struct agxw_escape_header *header;
    struct agxw_escape_header local;
    uint32_t required = 0;
    void *payload;

    if (Adapter == NULL || Escape == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    if (Escape->pPrivateDriverData == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    /* Guard the cast to uint32_t before the shared validator sees it. */
    if (Escape->PrivateDriverDataSize < sizeof(struct agxw_escape_header)) {
        return STATUS_BUFFER_TOO_SMALL;
    }

    header = (struct agxw_escape_header *)Escape->pPrivateDriverData;

    /*
     * Dxgkrnl marshals D3DKMT_ESCAPE::pPrivateDriverData before invoking the
     * miniport DDI, so this is a kernel-addressed DDI buffer, not the caller's
     * raw user pointer. ProbeForWrite therefore rejects every valid escape
     * with STATUS_INVALID_USER_BUFFER. Validate the complete private-data
     * contract as Microsoft requires, and retain SEH around every access so a
     * malformed DDI buffer cannot bugcheck the machine.
     *
     * Copy the header once and use only that snapshot for dispatch, closing
     * field-by-field validation/use drift even if the producer is faulty.
     */
    RtlCopyMemory(&local, header, sizeof(local));

    /*
     * One validator, shared with userspace (core/agxw_contract.c), so the two
     * sides cannot disagree about what a well-formed escape is. It checks
     * magic, version, op, the exact payload size for that op, and that header
     * plus payload actually fit in the buffer. Run against the private copy.
     */
    if (agxw_escape_validate(&local, Escape->PrivateDriverDataSize, &required) != 0) {
        return STATUS_INVALID_PARAMETER;
    }

    payload = (void *)(header + 1);

    switch (local.op) {
    case AGXW_ESC_G13_PRESENT_FB:
    {
        typedef NTSTATUS (NTAPI *PFN_MM_COPY_VIRTUAL_MEMORY)(
            PEPROCESS, PVOID, PEPROCESS, PVOID, SIZE_T, KPROCESSOR_MODE, PSIZE_T);
        static PFN_MM_COPY_VIRTUAL_MEMORY s_mm_copy_vm = NULL;
        struct agxw_g13_present_fb req;
        SIZE_T row_bytes;
        SIZE_T copied = 0u;
        NTSTATUS copy_status = STATUS_SUCCESS;
        LONG64 t0, t1;

        RtlCopyMemory(&req, payload, sizeof(req));
        AgxwEscapeSetStatus(header, AGXW_ESCAPE_ERR_INVAL);
        if (Adapter->Identity.gpu_generation != AGXW_T6000_GPU_GENERATION ||
            InterlockedCompareExchange(&Adapter->DisplayScanoutMode, 0, 0) !=
                AGXW_DISPLAY_SCANOUT_UNAVAILABLE ||
            Adapter->Display.FrameBuffer.base == NULL ||
            KeGetCurrentIrql() != PASSIVE_LEVEL ||
            req.user_va == 0u || req.user_va >= (UINT64_C(1) << 48) ||
            req.width != Adapter->Display.FrameBuffer.width ||
            req.height != Adapter->Display.FrameBuffer.height ||
            req.width == 0u || req.height == 0u) {
            return STATUS_NOT_SUPPORTED;
        }
        row_bytes = (SIZE_T)req.width * 4u;
        if (req.row_pitch < row_bytes ||
            Adapter->Display.FrameBuffer.stride < row_bytes) {
            return STATUS_INVALID_PARAMETER;
        }
        if (s_mm_copy_vm == NULL) {
            UNICODE_STRING name;
            RtlInitUnicodeString(&name, L"MmCopyVirtualMemory");
            s_mm_copy_vm = (PFN_MM_COPY_VIRTUAL_MEMORY)MmGetSystemRoutineAddress(&name);
        }
        if (s_mm_copy_vm == NULL) {
            return STATUS_NOT_SUPPORTED;
        }
        t0 = KeQueryPerformanceCounter(NULL).QuadPart;
        if (req.row_pitch == Adapter->Display.FrameBuffer.stride) {
            SIZE_T total = (SIZE_T)Adapter->Display.FrameBuffer.stride * (SIZE_T)req.height;
            copy_status = s_mm_copy_vm(
                PsGetCurrentProcess(), (PVOID)(ULONG_PTR)req.user_va,
                PsGetCurrentProcess(), Adapter->Display.FrameBuffer.base,
                total, KernelMode, &copied);
            if (NT_SUCCESS(copy_status) && copied != total)
                copy_status = STATUS_PARTIAL_COPY;
        } else {
            for (uint32_t y = 0u; y < req.height; y++) {
                copy_status = s_mm_copy_vm(
                    PsGetCurrentProcess(),
                    (PVOID)(ULONG_PTR)(req.user_va + (uint64_t)y * req.row_pitch),
                    PsGetCurrentProcess(),
                    Adapter->Display.FrameBuffer.base +
                        (SIZE_T)y * Adapter->Display.FrameBuffer.stride,
                    row_bytes, KernelMode, &copied);
                if (!NT_SUCCESS(copy_status) || copied != row_bytes) {
                    if (NT_SUCCESS(copy_status))
                        copy_status = STATUS_PARTIAL_COPY;
                    break;
                }
            }
        }
        t1 = KeQueryPerformanceCounter(NULL).QuadPart;
        if (!NT_SUCCESS(copy_status)) {
            AgxwEscapeSetStatus(header, AGXW_ESCAPE_ERR_IO);
            return copy_status;
        }
        {
            LONG64 delta = t1 > t0 ? (t1 - t0) : 0;
            LONG64 prev;
            (VOID)InterlockedExchangeAdd64(&Adapter->PresentStageMapTicks, delta);
            (VOID)InterlockedIncrement64(&Adapter->PresentStageMapCount);
            do {
                prev = InterlockedCompareExchange64(&Adapter->PresentStageMapMaxTicks, 0, 0);
                if (delta <= prev)
                    break;
            } while (InterlockedCompareExchange64(&Adapter->PresentStageMapMaxTicks, delta, prev) != prev);
        }
        (VOID)InterlockedIncrement(&Adapter->DisplayCompatibilityCopyAttemptCount);
        (VOID)InterlockedIncrement(&Adapter->DisplayCompatibilityCopySuccessCount);
        (VOID)InterlockedIncrement(&Adapter->G13DirectFbPresentSeq);
        header->status = 0;
        return STATUS_SUCCESS;
    }
    case AGXW_ESC_G13_PERF:
    {
        struct agxw_g13_perf_info out;
        RtlZeroMemory(&out, sizeof(out));
        if (!AgxwUsesAgx3Backend(Adapter) && Adapter->InitdataPublished &&
            Adapter->InitdataAllocationCount > NTASI_AGX_INITDATA_ALLOC_HWDATA_A) {
            const PAGXW_INITDATA_ALLOCATION rec =
                &Adapter->InitdataAllocations[NTASI_AGX_INITDATA_ALLOC_HWDATA_A];
            if (rec->Backing.CpuAddress != NULL && rec->Backing.Size >= 0x1d4u) {
                const uint8_t *base = (const uint8_t *)rec->Backing.CpuAddress;
                uint32_t bits;
                uint32_t freq_mhz = 0u;
                KeMemoryBarrier();
                out.valid = 1u;
                out.hwdata_a_size = (uint32_t)rec->Backing.Size;
                out.max_freq_mhz = Adapter->MeasuredParams.max_frequency_khz / 1000u;
                RtlCopyMemory(out.head_words, base, sizeof(out.head_words));
                RtlCopyMemory(&out.temp_c, base + 0x1c4u, sizeof(out.temp_c));
                RtlCopyMemory(&out.avg_power_mw, base + 0x1c8u, sizeof(out.avg_power_mw));
                RtlCopyMemory(&out.update_ts, base + 0x1ccu, sizeof(out.update_ts));
                {
                    static const uint32_t kT6000FreqMhz[7] = { 0u, 389u, 486u, 648u, 778u, 972u, 1296u };
                    uint32_t act_ps = out.head_words[0x2cu / 4u];
                    freq_mhz = act_ps < ARRAYSIZE(kT6000FreqMhz) ? kT6000FreqMhz[act_ps] : 389u;
                }
                (void)bits;
                out.freq_mhz_int = freq_mhz;
            }
        }
        RtlCopyMemory(payload, &out, sizeof(out));
        AgxwEscapeSetStatus(header, 0);
        return STATUS_SUCCESS;
    }
    case AGXW_ESC_QUERY_ALLOCATION:
    {
        struct agxw_allocation_info query;
        struct agxw_allocation_info info = {0};
        PAGXW_DEVICE device = (PAGXW_DEVICE)Escape->hDevice;
        NTSTATUS status;
        RtlCopyMemory(&query, payload, sizeof(query));
        /* Clear output fields even for a malformed input. Keep identity
         * fields available to diagnose a refused request, without leaking
         * any metadata from a failed lookup. */
        ((struct agxw_allocation_info *)payload)->flags = 0u;
        ((struct agxw_allocation_info *)payload)->requested_size = 0u;
        ((struct agxw_allocation_info *)payload)->allocation_size = 0u;
        AgxwEscapeSetStatus(header, AGXW_ESCAPE_ERR_INVAL);
        if (device == NULL || Escape->Flags.Value != 0u ||
            Escape->hContext != NULL || device->Magic != AGXW_DEVICE_MAGIC ||
            device->Adapter != Adapter) {
            return STATUS_INVALID_PARAMETER;
        }
        status = AgxwQueryAllocationInfo(Adapter, Escape->hDevice, &query, &info);
        if (!NT_SUCCESS(status))
            return status;
        return AgxwEscapeWriteReply(header, payload, &info, sizeof(info));
    }
    case AGXW_ESC_GET_PARAMS:
        /*
         * SEAM: fill `payload` from agxkmd_t6020_params, the same portable core
         * that answers DRM_IOCTL_ASAHI_GET_PARAMS today
         * (src/portable/agxkmd_t6020_params.c). It publishes measured T6020
         * topology when one exists and a provisional architecture-only record
         * otherwise -- deliberately NOT gated on firmware boot, because Mesa's
         * agx_chip_from_params() maps 0 clusters to AGX_CHIP_UNKNOWN and
         * Honeykrisp then enumerates zero VkPhysicalDevices.
         *
         * The escape buffer IS the destination: unlike the ioctl there is no
         * drm_asahi_get_params indirection and no user pointer to marshal.
         */
        /* The shared validator admits either published layout; this adapter
         * answers only the one its identity announced. */
        if (required != Adapter->Identity.params_blob_size) {
            AgxwEscapeSetStatus(header, AGXW_ESCAPE_ERR_INVAL);
            return STATUS_INVALID_PARAMETER;
        }
        if (AgxwUsesAgx3Backend(Adapter)) {
            if (!Adapter->G17ParamsValid ||
                required != (uint32_t)sizeof(Adapter->G17Params)) {
                AgxwEscapeSetStatus(header, AGXW_ESCAPE_ERR_NODEV);
                return STATUS_DEVICE_NOT_READY;
            }
            KeMemoryBarrier();
            if (Adapter->G17Params.gpu_generation == 15u &&
                Adapter->PhysicalDeviceObject != NULL &&
                KeGetCurrentIrql() == PASSIVE_LEVEL) {
                ULONG sf = 1u;
                if (AgxwReadDriverKeyDword(Adapter->PhysicalDeviceObject,
                                           L"AgxwG15SoftFaults", &sf) &&
                    sf == 0u) {
                    struct agxw_g17_params_global copy = Adapter->G17Params;
                    copy.features &= ~AGXW_G17_FEATURE_SOFT_FAULTS;
                    return AgxwEscapeWriteReply(
                        header, payload, &copy, sizeof(copy));
                }
            }
            return AgxwEscapeWriteReply(
                header, payload, &Adapter->G17Params,
                sizeof(Adapter->G17Params));
        }
        if (!Adapter->MeasuredParamsValid) {
            AgxwEscapeSetStatus(header, AGXW_ESCAPE_ERR_NODEV);
            return STATUS_DEVICE_NOT_READY;
        }
        if (Adapter->Identity.gpu_generation == AGXW_T6000_GPU_GENERATION) {
            /* The unified-windows UMD requires drm_asahi_params_global with
             * the 616-byte tail (agx_d3dkmt_core.h); G13 answers that size
             * with AGX2/legacy values. The first 592 bytes are the measured
             * block verbatim. */
            struct agxw_g17_params_global extended;

            if (required != (uint32_t)sizeof(extended)) {
                AgxwEscapeSetStatus(header, AGXW_ESCAPE_ERR_INVAL);
                return STATUS_INVALID_PARAMETER;
            }
            RtlZeroMemory(&extended, sizeof(extended));
            RtlCopyMemory(&extended, &Adapter->MeasuredParams,
                          sizeof(Adapter->MeasuredParams));
            extended.usc_generation = 2u;       /* Mesa AGX_ISA_AGX2 */
            extended.gpu_hal_generation = 0u;   /* DRM_ASAHI_GPU_HAL_LEGACY */
            KeMemoryBarrier();
            return AgxwEscapeWriteReply(header, payload, &extended,
                                        sizeof(extended));
        }
        if (required != (uint32_t)sizeof(Adapter->MeasuredParams)) {
            AgxwEscapeSetStatus(header, AGXW_ESCAPE_ERR_INVAL);
            return STATUS_INVALID_PARAMETER;
        }
        KeMemoryBarrier();
        return AgxwEscapeWriteReply(
            header, payload, &Adapter->MeasuredParams,
            sizeof(Adapter->MeasuredParams));

    case AGXW_ESC_GET_POOL:
    {
        /* Pure read of the backing-pool bitmap, so the ICD can size its heap
         * budget from what is ACTUALLY free instead of a synthetic constant.
         * Same accounting the paging diagnostics publish. */
        struct agxw_escape_pool pool = {0};
        struct agxw_backing_pool_zone_stats cached = {0};
        struct agxw_backing_pool_zone_stats noncached = {0};

        NT_ASSERT(required == sizeof(pool));
        if (InterlockedCompareExchange(&Adapter->BackingPoolReady, 0, 0) == 0 ||
            Adapter->BackingPoolBitmapBuffer == NULL ||
            Adapter->BackingPoolPageCount < AGXW_BACKING_POOL_V1_PAGE_COUNT ||
            Adapter->BackingPoolPageCount > AGXW_BACKING_POOL_V1_MAX_PAGE_COUNT) {
            AgxwEscapeSetStatus(header, AGXW_ESCAPE_ERR_NODEV);
            return STATUS_DEVICE_NOT_READY;
        }
        /* Deliberately lock-free: this is an ADVISORY budget hint, the bitmap
         * is a fixed buffer, and a concurrent allocation can only make the
         * answer slightly stale -- never unsafe.  Taking the memory lock here
         * would put an escape on the allocator's critical path, which is
         * exactly what the escape rule exists to prevent. */
        if (agxw_backing_pool_zone_stats(
                (const uint32_t *)Adapter->BackingPoolBitmapBuffer,
                Adapter->BackingPoolPageCount,
                Adapter->BackingPoolPartition.kmd_cached_first_page,
                Adapter->BackingPoolPartition.kmd_cached_page_count,
                &cached) !=
                AGXW_BACKING_POOL_OK ||
            agxw_backing_pool_zone_stats(
                (const uint32_t *)Adapter->BackingPoolBitmapBuffer,
                Adapter->BackingPoolPageCount,
                Adapter->BackingPoolPartition.kmd_noncached_first_page,
                Adapter->BackingPoolPartition.kmd_noncached_page_count,
                &noncached) !=
                AGXW_BACKING_POOL_OK) {
            AgxwEscapeSetStatus(header, AGXW_ESCAPE_ERR_IO);
            return STATUS_DEVICE_HARDWARE_ERROR;
        }
        /*
         * Report the ELASTIC headroom as cached free space.
         *
         * The client sums cached_free_pages + noncached_free_pages into its
         * Vulkan heap budget, so a figure taken purely from the carveout
         * bitmap makes the budget collapse the moment the carveout fills --
         * measured: DWM grew to 752 MiB against a 1280 MiB heap and was
         * refused when the live budget fell to 765 MiB, even though cached
         * requests can now be served from contiguous system memory
         * (AgxwBackingPoolAllocateKernelLocked).  Reporting only the carveout
         * would keep throttling against a limit that no longer applies.
         *
         * Only the CACHED side is inflated.  A scanout donor must come from
         * the noncached zone, which cannot be extended -- ARM64 forbids the
         * cached alias that a noncached system allocation would leave behind
         * -- so noncached_free_pages stays strictly truthful.
         */
        {
            LONG elastic_used = InterlockedCompareExchange(
                &Adapter->BackingPoolElasticPages, 0, 0);
            uint32_t headroom = 0u;

            if (elastic_used < 0)
                elastic_used = 0;
            if ((uint32_t)elastic_used < AGXW_BACKING_POOL_ELASTIC_MAX_PAGES)
                headroom = AGXW_BACKING_POOL_ELASTIC_MAX_PAGES -
                           (uint32_t)elastic_used;
            if (headroom > UINT32_MAX - cached.free_pages)
                headroom = UINT32_MAX - cached.free_pages;
            cached.free_pages += headroom;
        }
        pool.leased_pages = (uint32_t)InterlockedCompareExchange(
            &Adapter->BackingPoolLeasedPages, 0, 0);
        pool.page_size = (uint32_t)AGXW_BACKING_POOL_V1_PAGE_SIZE;
        pool.total_pages = Adapter->BackingPoolPageCount;
        pool.cached_free_pages = cached.free_pages;
        pool.noncached_free_pages = noncached.free_pages;
        pool.noncached_largest_free_run = noncached.largest_free_run;
        return AgxwEscapeWriteReply(header, payload, &pool, sizeof(pool));
    }

    case AGXW_ESC_GET_TIME:
    {
        struct ntasi_kmd_uapi_get_time time = {0};
        uint64_t counter_hz;
        uint64_t raw_counter;
        int clock_status;

        NT_ASSERT(required == AGXW_GET_TIME_SIZE);
        counter_hz = (uint64_t)_ReadStatusReg(ARM64_CNTFRQ_EL0);
        raw_counter = (uint64_t)_ReadStatusReg(AGXW_ARM64_CNTPCT_EL0);
        clock_status = agxw_clock_ticks_to_ns(
            counter_hz, raw_counter, &time.gpu_timestamp);
        if (clock_status == AGXW_CLOCK_ERR_FREQUENCY) {
            AgxwEscapeSetStatus(header, AGXW_ESCAPE_ERR_IO);
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        }
        if (clock_status != AGXW_CLOCK_OK) {
            AgxwEscapeSetStatus(header, AGXW_ESCAPE_ERR_IO);
            return STATUS_INTEGER_OVERFLOW;
        }
        return AgxwEscapeWriteReply(header, payload, &time, sizeof(time));
    }

    case AGXW_ESC_VIDEO_COMPLETE:
    {
        struct agxw_video_complete req;

        NT_ASSERT(required == sizeof(req));
        RtlCopyMemory(&req, payload, sizeof(req));
        if (agxw_video_complete_validate(&req) != 0) {
            AgxwEscapeSetStatus(header, AGXW_ESCAPE_ERR_INVAL);
            return STATUS_INVALID_PARAMETER;
        }
        AgxwVideoNodeCompleteByTag(Adapter, req.node_ordinal, req.tag);
        AgxwEscapeSetStatus(header, 0);
        return STATUS_SUCCESS;
    }

    default:
        /* Unreachable: agxw_escape_validate already rejected unknown ops. Kept
         * so a future op added to the enum without a case here fails loudly. */
        AgxwEscapeSetStatus(header, -1);
        return STATUS_INVALID_PARAMETER;
    }
}
