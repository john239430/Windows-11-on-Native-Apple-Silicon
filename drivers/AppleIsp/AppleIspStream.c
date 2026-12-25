/* SPDX-License-Identifier: MIT */
/*
 * AppleIsp -- the frame loop, in Windows terms.
 *
 * AppleIspStreamCore.c already holds every decision this file could get wrong
 * about the wire: which pool type a render buffer travels under, that a
 * returned IOVA matches on its low 32 bits only, that a BUF_T2H
 * acknowledgement carries ISP_IPC_BUFEXC_FLAG_ACK rather than being bare.  All
 * of that is host-tested.  What lives here is the part that cannot be tested
 * without a kernel: contiguous allocation, DART mapping, one thread that owns
 * the rings, and the copy into a KS client buffer.
 *
 * Reimplemented from the GPL-2.0 Linux driver drivers/media/platform/apple/isp/
 * (isp-v4l2.c isp_submit_buffers()/isp_bt_handle()) at Asahi linux-asahi
 * 030248d39b401c94695c9f7df2fed630d35120cd.  See LICENSES.md.
 *
 * ==========================================================================
 * THE THREADING RULE, WHICH IS THE WHOLE DESIGN
 * ==========================================================================
 * Exactly one thread touches a firmware ring outside AppleIspCommandSend: the
 * service thread started by AppleIspServiceStart.  The interrupt, the poll
 * timer and the Process handler all do the same thing -- set an event -- and
 * the service thread does the work at PASSIVE_LEVEL.  AppleIspServiceChannels
 * and AppleIspCommandSend both take CommandLock, so a CISP round trip and a
 * buffer return can never be halfway through the same ring at once.
 *
 * Slot bookkeeping is separate and finer grained: StateLock, a spin lock, is
 * the only thing the Process handler needs, so a frame copy never blocks the
 * firmware and a firmware return never blocks a frame copy.
 *
 * ==========================================================================
 * WHY THE FRAME IS COPIED
 * ==========================================================================
 * A DART page is 16 KiB and a Windows ARM64 page is 4 KiB, so a client
 * allocation cannot be handed to the ISP directly -- mapping it would need four
 * physically adjacent host pages per DART PTE, which nothing promises.  The
 * frame therefore lands in driver-owned contiguous memory and is copied out.
 * That copy is ~3 MiB per frame at 30 fps: real, ~90 MB/s, and the price of not
 * having a bounce path.  The surface stays marked `held` for its duration so
 * the firmware cannot render into a buffer being read.
 */

#include "AppleIsp.h"

/* ------------------------------------------------------------- IOVA lookup */

static PVOID AppleIspSurfaceContains(_In_ const NTASI_ISP_SURFACE *Surface,
                                     _In_ ULONGLONG Iova, _In_ ULONGLONG Size)
{
    ULONGLONG offset;

    if (Surface->Virtual == NULL || Surface->Size == 0u)
        return NULL;
    if (Iova < Surface->Iova)
        return NULL;

    offset = Iova - Surface->Iova;
    if (offset >= Surface->Size)
        return NULL;
    /* Size is bounded by Surface->Size here, so the addition cannot wrap. */
    if (Size > Surface->Size - offset)
        return NULL;

    return (PVOID)((PUCHAR)Surface->Virtual + offset);
}

PVOID AppleIspIovaToVirtual(_In_ PNTASI_ISP_DEVICE Device, _In_ ULONGLONG Iova,
                            _In_ ULONGLONG Size)
{
    PVOID found;
    ULONG i;

    if (Size == 0u)
        return NULL;

    found = AppleIspSurfaceContains(&Device->IpcSurface, Iova, Size);
    if (found != NULL)
        return found;
    found = AppleIspSurfaceContains(&Device->DataSurface, Iova, Size);
    if (found != NULL)
        return found;
    found = AppleIspSurfaceContains(&Device->ExtraSurface, Iova, Size);
    if (found != NULL)
        return found;
    found = AppleIspSurfaceContains(&Device->MetaSurface, Iova, Size);
    if (found != NULL)
        return found;

    for (i = 0; i < NTASI_ISP_FRAME_BUFFERS; i++) {
        found = AppleIspSurfaceContains(&Device->Frame[i], Iova, Size);
        if (found != NULL)
            return found;
    }

    for (i = 0; i < Device->SharedSurfaceCount; i++) {
        found = AppleIspSurfaceContains(&Device->SharedSurface[i], Iova, Size);
        if (found != NULL)
            return found;
    }

    return NULL;
}

/* -------------------------------------------------------------- allocation */

