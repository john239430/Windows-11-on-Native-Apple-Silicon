/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
/*
 * LampArray seam tests.  Written before AppleKbdBacklightLampArray.c, from
 * this list of ways the Dynamic Lighting path can fail on hardware:
 *
 *  F1 Descriptor and parser disagree on a feature report's size: hidclass
 *     sizes buffers from the descriptor, so a mismatch truncates or shifts
 *     every field (Windows then rejects the LampArray or misreads it).
 *  F2 Attribute fields in the wrong order or endianness (LampCount,
 *     bounding box, Kind, MinUpdateInterval; lamp X/Y/Z, latency, purposes).
 *  F3 LampAttributesResponse does not auto-increment/wrap, or an invalid
 *     requested LampId is not treated as 0 (HUT 26.8): Windows enumerates
 *     lamps by repeated GetFeature after one request.
 *  F4 A malformed multi/range update is partially applied instead of
 *     ignored (LampId >= LampCount, duplicate slot, LampCount > slots,
 *     reversed range); unused slots leak into state.
 *  F5 A batch is shown before LampUpdateComplete, or never shown after it.
 *  F6 AutonomousMode: default must be enabled; disabling must keep the
 *     device level until the host commits; re-enabling must restore the
 *     driver default level (the fixed 50% today).
 *  F7 Color -> level is not monotonic, renders a saturated color dark, or
 *     multiplies by an intensity the lamp did not declare (Windows sends
 *     0/1 for a single declared level) and blanks the backlight.
 *  F8 Color -> FPWM cycles drifts from the audited leds-pwm/pwm-apple
 *     mapping (white must be 960/0 cycles, off must be level 0).
 *  F9 Short buffers are parsed past their end; long buffers (hidclass may
 *     pass the collection maximum feature length) are refused.
 *  F10 Report ID byte disagrees with the report kind; write-only reports
 *     answered on GetFeature.
 */
#include "../AppleKbdBacklightCore.h"
#include "../AppleKbdBacklightLampArray.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void check(int cond, const char *what)
{
    if (!cond) {
        printf("apple-kbd-backlight-lamparray: FAIL: %s\n", what);
        exit(1);
    }
}

static uint32_t le16(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8);
}

