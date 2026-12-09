/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
#ifndef NTASI_APPLE_KBD_BACKLIGHT_LAMPARRAY_H
#define NTASI_APPLE_KBD_BACKLIGHT_LAMPARRAY_H

/*
 * HID LampArray (Lighting And Illumination page 0x59) model of the single
 * white keyboard-backlight PWM channel, host-testable seam.
 *
 * Windows Dynamic Lighting drives any HID LampArray collection.  The KMDF
 * driver publishes the descriptor below through the Virtual HID Framework
 * and forwards GetFeature/SetFeature packets here; this file owns report
 * parsing, the LampArray state machine and the color -> brightness rule.
 * The resulting 0..APPLE_KBL_MAX_BRIGHTNESS level goes through the existing
 * leds-pwm/pwm-apple arithmetic in AppleKbdBacklightCore.c unchanged.
 *
 * Provenance:
 *  - Usages, report semantics, LampAttributes auto-increment, LampUpdate
 *    validation rules and AutonomousMode: USB-IF HID Usage Tables 1.4,
 *    chapter 26 "Lighting And Illumination Page (0x59)".
 *  - Report layout: Microsoft ArduinoHidForWindows LampArrayReportDescriptor.h
 *    (MIT, WaratahCmd-generated), restricted to 8 multi-update slots exactly
 *    as there; report sizes 22/2/28/50/9/1 bytes after the report ID.
 *  - Lamp color declaration 255/255/255 RGB, IntensityLevelCount 1, and the
 *    reference consumer ignoring the intensity channel for such lamps: the
 *    same repository's examples/LampArray/LampArray.ino.
 *
 * Every buffer here includes the report ID in byte 0, matching what hidclass
 * hands a VHF source driver in HID_XFER_PACKET.reportBuffer.  Multi-byte
 * fields are little-endian.  No WDK dependency.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define APPLE_KBL_LA_REPORT_ID_ARRAY_ATTRIBUTES  1u
#define APPLE_KBL_LA_REPORT_ID_LAMP_REQUEST      2u
#define APPLE_KBL_LA_REPORT_ID_LAMP_RESPONSE     3u
#define APPLE_KBL_LA_REPORT_ID_MULTI_UPDATE      4u
#define APPLE_KBL_LA_REPORT_ID_RANGE_UPDATE      5u
#define APPLE_KBL_LA_REPORT_ID_CONTROL           6u

/* Report lengths including the report ID byte. */
#define APPLE_KBL_LA_ARRAY_ATTRIBUTES_LEN 23u
#define APPLE_KBL_LA_LAMP_REQUEST_LEN      3u
#define APPLE_KBL_LA_LAMP_RESPONSE_LEN    29u
#define APPLE_KBL_LA_MULTI_UPDATE_LEN     51u
#define APPLE_KBL_LA_RANGE_UPDATE_LEN     10u
#define APPLE_KBL_LA_CONTROL_LEN           2u

#define APPLE_KBL_LA_MULTI_UPDATE_SLOTS 8u
#define APPLE_KBL_LA_UPDATE_COMPLETE    0x01u

/* HUT 26.2.1 / 26.3.1 values. */
#define APPLE_KBL_LA_KIND_KEYBOARD          1u
#define APPLE_KBL_LA_PURPOSE_CONTROL        0x01u
#define APPLE_KBL_LA_PURPOSE_ILLUMINATION   0x10u

/*
 * Geometry of the 13-inch MacBook Air key field (micrometers, HUT origin at
 * the far top-left corner, X across the keys, Y toward the user, Z down).
 * The backlight is one white LED string behind every key on one PWM channel;
 * it is published as four zone lamps across the keyboard so Windows effects
 * have positions to work with, and the driver combines them by taking the
 * brightest.
 */