VOID AppleIspStreamRelease(_Inout_ PNTASI_ISP_DEVICE Device)
{
    if (Device->IsT8152) {
        AppleIspT8152StreamRelease(Device);
        return;
    }

    if (Device->Backend != NULL) {
        AppleIspDirectStreamRelease(Device);
        return;
    }

    KIRQL irql;
    ULONG i;

    PAGED_CODE();

    /*
     * CommandLock for the whole function, frees included.  Clearing
     * SurfacesAllocated under StateLock and then freeing outside it is not
     * enough: the service thread reads that flag once at the top of
     * AppleIspStreamHandleReturn and then works with the surfaces for as long
     * as the return list is, so the free has to be excluded against the same
     * lock that serialises the ring drain.
     */
    (VOID)KeWaitForSingleObject(&Device->CommandLock, Executive, KernelMode,
                                FALSE, NULL);

    KeAcquireSpinLock(&Device->StateLock, &irql);
    RtlZeroMemory(Device->MetaSlot, sizeof(Device->MetaSlot));
    RtlZeroMemory(Device->FrameSlot, sizeof(Device->FrameSlot));
    Device->ReadyHead = 0;
    Device->ReadyCount = 0;
    Device->SurfacesAllocated = FALSE;
    /*
     * The pin pointer is dropped HERE, under CommandLock, and not by the
     * caller afterwards.  AppleIspStreamHandleReturn reads it to poke
     * processing, and this is the one place that is exclusive against that
     * function -- clearing it outside would leave a window in which the
     * service thread holds a pointer to a pin that is being torn down.
     */
    Device->CapturePin = NULL;
    KeReleaseSpinLock(&Device->StateLock, irql);

    for (i = 0; i < NTASI_ISP_FRAME_BUFFERS; i++)
        AppleIspSurfaceDestroy(Device, &Device->Frame[i]);

    AppleIspSurfaceDestroy(Device, &Device->MetaSurface);
    RtlZeroMemory(&Device->Geometry, sizeof(Device->Geometry));

    (VOID)KeReleaseMutex(&Device->CommandLock, FALSE);
}

NTSTATUS AppleIspStreamAllocate(_Inout_ PNTASI_ISP_DEVICE Device,
                                _In_ const struct ntasi_isp_frame_geometry *Geometry)
{
    NTSTATUS status;
    ULONG i;

    PAGED_CODE();

    if (Device->SurfacesAllocated)
        return STATUS_INVALID_DEVICE_STATE;
    if (Geometry->total_size == 0u ||
        Geometry->plane_count > NTASI_ISP_BUFLIST_MAX_PLANES)
        return STATUS_INVALID_PARAMETER;

    Device->Geometry = *Geometry;

    /*
     * One allocation for all sixteen meta buffers.  NTASI_ISP_META_STRIDE is
     * the DART page multiple that holds ISP_META_SIZE, so every slot IOVA is
     * page aligned even though only the base of the surface was.
     */
    status = AppleIspSurfaceCreate(
        Device, (ULONGLONG)NTASI_ISP_META_BUFFERS * NTASI_ISP_META_STRIDE,
        &Device->MetaSurface);
    if (!NT_SUCCESS(status)) {
        NTASI_ISP_ERR("meta pool (%u x %u bytes) allocation failed (0x%08lx)",
                      NTASI_ISP_META_BUFFERS, (ULONG)NTASI_ISP_META_STRIDE,
                      status);
        goto failed;
    }

    for (i = 0; i < NTASI_ISP_META_BUFFERS; i++) {
        Device->MetaSlot[i].iova =
            Device->MetaSurface.Iova + (ULONGLONG)i * NTASI_ISP_META_STRIDE;
        Device->MetaSlot[i].submitted = false;
        Device->MetaSlot[i].held = false;
    }

    for (i = 0; i < NTASI_ISP_FRAME_BUFFERS; i++) {
        status = AppleIspSurfaceCreate(Device, Geometry->total_size,
                                       &Device->Frame[i]);
        if (!NT_SUCCESS(status)) {
            /*
             * Say which one failed and how big it was.  "Insufficient
             * resources" on the third of four 4 MiB contiguous allocations is
             * a fragmented machine, not a broken camera, and the two want
             * different fixes.
             */
            NTASI_ISP_ERR("frame buffer %lu of %u (%lu bytes contiguous) failed "
                          "(0x%08lx)",
                          i, NTASI_ISP_FRAME_BUFFERS, Geometry->total_size,
                          status);
            goto failed;
        }
        Device->FrameSlot[i].iova = Device->Frame[i].Iova;
        Device->FrameSlot[i].submitted = false;
        Device->FrameSlot[i].held = false;
    }

    /*
     * The low-32-bit return match is only sound if no two slots alias there.
     * The IOVA window makes that true, but "makes that true" is an argument
     * and this is a check -- and it costs one pass over twenty entries once
     * per stream start.
     */
    for (i = 0; i < NTASI_ISP_FRAME_BUFFERS; i++) {
        if (ntasi_isp_stream_find_slot(Device->FrameSlot, NTASI_ISP_FRAME_BUFFERS,
                                       Device->FrameSlot[i].iova) != i) {
            NTASI_ISP_ERR("frame IOVAs alias in their low 32 bits; refusing to "
                          "stream");
            status = STATUS_INTERNAL_ERROR;
            goto failed;
        }
    }
    for (i = 0; i < NTASI_ISP_META_BUFFERS; i++) {
        if (ntasi_isp_stream_find_slot(Device->MetaSlot, NTASI_ISP_META_BUFFERS,
                                       Device->MetaSlot[i].iova) != i) {
            NTASI_ISP_ERR("meta IOVAs alias in their low 32 bits; refusing to "
                          "stream");
            status = STATUS_INTERNAL_ERROR;
            goto failed;
        }
    }

    Device->ReadyHead = 0;
    Device->ReadyCount = 0;
    Device->SurfacesAllocated = TRUE;
    return STATUS_SUCCESS;

failed:
    AppleIspStreamRelease(Device);
    return status;
}

/* -------------------------------------------------------------- submission */

