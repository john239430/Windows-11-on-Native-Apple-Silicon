/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
/*
 * AppleSmcButtons hardware-facing layer: the VHF HID child, the report
 * submit path, and the PASSIVE_LEVEL poll thread that reads the SMC through
 * the transport owner's interface and edge-detects the power button.
 *
 * Every wire format used here lives in a host-tested core (AppleSmcButtonsCore
 * for the decode, AppleSmcButtonsHidCore for the collection).  This file is the
 * part that cannot be host-tested: VHF, thread lifecycle and blocking IOCTLs.
 *
 * NOTHING IN THIS FILE HAS EVER EXECUTED ON HARDWARE.
 */

#include "AppleSmcButtons.h"

/* Exported by ntoskrnl and declared by ntifs.h, but not this WDK's ntddk.h. */
NTSYSAPI NTSTATUS NTAPI ZwWaitForSingleObject(
    HANDLE Handle,
    BOOLEAN Alertable,
    PLARGE_INTEGER Timeout
    );

#ifndef APPLE_SMC_BUTTONS_ENABLE_DIAGNOSTICS
#define APPLE_SMC_BUTTONS_ENABLE_DIAGNOSTICS 1
#endif

#if APPLE_SMC_BUTTONS_ENABLE_DIAGNOSTICS
#define BTN_LOG(_level, _format, ...)                                       \
    KdPrintEx((DPFLTR_IHVDRIVER_ID, (_level),                               \
               "AppleSmcButtons: " _format, __VA_ARGS__))
#else
#define BTN_LOG(_level, _format, ...) do { } while (0)
#endif

/* --------------------------------------------------------------- VHF ----- */

static NTSTATUS
AppleSmcButtonsSubmitChord(
    PAPPLE_SMC_BUTTONS_CONTEXT Context,
    UCHAR Modifier,
    UCHAR Keycode
    )
{
    HID_XFER_PACKET transfer;
    UCHAR report[NTASI_SMCBTN_HID_INPUT_REPORT_LEN];
    size_t length = 0;
    NTSTATUS status;

    if (Context->Vhf == NULL)
        return STATUS_DEVICE_NOT_READY;

    if (ntasi_smcbtn_hid_pack_chord(Modifier, Keycode, report, sizeof(report),
                                    &length) != NTASI_SMCBTN_HID_OK)
        return STATUS_INTERNAL_ERROR;

    /*
     * VHF wants the WHOLE report including its leading report-id byte in
     * reportBuffer, and the id repeated in reportId (AppleLidAngleHw.c,
     * AppleMtpHidDriver.c do the same).
     */
    RtlZeroMemory(&transfer, sizeof(transfer));
    transfer.reportId = report[0];
    transfer.reportBuffer = report;
    transfer.reportBufferLen = (ULONG)length;
    status = VhfReadReportSubmit(Context->Vhf, &transfer);
    if (NT_SUCCESS(status))
        Context->KeysAsserted = (Modifier != 0 || Keycode != 0);
    else
        BTN_LOG(DPFLTR_ERROR_LEVEL, "VhfReadReportSubmit failed (%08lX)\n",
                (ULONG)status);
    return status;
}

/*
 * Begin a chord "tap": send the key-DOWN now and DEFER the key-UP to the next
 * poll (~60 ms later, via ReleasePending).  Deferring the release is what makes
 * a stuck modifier impossible: the release is driven unconditionally at the top
 * of every ProcessButton, so no chord can stay held for more than one poll --
 * even if a report is dropped, or the Ctrl+Alt+Del secure-attention sequence
 * switches desktops between the down and the up.  A stuck modifier is exactly
 * what freezes all keyboard/trackpad input, so this invariant is the point.
 * The ~60 ms gap also reads as a clean, human-scale keystroke to the OS.
 */
