/* SPDX-License-Identifier: MIT */
/*
 * AppleMesaBio.c — WBDI surface and WDF plumbing. See AppleMesaBio.h for the
 * stack picture and AppleMesaBioCore.h for the logic this file is a shell
 * around.
 *
 * What is real here: the full WBDI IOCTL surface, asynchronous capture with
 * cancellation and a watchdog, the vendor control-unit protocol the adapters
 * speak, and the enrollment/index bookkeeping.
 *
 * What is NEEDS-HARDWARE: EvtPrepareHardware maps nothing and boots no SEP. The
 * device is currently expected to be root-enumerated with the stub backend (see
 * README.md, "Bring-up without hardware"). When the SEP work lands, the mailbox
 * mapping, the dart-sep DMA adapter and sep_boot() go into PrepareHardware and
 * the backend selection below picks mesa_bio_sep_construct instead.
 */

#include "AppleMesaBio.h"

#include <ntstrsafe.h>

/* ------------------------------------------------------------------ */
/* backend host services                                               */
/* ------------------------------------------------------------------ */
/*
 * Locking contract: every host callback runs with Context->Lock already held by
 * the caller that entered the backend (an IOCTL handler or the passive-level
 * timer), so none of them may take it again.
 *
 * The SEP backend will violate that the moment it completes from the mailbox
 * DPC. When it lands, it must marshal to the passive timer path rather than
 * calling complete() inline — that is the one place this shell will need real
 * work, and it is called out again in AppleMesaBioSep.c.
 */

static void AppleMesaBioHostLog(void *host, const char *msg)
{
    UNREFERENCED_PARAMETER(host);
    UNREFERENCED_PARAMETER(msg);   /* KdPrintEx compiles away in free builds */
    MESA_LOG(DPFLTR_INFO_LEVEL, "%s\n", msg);
}

static int AppleMesaBioHostArmTimer(void *host, uint32_t ms)
{
    PAPPLE_MESA_BIO_CONTEXT ctx = (PAPPLE_MESA_BIO_CONTEXT)host;

    (void)WdfTimerStart(ctx->Timer, WDF_REL_TIMEOUT_IN_MS(ms));
    return MESA_BIO_OK;
}

static void AppleMesaBioHostCancelTimer(void *host)
{
    PAPPLE_MESA_BIO_CONTEXT ctx = (PAPPLE_MESA_BIO_CONTEXT)host;

    (void)WdfTimerStop(ctx->Timer, FALSE);
}

/*
 * A capture finished. Encode the verdict into the pended WINBIO_CAPTURE_DATA
 * and complete it. If the request is gone (WbioSrvc cancelled, or the watchdog
 * already fired) the result is dropped — deliberately, because a late verdict
 * matched against a stale request is how a driver ends up unlocking a session
 * the user already abandoned.
 */
static void AppleMesaBioHostComplete(void *host, const mesa_bio_result_t *result)
{
    PAPPLE_MESA_BIO_CONTEXT ctx = (PAPPLE_MESA_BIO_CONTEXT)host;
    WDFREQUEST              request;
    PWINBIO_CAPTURE_DATA    out;
    size_t                  outLen;
    NTSTATUS                status;
    uint8_t                 blob[MESA_BIO_RESULT_SIZE];
    int                     encoded;

    ctx->CaptureArmed = FALSE;
    if (!ctx->PresenceArmed)
        (void)WdfTimerStop(ctx->Timer, FALSE);

    /* Enrollment progress is driven by the verdict, not by the caller. */
    if (ctx->CapturePurpose == (ULONG)MESA_BIO_PURPOSE_ENROLL &&
        ctx->Enroll.state == MESA_BIO_ENROLL_NEED_MORE) {
        (void)mesa_bio_enroll_accept(&ctx->Enroll, result);
    }

    status = WdfIoQueueRetrieveNextRequest(ctx->CaptureQueue, &request);
    if (!NT_SUCCESS(status)) {
        MESA_LOG(DPFLTR_INFO_LEVEL, "verdict %u with no pending request\n",
                 (unsigned)result->verdict);
        return;
    }

    status = WdfRequestRetrieveOutputBuffer(request, sizeof(WINBIO_CAPTURE_DATA),
                                            (PVOID *)&out, &outLen);
    if (!NT_SUCCESS(status)) {
        WdfRequestComplete(request, status);
        return;
    }

    encoded = mesa_bio_result_encode(result, blob, sizeof(blob));
    if (encoded < 0) {
        WdfRequestComplete(request, STATUS_INTERNAL_ERROR);
        return;
    }

    if (outLen < FIELD_OFFSET(WINBIO_CAPTURE_DATA, CaptureData.Data) + sizeof(blob)) {
        /*
         * WBDI's documented way of saying "call me again with a bigger buffer":
         * report the required size in PayloadSize and succeed the IOCTL with a
         * WinBioHresult of WINBIO_E_BAD_CAPTURE... no. Short buffers are a
         * caller bug here, and the adapter always sizes from GET_ATTRIBUTES.
         */
        WdfRequestComplete(request, STATUS_BUFFER_TOO_SMALL);
        return;
    }

    RtlZeroMemory(out, FIELD_OFFSET(WINBIO_CAPTURE_DATA, CaptureData.Data));
    out->PayloadSize =
        (ULONG)(FIELD_OFFSET(WINBIO_CAPTURE_DATA, CaptureData.Data) + sizeof(blob));
    out->WinBioHresult = S_OK;
    out->SensorStatus  = (result->verdict == MESA_BIO_VERDICT_LOCKOUT)
                             ? WINBIO_SENSOR_FAILURE
                             : WINBIO_SENSOR_ACCEPT;
    out->RejectDetail  = (WINBIO_REJECT_DETAIL)result->reject_detail;
    out->CaptureData.Size = (ULONG)sizeof(blob);
    RtlCopyMemory(out->CaptureData.Data, blob, sizeof(blob));

    WdfRequestCompleteWithInformation(request, STATUS_SUCCESS, out->PayloadSize);
}

/*
 * A finger arrived without anyone having asked. Complete every pended
 * NOTIFY_WAKE with WINBIO_WAKE_REASON_TOUCH.
 *
 * Only the finger-on edge is reported. WBDI's wake contract is "something
 * happened worth waking for", and finger-off is not that; delivering it too
 * would make a single touch look like two events to WbioSrvc.
 *
 * Note what this deliberately does NOT do: it does not complete a pended
 * capture. Presence says a finger is on the sensor, not whose it is, and the
 * enclave has not been asked to match anything yet.
 */
static void AppleMesaBioHostPresence(void *host, int finger_on)
{
    PAPPLE_MESA_BIO_CONTEXT ctx = (PAPPLE_MESA_BIO_CONTEXT)host;
    WDFREQUEST              request;
    PWINBIO_NOTIFY_WAKE     out;
    size_t                  outLen;
    NTSTATUS                status;

    ctx->FingerOn = finger_on ? TRUE : FALSE;
    if (!finger_on)
        return;

    for (;;) {
        status = WdfIoQueueRetrieveNextRequest(ctx->WakeQueue, &request);
        if (!NT_SUCCESS(status))
            break;

        status = WdfRequestRetrieveOutputBuffer(request, sizeof(*out),
                                                (PVOID *)&out, &outLen);
        if (!NT_SUCCESS(status)) {
            WdfRequestComplete(request, status);
            continue;
        }

        RtlZeroMemory(out, sizeof(*out));
        out->PayloadSize   = sizeof(WINBIO_NOTIFY_WAKE);
        out->WinBioHresult = S_OK;
        out->Reason        = WINBIO_WAKE_REASON_TOUCH;
        WdfRequestCompleteWithInformation(request, STATUS_SUCCESS, sizeof(*out));
    }
}

static const mesa_bio_host_ops_t g_HostOps = {
    AppleMesaBioHostComplete,
    AppleMesaBioHostArmTimer,
    AppleMesaBioHostCancelTimer,
    AppleMesaBioHostPresence,
    AppleMesaBioHostLog
};

/* TRUE when the backend can actually detect a touch on its own. */
static BOOLEAN AppleMesaBioPresenceCapable(PAPPLE_MESA_BIO_CONTEXT ctx)
{
    return ctx->Backend != NULL && ctx->Backend->ops->set_presence != NULL;
}

/* ------------------------------------------------------------------ */
/* timer: backend tick + capture watchdog                              */
/* ------------------------------------------------------------------ */