NTSTATUS AppleIspStreamSubmit(_Inout_ PNTASI_ISP_DEVICE Device)
{
    const struct ntasi_isp_channel *chan;
    struct ntasi_isp_channel *mutable;
    struct ntasi_isp_stream_plan plan;
    struct ntasi_isp_message request;
    struct ntasi_isp_message response;
    struct ntasi_isp_stream_slot meta[NTASI_ISP_META_BUFFERS];
    struct ntasi_isp_stream_slot frames[NTASI_ISP_FRAME_BUFFERS];
    KIRQL irql;
    ULONG slot;
    ULONG waited;
    ULONG i;
    NTSTATUS status = STATUS_IO_TIMEOUT;

    PAGED_CODE();

    if (!Device->SurfacesAllocated)
        return STATUS_INVALID_DEVICE_STATE;

    chan = ntasi_isp_channel_for_role(&Device->Channels,
                                      NTASI_ISP_CHAN_BUF_H2T);
    if (chan == NULL)
        return STATUS_DEVICE_NOT_READY;

    (VOID)KeWaitForSingleObject(&Device->CommandLock, Executive, KernelMode,
                                FALSE, NULL);

    /*
     * Snapshot the slot state under the spin lock and plan against the copy.
     * The Process handler can clear `held` at any moment; planning against live
     * state would let a slot be submitted while its flags were being changed,
     * and the commit below is what makes the snapshot authoritative.
     */
    KeAcquireSpinLock(&Device->StateLock, &irql);
    RtlCopyMemory(meta, Device->MetaSlot, sizeof(meta));
    RtlCopyMemory(frames, Device->FrameSlot, sizeof(frames));
    KeReleaseSpinLock(&Device->StateLock, irql);

    if (!ntasi_isp_stream_build_submission(
            Device->CommandBlock, (size_t)Device->Layout.cmd_space, meta,
            NTASI_ISP_META_BUFFERS, frames, NTASI_ISP_FRAME_BUFFERS,
            &Device->Geometry,
            ntasi_isp_stream_render_pool_type(NTASI_ISP_T6020_SCL1 != 0),
            &plan)) {
        NTASI_ISP_ERR("could not build a buffer submission into %lu bytes of "
                      "command area",
                      Device->Layout.cmd_space);
        status = STATUS_INVALID_PARAMETER;
        goto done;
    }

    /*
     * Nothing to give.  Not an error and not a send: a zero-entry list still
     * makes the firmware write 0x280 bytes back over the command area, which
     * would corrupt a CISP reply that happened to be sitting there.
     */
    if (plan.entry_count == 0u) {
        status = STATUS_SUCCESS;
        goto done;
    }

    mutable = &Device->Channels.channels[
        Device->Channels.role_index[NTASI_ISP_CHAN_BUF_H2T]];
    slot = mutable->cursor;

    /*
     * COMMIT BEFORE THE DOORBELL, not after the acknowledgement.
     *
     * The firmware owns these buffers from the instant the doorbell rings, and
     * it can hand one back on BUF_T2H before it acknowledges the submission
     * that gave it to us -- the wait loop below drains that channel, so the
     * return is processed while this function is still running.  Committing
     * afterwards would then overwrite the "not submitted" that return had just
     * written, leaving a buffer marked as owned by a firmware that no longer
     * has it: never resubmitted, never returned again, silently lost for the
     * life of the stream.
     *
     * Nothing is rolled back if the acknowledgement never comes.  A submission
     * the firmware did not acknowledge is a submission whose fate is unknown,
     * and re-offering a buffer it may already hold is worse than leaking one
     * until the stream is torn down.
     */
    KeAcquireSpinLock(&Device->StateLock, &irql);
    for (i = 0; i < plan.meta_count; i++)
        Device->MetaSlot[plan.meta[i]].submitted = true;
    for (i = 0; i < plan.frame_count; i++)
        Device->FrameSlot[plan.frame[i]].submitted = true;
    KeReleaseSpinLock(&Device->StateLock, irql);

    ntasi_isp_stream_submit_request(&request, Device->CommandIova, plan.length);
    AppleIspWriteMessage(Device, mutable, slot, &request);
    AppleIspRingDoorbell(Device, mutable);

    /*
     * Keep draining while waiting.  The firmware can raise a SHAREDMALLOC
     * request between accepting this submission and acknowledging it, and a
     * wait loop that only sleeps would sit here until the timeout while the
     * request it was blocked on went unanswered.  The nested
     * AppleIspServiceChannels re-acquires CommandLock recursively, which is
     * free, and cannot re-enter this function -- submission is only ever
     * driven from the service thread or from the pin's PAUSE transition.
     */
    for (waited = 0; waited < NTASI_ISP_SUBMIT_TIMEOUT_MS; waited++) {
        AppleIspReadMessage(Device, mutable, slot, &response);
        if (ntasi_isp_message_tx_acked(request.arg[0], response.arg[0])) {
            status = STATUS_SUCCESS;
            break;
        }
        AppleIspServiceChannels(Device);
        AppleIspDelayMs(1);
    }

    if (!NT_SUCCESS(status)) {
        Device->Telemetry.SubmitFailures++;
        NTASI_ISP_ERR("BUF_H2T submission of %lu buffers was not acknowledged "
                      "in %u ms",
                      plan.entry_count, NTASI_ISP_SUBMIT_TIMEOUT_MS);
        goto done;
    }

    mutable->cursor = ntasi_isp_channel_next_cursor(mutable->cursor,
                                                    mutable->num);
    Device->Telemetry.BuffersSubmitted += plan.entry_count;

done:
    (VOID)KeReleaseMutex(&Device->CommandLock, FALSE);
    return status;
}

/* ------------------------------------------------------------ return path */

/*
 * Record the luma instrument for a frame that is about to be queued.  Cheap
 * enough to run on every frame -- one byte read per sampled pixel, every 16th
 * row -- and it is the only thing that separates "a buffer came back" from "a
 * buffer came back with a picture in it" on a machine whose display driver
 * cannot be trusted to show you.
 */