/* One System Control press and release (report id 2). */
static NTSTATUS
AppleSmcButtonsSubmitSystem(PAPPLE_SMC_BUTTONS_CONTEXT Context, UCHAR Bits)
{
    HID_XFER_PACKET transfer;
    UCHAR report[2];
    NTSTATUS status;
    int pass;

    if (Context->Vhf == NULL)
        return STATUS_DEVICE_NOT_READY;
    for (pass = 0; pass < 2; pass++) {
        report[0] = (UCHAR)NTASI_SMCBTN_HID_REPORT_ID_SYSTEM;
        report[1] = pass == 0 ? Bits : 0u;
        RtlZeroMemory(&transfer, sizeof(transfer));
        transfer.reportId = report[0];
        transfer.reportBuffer = report;
        transfer.reportBufferLen = sizeof(report);
        status = VhfReadReportSubmit(Context->Vhf, &transfer);
        if (!NT_SUCCESS(status))
            return status;
    }
    return STATUS_SUCCESS;
}

static VOID
AppleSmcButtonsBeginTap(
    PAPPLE_SMC_BUTTONS_CONTEXT Context,
    UCHAR Modifier,
    UCHAR Keycode
    )
{
    if (NT_SUCCESS(AppleSmcButtonsSubmitChord(Context, Modifier, Keycode))) {
        Context->ReleasePending = TRUE;
        Context->PressCount++;
    }
}

VOID
AppleSmcButtonsReleaseKeys(
    PAPPLE_SMC_BUTTONS_CONTEXT Context
    )
{
    Context->ReleasePending = FALSE;
    if (Context->KeysAsserted)
        (VOID)AppleSmcButtonsSubmitChord(Context, 0u, 0u);
}

/*
 * One debounced bHLD sample.  Policy:
 *   - The lock chord (Win+L) fires on RELEASE of a short press, never on the
 *     press edge -- so a keydown does not lock the instant it is seen, and a
 *     brief contact bounce (< DEBOUNCE_MS) is ignored.
 *   - A press held past LONGPRESS_MS raises Ctrl+Alt+Del once, BUT only when
 *     LongPressEnabled (registry EnableLongPress=1) -- it is OFF by default
 *     because the secure-attention desktop switch is easy to get wrong.
 * Every key-down is released on the very next poll (see AppleSmcButtonsBeginTap)
 * so a chord can never stick.  KeQueryInterruptTime is a monotonic 100 ns clock
 * valid at PASSIVE_LEVEL.
 */
VOID
AppleSmcButtonsProcessButton(
    PAPPLE_SMC_BUTTONS_CONTEXT Context,
    BOOLEAN Down
    )
{
    ULONGLONG now;

    /*
     * Deliver any deferred key-up FIRST -- this is the anti-stuck invariant.
     * The defensive second branch drops a chord that is somehow still asserted
     * with no release queued (a prior release submit that failed).
     */
    if (Context->ReleasePending) {
        (VOID)AppleSmcButtonsSubmitChord(Context, 0u, 0u);
        Context->ReleasePending = FALSE;
    } else if (Context->KeysAsserted) {
        (VOID)AppleSmcButtonsSubmitChord(Context, 0u, 0u);
    }

    now = (ULONGLONG)KeQueryInterruptTime();

    if (Down) {
        if (!Context->PressActive) {
            Context->PressActive = TRUE;
            Context->LongFired = FALSE;
            Context->PressStart = now;
            return;
        }
        if (Context->LongPressEnabled && !Context->LongFired) {
            ULONGLONG heldMs = (now - Context->PressStart) / 10000ULL;

            if (heldMs >= APPLE_SMC_BUTTONS_LONGPRESS_MS) {
                /* Ctrl+Alt+Del -> secure attention screen (opt-in only). */
                AppleSmcButtonsBeginTap(Context,
                                        (UCHAR)(NTASI_SMCBTN_HID_MOD_LCTRL |
                                                NTASI_SMCBTN_HID_MOD_LALT),
                                        (UCHAR)NTASI_SMCBTN_HID_KEY_DELETE);
                Context->LongFired = TRUE;
            }
        }
        return;
    }

    /* Released. */
    if (Context->PressActive) {
        ULONGLONG heldMs = (now - Context->PressStart) / 10000ULL;

        if (!Context->LongFired && heldMs >= APPLE_SMC_BUTTONS_DEBOUNCE_MS) {
            if (Context->PowerButtonMode == 0u) {
                /* System Power Down: Windows' power-button action (sleep,
                 * shut down or nothing, by power policy). */
                if (NT_SUCCESS(AppleSmcButtonsSubmitSystem(
                        Context, (UCHAR)NTASI_SMCBTN_HID_SYS_POWER)))
                    Context->PressCount++;
            } else {
                /* Win+L -> lock the session. */
                AppleSmcButtonsBeginTap(Context, (UCHAR)NTASI_SMCBTN_HID_MOD_LGUI,
                                        (UCHAR)NTASI_SMCBTN_HID_KEY_L);
            }
        }
        Context->PressActive = FALSE;
    }
}

