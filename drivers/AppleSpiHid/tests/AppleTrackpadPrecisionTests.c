/* SPDX-License-Identifier: MIT */

#include "../AppleTrackpadPrecision.h"
#include "../AppleHidReport.h"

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

static uint16_t
Read16(const uint8_t *Data)
{
    return (uint16_t)((uint16_t)Data[0] | ((uint16_t)Data[1] << 8));
}

static uint32_t
Read32(const uint8_t *Data)
{
    return (uint32_t)Data[0] | ((uint32_t)Data[1] << 8) |
        ((uint32_t)Data[2] << 16) | ((uint32_t)Data[3] << 24);
}

static void
Write32(uint8_t *Data, size_t Offset, uint32_t Value)
{
    Data[Offset] = (uint8_t)Value;
    Data[Offset + 1] = (uint8_t)(Value >> 8);
    Data[Offset + 2] = (uint8_t)(Value >> 16);
    Data[Offset + 3] = (uint8_t)(Value >> 24);
}

static size_t
MakeReport(uint8_t *Report, const int16_t *Coordinates, size_t Count,
           uint8_t Buttons)
{
    size_t length = 46U + Count * 30U;
    size_t index;

    memset(Report, 0, length);
    Report[0] = 2;
    Report[30] = (uint8_t)Count;
    Report[31] = Buttons;
    for (index = 0; index < Count; index++) {
        size_t finger = 46U + index * 30U;

        Write16(Report, finger + 4U, Coordinates[index * 2U]);
        Write16(Report, finger + 6U, Coordinates[index * 2U + 1U]);
        Write16(Report, finger + 18U, 10);
    }
    return length;
}

static size_t
MakeMtpReport(uint8_t *Report, int IncludeReportId,
              const int16_t *Coordinates, size_t Count, uint8_t Buttons)
{
    size_t prefix = IncludeReportId ? 1U : 0U;
    size_t length = prefix + 38U + Count * 30U;
    size_t index;

    memset(Report, 0, length);
    if (IncludeReportId)
        Report[0] = 0x75U;
    Report[prefix + 22U] = (uint8_t)Count;
    Report[prefix + 23U] = Buttons;
    for (index = 0; index < Count; index++) {
        size_t finger = prefix + 38U + index * 30U;

        Write16(Report, finger + 4U, Coordinates[index * 2U]);
        Write16(Report, finger + 6U, Coordinates[index * 2U + 1U]);
        Write16(Report, finger + 18U, 10);
    }
    return length;
}

static void
TestContactsAndRelease(void)
{
    APPLE_TRACKPAD_PRECISION_STATE state;
    uint8_t apple[46U + 5U * 30U];
    uint8_t report[APPLE_TRACKPAD_PRECISION_REPORT_LENGTH];
    const int16_t first[] = { -5900, 7400, 6500, -200 };
    const int16_t reordered[] = { 6400, -100, -5800, 7300 };
    const int16_t one[] = { -5700, 7200 };
    size_t length;

    AppleTrackpadPrecisionReset(&state);
    length = MakeReport(apple, first, 2, 1);
    assert(AppleTrackpadPrecisionTranslate(&state, apple, length, 100,
                                           report) ==
           AppleTrackpadPrecisionSuccess);
    assert(report[0] == APPLE_TRACKPAD_PRECISION_REPORT_ID);
    assert(report[1] == 0x03);
    assert(Read32(report + 2) == 0U);
    assert(Read16(report + 6) == 0 && Read16(report + 8) == 0);
    assert(report[10] == 0x03 && Read32(report + 11) == 1U);
    assert(Read16(report + 15) == 32767 && Read16(report + 17) == 32767);
    assert(Read16(report + 46) == 100 && report[48] == 2 && report[49] == 1);

    length = MakeReport(apple, reordered, 2, 0);
    assert(AppleTrackpadPrecisionTranslate(&state, apple, length, 110,
                                           report) ==
           AppleTrackpadPrecisionSuccess);
    assert(Read32(report + 2) == 0U && (report[1] & 3U) == 3U);
    assert(Read32(report + 11) == 1U && (report[10] & 3U) == 3U);

    length = MakeReport(apple, one, 1, 0);
    assert(AppleTrackpadPrecisionTranslate(&state, apple, length, 120,
                                           report) ==
           AppleTrackpadPrecisionSuccess);
    assert(report[48] == 2);
    assert((report[1] & 3U) == 3U);
    assert((report[10] & 3U) == 1U);

    length = MakeReport(apple, NULL, 0, 0);
    assert(AppleTrackpadPrecisionTranslate(&state, apple, length, 130,
                                           report) ==
           AppleTrackpadPrecisionSuccess);
    assert(report[48] == 1 && (report[1] & 3U) == 1U);
    assert(AppleTrackpadPrecisionTranslate(&state, apple, length, 140,
                                           report) ==
           AppleTrackpadPrecisionSuccess);
    assert(report[48] == 0);
}

static void
TestFeatures(void)
{
    APPLE_TRACKPAD_PRECISION_STATE state;
    uint8_t report[257];
    size_t length = 0;

    AppleTrackpadPrecisionReset(&state);
    assert(AppleTrackpadPrecisionGetFeature(
               &state, APPLE_TRACKPAD_PRECISION_CAPS_REPORT_ID,
               report, sizeof(report), &length) ==
           AppleTrackpadPrecisionSuccess);
    assert(length == 3 && report[0] == 2 && report[1] == 5 &&
           report[2] == 0);
    assert(AppleTrackpadPrecisionGetFeature(
               &state, APPLE_TRACKPAD_PRECISION_CERT_REPORT_ID,
               report, sizeof(report), &length) ==
           AppleTrackpadPrecisionSuccess);
    assert(length == 257 && report[0] == 3 && report[1] == 0xfc &&
           report[256] == 0xc2);

    memset(report, 0xa5, sizeof(report));
    length = 99U;
    assert(AppleTrackpadPrecisionGetFeature(
               &state, 0xffU, report, 1U, &length) ==
           AppleTrackpadPrecisionUnsupportedReport);
    assert(length == 0U && report[0] == 0xa5U);

    report[0] = APPLE_TRACKPAD_PRECISION_MODE_REPORT_ID;
    report[1] = 3;
    assert(AppleTrackpadPrecisionSetFeature(
               &state, report[0], report, 2) == AppleTrackpadPrecisionSuccess);
    assert(state.InputMode == 3);
    report[0] = APPLE_TRACKPAD_PRECISION_SELECT_REPORT_ID;
    report[1] = 1;
    assert(AppleTrackpadPrecisionSetFeature(
               &state, report[0], report, 2) == AppleTrackpadPrecisionSuccess);
    assert(state.SurfaceEnabled == 1 && state.ButtonEnabled == 0);
}