#define NTASI_ISP_LUMA_ROW_STEP 16u

static VOID AppleIspRecordLuma(_Inout_ PNTASI_ISP_DEVICE Device, _In_ ULONG Slot)
{
    struct ntasi_isp_luma_stats stats;
    const NTASI_ISP_SURFACE *surface = &Device->Frame[Slot];

    if (surface->Virtual == NULL)
        return;

    if (!ntasi_isp_frame_luma_stats((const uint8_t *)surface->Virtual,
                                    (size_t)surface->Size,
                                    Device->Geometry.width,
                                    Device->Geometry.height,
                                    Device->Geometry.stride[0],
                                    NTASI_ISP_LUMA_ROW_STEP, &stats)) {
        Device->Telemetry.LumaValid = 0;
        return;
    }

    Device->Telemetry.LumaValid = 1;
    Device->Telemetry.LumaMean = stats.mean;
    Device->Telemetry.LumaMin = stats.min;
    Device->Telemetry.LumaMax = stats.max;
}

VOID AppleIspStreamHandleReturn(_Inout_ PNTASI_ISP_DEVICE Device,
                                _In_ const struct ntasi_isp_message *Request,
                                _Out_ struct ntasi_isp_message *Reply)
{
    struct ntasi_isp_buflist_entry entry;
    const uint8_t *list;
    uint64_t declared = Request->arg[1];
    uint64_t type = 0;
    uint64_t count = 0;
    BOOLEAN rendered;
    BOOLEAN woke = FALSE;
    KIRQL irql;
    uint64_t i;

    PAGED_CODE();

    /* The reply is unconditional.  Whatever this list turns out to be, the
     * firmware is waiting on an ACK and an unanswered slot stalls the ring. */
    ntasi_isp_stream_bt_reply(Reply, Request->arg[0]);

    if (!Device->SurfacesAllocated)
        return;

    /*
     * arg0 is a firmware-supplied IOVA into a surface the firmware asked this
     * driver to allocate.  Translating it through the surface table -- rather
     * than trusting it -- is what keeps a corrupted arg0 from becoming a
     * kernel-mode read of arbitrary memory.
     */
    list = (const uint8_t *)AppleIspIovaToVirtual(Device, Request->arg[0],
                                                  declared);
    if (list == NULL) {
        NTASI_ISP_ERR("BUF_T2H list at iova %I64x (%I64u bytes) is not in any "
                      "surface this driver mapped",
                      Request->arg[0], declared);
        Device->Telemetry.ReturnsUnmatched++;
        return;
    }

    if (!ntasi_isp_buflist_read_header(list, (size_t)declared, &type, &count) ||
        !ntasi_isp_buflist_return_is_sane(declared, count, declared)) {
        NTASI_ISP_ERR("BUF_T2H list is malformed: type %I64u, %I64u buffers in "
                      "%I64u bytes",
                      type, count, declared);
        Device->Telemetry.ReturnsUnmatched++;
        return;
    }

    /*
     * The whole batch is valid only when arg2 is exactly the RENDER flag.
     * Anything else means the buffers are back but their contents are not an
     * image -- they must be recycled, never delivered.
     */
    AppleIspAdvancePhase(Device, NtasiIspPhaseFirstBufferReturned);

    rendered = ntasi_isp_stream_return_is_rendered(Request->arg[2]) ? TRUE : FALSE;
    if (rendered)
        AppleIspAdvancePhase(Device, NtasiIspPhaseFirstFrameRendered);

    for (i = 0; i < count; i++) {
        uint32_t index;

        if (!ntasi_isp_buflist_read_entry(list, (size_t)declared, (uint32_t)i,
                                          &entry))
            break;

        Device->Telemetry.BuffersReturned++;

        if (ntasi_isp_stream_classify_return(&entry) ==
            NTASI_ISP_STREAM_RETURN_META) {
            index = ntasi_isp_stream_find_slot(Device->MetaSlot,
                                               NTASI_ISP_META_BUFFERS,
                                               entry.iova[0]);
            if (index == NTASI_ISP_STREAM_NO_SLOT) {
                Device->Telemetry.ReturnsUnmatched++;
                continue;
            }

            KeAcquireSpinLock(&Device->StateLock, &irql);
            Device->MetaSlot[index].submitted = false;
            KeReleaseSpinLock(&Device->StateLock, irql);
            woke = TRUE;
            continue;
        }

        index = ntasi_isp_stream_find_slot(Device->FrameSlot,
                                           NTASI_ISP_FRAME_BUFFERS,
                                           entry.iova[0]);
        if (index == NTASI_ISP_STREAM_NO_SLOT) {
            Device->Telemetry.ReturnsUnmatched++;
            continue;
        }

        if (!rendered) {
            /* Recycle immediately: the contents are not an image. */
            KeAcquireSpinLock(&Device->StateLock, &irql);
            Device->FrameSlot[index].submitted = false;
            Device->FrameSlot[index].held = false;
            KeReleaseSpinLock(&Device->StateLock, irql);
            Device->Telemetry.FramesDropped++;
            woke = TRUE;
            continue;
        }

        Device->Telemetry.FramesRendered++;
        AppleIspRecordLuma(Device, index);

        KeAcquireSpinLock(&Device->StateLock, &irql);
        Device->FrameSlot[index].submitted = false;
        if (Device->ReadyCount < NTASI_ISP_FRAME_BUFFERS) {
            Device->FrameSlot[index].held = true;
            Device->ReadyQueue[(Device->ReadyHead + Device->ReadyCount) %
                               NTASI_ISP_FRAME_BUFFERS] = index;
            Device->ReadyCount++;
            KeReleaseSpinLock(&Device->StateLock, irql);
        } else {
            /* Cannot happen: the queue has one entry per frame buffer and a
             * buffer can only be in one of the two states.  Recycle rather
             * than overwrite if it ever does. */
            Device->FrameSlot[index].held = false;
            KeReleaseSpinLock(&Device->StateLock, irql);
            Device->Telemetry.FramesDropped++;
        }
        woke = TRUE;
    }

    /*
     * What the firmware says it rendered.  Compared with the mode's output
     * size by whoever reads the telemetry: a mismatch means the crop/output
     * configuration did not take, which is invisible from the frame contents
     * on a machine with no display.
     */
    if (declared >= NTASI_ISP_BUFEXC_STAT_SIZE) {
        struct ntasi_isp_bufexc_stat stat;

        if (ntasi_isp_bufexc_stat_decode(list, (size_t)declared, &stat)) {
            Device->Telemetry.BesWidth = stat.bes_width;
            Device->Telemetry.BesHeight = stat.bes_height;
        }
    }

    if (woke) {
        InterlockedExchange(&Device->ResubmitPending, 1);
        if (Device->CapturePin != NULL)
            (VOID)KsPinAttemptProcessing(Device->CapturePin, TRUE);
    }
}

