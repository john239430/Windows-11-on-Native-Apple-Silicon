/* SPDX-License-Identifier: MIT */
/* Behaviour derived from the MIT option of the Asahi Linux DCP driver
 * (iomfb_template.c, iomfb_h17p.c at aurora-silicon/linux e50ba38); line
 * references are to that tree. Copyright The Asahi Linux Contributors */
#include "AppleDcpIomfbV26ClientCore.h"
#include <string.h>

#define ALIGN_UP(v, a) (((v) + ((a) - 1u)) & ~((uint64_t)(a) - 1u))

static const struct asi_dcp_h17g_call_info calls[ASI_DCP_H17G_CALL_COUNT] = {
    [ASI_DCP_H17G_A000_LATE_INIT_SIGNAL] = {"late_init_signal", "A000", "A000", 4, 4},
    [ASI_DCP_H17G_A029_SETUP_VIDEO_LIMITS] = {"setup_video_limits", "A025", "A029", 0, 0},
    [ASI_DCP_H17G_A035_UPDATE_NOTIFY_CLIENTS] = {"update_notify_clients_dcp", "A031", "A035", 0x6c, 0},
    [ASI_DCP_H17G_A037_DFB_QUERY] = {"dfb_query", "A033", "A037", 0, 4},
    [ASI_DCP_H17G_A038_GET_DFB_INFO] = {"get_dfb_info", "A034", "A038", 0x2c, 0x2c},
    [ASI_DCP_H17G_A039_GET_DFB_COMPRESSION] = {"get_dfb_compression_info", "A035", "A039", 8, 8},
    [ASI_DCP_H17G_A103_GET_DFB_LAYOUT] = {"get_dfb_layout", "A103", "A103", 0xc, 8},
    [ASI_DCP_H17G_A104_SET_DFB_DIMENSIONS] = {"set_dfb_dimensions", "A104", "A104", 8, 0},
    [ASI_DCP_H17G_A105_COMMIT_DFB_INFO] = {"commit_dfb_info", "A105", "A105", 0, 0},
    [ASI_DCP_H17G_A131_PMU_SERVICE_MATCHED] = {"pmu_service_matched", "A131", "A131", 0, 4},
    [ASI_DCP_H17G_A132_BACKLIGHT_SERVICE_MATCHED] = {"backlight_service_matched", "A132", "A132", 0, 4},
    [ASI_DCP_H17G_A380_DFB_READY_QUERY] = {"dfb_ready_query", "A380", "A380", 0, 4},
    [ASI_DCP_H17G_A385_SET_CREATE_DFB] = {"set_create_dfb", "A385", "A385", 0, 0},
    [ASI_DCP_H17G_A386_VI_SET_TEMPERATURE_HINT] = {"vi_set_temperature_hint", "A386", "A386", 0, 4},
    [ASI_DCP_H17G_A401_START_SIGNAL] = {"start_signal", "A401", "A401", 0, 4},
    [ASI_DCP_H17G_A411_SET_DISPLAY_DEVICE] = {"set_display_device", "A411", "A411", 4, 4},
    [ASI_DCP_H17G_A412_IS_MAIN_DISPLAY] = {"is_main_display", "A412", "A412", 0, 4},
    [ASI_DCP_H17G_A414_PIPE_CFG_414] = {"pipe_cfg_414", "A414", "A414", 8, 8},
    [ASI_DCP_H17G_A415_PIPE_CFG_415] = {"pipe_cfg_415", "A415", "A415", 0xc, 0xc},
    [ASI_DCP_H17G_A427_GET_COLOR_REMAP_MODE] = {"get_color_remap_mode", "A427", "A427", 8, 8},
    [ASI_DCP_H17G_A445_GET_DFB_STATE] = {"get_dfb_state", "A445", "A445", 4, 8},
    [ASI_DCP_H17G_A446_CREATE_DEFAULT_FB] = {"create_default_fb", "A446", "A446", 0, 4},
    [ASI_DCP_H17G_A450_VIDEO_POWER_SAVINGS] = {"enable_disable_video_power_savings", "A450", "A450", 4, 4},
    [ASI_DCP_H17G_A457_FIRST_CLIENT_OPEN] = {"first_client_open", "A457", "A457", 0, 0},
    [ASI_DCP_H17G_A465_SET_DISPLAY_REFRESH_PROPERTIES] = {"set_display_refresh_properties", "A465", "A465", 0, 4},
    [ASI_DCP_H17G_A468_FLUSH_SUPPORTS_POWER] = {"flush_supports_power", "A468", "A468", 4, 0},
    [ASI_DCP_H17G_A472_REGISTER_DFB_SURFACE] = {"register_dfb_surface", "A472", "A472", 0x230, 4},
    [ASI_DCP_H17G_A474_PIPE_QUERY_474] = {"pipe_query_474", "A474", "A474", 0, 4},
    [ASI_DCP_H17G_A476_PIPE_SET_476] = {"pipe_set_476", "A476", "A476", 4, 0},
    [ASI_DCP_H17G_A478_PIPE_QUERY_478] = {"pipe_query_478", "A478", "A478", 0, 4},
};

static const struct asi_dcp_h17g_call_info calls_v27_2[ASI_DCP_H17G_CALL_COUNT] = {
    [ASI_DCP_H17G_A000_LATE_INIT_SIGNAL] = {"late_init_signal", "A000", "A000", 4, 4},
    [ASI_DCP_H17G_A029_SETUP_VIDEO_LIMITS] = {"setup_video_limits", "A027", "A027", 0, 0},
    [ASI_DCP_H17G_A035_UPDATE_NOTIFY_CLIENTS] = {"pipe_cfg_031", "A033", "A033", 0x6c, 0},
    [ASI_DCP_H17G_A037_DFB_QUERY] = {"dfb_query", "A035", "A035", 0, 4},
    [ASI_DCP_H17G_A038_GET_DFB_INFO] = {"get_dfb_info", "A036", "A036", 0x2c, 0x2c},
    [ASI_DCP_H17G_A039_GET_DFB_COMPRESSION] = {"get_dfb_compression_info", "A037", "A037", 8, 8},
    [ASI_DCP_H17G_A103_GET_DFB_LAYOUT] = {"get_dfb_layout", "A103", "A103", 0xc, 8},
    [ASI_DCP_H17G_A104_SET_DFB_DIMENSIONS] = {"set_dfb_dimensions", "A104", "A104", 8, 0},
    [ASI_DCP_H17G_A105_COMMIT_DFB_INFO] = {"commit_dfb_info", "A105", "A105", 0, 0},
    [ASI_DCP_H17G_A131_PMU_SERVICE_MATCHED] = {"pmu_service_matched", "A136", "A136", 0, 4},
    [ASI_DCP_H17G_A132_BACKLIGHT_SERVICE_MATCHED] = {"backlight_service_matched", "A137", "A137", 0, 4},
    [ASI_DCP_H17G_A380_DFB_READY_QUERY] = {"dfb_ready_query", "A385", "A385", 0, 4},
    [ASI_DCP_H17G_A385_SET_CREATE_DFB] = {"set_create_dfb", "A390", "A390", 0, 0},
    [ASI_DCP_H17G_A386_VI_SET_TEMPERATURE_HINT] = {"vi_set_temperature_hint", "A391", "A391", 0, 4},
    [ASI_DCP_H17G_A401_START_SIGNAL] = {"start_signal", "A451", "A451", 0, 4},
    [ASI_DCP_H17G_A411_SET_DISPLAY_DEVICE] = {"set_display_device", "A461", "A461", 4, 4},
    [ASI_DCP_H17G_A412_IS_MAIN_DISPLAY] = {"is_main_display", "A462", "A462", 0, 4},
    [ASI_DCP_H17G_A414_PIPE_CFG_414] = {"pipe_cfg_414", "A464", "A464", 8, 8},
    [ASI_DCP_H17G_A415_PIPE_CFG_415] = {"pipe_cfg_415", "A465", "A465", 0xc, 0xc},
    [ASI_DCP_H17G_A427_GET_COLOR_REMAP_MODE] = {"get_color_remap_mode", "A477", "A477", 8, 8},
    [ASI_DCP_H17G_A445_GET_DFB_STATE] = {"get_dfb_state", "A503", "A503", 4, 8},
    [ASI_DCP_H17G_A446_CREATE_DEFAULT_FB] = {"create_default_fb", "A504", "A504", 0, 4},
    [ASI_DCP_H17G_A450_VIDEO_POWER_SAVINGS] = {"enable_disable_video_power_savings", "A508", "A508", 4, 4},
    [ASI_DCP_H17G_A457_FIRST_CLIENT_OPEN] = {"first_client_open", "A516", "A516", 0, 0},
    [ASI_DCP_H17G_A465_SET_DISPLAY_REFRESH_PROPERTIES] = {"set_display_refresh_properties", "A525", "A525", 0, 4},
    [ASI_DCP_H17G_A468_FLUSH_SUPPORTS_POWER] = {"flush_supports_power", "A528", "A528", 4, 0},
    [ASI_DCP_H17G_A472_REGISTER_DFB_SURFACE] = {"register_dfb_surface", "A533", "A533", 0x230, 4},
    [ASI_DCP_H17G_A474_PIPE_QUERY_474] = {"pipe_query_474", "A535", "A535", 0, 4},
    [ASI_DCP_H17G_A476_PIPE_SET_476] = {"pipe_set_476", "A537", "A537", 4, 0},
    [ASI_DCP_H17G_A478_PIPE_QUERY_478] = {"pipe_query_478", "A539", "A539", 0, 4},
};

/* Firmware 27.3 (26C60/26C62): identical to calls_v27_2 through A520, with one
 * inserted method at A521 shifting A521..A542 by +1. */