static void
TestMtpFraming(void)
{
    APPLE_TRACKPAD_PRECISION_STATE state;
    uint8_t apple[1U + 38U + 2U * 30U];
    uint8_t report[APPLE_TRACKPAD_PRECISION_REPORT_LENGTH];
    const int16_t contacts[] = { -5900, 7400, 6500, -200 };
    size_t length;

    AppleTrackpadPrecisionReset(&state);
    length = MakeMtpReport(apple, 0, contacts, 2, 1);
    assert(AppleTrackpadPrecisionTranslateMtp(
               &state, apple, length, 77, report) ==
           AppleTrackpadPrecisionSuccess);
    assert(report[0] == APPLE_TRACKPAD_PRECISION_REPORT_ID);
    assert(report[48] == 2 && report[49] == 1);
    assert(Read16(report + 6) == 0 && Read16(report + 8) == 0);
    assert(Read16(report + 15) == 32767 && Read16(report + 17) == 32767);

    AppleTrackpadPrecisionReset(&state);
    length = MakeMtpReport(apple, 1, contacts, 2, 0);
    assert(AppleTrackpadPrecisionTranslateMtp(
               &state, apple, length, 88, report) ==
           AppleTrackpadPrecisionSuccess);
    assert(report[48] == 2 && report[49] == 0);
    apple[0] = 0x74U;
    assert(AppleTrackpadPrecisionTranslateMtp(
               &state, apple, length, 99, report) ==
           AppleTrackpadPrecisionInvalidReport);
}

static void
TestTapToClickFallback(void)
{
    APPLE_TRACKPAD_PRECISION_STATE state;
    uint8_t apple[38U + 2U * 30U];
    uint8_t report[APPLE_TRACKPAD_PRECISION_REPORT_LENGTH];
    const int16_t one[] = { 100, 200 };
    const int16_t moved[] = { INT16_MAX, INT16_MIN };
    const int16_t two[] = { 100, 200, 300, 400 };
    size_t length;

    AppleTrackpadPrecisionReset(&state);
    AppleTrackpadPrecisionConfigureTap(&state, 1, 2200, 250, 0);
    length = MakeMtpReport(apple, 0, one, 1, 0);
    assert(AppleTrackpadPrecisionTranslateMtp(
               &state, apple, length, 1000, report) ==
           AppleTrackpadPrecisionSuccess);
    assert(report[49] == 0U &&
           AppleTrackpadPrecisionTakeTapRelease(&state) == 0);
    length = MakeMtpReport(apple, 0, NULL, 0, 0);
    assert(AppleTrackpadPrecisionTranslateMtp(
               &state, apple, length, 2000, report) ==
           AppleTrackpadPrecisionSuccess);
    assert(report[49] == 1U &&
           AppleTrackpadPrecisionTakeTapRelease(&state) == 1 &&
           AppleTrackpadPrecisionTakeTapRelease(&state) == 0);

    length = MakeMtpReport(apple, 0, one, 1, 0);
    assert(AppleTrackpadPrecisionTranslateMtp(
               &state, apple, length, 3000, report) ==
           AppleTrackpadPrecisionSuccess);
    length = MakeMtpReport(apple, 0, moved, 1, 0);
    assert(AppleTrackpadPrecisionTranslateMtp(
               &state, apple, length, 3100, report) ==
           AppleTrackpadPrecisionSuccess);
    length = MakeMtpReport(apple, 0, NULL, 0, 0);
    assert(AppleTrackpadPrecisionTranslateMtp(
               &state, apple, length, 3200, report) ==
           AppleTrackpadPrecisionSuccess);
    assert(report[49] == 0U &&
           AppleTrackpadPrecisionTakeTapRelease(&state) == 0);

    length = MakeMtpReport(apple, 0, two, 2, 0);
    assert(AppleTrackpadPrecisionTranslateMtp(
               &state, apple, length, 4000, report) ==
           AppleTrackpadPrecisionSuccess);
    length = MakeMtpReport(apple, 0, NULL, 0, 0);
    assert(AppleTrackpadPrecisionTranslateMtp(
               &state, apple, length, 4100, report) ==
           AppleTrackpadPrecisionSuccess);
    assert(report[49] == 0U &&
           AppleTrackpadPrecisionTakeTapRelease(&state) == 0);

    AppleTrackpadPrecisionConfigureTap(&state, 1, 2200, 250, 1);
    length = MakeMtpReport(apple, 0, one, 1, 0);
    assert(AppleTrackpadPrecisionTranslateMtp(
               &state, apple, length, 5000, report) ==
           AppleTrackpadPrecisionSuccess);
    length = MakeMtpReport(apple, 0, NULL, 0, 0);
    assert(AppleTrackpadPrecisionTranslateMtp(
               &state, apple, length, 5100, report) ==
           AppleTrackpadPrecisionSuccess);
    assert(report[49] == 0U &&
           AppleTrackpadPrecisionTakeTapRelease(&state) == 0);
}

static void
TestExtremeCoordinateTracking(void)
{
    APPLE_TRACKPAD_PRECISION_STATE state;
    uint8_t apple[46U + 30U];
    uint8_t report[APPLE_TRACKPAD_PRECISION_REPORT_LENGTH];
    const int16_t minimum[] = { INT16_MIN, INT16_MIN };
    const int16_t maximum[] = { INT16_MAX, INT16_MAX };
    size_t length;

    AppleTrackpadPrecisionReset(&state);
    length = MakeReport(apple, minimum, 1, 0);
    assert(AppleTrackpadPrecisionTranslate(
               &state, apple, length, 1, report) ==
           AppleTrackpadPrecisionSuccess);
    length = MakeReport(apple, maximum, 1, 0);
    assert(AppleTrackpadPrecisionTranslate(
               &state, apple, length, 2, report) ==
           AppleTrackpadPrecisionSuccess);
    assert(report[48] == 1U && Read32(report + 2) == 0U);
}