/* ---------------------------------------------------------- service thread */

VOID AppleIspServiceSignal(_Inout_ PNTASI_ISP_DEVICE Device)
{
    if (Device->ServiceRunning)
        (VOID)KeSetEvent(&Device->ServiceWake, IO_NO_INCREMENT, FALSE);
}

static VOID AppleIspPollDpc(_In_ PKDPC Dpc, _In_opt_ PVOID Context,
                            _In_opt_ PVOID Arg1, _In_opt_ PVOID Arg2)
{
    PNTASI_ISP_DEVICE device = (PNTASI_ISP_DEVICE)Context;

    UNREFERENCED_PARAMETER(Dpc);
    UNREFERENCED_PARAMETER(Arg1);
    UNREFERENCED_PARAMETER(Arg2);

    if (device != NULL) {
        if (device->IsT8152 && device->Streaming)
            AppleIspT8152WdtKick(device);
        else if (device->Backend != NULL && device->Backend->WdtKick != NULL && device->Streaming)
            device->Backend->WdtKick(device);
        AppleIspServiceSignal(device);
    }
}

VOID AppleIspPollStart(_Inout_ PNTASI_ISP_DEVICE Device)
{
    LARGE_INTEGER due;

    if (Device->PollActive)
        return;

    due.QuadPart = -(LONGLONG)NTASI_ISP_SERVICE_POLL_MS * 10000LL;
    Device->PollActive = TRUE;
    Device->Telemetry.PollTimerActive = 1;
    (VOID)KeSetTimerEx(&Device->PollTimer, due, (LONG)NTASI_ISP_SERVICE_POLL_MS,
                       &Device->PollDpc);
}

VOID AppleIspPollStop(_Inout_ PNTASI_ISP_DEVICE Device)
{
    PAGED_CODE();

    if (!Device->PollActive)
        return;

    Device->PollActive = FALSE;
    Device->Telemetry.PollTimerActive = 0;
    (VOID)KeCancelTimer(&Device->PollTimer);
    KeFlushQueuedDpcs();
}

static KSTART_ROUTINE AppleIspServiceRoutine;

static VOID AppleIspServiceRoutine(_In_ PVOID Context)
{
    PNTASI_ISP_DEVICE device = (PNTASI_ISP_DEVICE)Context;

    for (;;) {
        PVOID objects[2];
        NTSTATUS wait;

        objects[0] = &device->ServiceExit;
        objects[1] = &device->ServiceWake;

        wait = KeWaitForMultipleObjects(2, objects, WaitAny, Executive,
                                        KernelMode, FALSE, NULL, NULL);
        if (wait == STATUS_WAIT_0)
            break;

        if (device->Backend != NULL &&
            InterlockedExchange(&device->Direct.BgRestartPending, 0) != 0) {
            (VOID)KeWaitForSingleObject(&device->RestartLock, Executive,
                                        KernelMode, FALSE, NULL);
            if (!device->Streaming && device->CapturePin == NULL &&
                (device->Direct.NeedColdRestart ||
                 device->SharedSurfaceCount > 100u ||
                 device->Telemetry.CommandTimeouts > 0u)) {
                (VOID)AppleIspDirectColdRestart(device);
            }
            (VOID)KeReleaseMutex(&device->RestartLock, FALSE);
            continue;
        }

        device->Telemetry.ServiceTicks++;
        if (device->IsT8152)
            AppleIspT8152ServiceChannels(device);
        else if (device->Backend != NULL)
            AppleIspDirectServiceChannels(device);
        else
            AppleIspServiceChannels(device);

        /*
         * Poke processing whenever anything is waiting, not only when this
         * tick produced it.  The return path already does so for the frames it
         * queues; this covers the case where a Process call ended with frames
         * still in the queue -- because it ran out of client buffers, or
         * because AVStream chose not to call back -- and makes the frame loop's
         * liveness independent of any single reading of the AVStream
         * processing contract.
         */
        if (device->CapturePin != NULL) {
            KIRQL irql;
            ULONG ready;

            KeAcquireSpinLock(&device->StateLock, &irql);
            ready = device->ReadyCount;
            KeReleaseSpinLock(&device->StateLock, irql);

            if (ready != 0u)
                (VOID)KsPinAttemptProcessing(device->CapturePin, TRUE);
        }

        /*
         * Resubmission is the service thread's job and nobody else's.  The
         * Process handler could do it -- it runs at PASSIVE_LEVEL too -- but
         * then a client that stops reading would also stop the firmware being
         * fed, and the whole point of one ring owner is that this cannot
         * happen by accident.
         */
        if (InterlockedExchange(&device->ResubmitPending, 0) != 0 &&
            device->Streaming) {
            if (device->IsT8152)
                (VOID)AppleIspT8152StreamSubmit(device, FALSE);
            else if (device->Backend != NULL)
                (VOID)AppleIspDirectStreamSubmit(device, FALSE);
            else
                (VOID)AppleIspStreamSubmit(device);
        }
    }

    PsTerminateSystemThread(STATUS_SUCCESS);
}

