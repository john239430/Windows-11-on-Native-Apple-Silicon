/* SPDX-License-Identifier: MIT */

#include "../AppleTrackpadMouse.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static void
Write16(uint8_t *Data, size_t Offset, int16_t Value)
{
    uint16_t encoded = (uint16_t)Value;

    Data[Offset] = (uint8_t)encoded;
    Data[Offset + 1] = (uint8_t)(encoded >> 8);
}

static void
MakeFingerReport(uint8_t Report[76], int16_t X, int16_t Y, uint8_t Buttons)
{
    memset(Report, 0, 76);
    Report[0] = 2;
    Report[30] = 1;
    Report[31] = Buttons;
    Write16(Report, 50, X);
    Write16(Report, 52, Y);
    Write16(Report, 64, 10);
}

static void
TestMotionAndRelease(void)
{
    APPLE_TRACKPAD_MOUSE_STATE state;
    uint8_t apple[76];
    uint8_t mouse[APPLE_TRACKPAD_MOUSE_REPORT_LENGTH];

    AppleTrackpadMouseReset(&state);
    MakeFingerReport(apple, 100, 200, 1);
    assert(AppleTrackpadMouseTranslate(&state, apple, sizeof(apple), mouse) ==
           AppleTrackpadMouseSuccess);
    assert(mouse[0] == APPLE_TRACKPAD_MOUSE_REPORT_ID && mouse[1] == 1 &&
           mouse[2] == 0 && mouse[3] == 0);

    MakeFingerReport(apple, 180, 120, 0);
    assert(AppleTrackpadMouseTranslate(&state, apple, sizeof(apple), mouse) ==
           AppleTrackpadMouseSuccess);
    assert(mouse[1] == 0 && (int8_t)mouse[2] == 16 &&
           (int8_t)mouse[3] == 16);

    memset(apple, 0, 46);
    apple[0] = 2;
    assert(AppleTrackpadMouseTranslate(&state, apple, 46, mouse) ==
           AppleTrackpadMouseSuccess);
    assert(!state.Active && mouse[2] == 0 && mouse[3] == 0);
}

static void
TestValidationAndClamp(void)
{
    APPLE_TRACKPAD_MOUSE_STATE state;
    uint8_t apple[76];
    uint8_t mouse[APPLE_TRACKPAD_MOUSE_REPORT_LENGTH];

    AppleTrackpadMouseReset(&state);
    assert(AppleTrackpadMouseTranslate(&state, apple, 10, mouse) ==
           AppleTrackpadMouseInvalidReport);
    MakeFingerReport(apple, -5000, 7000, 0);
    assert(AppleTrackpadMouseTranslate(&state, apple, sizeof(apple), mouse) ==
           AppleTrackpadMouseSuccess);
    MakeFingerReport(apple, 5000, -1000, 0);
    assert(AppleTrackpadMouseTranslate(&state, apple, sizeof(apple), mouse) ==
           AppleTrackpadMouseSuccess);
    assert((int8_t)mouse[2] == 127 && (int8_t)mouse[3] == 127);
}

static void
TestContacts(void)
{
    APPLE_TRACKPAD_MOUSE_STATE state;
    const uint8_t slots[2] = { 0U, 1U };
    int16_t x[2] = { 100, 4000 };
    int16_t y[2] = { 200, 5000 };
    uint8_t mouse[APPLE_TRACKPAD_MOUSE_REPORT_LENGTH];

    AppleTrackpadMouseReset(&state);
    assert(AppleTrackpadMouseFromContacts(&state, slots, x, y, 1, 0, mouse) ==
           AppleTrackpadMouseSuccess);
    assert(mouse[0] == APPLE_TRACKPAD_MOUSE_REPORT_ID && mouse[1] == 0 &&
           mouse[2] == 0 && mouse[3] == 0);
    /* Right and up the pad; the second finger does not move the pointer. */
    x[0] = 150;
    y[0] = 300;
    assert(AppleTrackpadMouseFromContacts(&state, slots, x, y, 2, 1, mouse) ==
           AppleTrackpadMouseSuccess);
    assert(mouse[1] == 1 && (int8_t)mouse[2] == 10 && (int8_t)mouse[3] == -20);
    /* The first finger lifts: follow the second one without a jump. */
    assert(AppleTrackpadMouseFromContacts(&state, slots + 1, x + 1, y + 1, 1, 0,
                                          mouse) == AppleTrackpadMouseSuccess);
    assert(state.Slot == 1 && mouse[2] == 0 && mouse[3] == 0);
    x[1] = 3990;
    assert(AppleTrackpadMouseFromContacts(&state, slots + 1, x + 1, y + 1, 1, 0,
                                          mouse) == AppleTrackpadMouseSuccess);
    assert((int8_t)mouse[2] == -2 && mouse[3] == 0);
    /* All fingers up; a tap still reports its button. */
    assert(AppleTrackpadMouseFromContacts(&state, NULL, NULL, NULL, 0, 1,
                                          mouse) == AppleTrackpadMouseSuccess);
    assert(!state.Active && mouse[1] == 1 && mouse[2] == 0 && mouse[3] == 0);
    assert(AppleTrackpadMouseFromContacts(&state, NULL, x, y, 1, 0, mouse) ==
           AppleTrackpadMouseInvalidArgument);
}

int
main(void)
{
    TestContacts();
    TestMotionAndRelease();
    TestValidationAndClamp();
    puts("AppleTrackpadMouse tests passed");
    return 0;
}
