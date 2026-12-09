/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
#pragma once

/*
 * User-visible control surface for AppleMtpHid (Force Touch haptics, click
 * weight, quiet clicking, palm rejection, typing DWT, and keyboard Fn mode).
 * Shared verbatim between AppleMtpHid.sys and user-mode tools such as
 * AuroraControl.exe.
 */

/* {9c51a7e4-3b8d-4f22-91a6-5e2c84d0b713} */
#ifdef DEFINE_GUID
DEFINE_GUID(GUID_DEVINTERFACE_APPLE_MTP_HID,
    0x9c51a7e4u, 0x3b8du, 0x4f22u,
    0x91u, 0xa6u, 0x5eu, 0x2cu, 0x84u, 0xd0u, 0xb7u, 0x13u);
#endif

#define APPLE_MTP_IOCTL_DEVICE_TYPE 0x8a34u

#define IOCTL_APPLE_MTP_GET_SETTINGS \
    CTL_CODE(APPLE_MTP_IOCTL_DEVICE_TYPE, 0x800u, METHOD_BUFFERED, FILE_READ_ACCESS)
#define IOCTL_APPLE_MTP_SET_SETTINGS \
    CTL_CODE(APPLE_MTP_IOCTL_DEVICE_TYPE, 0x801u, METHOD_BUFFERED, FILE_WRITE_ACCESS)
#define IOCTL_APPLE_MTP_TEST_HAPTIC \
    CTL_CODE(APPLE_MTP_IOCTL_DEVICE_TYPE, 0x802u, METHOD_BUFFERED, FILE_WRITE_ACCESS)

#define APPLE_MTP_SETTINGS_VERSION          1u
#define APPLE_MTP_SET_FLAG_PREVIEW_CLICK    (1u << 0)

#define APPLE_MTP_TEST_HAPTIC_PRESS         1u
#define APPLE_MTP_TEST_HAPTIC_RELEASE       2u
#define APPLE_MTP_TEST_HAPTIC_DEEP_CLICK    3u

typedef struct _APPLE_MTP_SETTINGS {
    UINT32 Version;
    UINT32 Flags;
    /* Force Touch & Haptic feedback (synced with Windows 11 HID 0x41 / 0x06) */
    UINT32 HapticEnabled;           /* 0 or 1 */
    UINT32 HapticIntensity;         /* 0..100 (0=muted, 50=macOS baseline, 100=max) */
    UINT32 ClickLevel;              /* 1=Light, 2=Medium, 3=Firm */
    UINT32 SilentClick;             /* 0 or 1: macOS Quiet Clicking */
    UINT32 ForceClickEnabled;       /* 0 or 1: Stage 2 deep click detent */
    /* Tap & Palm Rejection */
    UINT32 TapToClick;              /* 0 or 1 */
    UINT32 PalmRejectionEnabled;    /* 0 or 1 */
    UINT32 PalmTypingDelayMs;       /* 0..2000 */
    UINT32 PalmEdgeZonePercent;     /* 0..35 */
    /* Keyboard Fn row policy */
    UINT32 FnMode;                  /* 0=raw F-keys, 1=media-first, 2=F-keys-first */
    /* Read-only live status & telemetry (ignored on SET) */
    UINT32 ActuatorReady;           /* 0 or 1 */
    UINT32 HostHapticActive;        /* 0 or 1: 0x21 host mode active */
    UINT32 FactoryPressStrength;    /* strength byte from actuator 0x22 */
    UINT32 FactoryReleaseStrength;  /* strength byte from actuator 0x23 */
    UINT32 SensorWidthHundredthsMm;
    UINT32 SensorHeightHundredthsMm;
    UINT32 PalmRejectionsTotal;
    UINT32 HapticClicksPlayed;
    UINT32 DeepClicksPlayed;
} APPLE_MTP_SETTINGS, *PAPPLE_MTP_SETTINGS;

typedef struct _APPLE_MTP_TEST_HAPTIC_REQ {
    UINT32 Version;
    UINT32 Kind;      /* APPLE_MTP_TEST_HAPTIC_* */
    UINT32 Intensity; /* 0..100, or 0xFFFFFFFF to use current intensity */
} APPLE_MTP_TEST_HAPTIC_REQ, *PAPPLE_MTP_TEST_HAPTIC_REQ;