NTSTATUS AppleIspServiceStart(_Inout_ PNTASI_ISP_DEVICE Device)
{
    HANDLE handle = NULL;
    NTSTATUS status;

    PAGED_CODE();

    if (Device->ServiceRunning)
        return STATUS_SUCCESS;

    KeInitializeEvent(&Device->ServiceWake, SynchronizationEvent, FALSE);
    KeInitializeEvent(&Device->ServiceExit, NotificationEvent, FALSE);
    KeInitializeTimerEx(&Device->PollTimer, NotificationTimer);
    KeInitializeDpc(&Device->PollDpc, AppleIspPollDpc, Device);

    Device->ServiceRunning = TRUE;

    status = PsCreateSystemThread(&handle, THREAD_ALL_ACCESS, NULL, NULL, NULL,
                                  AppleIspServiceRoutine, Device);
    if (!NT_SUCCESS(status)) {
        Device->ServiceRunning = FALSE;
        NTASI_ISP_ERR("could not create the ISP service thread (0x%08lx)",
                      status);
        return status;
    }

    /*
     * Keep a referenced object, not the handle: teardown has to wait for this
     * thread to actually exit before the device extension is freed, and
     * KeWaitForSingleObject needs the object.
     */
    status = ObReferenceObjectByHandle(handle, THREAD_ALL_ACCESS,
                                       *PsThreadType, KernelMode,
                                       &Device->ServiceThread, NULL);
    ZwClose(handle);

    if (!NT_SUCCESS(status)) {
        Device->ServiceThread = NULL;
        (VOID)KeSetEvent(&Device->ServiceExit, IO_NO_INCREMENT, FALSE);
        Device->ServiceRunning = FALSE;
        return status;
    }

    return STATUS_SUCCESS;
}

VOID AppleIspServiceStop(_Inout_ PNTASI_ISP_DEVICE Device)
{
    PAGED_CODE();

    if (!Device->ServiceRunning)
        return;

    AppleIspPollStop(Device);

    (VOID)KeSetEvent(&Device->ServiceExit, IO_NO_INCREMENT, FALSE);

    if (Device->ServiceThread != NULL) {
        (VOID)KeWaitForSingleObject(Device->ServiceThread, Executive, KernelMode,
                                    FALSE, NULL);
        ObDereferenceObject(Device->ServiceThread);
        Device->ServiceThread = NULL;
    }

    Device->ServiceRunning = FALSE;
}

/* --------------------------------------------------------- the KS Process */

/*
 * Take the frame at the head of the ready queue out of it and give the surface
 * back to the firmware.  The one place a slot leaves the queue, so a frame can
 * never be both queued and resubmitted.
 */
static VOID AppleIspReleaseReadySlot(_Inout_ PNTASI_ISP_DEVICE Device,
                                     _In_ ULONG Slot)
{
    KIRQL irql;

    KeAcquireSpinLock(&Device->StateLock, &irql);
    Device->FrameSlot[Slot].held = false;
    Device->ReadyHead = (Device->ReadyHead + 1u) % NTASI_ISP_FRAME_BUFFERS;
    if (Device->ReadyCount != 0u)
        Device->ReadyCount--;
    KeReleaseSpinLock(&Device->StateLock, irql);

    InterlockedExchange(&Device->ResubmitPending, 1);
    AppleIspServiceSignal(Device);
}

/*
 * Why a delivery attempt stopped.
 *
 * The distinction matters because AVStream re-triggers processing differently
 * for the two cases, and getting it wrong deadlocks the frame loop rather than
 * merely delaying it -- see AppleIspPinProcess.
 */
typedef enum _NTASI_ISP_DELIVERY {
    NtasiIspDelivered = 0,
    NtasiIspNoFrameReady,   /* the device side is empty */
    NtasiIspNoClientBuffer  /* the KS side is empty */
} NTASI_ISP_DELIVERY;

static FORCEINLINE UCHAR AppleIspClampByte(_In_ LONG Value)
{
    if (Value < 0)
        return 0u;
    if (Value > 255)
        return 255u;
    return (UCHAR)Value;
}