/*
 * The System Control collection has no feature and no output reports.  Refuse
 * both rather than silently succeeding, so a host that probes gets an error it
 * can see instead of a phantom success.
 */
static VOID
AppleSmcButtonsEvtVhfGetFeature(PVOID VhfClientContext,
                                VHFOPERATIONHANDLE VhfOperationHandle,
                                PVOID VhfOperationContext,
                                PHID_XFER_PACKET HidTransferPacket)
{
    UNREFERENCED_PARAMETER(VhfClientContext);
    UNREFERENCED_PARAMETER(VhfOperationContext);
    UNREFERENCED_PARAMETER(HidTransferPacket);
    VhfAsyncOperationComplete(VhfOperationHandle, STATUS_NOT_SUPPORTED);
}

static VOID
AppleSmcButtonsEvtVhfSetFeature(PVOID VhfClientContext,
                                VHFOPERATIONHANDLE VhfOperationHandle,
                                PVOID VhfOperationContext,
                                PHID_XFER_PACKET HidTransferPacket)
{
    UNREFERENCED_PARAMETER(VhfClientContext);
    UNREFERENCED_PARAMETER(VhfOperationContext);
    UNREFERENCED_PARAMETER(HidTransferPacket);
    VhfAsyncOperationComplete(VhfOperationHandle, STATUS_NOT_SUPPORTED);
}

static VOID
AppleSmcButtonsEvtVhfWriteReport(PVOID VhfClientContext,
                                 VHFOPERATIONHANDLE VhfOperationHandle,
                                 PVOID VhfOperationContext,
                                 PHID_XFER_PACKET HidTransferPacket)
{
    UNREFERENCED_PARAMETER(VhfClientContext);
    UNREFERENCED_PARAMETER(VhfOperationContext);
    UNREFERENCED_PARAMETER(HidTransferPacket);
    VhfAsyncOperationComplete(VhfOperationHandle, STATUS_NOT_SUPPORTED);
}

NTSTATUS
AppleSmcButtonsCreateVhf(
    PAPPLE_SMC_BUTTONS_CONTEXT Context
    )
{
    VHF_CONFIG config;
    const UCHAR *descriptor;
    size_t descriptorLength = 0;
    NTSTATUS status;

    PAGED_CODE();

    /*
     * VhfCreate reports its PDO asynchronously; retrying a half-created PDO
     * with the same instance ID bugchecks PnP (0xCA/1).  One attempt per
     * prepare/release cycle, ever.
     */
    if (InterlockedCompareExchange(&Context->VhfCreateStarted, 1, 0) != 0)
        return STATUS_SUCCESS;

    descriptor = ntasi_smcbtn_hid_descriptor_bytes(&descriptorLength);
    if (descriptor == NULL || descriptorLength == 0)
        return STATUS_INTERNAL_ERROR;

    RtlStringCchCopyW(Context->VhfInstanceId,
                      RTL_NUMBER_OF(Context->VhfInstanceId), L"SMCPWR-0");

    VHF_CONFIG_INIT(&config, WdfDeviceWdmGetDeviceObject(Context->Device),
                    (USHORT)descriptorLength, (PUCHAR)descriptor);
    config.VhfClientContext = Context;
    /* VHF's byte count includes the terminating UTF-16 NUL. */
    config.InstanceIDLength = (USHORT)sizeof(Context->VhfInstanceId);
    config.InstanceID = Context->VhfInstanceId;
    config.EvtVhfAsyncOperationGetFeature = AppleSmcButtonsEvtVhfGetFeature;
    config.EvtVhfAsyncOperationSetFeature = AppleSmcButtonsEvtVhfSetFeature;
    config.EvtVhfAsyncOperationWriteReport = AppleSmcButtonsEvtVhfWriteReport;

    status = VhfCreate(&config, &Context->Vhf);
    if (NT_SUCCESS(status))
        status = VhfStart(Context->Vhf);

    if (!NT_SUCCESS(status)) {
        if (Context->Vhf != NULL) {
            VhfDelete(Context->Vhf, TRUE);
            Context->Vhf = NULL;
        }
        BTN_LOG(DPFLTR_ERROR_LEVEL, "VHF child creation failed (%08lX)\n",
                (ULONG)status);
        return status;
    }

    BTN_LOG(DPFLTR_INFO_LEVEL, "VHF keyboard (Win+L lock) child started\n");
    return STATUS_SUCCESS;
}

