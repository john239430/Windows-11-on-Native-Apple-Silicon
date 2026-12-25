/* SPDX-License-Identifier: MIT */

#pragma once

/* A relative mouse for hosts without Precision Touchpad support (WinPE). */

#include <stddef.h>
#include <stdint.h>

#define APPLE_TRACKPAD_MOUSE_REPORT_ID 6U
#define APPLE_TRACKPAD_MOUSE_REPORT_LENGTH 4U

typedef struct _APPLE_TRACKPAD_MOUSE_STATE {
    int Active;
    uint8_t Slot;
    int16_t LastX;
    int16_t LastY;
    int32_t RemainderX;
    int32_t RemainderY;
} APPLE_TRACKPAD_MOUSE_STATE;

typedef enum _APPLE_TRACKPAD_MOUSE_STATUS {
    AppleTrackpadMouseSuccess = 0,
    AppleTrackpadMouseInvalidArgument,
    AppleTrackpadMouseInvalidReport
} APPLE_TRACKPAD_MOUSE_STATUS;

extern const uint8_t AppleTrackpadMouseDescriptor[];
extern const size_t AppleTrackpadMouseDescriptorLength;

void
AppleTrackpadMouseReset(
    APPLE_TRACKPAD_MOUSE_STATE *State
    );

APPLE_TRACKPAD_MOUSE_STATUS
AppleTrackpadMouseTranslate(
    APPLE_TRACKPAD_MOUSE_STATE *State,
    const uint8_t *AppleReport,
    size_t AppleReportLength,
    uint8_t MouseReport[APPLE_TRACKPAD_MOUSE_REPORT_LENGTH]
    );

/*
 * Build one mouse report from a frame's contacts, for a transport that has
 * already decoded them (AppleTrackpadPrecision's LastConfident arrays).  The
 * pointer follows one contact until it lifts, so a second finger, or a change
 * of contact, never makes it jump.
 */
APPLE_TRACKPAD_MOUSE_STATUS
AppleTrackpadMouseFromContacts(
    APPLE_TRACKPAD_MOUSE_STATE *State,
    const uint8_t *Slots,
    const int16_t *X,
    const int16_t *Y,
    size_t Count,
    int ButtonDown,
    uint8_t MouseReport[APPLE_TRACKPAD_MOUSE_REPORT_LENGTH]
    );