static void
TestMinimumCostContactAssignment(void)
{
    APPLE_TRACKPAD_PRECISION_STATE state;
    uint8_t apple[46U + 2U * 30U];
    uint8_t report[APPLE_TRACKPAD_PRECISION_REPORT_LENGTH];
    const int16_t initial[] = { 0, 0, 10, 0 };
    const int16_t next[] = { -100, 0, 6, 0 };
    size_t length;

    AppleTrackpadPrecisionReset(&state);
    length = MakeReport(apple, initial, 2, 0);
    assert(AppleTrackpadPrecisionTranslate(
               &state, apple, length, 1, report) ==
           AppleTrackpadPrecisionSuccess);
    assert(state.Slots[0].RawX == 0 && state.Slots[1].RawX == 10);

    /*
     * A greedy slot-0-first matcher chooses 6 for slot 0 and strands -100
     * on slot 1.  The global minimum preserves the lower-total-motion
     * assignment: slot 0 -> -100 and slot 1 -> 6.
     */
    length = MakeReport(apple, next, 2, 0);
    assert(AppleTrackpadPrecisionTranslate(
               &state, apple, length, 2, report) ==
           AppleTrackpadPrecisionSuccess);
    assert(state.Slots[0].RawX == -100 && state.Slots[1].RawX == 6);
    assert(Read32(report + 2) == 0U && Read32(report + 11) == 1U);
}

static void
TestDimensions(void)
{
    APPLE_TRACKPAD_PRECISION_STATE state;
    uint8_t dimensions[17] = { APPLE_TRACKPAD_SENSOR_DIMENSIONS_REPORT_ID };
    uint8_t descriptor[APPLE_TRACKPAD_PRECISION_DESCRIPTOR_MAX_LENGTH];
    size_t descriptorLength = 0;
    size_t index;
    size_t patchedX = 0;
    size_t patchedY = 0;

    Write32(dimensions, 1, 15000);
    Write32(dimensions, 5, 9000);
    Write16(dimensions, 9, -7000);
    Write16(dimensions, 11, -500);
    Write16(dimensions, 13, 7000);
    Write16(dimensions, 15, 8000);
    AppleTrackpadPrecisionReset(&state);
    assert(AppleTrackpadPrecisionSetDimensions(
               &state, dimensions, sizeof(dimensions)) ==
           AppleTrackpadPrecisionSuccess);
    assert(state.WidthHundredthsMm == 15000 &&
           state.HeightHundredthsMm == 9000 && state.RawMinX == -7000 &&
           state.RawMaxY == 8000);
    assert(AppleTrackpadPrecisionBuildDescriptor(
               &state, descriptor, sizeof(descriptor), &descriptorLength) ==
           AppleTrackpadPrecisionSuccess);
    assert(descriptorLength == AppleTrackpadPrecisionDescriptorLength);
    for (index = 0; index + 6U < descriptorLength; index++) {
        if (descriptor[index] == 0x09 && descriptor[index + 1] == 0x30 &&
            descriptor[index + 2] == 0x35 && descriptor[index + 4] == 0x46) {
            assert(Read16(descriptor + index + 5) == 591);
            patchedX++;
        } else if (descriptor[index] == 0x09 &&
                   descriptor[index + 1] == 0x31 &&
                   descriptor[index + 2] == 0x46) {
            assert(Read16(descriptor + index + 3) == 354);
            patchedY++;
        }
    }
    assert(patchedX == APPLE_TRACKPAD_PRECISION_MAX_CONTACTS);
    assert(patchedY == APPLE_TRACKPAD_PRECISION_MAX_CONTACTS);

    descriptorLength = 99U;
    assert(AppleTrackpadPrecisionBuildDescriptor(
               &state, descriptor, 1U, &descriptorLength) ==
           AppleTrackpadPrecisionBufferTooSmall);
    assert(descriptorLength == 0U);

    /* A corrupt device response must preserve the usable fallback geometry. */
    AppleTrackpadPrecisionReset(&state);
    Write32(dimensions, 1, UINT32_MAX);
    assert(AppleTrackpadPrecisionSetDimensions(
               &state, dimensions, sizeof(dimensions)) ==
           AppleTrackpadPrecisionInvalidReport);
    assert(state.WidthHundredthsMm == 13000U &&
           state.HeightHundredthsMm == 8100U &&
           state.RawMinX == -5900 && state.RawMaxY == 7400);

    /* J316s (PID 0x0343) product defaults prevent fallback to M1 Air bounds. */
    AppleTrackpadPrecisionReset(&state);
    AppleTrackpadPrecisionApplyProductDefaults(&state, 0x0343U);
    assert(state.WidthHundredthsMm == 15780U &&
           state.HeightHundredthsMm == 9780U &&
           state.RawMinX == -7456 && state.RawMaxX == 7976 &&
           state.RawMinY == -163 && state.RawMaxY == 9283);
    assert(AppleTrackpadPrecisionBuildDescriptor(
               &state, descriptor, sizeof(descriptor), &descriptorLength) ==
           AppleTrackpadPrecisionSuccess);
    patchedX = 0;
    patchedY = 0;
    for (index = 0; index + 6U < descriptorLength; index++) {
        if (descriptor[index] == 0x09 && descriptor[index + 1] == 0x30 &&
            descriptor[index + 2] == 0x35 && descriptor[index + 3] == 0x00 &&
            descriptor[index + 4] == 0x46) {
            assert(Read16(descriptor + index + 5) == 621);
            patchedX++;
        } else if (descriptor[index] == 0x09 &&
                   descriptor[index + 1] == 0x31 &&
                   descriptor[index + 2] == 0x46) {
            assert(Read16(descriptor + index + 3) == 385);
            patchedY++;
        }
    }
    assert(patchedX == APPLE_TRACKPAD_PRECISION_MAX_CONTACTS);
    assert(patchedY == APPLE_TRACKPAD_PRECISION_MAX_CONTACTS);
}