static const struct asi_dcp_h17g_call_info calls_v27_3[ASI_DCP_H17G_CALL_COUNT] = {
    [ASI_DCP_H17G_A000_LATE_INIT_SIGNAL] = {"late_init_signal", "A000", "A000", 4, 4},
    [ASI_DCP_H17G_A029_SETUP_VIDEO_LIMITS] = {"setup_video_limits", "A027", "A027", 0, 0},
    [ASI_DCP_H17G_A035_UPDATE_NOTIFY_CLIENTS] = {"pipe_cfg_031", "A033", "A033", 0x6c, 0},
    [ASI_DCP_H17G_A037_DFB_QUERY] = {"dfb_query", "A035", "A035", 0, 4},
    [ASI_DCP_H17G_A038_GET_DFB_INFO] = {"get_dfb_info", "A036", "A036", 0x2c, 0x2c},
    [ASI_DCP_H17G_A039_GET_DFB_COMPRESSION] = {"get_dfb_compression_info", "A037", "A037", 8, 8},
    [ASI_DCP_H17G_A103_GET_DFB_LAYOUT] = {"get_dfb_layout", "A103", "A103", 0xc, 8},
    [ASI_DCP_H17G_A104_SET_DFB_DIMENSIONS] = {"set_dfb_dimensions", "A104", "A104", 8, 0},
    [ASI_DCP_H17G_A105_COMMIT_DFB_INFO] = {"commit_dfb_info", "A105", "A105", 0, 0},
    [ASI_DCP_H17G_A131_PMU_SERVICE_MATCHED] = {"pmu_service_matched", "A136", "A136", 0, 4},
    [ASI_DCP_H17G_A132_BACKLIGHT_SERVICE_MATCHED] = {"backlight_service_matched", "A137", "A137", 0, 4},
    [ASI_DCP_H17G_A380_DFB_READY_QUERY] = {"dfb_ready_query", "A385", "A385", 0, 4},
    [ASI_DCP_H17G_A385_SET_CREATE_DFB] = {"set_create_dfb", "A390", "A390", 0, 0},
    [ASI_DCP_H17G_A386_VI_SET_TEMPERATURE_HINT] = {"vi_set_temperature_hint", "A391", "A391", 0, 4},
    [ASI_DCP_H17G_A401_START_SIGNAL] = {"start_signal", "A451", "A451", 0, 4},
    [ASI_DCP_H17G_A411_SET_DISPLAY_DEVICE] = {"set_display_device", "A461", "A461", 4, 4},
    [ASI_DCP_H17G_A412_IS_MAIN_DISPLAY] = {"is_main_display", "A462", "A462", 0, 4},
    [ASI_DCP_H17G_A414_PIPE_CFG_414] = {"pipe_cfg_414", "A464", "A464", 8, 8},
    [ASI_DCP_H17G_A415_PIPE_CFG_415] = {"pipe_cfg_415", "A465", "A465", 0xc, 0xc},
    [ASI_DCP_H17G_A427_GET_COLOR_REMAP_MODE] = {"get_color_remap_mode", "A477", "A477", 8, 8},
    [ASI_DCP_H17G_A445_GET_DFB_STATE] = {"get_dfb_state", "A503", "A503", 4, 8},
    [ASI_DCP_H17G_A446_CREATE_DEFAULT_FB] = {"create_default_fb", "A504", "A504", 0, 4},
    [ASI_DCP_H17G_A450_VIDEO_POWER_SAVINGS] = {"enable_disable_video_power_savings", "A508", "A508", 4, 4},
    [ASI_DCP_H17G_A457_FIRST_CLIENT_OPEN] = {"first_client_open", "A516", "A516", 0, 0},
    [ASI_DCP_H17G_A465_SET_DISPLAY_REFRESH_PROPERTIES] = {"set_display_refresh_properties", "A526", "A526", 0, 4},
    [ASI_DCP_H17G_A468_FLUSH_SUPPORTS_POWER] = {"flush_supports_power", "A529", "A529", 4, 0},
    [ASI_DCP_H17G_A472_REGISTER_DFB_SURFACE] = {"register_dfb_surface", "A534", "A534", 0x230, 4},
    [ASI_DCP_H17G_A474_PIPE_QUERY_474] = {"pipe_query_474", "A536", "A536", 0, 4},
    [ASI_DCP_H17G_A476_PIPE_SET_476] = {"pipe_set_476", "A538", "A538", 4, 0},
    [ASI_DCP_H17G_A478_PIPE_QUERY_478] = {"pipe_query_478", "A540", "A540", 0, 4},
};

/* iomfb_v27.c cb_handlers: firmware 27.x handled callback numbers. */
static const uint16_t handled_v27[] = {
    0, 1, 2, 3, 6, 100, 101, 102, 104, 106, 107, 108, 109, 110, 111, 112,
    113, 114, 115, 116, 117, 118, 119, 120, 121, 122, 123, 124, 126, 127,
    128, 129, 130, 131, 132, 133, 201, 202, 204, 206, 207, 208, 209, 300,
    400, 401, 404, 406, 408, 411, 413, 414, 415, 451, 452, 453, 454, 552,
    561, 563, 565, 567, 569, 572, 574, 575, 576, 586, 587, 588, 589, 590,
    592, 594, 596, 597, 598, 599, 601, 602, 603,
};

bool asi_dcp_v27_callback_handled(unsigned int number)
{
    for (size_t i = 0; i < sizeof(handled_v27) / sizeof(handled_v27[0]); ++i)
        if (handled_v27[i] == number)
            return true;
    return false;
}

const struct asi_dcp_h17g_call_info *asi_dcp_h17g_call_info(
    enum asi_dcp_h17g_call call)
{
    if ((unsigned int)call >= ASI_DCP_H17G_CALL_COUNT)
        return NULL;
    return &calls[call];
}

/* h17p.c cb_handlers (639-710): the 70 handled numbers. */
static const uint16_t handled[] = {
    0, 1, 2, 3, 6, 100, 101, 102, 104, 107, 108, 109, 110, 111, 112, 113,
    114, 117, 118, 119, 120, 121, 122, 123, 124, 125, 127, 128, 129, 130,
    201, 202, 206, 207, 208, 209, 300, 400, 401, 404, 406, 408, 411, 413,
    414, 415, 451, 452, 454, 552, 561, 563, 565, 567, 572, 574, 575, 576,
    582, 583, 584, 585, 590, 592, 593, 594, 595, 597, 598, 599,
};

bool asi_dcp_h17g_callback_handled(unsigned int number)
{
    for (size_t i = 0; i < sizeof(handled) / sizeof(handled[0]); ++i)
        if (handled[i] == number)
            return true;
    return false;
}

/* ---- bounded little-endian access ---- */

static uint32_t get32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 |
           (uint32_t)p[3] << 24;
}

static uint64_t get64(const uint8_t *p)
{
    return (uint64_t)get32(p) | (uint64_t)get32(p + 4) << 32;
}

static void put32(uint8_t *p, uint32_t v)
{
    for (unsigned int i = 0; i < 4; ++i)
        p[i] = (uint8_t)(v >> (8u * i));
}

static void put64(uint8_t *p, uint64_t v)
{
    put32(p, (uint32_t)v);
    put32(p + 4, (uint32_t)(v >> 32));
}

struct reply {
    struct asi_dcp_h17g_client *client;
    unsigned int number;
    uint8_t *out;
    uint32_t len;
    uint8_t buf[0x50]; /* staging for the fixed-size replies below */
};

/* Commit `size` staged bytes, truncated to the real reply area. */
static void reply_commit(struct reply *r, const uint8_t *data, uint32_t size)
{
    uint32_t n = size < r->len ? size : r->len;
    if (n < size) {
        r->client->short_replies++;
        r->client->last_short = r->number;
    }
    if (n)
        memcpy(r->out, data, n);
}

static void reply_u8(struct reply *r, uint8_t v)
{
    reply_commit(r, &v, 1);
}

static bool need(struct asi_dcp_h17g_client *c, unsigned int number,
                 uint32_t in_len, uint32_t want)
{
    if (in_len >= want)
        return true;
    c->short_requests++;
    c->last_short = number;
    return false;
}

static void note(struct asi_dcp_h17g_client *c, uint32_t chain, uint32_t step)
{
    if (c->ops.note)
        c->ops.note(c->opaque, chain, step);
}

static int call(struct asi_dcp_h17g_client *c, enum asi_dcp_h17g_call which,
                const void *input, uint8_t *output)
{
    const struct asi_dcp_h17g_call_info *info =
        c->proto_v27_3 ? &calls_v27_3[which]
                       : (c->proto_v27_2 ? &calls_v27_2[which] : &calls[which]);
    return c->ops.call(c->opaque, info->wire_tag, input, info->in_len,
                       info->out_len, output) == 0
               ? ASI_DCP_H17G_CLIENT_OK
               : ASI_DCP_H17G_CLIENT_ERR_CALL;
}

/* ---- D121 (H17G) / D120 (v27) start_hardware_boot (tmpl.c:1562-2030) ---- */

