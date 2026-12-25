/* SPDX-License-Identifier: MIT */
/*
 * obs-aurora-ave.c - Native OBS Studio (33.x ARM64) hardware video encoder
 * plugin backed by AppleAve.sys (Apple Silicon AVE hardware).
 *
 * Registers:
 *   - aurora_ave_h264 ("Apple Silicon Hardware H.264 Encoder")
 *   - aurora_ave_hevc ("Apple Silicon Hardware HEVC Encoder")
 */

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../AppleAveIoctl.h"

/* ---------------- Minimal OBS 33.0.3 C ABI declarations ---------------- */

#define LIBOBS_API_VER_33_0_3  ((33u << 24) | (0u << 16) | 3u)
#define MAX_AV_PLANES          8

#define OBS_ENCODER_CAP_DYN_BITRATE (1u << 2)

#define LOG_ERROR   100
#define LOG_WARNING 200
#define LOG_INFO    300

typedef struct obs_module obs_module_t;
typedef struct obs_encoder obs_encoder_t;
typedef struct obs_data obs_data_t;
typedef struct obs_properties obs_properties_t;
typedef struct obs_property obs_property_t;
typedef struct video_output video_t;
struct audio_convert_info;
struct gs_texture;

enum obs_encoder_type {
    OBS_ENCODER_AUDIO = 0,
    OBS_ENCODER_VIDEO = 1,
};

enum video_format {
    VIDEO_FORMAT_NONE = 0,
    VIDEO_FORMAT_I420 = 1,
    VIDEO_FORMAT_NV12 = 2,
};

enum video_colorspace {
    VIDEO_CS_DEFAULT = 0,
    VIDEO_CS_601 = 1,
    VIDEO_CS_709 = 2,
};

enum video_range_type {
    VIDEO_RANGE_DEFAULT = 0,
    VIDEO_RANGE_PARTIAL = 1,
    VIDEO_RANGE_FULL = 2,
};

enum obs_combo_format {
    OBS_COMBO_FORMAT_INVALID = 0,
    OBS_COMBO_FORMAT_INT = 1,
    OBS_COMBO_FORMAT_FLOAT = 2,
    OBS_COMBO_FORMAT_STRING = 3,
    OBS_COMBO_FORMAT_BOOL = 4,
};

enum obs_combo_type {
    OBS_COMBO_TYPE_INVALID = 0,
    OBS_COMBO_TYPE_EDITABLE = 1,
    OBS_COMBO_TYPE_LIST = 2,
    OBS_COMBO_TYPE_RADIO = 3,
};

struct video_output_info {
    const char *name;
    enum video_format format;
    uint32_t fps_num;
    uint32_t fps_den;
    uint32_t width;
    uint32_t height;
    size_t cache_size;
    enum video_colorspace colorspace;
    enum video_range_type range;
};

struct video_scale_info {
    enum video_format format;
    uint32_t width;
    uint32_t height;
    enum video_range_type range;
    enum video_colorspace colorspace;
};

struct encoder_frame {
    uint8_t *data[MAX_AV_PLANES];
    uint32_t linesize[MAX_AV_PLANES];
    uint32_t frames;
    int64_t pts;
};

struct encoder_packet {
    uint8_t *data;
    size_t size;
    int64_t pts;
    int64_t dts;
    int32_t timebase_num;
    int32_t timebase_den;
    enum obs_encoder_type type;
    bool keyframe;
    int64_t dts_usec;
    int64_t sys_dts_usec;
    int priority;
    int drop_priority;
    size_t track_idx;
    obs_encoder_t *encoder;
};

struct encoder_texture {
    uint32_t handle;
    struct gs_texture *tex[4];
};