/* Pure-integer BT.601 NV12 -> top-down BGRA32 (MEDIASUBTYPE_RGB32) conversion. */
static VOID AppleIspConvertNv12ToBgra32(_In_reads_bytes_(Stride * Height * 3 / 2) const UCHAR *SrcNv12,
                                        _Out_writes_bytes_(Width * Height * 4) UCHAR *DstBgra,
                                        _In_ ULONG Width,
                                        _In_ ULONG Height,
                                        _In_ ULONG Stride)
{
    const UCHAR *yPlane = SrcNv12;
    const UCHAR *uvPlane = SrcNv12 + (SIZE_T)Stride * Height;
    ULONG y, x;

    for (y = 0; y < Height; y++) {
        const UCHAR *yRow = yPlane + (SIZE_T)y * Stride;
        const UCHAR *uvRow = uvPlane + (SIZE_T)(y >> 1) * Stride;
        UCHAR *dstRow = DstBgra + (SIZE_T)y * Width * 4u;

        for (x = 0; x + 1u < Width; x += 2u) {
            LONG d = (LONG)uvRow[x] - 128;
            LONG e = (LONG)uvRow[x + 1u] - 128;
            LONG rAdd = 409 * e + 128;
            LONG gAdd = -100 * d - 208 * e + 128;
            LONG bAdd = 516 * d + 128;

            LONG c0 = 298 * ((LONG)yRow[x] - 16);
            dstRow[x * 4u + 0u] = AppleIspClampByte((c0 + bAdd) >> 8);
            dstRow[x * 4u + 1u] = AppleIspClampByte((c0 + gAdd) >> 8);
            dstRow[x * 4u + 2u] = AppleIspClampByte((c0 + rAdd) >> 8);
            dstRow[x * 4u + 3u] = 0xFFu;

            LONG c1 = 298 * ((LONG)yRow[x + 1u] - 16);
            dstRow[x * 4u + 4u] = AppleIspClampByte((c1 + bAdd) >> 8);
            dstRow[x * 4u + 5u] = AppleIspClampByte((c1 + gAdd) >> 8);
            dstRow[x * 4u + 6u] = AppleIspClampByte((c1 + rAdd) >> 8);
            dstRow[x * 4u + 7u] = 0xFFu;
        }
    }
}

/* One ready frame into one client buffer. */
static NTASI_ISP_DELIVERY AppleIspDeliverOneFrame(_In_ PKSPIN Pin,
                                                  _Inout_ PNTASI_ISP_DEVICE Device)
{
    PKSSTREAM_POINTER leading;
    PKSSTREAM_HEADER header;
    const NTASI_ISP_SURFACE *surface;
    ULONG nv12Bytes = Device->Geometry.total_size;
    ULONG frameBytes = Device->OutputRgb32
                           ? (Device->Geometry.width * Device->Geometry.height * 4u)
                           : nv12Bytes;
    ULONG slot;
    KIRQL irql;

    KeAcquireSpinLock(&Device->StateLock, &irql);
    if (Device->ReadyCount == 0u) {
        KeReleaseSpinLock(&Device->StateLock, irql);
        return NtasiIspNoFrameReady;
    }
    slot = Device->ReadyQueue[Device->ReadyHead];
    KeReleaseSpinLock(&Device->StateLock, irql);

    leading = KsPinGetLeadingEdgeStreamPointer(Pin, KSSTREAM_POINTER_STATE_LOCKED);
    if (leading == NULL)
        return NtasiIspNoClientBuffer;

    header = leading->StreamHeader;
    surface = &Device->Frame[slot];

    if (leading->OffsetOut.Data == NULL ||
        leading->OffsetOut.Remaining < frameBytes ||
        surface->Virtual == NULL || surface->Size < nv12Bytes) {
        /*
         * A client buffer too small for the negotiated format.  Do not
         * part-fill it: a half-copied NV12 frame looks like a driver bug in
         * whatever renders it, whereas a zero-length sample is a documented
         * dropped frame.  Counted separately so the two are distinguishable
         * from telemetry alone.
         *
         * The frame is dropped WITH the buffer, not kept for the next one.
         * Keeping it would burn the client's whole queue one frame at a time
         * against a buffer size that is not going to change, which turns a
         * per-frame problem into a stalled stream.
         */
        Device->Telemetry.ShortKsBuffers++;
        Device->Telemetry.FramesDropped++;
        header->DataUsed = 0;
        KsStreamPointerUnlock(leading, TRUE);
        AppleIspReleaseReadySlot(Device, slot);
        return NtasiIspDelivered;
    }

    if (Device->OutputRgb32) {
        AppleIspConvertNv12ToBgra32((const UCHAR *)surface->Virtual,
                                    (UCHAR *)leading->OffsetOut.Data,
                                    Device->Geometry.width,
                                    Device->Geometry.height,
                                    Device->Geometry.stride[0]);
    } else {
        RtlCopyMemory(leading->OffsetOut.Data, surface->Virtual, nv12Bytes);
    }

    /*
     * Pure-C COM vtable mirror of IKsReferenceClock (ks.h:3967) so we can
     * stamp PresentationTime in FrameServer's master clock timebase instead
     * of a 0-based relative timestamp that FrameServer discards as expired.
     */
    typedef struct _ISP_REFCLK ISP_REFCLK;
    typedef struct _ISP_REFCLK_VTBL {
        NTSTATUS (NTAPI *QueryInterface)(ISP_REFCLK *, const GUID *, PVOID *);
        ULONG    (NTAPI *AddRef)(ISP_REFCLK *);
        ULONG    (NTAPI *Release)(ISP_REFCLK *);
        LONGLONG (NTAPI *GetTime)(ISP_REFCLK *);
        LONGLONG (NTAPI *GetPhysicalTime)(ISP_REFCLK *);
    } ISP_REFCLK_VTBL;
    struct _ISP_REFCLK { const ISP_REFCLK_VTBL *lpVtbl; };
    extern KSDDKAPI NTSTATUS NTAPI KsPinGetReferenceClockInterface(
        _In_ PKSPIN Pin, _Out_ PVOID *Interface);

    ISP_REFCLK *clk = NULL;
    LONGLONG pts = 0;
    BOOLEAN hasClock = FALSE;
    if (NT_SUCCESS(KsPinGetReferenceClockInterface(Pin, (PVOID *)&clk)) && clk != NULL) {
        pts = clk->lpVtbl->GetTime(clk);
        clk->lpVtbl->Release(clk);
        hasClock = TRUE;
    }

    if (Device->Telemetry.FramesDelivered == 0u && Device->IsT8152) {
        AppleIspT8152LogTagHex(Device, "\nDELIV0 hdrSz=0x", header->Size);
        AppleIspT8152LogTagHex(Device, " ext=0x", header->FrameExtent);
        AppleIspT8152LogTagHex(Device, " rem=0x", leading->OffsetOut.Remaining);
        AppleIspT8152LogTagHex(Device, " clk=0x", hasClock ? 1ULL : 0ULL);
        AppleIspT8152LogTagHex(Device, " pts=0x", (ULONGLONG)pts);
        AppleIspT8152LogTagHex(Device, " fb=0x", frameBytes);
    } else if (Device->Telemetry.FramesDelivered == 0u && Device->Backend != NULL) {
        AppleIspDirectLogTagHex(Device, "\nDELIV0 hdrSz=0x", header->Size);
        AppleIspDirectLogTagHex(Device, " ext=0x", header->FrameExtent);
        AppleIspDirectLogTagHex(Device, " rem=0x", leading->OffsetOut.Remaining);
        AppleIspDirectLogTagHex(Device, " clk=0x", hasClock ? 1ULL : 0ULL);
        AppleIspDirectLogTagHex(Device, " pts=0x", (ULONGLONG)pts);
        AppleIspDirectLogTagHex(Device, " fb=0x", frameBytes);
    }

    header->DataUsed = frameBytes;
    header->Duration = (LONGLONG)NTASI_ISP_FRAME_INTERVAL_100NS;
    header->PresentationTime.Time = pts;
    header->PresentationTime.Numerator = 1;
    header->PresentationTime.Denominator = 1;
    header->OptionsFlags = KSSTREAM_HEADER_OPTIONSF_DURATIONVALID |
                           KSSTREAM_HEADER_OPTIONSF_SPLICEPOINT |
                           (hasClock ? KSSTREAM_HEADER_OPTIONSF_TIMEVALID : 0u);
    if (header->Size >= sizeof(KSSTREAM_HEADER) + sizeof(KS_FRAME_INFO)) {
        PKS_FRAME_INFO frameInfo = (PKS_FRAME_INFO)(header + 1);
        RtlZeroMemory(frameInfo, sizeof(*frameInfo));
        frameInfo->ExtendedHeaderSize = sizeof(KS_FRAME_INFO);
        frameInfo->PictureNumber = (LONGLONG)Device->Telemetry.FramesDelivered + 1LL;
        frameInfo->DropCount = (LONGLONG)Device->Telemetry.FramesDropped;
        frameInfo->dwFrameFlags = KS_VIDEO_FLAG_FRAME;
    }

    KsStreamPointerAdvanceOffsetsAndUnlock(leading, 0, frameBytes, TRUE);

    /* Release the surface only after the copy, then let the service thread
     * hand it back to the firmware. */
    AppleIspReleaseReadySlot(Device, slot);
    Device->Telemetry.FramesDelivered++;
    return NtasiIspDelivered;
}