static void boot_chain(struct asi_dcp_h17g_client *c, struct reply *r)
{
    static const enum asi_dcp_h17g_call order[] = {
        ASI_DCP_H17G_A385_SET_CREATE_DFB, ASI_DCP_H17G_A446_CREATE_DEFAULT_FB,
        ASI_DCP_H17G_A039_GET_DFB_COMPRESSION, ASI_DCP_H17G_A038_GET_DFB_INFO,
        ASI_DCP_H17G_A103_GET_DFB_LAYOUT, ASI_DCP_H17G_A445_GET_DFB_STATE,
        ASI_DCP_H17G_A104_SET_DFB_DIMENSIONS, ASI_DCP_H17G_A105_COMMIT_DFB_INFO,
        ASI_DCP_H17G_A029_SETUP_VIDEO_LIMITS, ASI_DCP_H17G_A468_FLUSH_SUPPORTS_POWER,
        ASI_DCP_H17G_A037_DFB_QUERY, ASI_DCP_H17G_A000_LATE_INIT_SIGNAL,
        ASI_DCP_H17G_A380_DFB_READY_QUERY,
        ASI_DCP_H17G_A465_SET_DISPLAY_REFRESH_PROPERTIES,
    };
    uint8_t in[0x2c], out[0x2c];

    c->boot_seen = 1;
    c->boot_ok = 0;
    c->boot_status = ASI_DCP_H17G_CLIENT_OK;
    for (unsigned int i = 0; i < sizeof(order) / sizeof(order[0]); ++i) {
        memset(in, 0, sizeof(in));
        memset(out, 0xff, sizeof(out)); /* unwritten must not look like 0 */
        switch (order[i]) {
        case ASI_DCP_H17G_A104_SET_DFB_DIMENSIONS:
            put32(in, c->dfb_width);
            put32(in + 4, c->dfb_height);
            break;
        case ASI_DCP_H17G_A468_FLUSH_SUPPORTS_POWER:
            put32(in, 1);
            break;
        case ASI_DCP_H17G_A000_LATE_INIT_SIGNAL:
            /* H17G sends 1; v27 (non-H17G) sends 0 (tmpl.c:1868). */
            put32(in, c->proto_v27_2 ? 0u : 1u);
            break;
        default:
            break;
        }
        c->boot_step = (uint8_t)(i + 1u);
        note(c, ASI_DCP_H17G_NOTE_BOOT, c->boot_step);
        if (call(c, order[i], in, out) != ASI_DCP_H17G_CLIENT_OK) {
            c->boot_status = ASI_DCP_H17G_CLIENT_ERR_CALL;
            c->nested_failures++;
            reply_u8(r, 0);
            return;
        }
        if (c->proto_v27_2) {
            if (order[i] == ASI_DCP_H17G_A446_CREATE_DEFAULT_FB &&
                (out[0] & 1u) == 0u) {
                /* Skip A037 compression & A036 info, jump to A103 layout (i=4). */
                i = 3u;
                continue;
            }
            if (order[i] == ASI_DCP_H17G_A039_GET_DFB_COMPRESSION) {
                c->dfb_compression = get32(out);
                c->dfb_compression_valid = (uint8_t)(out[4] & 1u);
            } else if (order[i] == ASI_DCP_H17G_A038_GET_DFB_INFO) {
                c->dfb_format = get32(out);
                c->dfb_format_valid = (uint8_t)(out[0x28] & 1u);
            } else if (order[i] == ASI_DCP_H17G_A103_GET_DFB_LAYOUT) {
                uint32_t lw = get32(out);
                uint32_t lh = get32(out + 4);
                if (lw != 0u && lh != 0u && lw <= 16384u && lh <= 16384u) {
                    c->dfb_width = lw;
                    c->dfb_height = lh;
                    /* Skip A503/A104/A105, jump to A027 video_limits (i=8). */
                    i = 7u;
                    continue;
                }
            }
        }
        if (order[i] == ASI_DCP_H17G_A445_GET_DFB_STATE) {
            c->dfb_width = get32(out);
            c->dfb_height = get32(out + 4);
            if ((!c->proto_v27_2 && (c->dfb_width == 0 || c->dfb_height == 0)) ||
                c->dfb_width > 16384 || c->dfb_height > 16384) {
                c->boot_status = ASI_DCP_H17G_CLIENT_ERR_REPLY;
                reply_u8(r, 0);
                return;
            }
        }
    }
    c->boot_ok = 1;
    reply_u8(r, 1);
}

/* One nested call, then byte 0 = success (D000, D100, D206, D207). */
static void nested_then_true(struct asi_dcp_h17g_client *c, struct reply *r,
                             enum asi_dcp_h17g_call which, bool reply_bool)
{
    uint8_t out[4];
    memset(out, 0xff, sizeof(out));
    if (call(c, which, NULL, out) != ASI_DCP_H17G_CLIENT_OK) {
        c->nested_failures++;
        if (reply_bool)
            reply_u8(r, 0);
        return;
    }
    if (reply_bool)
        reply_u8(r, 1);
}

static uint64_t v27_dfb_round_size(uint64_t size)
{
    unsigned int bits = 0;
    uint64_t tmp = size, unit, half, tail;
    while (tmp) {
        bits++;
        tmp >>= 1;
    }
    if (bits <= 24u)
        return size;
    unit = UINT64_C(1) << (bits - 24u);
    half = unit >> 1;
    tail = size & (unit - 1u);
    size &= ~(unit - 1u);
    if (tail > half || (tail == half && (size & unit) != 0u))
        size += unit;
    return size;
}

static uint64_t v27_roundup_pow2(uint64_t v)
{
    uint64_t p = 1;
    while (p < v && p < (UINT64_C(1) << 62))
        p <<= 1;
    return p;
}

static unsigned int v27_ilog2(uint64_t v)
{
    unsigned int r = 0;
    while (v >>= 1)
        r++;
    return r;
}

static uint64_t v27_dfb_plane_size(uint32_t width, uint32_t height, uint32_t bpe,
                                   uint32_t compression)
{
    uint64_t stride, data, cols, rows, tw = 16, th = 16;
    unsigned int order;

    if (compression == 0u) {
        stride = ALIGN_UP((uint64_t)width * bpe, 128u);
        return ALIGN_UP(v27_dfb_round_size(stride * height), 0x4000u);
    }
    if (compression == 2u && bpe > 4u) {
        th = 8;
        if (bpe == 16u)
            tw = 8;
    }
    cols = ((uint64_t)width + tw - 1u) / tw;
    rows = ((uint64_t)height + th - 1u) / th;
    if (compression == 3u) {
        stride = tw * th * cols * bpe;
        data = ALIGN_UP(rows * stride, 128u);
        return data + 8u * v27_roundup_pow2(cols) * v27_roundup_pow2(rows);
    }
    order = v27_ilog2(0x4000u / bpe);
    stride = ALIGN_UP((uint64_t)width * bpe, (uint64_t)bpe << (order / 2u));
    data = ALIGN_UP(ALIGN_UP((uint64_t)height, UINT64_C(1) << ((order + 1u) / 2u)) * stride, 128u);
    return data + ALIGN_UP(2u * v27_roundup_pow2(cols) * v27_roundup_pow2(rows), 128u);
}

static bool v27_dfb_format(uint32_t format, uint32_t compression,
                           uint32_t *surface_format, uint32_t *bpe,
                           bool *alpha_plane)
{
    *alpha_plane = false;
    switch (format) {
    case UINT32_C(0x62336138):
        if (compression == 2u) {
            format = UINT32_C(0x77343061);
            *bpe = 8u;
        } else {
            *bpe = 4u;
            *alpha_plane = true;
        }
        break;
    case UINT32_C(0x77343061):
        *bpe = 8u;
        break;
    case UINT32_C(0x42475241):
    case UINT32_C(0x77333072):
    case UINT32_C(0x6c313072):
        *bpe = 4u;
        break;
    default:
        return false;
    }
    *surface_format = format;
    return true;
}

/* D582 (H17G) / D586 (v27): register default framebuffer surface. */
static void create_dfb_surface(struct asi_dcp_h17g_client *c, struct reply *r,
                               const uint8_t *in, uint32_t in_len)
{
    uint8_t req[0x230], out[4];

    memset(req, 0, sizeof(req));
    if (c->proto_v27_2) {
        uint32_t w, h, fmt = 0, bpe = 0;
        uint64_t sz;
        bool alpha = false;
        if (!need(c, r->number, in_len, 8u) || !c->dfb_format_valid ||
            !c->dfb_compression_valid || c->dfb_region_size == 0u) {
            reply_u8(r, 0);
            return;
        }
        w = get32(in);
        h = get32(in + 4);
        if (w == 0u || h == 0u || w > 16384u || h > 16384u ||
            (c->dfb_compression != 0u && c->dfb_compression != 2u &&
             c->dfb_compression != 3u) ||
            !v27_dfb_format(c->dfb_format, c->dfb_compression, &fmt, &bpe, &alpha)) {
            reply_u8(r, 0);
            return;
        }
        sz = v27_dfb_plane_size(w, h, bpe, c->dfb_compression);
        if (alpha)
            sz += v27_dfb_plane_size(w, h, 1u, c->dfb_compression);
        if (c->dfb_compression != 0u)
            sz = ALIGN_UP(v27_dfb_round_size(sz), 0x4000u);
        if (sz == 0u || sz > UINT32_MAX || sz > c->dfb_region_size) {
            reply_u8(r, 0);
            return;
        }
        req[2] = 1u;                 /* is_premultiplied */
        put32(req + 11, fmt);        /* format */
        req[25] = (uint8_t)bpe;      /* pix_size (u16 LE, fw27 element_geometry) */
        req[27] = 1u;                /* pel_w */
        req[28] = 1u;                /* pel_h */
        put32(req + 41, (uint32_t)sz); /* buf_size */
        put32(req + 53, 5u);         /* surface_id = 5 */
        put64(req + 81, 1u);         /* has_comp */
        put64(req + 329, 1u);        /* has_planes */
    } else {
        req[0x002] = 0x01;
        memcpy(req + 0x00b, "8a3b", 4); /* fourcc 'b3a8', byte-reversed */
        req[0x019] = 0x01;
        req[0x01b] = 0x01;
        req[0x01c] = 0x01;
        req[0x02b] = 0x4d;
        req[0x02c] = 0x01;
        req[0x035] = 0x02; /* default surface id */
        req[0x051] = 0x01;
        req[0x149] = 0x01;
    }
    /* +0x22c surface_null = 0 */
    memset(out, 0xff, sizeof(out));
    if (call(c, ASI_DCP_H17G_A472_REGISTER_DFB_SURFACE, req, out) !=
        ASI_DCP_H17G_CLIENT_OK) {
        c->nested_failures++;
        reply_u8(r, 0);
        return;
    }
    reply_u8(r, (!c->proto_v27_2 || get32(out) == 0u) ? 1u : 0u);
}

