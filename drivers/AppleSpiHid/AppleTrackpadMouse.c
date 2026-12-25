/* SPDX-License-Identifier: MIT */
/*
 * The Apple report offsets and finger layout come from Asahi Linux's public
 * drivers/hid/hid-magicmouse.c. This first Windows proof deliberately emits
 * a conventional relative mouse; full precision-touchpad semantics remain a
 * separate stage.
 */

#include "AppleTrackpadMouse.h"

#include <string.h>

#define APPLE_TRACKPAD_REPORT_ID 0x02U
#define APPLE_TRACKPAD_HEADER_LENGTH 46U
#define APPLE_TRACKPAD_FINGER_LENGTH 30U
#define APPLE_TRACKPAD_FINGER_COUNT_OFFSET 30U
#define APPLE_TRACKPAD_BUTTONS_OFFSET 31U
#define APPLE_TRACKPAD_FIRST_FINGER_OFFSET 46U
#define APPLE_TRACKPAD_FINGER_X_OFFSET 4U
#define APPLE_TRACKPAD_FINGER_Y_OFFSET 6U
#define APPLE_TRACKPAD_FINGER_TOUCH_MAJOR_OFFSET 18U
#define APPLE_TRACKPAD_MOTION_DIVISOR 5

const uint8_t AppleTrackpadMouseDescriptor[] = {
    0x05, 0x01,       /* Usage Page (Generic Desktop) */
    0x09, 0x02,       /* Usage (Mouse) */
    0xa1, 0x01,       /* Collection (Application) */
    0x85, APPLE_TRACKPAD_MOUSE_REPORT_ID,
    0x09, 0x01,       /* Usage (Pointer) */
    0xa1, 0x00,       /* Collection (Physical) */
    0x05, 0x09,       /* Usage Page (Button) */
    0x19, 0x01,
    0x29, 0x03,
    0x15, 0x00,
    0x25, 0x01,
    0x95, 0x03,
    0x75, 0x01,
    0x81, 0x02,       /* Input (Data, Variable, Absolute) */
    0x95, 0x01,
    0x75, 0x05,
    0x81, 0x01,       /* Input (Constant) */
    0x05, 0x01,
    0x09, 0x30,       /* Usage (X) */
    0x09, 0x31,       /* Usage (Y) */
    0x15, 0x81,       /* Logical Minimum (-127) */
    0x25, 0x7f,       /* Logical Maximum (127) */
    0x75, 0x08,
    0x95, 0x02,
    0x81, 0x06,       /* Input (Data, Variable, Relative) */
    0xc0,
    0xc0
};

const size_t AppleTrackpadMouseDescriptorLength =
    sizeof(AppleTrackpadMouseDescriptor);

static int16_t
AppleTrackpadReadSigned16(
    const uint8_t *Data
    )
{
    uint16_t value = (uint16_t)((uint16_t)Data[0] |
                                ((uint16_t)Data[1] << 8));

    return (int16_t)value;
}

static int8_t
AppleTrackpadScaleMotion(
    int32_t Delta,
    int32_t *Remainder
    )
{
    int32_t total = Delta + *Remainder;
    int32_t scaled = total / APPLE_TRACKPAD_MOTION_DIVISOR;

    *Remainder = total - scaled * APPLE_TRACKPAD_MOTION_DIVISOR;
    if (scaled > 127) {
        *Remainder = 0;
        scaled = 127;
    } else if (scaled < -127) {
        *Remainder = 0;
        scaled = -127;
    }
    return (int8_t)scaled;
}

void
AppleTrackpadMouseReset(
    APPLE_TRACKPAD_MOUSE_STATE *State
    )
{
    if (State != NULL)
        memset(State, 0, sizeof(*State));
}

