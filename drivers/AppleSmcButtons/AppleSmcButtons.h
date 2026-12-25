/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
#ifndef NTASI_APPLE_SMC_BUTTONS_H
#define NTASI_APPLE_SMC_BUTTONS_H

/*
 * AppleSmcButtons -- J414s (M2 Pro / T6020) power / lid button bridge.
 *
 * KMDF driver for ACPI\NTAS0054, a resource-less companion devnode (empty
 * _CRS) that reaches the SMC through the transport owner's
 * GUID_DEVINTERFACE_APPLE_SMC interface and republishes the SMC's power-button
 * events as a Windows HID "System Control" collection over VHF, so the OS
 * applies its normal power-button / sleep-button policy.
 *
 * ==========================================================================
 * THIS DRIVER IS A READER, AND NOT AN RTKit OWNER
 * ==========================================================================
 * It never maps the ASC mailbox or the SRAM aperture and never runs an RTKit
 * handshake: the SMC has exactly one mailbox and exactly one owner
 * (AppleSmcGpio/NTAS0052 in shipping builds, or AppleSmc/NTAS0032 in the
 * diagnostic profile).  A second RTKit client on that mailbox would corrupt
 * both sessions.  This driver only issues read IOCTLs on the owner's interface
 * from a single PASSIVE_LEVEL poll thread -- the exact discipline
 * drivers/AppleSmcBattery follows.
 *
 * ==========================================================================
 * NOTHING IN THE HARDWARE-FACING PATH HAS EVER EXECUTED
 * ==========================================================================
 * The decode (AppleSmcButtonsCore) and the HID collection
 * (AppleSmcButtonsHidCore) are host-tested; the VHF child, the poll thread and
 * the link IOCTLs below have never run on hardware.  See README.md.
 */

#include <ntddk.h>
#include <wdf.h>
#include <ntstrsafe.h>
#include <initguid.h>
#include <vhf.h>

#include <poclass.h>

#include "AppleSmcButtonsCore.h"
#include "AppleSmcButtonsHidCore.h"
/* AppleSmcButtonsLink.h pulls ../AppleSmc/AppleSmcIoctl.h, whose
 * DEFINE_GUID(GUID_DEVINTERFACE_APPLE_SMC) allocates storage here because
 * <initguid.h> is in scope (DECLSPEC_SELECTANY folds the two TUs that include
 * this header). */
#include "AppleSmcButtonsLink.h"

/* Poll cadence.  A human power-button press lasts far longer than this, so a
 * 60 ms poll catches every deliberate press while keeping the SMC command rate
 * negligible. */
#define APPLE_SMC_BUTTONS_POLL_INTERVAL_MS 60u
#define APPLE_SMC_BUTTONS_POLL_DISPLAY_OFF_MS 250u

/*
 * Press policy (see AppleSmcButtonsHw.c).  The lock chord fires on RELEASE, not
 * on the press edge, so a keydown never locks instantly and a tap can be told
 * apart from a hold.  A press held past LONGPRESS_MS raises Ctrl+Alt+Del (the
 * shutdown / sign-out screen) once, and its release then does nothing.  A
 * release shorter than DEBOUNCE_MS is ignored as contact bounce.
 */
#define APPLE_SMC_BUTTONS_LONGPRESS_MS 3000u
#define APPLE_SMC_BUTTONS_DEBOUNCE_MS  40u