VOID
AppleMesaBioEvtTimer(
    WDFTIMER Timer
    )
{
    PAPPLE_MESA_BIO_CONTEXT ctx = AppleMesaBioGetContext(WdfTimerGetParentObject(Timer));

    WdfWaitLockAcquire(ctx->Lock, NULL);
    if (ctx->Backend != NULL && ctx->Backend->ops->tick != NULL)
        ctx->Backend->ops->tick(ctx->Backend);
    WdfWaitLockRelease(ctx->Lock);
}

/* ------------------------------------------------------------------ */
/* WBDI: attributes                                                    */
/* ------------------------------------------------------------------ */

static NTSTATUS
AppleMesaBioGetAttributes(
    PAPPLE_MESA_BIO_CONTEXT ctx,
    WDFREQUEST              Request
    )
{
    PWINBIO_SENSOR_ATTRIBUTES attrs;
    size_t                    len;
    NTSTATUS                  status;

    status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*attrs),
                                            (PVOID *)&attrs, &len);
    if (!NT_SUCCESS(status))
        return status;

    RtlZeroMemory(attrs, sizeof(*attrs));
    attrs->PayloadSize   = sizeof(WINBIO_SENSOR_ATTRIBUTES);
    attrs->WinBioHresult = S_OK;
    attrs->WinBioVersion.MajorVersion = WINBIO_WBDI_MAJOR_VERSION;
    attrs->WinBioVersion.MinorVersion = WINBIO_WBDI_MINOR_VERSION;
    attrs->SensorType    = WINBIO_TYPE_FINGERPRINT;
    attrs->SensorSubType = WINBIO_FP_SENSOR_SUBTYPE_TOUCH;

    /*
     * The advanced-sensor claim. MATCHING + DATABASE + PROCESSING is what tells
     * WbioSrvc not to expect samples it can run its own engine over, and it is
     * literally true here: the SEP does all three and we could not do any of
     * them if we wanted to.
     *
     * WINBIO_CAPABILITY_ENCRYPTION is deliberately not claimed. The sensor->SEP
     * link is encrypted, but that capability describes encrypting sample data
     * *to WinBio*, which is a different (and, without ESS, unused) contract.
     */
    attrs->Capabilities = WINBIO_CAPABILITY_SENSOR |
                          WINBIO_CAPABILITY_MATCHING |
                          WINBIO_CAPABILITY_DATABASE |
                          WINBIO_CAPABILITY_PROCESSING;

    /*
     * Claim WAKE only if the backend can really deliver a touch. Advertising it
     * otherwise gets NOTIFY_WAKE requests pended forever against a sensor that
     * will never report anything — worse than not offering the feature.
     */
    if (AppleMesaBioPresenceCapable(ctx))
        attrs->Capabilities |= WINBIO_CAPABILITY_WAKE;

    (void)RtlStringCchCopyW(attrs->ManufacturerName,
                            RTL_NUMBER_OF(attrs->ManufacturerName), L"Apple");
    (void)RtlStringCchCopyW(attrs->ModelName,
                            RTL_NUMBER_OF(attrs->ModelName), L"Mesa Touch ID");
    (void)RtlStringCchCopyW(attrs->SerialNumber,
                            RTL_NUMBER_OF(attrs->SerialNumber), L"");
    attrs->FirmwareVersion.MajorVersion = 0;
    attrs->FirmwareVersion.MinorVersion = 1;

    /*
     * No standard format is offered: an ANSI/ISO template is exactly the thing
     * that cannot be produced from an enclave that never exports one. The
     * engine adapter answers QueryPreferredFormat with a vendor UUID instead.
     */
    attrs->SupportedFormatEntries = 0;

    WdfRequestSetInformation(Request, sizeof(WINBIO_SENSOR_ATTRIBUTES));
    return STATUS_SUCCESS;
}

/* ------------------------------------------------------------------ */
/* WBDI: status / reset / indicator                                    */
/* ------------------------------------------------------------------ */

static WINBIO_SENSOR_STATUS
AppleMesaBioMapSensorState(
    mesa_bio_sensor_state_t state
    )
{
    switch (state) {
    case MESA_BIO_SENSOR_READY:          return WINBIO_SENSOR_READY;
    case MESA_BIO_SENSOR_BUSY:           return WINBIO_SENSOR_BUSY;
    case MESA_BIO_SENSOR_NOT_CALIBRATED: return WINBIO_SENSOR_NOT_CALIBRATED;
    case MESA_BIO_SENSOR_LOCKED_OUT:     return WINBIO_SENSOR_FAILURE;
    case MESA_BIO_SENSOR_FAILURE:
    default:                             return WINBIO_SENSOR_FAILURE;
    }
}

static NTSTATUS
AppleMesaBioGetSensorStatus(
    PAPPLE_MESA_BIO_CONTEXT ctx,
    WDFREQUEST              Request
    )
{
    PWINBIO_DIAGNOSTICS     diag;
    size_t                  len;
    NTSTATUS                status;
    mesa_bio_sensor_state_t state = MESA_BIO_SENSOR_FAILURE;

    status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*diag),
                                            (PVOID *)&diag, &len);
    if (!NT_SUCCESS(status))
        return status;

    if (ctx->Backend != NULL)
        (void)ctx->Backend->ops->status(ctx->Backend, &state);

    RtlZeroMemory(diag, sizeof(*diag));
    diag->PayloadSize   = sizeof(WINBIO_DIAGNOSTICS);
    diag->WinBioHresult = S_OK;
    diag->SensorStatus  = AppleMesaBioMapSensorState(state);

    WdfRequestSetInformation(Request, sizeof(WINBIO_DIAGNOSTICS));
    return STATUS_SUCCESS;
}

static VOID
AppleMesaBioDrainManualQueue(
    WDFQUEUE Queue
    )
{
    WDFREQUEST req;

    while (NT_SUCCESS(WdfIoQueueRetrieveNextRequest(Queue, &req)))
        WdfRequestComplete(req, STATUS_CANCELLED);
}

static NTSTATUS
AppleMesaBioReset(
    PAPPLE_MESA_BIO_CONTEXT ctx
    )
{
    if (ctx->Backend == NULL)
        return STATUS_DEVICE_NOT_READY;

    ctx->CaptureArmed = FALSE;
    mesa_bio_enroll_discard(&ctx->Enroll);
    AppleMesaBioDrainManualQueue(ctx->CaptureQueue);
    return ctx->Backend->ops->reset(ctx->Backend) == MESA_BIO_OK
               ? STATUS_SUCCESS : STATUS_UNSUCCESSFUL;
}

/*
 * Indicator. Touch ID has no driver-controlled light of its own, so SET is
 * accepted and does nothing and GET reports UNKNOWN. Failing these outright is
 * worse than answering honestly: WbioSrvc treats an erroring unit as suspect.
 */
static NTSTATUS
AppleMesaBioSetIndicator(
    PAPPLE_MESA_BIO_CONTEXT ctx,
    WDFREQUEST              Request
    )
{
    PWINBIO_INDICATOR_STATUS in;
    size_t                   len;
    NTSTATUS                 status;

    status = WdfRequestRetrieveInputBuffer(Request, sizeof(*in),
                                           (PVOID *)&in, &len);
    if (!NT_SUCCESS(status))
        return status;
    if (ctx->Backend == NULL)
        return STATUS_DEVICE_NOT_READY;

    return ctx->Backend->ops->indicator(ctx->Backend,
                                        (*in == WINBIO_INDICATOR_ON) ? 1 : 0)
               == MESA_BIO_OK ? STATUS_SUCCESS : STATUS_NOT_SUPPORTED;
}

static NTSTATUS
AppleMesaBioGetIndicator(
    PAPPLE_MESA_BIO_CONTEXT ctx,
    WDFREQUEST              Request
    )
{
    PWINBIO_INDICATOR_STATUS out;
    size_t                   len;
    NTSTATUS                 status;

    UNREFERENCED_PARAMETER(ctx);

    status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*out),
                                            (PVOID *)&out, &len);
    if (!NT_SUCCESS(status))
        return status;

    /* WBDI has only ON and OFF — there is no UNKNOWN — and Touch ID has no
     * driver-controlled light, so OFF is the honest constant answer. */
    *out = WINBIO_INDICATOR_OFF;
    WdfRequestSetInformation(Request, sizeof(*out));
    return STATUS_SUCCESS;
}

/* ------------------------------------------------------------------ */
/* WBDI: capture                                                       */
/* ------------------------------------------------------------------ */