static uint32_t memdesc_alloc(struct asi_dcp_h17g_client *c)
{
    for (uint32_t id = 1; id < ASI_DCP_H17G_MAX_MEMDESC; ++id)
        if (!c->memdesc[id].used)
            return id;
    return 0;
}

static struct asi_dcp_h17g_memdesc *memdesc_get(struct asi_dcp_h17g_client *c,
                                                uint64_t id)
{
    if (id == 0 || id >= ASI_DCP_H17G_MAX_MEMDESC || !c->memdesc[id].used)
        return NULL;
    return &c->memdesc[id];
}

static void d451_allocate_buffer(struct asi_dcp_h17g_client *c,
                                 struct reply *r, const uint8_t *in,
                                 uint32_t in_len)
{
    uint64_t size, alloc, paddr = 0, dva = 0;
    void *cookie = NULL;
    uint32_t id;

    if (!need(c, r->number, in_len, 0x14))
        return;
    size = get64(in + 4);
    id = memdesc_alloc(c);
    if (size == 0 || size > (UINT64_C(1) << 40) || id == 0 ||
        c->ops.alloc_buffer == NULL)
        return; /* all-zero reply */
    alloc = ALIGN_UP(ALIGN_UP(size, 0x1000u), 0x4000u);
    if (c->ops.alloc_buffer(c->opaque, alloc, &paddr, &dva, &cookie) != 0)
        return;
    c->memdesc[id] = (struct asi_dcp_h17g_memdesc){1, 0, 0, dva, alloc, cookie};
    c->memdesc_active++;
    if (c->proto_v27_2) {
        /* v27 D451 reply is 0x14 bytes: {dva, capacity, mem_desc_id}. */
        memset(r->buf, 0, 0x14);
        if ((in[16] & 1u) == 0u) /* !dva_null */
            put64(r->buf, dva);
        if ((in[17] & 1u) == 0u) /* !capacity_null */
            put64(r->buf + 8, alloc);
        put32(r->buf + 16, id);
        reply_commit(r, r->buf, 0x14);
    } else {
        memset(r->buf, 0, 0x1c);
        put64(r->buf, paddr);
        put64(r->buf + 8, dva);
        put64(r->buf + 16, ALIGN_UP(size, 0x1000u));
        put32(r->buf + 24, id);
        reply_commit(r, r->buf, 0x1c);
    }
}

static void d452_v27_buffer_lifecycle(struct asi_dcp_h17g_client *c,
                                      struct reply *r, const uint8_t *in,
                                      uint32_t in_len)
{
    struct asi_dcp_h17g_memdesc *m;
    uint32_t status = 14u;

    if (!need(c, r->number, in_len, 8u))
        return;
    m = memdesc_get(c, get32(in));
    if (m != NULL && !m->physical)
        status = 0u;
    put32(r->buf, status);
    reply_commit(r, r->buf, 4u);
}

static void d452_map_physical(struct asi_dcp_h17g_client *c, struct reply *r,
                              const uint8_t *in, uint32_t in_len)
{
    uint64_t paddr, size, end, dva = 0;
    void *cookie = NULL;
    uint32_t id;

    if (!need(c, r->number, in_len, 0x18))
        return;
    paddr = get64(in);
    size = ALIGN_UP(get64(in + 8), 0x1000u);
    if (size == 0 || paddr > UINT64_MAX - size || c->ops.map_physical == NULL)
        return;
    end = paddr + size;
    for (unsigned int i = 0; i < ASI_DCP_H17G_REGISTER_WINDOWS; ++i) {
        const struct asi_dcp_h17g_window *w = &c->regs[i];
        if (w->length == 0 || paddr < w->base || end > w->base + w->length)
            continue;
        id = memdesc_alloc(c);
        if (id == 0 ||
            c->ops.map_physical(c->opaque, paddr, size, &dva, &cookie) != 0)
            return;
        c->memdesc[id] = (struct asi_dcp_h17g_memdesc){1, 1, 0, dva, size, cookie};
        c->memdesc_active++;
        memset(r->buf, 0, 0x14);
        put64(r->buf, dva);
        put64(r->buf + 8, size);
        put32(r->buf + 16, id);
        reply_commit(r, r->buf, 0x14);
        return;
    }
}

static void d454_release(struct asi_dcp_h17g_client *c, struct reply *r,
                         const uint8_t *in, uint32_t in_len)
{
    struct asi_dcp_h17g_memdesc *m;

    if (!need(c, r->number, in_len, 4))
        return;
    m = memdesc_get(c, get32(in));
    if (m == NULL) {
        reply_u8(r, 0);
        return;
    }
    if (m->piodma_mapped && c->ops.unmap_piodma)
        c->ops.unmap_piodma(c->opaque, m->cookie);
    if (c->ops.release)
        c->ops.release(c->opaque, m->cookie);
    memset(m, 0, sizeof(*m));
    c->memdesc_active--;
    reply_u8(r, 1);
}

static void d201_map_piodma(struct asi_dcp_h17g_client *c, struct reply *r,
                            const uint8_t *in, uint32_t in_len)
{
    uint64_t buffer;
    struct asi_dcp_h17g_memdesc *m;

    if (!need(c, r->number, in_len, 0xc))
        return;
    buffer = get64(in);
    m = memdesc_get(c, buffer);
    memset(r->buf, 0, 0x10);
    put32(r->buf, (uint32_t)buffer);
    if (m == NULL || m->physical || c->ops.map_piodma == NULL ||
        (!m->piodma_mapped &&
         c->ops.map_piodma(c->opaque, m->cookie, m->dva) != 0)) {
        c->piodma_rejects++;
        reply_commit(r, r->buf, 0x10); /* {buffer, dva 0, 0} */
        return;
    }
    m->piodma_mapped = 1;
    put64(r->buf + 4, m->dva);
    reply_commit(r, r->buf, 0x10);
}

static void d202_unmap_piodma(struct asi_dcp_h17g_client *c, struct reply *r,
                              const uint8_t *in, uint32_t in_len)
{
    struct asi_dcp_h17g_memdesc *m;

    if (!need(c, r->number, in_len, c->proto_v27_2 ? 0x18u : 0x1au))
        return;
    m = memdesc_get(c, get64(in));
    if (m && m->piodma_mapped && m->dva == get64(in + 16) &&
        c->ops.unmap_piodma) {
        c->ops.unmap_piodma(c->opaque, m->cookie);
        m->piodma_mapped = 0;
    }
}

static void prop_close(struct asi_dcp_h17g_client *c)
{
    if (c->prop && c->ops.prop_free)
        c->ops.prop_free(c->opaque, c->prop);
    c->prop = NULL;
    c->prop_length = 0;
    c->prop_open = 0;
}

static void d127_prop_start(struct asi_dcp_h17g_client *c, struct reply *r,
                            const uint8_t *in, uint32_t in_len)
{
    void *buffer = NULL;
    uint32_t length;

    if (!need(c, r->number, in_len, 4))
        return;
    length = get32(in);
    if (c->prop_open || length == 0 || length > ASI_DCP_H17G_PROP_MAX_BYTES ||
        c->ops.prop_alloc == NULL ||
        c->ops.prop_alloc(c->opaque, length, &buffer) != 0 || buffer == NULL) {
        c->prop_rejects++;
        reply_u8(r, 0);
        return;
    }
    memset(buffer, 0, length);
    c->prop = buffer;
    c->prop_length = length;
    c->prop_open = 1;
    reply_u8(r, 1);
}

static void d128_prop_chunk(struct asi_dcp_h17g_client *c, struct reply *r,
                            const uint8_t *in, uint32_t in_len)
{
    uint32_t offset, length;

    if (!need(c, r->number, in_len, 0x1008))
        return;
    offset = get32(in + 0x1000);
    length = get32(in + 0x1004);
    if (!c->prop_open || length > 0x1000 || offset > c->prop_length ||
        length > c->prop_length - offset) {
        c->prop_rejects++;
        reply_u8(r, 0);
        return;
    }
    memcpy(c->prop + offset, in, length);
    reply_u8(r, 1);
}

static bool key_is(const uint8_t *key, const char *name)
{
    size_t n = strlen(name);
    return memcmp(key, name, n) == 0 && key[n] == 0;
}

static void d129_prop_end(struct asi_dcp_h17g_client *c, struct reply *r,
                          const uint8_t *in, uint32_t in_len)
{
    bool ok;

    if (!need(c, r->number, in_len, 0x40)) {
        prop_close(c);
        return;
    }
    ok = c->prop_open && c->prop_length >= 4 && get32(c->prop) == 0xd3u;
    if (ok && key_is(in, "TimingElements")) {
        c->timing_elements_length = c->prop_length;
        if (c->proto_v27_2) {
            struct asi_dcp_iomfb_timing_catalog parsed;
            if (asi_dcp_iomfb_parse_timing_elements_for_size(
                    c->prop, c->prop_length, c->timing_match_width,
                    c->timing_match_height, &parsed) == ASI_DCP_IOMFB_OK) {
                c->timings = parsed;
                c->timings_parsed = 1u;
            }
        }
    } else if (ok && key_is(in, "DisplayAttributes")) {
        c->display_attributes_length = c->prop_length;
    }
    if (!ok)
        c->prop_rejects++;
    prop_close(c);
    reply_u8(r, ok ? 1 : 0);
}

int asi_dcp_h17g_client_init(
    struct asi_dcp_h17g_client *client, const struct asi_dcp_h17g_client_ops *ops,
    void *opaque,
    const struct asi_dcp_h17g_window regs[ASI_DCP_H17G_REGISTER_WINDOWS],
    uint64_t clock_hz)
{
    if (client == NULL || ops == NULL || ops->call == NULL || regs == NULL)
        return ASI_DCP_H17G_CLIENT_ERR_ARGUMENT;
    memset(client, 0, sizeof(*client));
    client->ops = *ops;
    client->opaque = opaque;
    memcpy(client->regs, regs, sizeof(client->regs));
    client->reg_count = ASI_DCP_H17G_REGISTER_WINDOWS;
    client->bw_scratch = regs[5].base;
    client->bw_doorbell = regs[6].base;
    client->clock_hz = clock_hz;
    client->clocks_hz[0] = clock_hz;
    client->clock_count = 1u;
    client->proto_v27_2 = 0u;
    client->brightness_scale = ASI_DCP_H17G_BRIGHTNESS_SCALE_DEFAULT;
    client->initialized = 1;
    return ASI_DCP_H17G_CLIENT_OK;
}

