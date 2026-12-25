/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
#pragma once

/*
 * User-visible control surface for the J414s keyboard-backlight driver.
 * Shared verbatim between the KMDF driver and any user-mode consumer (for
 * example a hotkey agent reacting to the MTP keyboard's illumination keys).
 */

/* {60950781-5aa4-40c0-a3fe-e02deee10d6e} */
DEFINE_GUID(GUID_DEVINTERFACE_APPLE_KBD_BACKLIGHT,
    0x60950781, 0x5aa4, 0x40c0,
    0xa3, 0xfe, 0xe0, 0x2d, 0xee, 0xe1, 0x0d, 0x6e);

#define APPLE_KBL_DEVICE_TYPE 0x8a31u

#define IOCTL_APPLE_KBL_GET_BRIGHTNESS \
    CTL_CODE(APPLE_KBL_DEVICE_TYPE, 0x800, METHOD_BUFFERED, FILE_READ_ACCESS)
#define IOCTL_APPLE_KBL_SET_BRIGHTNESS \
    CTL_CODE(APPLE_KBL_DEVICE_TYPE, 0x801, METHOD_BUFFERED, FILE_WRITE_ACCESS)

/*
 * User activity (a key or trackpad report), sent by the keyboard/trackpad
 * driver at most about once a second.  No buffers.  It ends the idle-off
 * state and restarts the idle timer (Parameters\IdleOffSeconds).
 */
#define IOCTL_APPLE_KBL_ACTIVITY \
    CTL_CODE(APPLE_KBL_DEVICE_TYPE, 0x802, METHOD_BUFFERED, FILE_WRITE_ACCESS)

typedef struct _APPLE_KBL_BRIGHTNESS {
    /*
     * 0 (off) .. MaxBrightness (full).  Set requests above max are refused.
     * This is the driver-owned level (DefaultBrightness at boot).  It is
     * shown while Windows Dynamic Lighting leaves the LampArray autonomous;
     * while Dynamic Lighting controls the lamps, a set is remembered and
     * shown once control is handed back.  Get returns this level.
     */
    UINT32 Brightness;
    /* Always the platform maximum (255 on J414s); ignored on input. */
    UINT32 MaxBrightness;
} APPLE_KBL_BRIGHTNESS, *PAPPLE_KBL_BRIGHTNESS;