NTSTATUS AppleIspPinProcess(_In_ PKSPIN Pin)
{
    PKSDEVICE ksDevice = KsPinGetDevice(Pin);
    PNTASI_ISP_DEVICE device;
    NTASI_ISP_DELIVERY delivery;

    if (ksDevice == NULL || ksDevice->Context == NULL)
        return STATUS_INVALID_DEVICE_REQUEST;

    device = (PNTASI_ISP_DEVICE)ksDevice->Context;

    if (!device->SurfacesAllocated)
        return STATUS_PENDING;

    do {
        delivery = AppleIspDeliverOneFrame(Pin, device);
    } while (delivery == NtasiIspDelivered);

    /*
     * Count the client-starved case.  It is the difference between "the camera
     * is not producing frames" and "the application is not collecting them",
     * which look identical from FramesDelivered alone.
     */
    if (delivery == NtasiIspNoClientBuffer)
        device->Telemetry.ClientStarved++;

    /*
     * STATUS_PENDING, always, and never STATUS_SUCCESS.  "Restarting
     * Processing in AVStream" is explicit about both halves:
     *
     *   "Do not return STATUS_SUCCESS from the processing dispatch if the
     *    minidriver does not actually process data.  This causes AVStream to
     *    immediately call the minidriver again, resulting in an infinite loop
     *    between AVStream and the processing dispatch."
     *
     *   "if the minidriver's processing dispatch returns STATUS_PENDING when
     *    the associated queues are full, the minidriver will never be called
     *    on to resume processing.  If the minidriver sets STATUS_PENDING, the
     *    minidriver must call KsPinAttemptProcessing ... to resume."
     *
     * So PENDING is the only safe answer, and resuming is this driver's own
     * responsibility.  Two things discharge it, and both are needed:
     *
     *   - the service thread calls KsPinAttemptProcessing on any tick that
     *     finds the ready queue non-empty, which covers running out of frames
     *     and also covers running out of client buffers;
     *   - KSPIN_FLAG_INITIATE_PROCESSING_ON_EVERY_ARRIVAL makes every client
     *     buffer a trigger, rather than only one that arrives into a queue
     *     that is empty at the leading edge -- which is the default, and which
     *     a capture pin holding undelivered frames never satisfies.
     */
    return STATUS_PENDING;
}