int asi_dcp_h17g_client_init_v27_2(
    struct asi_dcp_h17g_client *client, const struct asi_dcp_h17g_client_ops *ops,
    void *opaque,
    const struct asi_dcp_h17g_window *regs, uint32_t reg_count,
    uint64_t bw_scratch, uint64_t bw_doorbell,
    const uint64_t *clocks_hz, uint32_t clock_count,
    uint64_t dfb_region_size)
{
    if (client == NULL || ops == NULL || ops->call == NULL || regs == NULL ||
        reg_count == 0u || reg_count > ASI_DCP_H17G_REGISTER_WINDOWS ||
        (clock_count != 0u && clocks_hz == NULL) || clock_count > 2u)
        return ASI_DCP_H17G_CLIENT_ERR_ARGUMENT;
    memset(client, 0, sizeof(*client));
    client->ops = *ops;
    client->opaque = opaque;
    memcpy(client->regs, regs, reg_count * sizeof(client->regs[0]));
    client->reg_count = reg_count;
    client->bw_scratch = bw_scratch;
    client->bw_doorbell = bw_doorbell;
    client->clock_count = clock_count;
    for (uint32_t i = 0; i < clock_count; ++i)
        client->clocks_hz[i] = clocks_hz[i];
    client->clock_hz = clock_count ? clocks_hz[0] : 0u;
    client->dfb_region_size = dfb_region_size;
    client->proto_v27_2 = 1u;
    client->proto_v27_3 = 0u;
    client->brightness_scale = ASI_DCP_H17G_BRIGHTNESS_SCALE_DEFAULT;
    client->initialized = 1;
    return ASI_DCP_H17G_CLIENT_OK;
}

int asi_dcp_h17g_client_init_v27_3(
    struct asi_dcp_h17g_client *client, const struct asi_dcp_h17g_client_ops *ops,
    void *opaque,
    const struct asi_dcp_h17g_window *regs, uint32_t reg_count,
    uint64_t bw_scratch, uint64_t bw_doorbell,
    const uint64_t *clocks_hz, uint32_t clock_count,
    uint64_t dfb_region_size)
{
    int rc = asi_dcp_h17g_client_init_v27_2(client, ops, opaque, regs, reg_count,
                                            bw_scratch, bw_doorbell, clocks_hz,
                                            clock_count, dfb_region_size);
    if (rc == ASI_DCP_H17G_CLIENT_OK)
        client->proto_v27_3 = 1u;
    return rc;
}

static int client_callback_v27(struct asi_dcp_h17g_client *c,
                               unsigned int number, struct reply *r,
                               const uint8_t *in, uint32_t in_len,
                               uint8_t *out, uint32_t out_len)
{
    switch (number) {
    /* trampoline_true */
    case 1: case 107: case 108: case 109: case 110: case 111: case 112:
    case 413: case 415: case 552: case 561: case 563: case 565: case 567:
    case 569: /* set_boolean_property_v27 */
        reply_u8(r, 1);
        break;
    /* trampoline_false */
    case 121: case 122: case 601: case 602:
        reply_u8(r, 0);
        break;
    /* trampoline_zero */
    case 101: case 117: case 118: case 119: case 123:
    case 133: /* display_identity_v27: internal panel is not external X1 */
        memset(r->buf, 0, 4);
        reply_commit(r, r->buf, 4);
        break;
    case 572: /* powerUpDART: track S2R DART power-off/on requests */
        if (in_len >= 4u) {
            uint32_t on = get32(in);
            c->dart_power_events++;
            c->last_dart_power_on = on;
            if (c->ops.dart_power != NULL)
                c->ops.dart_power(c->opaque, on);
        }
        memset(r->buf, 0, 4);
        reply_commit(r, r->buf, 4);
        break;
    /* trampoline_nop */
    case 2: case 102: case 104: case 106: case 116: case 130: case 132:
    case 208: case 400: case 404: case 406: case 576: case 587: case 588:
    case 590: /* 27.2 20-byte buffer-release notification */
    case 592: case 596: case 599: case 603:
        break;
    case 0:
        nested_then_true(c, r, ASI_DCP_H17G_A037_DFB_QUERY, true);
        break;
    case 100:
        nested_then_true(c, r, ASI_DCP_H17G_A386_VI_SET_TEMPERATURE_HINT, false);
        break;
    case 206:
        nested_then_true(c, r, ASI_DCP_H17G_A131_PMU_SERVICE_MATCHED, true);
        break;
    case 207:
        nested_then_true(c, r, ASI_DCP_H17G_A132_BACKLIGHT_SERVICE_MATCHED, true);
        break;
    case 120:
        boot_chain(c, r);
        break;
    case 586:
        create_dfb_surface(c, r, in, in_len);
        break;
    case 3: /* rt_bandwidth */
        if (!need(c, number, in_len, 4) || (get32(in) & 1u))
            break;
        if (out_len >= 0x2cu) {
            /* UPPipeDCP_H13P (T6030/T6031 v27.2) expects a 0x2c-byte D003 reply
             * where +0x14 is the u32 scratch offset inside D411[4] mapped by
             * DCP ARM64 and +0x1c is the u32 slot size (8 bytes). Leaving
             * either zero on PTD-dashboard chips causes A534(0) to write 0 to
             * D411[4]+0 (PTD entry 0x000 NULL), triggering a PMP PTD abort.
             * On separate-doorbell dashboards (4-byte PMGR scratch), keep both
             * zero so firmware never issues an 8-byte store to a 4-byte reg. */
            memset(r->buf, 0, 0x2cu);
            put64(r->buf + 0x00u, c->bw_scratch);
            put64(r->buf + 0x08u, c->bw_doorbell);
            if (c->bw_doorbell == 0u && c->reg_count > 4u &&
                c->regs[4].length >= 8u && c->bw_scratch >= c->regs[4].base) {
                uint64_t delta = c->bw_scratch - c->regs[4].base;
                if (delta <= c->regs[4].length - 8u && delta <= UINT32_MAX &&
                    (delta & 7u) == 0u) {
                    put32(r->buf + 0x14u, (uint32_t)delta);
                    put32(r->buf + 0x1cu, 8u); /* scratch_size = sizeof(uint64_t) */
                }
            }
            reply_commit(r, r->buf, 0x2cu);
        } else {
            memset(r->buf, 0, 0x14u);
            put64(r->buf, c->bw_scratch);
            put64(r->buf + 8, c->bw_doorbell);
            reply_commit(r, r->buf, 0x14u);
        }
        break;
    case 6: /* set_frame_sync_props */
        memset(r->buf, 0, 0x50);
        put32(r->buf + 0x24, 0x10000);
        put32(r->buf + 0x28, 0x10000);
        put32(r->buf + 0x2c, 0x10000);
        reply_commit(r, r->buf, 0x50);
        break;
    case 113: /* CoreAnalyticsSendEvent: in/out dict passthrough (0x1004 bytes) */
        if (need(c, number, in_len, 0x1044u)) {
            uint32_t n = out_len < 0x1004u ? out_len : 0x1004u;
            if (n < 0x1004u) {
                c->short_replies++;
                c->last_short = number;
            }
            if (n)
                memcpy(out, in + 0x40u, n);
        }
        break;
    case 114: /* tiling_state_v27 (16 in -> 8 out) */
        if (!need(c, number, in_len, 0x10u))
            break;
        memset(r->buf, 0, 8u);
        memcpy(r->buf, in + 8u, 4u); /* echo value */
        if ((in[12] & 1u) == 0u) {
            uint32_t param = get32(in + 4u);
            if (param == 1u || param == 11u) {
                put32(r->buf, 0u);
                put32(r->buf + 4u, 1u);
            }
        }
        reply_commit(r, r->buf, 8u);
        break;
    case 115: /* set_tiling_state_v27 */
        memset(r->buf, 0, 4u);
        reply_commit(r, r->buf, 4u);
        break;
    case 124: /* read_edt_data */
        if (!need(c, number, in_len, 0x64u))
            break;
        memset(r->buf, 0, 0x24u);
        memcpy(r->buf, in + 0x44u, 4u);
        reply_commit(r, r->buf, 0x24u);
        break;
    case 126:
        d127_prop_start(c, r, in, in_len);
        break;
    case 127:
        d128_prop_chunk(c, r, in, in_len);
        break;
    case 128:
        d129_prop_end(c, r, in, in_len);
        break;
    case 129: /* allocate_bandwidth */
        if (!need(c, number, in_len, 0x1cu))
            break;
        memset(r->buf, 0, 0x14u);
        memcpy(r->buf, in, 16u);
        put32(r->buf + 16u, 1u);
        reply_commit(r, r->buf, 0x14u);
        break;
    case 131: /* get_external_counts_v27: all zeros on internal-only panel */
        memset(r->buf, 0, 0xcu);
        reply_commit(r, r->buf, 0xcu);
        break;
    case 201:
        d201_map_piodma(c, r, in, in_len);
        break;
    case 202:
        d202_unmap_piodma(c, r, in, in_len);
        break;
    case 204: /* ideal_screen_space_v27: 2 = P3 */
        put32(r->buf, 2u);
        reply_commit(r, r->buf, 4u);
        break;
    case 209:
        put64(r->buf, c->ops.wall_clock_ms ? c->ops.wall_clock_ms(c->opaque) : 0u);
        reply_commit(r, r->buf, 8u);
        break;
    case 300:
        if (!need(c, number, in_len, 8u))
            break;
        if ((get32(in) == 15u || get32(in) == 19u) && c->brightness_scale) {
            c->reported_nits = get32(in + 4u) / c->brightness_scale;
            c->nits_valid = 1;
            c->nits_reports++;
        }
        break;
    case 401: /* get_uint_prop: SUMP / Temperature -> 2981 (25 C in 0.1 K) */
        if (!need(c, number, in_len, 0x50u))
            break;
        memset(r->buf, 0, 0xcu);
        if (memcmp(in, "SUMP", 4) == 0 && key_is(in + 4, "Temperature")) {
            put64(r->buf, 2981u);
            r->buf[8] = 1u;
        }
        reply_commit(r, r->buf, 0xcu);
        break;
    case 408: /* getClockFrequency by provider clock index */
        if (!need(c, number, in_len, 8u))
            break;
        {
            uint32_t idx = get32(in + 4u);
            put64(r->buf, idx < c->clock_count ? c->clocks_hz[idx] : 0u);
            reply_commit(r, r->buf, 8u);
        }
        break;
    case 411: /* mapDeviceMemoryWithIndex */
        if (!need(c, number, in_len, 0x10u))
            break;
        memset(r->buf, 0, 0x1cu);
        if (get32(in + 4u) < c->reg_count) {
            const struct asi_dcp_h17g_window *w = &c->regs[get32(in + 4u)];
            put64(r->buf, w->base);
            put64(r->buf + 8, w->base);
            put64(r->buf + 16, w->length);
        } else {
            put32(r->buf + 24, 1u);
        }
        reply_commit(r, r->buf, 0x1cu);
        break;
    case 414: /* setProperty int: FMOI / Brightness_Scale */
        if (!need(c, number, in_len, 0x50u))
            break;
        if (memcmp(in, "FMOI", 4) == 0 && key_is(in + 4, "Brightness_Scale") &&
            get64(in + 0x44) != 0 && get64(in + 0x44) <= UINT32_MAX)
            c->brightness_scale = (uint32_t)get64(in + 0x44);
        reply_u8(r, 1);
        break;
    case 451:
        d451_allocate_buffer(c, r, in, in_len);
        break;
    case 452:
    case 453:
        d452_v27_buffer_lifecycle(c, r, in, in_len);
        break;
    case 454:
        d454_release(c, r, in, in_len);
        break;
    case 574: /* video_range_h17p */
        put32(r->buf, UINT32_C(0x435b0000));
        put32(r->buf + 4, 0u);
        reply_commit(r, r->buf, 8u);
        break;
    case 575: /* hotplug_gated */
        if (!need(c, number, in_len, 0x58u))
            break;
        c->hotplug_events++;
        c->hotplug_connected = get64(in);
        if (in[0x54] == 0u)
            reply_commit(r, in + 8, 0x4cu);
        break;
    case 589: /* swap_info_notify_dispatch */
        if (!need(c, number, in_len, 0xe4u))
            break;
        if (in[0xe0] == 0u)
            reply_commit(r, in, 0xe0u);
        break;
    case 594: /* swap_complete_ap_gated (0x730 in, 0 out) */
        if (!need(c, number, in_len, 4u))
            break;
        c->swap_completions++;
        c->last_swap_id = get32(in);
        if (c->ops.swap_event != NULL)
            c->ops.swap_event(c->opaque, c->last_swap_id, 1);
        break;
    case 597: /* abort_swap_ap_gated */
        if (!need(c, number, in_len, 4u))
            break;
        c->swap_aborts++;
        c->last_abort_id = get32(in);
        if (c->ops.swap_event != NULL)
            c->ops.swap_event(c->opaque, c->last_abort_id, 0);
        break;
    case 598: /* enable_backlight_message_ap_gated */
        c->backlight_enable_requests++;
        break;
    default:
        break;
    }
    return ASI_DCP_H17G_CLIENT_OK;
}