typedef struct _APPLE_SMC_BUTTONS_CONTEXT {
    WDFDEVICE Device;

    /* VHF HID child. */
    VHFHANDLE Vhf;
    volatile LONG VhfCreateStarted;
    WCHAR VhfInstanceId[16];
    BOOLEAN KeysAsserted;   /* a chord is currently held down (needs release) */

    /* Press-timing state machine (poll thread only). */
    BOOLEAN PressActive;    /* bHLD is currently held */
    BOOLEAN LongFired;      /* the long-press chord already fired this hold */
    BOOLEAN ReleasePending; /* a chord was sent down last poll; release it now */
    ULONGLONG PressStart;   /* KeQueryInterruptTime at the press edge (100 ns) */

    /* Policy read once from the devnode registry (default OFF, see D0Entry). */
    BOOLEAN LongPressEnabled; /* hold >= LONGPRESS_MS -> Ctrl+Alt+Del */
    BOOLEAN LockOnLidClose;   /* MSLD open->closed -> Win+L lock */

    /* Lid switch state (poll thread only; MSLD non-zero == closed). */
    BOOLEAN LidStateKnown;
    BOOLEAN LidClosed;
    UINT32 LidTransitions;
    UINT32 LidPollTick;
    UINT32 LidPollCount;
    BOOLEAN TelemetryDirty;

    /*
     * Windows lid switch (GUID_DEVICE_LID).  Off unless the devnode's Device
     * parameters carry LidSwitch=1 when the device is added: a lid report makes
     * Windows run its lid-close action (sleep).  Lid holds the arming/debounce
     * state (AppleSmcButtonsCore.h); LidLock guards it with LidPendingEvent and
     * the parked IOCTL_GET_SYS_BUTTON_EVENT requests in LidEventQueue.
     */
    BOOLEAN LidSwitchEnabled;
    struct ntasi_smcbtn_lid Lid;
    WDFQUEUE LidEventQueue;
    WDFWAITLOCK LidLock;
    ULONG LidPendingEvent;
    ULONG LidLastEvent;
    UINT32 LidEventsReported;
    UINT32 LidQueries;
    /* What the power manager did with the interface: caps queries, event
     * requests parked or answered, and events completed to it. */
    UINT32 LidCapsQueries;
    UINT32 LidEventRequests;
    UINT32 LidEventsDelivered;

    /* Transport to the SMC. */
    APPLE_SMC_BUTTONS_LINK Link;

    /* Poll thread. */
    PKTHREAD PollThread;
    KEVENT PollStop;
    KEVENT PollWake;
    BOOLEAN PollRunning;
    volatile LONG DisplayOff;
    PVOID DisplayStateHandle;

    /*
     * PowerButtonMode (driver parameter, default 0): 0 = a press is a Windows
     * power-button event and the lid reports sleep/wake, both through the HID
     * System Control collection; 1 = the earlier Win+L lock chord, lid not
     * reported.  With LidSwitch=1 the lid goes through GUID_DEVICE_LID only.
     */
    ULONG PowerButtonMode;

    /* Diagnostics. */
    UINT32 PressCount;
    UINT32 LastNotificationSeen;
    UINT32 NotificationCountSeen;
} APPLE_SMC_BUTTONS_CONTEXT, *PAPPLE_SMC_BUTTONS_CONTEXT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(APPLE_SMC_BUTTONS_CONTEXT,
                                   AppleSmcButtonsGetContext)

DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD AppleSmcButtonsEvtDeviceAdd;
EVT_WDF_DEVICE_PREPARE_HARDWARE AppleSmcButtonsEvtPrepareHardware;
EVT_WDF_DEVICE_D0_ENTRY AppleSmcButtonsEvtD0Entry;
EVT_WDF_DEVICE_D0_EXIT AppleSmcButtonsEvtD0Exit;
EVT_WDF_DEVICE_SELF_MANAGED_IO_CLEANUP AppleSmcButtonsEvtSelfManagedIoCleanup;
EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL AppleSmcButtonsEvtIoDeviceControl;

/* AppleSmcButtons.c: feed one MSLD read (TRUE = closed) to the lid switch. */
VOID AppleSmcButtonsLidReport(PAPPLE_SMC_BUTTONS_CONTEXT Context, BOOLEAN Closed);

/* AppleSmcButtonsHw.c */
NTSTATUS AppleSmcButtonsCreateVhf(PAPPLE_SMC_BUTTONS_CONTEXT Context);
VOID AppleSmcButtonsDeleteVhf(PAPPLE_SMC_BUTTONS_CONTEXT Context);
/* Feed one debounced bHLD sample (TRUE = held) into the press state machine. */
VOID AppleSmcButtonsProcessButton(PAPPLE_SMC_BUTTONS_CONTEXT Context, BOOLEAN Down);
/* Release any held chord (teardown / thread exit). */
VOID AppleSmcButtonsReleaseKeys(PAPPLE_SMC_BUTTONS_CONTEXT Context);
NTSTATUS AppleSmcButtonsStartPolling(PAPPLE_SMC_BUTTONS_CONTEXT Context);
VOID AppleSmcButtonsStopPolling(PAPPLE_SMC_BUTTONS_CONTEXT Context);

#endif /* NTASI_APPLE_SMC_BUTTONS_H */
