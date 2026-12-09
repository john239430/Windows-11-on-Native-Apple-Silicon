/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
#include "AppleKbdBacklightLampArray.h"

#include "AppleKbdBacklightCore.h"

#include <string.h>

/*
 * Byte-identical to src/LampArrayReportDescriptor.h of
 * https://github.com/microsoft/ArduinoHidForWindows at deb7e5e2
 * (Copyright (c) Microsoft Corporation, MIT; see LICENSES.md): six feature
 * reports, 8 multi-update slots, report sizes 22/2/28/50/9/1 bytes after the
 * report ID.  tests/ walks it and checks those sizes against the parser
 * constants.
 */
const uint8_t apple_kbl_la_report_descriptor[] = {
    0x05, 0x59,                   /* UsagePage(Lighting And Illumination) */
    0x09, 0x01,                   /* Usage(LampArray) */
    0xA1, 0x01,                   /* Collection(Application) */
    0x85, 0x01,                   /*   ReportId(1) */
    0x09, 0x02,                   /*   Usage(LampArrayAttributesReport) */
    0xA1, 0x02,                   /*   Collection(Logical) */
    0x09, 0x03,                   /*     Usage(LampCount) */
    0x15, 0x00,                   /*     LogicalMinimum(0) */
    0x27, 0xFF, 0xFF, 0x00, 0x00, /*     LogicalMaximum(65535) */
    0x95, 0x01,                   /*     ReportCount(1) */
    0x75, 0x10,                   /*     ReportSize(16) */
    0xB1, 0x03,                   /*     Feature(Cnst,Var,Abs) */
    0x09, 0x04,                   /*     Usage(BoundingBoxWidthInMicrometers) */
    0x09, 0x05,                   /*     Usage(BoundingBoxHeightInMicrometers) */
    0x09, 0x06,                   /*     Usage(BoundingBoxDepthInMicrometers) */
    0x09, 0x07,                   /*     Usage(LampArrayKind) */
    0x09, 0x08,                   /*     Usage(MinUpdateIntervalInMicroseconds) */
    0x27, 0xFF, 0xFF, 0xFF, 0x7F, /*     LogicalMaximum(2147483647) */
    0x95, 0x05,                   /*     ReportCount(5) */
    0x75, 0x20,                   /*     ReportSize(32) */
    0xB1, 0x03,                   /*     Feature(Cnst,Var,Abs) */
    0xC0,                         /*   EndCollection */
    0x85, 0x02,                   /*   ReportId(2) */
    0x09, 0x20,                   /*   Usage(LampAttributesRequestReport) */
    0xA1, 0x02,                   /*   Collection(Logical) */
    0x09, 0x21,                   /*     Usage(LampId) */
    0x27, 0xFF, 0xFF, 0x00, 0x00, /*     LogicalMaximum(65535) */
    0x95, 0x01,                   /*     ReportCount(1) */
    0x75, 0x10,                   /*     ReportSize(16) */
    0xB1, 0x02,                   /*     Feature(Data,Var,Abs) */
    0xC0,                         /*   EndCollection */
    0x85, 0x03,                   /*   ReportId(3) */
    0x09, 0x22,                   /*   Usage(LampAttributesResponseReport) */
    0xA1, 0x02,                   /*   Collection(Logical) */
    0x09, 0x21,                   /*     Usage(LampId) */
    0xB1, 0x02,                   /*     Feature(Data,Var,Abs) */
    0x09, 0x23,                   /*     Usage(PositionXInMicrometers) */
    0x09, 0x24,                   /*     Usage(PositionYInMicrometers) */
    0x09, 0x25,                   /*     Usage(PositionZInMicrometers) */
    0x09, 0x27,                   /*     Usage(UpdateLatencyInMicroseconds) */
    0x09, 0x26,                   /*     Usage(LampPurposes) */
    0x27, 0xFF, 0xFF, 0xFF, 0x7F, /*     LogicalMaximum(2147483647) */
    0x95, 0x05,                   /*     ReportCount(5) */
    0x75, 0x20,                   /*     ReportSize(32) */
    0xB1, 0x02,                   /*     Feature(Data,Var,Abs) */
    0x09, 0x28,                   /*     Usage(RedLevelCount) */
    0x09, 0x29,                   /*     Usage(GreenLevelCount) */
    0x09, 0x2A,                   /*     Usage(BlueLevelCount) */
    0x09, 0x2B,                   /*     Usage(IntensityLevelCount) */
    0x09, 0x2C,                   /*     Usage(IsProgrammable) */
    0x09, 0x2D,                   /*     Usage(InputBinding) */
    0x26, 0xFF, 0x00,             /*     LogicalMaximum(255) */
    0x95, 0x06,                   /*     ReportCount(6) */
    0x75, 0x08,                   /*     ReportSize(8) */
    0xB1, 0x02,                   /*     Feature(Data,Var,Abs) */
    0xC0,                         /*   EndCollection */
    0x85, 0x04,                   /*   ReportId(4) */
    0x09, 0x50,                   /*   Usage(LampMultiUpdateReport) */
    0xA1, 0x02,                   /*   Collection(Logical) */
    0x09, 0x03,                   /*     Usage(LampCount) */
    0x25, 0x08,                   /*     LogicalMaximum(8) */
    0x95, 0x01,                   /*     ReportCount(1) */
    0xB1, 0x02,                   /*     Feature(Data,Var,Abs) */
    0x09, 0x55,                   /*     Usage(LampUpdateFlags) */
    0x25, 0x01,                   /*     LogicalMaximum(1) */
    0xB1, 0x02,                   /*     Feature(Data,Var,Abs) */
    0x09, 0x21,                   /*     Usage(LampId) */
    0x27, 0xFF, 0xFF, 0x00, 0x00, /*     LogicalMaximum(65535) */
    0x95, 0x08,                   /*     ReportCount(8) */
    0x75, 0x10,                   /*     ReportSize(16) */
    0xB1, 0x02,                   /*     Feature(Data,Var,Abs) */
    0x09, 0x51, 0x09, 0x52, 0x09, 0x53, 0x09, 0x54, /* R,G,B,I slot 1 */
    0x09, 0x51, 0x09, 0x52, 0x09, 0x53, 0x09, 0x54, /* slot 2 */
    0x09, 0x51, 0x09, 0x52, 0x09, 0x53, 0x09, 0x54, /* slot 3 */
    0x09, 0x51, 0x09, 0x52, 0x09, 0x53, 0x09, 0x54, /* slot 4 */
    0x09, 0x51, 0x09, 0x52, 0x09, 0x53, 0x09, 0x54, /* slot 5 */
    0x09, 0x51, 0x09, 0x52, 0x09, 0x53, 0x09, 0x54, /* slot 6 */
    0x09, 0x51, 0x09, 0x52, 0x09, 0x53, 0x09, 0x54, /* slot 7 */
    0x09, 0x51, 0x09, 0x52, 0x09, 0x53, 0x09, 0x54, /* slot 8 */
    0x26, 0xFF, 0x00,             /*     LogicalMaximum(255) */
    0x95, 0x20,                   /*     ReportCount(32) */
    0x75, 0x08,                   /*     ReportSize(8) */
    0xB1, 0x02,                   /*     Feature(Data,Var,Abs) */
    0xC0,                         /*   EndCollection */
    0x85, 0x05,                   /*   ReportId(5) */
    0x09, 0x60,                   /*   Usage(LampRangeUpdateReport) */
    0xA1, 0x02,                   /*   Collection(Logical) */
    0x09, 0x55,                   /*     Usage(LampUpdateFlags) */
    0x25, 0x01,                   /*     LogicalMaximum(1) */
    0x95, 0x01,                   /*     ReportCount(1) */
    0xB1, 0x02,                   /*     Feature(Data,Var,Abs) */
    0x09, 0x61,                   /*     Usage(LampIdStart) */
    0x09, 0x62,                   /*     Usage(LampIdEnd) */
    0x27, 0xFF, 0xFF, 0x00, 0x00, /*     LogicalMaximum(65535) */
    0x95, 0x02,                   /*     ReportCount(2) */
    0x75, 0x10,                   /*     ReportSize(16) */
    0xB1, 0x02,                   /*     Feature(Data,Var,Abs) */
    0x09, 0x51, 0x09, 0x52, 0x09, 0x53, 0x09, 0x54, /* R,G,B,I */
    0x26, 0xFF, 0x00,             /*     LogicalMaximum(255) */
    0x95, 0x04,                   /*     ReportCount(4) */
    0x75, 0x08,                   /*     ReportSize(8) */
    0xB1, 0x02,                   /*     Feature(Data,Var,Abs) */
    0xC0,                         /*   EndCollection */
    0x85, 0x06,                   /*   ReportId(6) */
    0x09, 0x70,                   /*   Usage(LampArrayControlReport) */
    0xA1, 0x02,                   /*   Collection(Logical) */
    0x09, 0x71,                   /*     Usage(AutonomousMode) */
    0x25, 0x01,                   /*     LogicalMaximum(1) */
    0x95, 0x01,                   /*     ReportCount(1) */
    0xB1, 0x02,                   /*     Feature(Data,Var,Abs) */
    0xC0,                         /*   EndCollection */
    0xC0,                         /* EndCollection */
};