struct obs_encoder_info {
    const char *id;
    enum obs_encoder_type type;
    const char *codec;
    const char *(*get_name)(void *type_data);
    void *(*create)(obs_data_t *settings, obs_encoder_t *encoder);
    void (*destroy)(void *data);
    bool (*encode)(void *data, struct encoder_frame *frame,
                   struct encoder_packet *packet, bool *received_packet);
    size_t (*get_frame_size)(void *data);
    void (*get_defaults)(obs_data_t *settings);
    obs_properties_t *(*get_properties)(void *data);
    bool (*update)(void *data, obs_data_t *settings);
    bool (*get_extra_data)(void *data, uint8_t **extra_data, size_t *size);
    bool (*get_sei_data)(void *data, uint8_t **sei_data, size_t *size);
    void (*get_audio_info)(void *data, struct audio_convert_info *info);
    void (*get_video_info)(void *data, struct video_scale_info *info);
    void *type_data;
    void (*free_type_data)(void *type_data);
    uint32_t caps;
    void (*get_defaults2)(obs_data_t *settings, void *type_data);
    obs_properties_t *(*get_properties2)(void *data, void *type_data);
    bool (*encode_texture)(void *data, uint32_t handle, int64_t pts,
                           uint64_t lock_key, uint64_t *next_key,
                           struct encoder_packet *packet, bool *received_packet);
    bool (*encode_texture2)(void *data, struct encoder_texture *texture, int64_t pts,
                            uint64_t lock_key, uint64_t *next_key,
                            struct encoder_packet *packet, bool *received_packet);
    uint32_t (*get_priming_samples)(void *data);
};

/* Imported from obs.dll */
__declspec(dllimport) void blog(int log_level, const char *format, ...);
__declspec(dllimport) void obs_register_encoder_s(const struct obs_encoder_info *info, size_t size);
__declspec(dllimport) video_t *obs_encoder_video(const obs_encoder_t *encoder);
__declspec(dllimport) uint32_t obs_encoder_get_width(const obs_encoder_t *encoder);
__declspec(dllimport) uint32_t obs_encoder_get_height(const obs_encoder_t *encoder);
__declspec(dllimport) const struct video_output_info *video_output_get_info(const video_t *video);
__declspec(dllimport) long long obs_data_get_int(obs_data_t *data, const char *name);
__declspec(dllimport) const char *obs_data_get_string(obs_data_t *data, const char *name);
__declspec(dllimport) void obs_data_set_default_int(obs_data_t *data, const char *name, long long val);
__declspec(dllimport) void obs_data_set_default_string(obs_data_t *data, const char *name, const char *val);
__declspec(dllimport) obs_properties_t *obs_properties_create(void);
__declspec(dllimport) obs_property_t *obs_properties_add_list(
    obs_properties_t *props, const char *name, const char *description,
    enum obs_combo_type type, enum obs_combo_format format);
__declspec(dllimport) obs_property_t *obs_properties_add_int(
    obs_properties_t *props, const char *name, const char *description,
    int min, int max, int step);
__declspec(dllimport) size_t obs_property_list_add_string(
    obs_property_t *p, const char *name, const char *val);

/* ---------------- Encoder context ---------------- */

struct ave_obs_enc {
    obs_encoder_t *encoder;
    uint32_t codec;
    uint32_t width;
    uint32_t height;
    uint32_t fps_num;
    uint32_t fps_den;
    uint32_t bitrate_bps;
    uint32_t pending_bitrate_bps;

    HANDLE hdev;
    AVE_OPEN_SESSION_OUT sess;

    uint8_t *extra_data;
    size_t extra_size;

    uint8_t *pkt_buf;
    size_t pkt_cap;

    uint64_t frames_encoded;
    uint64_t total_hw_us;
};

static bool ave_probe_caps(uint32_t *out_caps)
{
    *out_caps = 0;
    HANDLE h = CreateFileA(APPLE_AVE_USER_PATH, GENERIC_READ | GENERIC_WRITE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE)
        return false;
    AVE_CAPS_OUT caps;
    memset(&caps, 0, sizeof(caps));
    DWORD br = 0;
    BOOL ok = DeviceIoControl(h, IOCTL_AVE_GET_CAPS, NULL, 0, &caps, sizeof(caps), &br, NULL);
    CloseHandle(h);
    if (!ok || !caps.Ready)
        return false;
    *out_caps = caps.Capabilities;
    return true;
}