static uint32_t le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static void put16(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

/*
 * F1: minimal HID short-item walker.  Sums Feature main-item bits per
 * report ID and checks the top-level LampArray application collection.
 */
static void test_descriptor_sizes(void)
{
    const uint8_t *d = apple_kbl_la_report_descriptor;
    size_t n = apple_kbl_la_report_descriptor_length;
    uint32_t bits[8] = {0};
    uint32_t report_size = 0u, report_count = 0u, report_id = 0u;
    uint32_t usage_page = 0u;
    int depth = 0, saw_app = 0, other_main = 0;
    size_t i = 0u;

    check(n > 0u && n < 512u, "descriptor length sane");
    while (i < n) {
        uint8_t prefix = d[i];
        uint32_t size = prefix & 3u;
        uint32_t value = 0u;
        uint32_t k;

        if (size == 3u)
            size = 4u;
        check(prefix != 0xFEu, "no long items");
        check(i + 1u + size <= n, "item inside descriptor");
        for (k = 0u; k < size; k++)
            value |= (uint32_t)d[i + 1u + k] << (8u * k);
        switch (prefix & 0xFCu) {
        case 0x04u: usage_page = value; break;            /* Usage Page */
        case 0x74u: report_size = value; break;           /* Report Size */
        case 0x94u: report_count = value; break;          /* Report Count */
        case 0x84u: report_id = value; break;             /* Report ID */
        case 0xA0u:                                       /* Collection */
            if (depth == 0) {
                check(value == 1u, "top collection is Application");
                check(usage_page == 0x59u,
                      "top collection on Lighting And Illumination");
                check(d[i - 2u] == 0x09u && d[i - 1u] == 0x01u,
                      "top collection usage is LampArray");
                saw_app = 1;
            }
            depth++;
            break;
        case 0xC0u: depth--; break;                       /* End Coll. */
        case 0xB0u:                                       /* Feature */
            check(report_id >= 1u && report_id <= 6u, "feature report id");
            bits[report_id] += report_size * report_count;
            break;
        case 0x80u: case 0x90u:                           /* Input/Output */
            other_main = 1;
            break;
        default:
            break;
        }
        i += 1u + size;
    }
    check(saw_app && depth == 0, "collections balanced");
    check(!other_main, "only feature reports");
    check(bits[1] == (APPLE_KBL_LA_ARRAY_ATTRIBUTES_LEN - 1u) * 8u,
          "attributes report size");
    check(bits[2] == (APPLE_KBL_LA_LAMP_REQUEST_LEN - 1u) * 8u,
          "lamp request report size");
    check(bits[3] == (APPLE_KBL_LA_LAMP_RESPONSE_LEN - 1u) * 8u,
          "lamp response report size");
    check(bits[4] == (APPLE_KBL_LA_MULTI_UPDATE_LEN - 1u) * 8u,
          "multi update report size");
    check(bits[5] == (APPLE_KBL_LA_RANGE_UPDATE_LEN - 1u) * 8u,
          "range update report size");
    check(bits[6] == (APPLE_KBL_LA_CONTROL_LEN - 1u) * 8u,
          "control report size");
    /* Microsoft's generated sizes (ArduinoHidForWindows). */
    check(APPLE_KBL_LA_ARRAY_ATTRIBUTES_LEN == 23u &&
              APPLE_KBL_LA_LAMP_REQUEST_LEN == 3u &&
              APPLE_KBL_LA_LAMP_RESPONSE_LEN == 29u &&
              APPLE_KBL_LA_MULTI_UPDATE_LEN == 51u &&
              APPLE_KBL_LA_RANGE_UPDATE_LEN == 10u &&
              APPLE_KBL_LA_CONTROL_LEN == 2u,
          "reference report sizes");
}

static void test_array_attributes(void)
{
    APPLE_KBL_LAMPARRAY la;
    uint8_t buf[64];
    size_t len = 0u;

    apple_kbl_la_init(&la);
    memset(buf, 0xAA, sizeof(buf));
    check(apple_kbl_la_get_feature(&la, APPLE_KBL_LA_REPORT_ID_ARRAY_ATTRIBUTES,
                                   buf, sizeof(buf), &len) == APPLE_KBL_LA_OK,
          "array attributes get");
    check(len == APPLE_KBL_LA_ARRAY_ATTRIBUTES_LEN, "array attributes len");
    check(buf[0] == 1u, "array attributes id");
    check(le16(buf + 1) == APPLE_KBL_LA_LAMP_COUNT, "LampCount");
    check(le32(buf + 3) == APPLE_KBL_LA_BOX_WIDTH_UM, "box width");
    check(le32(buf + 7) == APPLE_KBL_LA_BOX_HEIGHT_UM, "box height");
    check(le32(buf + 11) == APPLE_KBL_LA_BOX_DEPTH_UM, "box depth");
    check(le32(buf + 15) == 1u, "LampArrayKind keyboard");
    check(le32(buf + 19) == APPLE_KBL_LA_MIN_UPDATE_US, "min update");
    check(apple_kbl_la_get_feature(&la, APPLE_KBL_LA_REPORT_ID_ARRAY_ATTRIBUTES,
                                   buf, APPLE_KBL_LA_ARRAY_ATTRIBUTES_LEN - 1u,
                                   &len) == APPLE_KBL_LA_BUFFER_TOO_SMALL,
          "array attributes short buffer");
}

static void test_lamp_attributes(void)
{
    APPLE_KBL_LAMPARRAY la;
    uint8_t buf[APPLE_KBL_LA_MULTI_UPDATE_LEN];
    uint8_t req[APPLE_KBL_LA_MULTI_UPDATE_LEN];
    uint32_t prev_x = 0u;
    size_t len = 0u;
    bool changed = true;
    uint32_t i;

    apple_kbl_la_init(&la);
    /* Default internal LampId is 0; walk past the end to see the wrap. */
    for (i = 0u; i <= APPLE_KBL_LA_LAMP_COUNT; i++) {
        uint32_t expect = i % APPLE_KBL_LA_LAMP_COUNT;

        check(apple_kbl_la_get_feature(&la,
                                       APPLE_KBL_LA_REPORT_ID_LAMP_RESPONSE,
                                       buf, sizeof(buf), &len) ==
                  APPLE_KBL_LA_OK,
              "lamp attributes get");
        check(len == APPLE_KBL_LA_LAMP_RESPONSE_LEN && buf[0] == 3u,
              "lamp attributes framing");
        check(le16(buf + 1) == expect, "lamp attributes auto-increment");
        check(le32(buf + 3) < APPLE_KBL_LA_BOX_WIDTH_UM, "lamp X in box");
        if (expect > 0u)
            check(le32(buf + 3) > prev_x, "lamps ordered left to right");
        prev_x = le32(buf + 3);
        check(le32(buf + 7) == APPLE_KBL_LA_LAMP_Y_UM, "lamp Y");
        check(le32(buf + 11) == APPLE_KBL_LA_LAMP_Z_UM, "lamp Z");
        check(le32(buf + 15) == APPLE_KBL_LA_UPDATE_LATENCY_US,
              "lamp latency");
        check(le32(buf + 19) == (APPLE_KBL_LA_PURPOSE_CONTROL |
                                 APPLE_KBL_LA_PURPOSE_ILLUMINATION),
              "lamp purposes");
        check(buf[23] == 255u && buf[24] == 255u && buf[25] == 255u,
              "RGB level counts");
        check(buf[26] == 1u, "intensity level count");
        check(buf[27] == 1u, "IsProgrammable");
        check(buf[28] == 0u, "InputBinding none");
    }

    /* Explicit request, then auto-increment from there. */
    memset(req, 0, sizeof(req));
    req[0] = APPLE_KBL_LA_REPORT_ID_LAMP_REQUEST;
    put16(req + 1, 2u);
    check(apple_kbl_la_set_feature(&la, req, APPLE_KBL_LA_LAMP_REQUEST_LEN,
                                   &changed) == APPLE_KBL_LA_OK && !changed,
          "lamp request set");
    check(apple_kbl_la_get_feature(&la, APPLE_KBL_LA_REPORT_ID_LAMP_REQUEST,
                                   buf, sizeof(buf), &len) ==
                  APPLE_KBL_LA_OK &&
              len == APPLE_KBL_LA_LAMP_REQUEST_LEN && le16(buf + 1) == 2u,
          "lamp request readback");
    (void)apple_kbl_la_get_feature(&la, APPLE_KBL_LA_REPORT_ID_LAMP_RESPONSE,
                                   buf, sizeof(buf), &len);
    check(le16(buf + 1) == 2u, "requested lamp returned");
    (void)apple_kbl_la_get_feature(&la, APPLE_KBL_LA_REPORT_ID_LAMP_RESPONSE,
                                   buf, sizeof(buf), &len);
    check(le16(buf + 1) == 3u, "then next lamp");

    /* Invalid LampId is treated as 0; long (collection-max) buffer OK. */
    put16(req + 1, 0x1234u);
    check(apple_kbl_la_set_feature(&la, req, sizeof(req), &changed) ==
              APPLE_KBL_LA_OK,
          "invalid lamp request accepted");
    (void)apple_kbl_la_get_feature(&la, APPLE_KBL_LA_REPORT_ID_LAMP_RESPONSE,
                                   buf, sizeof(buf), &len);
    check(le16(buf + 1) == 0u, "invalid LampId becomes 0");

    check(apple_kbl_la_set_feature(&la, req, APPLE_KBL_LA_LAMP_REQUEST_LEN - 1u,
                                   &changed) == APPLE_KBL_LA_BUFFER_TOO_SMALL,
          "short lamp request refused");
}

static void build_multi(uint8_t *r, uint8_t count, uint8_t flags,
                        const uint16_t *ids, const APPLE_KBL_LAMP_COLOR *c)
{
    uint32_t i;

    memset(r, 0, APPLE_KBL_LA_MULTI_UPDATE_LEN);
    r[0] = APPLE_KBL_LA_REPORT_ID_MULTI_UPDATE;
    r[1] = count;
    r[2] = flags;
    for (i = 0u; i < count && i < APPLE_KBL_LA_MULTI_UPDATE_SLOTS; i++) {
        put16(r + 3 + 2u * i, ids[i]);
        r[19 + 4u * i] = c[i].Red;
        r[20 + 4u * i] = c[i].Green;
        r[21 + 4u * i] = c[i].Blue;
        r[22 + 4u * i] = c[i].Intensity;
    }
}

static void build_range(uint8_t *r, uint8_t flags, uint16_t start,
                        uint16_t end, APPLE_KBL_LAMP_COLOR c)
{
    memset(r, 0, APPLE_KBL_LA_RANGE_UPDATE_LEN);
    r[0] = APPLE_KBL_LA_REPORT_ID_RANGE_UPDATE;
    r[1] = flags;
    put16(r + 2, start);
    put16(r + 4, end);
    r[6] = c.Red;
    r[7] = c.Green;
    r[8] = c.Blue;
    r[9] = c.Intensity;
}

static void set_autonomous(APPLE_KBL_LAMPARRAY *la, uint8_t on)
{
    uint8_t r[APPLE_KBL_LA_CONTROL_LEN] = {APPLE_KBL_LA_REPORT_ID_CONTROL, 0};
    bool changed = false;

    r[1] = on;
    check(apple_kbl_la_set_feature(la, r, sizeof(r), &changed) ==
              APPLE_KBL_LA_OK,
          "control set");
}

static void test_autonomous_and_updates(void)
{
    APPLE_KBL_LAMPARRAY la;
    uint8_t r[APPLE_KBL_LA_MULTI_UPDATE_LEN];
    uint8_t buf[8];
    size_t len = 0u;
    bool changed = false;
    uint16_t ids[8] = {0, 1, 2, 3, 0, 0, 0, 0};
    APPLE_KBL_LAMP_COLOR c[8];
    const APPLE_KBL_LAMP_COLOR off = {0, 0, 0, 0};
    const APPLE_KBL_LAMP_COLOR white = {255, 255, 255, 1};

    memset(c, 0, sizeof(c));
    apple_kbl_la_init(&la);
    /* F6: default autonomous, driver level shown. */
    check(apple_kbl_la_target_brightness(&la, 128u) == 128u,
          "autonomous shows default level");
    check(apple_kbl_la_get_feature(&la, APPLE_KBL_LA_REPORT_ID_CONTROL, buf,
                                   sizeof(buf), &len) == APPLE_KBL_LA_OK &&
              len == 2u && buf[0] == 6u && buf[1] == 1u,
          "autonomous enabled by default");

    /* Updates while autonomous are tracked but not shown. */
    c[0] = (APPLE_KBL_LAMP_COLOR){10, 20, 30, 1};
    build_multi(r, 1, APPLE_KBL_LA_UPDATE_COMPLETE, ids, c);
    check(apple_kbl_la_set_feature(&la, r, sizeof(r), &changed) ==
              APPLE_KBL_LA_OK,
          "multi update while autonomous");
    check(apple_kbl_la_target_brightness(&la, 128u) == 128u,
          "autonomous ignores host colors");

    /* Disable: device level persists until a committed batch. */
    set_autonomous(&la, 0u);
    check(apple_kbl_la_target_brightness(&la, 128u) == 128u,
          "disabling keeps device level");

    /* F5: no complete flag -> not shown yet. */
    c[0] = (APPLE_KBL_LAMP_COLOR){0, 64, 0, 1};
    c[1] = (APPLE_KBL_LAMP_COLOR){0, 0, 200, 1};
    build_multi(r, 2, 0u, ids, c);
    check(apple_kbl_la_set_feature(&la, r, sizeof(r), &changed) ==
              APPLE_KBL_LA_OK && !changed,
          "partial batch accepted");
    check(apple_kbl_la_target_brightness(&la, 128u) == 128u,
          "partial batch not shown");
    c[0] = (APPLE_KBL_LAMP_COLOR){90, 0, 0, 1};
    build_multi(r, 1, APPLE_KBL_LA_UPDATE_COMPLETE, ids + 2, c);
    check(apple_kbl_la_set_feature(&la, r, sizeof(r), &changed) ==
              APPLE_KBL_LA_OK && changed,
          "completing batch");
    check(apple_kbl_la_target_brightness(&la, 128u) == 200u,
          "brightest committed lamp wins");

    /* F4: unused slots ignored. */
    c[0] = off;
    c[1] = (APPLE_KBL_LAMP_COLOR){255, 255, 255, 1};
    build_multi(r, 1, APPLE_KBL_LA_UPDATE_COMPLETE, ids + 1, c);
    put16(r + 5, 3u); /* slot 1 id, beyond count */
    r[23] = 255u;     /* slot 1 color */
    check(apple_kbl_la_set_feature(&la, r, sizeof(r), &changed) ==
              APPLE_KBL_LA_OK,
          "single slot update");
    check(apple_kbl_la_target_brightness(&la, 128u) == 90u,
          "unused slot ignored");

    /* F4: whole report ignored on any bad slot. */
    c[0] = white;
    c[1] = white;
    {
        uint16_t bad_ids[2] = {0, APPLE_KBL_LA_LAMP_COUNT};
        build_multi(r, 2, APPLE_KBL_LA_UPDATE_COMPLETE, bad_ids, c);
        check(apple_kbl_la_set_feature(&la, r, sizeof(r), &changed) ==
                  APPLE_KBL_LA_IGNORED && !changed,
              "out-of-range LampId ignores report");
    }
    {
        uint16_t dup_ids[2] = {0, 0};
        build_multi(r, 2, APPLE_KBL_LA_UPDATE_COMPLETE, dup_ids, c);
        check(apple_kbl_la_set_feature(&la, r, sizeof(r), &changed) ==
                  APPLE_KBL_LA_IGNORED,
              "duplicate LampId ignores report");
    }
    build_multi(r, 1, APPLE_KBL_LA_UPDATE_COMPLETE, ids, c);
    r[1] = APPLE_KBL_LA_MULTI_UPDATE_SLOTS + 1u;
    check(apple_kbl_la_set_feature(&la, r, sizeof(r), &changed) ==
              APPLE_KBL_LA_IGNORED,
          "LampCount above slots ignores report");
    check(apple_kbl_la_target_brightness(&la, 128u) == 90u,
          "ignored reports left state alone");
    check(apple_kbl_la_set_feature(&la, r, APPLE_KBL_LA_MULTI_UPDATE_LEN - 1u,
                                   &changed) == APPLE_KBL_LA_BUFFER_TOO_SMALL,
          "short multi update refused");

    /* Range updates. */
    build_range(r, APPLE_KBL_LA_UPDATE_COMPLETE, 2, 1, white);
    check(apple_kbl_la_set_feature(&la, r, APPLE_KBL_LA_RANGE_UPDATE_LEN,
                                   &changed) == APPLE_KBL_LA_IGNORED,
          "reversed range ignored");
    build_range(r, APPLE_KBL_LA_UPDATE_COMPLETE, 0, APPLE_KBL_LA_LAMP_COUNT,
                white);
    check(apple_kbl_la_set_feature(&la, r, APPLE_KBL_LA_RANGE_UPDATE_LEN,
                                   &changed) == APPLE_KBL_LA_IGNORED,
          "range past LampCount ignored");
    build_range(r, APPLE_KBL_LA_UPDATE_COMPLETE, 0,
                APPLE_KBL_LA_LAMP_COUNT - 1u, off);
    check(apple_kbl_la_set_feature(&la, r, APPLE_KBL_LA_RANGE_UPDATE_LEN,
                                   &changed) == APPLE_KBL_LA_OK && changed,
          "all-off range");
    check(apple_kbl_la_target_brightness(&la, 128u) == 0u,
          "host can turn the backlight off");
    build_range(r, APPLE_KBL_LA_UPDATE_COMPLETE, 1, 1,
                (APPLE_KBL_LAMP_COLOR){0, 0, 77, 1});
    check(apple_kbl_la_set_feature(&la, r, sizeof(r), &changed) ==
              APPLE_KBL_LA_OK,
          "single-lamp range with long buffer");
    check(apple_kbl_la_target_brightness(&la, 128u) == 77u,
          "single-lamp range shown");
    check(apple_kbl_la_set_feature(&la, r, APPLE_KBL_LA_RANGE_UPDATE_LEN - 1u,
                                   &changed) == APPLE_KBL_LA_BUFFER_TOO_SMALL,
          "short range refused");

    /* Re-enable: back to the driver level; host colors dropped. */
    set_autonomous(&la, 1u);
    check(apple_kbl_la_target_brightness(&la, 128u) == 128u,
          "re-enabling restores default");
    set_autonomous(&la, 0u);
    check(apple_kbl_la_target_brightness(&la, 40u) == 40u,
          "second disable shows device level again");
    set_autonomous(&la, 0u);
    check(apple_kbl_la_target_brightness(&la, 40u) == 40u,
          "repeated disable is a no-op");
}

static void test_framing(void)
{
    APPLE_KBL_LAMPARRAY la;
    uint8_t buf[APPLE_KBL_LA_MULTI_UPDATE_LEN];
    size_t len = 0u;
    bool changed = false;

    apple_kbl_la_init(&la);
    check(apple_kbl_la_get_feature(&la, APPLE_KBL_LA_REPORT_ID_MULTI_UPDATE,
                                   buf, sizeof(buf), &len) ==
              APPLE_KBL_LA_UNSUPPORTED_REPORT,
          "multi update is write-only");
    check(apple_kbl_la_get_feature(&la, APPLE_KBL_LA_REPORT_ID_RANGE_UPDATE,
                                   buf, sizeof(buf), &len) ==
              APPLE_KBL_LA_UNSUPPORTED_REPORT,
          "range update is write-only");
    check(apple_kbl_la_get_feature(&la, 7u, buf, sizeof(buf), &len) ==
              APPLE_KBL_LA_UNSUPPORTED_REPORT,
          "unknown get report");
    memset(buf, 0, sizeof(buf));
    buf[0] = APPLE_KBL_LA_REPORT_ID_ARRAY_ATTRIBUTES;
    check(apple_kbl_la_set_feature(&la, buf, sizeof(buf), &changed) ==
              APPLE_KBL_LA_UNSUPPORTED_REPORT,
          "attributes are read-only");
    buf[0] = APPLE_KBL_LA_REPORT_ID_LAMP_RESPONSE;
    check(apple_kbl_la_set_feature(&la, buf, sizeof(buf), &changed) ==
              APPLE_KBL_LA_UNSUPPORTED_REPORT,
          "lamp response is read-only");
    buf[0] = 0u;
    check(apple_kbl_la_set_feature(&la, buf, sizeof(buf), &changed) ==
              APPLE_KBL_LA_UNSUPPORTED_REPORT,
          "report id 0 refused");
    check(apple_kbl_la_set_feature(&la, buf, 0u, &changed) ==
              APPLE_KBL_LA_BUFFER_TOO_SMALL,
          "empty set refused");
    check(apple_kbl_la_set_feature(&la, NULL, 4u, &changed) ==
              APPLE_KBL_LA_INVALID_ARGUMENT,
          "null set refused");
    check(apple_kbl_la_get_feature(&la, 1u, NULL, 64u, &len) ==
              APPLE_KBL_LA_INVALID_ARGUMENT,
          "null get refused");
}

static void test_color_mapping(void)
{
    APPLE_KBL_LAMP_COLOR c;
    APPLE_KBL_CYCLES cycles;
    uint32_t level;
    uint32_t prev = 0u;
    uint32_t v;

    /* F7: max channel; saturated colors are full brightness. */
    c = (APPLE_KBL_LAMP_COLOR){0, 0, 255, 1};
    check(apple_kbl_la_color_brightness(&c, 1u) == 255u, "pure blue full");
    c = (APPLE_KBL_LAMP_COLOR){12, 200, 7, 1};
    check(apple_kbl_la_color_brightness(&c, 1u) == 200u, "max channel");
    /* A single declared intensity level: channel ignored either way. */
    c = (APPLE_KBL_LAMP_COLOR){100, 0, 0, 0};
    check(apple_kbl_la_color_brightness(&c, 1u) == 100u,
          "intensity 0 ignored for one level");
    c.Intensity = 255u;
    check(apple_kbl_la_color_brightness(&c, 1u) == 100u,
          "out-of-range intensity ignored for one level");
    /* Gain when multiple intensity levels are declared. */
    c = (APPLE_KBL_LAMP_COLOR){255, 255, 255, 50};
    check(apple_kbl_la_color_brightness(&c, 100u) == 128u,
          "half gain rounds");
    c.Intensity = 0u;
    check(apple_kbl_la_color_brightness(&c, 100u) == 0u, "zero gain off");
    c.Intensity = 200u;
    check(apple_kbl_la_color_brightness(&c, 100u) == 255u, "gain clamped");
    c = (APPLE_KBL_LAMP_COLOR){0, 0, 0, 1};
    check(apple_kbl_la_color_brightness(&c, 1u) == 0u, "black off");
    check(apple_kbl_la_color_brightness(NULL, 1u) == 0u, "null color off");
    for (v = 0u; v <= 255u; v++) {
        c = (APPLE_KBL_LAMP_COLOR){(uint8_t)v, (uint8_t)(v / 2u), 0, 1};
        level = apple_kbl_la_color_brightness(&c, 1u);
        check(level == v && level >= prev, "monotonic identity on max");
        prev = level;
    }

    /* F8: color -> exact FPWM cycles through the audited mapping. */
    c = (APPLE_KBL_LAMP_COLOR){255, 255, 255, 1};
    level = apple_kbl_la_color_brightness(&c, 1u);
    check(apple_kbl_cycles_for_brightness(APPLE_KBL_CLOCK_HZ,
                                          APPLE_KBL_PERIOD_NS, level,
                                          APPLE_KBL_MAX_BRIGHTNESS, &cycles) &&
              cycles.OnCycles == 960u && cycles.OffCycles == 0u,
          "white is full duty");
    c = (APPLE_KBL_LAMP_COLOR){128, 0, 64, 1};
    level = apple_kbl_la_color_brightness(&c, 1u);
    /* 40000*128/255 = 20078 ns; 24 MHz * 20078 ns = 481 cycles. */
    check(apple_kbl_cycles_for_brightness(APPLE_KBL_CLOCK_HZ,
                                          APPLE_KBL_PERIOD_NS, level,
                                          APPLE_KBL_MAX_BRIGHTNESS, &cycles) &&
              cycles.OnCycles == 481u && cycles.OffCycles == 479u,
          "half red is the default 50% duty");
    c = (APPLE_KBL_LAMP_COLOR){0, 1, 0, 1};
    level = apple_kbl_la_color_brightness(&c, 1u);
    /* 40000*1/255 = 156 ns -> 3 cycles. */
    check(apple_kbl_cycles_for_brightness(APPLE_KBL_CLOCK_HZ,
                                          APPLE_KBL_PERIOD_NS, level,
                                          APPLE_KBL_MAX_BRIGHTNESS, &cycles) &&
              cycles.OnCycles == 3u && cycles.OffCycles == 957u,
          "dimmest level");
    check(level <= APPLE_KBL_MAX_BRIGHTNESS, "level within PWM max");
}

int main(void)
{
    test_descriptor_sizes();
    test_array_attributes();
    test_lamp_attributes();
    test_autonomous_and_updates();
    test_framing();
    test_color_mapping();
    printf("apple-kbd-backlight-lamparray: all checks passed\n");
    return 0;
}