static mesa_bio_purpose_t
AppleMesaBioMapPurpose(
    WINBIO_BIR_PURPOSE Purpose
    )
{
    if ((Purpose & (WINBIO_PURPOSE_ENROLL |
                    WINBIO_PURPOSE_ENROLL_FOR_VERIFICATION |
                    WINBIO_PURPOSE_ENROLL_FOR_IDENTIFICATION)) != 0)
        return MESA_BIO_PURPOSE_ENROLL;
    if ((Purpose & WINBIO_PURPOSE_IDENTIFY) != 0)
        return MESA_BIO_PURPOSE_IDENTIFY;
    return MESA_BIO_PURPOSE_VERIFY;
}

static NTSTATUS
AppleMesaBioCaptureData(
    PAPPLE_MESA_BIO_CONTEXT ctx,
    WDFREQUEST              Request
    )
{
    PWINBIO_CAPTURE_PARAMETERS params;
    size_t                     len;
    NTSTATUS                   status;
    mesa_bio_purpose_t         purpose;
    uint8_t                    slot    = MESA_BIO_SLOT_NONE;
    uint8_t                    faction = MESA_BIO_FACTION_DEFAULT;
    int                        rc;

    if (ctx->Backend == NULL)
        return STATUS_DEVICE_NOT_READY;
    if (ctx->Mode != MESA_BIO_MODE_ADVANCED)
        return STATUS_INVALID_DEVICE_STATE;
    if (ctx->CaptureArmed)
        return STATUS_DEVICE_BUSY;

    status = WdfRequestRetrieveInputBuffer(Request, sizeof(*params),
                                           (PVOID *)&params, &len);
    if (!NT_SUCCESS(status))
        return status;

    purpose = AppleMesaBioMapPurpose(params->Purpose);

    if (purpose == MESA_BIO_PURPOSE_ENROLL) {
        /*
         * The adapter must have opened a session with CTRL_ENROLL_BEGIN first:
         * that is where the slot is reserved and the duplicate check happens.
         * Capturing into an unreserved slot would let two identities race for
         * the same enclave slot.
         */
        if (ctx->Enroll.state != MESA_BIO_ENROLL_NEED_MORE)
            return STATUS_INVALID_DEVICE_STATE;
        slot    = ctx->Enroll.slot;
        faction = ctx->Enroll.faction;
    }

    status = WdfRequestForwardToIoQueue(Request, ctx->CaptureQueue);
    if (!NT_SUCCESS(status))
        return status;

    ctx->CaptureArmed   = TRUE;
    ctx->CapturePurpose = (ULONG)purpose;

#if defined(MESA_BIO_ENABLE_J804) && MESA_BIO_ENABLE_J804
    /* An enclave finger no Windows account maps to cannot identify anyone. */
    if (ctx->Backend == &ctx->J804.base)
        ctx->J804.IndexHasRecords = (mesa_bio_index_count(&ctx->Index) != 0U) ? TRUE : FALSE;
#endif
    rc = ctx->Backend->ops->begin_capture(ctx->Backend, purpose, faction, slot);
    if (rc != MESA_BIO_OK) {
        WDFREQUEST pended;

        ctx->CaptureArmed = FALSE;
        if (NT_SUCCESS(WdfIoQueueRetrieveNextRequest(ctx->CaptureQueue, &pended)))
            WdfRequestComplete(pended, STATUS_UNSUCCESSFUL);
        return STATUS_PENDING;   /* already completed above */
    }

    /* The backend armed the timer in begin_capture; see AppleMesaBio.h. */
    return STATUS_PENDING;
}

/*
 * WbioSrvc cancelled while the request sat in the manual queue. Tell the
 * backend to stand down so the enclave is not left mid-operation.
 */
static VOID
AppleMesaBioEvtCaptureCanceled(
    WDFQUEUE   Queue,
    WDFREQUEST Request
    )
{
    PAPPLE_MESA_BIO_CONTEXT ctx =
        AppleMesaBioGetContext(WdfIoQueueGetDevice(Queue));

    WdfWaitLockAcquire(ctx->Lock, NULL);
    if (ctx->Backend != NULL)
        (void)ctx->Backend->ops->cancel(ctx->Backend);
    ctx->CaptureArmed = FALSE;
    if (!ctx->PresenceArmed)
        (void)WdfTimerStop(ctx->Timer, FALSE);
    WdfWaitLockRelease(ctx->Lock);

    WdfRequestComplete(Request, STATUS_CANCELLED);
}

/* ------------------------------------------------------------------ */
/* WBDI: wake on touch                                                 */
/* ------------------------------------------------------------------ */

/*
 * Arm finger-detect if it is not already running. Idempotent: several callers
 * may have wake requests outstanding and the backend only needs telling once.
 */
static NTSTATUS
AppleMesaBioArmPresence(
    PAPPLE_MESA_BIO_CONTEXT ctx,
    BOOLEAN                 enable
    )
{
    int rc;

    if (!AppleMesaBioPresenceCapable(ctx))
        return STATUS_NOT_SUPPORTED;
    if (ctx->PresenceArmed == enable)
        return STATUS_SUCCESS;

    rc = ctx->Backend->ops->set_presence(ctx->Backend, enable ? 1 : 0);
    if (rc != MESA_BIO_OK)
        return (rc == MESA_BIO_ENOENT) ? STATUS_NOT_SUPPORTED : STATUS_UNSUCCESSFUL;

    ctx->PresenceArmed = enable;
    if (!enable)
        ctx->FingerOn = FALSE;
    return STATUS_SUCCESS;
}

static NTSTATUS
AppleMesaBioNotifyWake(
    PAPPLE_MESA_BIO_CONTEXT ctx,
    WDFREQUEST              Request
    )
{
    PWINBIO_NOTIFY_WAKE out;
    size_t              outLen;
    NTSTATUS            status;

    if (ctx->Backend == NULL)
        return STATUS_DEVICE_NOT_READY;

    /* Validate the output buffer before pending: discovering it is too small
     * only once a finger arrives would waste the touch. */
    status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*out),
                                            (PVOID *)&out, &outLen);
    if (!NT_SUCCESS(status))
        return status;

    status = AppleMesaBioArmPresence(ctx, TRUE);
    if (!NT_SUCCESS(status))
        return status;

    status = WdfRequestForwardToIoQueue(Request, ctx->WakeQueue);
    if (!NT_SUCCESS(status))
        return status;

    return STATUS_PENDING;
}

/*
 * The last wake request went away. Stop finger-detect: on real hardware it is a
 * powered detector, and leaving it armed with nobody listening costs battery
 * for nothing.
 */
static VOID
AppleMesaBioEvtWakeCanceled(
    WDFQUEUE   Queue,
    WDFREQUEST Request
    )
{
    PAPPLE_MESA_BIO_CONTEXT ctx =
        AppleMesaBioGetContext(WdfIoQueueGetDevice(Queue));
    ULONG                   remaining = 0;

    WdfRequestComplete(Request, STATUS_CANCELLED);

    WdfWaitLockAcquire(ctx->Lock, NULL);
    (void)WdfIoQueueGetState(ctx->WakeQueue, &remaining, NULL);
    if (remaining == 0)
        (void)AppleMesaBioArmPresence(ctx, FALSE);
    WdfWaitLockRelease(ctx->Lock);
}

/* ------------------------------------------------------------------ */
/* vendor control unit                                                 */
/* ------------------------------------------------------------------ */

static NTSTATUS
AppleMesaBioCtrlGetInfo(
    PAPPLE_MESA_BIO_CONTEXT ctx,
    PVOID                   Out,
    size_t                  OutLen,
    size_t                 *Written
    )
{
    mesa_bio_info_t        *info = (mesa_bio_info_t *)Out;
    mesa_bio_sensor_state_t state = MESA_BIO_SENSOR_FAILURE;

    if (OutLen < sizeof(*info))
        return STATUS_BUFFER_TOO_SMALL;

    if (ctx->Backend != NULL)
        (void)ctx->Backend->ops->status(ctx->Backend, &state);

    RtlZeroMemory(info, sizeof(*info));
    info->revision   = MESA_BIO_PROTOCOL_REVISION;
    info->max_slots  = MESA_BIO_MAX_SLOTS;
    info->enrolled   = (uint32_t)mesa_bio_index_count(&ctx->Index);
    info->generation = ctx->Index.generation;
    info->sensor_state     = (uint32_t)state;
    info->mode             = ctx->Mode;
    info->presence_capable = AppleMesaBioPresenceCapable(ctx) ? 1u : 0u;
    info->presence_armed   = ctx->PresenceArmed ? 1u : 0u;
    info->backend_is_sep = 0u;
#if defined(MESA_BIO_ENABLE_SEP) && MESA_BIO_ENABLE_SEP
    if (ctx->Backend == &ctx->Sep.base)
        info->backend_is_sep = 1u;
#endif
#if defined(MESA_BIO_ENABLE_J804) && MESA_BIO_ENABLE_J804
    if (ctx->Backend == &ctx->J804.base)
        info->backend_is_sep = 1u;
#endif

    *Written = sizeof(*info);
    return STATUS_SUCCESS;
}