static bool ave_ensure_pkt_buf(struct ave_obs_enc *ctx, size_t need)
{
    if (need <= ctx->pkt_cap)
        return true;
    size_t cap = need + 65536u;
    uint8_t *p = (uint8_t *)realloc(ctx->pkt_buf, cap);
    if (!p)
        return false;
    ctx->pkt_buf = p;
    ctx->pkt_cap = cap;
    return true;
}

static const char *ave_h264_get_name(void *type_data)
{
    (void)type_data;
    return "Apple Silicon Hardware H.264 Encoder";
}

static const char *ave_hevc_get_name(void *type_data)
{
    (void)type_data;
    return "Apple Silicon Hardware HEVC Encoder";
}

static void ave_get_defaults_common(obs_data_t *settings, bool is_hevc)
{
    obs_data_set_default_string(settings, "rate_control", "CBR");
    obs_data_set_default_int(settings, "bitrate", 8000);
    obs_data_set_default_int(settings, "max_bitrate", 12000);
    obs_data_set_default_int(settings, "cqp", 22);
    obs_data_set_default_int(settings, "keyint_sec", 2);
    obs_data_set_default_string(settings, "profile", is_hevc ? "main" : "high");
}

static void ave_h264_get_defaults(obs_data_t *settings)
{
    ave_get_defaults_common(settings, false);
}

static void ave_hevc_get_defaults(obs_data_t *settings)
{
    ave_get_defaults_common(settings, true);
}

static obs_properties_t *ave_get_properties_common(bool is_hevc)
{
    obs_properties_t *props = obs_properties_create();
    obs_property_t *rc = obs_properties_add_list(
        props, "rate_control", "Rate Control",
        OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_STRING);
    obs_property_list_add_string(rc, "CBR", "CBR");
    obs_property_list_add_string(rc, "VBR", "VBR");
    obs_property_list_add_string(rc, "CQP", "CQP");

    obs_properties_add_int(props, "bitrate", "Bitrate (Kbps)", 500, 100000, 250);
    obs_properties_add_int(props, "max_bitrate", "Max Bitrate (Kbps, VBR)", 500, 150000, 250);
    obs_properties_add_int(props, "cqp", "CQ Level (CQP, lower = better)", 10, 48, 1);
    obs_properties_add_int(props, "keyint_sec", "Keyframe Interval (seconds)", 0, 20, 1);

    obs_property_t *prof = obs_properties_add_list(
        props, "profile", "Profile",
        OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_STRING);
    if (is_hevc) {
        obs_property_list_add_string(prof, "Main", "main");
    } else {
        obs_property_list_add_string(prof, "High", "high");
        obs_property_list_add_string(prof, "Main", "main");
        obs_property_list_add_string(prof, "Baseline", "baseline");
    }
    return props;
}

static obs_properties_t *ave_h264_get_properties(void *data)
{
    (void)data;
    return ave_get_properties_common(false);
}

static obs_properties_t *ave_hevc_get_properties(void *data)
{
    (void)data;
    return ave_get_properties_common(true);
}