const uint16_t apple_kbl_la_report_descriptor_length =
    (uint16_t)sizeof(apple_kbl_la_report_descriptor);

/* Zone centers across the key field, left to right (LampId order). */
static const uint32_t apple_kbl_la_lamp_x_um[APPLE_KBL_LA_LAMP_COUNT] = {
    APPLE_KBL_LA_BOX_WIDTH_UM * 1u / 8u,
    APPLE_KBL_LA_BOX_WIDTH_UM * 3u / 8u,
    APPLE_KBL_LA_BOX_WIDTH_UM * 5u / 8u,
    APPLE_KBL_LA_BOX_WIDTH_UM * 7u / 8u,
};

static void apple_kbl_la_put16(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

static void apple_kbl_la_put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static uint16_t apple_kbl_la_get16(const uint8_t *p)
{
    return (uint16_t)(p[0] | (p[1] << 8));
}

static APPLE_KBL_LAMP_COLOR apple_kbl_la_get_color(const uint8_t *p)
{
    APPLE_KBL_LAMP_COLOR c;

    c.Red = p[0];
    c.Green = p[1];
    c.Blue = p[2];
    c.Intensity = p[3];
    return c;
}

void apple_kbl_la_init(APPLE_KBL_LAMPARRAY *lamp_array)
{
    if (lamp_array == NULL)
        return;
    memset(lamp_array, 0, sizeof(*lamp_array));
    lamp_array->Autonomous = true;
}

APPLE_KBL_LA_RESULT apple_kbl_la_get_feature(APPLE_KBL_LAMPARRAY *lamp_array,
                                             uint8_t report_id,
                                             uint8_t *report,
                                             size_t capacity,
                                             size_t *report_length)
{
    size_t required;
    uint32_t lamp;

    if (report_length != NULL)
        *report_length = 0u;
    if (lamp_array == NULL || report == NULL || report_length == NULL)
        return APPLE_KBL_LA_INVALID_ARGUMENT;

    switch (report_id) {
    case APPLE_KBL_LA_REPORT_ID_ARRAY_ATTRIBUTES:
        required = APPLE_KBL_LA_ARRAY_ATTRIBUTES_LEN;
        break;
    case APPLE_KBL_LA_REPORT_ID_LAMP_REQUEST:
        required = APPLE_KBL_LA_LAMP_REQUEST_LEN;
        break;
    case APPLE_KBL_LA_REPORT_ID_LAMP_RESPONSE:
        required = APPLE_KBL_LA_LAMP_RESPONSE_LEN;
        break;
    case APPLE_KBL_LA_REPORT_ID_CONTROL:
        required = APPLE_KBL_LA_CONTROL_LEN;
        break;
    default:
        /* Update reports are write-only; nothing else exists. */
        return APPLE_KBL_LA_UNSUPPORTED_REPORT;
    }
    if (capacity < required)
        return APPLE_KBL_LA_BUFFER_TOO_SMALL;

    memset(report, 0, required);
    report[0] = report_id;
    switch (report_id) {
    case APPLE_KBL_LA_REPORT_ID_ARRAY_ATTRIBUTES:
        apple_kbl_la_put16(report + 1, APPLE_KBL_LA_LAMP_COUNT);
        apple_kbl_la_put32(report + 3, APPLE_KBL_LA_BOX_WIDTH_UM);
        apple_kbl_la_put32(report + 7, APPLE_KBL_LA_BOX_HEIGHT_UM);
        apple_kbl_la_put32(report + 11, APPLE_KBL_LA_BOX_DEPTH_UM);
        apple_kbl_la_put32(report + 15, APPLE_KBL_LA_KIND_KEYBOARD);
        apple_kbl_la_put32(report + 19, APPLE_KBL_LA_MIN_UPDATE_US);
        break;
    case APPLE_KBL_LA_REPORT_ID_LAMP_REQUEST:
        apple_kbl_la_put16(report + 1, lamp_array->NextLampId);
        break;
    case APPLE_KBL_LA_REPORT_ID_LAMP_RESPONSE:
        lamp = lamp_array->NextLampId < APPLE_KBL_LA_LAMP_COUNT ?
            lamp_array->NextLampId : 0u;
        apple_kbl_la_put16(report + 1, lamp);
        apple_kbl_la_put32(report + 3, apple_kbl_la_lamp_x_um[lamp]);
        apple_kbl_la_put32(report + 7, APPLE_KBL_LA_LAMP_Y_UM);
        apple_kbl_la_put32(report + 11, APPLE_KBL_LA_LAMP_Z_UM);
        apple_kbl_la_put32(report + 15, APPLE_KBL_LA_UPDATE_LATENCY_US);
        apple_kbl_la_put32(report + 19, APPLE_KBL_LA_PURPOSE_CONTROL |
                                            APPLE_KBL_LA_PURPOSE_ILLUMINATION);
        report[23] = APPLE_KBL_LA_COLOR_LEVELS;
        report[24] = APPLE_KBL_LA_COLOR_LEVELS;
        report[25] = APPLE_KBL_LA_COLOR_LEVELS;
        report[26] = APPLE_KBL_LA_INTENSITY_LEVELS;
        report[27] = 1u; /* IsProgrammable */
        report[28] = 0u; /* InputBinding: zone lamps, no single key */
        /* HUT 26.8.2: advance after a successful response, wrap to 0. */
        lamp_array->NextLampId =
            (uint16_t)((lamp + 1u) % APPLE_KBL_LA_LAMP_COUNT);
        break;
    case APPLE_KBL_LA_REPORT_ID_CONTROL:
        report[1] = lamp_array->Autonomous ? 1u : 0u;
        break;
    default:
        break;
    }
    *report_length = required;
    return APPLE_KBL_LA_OK;
}

static void apple_kbl_la_commit(APPLE_KBL_LAMPARRAY *lamp_array,
                                uint8_t flags, bool *changed)
{
    if ((flags & APPLE_KBL_LA_UPDATE_COMPLETE) == 0u)
        return;
    memcpy(lamp_array->Committed, lamp_array->Pending,
           sizeof(lamp_array->Committed));
    if (!lamp_array->Autonomous) {
        lamp_array->HostStateValid = true;
        *changed = true;
    }
}

static APPLE_KBL_LA_RESULT
apple_kbl_la_multi_update(APPLE_KBL_LAMPARRAY *lamp_array,
                          const uint8_t *report, bool *changed)
{
    uint32_t count = report[1];
    uint32_t i;
    uint32_t j;

    /* HUT 26.11.1: any error ignores the entire report. */
    if (count > APPLE_KBL_LA_MULTI_UPDATE_SLOTS)
        return APPLE_KBL_LA_IGNORED;
    for (i = 0u; i < count; i++) {
        uint16_t id = apple_kbl_la_get16(report + 3 + 2u * i);

        if (id >= APPLE_KBL_LA_LAMP_COUNT)
            return APPLE_KBL_LA_IGNORED;
        for (j = 0u; j < i; j++) {
            if (apple_kbl_la_get16(report + 3 + 2u * j) == id)
                return APPLE_KBL_LA_IGNORED;
        }
    }
    /* RGB channels cannot exceed the declared 255 levels.  The intensity
     * channel is deliberately not range-checked against the single
     * declared level: it is ignored for these lamps, and rejecting a host
     * that sends 0xFF there would blank every update. */
    for (i = 0u; i < count; i++) {
        uint16_t id = apple_kbl_la_get16(report + 3 + 2u * i);

        lamp_array->Pending[id] = apple_kbl_la_get_color(report + 19 + 4u * i);
    }
    apple_kbl_la_commit(lamp_array, report[2], changed);
    return APPLE_KBL_LA_OK;
}

static APPLE_KBL_LA_RESULT
apple_kbl_la_range_update(APPLE_KBL_LAMPARRAY *lamp_array,
                          const uint8_t *report, bool *changed)
{
    uint16_t start = apple_kbl_la_get16(report + 2);
    uint16_t end = apple_kbl_la_get16(report + 4);
    APPLE_KBL_LAMP_COLOR color = apple_kbl_la_get_color(report + 6);
    uint32_t id;

    /* HUT 26.11.2 error cases. */
    if (start > end || end >= APPLE_KBL_LA_LAMP_COUNT)
        return APPLE_KBL_LA_IGNORED;
    for (id = start; id <= end; id++)
        lamp_array->Pending[id] = color;
    apple_kbl_la_commit(lamp_array, report[1], changed);
    return APPLE_KBL_LA_OK;
}

APPLE_KBL_LA_RESULT apple_kbl_la_set_feature(APPLE_KBL_LAMPARRAY *lamp_array,
                                             const uint8_t *report,
                                             size_t length,
                                             bool *brightness_changed)
{
    bool changed = false;
    bool autonomous;
    APPLE_KBL_LA_RESULT result;

    if (brightness_changed != NULL)
        *brightness_changed = false;
    if (lamp_array == NULL || report == NULL || brightness_changed == NULL)
        return APPLE_KBL_LA_INVALID_ARGUMENT;
    if (length < 1u)
        return APPLE_KBL_LA_BUFFER_TOO_SMALL;

    switch (report[0]) {
    case APPLE_KBL_LA_REPORT_ID_LAMP_REQUEST:
        if (length < APPLE_KBL_LA_LAMP_REQUEST_LEN)
            return APPLE_KBL_LA_BUFFER_TOO_SMALL;
        /* HUT 26.8.1: an invalid LampId is treated as LampId 0. */
        lamp_array->NextLampId = apple_kbl_la_get16(report + 1);
        if (lamp_array->NextLampId >= APPLE_KBL_LA_LAMP_COUNT)
            lamp_array->NextLampId = 0u;
        return APPLE_KBL_LA_OK;

    case APPLE_KBL_LA_REPORT_ID_MULTI_UPDATE:
        if (length < APPLE_KBL_LA_MULTI_UPDATE_LEN)
            return APPLE_KBL_LA_BUFFER_TOO_SMALL;
        result = apple_kbl_la_multi_update(lamp_array, report, &changed);
        break;

    case APPLE_KBL_LA_REPORT_ID_RANGE_UPDATE:
        if (length < APPLE_KBL_LA_RANGE_UPDATE_LEN)
            return APPLE_KBL_LA_BUFFER_TOO_SMALL;
        result = apple_kbl_la_range_update(lamp_array, report, &changed);
        break;

    case APPLE_KBL_LA_REPORT_ID_CONTROL:
        if (length < APPLE_KBL_LA_CONTROL_LEN)
            return APPLE_KBL_LA_BUFFER_TOO_SMALL;
        autonomous = report[1] != 0u;
        /* HUT 26.10.1: same-state writes are no-ops.  Disabling keeps the
         * device-set level until the host commits; enabling hands the
         * lamps back to the driver default. */
        if (autonomous != lamp_array->Autonomous) {
            lamp_array->Autonomous = autonomous;
            lamp_array->HostStateValid = false;
            changed = true;
        }
        result = APPLE_KBL_LA_OK;
        break;

    default:
        return APPLE_KBL_LA_UNSUPPORTED_REPORT;
    }

    *brightness_changed = changed;
    return result;
}

uint32_t apple_kbl_la_color_brightness(const APPLE_KBL_LAMP_COLOR *color,
                                       uint32_t intensity_level_count)
{
    uint32_t level;
    uint32_t gain;

    if (color == NULL)
        return 0u;
    level = color->Red;
    if (color->Green > level)
        level = color->Green;
    if (color->Blue > level)
        level = color->Blue;
    /* Channels are 0..255 and APPLE_KBL_MAX_BRIGHTNESS is 255: identity. */
    level = level * APPLE_KBL_MAX_BRIGHTNESS / APPLE_KBL_LA_COLOR_LEVELS;

    if (intensity_level_count > 1u) {
        gain = color->Intensity;
        if (gain > intensity_level_count)
            gain = intensity_level_count;
        level = (level * gain + intensity_level_count / 2u) /
                intensity_level_count;
    }
    return level;
}

uint32_t apple_kbl_la_target_brightness(const APPLE_KBL_LAMPARRAY *lamp_array,
                                        uint32_t autonomous_brightness)
{
    uint32_t level = 0u;
    uint32_t lamp;

    if (autonomous_brightness > APPLE_KBL_MAX_BRIGHTNESS)
        autonomous_brightness = APPLE_KBL_MAX_BRIGHTNESS;
    if (lamp_array == NULL || lamp_array->Autonomous ||
        !lamp_array->HostStateValid)
        return autonomous_brightness;

    /* One PWM channel behind every zone: show the brightest one. */
    for (lamp = 0u; lamp < APPLE_KBL_LA_LAMP_COUNT; lamp++) {
        uint32_t v = apple_kbl_la_color_brightness(
            &lamp_array->Committed[lamp], APPLE_KBL_LA_INTENSITY_LEVELS);

        if (v > level)
            level = v;
    }
    return level;
}