static NTSTATUS
AppleMesaBioCtrlEnrollBegin(
    PAPPLE_MESA_BIO_CONTEXT ctx,
    PVOID In, size_t InLen,
    PVOID Out, size_t OutLen, size_t *Written
    )
{
    const mesa_bio_enroll_req_t *req = (const mesa_bio_enroll_req_t *)In;
    mesa_bio_enroll_rsp_t       *rsp = (mesa_bio_enroll_rsp_t *)Out;
    uint32_t                     required;
    int                          rc;

    if (InLen < sizeof(*req) || OutLen < sizeof(*rsp))
        return STATUS_BUFFER_TOO_SMALL;

    required = (req->required != 0) ? req->required : MESA_BIO_ENROLL_CAPTURES;

    rc = mesa_bio_enroll_begin(&ctx->Enroll, &ctx->Index,
                               (uint8_t)req->faction, required);
    if (rc == MESA_BIO_ENOSPC)
        return STATUS_INSUFFICIENT_RESOURCES;  /* all five slots taken */
    if (rc == MESA_BIO_EBUSY)
        return STATUS_DEVICE_BUSY;
    if (rc != MESA_BIO_OK)
        return STATUS_INVALID_PARAMETER;

    RtlZeroMemory(rsp, sizeof(*rsp));
    rsp->state    = (uint32_t)ctx->Enroll.state;
    rsp->slot     = ctx->Enroll.slot;
    rsp->required = ctx->Enroll.required;
    *Written = sizeof(*rsp);
    return STATUS_SUCCESS;
}

static NTSTATUS
AppleMesaBioCtrlEnrollStatus(
    PAPPLE_MESA_BIO_CONTEXT ctx,
    PVOID Out, size_t OutLen, size_t *Written
    )
{
    mesa_bio_enroll_rsp_t *rsp = (mesa_bio_enroll_rsp_t *)Out;

    if (OutLen < sizeof(*rsp))
        return STATUS_BUFFER_TOO_SMALL;

    RtlZeroMemory(rsp, sizeof(*rsp));
    rsp->state       = (uint32_t)ctx->Enroll.state;
    rsp->slot        = ctx->Enroll.slot;
    rsp->accepted    = ctx->Enroll.accepted;
    rsp->required    = ctx->Enroll.required;
    rsp->last_reject = ctx->Enroll.last_reject;
    *Written = sizeof(*rsp);
    return STATUS_SUCCESS;
}