VOID
AppleSmcButtonsDeleteVhf(
    PAPPLE_SMC_BUTTONS_CONTEXT Context
    )
{
    if (Context->Vhf != NULL) {
        VhfDelete(Context->Vhf, TRUE);
        Context->Vhf = NULL;
    }
    Context->KeysAsserted = FALSE;
    Context->PressActive = FALSE;
    Context->LongFired = FALSE;
}

/* --------------------------------------------------------- poll thread --- */

static VOID
AppleSmcButtonsPublishTelemetry(
    PAPPLE_SMC_BUTTONS_CONTEXT Context
    )
{
    WDFKEY key;
    UNICODE_STRING name;
    NTSTATUS status;

    if (!Context->TelemetryDirty)
        return;

    status = WdfDeviceOpenRegistryKey(Context->Device, PLUGPLAY_REGKEY_DEVICE,
                                      KEY_SET_VALUE, WDF_NO_OBJECT_ATTRIBUTES,
                                      &key);
    if (!NT_SUCCESS(status))
        return;

    RtlInitUnicodeString(&name, L"SmcConnected");
    (VOID)WdfRegistryAssignULong(key, &name, Context->Link.Open ? 1u : 0u);
    RtlInitUnicodeString(&name, L"PowerPressCount");
    (VOID)WdfRegistryAssignULong(key, &name, Context->PressCount);
    RtlInitUnicodeString(&name, L"LidKnown");
    (VOID)WdfRegistryAssignULong(key, &name, Context->LidStateKnown ? 1u : 0u);
    RtlInitUnicodeString(&name, L"LidClosed");
    (VOID)WdfRegistryAssignULong(key, &name, Context->LidClosed ? 1u : 0u);
    RtlInitUnicodeString(&name, L"LidOpen");
    (VOID)WdfRegistryAssignULong(
        key, &name, (Context->LidStateKnown && !Context->LidClosed) ? 1u : 0u);
    RtlInitUnicodeString(&name, L"LidTransitions");
    (VOID)WdfRegistryAssignULong(key, &name, Context->LidTransitions);
    RtlInitUnicodeString(&name, L"LidPollCount");
    (VOID)WdfRegistryAssignULong(key, &name, Context->LidPollCount);
    RtlInitUnicodeString(&name, L"PowerButtonModeActive");
    (VOID)WdfRegistryAssignULong(key, &name, Context->PowerButtonMode);
    RtlInitUnicodeString(&name, L"LidSwitchActive");
    (VOID)WdfRegistryAssignULong(key, &name, Context->LidSwitchEnabled ? 1u : 0u);
    RtlInitUnicodeString(&name, L"LidEventsReported");
    (VOID)WdfRegistryAssignULong(key, &name, Context->LidEventsReported);
    RtlInitUnicodeString(&name, L"LidLastEvent");
    (VOID)WdfRegistryAssignULong(key, &name, Context->LidLastEvent);
    RtlInitUnicodeString(&name, L"LidQueries");
    (VOID)WdfRegistryAssignULong(key, &name, Context->LidQueries);
    RtlInitUnicodeString(&name, L"LidCapsQueries");
    (VOID)WdfRegistryAssignULong(key, &name, Context->LidCapsQueries);
    RtlInitUnicodeString(&name, L"LidEventRequests");
    (VOID)WdfRegistryAssignULong(key, &name, Context->LidEventRequests);
    RtlInitUnicodeString(&name, L"LidEventsDelivered");
    (VOID)WdfRegistryAssignULong(key, &name, Context->LidEventsDelivered);
    RtlInitUnicodeString(&name, L"LastNotification");
    (VOID)WdfRegistryAssignULong(key, &name, Context->LastNotificationSeen);
    RtlInitUnicodeString(&name, L"NotificationCount");
    (VOID)WdfRegistryAssignULong(key, &name, Context->NotificationCountSeen);

    WdfRegistryClose(key);
    Context->TelemetryDirty = FALSE;
}