static void
TestDescriptorInputLayouts(void)
{
    APPLE_TRACKPAD_PRECISION_STATE state;
    APPLE_HID_INPUT_LAYOUT layout;
    uint8_t descriptor[APPLE_TRACKPAD_PRECISION_DESCRIPTOR_MAX_LENGTH];
    size_t descriptorLength = 0;

    AppleTrackpadPrecisionReset(&state);
    assert(AppleTrackpadPrecisionBuildDescriptor(
               &state, descriptor, sizeof(descriptor), &descriptorLength) ==
           AppleTrackpadPrecisionSuccess);
    assert(AppleHidBuildInputLayout(
               descriptor, descriptorLength, &layout) ==
           AppleHidReportSuccess);
    assert(layout.UsesReportIds == 1);
    assert(layout.ReportSeen[APPLE_TRACKPAD_PRECISION_REPORT_ID] == 1U);
    assert(layout.ReportBits[APPLE_TRACKPAD_PRECISION_REPORT_ID] == 392U);
    assert(layout.ReportSeen[6] == 0U);
}

static void
TestValidation(void)
{
    APPLE_TRACKPAD_PRECISION_STATE state;
    uint8_t apple[46] = { 0 };
    uint8_t report[APPLE_TRACKPAD_PRECISION_REPORT_LENGTH];

    AppleTrackpadPrecisionReset(&state);
    assert(AppleTrackpadPrecisionTranslate(&state, apple, sizeof(apple), 0,
                                           report) ==
           AppleTrackpadPrecisionInvalidReport);
    apple[0] = 2;
    apple[30] = 1;
    assert(AppleTrackpadPrecisionTranslate(&state, apple, sizeof(apple), 0,
                                           report) ==
           AppleTrackpadPrecisionInvalidReport);
}

typedef struct _MTP_TEST_FINGER {
    uint8_t PathId;
    uint8_t TouchState;
    uint8_t ContactClass;
    int16_t X;
    int16_t Y;
    int16_t ToolMajor;
    int16_t ToolMinor;
    int16_t TouchMajor;
    int16_t TouchMinor;
} MTP_TEST_FINGER;

static size_t
MakeRichMtpReport(uint8_t *Report, const MTP_TEST_FINGER *Fingers,
                  size_t Count, uint8_t Buttons)
{
    size_t length = 1U + 38U + Count * 30U;
    size_t index;

    memset(Report, 0, length);
    Report[0] = 0x75U;
    Report[1U + 22U] = (uint8_t)Count;
    Report[1U + 23U] = Buttons;
    for (index = 0U; index < Count; index++) {
        size_t finger = 1U + 38U + index * 30U;
        uint16_t unknown1 = (uint16_t)((uint16_t)Fingers[index].PathId |
                            ((uint16_t)Fingers[index].TouchState << 8));
        uint16_t unknown2 = (uint16_t)Fingers[index].ContactClass;

        Write16(Report, finger + 0U, (int16_t)unknown1);
        Write16(Report, finger + 2U, (int16_t)unknown2);
        Write16(Report, finger + 4U, Fingers[index].X);
        Write16(Report, finger + 6U, Fingers[index].Y);
        Write16(Report, finger + 12U, Fingers[index].ToolMajor);
        Write16(Report, finger + 14U, Fingers[index].ToolMinor);
        Write16(Report, finger + 18U, Fingers[index].TouchMajor);
        Write16(Report, finger + 20U, Fingers[index].TouchMinor);
    }
    return length;
}

static void
TestMtpPalmClassDebounceAndReuse(void)
{
    APPLE_TRACKPAD_PRECISION_STATE state;
    uint8_t apple[1U + 38U + 5U * 30U];
    uint8_t report[APPLE_TRACKPAD_PRECISION_REPORT_LENGTH];
    MTP_TEST_FINGER f;
    size_t length;

    AppleTrackpadPrecisionReset(&state);
    AppleTrackpadPrecisionConfigureTap(&state, 1, 2200, 250, 0);

    /* Single-frame hand-class flicker on a finger stays confident (0x03). */
    f = (MTP_TEST_FINGER){ 5, 3, 7, 0, 3000, 850, 700, 500, 450 };
    length = MakeRichMtpReport(apple, &f, 1, 0);
    assert(AppleTrackpadPrecisionTranslateMtpAtTime(
               &state, apple, length, 100, 1000, report) ==
           AppleTrackpadPrecisionSuccess);
    assert(report[48] == 1U && report[1] == 0x03U);

    f.TouchState = 4;
    f.ContactClass = 2;
    length = MakeRichMtpReport(apple, &f, 1, 0);
    assert(AppleTrackpadPrecisionTranslateMtpAtTime(
               &state, apple, length, 180, 1008, report) ==
           AppleTrackpadPrecisionSuccess);
    assert(report[48] == 1U && report[1] == 0x03U);

    /* Class 10 (J815 corner finger) is not a hand class even across frames. */
    f.ContactClass = 10;
    length = MakeRichMtpReport(apple, &f, 1, 0);
    assert(AppleTrackpadPrecisionTranslateMtpAtTime(
               &state, apple, length, 260, 1016, report) ==
           AppleTrackpadPrecisionSuccess);
    assert(AppleTrackpadPrecisionTranslateMtpAtTime(
               &state, apple, length, 340, 1024, report) ==
           AppleTrackpadPrecisionSuccess);
    assert(report[48] == 1U && report[1] == 0x03U);

    /* Lift path 5 cleanly (short stationary confident touch triggers tap). */
    f.TouchState = 7;
    f.TouchMajor = 0;
    length = MakeRichMtpReport(apple, &f, 1, 0);
    assert(AppleTrackpadPrecisionTranslateMtpAtTime(
               &state, apple, length, 420, 1032, report) ==
           AppleTrackpadPrecisionSuccess);
    assert(report[48] == 1U && report[1] == 0x01U && report[49] == 1U &&
           AppleTrackpadPrecisionTakeTapRelease(&state) == 1);

    /* Two consecutive hand-class frames cancel via Confidence 1 -> 0 (0x02),
     * stay latched even if class drops back to 2, and never synthesize tap. */
    f = (MTP_TEST_FINGER){ 5, 3, 7, 100, 3000, 950, 800, 600, 500 };
    length = MakeRichMtpReport(apple, &f, 1, 0);
    assert(AppleTrackpadPrecisionTranslateMtpAtTime(
               &state, apple, length, 1000, 2000, report) ==
           AppleTrackpadPrecisionSuccess);
    assert(report[1] == 0x03U);

    f.TouchState = 4;
    length = MakeRichMtpReport(apple, &f, 1, 0);
    assert(AppleTrackpadPrecisionTranslateMtpAtTime(
               &state, apple, length, 1080, 2008, report) ==
           AppleTrackpadPrecisionSuccess);
    assert(report[48] == 1U && report[1] == 0x02U);
    assert(state.PalmClassRejections == 1U);

    f.ContactClass = 2;
    length = MakeRichMtpReport(apple, &f, 1, 0);
    assert(AppleTrackpadPrecisionTranslateMtpAtTime(
               &state, apple, length, 1160, 2016, report) ==
           AppleTrackpadPrecisionSuccess);
    assert(report[1] == 0x02U);

    /* OUT_OF_RANGE lifts palm without triggering a tap, and clears path 5. */
    f.TouchState = 7;
    f.TouchMajor = 0;
    length = MakeRichMtpReport(apple, &f, 1, 0);
    assert(AppleTrackpadPrecisionTranslateMtpAtTime(
               &state, apple, length, 1240, 2024, report) ==
           AppleTrackpadPrecisionSuccess);
    assert(report[1] == 0x00U && report[49] == 0U &&
           AppleTrackpadPrecisionTakeTapRelease(&state) == 0);

    /* Next-frame reuse of path ID 5 starts clean as a confident finger. */
    f = (MTP_TEST_FINGER){ 5, 3, 2, 100, 3000, 700, 600, 450, 400 };
    length = MakeRichMtpReport(apple, &f, 1, 0);
    assert(AppleTrackpadPrecisionTranslateMtpAtTime(
               &state, apple, length, 1320, 2032, report) ==
           AppleTrackpadPrecisionSuccess);
    assert(report[48] == 1U && report[1] == 0x03U);
}