int asi_dcp_h17g_client_callback(struct asi_dcp_h17g_client *c,
                                 const char tag[4], const uint8_t *in,
                                 uint32_t in_len, uint8_t *out,
                                 uint32_t out_len)
{
    struct reply r;
    unsigned int number;

    if (c == NULL || !c->initialized || tag == NULL ||
        (in == NULL && in_len) || (out == NULL && out_len))
        return ASI_DCP_H17G_CLIENT_ERR_ARGUMENT;
    if (tag[0] != 'D' || tag[1] < '0' || tag[1] > '9' || tag[2] < '0' ||
        tag[2] > '9' || tag[3] < '0' || tag[3] > '9')
        return ASI_DCP_H17G_CLIENT_UNHANDLED;
    number = (unsigned int)(tag[1] - '0') * 100u +
             (unsigned int)(tag[2] - '0') * 10u + (unsigned int)(tag[3] - '0');
    if (c->proto_v27_2 ? !asi_dcp_v27_callback_handled(number)
                       : !asi_dcp_h17g_callback_handled(number)) {
        c->callbacks_unknown++;
        c->last_unknown = number;
        return ASI_DCP_H17G_CLIENT_UNHANDLED;
    }
    memset(&r, 0, sizeof(r));
    r.client = c;
    r.number = number;
    r.out = out;
    r.len = out_len;
    c->callbacks_handled++;
    if (c->proto_v27_2)
        return client_callback_v27(c, number, &r, in, in_len, out, out_len);

    switch (number) {
    /* trampoline_true */
    case 1: case 108: case 109: case 110: case 111: case 113: case 413:
    case 415: case 552: case 561: case 563: case 565: case 567:
    /* create_backlight_service: true for the J813 eDP panel */
    case 112:
        reply_u8(&r, 1);
        break;
    /* trampoline_false: is_dark_boot, waking_from_hibernate, isDFBAllocated */
    case 122: case 123: case 597: case 598:
        reply_u8(&r, 0);
        break;
    /* trampoline_zero */
    case 101: case 118: case 119: case 120: case 124:
        memset(r.buf, 0, 4);
        reply_commit(&r, r.buf, 4);
        break;
    case 572: /* powerUpDART */
        if (in_len >= 4u) {
            uint32_t on = get32(in);
            c->dart_power_events++;
            c->last_dart_power_on = on;
            if (c->ops.dart_power != NULL)
                c->ops.dart_power(c->opaque, on);
        }
        memset(r.buf, 0, 4);
        reply_commit(&r, r.buf, 4);
        break;
    /* trampoline_nop and H17G no-reply handlers */
    case 2: case 102: case 104: case 107: case 117: case 208: case 404:
    case 406: case 576: case 583: case 584: case 592: case 595: case 599:
    case 400: /* provider property: zero length on H17G (h17p.c:441) */
    case 401: /* get_uint_prop: no mini-LED panel on J813 */
    case 574: /* luma span: zero on H17G (h17p.c:495) */
        break;
    case 0:   /* nested A033 dfb_query (H17G A037) */
        nested_then_true(c, &r, ASI_DCP_H17G_A037_DFB_QUERY, true);
        break;
    case 100: /* nested A386; acked with no reply byte */
        nested_then_true(c, &r, ASI_DCP_H17G_A386_VI_SET_TEMPERATURE_HINT,
                         false);
        break;
    case 206:
        nested_then_true(c, &r, ASI_DCP_H17G_A131_PMU_SERVICE_MATCHED, true);
        break;
    case 207:
        nested_then_true(c, &r, ASI_DCP_H17G_A132_BACKLIGHT_SERVICE_MATCHED,
                         true);
        break;
    case 121:
        boot_chain(c, &r);
        break;
    case 582:
        create_dfb_surface(c, &r, in, in_len);
        break;
    case 3: /* rt_bandwidth: physical scratch and doorbell (h17p.c:278) */
        if (!need(c, number, in_len, 4) || (get32(in) & 1u))
            break;
        memset(r.buf, 0, 0x14);
        put64(r.buf, c->regs[5].base);
        put64(r.buf + 8, c->regs[6].base);
        reply_commit(&r, r.buf, 0x14);
        break;
    case 6: /* set_frame_sync_props: identity scale (tmpl.c:1773) */
        memset(r.buf, 0, 0x50);
        put32(r.buf + 0x24, 0x10000);
        put32(r.buf + 0x28, 0x10000);
        put32(r.buf + 0x2c, 0x10000);
        reply_commit(&r, r.buf, 0x50);
        break;
    case 114: /* CoreAnalyticsSendEvent: empty dictionary 'd' + 0x1003 zeros */
        if (out_len)
            out[0] = 0x64;
        if (out_len < 0x1004) {
            c->short_replies++;
            c->last_short = number;
        }
        break;
    case 125: /* read_edt_data: echo the default, ret 0 */
        if (!need(c, number, in_len, 0x64))
            break;
        memset(r.buf, 0, 0x21);
        memcpy(r.buf, in + 0x44, 4);
        reply_commit(&r, r.buf, 0x21);
        break;
    case 127:
        d127_prop_start(c, &r, in, in_len);
        break;
    case 128:
        d128_prop_chunk(c, &r, in, in_len);
        break;
    case 129:
        d129_prop_end(c, &r, in, in_len);
        break;
    case 130: /* allocate_bandwidth */
        if (!need(c, number, in_len, 0x22))
            break;
        memset(r.buf, 0, 0x14);
        memcpy(r.buf, in, 16);
        put32(r.buf + 16, 1);
        reply_commit(&r, r.buf, 0x14);
        break;
    case 201:
        d201_map_piodma(c, &r, in, in_len);
        break;
    case 202:
        d202_unmap_piodma(c, &r, in, in_len);
        break;
    case 209:
        put64(r.buf, c->ops.wall_clock_ms ? c->ops.wall_clock_ms(c->opaque) : 0);
        reply_commit(&r, r.buf, 8);
        break;
    case 300: /* pr_publish: NITS ids 15 and 19 on H17G */
        if (!need(c, number, in_len, 8))
            break;
        if ((get32(in) == 15 || get32(in) == 19) && c->brightness_scale) {
            c->reported_nits = get32(in + 4) / c->brightness_scale;
            c->nits_valid = 1;
            c->nits_reports++;
        }
        break;
    case 408: /* getClockFrequency */
        if (!need(c, number, in_len, 8))
            break;
        put64(r.buf, get32(in + 4) == ASI_DCP_H17G_CLOCK_REF ? c->clock_hz : 0);
        reply_commit(&r, r.buf, 8);
        break;
    case 411: /* mapDeviceMemoryWithIndex: DVA == physical address */
        if (!need(c, number, in_len, 0x10))
            break;
        memset(r.buf, 0, 0x1c);
        if (get32(in + 4) < ASI_DCP_H17G_REGISTER_WINDOWS) {
            const struct asi_dcp_h17g_window *w = &c->regs[get32(in + 4)];
            put64(r.buf, w->base);
            put64(r.buf + 8, w->base);
            put64(r.buf + 16, w->length);
        } else {
            put32(r.buf + 24, 1);
        }
        reply_commit(&r, r.buf, 0x1c);
        break;
    case 414: /* setProperty int: FMOI / Brightness_Scale */
        if (!need(c, number, in_len, 0x50))
            break;
        if (memcmp(in, "FMOI", 4) == 0 && key_is(in + 4, "Brightness_Scale") &&
            get64(in + 0x44) != 0 && get64(in + 0x44) <= UINT32_MAX)
            c->brightness_scale = (uint32_t)get64(in + 0x44);
        reply_u8(&r, 1);
        break;
    case 451:
        d451_allocate_buffer(c, &r, in, in_len);
        break;
    case 452:
        d452_map_physical(c, &r, in, in_len);
        break;
    case 454:
        d454_release(c, &r, in, in_len);
        break;
    case 575: /* hotplug_gated */
        if (!need(c, number, in_len, 0x58))
            break;
        c->hotplug_events++;
        c->hotplug_connected = get64(in);
        if (in[0x54] == 0)
            reply_commit(&r, in + 8, 0x4c);
        break;
    case 585: /* swap_info_notify_dispatch */
        if (!need(c, number, in_len, 0xe4))
            break;
        if (in[0xe0] == 0)
            reply_commit(&r, in, 0xe0);
        break;
    case 590: /* swap_complete_ap_gated */
        if (!need(c, number, in_len, 4))
            break;
        c->swap_completions++;
        c->last_swap_id = get32(in);
        if (c->ops.swap_event != NULL)
            c->ops.swap_event(c->opaque, c->last_swap_id, 1);
        break;
    case 593: /* abort_swap_ap_gated: trace only on H17G */
        if (!need(c, number, in_len, 4))
            break;
        c->swap_aborts++;
        c->last_abort_id = get32(in);
        if (c->ops.swap_event != NULL)
            c->ops.swap_event(c->opaque, c->last_abort_id, 0);
        break;
    case 594: /* enable_backlight_message_ap_gated */
        c->backlight_enable_requests++;
        break;
    default:
        break;
    }
    return ASI_DCP_H17G_CLIENT_OK;
}