static VOID
AppleSmcButtonsPollOnce(
    PAPPLE_SMC_BUTTONS_CONTEXT Context
    )
{
    NTSTATUS status;
    BOOLEAN down = FALSE;
    UINT32 prevPresses = Context->PressCount;

    if (!Context->Link.Open) {
        status = AppleSmcButtonsLinkOpen(&Context->Link);
        if (!NT_SUCCESS(status))
            return; /* transport not up yet; retry next tick */
        Context->TelemetryDirty = TRUE;
    }

    /*
     * Reading bHLD is authoritative for the current pressed state AND forces an
     * SMC command round-trip, which drains any button/lid NOTIFICATION the SMC
     * queued on the mailbox.  A GET_STATUS refresh then records what those
     * notifications were for diagnostics.
     */
    status = AppleSmcButtonsLinkReadPowerHeld(&Context->Link, &down);
    if (!NT_SUCCESS(status)) {
        /* Interface likely vanished (owner stopped): drop it and re-find. */
        AppleSmcButtonsLinkClose(&Context->Link);
        Context->TelemetryDirty = TRUE;
        AppleSmcButtonsPublishTelemetry(Context);
        return;
    }

    (VOID)AppleSmcButtonsLinkQueryStatus(&Context->Link);
    if (Context->NotificationCountSeen != Context->Link.NotificationCount)
        Context->TelemetryDirty = TRUE;
    Context->NotificationCountSeen = Context->Link.NotificationCount;
    Context->LastNotificationSeen = Context->Link.LastNotification;

    AppleSmcButtonsProcessButton(Context, down);
    if (Context->PressCount != prevPresses)
        Context->TelemetryDirty = TRUE;

    /* Poll MSLD (lid switch) immediately on first tick, every ~480 ms when display
     * is on (8 x 60 ms), or every 250 ms tick when display is off so lid-open wakes promptly. */
    if (!Context->LidStateKnown ||
        InterlockedCompareExchange(&Context->DisplayOff, 0, 0) != 0 ||
        (Context->LidPollTick % 8u) == 0u) {
        BOOLEAN closed = FALSE;
        if (NT_SUCCESS(AppleSmcButtonsLinkReadLidClosed(&Context->Link, &closed))) {
            Context->LidPollCount++;
            AppleSmcButtonsLidReport(Context, closed);
            if (!Context->LidStateKnown) {
                Context->LidStateKnown = TRUE;
                Context->LidClosed = closed;
                Context->TelemetryDirty = TRUE;
                BTN_LOG(DPFLTR_INFO_LEVEL, "initial lid state: %s\n",
                        closed ? "closed" : "open");
            } else if (closed != Context->LidClosed) {
                Context->LidClosed = closed;
                /* HID has no lid usage: closed is System Sleep, opened is
                 * System Wake Up, which Windows' modern standby acts on.
                 * With LidSwitch=1 and the power manager reading the
                 * GUID_DEVICE_LID switch (it has asked for an event), the lid
                 * already reaches Windows there and honours the lid-close
                 * action; a second report here would sleep the machine twice.
                 * Until it asks, the HID report is the only path. */
                if (Context->PowerButtonMode == 0u &&
                    !(Context->LidSwitchEnabled && Context->LidEventRequests != 0u))
                    (VOID)AppleSmcButtonsSubmitSystem(
                        Context, (UCHAR)(closed ? NTASI_SMCBTN_HID_SYS_SLEEP
                                                : NTASI_SMCBTN_HID_SYS_WAKE));
                Context->LidTransitions++;
                Context->TelemetryDirty = TRUE;
                BTN_LOG(DPFLTR_INFO_LEVEL, "lid transition: %s (count=%u)\n",
                        closed ? "closed" : "open",
                        (unsigned)Context->LidTransitions);
                if (closed && Context->LockOnLidClose) {
                    AppleSmcButtonsBeginTap(Context,
                                            (UCHAR)NTASI_SMCBTN_HID_MOD_LGUI,
                                            (UCHAR)NTASI_SMCBTN_HID_KEY_L);
                }
            }
        }
    }
    Context->LidPollTick++;

    AppleSmcButtonsPublishTelemetry(Context);
}