static void
TestMtpPalmAreaHoverAndSignedNegative(void)
{
    APPLE_TRACKPAD_PRECISION_STATE state;
    uint8_t apple[1U + 38U + 2U * 30U];
    uint8_t report[APPLE_TRACKPAD_PRECISION_REPORT_LENGTH];
    MTP_TEST_FINGER f;
    size_t length;

    AppleTrackpadPrecisionReset(&state);

    /* Hovering thumb (state=1 START) with tool_major=2428 must stay off
     * surface and must NOT latch palm for its subsequent touching frames. */
    f = (MTP_TEST_FINGER){ 6, 1, 1, 0, 2000, 2428, 1200, 750, 600 };
    length = MakeRichMtpReport(apple, &f, 1, 0);
    assert(AppleTrackpadPrecisionTranslateMtpAtTime(
               &state, apple, length, 100, 1000, report) ==
           AppleTrackpadPrecisionSuccess);
    assert(report[48] == 0U);

    f.TouchState = 3;
    f.ToolMajor = 1800;
    f.TouchMajor = 700;
    length = MakeRichMtpReport(apple, &f, 1, 0);
    assert(AppleTrackpadPrecisionTranslateMtpAtTime(
               &state, apple, length, 180, 1008, report) ==
           AppleTrackpadPrecisionSuccess);
    assert(report[48] == 1U && report[1] == 0x03U);

    /* Negative signed tool_major (-20) must never wrap to unsigned > 2200. */
    f.TouchState = 4;
    f.ToolMajor = -20;
    length = MakeRichMtpReport(apple, &f, 1, 0);
    assert(AppleTrackpadPrecisionTranslateMtpAtTime(
               &state, apple, length, 260, 1016, report) ==
           AppleTrackpadPrecisionSuccess);
    assert(report[48] == 1U && report[1] == 0x03U);

    /* Negative touch_major is off-surface and lifts cleanly with Confidence=1. */
    f.TouchMajor = -5;
    length = MakeRichMtpReport(apple, &f, 1, 0);
    assert(AppleTrackpadPrecisionTranslateMtpAtTime(
               &state, apple, length, 340, 1024, report) ==
           AppleTrackpadPrecisionSuccess);
    assert(report[48] == 1U && report[1] == 0x01U);

    /* Unclassed broad resting palm (tool_major > 2200) on surface latches
     * immediately on frame 1 with Confidence=0, TipSwitch=1 (0x02). */
    f = (MTP_TEST_FINGER){ 8, 3, 2, 0, 2000, 2400, 1500, 700, 600 };
    length = MakeRichMtpReport(apple, &f, 1, 0);
    assert(AppleTrackpadPrecisionTranslateMtpAtTime(
               &state, apple, length, 420, 1032, report) ==
           AppleTrackpadPrecisionSuccess);
    assert(report[48] == 1U && report[1] == 0x02U);
    assert(state.PalmAreaRejections == 1U);

    /* Large touch_major (> 1000) on surface also latches immediately. */
    f = (MTP_TEST_FINGER){ 9, 3, 2, 500, 2000, 1500, 1200, 1200, 900 };
    length = MakeRichMtpReport(apple, &f, 1, 0);
    assert(AppleTrackpadPrecisionTranslateMtpAtTime(
               &state, apple, length, 500, 1040, report) ==
           AppleTrackpadPrecisionSuccess);
    assert(report[10] == 0x02U);
    assert(state.PalmAreaRejections == 2U);
}