int asi_dcp_h17g_client_start(struct asi_dcp_h17g_client *c)
{
    /* dcp_client_open_seq (tmpl.c:4021-4029), H17G wire tags. */
    static const enum asi_dcp_h17g_call open_seq[21] = {
        ASI_DCP_H17G_A445_GET_DFB_STATE, ASI_DCP_H17G_A411_SET_DISPLAY_DEVICE,
        ASI_DCP_H17G_A445_GET_DFB_STATE, ASI_DCP_H17G_A415_PIPE_CFG_415,
        ASI_DCP_H17G_A450_VIDEO_POWER_SAVINGS,
        ASI_DCP_H17G_A035_UPDATE_NOTIFY_CLIENTS,
        ASI_DCP_H17G_A035_UPDATE_NOTIFY_CLIENTS,
        ASI_DCP_H17G_A035_UPDATE_NOTIFY_CLIENTS,
        ASI_DCP_H17G_A035_UPDATE_NOTIFY_CLIENTS,
        ASI_DCP_H17G_A035_UPDATE_NOTIFY_CLIENTS,
        ASI_DCP_H17G_A035_UPDATE_NOTIFY_CLIENTS,
        ASI_DCP_H17G_A035_UPDATE_NOTIFY_CLIENTS,
        ASI_DCP_H17G_A035_UPDATE_NOTIFY_CLIENTS,
        ASI_DCP_H17G_A035_UPDATE_NOTIFY_CLIENTS,
        ASI_DCP_H17G_A414_PIPE_CFG_414, ASI_DCP_H17G_A478_PIPE_QUERY_478,
        ASI_DCP_H17G_A457_FIRST_CLIENT_OPEN, ASI_DCP_H17G_A474_PIPE_QUERY_474,
        ASI_DCP_H17G_A478_PIPE_QUERY_478, ASI_DCP_H17G_A476_PIPE_SET_476,
        ASI_DCP_H17G_A478_PIPE_QUERY_478,
    };
    static const uint32_t notify_clients[8] = {6, 7, 8, 10, 11, 12, 25, 26};
    uint8_t in[0x6c], out[0x10];
    uint32_t a035 = 0;

    if (c == NULL || !c->initialized)
        return ASI_DCP_H17G_CLIENT_ERR_ARGUMENT;
    if (c->start_step != 0)
        return ASI_DCP_H17G_CLIENT_ERR_STATE; /* A411 must never repeat */
    c->start_status = ASI_DCP_H17G_CLIENT_OK;

#define STEP(which, fill)                                                   \
    do {                                                                    \
        memset(in, 0, sizeof(in));                                          \
        memset(out, 0xff, sizeof(out));                                     \
        fill;                                                               \
        c->start_step++;                                                    \
        note(c, ASI_DCP_H17G_NOTE_START, c->start_step);                    \
        if (call(c, (which), in, out) != ASI_DCP_H17G_CLIENT_OK) {          \
            c->start_status = ASI_DCP_H17G_CLIENT_ERR_CALL;                 \
            return c->start_status;                                         \
        }                                                                   \
    } while (0)

    STEP(ASI_DCP_H17G_A401_START_SIGNAL, (void)0);
    STEP(ASI_DCP_H17G_A427_GET_COLOR_REMAP_MODE, put32(in, 6));
    for (unsigned int i = 0; i < 21; ++i) {
        if (open_seq[i] == ASI_DCP_H17G_A035_UPDATE_NOTIFY_CLIENTS) {
            STEP(open_seq[i], {
                if (c->proto_v27_2) {
                    /* fw27 flag form: clients[notify_clients[k]] = 1. */
                    for (uint32_t k = 0; k < a035; ++k)
                        put32(in + 4u * notify_clients[k], 1u);
                } else {
                    for (uint32_t k = 0; k < a035; ++k)
                        put32(in + 4u * k, notify_clients[k]);
                }
            });
            a035++;
        } else if (open_seq[i] == ASI_DCP_H17G_A476_PIPE_SET_476) {
            STEP(open_seq[i], put32(in, 1));
        } else {
            STEP(open_seq[i], (void)0);
        }
    }
    STEP(ASI_DCP_H17G_A412_IS_MAIN_DISPLAY, (void)0);
#undef STEP
    c->is_main_display = out[0] == 1;
    c->start_complete = 1;
    return ASI_DCP_H17G_CLIENT_OK;
}

int asi_dcp_v27_set_refresh_mode(struct asi_dcp_h17g_client *client,
                                 uint32_t target_hz, uint32_t min_vrr_16_16)
{
    const struct asi_dcp_iomfb_timing_mode *mode;
    uint8_t param_in[0x28];
    uint8_t mode_in[8];
    uint8_t out[4];
    int rc;

    if (client == NULL || !client->initialized || !client->start_complete)
        return ASI_DCP_H17G_CLIENT_ERR_ARGUMENT;
    /* Strict multi-mode v27.2 guard: never send set_digital_out_mode on
     * single-mode panels (e.g. J813) which reject it with 0x8000000b. */
    if (!client->proto_v27_2 || !client->timings_parsed ||
        client->timings.modes_seen <= 1u) {
        client->mode_switch_status = ASI_DCP_H17G_CLIENT_ERR_STATE;
        return ASI_DCP_H17G_CLIENT_ERR_STATE;
    }
    if (target_hz == 120u)
        mode = &client->timings.hz120;
    else if (target_hz == 60u)
        mode = &client->timings.hz60;
    else
        return ASI_DCP_H17G_CLIENT_ERR_ARGUMENT;
    if (!mode->valid) {
        client->mode_switch_status = ASI_DCP_H17G_CLIENT_ERR_STATE;
        return ASI_DCP_H17G_CLIENT_ERR_STATE;
    }

    /* 1. A500 set_parameter_dcp: adaptive sync param 15 (v27.2), count 3,
     * value[0] = min_vrr_16_16 (0 for fixed 120 Hz / 60 Hz). */
    memset(param_in, 0, sizeof(param_in));
    put32(param_in + 0x00u, 15u);
    put32(param_in + 0x04u, min_vrr_16_16);
    put32(param_in + 0x24u, 3u);
    memset(out, 0xff, sizeof(out));
    rc = client->ops.call(client->opaque, "A500", param_in,
                          (uint32_t)sizeof(param_in), (uint32_t)sizeof(out),
                          out);
    if (rc != 0) {
        client->mode_switch_status = ASI_DCP_H17G_CLIENT_ERR_CALL;
        client->mode_switch_ret = (uint32_t)rc;
        return ASI_DCP_H17G_CLIENT_ERR_CALL;
    }
    if (get32(out) != 0u) {
        client->mode_switch_status = ASI_DCP_H17G_CLIENT_ERR_REPLY;
        client->mode_switch_ret = get32(out);
        return ASI_DCP_H17G_CLIENT_ERR_REPLY;
    }

    /* 2. A463 set_digital_out_mode: { color_mode_id, timing_mode_id }. */
    put32(mode_in + 0u, mode->color_mode_id);
    put32(mode_in + 4u, mode->timing_mode_id);
    memset(out, 0xff, sizeof(out));
    rc = client->ops.call(client->opaque, "A463", mode_in,
                          (uint32_t)sizeof(mode_in), (uint32_t)sizeof(out),
                          out);
    if (rc != 0) {
        client->mode_switch_status = ASI_DCP_H17G_CLIENT_ERR_CALL;
        client->mode_switch_ret = (uint32_t)rc;
        return ASI_DCP_H17G_CLIENT_ERR_CALL;
    }
    client->mode_switch_ret = get32(out);
    if (client->mode_switch_ret != 0u) {
        client->mode_switch_status = ASI_DCP_H17G_CLIENT_ERR_REPLY;
        return ASI_DCP_H17G_CLIENT_ERR_REPLY;
    }

    client->mode_switch_status = ASI_DCP_H17G_CLIENT_OK;
    client->active_refresh_hz = target_hz;
    client->active_timing_fps_16_16 = mode->precise_sync_rate;
    client->active_timing_mode_id = mode->timing_mode_id;
    client->active_color_mode_id = mode->color_mode_id;
    return ASI_DCP_H17G_CLIENT_OK;
}