#define APPLE_KBL_LA_LAMP_COUNT        4u
#define APPLE_KBL_LA_BOX_WIDTH_UM      275000u
#define APPLE_KBL_LA_BOX_HEIGHT_UM     110000u
#define APPLE_KBL_LA_BOX_DEPTH_UM      3000u
#define APPLE_KBL_LA_LAMP_Y_UM         55000u
#define APPLE_KBL_LA_LAMP_Z_UM         1500u
/* Three MMIO writes per update; 100 Hz leaves Windows effects headroom. */
#define APPLE_KBL_LA_MIN_UPDATE_US     10000u
/* Report processing plus one 40 us PWM period, rounded up generously. */
#define APPLE_KBL_LA_UPDATE_LATENCY_US 1000u
#define APPLE_KBL_LA_COLOR_LEVELS      255u
#define APPLE_KBL_LA_INTENSITY_LEVELS  1u

extern const uint8_t apple_kbl_la_report_descriptor[];
extern const uint16_t apple_kbl_la_report_descriptor_length;

typedef struct APPLE_KBL_LAMP_COLOR {
    uint8_t Red;
    uint8_t Green;
    uint8_t Blue;
    uint8_t Intensity;
} APPLE_KBL_LAMP_COLOR;

typedef struct APPLE_KBL_LAMPARRAY {
    /* Written by update reports; copied to Committed on LampUpdateComplete
     * (HUT 26.11: the device applies a batch at once). */
    APPLE_KBL_LAMP_COLOR Pending[APPLE_KBL_LA_LAMP_COUNT];
    APPLE_KBL_LAMP_COLOR Committed[APPLE_KBL_LA_LAMP_COUNT];
    /* LampId returned by the next LampAttributesResponseReport. */
    uint16_t NextLampId;
    /* HUT 26.10.1: enabled by default; the device owns the lamps. */
    bool Autonomous;
    /* Set once the host has committed a batch since AutonomousMode was
     * cleared.  Until then the device-set state must persist. */
    bool HostStateValid;
} APPLE_KBL_LAMPARRAY;

typedef enum APPLE_KBL_LA_RESULT {
    APPLE_KBL_LA_OK = 0,
    /* Well-formed report the spec says to ignore (bad LampId, duplicate
     * slot, reversed range ...).  State is untouched. */
    APPLE_KBL_LA_IGNORED,
    APPLE_KBL_LA_BUFFER_TOO_SMALL,
    APPLE_KBL_LA_UNSUPPORTED_REPORT,
    APPLE_KBL_LA_INVALID_ARGUMENT
} APPLE_KBL_LA_RESULT;

void apple_kbl_la_init(APPLE_KBL_LAMPARRAY *lamp_array);

/*
 * GetFeature.  Fills report[0..*report_length) (report ID included) for
 * the array attributes, lamp attributes (then advances NextLampId with
 * wraparound), the pending lamp request, and the control report.  The two
 * update reports are write-only.
 */
APPLE_KBL_LA_RESULT apple_kbl_la_get_feature(APPLE_KBL_LAMPARRAY *lamp_array,
                                             uint8_t report_id,
                                             uint8_t *report,
                                             size_t capacity,
                                             size_t *report_length);

/*
 * SetFeature.  report[0] is the report ID; trailing bytes beyond the
 * report's own length are ignored (hidclass may pass the collection's
 * maximum feature length).  *brightness_changed is true when the value
 * apple_kbl_la_target_brightness() returns may have changed.
 */
APPLE_KBL_LA_RESULT apple_kbl_la_set_feature(APPLE_KBL_LAMPARRAY *lamp_array,
                                             const uint8_t *report,
                                             size_t length,
                                             bool *brightness_changed);

/*
 * One lamp's color as a white-LED level, 0..APPLE_KBL_MAX_BRIGHTNESS:
 * max(R, G, B), so a Windows brightness slider scales any chosen color
 * linearly and a saturated color is not rendered dim.  The intensity
 * channel is a gain only when the lamp declares more than one intensity
 * level; with the declared single level it is ignored, as in Microsoft's
 * reference LampArray device.
 */
uint32_t apple_kbl_la_color_brightness(const APPLE_KBL_LAMP_COLOR *color,
                                       uint32_t intensity_level_count);

/*
 * Level the PWM should show: the autonomous (driver default / IOCTL)
 * level while the device is autonomous or the host has not committed a
 * batch yet, otherwise the brightest committed lamp.
 */
uint32_t apple_kbl_la_target_brightness(const APPLE_KBL_LAMPARRAY *lamp_array,
                                        uint32_t autonomous_brightness);

#endif