static void
TestMtpPalmTypingDwtAndWraparound(void)
{
    APPLE_TRACKPAD_PRECISION_STATE state;
    uint8_t apple[1U + 38U + 3U * 30U];
    uint8_t report[APPLE_TRACKPAD_PRECISION_REPORT_LENGTH];
    MTP_TEST_FINGER fingers[2];
    size_t length;

    AppleTrackpadPrecisionReset(&state);
    AppleTrackpadPrecisionConfigureTap(&state, 1, 2200, 250, 0);

    /* Center finger + left-edge resting contact arrive before typing. */
    fingers[0] = (MTP_TEST_FINGER){ 1, 3, 2, 0, 3000, 700, 600, 450, 400 };
    fingers[1] = (MTP_TEST_FINGER){ 2, 3, 2, -5600, 3000, 700, 600, 450, 400 };
    length = MakeRichMtpReport(apple, fingers, 2, 0);
    assert(AppleTrackpadPrecisionTranslateMtpAtTime(
               &state, apple, length, 100, 1000, report) ==
           AppleTrackpadPrecisionSuccess);
    assert(report[1] == 0x03U && report[10] == 0x03U);

    /* Typing starts at t=1100 ms: center finger stays confident (0x03),
     * edge resting contact cancels to palm (0x02). */
    AppleTrackpadPrecisionNotifyKeyActivity(&state, 1100);
    fingers[0].TouchState = 4;
    fingers[1].TouchState = 4;
    length = MakeRichMtpReport(apple, fingers, 2, 0);
    assert(AppleTrackpadPrecisionTranslateMtpAtTime(
               &state, apple, length, 1100, 1150, report) ==
           AppleTrackpadPrecisionSuccess);
    assert(report[1] == 0x03U && report[10] == 0x02U);

    /* Lift both, then land a brand-new contact during DWT window (t=1250 ms):
     * immediately rejected (0x02) and stays rejected past t=1500 ms. */
    length = MakeRichMtpReport(apple, NULL, 0, 0);
    assert(AppleTrackpadPrecisionTranslateMtpAtTime(
               &state, apple, length, 1200, 1200, report) ==
           AppleTrackpadPrecisionSuccess);
    fingers[0] = (MTP_TEST_FINGER){ 3, 3, 2, 0, 3000, 700, 600, 450, 400 };
    length = MakeRichMtpReport(apple, fingers, 1, 0);
    assert(AppleTrackpadPrecisionTranslateMtpAtTime(
               &state, apple, length, 1700, 1250, report) ==
           AppleTrackpadPrecisionSuccess);
    assert(report[1] == 0x02U);
    fingers[0].TouchState = 4;
    length = MakeRichMtpReport(apple, fingers, 1, 0);
    assert(AppleTrackpadPrecisionTranslateMtpAtTime(
               &state, apple, length, 4200, 1500, report) ==
           AppleTrackpadPrecisionSuccess);
    assert(report[1] == 0x02U);

    /* Lift path 3 without tap; 6.6 s later 16-bit ScanTime wraps around to
     * near 1100, but 64-bit NowMs=7700 ms must NOT falsely trigger DWT! */
    length = MakeRichMtpReport(apple, NULL, 0, 0);
    assert(AppleTrackpadPrecisionTranslateMtpAtTime(
               &state, apple, length, 4300, 1510, report) ==
           AppleTrackpadPrecisionSuccess);
    assert(report[49] == 0U && AppleTrackpadPrecisionTakeTapRelease(&state) == 0);

    fingers[0] = (MTP_TEST_FINGER){ 4, 3, 2, 0, 3000, 700, 600, 450, 400 };
    length = MakeRichMtpReport(apple, fingers, 1, 0);
    assert(AppleTrackpadPrecisionTranslateMtpAtTime(
               &state, apple, length, 1150, 7700, report) ==
           AppleTrackpadPrecisionSuccess);
    assert(report[1] == 0x03U);
}

static void
TestMtpPalmClickSuppressionAndSlotPriority(void)
{
    APPLE_TRACKPAD_PRECISION_STATE state;
    uint8_t apple[1U + 38U + 6U * 30U];
    uint8_t report[APPLE_TRACKPAD_PRECISION_REPORT_LENGTH];
    MTP_TEST_FINGER fingers[6];
    size_t length;
    size_t i;
    int confidentFound = 0;

    AppleTrackpadPrecisionReset(&state);

    /* Heavy resting palm clicking alone -> physical Button 1 suppressed. */
    fingers[0] = (MTP_TEST_FINGER){ 10, 4, 2, -4000, 2000, 2600, 1600, 1200, 900 };
    length = MakeRichMtpReport(apple, fingers, 1, 1);
    assert(AppleTrackpadPrecisionTranslateMtpAtTime(
               &state, apple, length, 100, 1000, report) ==
           AppleTrackpadPrecisionSuccess);
    assert(report[1] == 0x02U && report[49] == 0U &&
           state.PalmClicksSuppressed == 1U);

    /* Deliberate finger lands alongside resting palm -> click passes! */
    fingers[1] = (MTP_TEST_FINGER){ 11, 3, 2, 500, 3000, 700, 600, 450, 400 };
    length = MakeRichMtpReport(apple, fingers, 2, 1);
    assert(AppleTrackpadPrecisionTranslateMtpAtTime(
               &state, apple, length, 180, 1008, report) ==
           AppleTrackpadPrecisionSuccess);
    assert(report[1] == 0x02U && report[10] == 0x03U && report[49] == 1U);

    /* Finger lifts while physical click stays held -> drag does not drop
     * early, and releases cleanly once hardware button returns to 0. */
    length = MakeRichMtpReport(apple, fingers, 1, 1);
    assert(AppleTrackpadPrecisionTranslateMtpAtTime(
               &state, apple, length, 260, 1016, report) ==
           AppleTrackpadPrecisionSuccess);
    assert(report[49] == 1U);
    length = MakeRichMtpReport(apple, fingers, 1, 0);
    assert(AppleTrackpadPrecisionTranslateMtpAtTime(
               &state, apple, length, 340, 1024, report) ==
           AppleTrackpadPrecisionSuccess);
    assert(report[49] == 0U);

    /* ResetPalmState (D0 exit / sleep) clears slots, palms, and DWT state. */
    AppleTrackpadPrecisionNotifyKeyActivity(&state, 2000);
    AppleTrackpadPrecisionResetPalmState(&state);
    assert(state.HasKeyActivity == 0U);

    /* 4 simultaneous brand-new palms + 2 confident fingers: confident fingers
     * MUST never be starved out of the 5 PTP slots. */
    for (i = 0U; i < 4U; i++) {
        fingers[i] = (MTP_TEST_FINGER){
            (uint8_t)(20U + i), 3, 2, (int16_t)(-5000 + (int16_t)(i * 1000)),
            1000, 2600, 1600, 1300, 1000
        };
    }
    fingers[4] = (MTP_TEST_FINGER){ 30, 3, 2, 0, 4000, 700, 600, 450, 400 };
    fingers[5] = (MTP_TEST_FINGER){ 31, 3, 2, 1200, 4000, 700, 600, 450, 400 };
    length = MakeRichMtpReport(apple, fingers, 6, 0);
    assert(AppleTrackpadPrecisionTranslateMtpAtTime(
               &state, apple, length, 500, 5000, report) ==
           AppleTrackpadPrecisionSuccess);
    for (i = 0U; i < APPLE_TRACKPAD_PRECISION_MAX_CONTACTS; i++) {
        if (report[1U + i * APPLE_TRACKPAD_PRECISION_CONTACT_LENGTH] == 0x03U)
            confidentFound++;
    }
    assert(confidentFound == 2);
}