const struct asi_dcp_s2r_layout asi_dcp_s2r_layout_t8142 = {
    .disp_cpu = 0x10000u,
    .disp_fe = 0x318u,
    .disp_sys = 0x290u,
    .ret_ff = 0x11ccu,
    .ret_mem = 0x11f0u,
    .dcp_streams = (UINT32_C(1) << 23) | (UINT32_C(1) << 24),
    .disp_streams = (UINT32_C(1) << 0) | (UINT32_C(1) << 16),
    .pmc_dcp = 0u,
    .no_secure_port = 1u,
    .fe_first = 0u,
    .has_ps_wr_dis = 1u,
    .panel_off_only = 0u,
};

const struct asi_dcp_s2r_layout asi_dcp_s2r_layout_t6030 = {
    .disp_cpu = 0x10000u,
    .disp_fe = 0x258u,
    .disp_sys = 0x1c0u,
    .ret_ff = 0xe6cu,
    .ret_mem = 0xe90u,
    .dcp_streams = (UINT32_C(1) << 5),
    .disp_streams = (UINT32_C(1) << 0) | (UINT32_C(1) << 4),
    .pmc_dcp = 0u,
    .no_secure_port = 1u,
    .fe_first = 0u,
    .has_ps_wr_dis = 0u,
    .panel_off_only = 1u,
};

const struct asi_dcp_s2r_layout asi_dcp_s2r_layout_t6031 = {
    .disp_cpu = 0x2a0u,
    .disp_fe = 0x298u,
    .disp_sys = 0x200u,
    .ret_ff = 0xa1cu,
    .ret_mem = 0xa40u,
    .dcp_streams = (UINT32_C(1) << 5),
    .disp_streams = (UINT32_C(1) << 0) | (UINT32_C(1) << 4),
    .pmc_dcp = 0u,
    .no_secure_port = 1u,
    .fe_first = 1u,
    .has_ps_wr_dis = 0u,
    .panel_off_only = 1u,
};

/* T8132 (Apple M4: J713/J715/J604) verified from Linux sleep.c & t8132-pmgr.dtsi:
 * PMGR_PS base 0x380700000 (ps_disp_sys=+0x240, ps_disp_fe=+0x248, ps_disp_cpu=+0x10000),
 * PMGR_PWRGATE base 0x380724000 (ret_ff=+0x104c, ret_mem=+0x1070).
 * panel_off_only=1 until live Windows S2R power-down is validated on M4 hardware. */
const struct asi_dcp_s2r_layout asi_dcp_s2r_layout_t8132 = {
    .disp_cpu = 0x10000u,
    .disp_fe = 0x248u,
    .disp_sys = 0x240u,
    .ret_ff = 0x104cu,
    .ret_mem = 0x1070u,
    .dcp_streams = (UINT32_C(1) << 23) | (UINT32_C(1) << 24),
    .disp_streams = (UINT32_C(1) << 0) | (UINT32_C(1) << 16),
    .pmc_dcp = 0u,
    .no_secure_port = 1u,
    .fe_first = 0u,
    .has_ps_wr_dis = 0u,
    .panel_off_only = 1u,
};

/* T6040 (Apple M4 Pro: J614s/J616s) verified from t6040-pmgr.dtsi & live J616s ADT:
 * PMGR_PS base 0x502280000 (ps_disp_sys=+0x258, ps_disp_fe=+0x368, ps_disp_cpu=+0x10000).
 * Retention offsets (ret_ff/ret_mem) are unmeasured and left 0 (guarded before MMIO). */
const struct asi_dcp_s2r_layout asi_dcp_s2r_layout_t6040 = {
    .disp_cpu = 0x10000u,
    .disp_fe = 0x368u,
    .disp_sys = 0x258u,
    .ret_ff = 0u,
    .ret_mem = 0u,
    .dcp_streams = (UINT32_C(1) << 23),
    .disp_streams = (UINT32_C(1) << 0) | (UINT32_C(1) << 16),
    .pmc_dcp = 0u,
    .no_secure_port = 1u,
    .fe_first = 0u,
    .has_ps_wr_dis = 0u,
    .panel_off_only = 1u,
};

/* T6041 (Apple M4 Max: J614c/J616c): identical display PMGR block/offsets to T6040. */
const struct asi_dcp_s2r_layout asi_dcp_s2r_layout_t6041 = {
    .disp_cpu = 0x10000u,
    .disp_fe = 0x368u,
    .disp_sys = 0x258u,
    .ret_ff = 0u,
    .ret_mem = 0u,
    .dcp_streams = (UINT32_C(1) << 23),
    .disp_streams = (UINT32_C(1) << 0) | (UINT32_C(1) << 16),
    .pmc_dcp = 0u,
    .no_secure_port = 1u,
    .fe_first = 0u,
    .has_ps_wr_dis = 0u,
    .panel_off_only = 1u,
};

int asi_dcp_h17g_client_s2r_power(struct asi_dcp_h17g_client *client,
                                  bool on, bool named_calls, bool oob)
{
    uint8_t in8[8];
    uint8_t out8[8];
    uint8_t in4[4];
    uint8_t out4[4];
    uint8_t req[16];
    const char *power_tag;
    int rc;

    if (client == NULL || !client->initialized || client->ops.call == NULL)
        return ASI_DCP_H17G_CLIENT_ERR_ARGUMENT;
    if (oob && client->ops.call_oob == NULL)
        return ASI_DCP_H17G_CLIENT_ERR_ARGUMENT;

    if (named_calls) {
        /* Exact measured sequence (Linux PR 1941 dcp_s2r_seq):
         * A414/A464(0) -> A478/A539 x2 -> A476/A537(1) -> A478/A539 -> A412/A462 */
        memset(in8, 0, sizeof(in8));
        memset(out8, 0, sizeof(out8));
        rc = call(client, ASI_DCP_H17G_A414_PIPE_CFG_414, in8, out8);
        if (rc != ASI_DCP_H17G_CLIENT_OK)
            return rc;

        memset(out4, 0, sizeof(out4));
        rc = call(client, ASI_DCP_H17G_A478_PIPE_QUERY_478, NULL, out4);
        if (rc != ASI_DCP_H17G_CLIENT_OK)
            return rc;

        memset(out4, 0, sizeof(out4));
        rc = call(client, ASI_DCP_H17G_A478_PIPE_QUERY_478, NULL, out4);
        if (rc != ASI_DCP_H17G_CLIENT_OK)
            return rc;

        put32(in4, 1u);
        rc = call(client, ASI_DCP_H17G_A476_PIPE_SET_476, in4, NULL);
        if (rc != ASI_DCP_H17G_CLIENT_OK)
            return rc;

        memset(out4, 0, sizeof(out4));
        rc = call(client, ASI_DCP_H17G_A478_PIPE_QUERY_478, NULL, out4);
        if (rc != ASI_DCP_H17G_CLIENT_OK)
            return rc;

        memset(out4, 0, sizeof(out4));
        rc = call(client, ASI_DCP_H17G_A412_IS_MAIN_DISPLAY, NULL, out4);
        if (rc != ASI_DCP_H17G_CLIENT_OK)
            return rc;
    }

    /* Measured 16-byte set_power_state payload: u64 state, 5x 0x00, 3x 0xaa. */
    memset(req, 0, sizeof(req));
    put64(req, on ? UINT64_C(1) : UINT64_C(0));
    req[13] = 0xaau;
    req[14] = 0xaau;
    req[15] = 0xaau;
    memset(out8, 0, sizeof(out8));
    power_tag = client->proto_v27_3 ? "A535" : (client->proto_v27_2 ? "A534" : "A473");
    rc = oob ? client->ops.call_oob(client->opaque, power_tag, req,
                                    (uint32_t)sizeof(req),
                                    (uint32_t)sizeof(out8), out8)
             : client->ops.call(client->opaque, power_tag, req,
                                (uint32_t)sizeof(req),
                                (uint32_t)sizeof(out8), out8);
    return rc == 0 ? ASI_DCP_H17G_CLIENT_OK : ASI_DCP_H17G_CLIENT_ERR_CALL;
}

int asi_dcp_h17g_client_s2r_release(struct asi_dcp_h17g_client *client)
{
    uint8_t in4[4];
    const char *release_tag;
    int rc;

    if (client == NULL || !client->initialized || client->ops.call == NULL)
        return ASI_DCP_H17G_CLIENT_ERR_ARGUMENT;

    put32(in4, 0xaaaa0000u);
    release_tag = client->proto_v27_2 ? "A550" : "A500";
    rc = client->ops.call(client->opaque, release_tag, in4,
                          (uint32_t)sizeof(in4), 0u, NULL);
    return rc == 0 ? ASI_DCP_H17G_CLIENT_OK : ASI_DCP_H17G_CLIENT_ERR_CALL;
}