static KSTART_ROUTINE AppleSmcButtonsPollRoutine;
static VOID
AppleSmcButtonsPollRoutine(
    PVOID StartContext
    )
{
    PAPPLE_SMC_BUTTONS_CONTEXT context = (PAPPLE_SMC_BUTTONS_CONTEXT)StartContext;
    PVOID waitObjects[2] = { &context->PollStop, &context->PollWake };
    LARGE_INTEGER interval;

    for (;;) {
        ULONG periodMs =
            (InterlockedCompareExchange(&context->DisplayOff, 0, 0) != 0)
                ? APPLE_SMC_BUTTONS_POLL_DISPLAY_OFF_MS
                : APPLE_SMC_BUTTONS_POLL_INTERVAL_MS;
        NTSTATUS wait;

        /* Negative == relative, in 100 ns units. */
        interval.QuadPart = -((LONGLONG)periodMs * 10000LL);
        wait = KeWaitForMultipleObjects(2, waitObjects, WaitAny, Executive,
                                        KernelMode, FALSE, &interval, NULL);
        if (wait == STATUS_WAIT_0)
            break; /* stop event signalled */
        AppleSmcButtonsPollOnce(context);
    }

    /* Leave the keyboard released on the way out. */
    AppleSmcButtonsReleaseKeys(context);
    PsTerminateSystemThread(STATUS_SUCCESS);
}

NTSTATUS
AppleSmcButtonsStartPolling(
    PAPPLE_SMC_BUTTONS_CONTEXT Context
    )
{
    HANDLE thread = NULL;
    OBJECT_ATTRIBUTES attributes;
    NTSTATUS status;

    PAGED_CODE();

    if (Context->PollRunning)
        return STATUS_SUCCESS;

    KeClearEvent(&Context->PollStop);
    Context->PressActive = FALSE;
    Context->LongFired = FALSE;

    InitializeObjectAttributes(&attributes, NULL, OBJ_KERNEL_HANDLE, NULL, NULL);
    status = PsCreateSystemThread(&thread, THREAD_ALL_ACCESS, &attributes, NULL,
                                  NULL, AppleSmcButtonsPollRoutine, Context);
    if (!NT_SUCCESS(status)) {
        BTN_LOG(DPFLTR_ERROR_LEVEL, "PsCreateSystemThread failed (%08lX)\n",
                (ULONG)status);
        return status;
    }

    status = ObReferenceObjectByHandle(thread, THREAD_ALL_ACCESS,
                                       *PsThreadType, KernelMode,
                                       (PVOID *)&Context->PollThread, NULL);
    if (!NT_SUCCESS(status)) {
        /* Keep the handle until the unreferenced thread has stopped using the
         * device context. D0Entry may fail immediately after this returns. */
        KeSetEvent(&Context->PollStop, IO_NO_INCREMENT, FALSE);
        (VOID)ZwWaitForSingleObject(thread, FALSE, NULL);
        ZwClose(thread);
        Context->PollThread = NULL;
        return status;
    }
    ZwClose(thread);

    Context->PollRunning = TRUE;
    return STATUS_SUCCESS;
}

VOID
AppleSmcButtonsStopPolling(
    PAPPLE_SMC_BUTTONS_CONTEXT Context
    )
{
    PAGED_CODE();

    if (!Context->PollRunning)
        return;

    KeSetEvent(&Context->PollStop, IO_NO_INCREMENT, FALSE);
    if (Context->PollThread != NULL) {
        KeWaitForSingleObject(Context->PollThread, Executive, KernelMode, FALSE,
                              NULL);
        ObDereferenceObject(Context->PollThread);
        Context->PollThread = NULL;
    }
    Context->PollRunning = FALSE;

    /* The link is owned by the poll thread alone; safe to close now. */
    AppleSmcButtonsLinkClose(&Context->Link);
}