static void
TestHapticDescriptorAndFeatures(void)
{
    APPLE_TRACKPAD_PRECISION_STATE state;
    APPLE_HID_INPUT_LAYOUT layout;
    uint8_t descriptor[APPLE_TRACKPAD_PRECISION_DESCRIPTOR_MAX_LENGTH];
    uint8_t report[257];
    uint8_t apple[1U + 38U + 2U * 30U];
    uint8_t ptp[APPLE_TRACKPAD_PRECISION_REPORT_LENGTH];
    MTP_TEST_FINGER fingers[2];
    size_t length = 0U;

    /* Default Reset keeps haptics disabled (Pad Type 0, legacy descriptor). */
    AppleTrackpadPrecisionReset(&state);
    assert(AppleTrackpadPrecisionGetFeature(
               &state, APPLE_TRACKPAD_PRECISION_CAPS_REPORT_ID,
               report, sizeof(report), &length) ==
           AppleTrackpadPrecisionSuccess);
    assert(length == 3U && report[1] == 5U && report[2] == 0U);
    assert(AppleTrackpadPrecisionGetFeature(
               &state, APPLE_TRACKPAD_HAPTIC_INTENSITY_REPORT_ID,
               report, sizeof(report), &length) ==
           AppleTrackpadPrecisionUnsupportedReport);

    /* Enable Windows 11 Haptic Touchpad mode (Pad Type 1 + 0x06/0x41/0x42/0x43). */
    AppleTrackpadPrecisionConfigureHaptics(&state, 1, 50U, 2U);
    assert(AppleTrackpadPrecisionBuildDescriptor(
               &state, descriptor, sizeof(descriptor), &length) ==
           AppleTrackpadPrecisionSuccess);
    assert(length > AppleTrackpadPrecisionDescriptorLength &&
           length <= APPLE_TRACKPAD_PRECISION_DESCRIPTOR_MAX_LENGTH);
    assert(AppleHidBuildInputLayout(descriptor, length, &layout) ==
           AppleHidReportSuccess);
    assert(layout.UsesReportIds == 1);
    assert(layout.ReportSeen[APPLE_TRACKPAD_PRECISION_REPORT_ID] == 1U);
    assert(layout.ReportBits[APPLE_TRACKPAD_PRECISION_REPORT_ID] == 392U);
    assert(layout.ReportSeen[APPLE_TRACKPAD_PRECISION_THRESHOLD_REPORT_ID] == 0U);

    assert(AppleTrackpadPrecisionGetFeature(
               &state, APPLE_TRACKPAD_PRECISION_CAPS_REPORT_ID,
               report, sizeof(report), &length) ==
           AppleTrackpadPrecisionSuccess);
    assert(length == 3U && report[1] == 5U && report[2] == 1U);

    /* Button Press Threshold (0x06): valid 1..3, reject 0 and 4. */
    assert(AppleTrackpadPrecisionGetFeature(
               &state, APPLE_TRACKPAD_PRECISION_THRESHOLD_REPORT_ID,
               report, sizeof(report), &length) ==
           AppleTrackpadPrecisionSuccess);
    assert(length == 2U && report[0] == 6U && report[1] == 2U);
    report[0] = APPLE_TRACKPAD_PRECISION_THRESHOLD_REPORT_ID;
    report[1] = 3U;
    assert(AppleTrackpadPrecisionSetFeature(&state, report[0], report, 2U) ==
           AppleTrackpadPrecisionSuccess);
    assert(state.HapticClickLevel == 3U &&
           AppleTrackpadPrecisionTakeHapticsDirty(&state) == 1 &&
           AppleTrackpadPrecisionTakeHapticsDirty(&state) == 0);
    report[1] = 0U;
    assert(AppleTrackpadPrecisionSetFeature(&state, report[0], report, 2U) ==
           AppleTrackpadPrecisionInvalidReport);
    report[1] = 4U;
    assert(AppleTrackpadPrecisionSetFeature(&state, report[0], report, 2U) ==
           AppleTrackpadPrecisionInvalidReport);

    /* Haptic Intensity (0x41): valid 0..100, reject 101. */
    assert(AppleTrackpadPrecisionGetFeature(
               &state, APPLE_TRACKPAD_HAPTIC_INTENSITY_REPORT_ID,
               report, sizeof(report), &length) ==
           AppleTrackpadPrecisionSuccess);
    assert(length == 2U && report[0] == 0x41U && report[1] == 50U);
    report[0] = APPLE_TRACKPAD_HAPTIC_INTENSITY_REPORT_ID;
    report[1] = 80U;
    assert(AppleTrackpadPrecisionSetFeature(&state, report[0], report, 2U) ==
           AppleTrackpadPrecisionSuccess);
    assert(state.HapticIntensity == 80U &&
           AppleTrackpadPrecisionTakeHapticsDirty(&state) == 1);
    report[1] = 101U;
    assert(AppleTrackpadPrecisionSetFeature(&state, report[0], report, 2U) ==
           AppleTrackpadPrecisionInvalidReport);

    /* Waveform + Duration list (0x42): 16 bytes (1 ID + 5*u16 + 5*u8). */
    assert(AppleTrackpadPrecisionGetFeature(
               &state, APPLE_TRACKPAD_HAPTIC_WAVEFORMS_REPORT_ID,
               report, sizeof(report), &length) ==
           AppleTrackpadPrecisionSuccess);
    assert(length == 16U && report[0] == 0x42U &&
           Read16(report + 1U) == 0x1003U &&
           Read16(report + 7U) == 0x1006U &&
           Read16(report + 9U) == 0x1007U &&
           report[11] == 20U && report[15] == 20U);

    /* Confident pressure snapshot excludes resting palms & clamps negatives. */
    fingers[0] = (MTP_TEST_FINGER){ 1, 4, 2, 0, 3000, 700, 600, 450, 400 };
    fingers[1] = (MTP_TEST_FINGER){ 2, 4, 2, -4500, 2000, 2600, 1500, 1200, 900 };
    length = MakeRichMtpReport(apple, fingers, 2, 0);
    Write16(apple, 1U + 38U + 26U, 145);
    Write16(apple, 1U + 38U + 30U + 26U, 400);
    assert(AppleTrackpadPrecisionTranslateMtpAtTime(
               &state, apple, length, 100, 1000, ptp) ==
           AppleTrackpadPrecisionSuccess);
    assert(state.LastConfidentCount == 1U &&
           state.LastConfidentPressure[0] == 145U);
    Write16(apple, 1U + 38U + 26U, -30);
    assert(AppleTrackpadPrecisionTranslateMtpAtTime(
               &state, apple, length, 180, 1008, ptp) ==
           AppleTrackpadPrecisionSuccess);
    assert(state.LastConfidentCount == 1U &&
           state.LastConfidentPressure[0] == 0U);
}