APPLE_TRACKPAD_MOUSE_STATUS
AppleTrackpadMouseFromContacts(
    APPLE_TRACKPAD_MOUSE_STATE *State,
    const uint8_t *Slots,
    const int16_t *X,
    const int16_t *Y,
    size_t Count,
    int ButtonDown,
    uint8_t MouseReport[APPLE_TRACKPAD_MOUSE_REPORT_LENGTH]
    )
{
    size_t index;
    int8_t deltaX = 0;
    int8_t deltaY = 0;

    if (State == NULL || MouseReport == NULL ||
        (Count != 0U && (Slots == NULL || X == NULL || Y == NULL)))
        return AppleTrackpadMouseInvalidArgument;

    for (index = 0U; index < Count; index++) {
        if (State->Active && Slots[index] == State->Slot)
            break;
    }
    if (index < Count) {
        deltaX = AppleTrackpadScaleMotion(
            (int32_t)X[index] - State->LastX, &State->RemainderX);
        deltaY = AppleTrackpadScaleMotion(
            (int32_t)State->LastY - Y[index], &State->RemainderY);
    } else {
        AppleTrackpadMouseReset(State);
        index = 0U;
    }
    if (Count != 0U) {
        State->Active = 1;
        State->Slot = Slots[index];
        State->LastX = X[index];
        State->LastY = Y[index];
    }

    MouseReport[0] = APPLE_TRACKPAD_MOUSE_REPORT_ID;
    MouseReport[1] = ButtonDown ? 1U : 0U;
    MouseReport[2] = (uint8_t)deltaX;
    MouseReport[3] = (uint8_t)deltaY;
    return AppleTrackpadMouseSuccess;
}

APPLE_TRACKPAD_MOUSE_STATUS
AppleTrackpadMouseTranslate(
    APPLE_TRACKPAD_MOUSE_STATE *State,
    const uint8_t *AppleReport,
    size_t AppleReportLength,
    uint8_t MouseReport[APPLE_TRACKPAD_MOUSE_REPORT_LENGTH]
    )
{
    uint8_t fingerCount;
    int8_t deltaX = 0;
    int8_t deltaY = 0;

    if (State == NULL || AppleReport == NULL || MouseReport == NULL)
        return AppleTrackpadMouseInvalidArgument;
    if (AppleReportLength < APPLE_TRACKPAD_HEADER_LENGTH ||
        AppleReport[0] != APPLE_TRACKPAD_REPORT_ID)
        return AppleTrackpadMouseInvalidReport;

    fingerCount = AppleReport[APPLE_TRACKPAD_FINGER_COUNT_OFFSET];
    if (fingerCount != 0) {
        const uint8_t *finger;
        int16_t x;
        int16_t y;

        if (AppleReportLength < APPLE_TRACKPAD_HEADER_LENGTH +
                                APPLE_TRACKPAD_FINGER_LENGTH)
            return AppleTrackpadMouseInvalidReport;
        finger = AppleReport + APPLE_TRACKPAD_FIRST_FINGER_OFFSET;
        if (AppleTrackpadReadSigned16(
                finger + APPLE_TRACKPAD_FINGER_TOUCH_MAJOR_OFFSET) != 0) {
            x = AppleTrackpadReadSigned16(
                finger + APPLE_TRACKPAD_FINGER_X_OFFSET);
            y = AppleTrackpadReadSigned16(
                finger + APPLE_TRACKPAD_FINGER_Y_OFFSET);
            if (State->Active) {
                deltaX = AppleTrackpadScaleMotion(
                    (int32_t)x - State->LastX, &State->RemainderX);
                deltaY = AppleTrackpadScaleMotion(
                    (int32_t)State->LastY - y, &State->RemainderY);
            } else {
                State->Active = 1;
                State->RemainderX = 0;
                State->RemainderY = 0;
            }
            State->LastX = x;
            State->LastY = y;
        } else {
            AppleTrackpadMouseReset(State);
        }
    } else {
        AppleTrackpadMouseReset(State);
    }

    MouseReport[0] = APPLE_TRACKPAD_MOUSE_REPORT_ID;
    MouseReport[1] = AppleReport[APPLE_TRACKPAD_BUTTONS_OFFSET] & 1U;
    MouseReport[2] = (uint8_t)deltaX;
    MouseReport[3] = (uint8_t)deltaY;
    return AppleTrackpadMouseSuccess;
}