static NTSTATUS
AppleMesaBioCtrlEnrollCommit(
    PAPPLE_MESA_BIO_CONTEXT ctx,
    PVOID In, size_t InLen
    )
{
    const mesa_bio_enroll_commit_req_t *req =
        (const mesa_bio_enroll_commit_req_t *)In;
    uint8_t faction = ctx->Enroll.faction;
    uint8_t slot    = ctx->Enroll.slot;
    int     rc;

    if (InLen < sizeof(*req))
        return STATUS_BUFFER_TOO_SMALL;
    if (req->id.sid_len == 0 || req->id.sid_len > MESA_BIO_MAX_SID_BYTES)
        return STATUS_INVALID_PARAMETER;
    if (ctx->Enroll.state != MESA_BIO_ENROLL_READY)
        return STATUS_INVALID_DEVICE_STATE;
    if (ctx->Backend == NULL)
        return STATUS_DEVICE_NOT_READY;

    /* Enclave first: if the SEP refuses to finalise the template, the index
     * must not gain a record pointing at a slot that holds nothing. */
    rc = ctx->Backend->ops->commit_slot(ctx->Backend, faction, slot);
    if (rc != MESA_BIO_OK)
        return STATUS_UNSUCCESSFUL;

    rc = mesa_bio_enroll_commit(&ctx->Enroll, &ctx->Index, req->id.sid,
                                req->id.sid_len, req->id.subfactor);
    if (rc != MESA_BIO_OK) {
        /* Roll the enclave back so a rejected commit does not strand a slot. */
        (void)ctx->Backend->ops->delete_slot(ctx->Backend, faction, slot);
        mesa_bio_enroll_discard(&ctx->Enroll);
        return (rc == MESA_BIO_EEXIST) ? STATUS_OBJECT_NAME_COLLISION
                                       : STATUS_UNSUCCESSFUL;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS
AppleMesaBioCtrlIndexEnum(
    PAPPLE_MESA_BIO_CONTEXT ctx,
    PVOID In, size_t InLen,
    PVOID Out, size_t OutLen, size_t *Written
    )
{
    const mesa_bio_index_enum_req_t *req = (const mesa_bio_index_enum_req_t *)In;
    mesa_bio_index_enum_rsp_t       *rsp = (mesa_bio_index_enum_rsp_t *)Out;
    const mesa_bio_record_t         *rec = NULL;
    size_t                           cursor;
    uint32_t                         max;

    if (InLen < sizeof(*req) || OutLen < sizeof(*rsp))
        return STATUS_BUFFER_TOO_SMALL;

    RtlZeroMemory(rsp, sizeof(*rsp));
    cursor = (size_t)req->cursor;
    max    = req->max_entries;
    if (max == 0 || max > MESA_BIO_MAX_RECORDS)
        max = MESA_BIO_MAX_RECORDS;

    while (rsp->count < max) {
        rec = mesa_bio_index_next(&ctx->Index, &cursor);
        if (rec == NULL)
            break;
        RtlCopyMemory(rsp->entries[rsp->count].id.sid, rec->sid, rec->sid_len);
        rsp->entries[rsp->count].id.sid_len   = rec->sid_len;
        rsp->entries[rsp->count].id.subfactor = rec->subfactor;
        rsp->entries[rsp->count].faction      = rec->faction;
        rsp->entries[rsp->count].slot         = rec->slot;
        rsp->count++;
    }
    rsp->cursor = (rec == NULL) ? 0u : (uint32_t)cursor;

    *Written = sizeof(*rsp);
    return STATUS_SUCCESS;
}

static NTSTATUS
AppleMesaBioCtrlIndexRemove(
    PAPPLE_MESA_BIO_CONTEXT ctx,
    PVOID In, size_t InLen
    )
{
    const mesa_bio_identity_t *id = (const mesa_bio_identity_t *)In;
    const mesa_bio_record_t   *rec;
    uint8_t                    faction;
    uint8_t                    slot;

    if (InLen < sizeof(*id))
        return STATUS_BUFFER_TOO_SMALL;
    if (id->sid_len == 0 || id->sid_len > MESA_BIO_MAX_SID_BYTES)
        return STATUS_INVALID_PARAMETER;

    rec = mesa_bio_index_find(&ctx->Index, id->sid, id->sid_len, id->subfactor);
    if (rec == NULL)
        return STATUS_NOT_FOUND;

    faction = rec->faction;
    slot    = rec->slot;

    /* Enclave first again: an index without its template is recoverable, a
     * template with no index entry is an orphaned enclave slot nobody can free. */
    if (ctx->Backend != NULL &&
        ctx->Backend->ops->delete_slot(ctx->Backend, faction, slot) != MESA_BIO_OK)
        return STATUS_UNSUCCESSFUL;

    return mesa_bio_index_remove(&ctx->Index, id->sid, id->sid_len,
                                 id->subfactor) == MESA_BIO_OK
               ? STATUS_SUCCESS : STATUS_NOT_FOUND;
}

/*
 * Drop every template. Enclave first, one slot at a time: a half-cleared enclave
 * with a fully-cleared index would leave templates nobody can reach or delete.
 */
static NTSTATUS
AppleMesaBioCtrlIndexClear(
    PAPPLE_MESA_BIO_CONTEXT ctx
    )
{
    const mesa_bio_record_t *rec;
    size_t                   cursor = 0;
    NTSTATUS                 status = STATUS_SUCCESS;

    if (ctx->Backend == NULL)
        return STATUS_DEVICE_NOT_READY;

    while ((rec = mesa_bio_index_next(&ctx->Index, &cursor)) != NULL) {
        if (ctx->Backend->ops->delete_slot(ctx->Backend, rec->faction,
                                           rec->slot) != MESA_BIO_OK)
            status = STATUS_UNSUCCESSFUL;
    }
    if (!NT_SUCCESS(status))
        return status;

    mesa_bio_enroll_discard(&ctx->Enroll);
    mesa_bio_index_init(&ctx->Index);
    return STATUS_SUCCESS;
}

/*
 * Every finger belonging to one identity — the "remove my fingerprints" button.
 *
 * The enclave side is a single operation (macOS BM_OP_REMOVE_USER_DATA), not a
 * loop, so a failure cannot leave a user half-deleted. It is only safe to use
 * when that identity owns every template in the faction, which with one faction
 * and one Windows account is the normal case; when it is not, this falls back to
 * deleting exactly the slots the index attributes to that identity, so nobody
 * else's finger goes with it.
 */
static NTSTATUS
AppleMesaBioCtrlIndexRemoveSid(
    PAPPLE_MESA_BIO_CONTEXT ctx,
    PVOID In, size_t InLen
    )
{
    const mesa_bio_identity_t *id = (const mesa_bio_identity_t *)In;
    const mesa_bio_record_t   *rec;
    size_t                     cursor = 0;
    size_t                     total = 0;
    size_t                     mine = 0;
    uint8_t                    faction = MESA_BIO_FACTION_DEFAULT;
    NTSTATUS                   status = STATUS_SUCCESS;

    if (InLen < sizeof(*id))
        return STATUS_BUFFER_TOO_SMALL;
    if (id->sid_len == 0 || id->sid_len > MESA_BIO_MAX_SID_BYTES)
        return STATUS_INVALID_PARAMETER;
    if (ctx->Backend == NULL)
        return STATUS_DEVICE_NOT_READY;

    while ((rec = mesa_bio_index_next(&ctx->Index, &cursor)) != NULL) {
        total++;
        if (rec->sid_len == id->sid_len &&
            RtlCompareMemory(rec->sid, id->sid, rec->sid_len) == rec->sid_len) {
            mine++;
            faction = rec->faction;
        }
    }
    if (mine == 0)
        return STATUS_NOT_FOUND;

    if (mine == total && ctx->Backend->ops->delete_all != NULL) {
        if (ctx->Backend->ops->delete_all(ctx->Backend, faction) != MESA_BIO_OK)
            return STATUS_UNSUCCESSFUL;
    } else {
        cursor = 0;
        while ((rec = mesa_bio_index_next(&ctx->Index, &cursor)) != NULL) {
            if (rec->sid_len != id->sid_len ||
                RtlCompareMemory(rec->sid, id->sid, rec->sid_len) != rec->sid_len)
                continue;
            if (ctx->Backend->ops->delete_slot(ctx->Backend, rec->faction,
                                               rec->slot) != MESA_BIO_OK)
                status = STATUS_UNSUCCESSFUL;
        }
        if (!NT_SUCCESS(status))
            return status;
    }

    (void)mesa_bio_index_remove_sid(&ctx->Index, id->sid, id->sid_len);
    return STATUS_SUCCESS;
}

static NTSTATUS
AppleMesaBioCtrlSimFinger(
    PAPPLE_MESA_BIO_CONTEXT ctx,
    PVOID In, size_t InLen
    )
{
    const mesa_bio_sim_req_t *req = (const mesa_bio_sim_req_t *)In;

    if (InLen < sizeof(*req))
        return STATUS_BUFFER_TOO_SMALL;
    if (ctx->Backend != &ctx->Stub.base)
        return STATUS_NOT_SUPPORTED;   /* never against a real enclave */
    if (req->verdict > (uint32_t)MESA_BIO_VERDICT_ERROR)
        return STATUS_INVALID_PARAMETER;

    mesa_bio_stub_set_finger(&ctx->Stub, (mesa_bio_verdict_t)req->verdict,
                             (uint8_t)req->faction, (uint8_t)req->slot,
                             (uint8_t)req->reject_detail);
    if (req->latency_ms != 0)
        mesa_bio_stub_set_latency(&ctx->Stub, req->latency_ms);
    return STATUS_SUCCESS;
}

/*
 * The control-unit IOCTLs are METHOD_BUFFERED, so the input and output buffers
 * are the same allocation: the first byte an op writes to `out` destroys the
 * request it is still reading from `in`. Every payload is small and bounded, so
 * the input is snapshotted here once and the handlers work from the copy.
 */
typedef union _MESA_BIO_CTRL_INPUT {
    mesa_bio_enroll_req_t        Enroll;
    mesa_bio_enroll_commit_req_t Commit;
    mesa_bio_identity_t          Identity;
    mesa_bio_index_enum_req_t    Enum;
    mesa_bio_sim_req_t           Sim;
    mesa_bio_flag_req_t          Flag;
    uint32_t                     Mode;
} MESA_BIO_CTRL_INPUT;

static NTSTATUS
AppleMesaBioCtrlSimPresence(
    PAPPLE_MESA_BIO_CONTEXT ctx,
    PVOID In, size_t InLen
    )
{
    const mesa_bio_flag_req_t *req = (const mesa_bio_flag_req_t *)In;

    if (InLen < sizeof(*req))
        return STATUS_BUFFER_TOO_SMALL;
    if (ctx->Backend != &ctx->Stub.base)
        return STATUS_NOT_SUPPORTED;   /* never against a real enclave */

    mesa_bio_stub_set_finger_on(&ctx->Stub, req->value != 0 ? 1 : 0);
    return STATUS_SUCCESS;
}

static NTSTATUS
AppleMesaBioControlUnit(
    PAPPLE_MESA_BIO_CONTEXT ctx,
    WDFREQUEST              Request,
    BOOLEAN                 Privileged
    )
{
    mesa_bio_ctrl_hdr_t *hdr;
    MESA_BIO_CTRL_INPUT  input;
    ULONG                controlCode;
    PVOID    in = &input, out = NULL;
    size_t   inLen = 0, outLen = 0, written = 0;
    BOOLEAN  indexChanged = FALSE;
    NTSTATUS status;

    status = WdfRequestRetrieveInputBuffer(Request, sizeof(*hdr),
                                           (PVOID *)&hdr, &inLen);
    if (!NT_SUCCESS(status))
        return status;

    /* The op's payload follows the header in the same input buffer. */
    inLen = (inLen > sizeof(*hdr)) ? inLen - sizeof(*hdr) : 0;
    if (hdr->payload_size > inLen)
        return STATUS_INVALID_BUFFER_SIZE;
    inLen = hdr->payload_size;
    if (inLen > sizeof(input))
        return STATUS_INVALID_BUFFER_SIZE;

    controlCode = hdr->control_code;
    RtlZeroMemory(&input, sizeof(input));
    if (inLen != 0)
        RtlCopyMemory(&input, (PUCHAR)hdr + sizeof(*hdr), inLen);

    status = WdfRequestRetrieveOutputBuffer(Request, 1, &out, &outLen);
    if (!NT_SUCCESS(status)) {
        out    = NULL;
        outLen = 0;
    }

    if (!Privileged && (controlCode == MESA_BIO_CTRL_SIM_FINGER ||
                        controlCode == MESA_BIO_CTRL_SIM_PRESENCE))
        return STATUS_ACCESS_DENIED;

    switch (controlCode) {
    case MESA_BIO_CTRL_GET_INFO:
        status = AppleMesaBioCtrlGetInfo(ctx, out, outLen, &written);
        break;
    case MESA_BIO_CTRL_ENROLL_BEGIN:
#if defined(MESA_BIO_ENABLE_J804) && MESA_BIO_ENABLE_J804
        if (ctx->Backend == &ctx->J804.base)
            MesaJ804PruneOrphans(&ctx->J804, &ctx->Index);
#endif
        status = AppleMesaBioCtrlEnrollBegin(ctx, in, inLen, out, outLen, &written);
        break;
    case MESA_BIO_CTRL_ENROLL_STATUS:
        status = AppleMesaBioCtrlEnrollStatus(ctx, out, outLen, &written);
        break;
    case MESA_BIO_CTRL_ENROLL_COMMIT:
        status = AppleMesaBioCtrlEnrollCommit(ctx, in, inLen);
        indexChanged = NT_SUCCESS(status);
        break;
    case MESA_BIO_CTRL_ENROLL_DISCARD:
        /* Abandoning a half-built template must free the slot the SEP was
         * filling, or five cancelled enrollments exhaust the sensor. */
        if (ctx->Backend != NULL && ctx->Enroll.state != MESA_BIO_ENROLL_IDLE)
            (void)ctx->Backend->ops->delete_slot(ctx->Backend,
                                                 ctx->Enroll.faction,
                                                 ctx->Enroll.slot);
        mesa_bio_enroll_discard(&ctx->Enroll);
        status = STATUS_SUCCESS;
        break;
    case MESA_BIO_CTRL_INDEX_ENUM:
        status = AppleMesaBioCtrlIndexEnum(ctx, in, inLen, out, outLen, &written);
        break;
    case MESA_BIO_CTRL_INDEX_REMOVE:
        status = AppleMesaBioCtrlIndexRemove(ctx, in, inLen);
        indexChanged = NT_SUCCESS(status);
        break;
    case MESA_BIO_CTRL_INDEX_CLEAR:
        status = AppleMesaBioCtrlIndexClear(ctx);
        indexChanged = TRUE;
        break;
    case MESA_BIO_CTRL_INDEX_REMOVE_SID:
        status = AppleMesaBioCtrlIndexRemoveSid(ctx, in, inLen);
        indexChanged = TRUE;
        break;
    case MESA_BIO_CTRL_SET_PRESENCE:
        if (inLen < sizeof(mesa_bio_flag_req_t))
            status = STATUS_BUFFER_TOO_SMALL;
        else
            status = AppleMesaBioArmPresence(
                ctx, ((const mesa_bio_flag_req_t *)in)->value != 0);
        break;
    case MESA_BIO_CTRL_SET_MODE:
        if (inLen < sizeof(uint32_t)) {
            status = STATUS_BUFFER_TOO_SMALL;
        } else if (*(const uint32_t *)in != MESA_BIO_MODE_ADVANCED) {
            /* See AppleMesaBioProtocol.h: basic mode is unimplementable here. */
            status = STATUS_NOT_SUPPORTED;
        } else {
            ctx->Mode = MESA_BIO_MODE_ADVANCED;
            status = STATUS_SUCCESS;
        }
        break;
    case MESA_BIO_CTRL_SIM_FINGER:
        status = AppleMesaBioCtrlSimFinger(ctx, in, inLen);
        break;
    case MESA_BIO_CTRL_SIM_PRESENCE:
        status = AppleMesaBioCtrlSimPresence(ctx, in, inLen);
        break;
    default:
        status = STATUS_NOT_SUPPORTED;
        break;
    }

#if defined(MESA_BIO_ENABLE_J804) && MESA_BIO_ENABLE_J804
    /* The {SID, finger} -> enclave identity map must survive a restart. */
    if (indexChanged && ctx->Backend == &ctx->J804.base)
        (void)MesaJ804KsSaveIndex(&ctx->J804, &ctx->Index);
#else
    UNREFERENCED_PARAMETER(indexChanged);
#endif

    if (NT_SUCCESS(status))
        WdfRequestSetInformation(Request, written);
    return status;
}

/* ------------------------------------------------------------------ */
/* IOCTL dispatch                                                      */
/* ------------------------------------------------------------------ */

VOID
AppleMesaBioEvtIoDeviceControl(
    WDFQUEUE   Queue,
    WDFREQUEST Request,
    size_t     OutputBufferLength,
    size_t     InputBufferLength,
    ULONG      IoControlCode
    )
{
    PAPPLE_MESA_BIO_CONTEXT ctx = AppleMesaBioGetContext(WdfIoQueueGetDevice(Queue));
    NTSTATUS                status;

    UNREFERENCED_PARAMETER(OutputBufferLength);
    UNREFERENCED_PARAMETER(InputBufferLength);

    if (InterlockedCompareExchange(&ctx->ReattachPending, 0, 0) != 0) {
        LARGE_INTEGER timeout;
        timeout.QuadPart = -100000000LL; /* 10 s relative */
        (void)KeWaitForSingleObject(&ctx->ReattachDone, Executive,
                                    KernelMode, FALSE, &timeout);
    }

    WdfWaitLockAcquire(ctx->Lock, NULL);

    switch (IoControlCode) {
    case IOCTL_BIOMETRIC_GET_ATTRIBUTES:
        status = AppleMesaBioGetAttributes(ctx, Request);
        break;

    case IOCTL_BIOMETRIC_GET_SENSOR_STATUS:
        status = AppleMesaBioGetSensorStatus(ctx, Request);
        break;

    case IOCTL_BIOMETRIC_RESET:
        status = AppleMesaBioReset(ctx);
        break;

    case IOCTL_BIOMETRIC_CALIBRATE:
        /* Nothing to calibrate: the SEP owns the sensor end to end. Succeeding
         * is correct — failing would make WbioSrvc mark the unit unusable. */
        status = STATUS_SUCCESS;
        break;

    case IOCTL_BIOMETRIC_CAPTURE_DATA:
        status = AppleMesaBioCaptureData(ctx, Request);
        break;

    case IOCTL_BIOMETRIC_SET_INDICATOR:
        status = AppleMesaBioSetIndicator(ctx, Request);
        break;

    case IOCTL_BIOMETRIC_GET_INDICATOR:
        status = AppleMesaBioGetIndicator(ctx, Request);
        break;

    case IOCTL_MESA_BIO_VENDOR:
        status = AppleMesaBioControlUnit(ctx, Request, FALSE);
        break;

    case IOCTL_MESA_BIO_VENDOR_PRIVILEGED:
        status = AppleMesaBioControlUnit(ctx, Request, TRUE);
        break;

    case IOCTL_BIOMETRIC_NOTIFY_WAKE:
        status = AppleMesaBioNotifyWake(ctx, Request);
        break;

    case IOCTL_BIOMETRIC_UPDATE_FIRMWARE:
        /* The SEP's firmware is Apple-signed and updated by macOS. Not ours. */
        status = STATUS_NOT_SUPPORTED;
        break;

    case IOCTL_BIOMETRIC_GET_SUPPORTED_ALGORITHMS:
        /* Reported through WINBIO_CAPABILITY_ENCRYPTION, which we do not claim:
         * the SEP link is encrypted, but not to WinBio. */
        status = STATUS_NOT_SUPPORTED;
        break;

    case IOCTL_BIOMETRIC_GET_PRIVATE_SENSOR_TYPE:
        /* For sensors with a vendor-private type beyond WINBIO_TYPE_FINGERPRINT.
         * Touch ID is a fingerprint sensor and nothing more. */
        status = STATUS_NOT_SUPPORTED;
        break;

    default:
        status = STATUS_INVALID_DEVICE_REQUEST;
        break;
    }

    WdfWaitLockRelease(ctx->Lock);

    /* Capture pends; everything else answers now. */
    if (status != STATUS_PENDING)
        WdfRequestComplete(Request, status);
}

/* ------------------------------------------------------------------ */
/* PnP / power                                                         */
/* ------------------------------------------------------------------ */

NTSTATUS
AppleMesaBioEvtPrepareHardware(
    WDFDEVICE     Device,
    WDFCMRESLIST  ResourcesRaw,
    WDFCMRESLIST  ResourcesTranslated
    )
{
    PAPPLE_MESA_BIO_CONTEXT ctx = AppleMesaBioGetContext(Device);

    UNREFERENCED_PARAMETER(ResourcesRaw);

#if defined(MESA_BIO_ENABLE_SEP) && MESA_BIO_ENABLE_SEP
    {
        NTSTATUS platStatus = MesaPlatCreate(&ctx->Plat, Device, ResourcesTranslated);

        if (!NT_SUCCESS(platStatus)) {
            MESA_LOG(DPFLTR_ERROR_LEVEL, "platform init failed 0x%08lx\n", platStatus);
            return platStatus;
        }
        ctx->Backend = mesa_bio_sep_construct(&ctx->Sep, &ctx->Plat);
    }
#elif defined(MESA_BIO_ENABLE_J804) && MESA_BIO_ENABLE_J804
    {
        NTSTATUS j804Status = MesaJ804ProbeAndMap(&ctx->J804, Device, ResourcesTranslated);

        if (NT_SUCCESS(j804Status)) {
            ctx->Backend = mesa_bio_j804_construct(&ctx->J804);
        } else if (j804Status == STATUS_NOT_FOUND) {
            /* Root-enumerated or non-J804 instance: fall back cleanly to stub. */
            mesa_bio_stub_construct(&ctx->Stub);
            ctx->Backend = &ctx->Stub.base;
        } else {
            MESA_LOG(DPFLTR_ERROR_LEVEL, "j804 hardware map failed 0x%08lx\n", j804Status);
            return j804Status;
        }
    }
#else
    /*
     * Stub build: no hardware is touched, so the device is expected to be
     * root-enumerated and an empty resource list is normal rather than a fault.
     */
    UNREFERENCED_PARAMETER(ResourcesTranslated);
    mesa_bio_stub_construct(&ctx->Stub);
    ctx->Backend = &ctx->Stub.base;
#endif

    if (ctx->Backend->ops->init(ctx->Backend, &g_HostOps, ctx) != MESA_BIO_OK) {
        MESA_LOG(DPFLTR_ERROR_LEVEL, "backend '%s' init failed\n",
                 ctx->Backend->ops->name);
        ctx->Backend = NULL;
#if defined(MESA_BIO_ENABLE_J804) && MESA_BIO_ENABLE_J804
        MesaJ804Unmap(&ctx->J804);
#endif
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

#if defined(MESA_BIO_ENABLE_J804) && MESA_BIO_ENABLE_J804
    if (ctx->Backend == &ctx->J804.base) {
        mesa_bio_index_init(&ctx->Index);
        (void)MesaJ804KsLoadIndex(&ctx->J804, &ctx->Index);
    }
#endif

    MESA_LOG(DPFLTR_INFO_LEVEL, "backend '%s' attached\n", ctx->Backend->ops->name);
    return STATUS_SUCCESS;
}

NTSTATUS
AppleMesaBioEvtReleaseHardware(
    WDFDEVICE    Device,
    WDFCMRESLIST ResourcesTranslated
    )
{
    PAPPLE_MESA_BIO_CONTEXT ctx = AppleMesaBioGetContext(Device);

    UNREFERENCED_PARAMETER(ResourcesTranslated);

    if (ctx->ReattachWorkItem != NULL)
        WdfWorkItemFlush(ctx->ReattachWorkItem);

    if (ctx->Backend != NULL) {
        ctx->Backend->ops->release(ctx->Backend);
        ctx->Backend = NULL;
    }
#if defined(MESA_BIO_ENABLE_J804) && MESA_BIO_ENABLE_J804
    MesaJ804Unmap(&ctx->J804);
#endif
#if defined(MESA_BIO_ENABLE_SEP) && MESA_BIO_ENABLE_SEP
    MesaPlatDestroy(&ctx->Plat);
#endif
    return STATUS_SUCCESS;
}

#if defined(MESA_BIO_ENABLE_J804) && MESA_BIO_ENABLE_J804
/*
 * Re-arm a non-enrollment capture that WbioSrvc already had pended in
 * CaptureQueue across D0Exit -> D0Entry (for example, Windows Hello already
 * waiting on the lock screen when the system hibernated). Caller holds Lock.
 */
static VOID
AppleMesaBioRearmPendedCaptureLocked(
    PAPPLE_MESA_BIO_CONTEXT ctx
    )
{
    ULONG pendingCaps = 0;

    if (ctx->Backend == NULL || ctx->CaptureArmed ||
        ctx->CapturePurpose == (ULONG)MESA_BIO_PURPOSE_ENROLL)
        return;

    (void)WdfIoQueueGetState(ctx->CaptureQueue, &pendingCaps, NULL);
    if (pendingCaps == 0)
        return;

    if (ctx->Backend == &ctx->J804.base)
        ctx->J804.IndexHasRecords =
            (mesa_bio_index_count(&ctx->Index) != 0U) ? TRUE : FALSE;

    if (ctx->Backend->ops->begin_capture(
            ctx->Backend, (mesa_bio_purpose_t)ctx->CapturePurpose,
            0, MESA_BIO_SLOT_NONE) == MESA_BIO_OK) {
        ctx->CaptureArmed = TRUE;
        MESA_LOG(DPFLTR_INFO_LEVEL,
                 "re-armed pended capture after D0Entry/S4 re-attach\n");
    } else {
        WDFREQUEST pended;
        while (NT_SUCCESS(WdfIoQueueRetrieveNextRequest(ctx->CaptureQueue, &pended)))
            WdfRequestComplete(pended, STATUS_UNSUCCESSFUL);
    }
}
#endif

VOID
AppleMesaBioEvtReattachWorkItem(
    WDFWORKITEM WorkItem
    )
{
    WDFDEVICE               device = (WDFDEVICE)WdfWorkItemGetParentObject(WorkItem);
    PAPPLE_MESA_BIO_CONTEXT ctx    = AppleMesaBioGetContext(device);
    int                     rc     = MESA_BIO_OK;

#if defined(MESA_BIO_ENABLE_J804) && MESA_BIO_ENABLE_J804
    rc = MESA_BIO_EIO;
    WdfWaitLockAcquire(ctx->Lock, NULL);
    if (ctx->Backend == &ctx->J804.base && ctx->J804.HwMapped) {
        rc = MesaJ804ColdReattachInPlace(&ctx->J804);
        if (rc == MESA_BIO_OK) {
            mesa_bio_index_init(&ctx->Index);
            (void)MesaJ804KsLoadIndex(&ctx->J804, &ctx->Index);
            AppleMesaBioRearmPendedCaptureLocked(ctx);
        }
    }
    WdfWaitLockRelease(ctx->Lock);
#else
    UNREFERENCED_PARAMETER(ctx);
#endif

    (void)InterlockedExchange(&ctx->ReattachPending, 0);
    (void)KeSetEvent(&ctx->ReattachDone, IO_NO_INCREMENT, FALSE);

    if (rc != MESA_BIO_OK) {
#if defined(MESA_BIO_ENABLE_J804) && MESA_BIO_ENABLE_J804
        AppleMesaBioDrainManualQueue(ctx->CaptureQueue);
        AppleMesaBioDrainManualQueue(ctx->WakeQueue);
#endif
        MESA_LOG(DPFLTR_ERROR_LEVEL,
                 "in-place S4 cold re-attach failed (%d); requesting PnP restart\n", rc);
        WdfDeviceSetFailed(device, WdfDeviceFailedAttemptRestart);
    }
}

NTSTATUS
AppleMesaBioEvtD0Entry(
    WDFDEVICE              Device,
    WDF_POWER_DEVICE_STATE PreviousState
    )
{
    PAPPLE_MESA_BIO_CONTEXT ctx = AppleMesaBioGetContext(Device);
    BOOLEAN needsRestart = FALSE;
    BOOLEAN cancelEnroll = FALSE;

    UNREFERENCED_PARAMETER(PreviousState);

#if defined(MESA_BIO_ENABLE_J804) && MESA_BIO_ENABLE_J804
    WdfWaitLockAcquire(ctx->Lock, NULL);
    if (ctx->Backend == &ctx->J804.base && ctx->J804.HwMapped) {
        needsRestart = MesaJ804NeedsColdRestart(&ctx->J804);
        if (needsRestart) {
            ctx->CaptureArmed  = FALSE;
            ctx->PresenceArmed = FALSE;
            ctx->FingerOn      = FALSE;
            if (ctx->CapturePurpose == (ULONG)MESA_BIO_PURPOSE_ENROLL) {
                cancelEnroll = TRUE;
                mesa_bio_enroll_discard(&ctx->Enroll);
            }
            KeClearEvent(&ctx->ReattachDone);
            (void)InterlockedExchange(&ctx->ReattachPending, 1);
        } else {
            AppleMesaBioRearmPendedCaptureLocked(ctx);
        }
    }
    WdfWaitLockRelease(ctx->Lock);

    if (needsRestart) {
        MESA_LOG(DPFLTR_INFO_LEVEL,
                 "D0Entry: cold S4 resume detected; scheduling async in-place re-attach\n");
        WdfWorkItemEnqueue(ctx->ReattachWorkItem);
        if (cancelEnroll)
            AppleMesaBioDrainManualQueue(ctx->CaptureQueue);
        AppleMesaBioDrainManualQueue(ctx->WakeQueue);
    }
#else
    UNREFERENCED_PARAMETER(ctx);
    UNREFERENCED_PARAMETER(needsRestart);
    UNREFERENCED_PARAMETER(cancelEnroll);
#endif
    return STATUS_SUCCESS;
}

NTSTATUS
AppleMesaBioEvtD0Exit(
    WDFDEVICE              Device,
    WDF_POWER_DEVICE_STATE TargetState
    )
{
    PAPPLE_MESA_BIO_CONTEXT ctx = AppleMesaBioGetContext(Device);

    UNREFERENCED_PARAMETER(TargetState);

    /* Wait for any async S4 re-attach to finish before acquiring ctx->Lock. */
    if (ctx->ReattachWorkItem != NULL)
        WdfWorkItemFlush(ctx->ReattachWorkItem);

    /* Never leave a capture armed across a power transition: the SEP would be
     * resumed with an operation outstanding that nobody is waiting on. */
    WdfWaitLockAcquire(ctx->Lock, NULL);
    if (ctx->Backend != NULL)
        (void)ctx->Backend->ops->cancel(ctx->Backend);
    ctx->CaptureArmed = FALSE;
    /* Disarm finger-detect too: a detector left running across a power
     * transition would report a touch nobody is positioned to answer. */
    (void)AppleMesaBioArmPresence(ctx, FALSE);
    WdfWaitLockRelease(ctx->Lock);

    /*
     * Drain the timer only after dropping the lock. WdfTimerStop(wait = TRUE)
     * blocks until any running callback returns, and that callback's first act
     * is to acquire this same lock — waiting while holding it deadlocks the
     * power transition.
     */
    (void)WdfTimerStop(ctx->Timer, TRUE);
    return STATUS_SUCCESS;
}

/* ------------------------------------------------------------------ */
/* entry points                                                        */
/* ------------------------------------------------------------------ */

NTSTATUS
AppleMesaBioEvtDeviceAdd(
    WDFDRIVER        Driver,
    PWDFDEVICE_INIT  DeviceInit
    )
{
    WDF_OBJECT_ATTRIBUTES          attributes;
    WDF_PNPPOWER_EVENT_CALLBACKS   pnp;
    WDF_IO_QUEUE_CONFIG            queueConfig;
    WDF_TIMER_CONFIG               timerConfig;
    WDF_WORKITEM_CONFIG            workItemConfig;
    WDFDEVICE                      device;
    PAPPLE_MESA_BIO_CONTEXT        ctx;
    NTSTATUS                       status;
    static const GUID              biometricClassGuid = {
        0x53d29ef7U, 0x377cU, 0x4d14U,
        { 0x86U, 0x4bU, 0xebU, 0x3aU, 0x85U, 0x76U, 0x93U, 0x59U }
    };
    DECLARE_CONST_UNICODE_STRING(devName, L"\\Device\\AppleMesaBio");
    DECLARE_CONST_UNICODE_STRING(sddl, L"D:P(A;;GA;;;SY)(A;;GA;;;BA)");

    UNREFERENCED_PARAMETER(Driver);

    /*
     * SYSTEM and Administrators only. WbioSrvc runs as LocalSystem, and nothing
     * else has any business issuing a biometric capture: an unprivileged caller
     * able to reach IOCTL_BIOMETRIC_CAPTURE_DATA could drive the sensor behind
     * the user's back. Assign device name + Biometric class before SDDL so
     * IoCreateDeviceSecure validates the descriptor cleanly.
     */
    status = WdfDeviceInitAssignName(DeviceInit, &devName);
    if (!NT_SUCCESS(status))
        return status;
    WdfDeviceInitSetDeviceClass(DeviceInit, &biometricClassGuid);
    WdfDeviceInitSetExclusive(DeviceInit, TRUE);
    WdfDeviceInitSetCharacteristics(DeviceInit, FILE_DEVICE_SECURE_OPEN, TRUE);
    status = WdfDeviceInitAssignSDDLString(DeviceInit, &sddl);
    if (!NT_SUCCESS(status))
        return status;

    WdfDeviceInitSetIoType(DeviceInit, WdfDeviceIoBuffered);

    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDevicePrepareHardware = AppleMesaBioEvtPrepareHardware;
    pnp.EvtDeviceReleaseHardware = AppleMesaBioEvtReleaseHardware;
    pnp.EvtDeviceD0Entry         = AppleMesaBioEvtD0Entry;
    pnp.EvtDeviceD0Exit          = AppleMesaBioEvtD0Exit;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &pnp);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes, APPLE_MESA_BIO_CONTEXT);
    status = WdfDeviceCreate(&DeviceInit, &attributes, &device);
    if (!NT_SUCCESS(status))
        return status;

    ctx = AppleMesaBioGetContext(device);
    RtlZeroMemory(ctx, sizeof(*ctx));
    ctx->Device = device;
    ctx->Mode   = MESA_BIO_MODE_ADVANCED;
    KeInitializeEvent(&ctx->ReattachDone, NotificationEvent, TRUE);
    ctx->ReattachPending = 0;
    mesa_bio_index_init(&ctx->Index);
    mesa_bio_enroll_discard(&ctx->Enroll);

    WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
    attributes.ParentObject = device;
    status = WdfWaitLockCreate(&attributes, &ctx->Lock);
    if (!NT_SUCCESS(status))
        return status;

    WDF_WORKITEM_CONFIG_INIT(&workItemConfig, AppleMesaBioEvtReattachWorkItem);
    WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
    attributes.ParentObject = device;
    status = WdfWorkItemCreate(&workItemConfig, &attributes, &ctx->ReattachWorkItem);
    if (!NT_SUCCESS(status))
        return status;

    /* Default parallel queue: WBDI IOCTLs. */
    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&queueConfig, WdfIoQueueDispatchParallel);
    queueConfig.EvtIoDeviceControl = AppleMesaBioEvtIoDeviceControl;
    status = WdfIoQueueCreate(device, &queueConfig, WDF_NO_OBJECT_ATTRIBUTES,
                              &ctx->DefaultQueue);
    if (!NT_SUCCESS(status))
        return status;

    /* Manual queue: the single in-flight capture waits here for a finger. */
    WDF_IO_QUEUE_CONFIG_INIT(&queueConfig, WdfIoQueueDispatchManual);
    queueConfig.EvtIoCanceledOnQueue = AppleMesaBioEvtCaptureCanceled;
    status = WdfIoQueueCreate(device, &queueConfig, WDF_NO_OBJECT_ATTRIBUTES,
                              &ctx->CaptureQueue);
    if (!NT_SUCCESS(status))
        return status;

    /* Manual queue: NOTIFY_WAKE requests wait here for a touch. Unlike the
     * capture queue this holds several at once — any number of callers may be
     * watching for a finger. */
    WDF_IO_QUEUE_CONFIG_INIT(&queueConfig, WdfIoQueueDispatchManual);
    queueConfig.EvtIoCanceledOnQueue = AppleMesaBioEvtWakeCanceled;
    status = WdfIoQueueCreate(device, &queueConfig, WDF_NO_OBJECT_ATTRIBUTES,
                              &ctx->WakeQueue);
    if (!NT_SUCCESS(status))
        return status;

    /*
     * Passive-level timer. Both backends want to sleep: the stub fakes sensor
     * latency, and the SEP backend's mailbox path blocks. A DISPATCH_LEVEL
     * timer would forbid the wait lock this driver holds throughout.
     */
    WDF_TIMER_CONFIG_INIT(&timerConfig, AppleMesaBioEvtTimer);
    WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
    attributes.ParentObject   = device;
    attributes.ExecutionLevel = WdfExecutionLevelPassive;
    status = WdfTimerCreate(&timerConfig, &attributes, &ctx->Timer);
    if (!NT_SUCCESS(status))
        return status;

    status = WdfDeviceCreateDeviceInterface(device,
                                            &GUID_DEVINTERFACE_BIOMETRIC_READER,
                                            NULL);
    if (!NT_SUCCESS(status))
        return status;

    MESA_LOG(DPFLTR_INFO_LEVEL, "device added\n");
    return STATUS_SUCCESS;
}

NTSTATUS
DriverEntry(
    PDRIVER_OBJECT  DriverObject,
    PUNICODE_STRING RegistryPath
    )
{
    WDF_DRIVER_CONFIG config;

    ExInitializeDriverRuntime(DrvRtPoolNxOptIn);
    WDF_DRIVER_CONFIG_INIT(&config, AppleMesaBioEvtDeviceAdd);
    return WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES,
                           &config, WDF_NO_HANDLE);
}