static void
TestResetContactsPreservesCalibration(void)
{
    APPLE_TRACKPAD_PRECISION_STATE state;
    uint8_t apple[46U + 5U * 30U];
    uint8_t report[APPLE_TRACKPAD_PRECISION_REPORT_LENGTH];
    const int16_t edgeTouch[] = { 7900, 9100 };
    size_t length;

    AppleTrackpadPrecisionReset(&state);
    AppleTrackpadPrecisionApplyProductDefaults(&state, 0x0343U);
    state.InputMode = 3U;
    length = MakeReport(apple, edgeTouch, 1, 1);
    assert(AppleTrackpadPrecisionTranslate(&state, apple, length, 100,
                                           report) ==
           AppleTrackpadPrecisionSuccess);
    assert(state.Slots[0].Active == 1);

    /* Trackpad 0x60 reset must clear transient contacts without reverting
     * calibrated J316s dimensions (157.80 x 97.80 mm) or Precision InputMode. */
    AppleTrackpadPrecisionResetContacts(&state);
    assert(state.Slots[0].Active == 0);
    assert(state.InputMode == 3U);
    assert(state.WidthHundredthsMm == 15780U);
    assert(state.HeightHundredthsMm == 9780U);
    assert(state.RawMinX == -7456 && state.RawMaxX == 7976);
    assert(state.RawMinY == -163 && state.RawMaxY == 9283);
    assert(state.SurfaceEnabled == 1U && state.ButtonEnabled == 1U);
}

static void
TestWindowsPtpTapLiftConfidenceAndPacking(void)
{
    APPLE_TRACKPAD_PRECISION_STATE state;
    uint8_t apple[46U + 5U * 30U];
    uint8_t report[APPLE_TRACKPAD_PRECISION_REPORT_LENGTH];
    const int16_t twoFingers[] = { -2000, 3000, 2000, 3000 };
    const int16_t secondOnly[] = { 2000, 3000 };
    const int16_t fourFingers[] = {
        -3000, 3000, -1000, 3500, 1000, 3500, 3000, 3000
    };
    const int16_t lastTwo[] = { 1000, 3500, 3000, 3000 };
    size_t length;

    /* 2-finger staggered tap: slot 0 lifts first, then slot 1 lifts.
     * Slot 1's lift-off MUST pack into contact[0] (offset 1) with Contact
     * Count=1, ID=1, and Confidence=1|TipSwitch=0 (0x01). */
    AppleTrackpadPrecisionReset(&state);
    length = MakeReport(apple, twoFingers, 2, 0);
    assert(AppleTrackpadPrecisionTranslate(&state, apple, length, 100,
                                           report) ==
           AppleTrackpadPrecisionSuccess);
    assert(report[48] == 2U);
    assert(report[1] == 0x03U && Read32(report + 2) == 0U);
    assert(report[10] == 0x03U && Read32(report + 11) == 1U);

    /* Finger 0 lifts while finger 1 remains down. */
    length = MakeReport(apple, secondOnly, 1, 0);
    assert(AppleTrackpadPrecisionTranslate(&state, apple, length, 180,
                                           report) ==
           AppleTrackpadPrecisionSuccess);
    assert(report[48] == 2U);
    assert(report[1] == 0x01U && Read32(report + 2) == 0U);
    assert(report[10] == 0x03U && Read32(report + 11) == 1U);

    /* Finger 1 lifts: must be packed at contact[0] (offset 1), NOT offset 10! */
    length = MakeReport(apple, NULL, 0, 0);
    assert(AppleTrackpadPrecisionTranslate(&state, apple, length, 240,
                                           report) ==
           AppleTrackpadPrecisionSuccess);
    assert(report[48] == 1U);
    assert(report[1] == 0x01U && Read32(report + 2) == 1U);
    assert(report[10] == 0x00U);

    /* 4-finger staggered tap: slots 0 & 1 lift first, then slots 2 & 3 lift
     * packed into contact[0] and contact[1] with IDs 2 & 3 and status 0x01. */
    length = MakeReport(apple, fourFingers, 4, 0);
    assert(AppleTrackpadPrecisionTranslate(&state, apple, length, 500,
                                           report) ==
           AppleTrackpadPrecisionSuccess);
    assert(report[48] == 4U);

    length = MakeReport(apple, lastTwo, 2, 0);
    assert(AppleTrackpadPrecisionTranslate(&state, apple, length, 580,
                                           report) ==
           AppleTrackpadPrecisionSuccess);
    assert(report[48] == 4U);
    assert(report[1] == 0x01U && Read32(report + 2) == 0U);
    assert(report[10] == 0x01U && Read32(report + 11) == 1U);
    assert(report[19] == 0x03U && Read32(report + 20) == 2U);
    assert(report[28] == 0x03U && Read32(report + 29) == 3U);

    length = MakeReport(apple, NULL, 0, 0);
    assert(AppleTrackpadPrecisionTranslate(&state, apple, length, 640,
                                           report) ==
           AppleTrackpadPrecisionSuccess);
    assert(report[48] == 2U);
    assert(report[1] == 0x01U && Read32(report + 2) == 2U);
    assert(report[10] == 0x01U && Read32(report + 11) == 3U);
    assert(report[19] == 0x00U && report[28] == 0x00U);
}

int
main(void)
{
    TestContactsAndRelease();
    TestFeatures();
    TestMtpFraming();
    TestTapToClickFallback();
    TestExtremeCoordinateTracking();
    TestMinimumCostContactAssignment();
    TestDimensions();
    TestDescriptorInputLayouts();
    TestValidation();
    TestMtpPalmClassDebounceAndReuse();
    TestMtpPalmAreaHoverAndSignedNegative();
    TestMtpPalmTypingDwtAndWraparound();
    TestMtpPalmClickSuppressionAndSlotPriority();
    TestHapticDescriptorAndFeatures();
    TestResetContactsPreservesCalibration();
    TestWindowsPtpTapLiftConfidenceAndPacking();
    assert(AppleTrackpadPrecisionDescriptorLength > 300U);
    puts("AppleTrackpadPrecision tests passed");
    return 0;
}