static void *ave_create_common(obs_data_t *settings, obs_encoder_t *encoder, uint32_t codec)
{
    struct ave_obs_enc *ctx = (struct ave_obs_enc *)calloc(1, sizeof(*ctx));
    if (!ctx)
        return NULL;

    ctx->encoder = encoder;
    ctx->codec = codec;
    ctx->hdev = INVALID_HANDLE_VALUE;

    video_t *video = obs_encoder_video(encoder);
    const struct video_output_info *voi = video ? video_output_get_info(video) : NULL;
    ctx->width = obs_encoder_get_width(encoder);
    ctx->height = obs_encoder_get_height(encoder);
    ctx->fps_num = (voi && voi->fps_num) ? voi->fps_num : 60u;
    ctx->fps_den = (voi && voi->fps_den) ? voi->fps_den : 1u;

    const char *rc_str = obs_data_get_string(settings, "rate_control");
    long long kbps = obs_data_get_int(settings, "bitrate");
    long long max_kbps = obs_data_get_int(settings, "max_bitrate");
    long long cqp = obs_data_get_int(settings, "cqp");
    long long keyint_sec = obs_data_get_int(settings, "keyint_sec");
    const char *prof_str = obs_data_get_string(settings, "profile");

    if (kbps < 200) kbps = 8000;
    ctx->bitrate_bps = (uint32_t)(kbps * 1000LL);

    uint32_t rc_mode = APPLE_AVE_RC_CBR;
    if (rc_str && strcmp(rc_str, "VBR") == 0)
        rc_mode = APPLE_AVE_RC_VBR;
    else if (rc_str && strcmp(rc_str, "CQP") == 0)
        rc_mode = APPLE_AVE_RC_CQ;

    /* Map CQP (10..48, lower=higher quality) -> AVE quality (0..100, higher=better) */
    uint32_t quality = 70u;
    if (cqp >= 10 && cqp <= 48) {
        quality = (uint32_t)(100 - ((cqp - 10) * 100) / 38);
    }

    uint32_t fps_int = (ctx->fps_num + ctx->fps_den / 2u) / ctx->fps_den;
    if (fps_int == 0) fps_int = 60u;
    uint32_t gop = (keyint_sec > 0) ? (uint32_t)(keyint_sec * fps_int) : (fps_int * 2u);

    uint32_t profile = APPLE_AVE_PROF_AUTO;
    if (codec == APPLE_AVE_CODEC_H264) {
        if (prof_str && strcmp(prof_str, "baseline") == 0) profile = APPLE_AVE_H264_BASELINE;
        else if (prof_str && strcmp(prof_str, "main") == 0) profile = APPLE_AVE_H264_MAIN;
        else profile = APPLE_AVE_H264_HIGH;
    } else {
        profile = APPLE_AVE_HEVC_MAIN;
    }

    ctx->hdev = CreateFileA(APPLE_AVE_USER_PATH, GENERIC_READ | GENERIC_WRITE,
                            FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                            OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (ctx->hdev == INVALID_HANDLE_VALUE) {
        blog(LOG_ERROR, "[obs-aurora-ave] Failed to open %s (gle=%lu)",
             APPLE_AVE_USER_PATH, GetLastError());
        free(ctx);
        return NULL;
    }

    AVE_OPEN_SESSION_IN oin;
    memset(&oin, 0, sizeof(oin));
    oin.Codec = codec;
    oin.Width = ctx->width;
    oin.Height = ctx->height;
    oin.FpsNum = ctx->fps_num;
    oin.FpsDen = ctx->fps_den;
    oin.Bitrate = ctx->bitrate_bps;
    oin.MaxBitrate = (max_kbps > kbps) ? (uint32_t)(max_kbps * 1000LL) : 0u;
    oin.RcMode = rc_mode;
    oin.Quality = quality;
    oin.GopSize = gop;
    oin.Profile = profile;

    DWORD br = 0;
    if (!DeviceIoControl(ctx->hdev, IOCTL_AVE_OPEN_SESSION,
                         &oin, sizeof(oin), &ctx->sess, sizeof(ctx->sess), &br, NULL) ||
        ctx->sess.Status != 0u || !ctx->sess.InputUserVa || !ctx->sess.OutputUserVa) {
        blog(LOG_ERROR, "[obs-aurora-ave] IOCTL_AVE_OPEN_SESSION failed (%s %ux%u@%u/%u gle=%lu st=0x%x)",
             codec == APPLE_AVE_CODEC_HEVC ? "HEVC" : "H264",
             ctx->width, ctx->height, ctx->fps_num, ctx->fps_den,
             GetLastError(), ctx->sess.Status);
        CloseHandle(ctx->hdev);
        free(ctx);
        return NULL;
    }

    /* Probe 1 neutral gray IDR frame (3.7 ms) so get_extra_data returns HW SPS/PPS/VPS before packet 0 */
    uint8_t *in_va = (uint8_t *)(uintptr_t)ctx->sess.InputUserVa;
    memset(in_va, 16, (size_t)ctx->sess.Stride * ctx->height);
    memset(in_va + (size_t)ctx->sess.Stride * ctx->height, 128,
           (size_t)ctx->sess.Stride * (ctx->height / 2u));

    AVE_ENCODE_FRAME_IN ein;
    memset(&ein, 0, sizeof(ein));
    ein.Flags = APPLE_AVE_ENC_FORCE_KEY;
    ein.TimeoutMs = 5000u;
    AVE_ENCODE_FRAME_OUT eout;
    memset(&eout, 0, sizeof(eout));
    if (DeviceIoControl(ctx->hdev, IOCTL_AVE_ENCODE_FRAME,
                        &ein, sizeof(ein), &eout, sizeof(eout), &br, NULL) &&
        eout.Status == 0u && eout.FwStatus == 0u &&
        eout.ParamSetBytes > 0u && eout.ParamSetBytes <= eout.CodedBytes) {
        ctx->extra_data = (uint8_t *)malloc(eout.ParamSetBytes);
        if (ctx->extra_data) {
            memcpy(ctx->extra_data, (const uint8_t *)(uintptr_t)ctx->sess.OutputUserVa,
                   eout.ParamSetBytes);
            ctx->extra_size = eout.ParamSetBytes;
        }
    }

    blog(LOG_INFO, "[obs-aurora-ave] Opened Apple Silicon AVE %s session: %ux%u @ %u/%u fps, rc=%s, bitrate=%u kbps, gop=%u, stride=%u, extradata=%zuB",
         codec == APPLE_AVE_CODEC_HEVC ? "HEVC" : "H.264",
         ctx->width, ctx->height, ctx->fps_num, ctx->fps_den,
         rc_str ? rc_str : "CBR", ctx->bitrate_bps / 1000u, gop,
         ctx->sess.Stride, ctx->extra_size);
    return ctx;
}

static void *ave_h264_create(obs_data_t *settings, obs_encoder_t *encoder)
{
    return ave_create_common(settings, encoder, APPLE_AVE_CODEC_H264);
}

static void *ave_hevc_create(obs_data_t *settings, obs_encoder_t *encoder)
{
    return ave_create_common(settings, encoder, APPLE_AVE_CODEC_HEVC);
}

static void ave_destroy(void *data)
{
    struct ave_obs_enc *ctx = (struct ave_obs_enc *)data;
    if (!ctx)
        return;

    if (ctx->frames_encoded > 0) {
        double avg_us = (double)ctx->total_hw_us / (double)ctx->frames_encoded;
        double hw_fps = (ctx->total_hw_us > 0)
            ? ((double)ctx->frames_encoded * 1e6 / (double)ctx->total_hw_us) : 0.0;
        blog(LOG_INFO, "[obs-aurora-ave] Closing Apple Silicon AVE %s session: encoded=%llu frames, avg_hw=%.1f us (%.1f HW FPS)",
             ctx->codec == APPLE_AVE_CODEC_HEVC ? "HEVC" : "H.264",
             (unsigned long long)ctx->frames_encoded, avg_us, hw_fps);
    }

    if (ctx->hdev != INVALID_HANDLE_VALUE) {
        DWORD br = 0;
        DeviceIoControl(ctx->hdev, IOCTL_AVE_CLOSE_SESSION, NULL, 0, NULL, 0, &br, NULL);
        CloseHandle(ctx->hdev);
    }
    free(ctx->extra_data);
    free(ctx->pkt_buf);
    free(ctx);
}

static bool ave_update(void *data, obs_data_t *settings)
{
    struct ave_obs_enc *ctx = (struct ave_obs_enc *)data;
    if (!ctx)
        return false;
    long long kbps = obs_data_get_int(settings, "bitrate");
    if (kbps >= 200) {
        uint32_t bps = (uint32_t)(kbps * 1000LL);
        if (bps != ctx->bitrate_bps) {
            ctx->bitrate_bps = bps;
            ctx->pending_bitrate_bps = bps;
        }
    }
    return true;
}

static bool ave_encode(void *data, struct encoder_frame *frame,
                       struct encoder_packet *packet, bool *received_packet)
{
    struct ave_obs_enc *ctx = (struct ave_obs_enc *)data;
    *received_packet = false;
    if (!ctx || !frame || !frame->data[0] || !frame->data[1])
        return false;

    uint8_t *dst_y = (uint8_t *)(uintptr_t)ctx->sess.InputUserVa;
    uint32_t dst_stride = ctx->sess.Stride;
    uint8_t *dst_uv = dst_y + (size_t)dst_stride * ctx->height;

    const uint8_t *src_y = frame->data[0];
    uint32_t src_y_stride = frame->linesize[0];
    for (uint32_t y = 0; y < ctx->height; ++y) {
        memcpy(dst_y + (size_t)y * dst_stride, src_y + (size_t)y * src_y_stride, ctx->width);
    }

    if (frame->data[2] == NULL) {
        /* Native NV12 */
        const uint8_t *src_uv = frame->data[1];
        uint32_t src_uv_stride = frame->linesize[1];
        for (uint32_t y = 0; y < ctx->height / 2u; ++y) {
            memcpy(dst_uv + (size_t)y * dst_stride,
                   src_uv + (size_t)y * src_uv_stride, ctx->width);
        }
    } else {
        /* Planar I420 fallback */
        const uint8_t *src_u = frame->data[1];
        const uint8_t *src_v = frame->data[2];
        uint32_t su = frame->linesize[1];
        uint32_t sv = frame->linesize[2];
        for (uint32_t y = 0; y < ctx->height / 2u; ++y) {
            const uint8_t *ur = src_u + (size_t)y * su;
            const uint8_t *vr = src_v + (size_t)y * sv;
            uint8_t *dr = dst_uv + (size_t)y * dst_stride;
            for (uint32_t x = 0; x < ctx->width / 2u; ++x) {
                dr[2u * x + 0u] = ur[x];
                dr[2u * x + 1u] = vr[x];
            }
        }
    }

    AVE_ENCODE_FRAME_IN ein;
    memset(&ein, 0, sizeof(ein));
    ein.Bitrate = ctx->pending_bitrate_bps;
    ctx->pending_bitrate_bps = 0u;
    ein.Flags = (ctx->frames_encoded == 0u) ? APPLE_AVE_ENC_FORCE_KEY : 0u;
    ein.Pts = (uint64_t)frame->pts;
    ein.TimeoutMs = 5000u;

    AVE_ENCODE_FRAME_OUT eout;
    memset(&eout, 0, sizeof(eout));
    DWORD br = 0;
    if (!DeviceIoControl(ctx->hdev, IOCTL_AVE_ENCODE_FRAME,
                         &ein, sizeof(ein), &eout, sizeof(eout), &br, NULL) ||
        eout.Status != 0u || eout.FwStatus != 0u || eout.DartError != 0u ||
        eout.CodedBytes == 0u || eout.CodedBytes > ctx->sess.MaxCodedSize) {
        blog(LOG_ERROR, "[obs-aurora-ave] Frame encode failed: gle=%lu st=0x%x fw=0x%x dart=0x%x bytes=%u",
             GetLastError(), eout.Status, eout.FwStatus, eout.DartError, eout.CodedBytes);
        return false;
    }

    const uint8_t *coded = (const uint8_t *)(uintptr_t)ctx->sess.OutputUserVa;
    bool prepend_hdr = (eout.IsKeyframe != 0u && eout.ParamSetBytes == 0u && ctx->extra_data != NULL);
    size_t total = eout.CodedBytes + (prepend_hdr ? ctx->extra_size : 0u);
    if (!ave_ensure_pkt_buf(ctx, total))
        return false;

    if (prepend_hdr) {
        memcpy(ctx->pkt_buf, ctx->extra_data, ctx->extra_size);
        memcpy(ctx->pkt_buf + ctx->extra_size, coded, eout.CodedBytes);
    } else {
        memcpy(ctx->pkt_buf, coded, eout.CodedBytes);
    }

    packet->data = ctx->pkt_buf;
    packet->size = total;
    packet->pts = frame->pts;
    packet->dts = frame->pts;
    packet->type = OBS_ENCODER_VIDEO;
    packet->keyframe = (eout.IsKeyframe != 0u);
    *received_packet = true;

    ctx->frames_encoded++;
    ctx->total_hw_us += eout.ElapsedUs;
    return true;
}

static bool ave_get_extra_data(void *data, uint8_t **extra_data, size_t *size)
{
    struct ave_obs_enc *ctx = (struct ave_obs_enc *)data;
    if (!ctx || !ctx->extra_data || ctx->extra_size == 0)
        return false;
    *extra_data = ctx->extra_data;
    *size = ctx->extra_size;
    return true;
}

static void ave_get_video_info(void *data, struct video_scale_info *info)
{
    (void)data;
    info->format = VIDEO_FORMAT_NV12;
}

static struct obs_encoder_info g_ave_h264_info = {
    .id             = "aurora_ave_h264",
    .type           = OBS_ENCODER_VIDEO,
    .codec          = "h264",
    .get_name       = ave_h264_get_name,
    .create         = ave_h264_create,
    .destroy        = ave_destroy,
    .encode         = ave_encode,
    .get_defaults   = ave_h264_get_defaults,
    .get_properties = ave_h264_get_properties,
    .update         = ave_update,
    .get_extra_data = ave_get_extra_data,
    .get_video_info = ave_get_video_info,
    .caps           = OBS_ENCODER_CAP_DYN_BITRATE,
};

static struct obs_encoder_info g_ave_hevc_info = {
    .id             = "aurora_ave_hevc",
    .type           = OBS_ENCODER_VIDEO,
    .codec          = "hevc",
    .get_name       = ave_hevc_get_name,
    .create         = ave_hevc_create,
    .destroy        = ave_destroy,
    .encode         = ave_encode,
    .get_defaults   = ave_hevc_get_defaults,
    .get_properties = ave_hevc_get_properties,
    .update         = ave_update,
    .get_extra_data = ave_get_extra_data,
    .get_video_info = ave_get_video_info,
    .caps           = OBS_ENCODER_CAP_DYN_BITRATE,
};

/* ---------------- OBS Module Exports ---------------- */

static obs_module_t *g_obs_module = NULL;

__declspec(dllexport) void obs_module_set_pointer(obs_module_t *module)
{
    g_obs_module = module;
}

__declspec(dllexport) uint32_t obs_module_ver(void)
{
    return LIBOBS_API_VER_33_0_3;
}

__declspec(dllexport) const char *obs_module_name(void)
{
    return "Apple Silicon AVE Hardware Encoder";
}

__declspec(dllexport) const char *obs_module_description(void)
{
    return "Hardware H.264 and HEVC video encoder backed by Apple Silicon AVE (AppleAve.sys)";
}

__declspec(dllexport) const char *obs_module_author(void)
{
    return "Aurora Silicon";
}

__declspec(dllexport) bool obs_module_load(void)
{
    uint32_t caps = 0;
    if (!ave_probe_caps(&caps)) {
        blog(LOG_WARNING, "[obs-aurora-ave] \\\\.\\AppleAve not ready; skipping Apple Silicon AVE encoders");
        return true;
    }
    if (caps & APPLE_AVE_CAP_H264) {
        obs_register_encoder_s(&g_ave_h264_info, sizeof(g_ave_h264_info));
        blog(LOG_INFO, "[obs-aurora-ave] Registered encoder: aurora_ave_h264 (Apple Silicon Hardware H.264 Encoder)");
    }
    if (caps & APPLE_AVE_CAP_HEVC) {
        obs_register_encoder_s(&g_ave_hevc_info, sizeof(g_ave_hevc_info));
        blog(LOG_INFO, "[obs-aurora-ave] Registered encoder: aurora_ave_hevc (Apple Silicon Hardware HEVC Encoder)");
    }
    return true;
}

__declspec(dllexport) void obs_module_unload(void)
{
    (void)g_obs_module;
}
