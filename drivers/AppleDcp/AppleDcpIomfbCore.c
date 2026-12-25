/* SPDX-License-Identifier: MIT */
#include "AppleDcpIomfbCore.h"

#include <string.h>

/*
 * ============================================================================
 * Little-endian field access with explicit bounds.
 *
 * The dcpep runtime hands us the callback's input region and a pre-zeroed
 * output region, each with its length taken from the 12-byte packet header.
 * Asahi trusts those lengths outright (iomfb.c:281-283 "TODO: verify that
 * in_len and out_len match our prototypes ... for now just clear the out
 * data").  We do not: a write past output_len would corrupt an adjacent
 * shared-memory packet, so every store is guarded and an undersized region
 * is recorded and declined rather than truncated.
 * ============================================================================
 */

static bool rd_u32(const uint8_t *in, uint32_t in_len, uint32_t off,
                   uint32_t *out)
{
    if ((uint64_t)off + 4u > in_len)
        return false;
    *out = (uint32_t)in[off] | ((uint32_t)in[off + 1] << 8) |
           ((uint32_t)in[off + 2] << 16) | ((uint32_t)in[off + 3] << 24);
    return true;
}

static bool rd_u64(const uint8_t *in, uint32_t in_len, uint32_t off,
                   uint64_t *out)
{
    uint32_t lo;
    uint32_t hi;

    if (!rd_u32(in, in_len, off, &lo) || !rd_u32(in, in_len, off + 4u, &hi))
        return false;
    *out = (uint64_t)lo | ((uint64_t)hi << 32);
    return true;
}

static bool wr_u8(uint8_t *out, uint32_t out_len, uint32_t off, uint8_t v)
{
    if ((uint64_t)off + 1u > out_len)
        return false;
    out[off] = v;
    return true;
}

static bool wr_u32(uint8_t *out, uint32_t out_len, uint32_t off, uint32_t v)
{
    if ((uint64_t)off + 4u > out_len)
        return false;
    out[off] = (uint8_t)(v & 0xffu);
    out[off + 1] = (uint8_t)((v >> 8) & 0xffu);
    out[off + 2] = (uint8_t)((v >> 16) & 0xffu);
    out[off + 3] = (uint8_t)((v >> 24) & 0xffu);
    return true;
}

static bool wr_u64(uint8_t *out, uint32_t out_len, uint32_t off, uint64_t v)
{
    return wr_u32(out, out_len, off, (uint32_t)(v & 0xffffffffu)) &&
           wr_u32(out, out_len, off + 4u, (uint32_t)(v >> 32));
}

/* ---- DCP property dictionaries ----
 *
 * This is the allocation-free subset of Asahi's parser.c needed for the
 * TimingElements catalog.  DCP tags are aligned little-endian words:
 * size[23:0], type[28:24], padding[30:29], last[31].  Unknown values are
 * skipped structurally so new firmware keys do not change mode selection.
 */

#define IOMFB_PROPERTY_HEADER UINT32_C(0xd3)
#define IOMFB_PROPERTY_MAX_DEPTH 16u
#define IOMFB_J414S_WIDTH 3024u
#define IOMFB_J414S_HEIGHT 1964u

enum iomfb_property_type {
    IOMFB_PROPERTY_DICTIONARY = 1,
    IOMFB_PROPERTY_ARRAY = 2,
    IOMFB_PROPERTY_INT64 = 4,
    IOMFB_PROPERTY_STRING = 9,
    IOMFB_PROPERTY_BLOB = 10,
    IOMFB_PROPERTY_BOOL = 11,
};

struct iomfb_property_ctx {
    const uint8_t *data;
    size_t length;
    size_t position;
    size_t nodes;
    size_t node_limit;
};

struct iomfb_property_tag {
    uint32_t size;
    uint8_t type;
};

struct iomfb_property_string {
    const uint8_t *data;
    uint32_t length;
};

struct iomfb_dimension_value {
    uint64_t active;
    uint64_t total;
    uint64_t front_porch;
    uint64_t sync_width;
    uint64_t precise_sync_rate;
    uint8_t fields;
};

struct iomfb_color_value {
    uint64_t colorimetry;
    uint64_t depth;
    uint64_t dynamic_range;
    uint64_t eotf;
    uint64_t id;
    uint64_t pixel_encoding;
    uint64_t score;
    uint8_t is_virtual;
    uint8_t fields;
    uint8_t valid;
};

static bool iomfb_property_take(struct iomfb_property_ctx *ctx, size_t count,
                                const uint8_t **data)
{
    if (ctx->position > ctx->length || count > ctx->length - ctx->position)
        return false;
    if (data != NULL)
        *data = ctx->data + ctx->position;
    ctx->position += count;
    return true;
}

static bool iomfb_property_tag(struct iomfb_property_ctx *ctx,
                               struct iomfb_property_tag *tag)
{
    const uint8_t *bytes;
    uint32_t raw;
    size_t aligned;

    if (ctx->position > SIZE_MAX - 3u)
        return false;
    aligned = (ctx->position + 3u) & ~(size_t)3u;
    if (aligned > ctx->length)
        return false;
    ctx->position = aligned;
    if (!iomfb_property_take(ctx, 4u, &bytes))
        return false;
    raw = (uint32_t)bytes[0] | ((uint32_t)bytes[1] << 8) |
          ((uint32_t)bytes[2] << 16) | ((uint32_t)bytes[3] << 24);
    if ((raw & UINT32_C(0x60000000)) != 0u ||
        ++ctx->nodes > ctx->node_limit) {
        return false;
    }
    tag->size = raw & UINT32_C(0x00ffffff);
    tag->type = (uint8_t)((raw >> 24) & UINT32_C(0x1f));
    return true;
}

static bool iomfb_property_tag_type(struct iomfb_property_ctx *ctx,
                                    uint8_t type,
                                    struct iomfb_property_tag *tag)
{
    return iomfb_property_tag(ctx, tag) && tag->type == type;
}

static bool iomfb_property_skip(struct iomfb_property_ctx *ctx)
{
    uint32_t pending[IOMFB_PROPERTY_MAX_DEPTH + 1u];
    unsigned int depth = 0u;

    pending[0] = 1u;
    for (;;) {
        struct iomfb_property_tag tag;
        uint32_t children = 0u;

        while (pending[depth] == 0u) {
            if (depth == 0u)
                return true;
            depth--;
        }
        pending[depth]--;
        if (!iomfb_property_tag(ctx, &tag))
            return false;
        switch (tag.type) {
        case IOMFB_PROPERTY_DICTIONARY:
            children = tag.size * 2u;
            break;
        case IOMFB_PROPERTY_ARRAY:
            children = tag.size;
            break;
        case IOMFB_PROPERTY_INT64:
            if (!iomfb_property_take(ctx, 8u, NULL))
                return false;
            break;
        case IOMFB_PROPERTY_STRING:
        case IOMFB_PROPERTY_BLOB:
            if (!iomfb_property_take(ctx, tag.size, NULL))
                return false;
            break;
        case IOMFB_PROPERTY_BOOL:
            break;
        default:
            return false;
        }
        if (children != 0u) {
            if (depth == IOMFB_PROPERTY_MAX_DEPTH)
                return false;
            pending[++depth] = children;
        }
    }
}

static bool iomfb_property_string(struct iomfb_property_ctx *ctx,
                                  struct iomfb_property_string *string)
{
    struct iomfb_property_tag tag;

    if (!iomfb_property_tag_type(ctx, IOMFB_PROPERTY_STRING, &tag))
        return false;
    string->length = tag.size;
    return iomfb_property_take(ctx, tag.size, &string->data);
}

static bool iomfb_property_key_is(const struct iomfb_property_string *key,
                                  const char *name)
{
    size_t length = strlen(name);

    return length == key->length && memcmp(key->data, name, length) == 0;
}

static bool iomfb_property_u64(struct iomfb_property_ctx *ctx, uint64_t *value)
{
    struct iomfb_property_tag tag;
    const uint8_t *bytes;
    uint64_t result = 0u;
    unsigned int i;

    if (!iomfb_property_tag_type(ctx, IOMFB_PROPERTY_INT64, &tag) ||
        !iomfb_property_take(ctx, 8u, &bytes)) {
        return false;
    }
    for (i = 0u; i < 8u; i++)
        result |= (uint64_t)bytes[i] << (i * 8u);
    *value = result;
    return true;
}

static bool iomfb_property_bool(struct iomfb_property_ctx *ctx, bool *value)
{
    struct iomfb_property_tag tag;

    if (!iomfb_property_tag_type(ctx, IOMFB_PROPERTY_BOOL, &tag))
        return false;
    *value = tag.size != 0u;
    return true;
}

static bool iomfb_property_container(struct iomfb_property_ctx *ctx,
                                     uint8_t type, uint32_t *count)
{
    struct iomfb_property_tag tag;

    if (!iomfb_property_tag_type(ctx, type, &tag))
        return false;
    *count = tag.size;
    return true;
}

#define IOMFB_DIM_ACTIVE 0x01u
#define IOMFB_DIM_TOTAL 0x02u
#define IOMFB_DIM_FRONT 0x04u
#define IOMFB_DIM_SYNC 0x08u
#define IOMFB_DIM_RATE 0x10u
#define IOMFB_DIM_ALL 0x1fu

static bool iomfb_parse_dimension(struct iomfb_property_ctx *ctx,
                                  struct iomfb_dimension_value *dimension)
{
    uint32_t count;
    uint32_t i;

    memset(dimension, 0, sizeof(*dimension));
    if (!iomfb_property_container(ctx, IOMFB_PROPERTY_DICTIONARY, &count))
        return false;
    for (i = 0u; i < count; i++) {
        struct iomfb_property_string key;

        if (!iomfb_property_string(ctx, &key))
            return false;
        if (iomfb_property_key_is(&key, "Active")) {
            if (!iomfb_property_u64(ctx, &dimension->active))
                return false;
            dimension->fields |= IOMFB_DIM_ACTIVE;
        } else if (iomfb_property_key_is(&key, "Total")) {
            if (!iomfb_property_u64(ctx, &dimension->total))
                return false;
            dimension->fields |= IOMFB_DIM_TOTAL;
        } else if (iomfb_property_key_is(&key, "FrontPorch")) {
            if (!iomfb_property_u64(ctx, &dimension->front_porch))
                return false;
            dimension->fields |= IOMFB_DIM_FRONT;
        } else if (iomfb_property_key_is(&key, "SyncWidth")) {
            if (!iomfb_property_u64(ctx, &dimension->sync_width))
                return false;
            dimension->fields |= IOMFB_DIM_SYNC;
        } else if (iomfb_property_key_is(&key, "PreciseSyncRate")) {
            if (!iomfb_property_u64(ctx, &dimension->precise_sync_rate))
                return false;
            dimension->fields |= IOMFB_DIM_RATE;
        } else if (!iomfb_property_skip(ctx)) {
            return false;
        }
    }
    return true;
}

#define IOMFB_COLOR_COLORIMETRY 0x01u
#define IOMFB_COLOR_DEPTH 0x02u
#define IOMFB_COLOR_RANGE 0x04u
#define IOMFB_COLOR_EOTF 0x08u
#define IOMFB_COLOR_ID 0x10u
#define IOMFB_COLOR_VIRTUAL 0x20u
#define IOMFB_COLOR_ENCODING 0x40u
#define IOMFB_COLOR_SCORE 0x80u
#define IOMFB_COLOR_ALL 0xffu

static bool iomfb_parse_color_modes_ex(struct iomfb_property_ctx *ctx,
                                       struct iomfb_color_value *best,
                                       bool relaxed_v27)
{
    uint32_t count;
    uint32_t i;

    memset(best, 0, sizeof(*best));
    if (!iomfb_property_container(ctx, IOMFB_PROPERTY_ARRAY, &count))
        return false;
    for (i = 0u; i < count; i++) {
        struct iomfb_color_value color;
        uint32_t pairs;
        uint32_t pair;

        memset(&color, 0, sizeof(color));
        color.is_virtual = (uint8_t)(relaxed_v27 ? 0u : 1u);
        if (!iomfb_property_container(ctx, IOMFB_PROPERTY_DICTIONARY, &pairs))
            return false;
        for (pair = 0u; pair < pairs; pair++) {
            struct iomfb_property_string key;
            bool flag;

            if (!iomfb_property_string(ctx, &key))
                return false;
            if (iomfb_property_key_is(&key, "Colorimetry")) {
                if (!iomfb_property_u64(ctx, &color.colorimetry))
                    return false;
                color.fields |= IOMFB_COLOR_COLORIMETRY;
            } else if (iomfb_property_key_is(&key, "Depth")) {
                if (!iomfb_property_u64(ctx, &color.depth))
                    return false;
                color.fields |= IOMFB_COLOR_DEPTH;
            } else if (iomfb_property_key_is(&key, "DynamicRange")) {
                if (!iomfb_property_u64(ctx, &color.dynamic_range))
                    return false;
                color.fields |= IOMFB_COLOR_RANGE;
            } else if (iomfb_property_key_is(&key, "EOTF")) {
                if (!iomfb_property_u64(ctx, &color.eotf))
                    return false;
                color.fields |= IOMFB_COLOR_EOTF;
            } else if (iomfb_property_key_is(&key, "ID")) {
                if (!iomfb_property_u64(ctx, &color.id))
                    return false;
                color.fields |= IOMFB_COLOR_ID;
            } else if (iomfb_property_key_is(&key, "IsVirtual")) {
                if (!iomfb_property_bool(ctx, &flag))
                    return false;
                color.is_virtual = flag ? 1u : 0u;
                color.fields |= IOMFB_COLOR_VIRTUAL;
            } else if (iomfb_property_key_is(&key, "PixelEncoding")) {
                if (!iomfb_property_u64(ctx, &color.pixel_encoding))
                    return false;
                color.fields |= IOMFB_COLOR_ENCODING;
            } else if (iomfb_property_key_is(&key, "Score")) {
                if (!iomfb_property_u64(ctx, &color.score))
                    return false;
                color.fields |= IOMFB_COLOR_SCORE;
            } else if (!iomfb_property_skip(ctx)) {
                return false;
            }
        }

        /* Asahi validates the enum ranges before considering a color and
         * chooses the highest-score nonvirtual SDR RGB mode at <= 10 bpc
         * (up to 12 bpc and optional IsVirtual on firmware 27.2 panels). */
        uint8_t required_fields = relaxed_v27
                                      ? (uint8_t)(IOMFB_COLOR_ALL & ~IOMFB_COLOR_VIRTUAL)
                                      : IOMFB_COLOR_ALL;
        uint64_t max_colorimetry = relaxed_v27 ? 32u : 17u;
        uint64_t max_depth = relaxed_v27 ? 12u : 10u;
        if ((color.fields & required_fields) != required_fields || color.is_virtual ||
            color.colorimetry >= max_colorimetry || color.depth < 8u ||
            color.depth > max_depth || color.dynamic_range >= 2u ||
            color.eotf != 0u || color.pixel_encoding != 0u ||
            color.id > UINT32_MAX || color.score > INT64_MAX) {
            continue;
        }
        color.valid = 1u;
        if (!best->valid || color.score > best->score)
            *best = color;
    }
    return true;
}

static bool iomfb_dimension_valid(const struct iomfb_dimension_value *dimension,
                                  bool vertical)
{
    uint64_t blank;
    uint8_t required = vertical ? IOMFB_DIM_ALL
                                : (uint8_t)(IOMFB_DIM_ALL & ~IOMFB_DIM_RATE);

    if ((dimension->fields & required) != required || dimension->active == 0u ||
        dimension->active > UINT32_MAX || dimension->total > UINT32_MAX ||
        dimension->front_porch > UINT32_MAX ||
        dimension->sync_width > UINT32_MAX ||
        dimension->total < dimension->active) {
        return false;
    }
    blank = dimension->total - dimension->active;
    if (dimension->front_porch > blank ||
        dimension->sync_width > blank - dimension->front_porch) {
        return false;
    }
    if (vertical && (dimension->precise_sync_rate == 0u ||
                     dimension->precise_sync_rate > UINT32_MAX)) {
        return false;
    }
    return !vertical || dimension->precise_sync_rate <= (1000u << 16);
}

static unsigned int iomfb_rate_class(uint32_t rate)
{
    uint64_t rate64 = rate;
    uint64_t hz60 = UINT64_C(60) << 16;
    uint64_t hz120 = UINT64_C(120) << 16;
    /* The observed J414s 120 Hz entry is 0x0078001f.  Keep the same 0.125 Hz
     * window as AppleDisplayModeCore rather than requiring integer equality. */
    uint64_t tolerance = UINT64_C(0x2000);

    if (rate64 >= hz60 - tolerance && rate64 <= hz60 + tolerance)
        return 60u;
    if (rate64 >= hz120 - tolerance && rate64 <= hz120 + tolerance)
        return 120u;
    return 0u;
}

static bool iomfb_parse_timing_mode(
    struct iomfb_property_ctx *ctx, uint32_t active_width,
    uint32_t active_height, bool relaxed_v27,
    struct asi_dcp_iomfb_timing_mode *mode, bool *candidate)
{
    struct iomfb_dimension_value horizontal;
    struct iomfb_dimension_value vertical;
    struct iomfb_color_value color;
    uint64_t id = 0u;
    uint64_t score = 0u;
    uint64_t min_vrr = 0u;
    uint64_t max_vrr = 0u;
    uint32_t count;
    uint32_t i;
    uint8_t fields = 0u;
    bool is_virtual = false;

    memset(&horizontal, 0, sizeof(horizontal));
    memset(&vertical, 0, sizeof(vertical));
    memset(&color, 0, sizeof(color));
    memset(mode, 0, sizeof(*mode));
    *candidate = false;
    if (!iomfb_property_container(ctx, IOMFB_PROPERTY_DICTIONARY, &count))
        return false;
    for (i = 0u; i < count; i++) {
        struct iomfb_property_string key;
        bool flag;

        if (!iomfb_property_string(ctx, &key))
            return false;
        if (iomfb_property_key_is(&key, "HorizontalAttributes")) {
            if (!iomfb_parse_dimension(ctx, &horizontal))
                return false;
            fields |= 0x01u;
        } else if (iomfb_property_key_is(&key, "VerticalAttributes")) {
            if (!iomfb_parse_dimension(ctx, &vertical))
                return false;
            fields |= 0x02u;
        } else if (iomfb_property_key_is(&key,
                                          "MinimumVariableRefreshRate")) {
            if (!iomfb_property_u64(ctx, &min_vrr))
                return false;
            fields |= 0x04u;
        } else if (iomfb_property_key_is(&key,
                                          "MaximumVariableRefreshRate")) {
            if (!iomfb_property_u64(ctx, &max_vrr))
                return false;
            fields |= 0x08u;
        } else if (iomfb_property_key_is(&key, "ColorModes")) {
            if (!iomfb_parse_color_modes_ex(ctx, &color, relaxed_v27))
                return false;
            fields |= 0x10u;
        } else if (iomfb_property_key_is(&key, "ID")) {
            if (!iomfb_property_u64(ctx, &id))
                return false;
            fields |= 0x20u;
        } else if (iomfb_property_key_is(&key, "IsVirtual")) {
            if (!iomfb_property_bool(ctx, &flag))
                return false;
            is_virtual = flag;
            fields |= 0x40u;
        } else if (iomfb_property_key_is(&key, "Score")) {
            if (!iomfb_property_u64(ctx, &score))
                return false;
            fields |= 0x80u;
        } else if (!iomfb_property_skip(ctx)) {
            return false;
        }
    }

    /* IsVirtual defaults false in Asahi.  The other fields have to exist so
     * malformed catalog entries cannot leak uninitialized timing IDs into
     * A412/A463.  Min/max VRR are optional and only retained as a valid pair. */
    if ((fields & UINT8_C(0xb3)) != UINT8_C(0xb3) || is_virtual ||
        !iomfb_dimension_valid(&horizontal, false) ||
        !iomfb_dimension_valid(&vertical, true) || !color.valid ||
        id > UINT32_MAX || score > INT64_MAX ||
        (active_width != 0u && horizontal.active != active_width) ||
        (active_height != 0u && vertical.active != active_height)) {
        return true;
    }
    if ((fields & 0x0cu) != 0u) {
        if ((fields & 0x0cu) != 0x0cu || min_vrr > UINT32_MAX ||
            max_vrr > UINT32_MAX || (min_vrr != 0u && max_vrr != 0u &&
                                     min_vrr > max_vrr)) {
            return true;
        }
    }
    mode->timing_mode_id = (uint32_t)id;
    mode->color_mode_id = (uint32_t)color.id;
    mode->timing_score = score;
    mode->color_score = color.score;
    mode->h_active = (uint32_t)horizontal.active;
    mode->h_total = (uint32_t)horizontal.total;
    mode->h_front_porch = (uint32_t)horizontal.front_porch;
    mode->h_sync_width = (uint32_t)horizontal.sync_width;
    mode->v_active = (uint32_t)vertical.active;
    mode->v_total = (uint32_t)vertical.total;
    mode->v_front_porch = (uint32_t)vertical.front_porch;
    mode->v_sync_width = (uint32_t)vertical.sync_width;
    mode->precise_sync_rate = (uint32_t)vertical.precise_sync_rate;
    if (min_vrr != 0u && max_vrr != 0u) {
        mode->min_vrr = (uint32_t)min_vrr;
        mode->max_vrr = (uint32_t)max_vrr;
    }
    mode->valid = 1u;
    *candidate = true;
    return true;
}

static int parse_timing_elements_internal(
    const uint8_t *data, size_t data_len,
    uint32_t active_width, uint32_t active_height, bool relaxed_v27,
    struct asi_dcp_iomfb_timing_catalog *result)
{
    struct asi_dcp_iomfb_timing_catalog parsed;
    struct iomfb_property_ctx ctx;
    uint32_t count;
    uint32_t header;
    uint32_t i;

    if (data == NULL || result == NULL || data_len < 8u)
        return ASI_DCP_IOMFB_ERR_ARGUMENT;
    memset(&parsed, 0, sizeof(parsed));
    header = (uint32_t)data[0] | ((uint32_t)data[1] << 8) |
             ((uint32_t)data[2] << 16) | ((uint32_t)data[3] << 24);
    if (header != IOMFB_PROPERTY_HEADER)
        return ASI_DCP_IOMFB_ERR_PROPERTY;
    ctx.data = data;
    ctx.length = data_len;
    ctx.position = 4u;
    ctx.nodes = 0u;
    ctx.node_limit = data_len / 4u + 1u;
    if (!iomfb_property_container(&ctx, IOMFB_PROPERTY_ARRAY, &count))
        return ASI_DCP_IOMFB_ERR_PROPERTY;
    for (i = 0u; i < count; i++) {
        struct asi_dcp_iomfb_timing_mode mode;
        struct asi_dcp_iomfb_timing_mode *slot;
        unsigned int rate;
        bool candidate;

        if (!iomfb_parse_timing_mode(&ctx, active_width, active_height,
                                     relaxed_v27, &mode, &candidate))
            return ASI_DCP_IOMFB_ERR_PROPERTY;
        parsed.modes_seen++;
        if (!candidate) {
            parsed.modes_rejected++;
            continue;
        }
        rate = iomfb_rate_class(mode.precise_sync_rate);
        if (rate == 60u) {
            slot = &parsed.hz60;
        } else if (rate == 120u) {
            slot = &parsed.hz120;
            mode.use_swap_timestamps = 1u;
        } else {
            parsed.modes_rejected++;
            continue;
        }
        /* Asahi uses strict score comparison, so equal-score duplicates keep
         * the first catalog entry. */
        if (!slot->valid || mode.timing_score > slot->timing_score)
            *slot = mode;
    }
    parsed.complete = parsed.hz60.valid && parsed.hz120.valid ? 1u : 0u;
    *result = parsed;
    return ASI_DCP_IOMFB_OK;
}

int asi_dcp_iomfb_parse_timing_elements(
    const uint8_t *data, size_t data_len,
    struct asi_dcp_iomfb_timing_catalog *result)
{
    return parse_timing_elements_internal(
        data, data_len, IOMFB_J414S_WIDTH, IOMFB_J414S_HEIGHT, false, result);
}

int asi_dcp_iomfb_parse_timing_elements_for_size(
    const uint8_t *data, size_t data_len,
    uint32_t active_width, uint32_t active_height,
    struct asi_dcp_iomfb_timing_catalog *result)
{
    return parse_timing_elements_internal(
        data, data_len, active_width, active_height, true, result);
}

/* ---- Method-tag table (the version gate) ----
 *
 * Column V13_5 is ipc.py's `else:` (V >= V13_5) branch; column V12_3 is the
 * `if Ver.check("V < V13_5")` branch.  A stray -1 here would be a wrong
 * firmware number silently calling the wrong method, which is the exact bug
 * this table exists to make impossible; the host test enumerates every row.
 */
struct iomfb_tag_row {
    uint16_t v13_5; /* method number for V >= V13_5, or 0xFFFF if absent */
    uint16_t v12_3; /* method number for V < V13_5,  or 0xFFFF if absent */
};

#define IOMFB_TAG_ABSENT 0xFFFFu

static const struct iomfb_tag_row g_tag_rows[ASI_DCP_IOMFB_METHOD_COUNT] = {
    /* LATE_INIT_SIGNAL       */ {0u, 0u},     /* A000 both (ipc.py:595) */
    /* SETUP_VIDEO_LIMITS      */ {29u, 29u},   /* A029 both (ipc.py:596) */
    /* UPDATE_NOTIFY_CLIENTS    */ {34u, 34u},   /* A034 both (ipc.py:597) */
    /* PMU_SERVICE_MATCHED      */ {131u, 131u}, /* A131 both (ipc.py:695) */
    /* BACKLIGHT_SERVICE_MATCHED*/ {132u, 132u}, /* A132 both (ipc.py:696) */
    /* SET_CREATE_DFB           */ {373u, 357u}, /* A373/A357 (ipc.py:620,617) */
    /* VI_SET_TEMPERATURE_HINT  */ {374u, 358u}, /* A374/A358 (ipc.py:621,618) */
    /* START_SIGNAL             */ {401u, 401u}, /* A401 both (ipc.py:749) */
    /* IS_MAIN_DISPLAY          */ {411u, 411u}, /* A411 both (ipc.py:753) */
    /* SET_DIGITAL_OUT_MODE     */ {412u, 412u}, /* A412 both (ipc.py:755) */
    /* GET_COLOR_REMAP_MODE     */ {426u, 426u}, /* A426 both (ipc.py:761) */
    /* CREATE_DEFAULT_FB        */ {445u, 443u}, /* A445/A443 (ipc.py:817,443?) */
    /* VIDEO_POWER_SAVINGS      */ {449u, 447u}, /* A449/A447 (ipc.py:819,797) */
    /* FIRST_CLIENT_OPEN        */ {456u, 454u}, /* A456/A454 (ipc.py:820,798) */
    /* LAST_CLIENT_CLOSE        */ {457u, 455u}, /* A457/A455 (ipc.py:821,799) */
    /* SET_DISPLAY_REFRESH_PROPS*/ {463u, 460u}, /* A463/A460 (ipc.py:825,803) */
    /* FLUSH_SUPPORTS_POWER     */ {466u, 463u}, /* A466/A463 (ipc.py:826,804) */
    /* ABORT_SWAPS              */ {467u, 464u}, /* A467/A464 (ipc.py:827,805) */
    /* SET_POWER_STATE          */ {472u, 468u}, /* A472/A468 (ipc.py:830,807) */
    /* IS_KEEP_ON_SCREEN        */ {473u, 469u}, /* A473/A469 (ipc.py:831,808) */
};

int asi_dcp_iomfb_call_tag(enum asi_dcp_iomfb_fw fw,
                           enum asi_dcp_iomfb_method method, char tag_out[4])
{
    uint16_t number;

    if (tag_out == NULL || (int)method < 0 ||
        method >= ASI_DCP_IOMFB_METHOD_COUNT ||
        (fw != ASI_DCP_IOMFB_FW_V12_3 && fw != ASI_DCP_IOMFB_FW_V13_5)) {
        return ASI_DCP_IOMFB_ERR_ARGUMENT;
    }
    number = fw == ASI_DCP_IOMFB_FW_V13_5 ? g_tag_rows[method].v13_5
                                          : g_tag_rows[method].v12_3;
    if (number == IOMFB_TAG_ABSENT || number > 999u)
        return ASI_DCP_IOMFB_ERR_UNSUPPORTED;
    tag_out[0] = 'A';
    tag_out[1] = (char)('0' + (number / 100u) % 10u);
    tag_out[2] = (char)('0' + (number / 10u) % 10u);
    tag_out[3] = (char)('0' + number % 10u);
    return ASI_DCP_IOMFB_OK;
}

bool asi_dcp_iomfb_late_init_takes_arg(enum asi_dcp_iomfb_fw fw)
{
    /* ipc.py:588-592: `late_init_signal = Call(bool_, ..., bool_)` on
     * V >= V13_5, `Call(bool_, "late_init_signal")` below.  Asahi's
     * DCP_FW_VER >= 13.2 branch (iomfb_template.c:80-84) is the same edge. */
    return fw == ASI_DCP_IOMFB_FW_V13_5;
}

int asi_dcp_iomfb_pack_set_digital_out_mode(uint32_t color_mode_id,
                                            uint32_t timing_mode_id,
                                            uint8_t request[8])
{
    if (request == NULL)
        return ASI_DCP_IOMFB_ERR_ARGUMENT;
    return wr_u32(request, 8u, 0u, color_mode_id) &&
                   wr_u32(request, 8u, 4u, timing_mode_id)
               ? ASI_DCP_IOMFB_OK
               : ASI_DCP_IOMFB_ERR_ARGUMENT;
}

/* ---- Synchronous nested call helper ---- */

/* Persist a bring-up breadcrumb BEFORE the risky call it names.  The
 * client's own open_step/boot1_step records are memory-only and die with a
 * hung boot; this hook is what survives one.  In the bisect configuration
 * the macro form leaves the call sites intact while emitting zero code. */
#if AGXW_ENABLE_IOMFB_CLIENT
static void iomfb_note(struct asi_dcp_iomfb_client *client, uint32_t chain,
                       uint32_t step)
{
    if (client->ops.note != NULL)
        client->ops.note(client->opaque, chain, step);
}
#else
#define iomfb_note(client, chain, step) \
    ((void)(client), (void)(chain), (void)(step))
#endif

static int iomfb_call(struct asi_dcp_iomfb_client *client,
                      enum asi_dcp_iomfb_method method, const void *input,
                      uint32_t input_len, uint32_t output_len,
                      uint8_t *output, size_t output_capacity)
{
    char tag[4];
    int status;

    status = asi_dcp_iomfb_call_tag(client->fw, method, tag);
    if (status != ASI_DCP_IOMFB_OK)
        return status;
    if (client->ops.call(client->opaque, tag, input, input_len, output_len,
                         output, output_capacity) != 0) {
        return ASI_DCP_IOMFB_ERR_CALL;
    }
    return ASI_DCP_IOMFB_OK;
}

int asi_dcp_iomfb_client_set_digital_out_mode(
    struct asi_dcp_iomfb_client *client, uint32_t color_mode_id,
    uint32_t timing_mode_id, uint32_t *firmware_result)
{
    uint8_t request[8];
    uint8_t response[4];
    int status;

    if (client == NULL || firmware_result == NULL || client->ops.call == NULL)
        return ASI_DCP_IOMFB_ERR_ARGUMENT;
    status = asi_dcp_iomfb_pack_set_digital_out_mode(
        color_mode_id, timing_mode_id, request);
    if (status != ASI_DCP_IOMFB_OK)
        return status;
    status = iomfb_call(client, ASI_DCP_IOMFB_SET_DIGITAL_OUT_MODE, request,
                        sizeof(request), sizeof(response), response,
                        sizeof(response));
    if (status != ASI_DCP_IOMFB_OK)
        return status;
    return rd_u32(response, sizeof(response), 0u, firmware_result)
               ? ASI_DCP_IOMFB_OK
               : ASI_DCP_IOMFB_ERR_CALL;
}

int asi_dcp_iomfb_client_set_power_state(struct asi_dcp_iomfb_client *client,
                                         bool on, uint32_t *firmware_result)
{
    /* {u64 state; u8 bool; u8 int_null; u8 pad[2]} -> {u32; u32 ret}
     * (Asahi struct dcp_set_power_state_req/_resp). */
    uint8_t request[12] = {on ? 1u : 0u};
    uint8_t response[8];
    int status;

    if (client == NULL || firmware_result == NULL || client->ops.call == NULL)
        return ASI_DCP_IOMFB_ERR_ARGUMENT;
    status = iomfb_call(client, ASI_DCP_IOMFB_SET_POWER_STATE, request,
                        sizeof(request), sizeof(response), response,
                        sizeof(response));
    if (status != ASI_DCP_IOMFB_OK)
        return status;
    return rd_u32(response, sizeof(response), 4u, firmware_result)
               ? ASI_DCP_IOMFB_OK
               : ASI_DCP_IOMFB_ERR_CALL;
}

/* ---- D120 boot_1: the nested boot chain ----
 *
 * Asahi issues these strictly in order from boot_1 through boot_done
 * (iomfb_template.c:606-656): set_create_dfb (A373) -> create_default_fb
 * (A445) -> setup_video_limits (A029) -> flush_supports_power(true) (A466)
 * -> late_init_signal(true) (A000) -> set_display_refresh_properties (A463)
 * -> ACK.  Deferred-ack in Asahi becomes a synchronous chain here; each call
 * runs on the CB context because we are inside a callback handler.
 */
static int iomfb_boot_chain(struct asi_dcp_iomfb_client *client)
{
    /* Every scalar argument/return below is 4 bytes on the wire: m1n1's
     * Method pads in/out structs to a 4-byte multiple (ipc.py:133-136), and
     * Asahi's thunks pass u32 for the same calls (DCP_THUNK_IN u32 for
     * flush_supports_power, THUNK_INOUT u32,u32 for late_init_signal >=13.2,
     * THUNK_OUT u32 for the rest -- iomfb_template.c:80-96). */
    uint8_t out_u32[4];
    uint8_t arg_true[4] = {1u, 0u, 0u, 0u};
    int status;

    client->boot1_step = 1u;
    iomfb_note(client, ASI_DCP_IOMFB_NOTE_BOOT1, 1u); /* A373 set_create_DFB -> void/void */
    status = iomfb_call(client, ASI_DCP_IOMFB_SET_CREATE_DFB, NULL, 0u, 0u,
                        NULL, 0u);
    if (status != ASI_DCP_IOMFB_OK)
        return status;

    client->boot1_step = 2u;
    iomfb_note(client, ASI_DCP_IOMFB_NOTE_BOOT1, 2u); /* A445 do_create_default_frame_buffer -> int */
    status = iomfb_call(client, ASI_DCP_IOMFB_CREATE_DEFAULT_FB, NULL, 0u,
                        sizeof(out_u32), out_u32, sizeof(out_u32));
    if (status != ASI_DCP_IOMFB_OK)
        return status;

    client->boot1_step = 3u;
    iomfb_note(client, ASI_DCP_IOMFB_NOTE_BOOT1, 3u); /* A029 setup_video_limits -> void */
    status = iomfb_call(client, ASI_DCP_IOMFB_SETUP_VIDEO_LIMITS, NULL, 0u,
                        0u, NULL, 0u);
    if (status != ASI_DCP_IOMFB_OK)
        return status;

    client->boot1_step = 4u;
    iomfb_note(client, ASI_DCP_IOMFB_NOTE_BOOT1, 4u); /* A466 flush_supportsPower(true) -> void */
    status = iomfb_call(client, ASI_DCP_IOMFB_FLUSH_SUPPORTS_POWER, arg_true,
                        sizeof(arg_true), 0u, NULL, 0u);
    if (status != ASI_DCP_IOMFB_OK)
        return status;

    client->boot1_step = 5u;
    iomfb_note(client, ASI_DCP_IOMFB_NOTE_BOOT1, 5u); /* A000 late_init_signal(true on V13_5) -> bool */
    if (asi_dcp_iomfb_late_init_takes_arg(client->fw)) {
        status = iomfb_call(client, ASI_DCP_IOMFB_LATE_INIT_SIGNAL, arg_true,
                            sizeof(arg_true), sizeof(out_u32), out_u32,
                            sizeof(out_u32));
    } else {
        status = iomfb_call(client, ASI_DCP_IOMFB_LATE_INIT_SIGNAL, NULL, 0u,
                            sizeof(out_u32), out_u32, sizeof(out_u32));
    }
    if (status != ASI_DCP_IOMFB_OK)
        return status;

    client->boot1_step = 6u;
    iomfb_note(client, ASI_DCP_IOMFB_NOTE_BOOT1, 6u); /* A463 setDisplayRefreshProperties -> bool */
    status = iomfb_call(client, ASI_DCP_IOMFB_SET_DISPLAY_REFRESH_PROPERTIES,
                        NULL, 0u, sizeof(out_u32), out_u32, sizeof(out_u32));
    if (status != ASI_DCP_IOMFB_OK)
        return status;

    iomfb_note(client, ASI_DCP_IOMFB_NOTE_BOOT1, ASI_DCP_IOMFB_NOTE_BOOT1_DONE);
    return ASI_DCP_IOMFB_OK;
}

/* ---- memdesc table helpers ---- */

static int iomfb_memdesc_alloc_slot(struct asi_dcp_iomfb_client *client)
{
    uint32_t i;

    /* find_first_zero_bit(memdesc_map, DCP_MAX_MAPPINGS), Asahi
     * iomfb_template.c:346-357 -- with slot 0 RESERVED, never allocated.
     *
     * mem_desc_id 0 is the wire's FAILURE sentinel: Asahi's own overflow
     * path replies {dva_size 0, mem_desc_id 0} (iomfb_template.c:350-356)
     * and its bind marks id 0 permanently used ("mem_desc IDs start at 1",
     * dcp.c:1071-1073); m1n1's allocate_buffer pre-increments mapid so its
     * first id is 1 (manager.py:299-310).  Handing out slot 0 for the
     * FIRST D451 of the boot made DCP read a successful allocation as a
     * failed one and silently abandon late_init: J414s 0.1.331/332, both
     * bit-identical -- 178 boot-storm callbacks ending on D451, then
     * silence, A000 never answered. */
    for (i = 1u; i < ASI_DCP_IOMFB_MAX_MEMDESC; i++) {
        if (!client->memdesc[i].used)
            return (int)i;
    }
    return -1;
}

/* is_disp_register: Asahi iomfb_template.c:411-424.  A physical range DCP
 * asks map_physical to install must lie inside one advertised display
 * register window, or a malicious/confused coprocessor could make us map
 * arbitrary physical memory. */
static bool iomfb_is_disp_register(const struct asi_dcp_iomfb_client *client,
                                   uint64_t start, uint64_t end)
{
    uint32_t i;

    if (end < start)
        return false;
    for (i = 0u; i < client->reg_count; i++) {
        uint64_t rstart = client->regs[i].base;
        uint64_t rend = client->regs[i].base + client->regs[i].length - 1u;

        if (client->regs[i].length != 0u && start >= rstart && end <= rend)
            return true;
    }
    return false;
}

static uint64_t iomfb_align_up(uint64_t value, uint64_t align)
{
    if (align == 0u)
        return value;
    return (value + (align - 1u)) & ~(align - 1u);
}

/* ---- Individual structured callbacks ---- */

/* D3 rt_bandwidth (iomfb_template.c:668-694, struct dcp_rt_bandwidth
 * iomfb.h:121-128).  reg_scratch at offset 8 = the pmgr bandwidth-scratch
 * physical address; t602x has no doorbell so the rest stays zero. */
static int iomfb_cb_rt_bandwidth(struct asi_dcp_iomfb_client *client,
                                 uint8_t *output, uint32_t output_len)
{
    uint64_t reg_scratch = 0u;

    if (output_len < 32u)
        return ASI_DCP_IOMFB_UNHANDLED;
    if (client->bw_scratch_index != 0u &&
        client->bw_scratch_index < client->reg_count) {
        reg_scratch = client->regs[client->bw_scratch_index].base +
                      client->bw_scratch_offset;
    }
    /* unk1@0 stays 0; reg_scratch@8; reg_doorbell@16, unk2@24,
     * doorbell_bit@28 all 0 (already zeroed). */
    if (!wr_u64(output, output_len, 8u, reg_scratch))
        return ASI_DCP_IOMFB_UNHANDLED;
    return ASI_DCP_IOMFB_OK;
}

/* D129 allocate_bandwidth (iomfb_template.c:658-666).  Echo unk1/unk2 and
 * return 1. */
static int iomfb_cb_allocate_bandwidth(const uint8_t *input,
                                       uint32_t input_len, uint8_t *output,
                                       uint32_t output_len)
{
    uint64_t unk1;
    uint64_t unk2;

    if (!rd_u64(input, input_len, 0u, &unk1) ||
        !rd_u64(input, input_len, 8u, &unk2) || output_len < 20u) {
        return ASI_DCP_IOMFB_UNHANDLED;
    }
    if (!wr_u64(output, output_len, 0u, unk1) ||
        !wr_u64(output, output_len, 8u, unk2) ||
        !wr_u32(output, output_len, 16u, 1u)) {
        return ASI_DCP_IOMFB_UNHANDLED;
    }
    return ASI_DCP_IOMFB_OK;
}

/* D209 get_calendar_time_ms / get_time (iomfb_template.c:706-710). */
static int iomfb_cb_get_time(struct asi_dcp_iomfb_client *client,
                             uint8_t *output, uint32_t output_len)
{
    uint64_t ms = 0u;

    if (output_len < 8u)
        return ASI_DCP_IOMFB_UNHANDLED;
    if (client->ops.wall_clock_ms != NULL)
        ms = client->ops.wall_clock_ms(client->opaque);
    if (!wr_u64(output, output_len, 0u, ms))
        return ASI_DCP_IOMFB_UNHANDLED;
    return ASI_DCP_IOMFB_OK;
}

/* D401 sr_get_uint_prop (iomfb_template.c:218-238).  Only the mini-LED
 * SUMP/Temperature query returns a value; everything else is value 0 ret 0,
 * which the pre-zeroed reply already expresses. */
static int iomfb_cb_get_uint_prop(struct asi_dcp_iomfb_client *client,
                                  const uint8_t *input, uint32_t input_len,
                                  uint8_t *output, uint32_t output_len)
{
    if (output_len < 12u || input_len < 0x44u)
        return ASI_DCP_IOMFB_UNHANDLED;
    /* req: obj[4]@0, key[0x40]@4.  Asahi memcmp(obj,"SUMP",4) then
     * strncmp(key,"Temperature"). */
    if (client->has_mini_led && input[0] == 'S' && input[1] == 'U' &&
        input[2] == 'M' && input[3] == 'P' &&
        memcmp(input + 4u, "Temperature", 11u) == 0) {
        if (!wr_u64(output, output_len, 0u,
                    ASI_DCP_IOMFB_MINI_LED_TEMPERATURE) ||
            !wr_u8(output, output_len, 8u, 1u)) {
            return ASI_DCP_IOMFB_UNHANDLED;
        }
    }
    return ASI_DCP_IOMFB_OK;
}

/* D408 sr_getClockFrequency (iomfb_template.c:460-463 clk_get_rate). */
static int iomfb_cb_get_frequency(uint8_t *output, uint32_t output_len)
{
    if (output_len < 8u)
        return ASI_DCP_IOMFB_UNHANDLED;
    if (!wr_u64(output, output_len, 0u, ASI_DCP_IOMFB_CLOCK_FREQUENCY))
        return ASI_DCP_IOMFB_UNHANDLED;
    return ASI_DCP_IOMFB_OK;
}

/* D451 allocate_buffer (iomfb_template.c:336-377, resp iomfb.h:224-229). */
static int iomfb_cb_allocate_buffer(struct asi_dcp_iomfb_client *client,
                                    const uint8_t *input, uint32_t input_len,
                                    uint8_t *output, uint32_t output_len)
{
    uint64_t size;
    uint64_t dva = 0u;
    uint64_t dva_size;
    void *cookie = NULL;
    int slot;

    /* req: unk0(4)@0, size(8)@4 (ipc.py:889 D451 args uint, ulong, ...). */
    if (!rd_u64(input, input_len, 4u, &size) || output_len < 28u ||
        client->ops.alloc_map == NULL) {
        return ASI_DCP_IOMFB_UNHANDLED;
    }
    slot = iomfb_memdesc_alloc_slot(client);
    if (slot < 0)
        return ASI_DCP_IOMFB_UNHANDLED; /* Asahi warns + returns zeroed */
    dva_size = iomfb_align_up(size, 4096u);
    /* Asahi maps 16-KiB granular because the iommu only maps full pages
     * (iomfb_template.c:363-366); our DART page size is 16 KiB, so the
     * platform allocator rounds up internally. */
    if (client->ops.alloc_map(client->opaque, iomfb_align_up(size, 16384u),
                              &dva, &cookie) != 0) {
        return ASI_DCP_IOMFB_UNHANDLED;
    }
    client->memdesc[slot].used = 1u;
    client->memdesc[slot].is_physical = 0u;
    client->memdesc[slot].piodma_mapped = 0u;
    client->memdesc[slot].dva = dva;
    client->memdesc[slot].size = dva_size;
    client->memdesc[slot].cookie = cookie;
    client->memdesc_allocs++;
    client->memdesc_active++;
    /* resp: paddr@0 (left 0, matching Asahi), dva@8, dva_size@16,
     * mem_desc_id@24. */
    if (!wr_u64(output, output_len, 8u, dva) ||
        !wr_u64(output, output_len, 16u, dva_size) ||
        !wr_u32(output, output_len, 24u, (uint32_t)slot)) {
        return ASI_DCP_IOMFB_UNHANDLED;
    }
    return ASI_DCP_IOMFB_OK;
}

/* D452 map_physical (iomfb_template.c:426-458, resp iomfb.h:240-244). */
static int iomfb_cb_map_physical(struct asi_dcp_iomfb_client *client,
                                 const uint8_t *input, uint32_t input_len,
                                 uint8_t *output, uint32_t output_len)
{
    uint64_t paddr;
    uint64_t size;
    uint64_t dva = 0u;
    uint64_t mapped;
    void *cookie = NULL;
    int slot;

    /* req: paddr(8)@0, size(8)@8, flags(4)@16. */
    if (!rd_u64(input, input_len, 0u, &paddr) ||
        !rd_u64(input, input_len, 8u, &size) || output_len < 20u ||
        client->ops.map_physical == NULL) {
        return ASI_DCP_IOMFB_UNHANDLED;
    }
    mapped = iomfb_align_up(size, 4096u);
    if (mapped == 0u ||
        !iomfb_is_disp_register(client, paddr, paddr + mapped - 1u)) {
        /* Asahi returns an all-zero resp (mem_desc_id 0) for a rejected
         * physical range; the pre-zeroed output already is that. */
        return ASI_DCP_IOMFB_OK;
    }
    slot = iomfb_memdesc_alloc_slot(client);
    if (slot < 0)
        return ASI_DCP_IOMFB_UNHANDLED;
    if (client->ops.map_physical(client->opaque, paddr,
                                 iomfb_align_up(size, 16384u), &dva,
                                 &cookie) != 0) {
        return ASI_DCP_IOMFB_UNHANDLED;
    }
    client->memdesc[slot].used = 1u;
    client->memdesc[slot].is_physical = 1u;
    client->memdesc[slot].dva = dva;
    client->memdesc[slot].size = mapped;
    client->memdesc[slot].cookie = cookie;
    client->memdesc_allocs++;
    client->memdesc_active++;
    /* resp: dva@0, dva_size@8, mem_desc_id@16. */
    if (!wr_u64(output, output_len, 0u, dva) ||
        !wr_u64(output, output_len, 8u, mapped) ||
        !wr_u32(output, output_len, 16u, (uint32_t)slot)) {
        return ASI_DCP_IOMFB_UNHANDLED;
    }
    return ASI_DCP_IOMFB_OK;
}

/* D454 release_mem_desc (iomfb_template.c:379-406, TRAMPOLINE_INOUT u32->u8).
 * Note m1n1 names callback 454 "prepare(uint,uint)"; the two disagree and we
 * follow Asahi, which is the driver proven on this firmware family. */
static int iomfb_cb_release_mem_desc(struct asi_dcp_iomfb_client *client,
                                     const uint8_t *input, uint32_t input_len,
                                     uint8_t *output, uint32_t output_len)
{
    uint32_t id;

    if (!rd_u32(input, input_len, 0u, &id) || output_len < 1u)
        return ASI_DCP_IOMFB_UNHANDLED;
    if (id >= ASI_DCP_IOMFB_MAX_MEMDESC || !client->memdesc[id].used) {
        /* Asahi warns and returns 0 for an out-of-range/unused id. */
        return wr_u8(output, output_len, 0u, 0u) ? ASI_DCP_IOMFB_OK
                                                 : ASI_DCP_IOMFB_UNHANDLED;
    }
    if (client->ops.release_mapping != NULL)
        client->ops.release_mapping(client->opaque, client->memdesc[id].cookie);
    memset(&client->memdesc[id], 0, sizeof(client->memdesc[id]));
    if (client->memdesc_active != 0u)
        client->memdesc_active--;
    return wr_u8(output, output_len, 0u, 1u) ? ASI_DCP_IOMFB_OK
                                             : ASI_DCP_IOMFB_UNHANDLED;
}

/* D411 map_reg / sr_mapDeviceMemoryWithIndex (iomfb_template.c:465-495, resp
 * iomfb_template.h:146-153 dva/addr/length/ret). */
static int iomfb_cb_map_reg(struct asi_dcp_iomfb_client *client,
                            const uint8_t *input, uint32_t input_len,
                            uint8_t *output, uint32_t output_len)
{
    uint32_t index;
    uint64_t dva = 0u;
    void *cookie = NULL;

    /* req: obj[4]@0, index(4)@4, flags(4)@8. */
    if (!rd_u32(input, input_len, 4u, &index) || output_len < 28u)
        return ASI_DCP_IOMFB_UNHANDLED;
    if (index >= client->reg_count || client->ops.map_physical == NULL) {
        /* Asahi returns ret=1 for an invalid index. */
        return wr_u32(output, output_len, 24u, 1u) ? ASI_DCP_IOMFB_OK
                                                   : ASI_DCP_IOMFB_UNHANDLED;
    }
    if (client->reg_mapping[index].mapped) {
        dva = client->reg_mapping[index].dva;
    } else if (client->ops.map_physical(client->opaque,
                                        client->regs[index].base,
                                        client->regs[index].length, &dva,
                                        &cookie) == 0) {
        client->reg_mapping[index].mapped = 1u;
        client->reg_mapping[index].dva = dva;
        client->reg_mapping[index].cookie = cookie;
    } else {
        return wr_u32(output, output_len, 24u, 1u) ? ASI_DCP_IOMFB_OK
                                                   : ASI_DCP_IOMFB_UNHANDLED;
    }
    /* resp: dva@0, addr@8, length@16, ret@24=0. */
    if (!wr_u64(output, output_len, 0u, dva) ||
        !wr_u64(output, output_len, 8u, client->regs[index].base) ||
        !wr_u64(output, output_len, 16u, client->regs[index].length) ||
        !wr_u32(output, output_len, 24u, 0u)) {
        return ASI_DCP_IOMFB_UNHANDLED;
    }
    return ASI_DCP_IOMFB_OK;
}

/* D201 map_piodma (iomfb_template.c:263-301). */
static int iomfb_cb_map_piodma(struct asi_dcp_iomfb_client *client,
                               const uint8_t *input, uint32_t input_len,
                               uint8_t *output, uint32_t output_len)
{
    uint64_t buffer;
    uint64_t piodma_dva = 0u;

    if (!rd_u64(input, input_len, 0u, &buffer) || output_len < 20u)
        return ASI_DCP_IOMFB_UNHANDLED;
    client->piodma_requests++;
    /* resp: vaddr@0=0, dva@8, ret@16. */
    if (client->ops.map_piodma == NULL || buffer >= ASI_DCP_IOMFB_MAX_MEMDESC ||
        !client->memdesc[buffer].used ||
        client->ops.map_piodma(client->opaque, client->memdesc[buffer].cookie,
                               client->memdesc[buffer].dva, &piodma_dva) != 0) {
        /* Asahi returns .ret = EINVAL for a rejected/invalid buffer. */
        client->piodma_rejects++;
        return wr_u32(output, output_len, 16u, ASI_DCP_IOMFB_MAP_PIODMA_REJECT)
                   ? ASI_DCP_IOMFB_OK
                   : ASI_DCP_IOMFB_UNHANDLED;
    }
    client->memdesc[buffer].piodma_mapped = 1u;
    if (!wr_u64(output, output_len, 8u, piodma_dva))
        return ASI_DCP_IOMFB_UNHANDLED;
    return ASI_DCP_IOMFB_OK;
}

/* D202 unmap_piodma (iomfb_template.c:301-332 dcpep_cb_unmap_piodma).
 * req (Asahi struct dcp_unmap_buf_resp, iomfb.h:206-212): buffer u64@0,
 * vaddr u64@8, dva u64@16, unk u8@24, buf_null u8@25; the reply is void.
 * Asahi warns and returns without unmapping on an out-of-range buffer, a
 * buffer that was never piodma-mapped, or a dva mismatch; the void reply is
 * the answer either way, so those cases are OK here, not UNHANDLED. */
static int iomfb_cb_unmap_piodma(struct asi_dcp_iomfb_client *client,
                                 const uint8_t *input, uint32_t input_len)
{
    uint64_t buffer;
    uint64_t dva;

    if (!rd_u64(input, input_len, 0u, &buffer) ||
        !rd_u64(input, input_len, 16u, &dva)) {
        return ASI_DCP_IOMFB_UNHANDLED;
    }
    if (buffer >= ASI_DCP_IOMFB_MAX_MEMDESC ||
        !client->memdesc[buffer].used ||
        !client->memdesc[buffer].piodma_mapped ||
        client->memdesc[buffer].dva != dva) {
        return ASI_DCP_IOMFB_OK;
    }
    if (client->ops.unmap_piodma != NULL) {
        client->ops.unmap_piodma(client->opaque,
                                 client->memdesc[buffer].cookie);
    }
    client->memdesc[buffer].piodma_mapped = 0u;
    return ASI_DCP_IOMFB_OK;
}

/* D126 prop_start (iomfb_template.c:512-528). */
static int iomfb_cb_prop_start(struct asi_dcp_iomfb_client *client,
                               const uint8_t *input, uint32_t input_len,
                               uint8_t *output, uint32_t output_len)
{
    uint32_t length;
    void *buffer = NULL;

    if (!rd_u32(input, input_len, 0u, &length) || output_len < 1u)
        return ASI_DCP_IOMFB_UNHANDLED;
    if (client->chunk_data != NULL || length == 0u ||
        length > ASI_DCP_IOMFB_PROP_MAX_BYTES || client->ops.chunk_alloc == NULL) {
        /* Asahi returns false on a spurious start or allocation failure. */
        return wr_u8(output, output_len, 0u, 0u) ? ASI_DCP_IOMFB_OK
                                                 : ASI_DCP_IOMFB_UNHANDLED;
    }
    if (client->ops.chunk_alloc(client->opaque, length, &buffer) != 0 ||
        buffer == NULL) {
        return wr_u8(output, output_len, 0u, 0u) ? ASI_DCP_IOMFB_OK
                                                 : ASI_DCP_IOMFB_UNHANDLED;
    }
    client->chunk_data = buffer;
    client->chunk_length = length;
    /* The protocol normally sends contiguous chunks.  Zeroing also keeps a
     * non-TimingElements transfer deterministic if firmware ends it early. */
    memset(client->chunk_data, 0, length);
    return wr_u8(output, output_len, 0u, 1u) ? ASI_DCP_IOMFB_OK
                                             : ASI_DCP_IOMFB_UNHANDLED;
}

/* D127 prop_chunk (iomfb_template.c:530-544).  req: data[0x1000]@0,
 * offset@0x1000, length@0x1004. */
static int iomfb_cb_prop_chunk(struct asi_dcp_iomfb_client *client,
                               const uint8_t *input, uint32_t input_len,
                               uint8_t *output, uint32_t output_len)
{
    uint32_t offset;
    uint32_t length;

    if (!rd_u32(input, input_len, 0x1000u, &offset) ||
        !rd_u32(input, input_len, 0x1004u, &length) || output_len < 1u) {
        return ASI_DCP_IOMFB_UNHANDLED;
    }
    if (client->chunk_data == NULL || length > 0x1000u ||
        (uint64_t)offset + length > client->chunk_length ||
        (uint64_t)length > input_len) {
        return wr_u8(output, output_len, 0u, 0u) ? ASI_DCP_IOMFB_OK
                                                 : ASI_DCP_IOMFB_UNHANDLED;
    }
    memcpy(client->chunk_data + offset, input, length);
    return wr_u8(output, output_len, 0u, 1u) ? ASI_DCP_IOMFB_OK
                                             : ASI_DCP_IOMFB_UNHANDLED;
}

static bool iomfb_fixed_key_is(const uint8_t *input, uint32_t input_len,
                               const char *name)
{
    size_t length = strlen(name);

    return input != NULL && input_len >= 0x40u && length < 0x40u &&
           memcmp(input, name, length) == 0 && input[length] == 0u;
}

/* D128 prop_end (iomfb_template.c:545-605).  TimingElements becomes the
 * native mode source consumed by A412.  Other dictionaries remain accepted
 * after transfer, matching Asahi's unknown-property path. */
static int iomfb_cb_prop_end(struct asi_dcp_iomfb_client *client,
                             const uint8_t *input, uint32_t input_len,
                             uint8_t *output, uint32_t output_len,
                             struct asi_dcp_iomfb_property_result *result)
{
    bool had_data = client->chunk_data != NULL;
    bool timing_elements;
    bool accepted;

    if (result != NULL)
        memset(result, 0, sizeof(*result));
    if (input_len < 0x40u || output_len < 1u)
        return ASI_DCP_IOMFB_UNHANDLED;
    timing_elements = iomfb_fixed_key_is(input, input_len, "TimingElements");
    accepted = had_data;
    if (had_data && timing_elements) {
        struct asi_dcp_iomfb_timing_catalog parsed;
        int status;

        memset(&parsed, 0, sizeof(parsed));
        status = client->panel_16 != 0u
                     ? asi_dcp_iomfb_parse_timing_elements_for_size(
                           client->chunk_data, client->chunk_length,
                           3456u, 2234u, &parsed)
                     : asi_dcp_iomfb_parse_timing_elements(
                           client->chunk_data, client->chunk_length, &parsed);
        if (result != NULL) {
            memset(result, 0, sizeof(*result));
            result->has_timing_catalog = 1u;
            result->timing_status = (int32_t)status;
            if (status == ASI_DCP_IOMFB_OK)
                result->timing_catalog = parsed;
        }
        accepted = status == ASI_DCP_IOMFB_OK;
    }
    if (client->chunk_data != NULL && client->ops.chunk_free != NULL)
        client->ops.chunk_free(client->opaque, client->chunk_data);
    client->chunk_data = NULL;
    client->chunk_length = 0u;
    return wr_u8(output, output_len, 0u, accepted ? 1u : 0u)
               ? ASI_DCP_IOMFB_OK
               : ASI_DCP_IOMFB_UNHANDLED;
}

/* D124 read_edt_data (iomfb_template.c:487-494): echo value[0] from the
 * request, ret 0 ("no data").  req: key[0x40]@0, count@0x40, value[8]@0x44;
 * resp: value[8]@0, ret@32. */
static int iomfb_cb_read_edt_data(const uint8_t *input, uint32_t input_len,
                                  uint8_t *output, uint32_t output_len)
{
    uint32_t value0;

    if (output_len < 33u)
        return ASI_DCP_IOMFB_UNHANDLED;
    if (rd_u32(input, input_len, 0x44u, &value0)) {
        if (!wr_u32(output, output_len, 0u, value0))
            return ASI_DCP_IOMFB_UNHANDLED;
    }
    return ASI_DCP_IOMFB_OK;
}

/* D576 hotplug (iomfb_template.c:1008-1044).  Record the connection state;
 * the reply is void. */
static int iomfb_cb_hotplug(struct asi_dcp_iomfb_client *client,
                            const uint8_t *input, uint32_t input_len)
{
    uint64_t connected = 0u;

    (void)rd_u64(input, input_len, 0u, &connected);
    client->hotplug_events++;
    client->last_hotplug_value = (uint32_t)connected;
    return ASI_DCP_IOMFB_OK;
}

/* ---- Service-match callbacks that issue a nested call then ack ---- */

/* D100 match_pmu_service -> A374 vi_set_temperature_hint, then ack
 * (iomfb_template.c:131-147). */
static int iomfb_cb_match_pmu_service(struct asi_dcp_iomfb_client *client)
{
    uint8_t out[4];

    return iomfb_call(client, ASI_DCP_IOMFB_VI_SET_TEMPERATURE_HINT, NULL, 0u,
                      sizeof(out), out, sizeof(out));
}

/* D206 match_pmu_service_2 -> A131 pmu_service_matched, reply true
 * (iomfb_template.c:160-172). */
static int iomfb_cb_match_pmu_service_2(struct asi_dcp_iomfb_client *client,
                                        uint8_t *output, uint32_t output_len)
{
    uint8_t out[4];
    int status;

    if (output_len < 1u)
        return ASI_DCP_IOMFB_UNHANDLED;
    status = iomfb_call(client, ASI_DCP_IOMFB_PMU_SERVICE_MATCHED, NULL, 0u,
                        sizeof(out), out, sizeof(out));
    if (status != ASI_DCP_IOMFB_OK)
        return status;
    return wr_u8(output, output_len, 0u, 1u) ? ASI_DCP_IOMFB_OK
                                             : ASI_DCP_IOMFB_UNHANDLED;
}

/* D207 match_backlight_service (iomfb_template.c:174-193).  With no panel,
 * reply true immediately; with a panel, run A132 then reply true. */
static int iomfb_cb_match_backlight_service(struct asi_dcp_iomfb_client *client,
                                            uint8_t *output,
                                            uint32_t output_len)
{
    uint8_t out[4];
    int status;

    if (output_len < 1u)
        return ASI_DCP_IOMFB_UNHANDLED;
    if (client->has_mini_led) {
        status = iomfb_call(client, ASI_DCP_IOMFB_BACKLIGHT_SERVICE_MATCHED,
                            NULL, 0u, sizeof(out), out, sizeof(out));
        if (status != ASI_DCP_IOMFB_OK)
            return status;
    }
    return wr_u8(output, output_len, 0u, 1u) ? ASI_DCP_IOMFB_OK
                                             : ASI_DCP_IOMFB_UNHANDLED;
}

/* D120 boot_1: run the nested boot chain, write the true reply, then ack
 * (Asahi's deferred-ack boot_done writes *succ = true only after the chain,
 * iomfb_template.c:608-616; collapsed to synchronous here).  A failed chain
 * leaves the pre-zeroed false reply in place -- the honest "boot failed"
 * answer -- and propagates so the open chain aborts. */
static int iomfb_cb_boot_1(struct asi_dcp_iomfb_client *client,
                           uint8_t *output, uint32_t output_len)
{
    int status;

    if (output_len < 1u)
        return ASI_DCP_IOMFB_UNHANDLED;
    client->boot1_seen = 1u;
    status = iomfb_boot_chain(client);
    client->boot1_status = (int32_t)status;
    if (status == ASI_DCP_IOMFB_OK) {
        client->boot1_step = 0u; /* completed cleanly */
        if (!wr_u8(output, output_len, 0u, 1u))
            return ASI_DCP_IOMFB_UNHANDLED;
    }
    return status;
}

/* ---- Callback dispatch ---- */

int asi_dcp_iomfb_client_callback_result(
    struct asi_dcp_iomfb_client *client, const char tag[4],
    const uint8_t *input, uint32_t input_len, uint8_t *output,
    uint32_t output_len, struct asi_dcp_iomfb_property_result *property_result)
{
    int number;
    int status;
    uint32_t d[3];
    int i;

    if (client == NULL || tag == NULL || (input == NULL && input_len != 0u) ||
        (output == NULL && output_len != 0u)) {
        return ASI_DCP_IOMFB_ERR_ARGUMENT;
    }
    /*
     * Parse "D###" in NATURAL order: the dcpep runtime hands the handler the
     * decoded tag (asi_dcpep_tag_decode un-reverses the wire bytes), so
     * tag[0] is 'D'.  Asahi's dcp_parse_tag tests tag[3] because it reads the
     * raw wire header, which is byte-reversed (iomfb.c:159-171, 200-216) --
     * copying that test here verbatim would reject every callback.
     */
    if (tag[0] != 'D')
        return ASI_DCP_IOMFB_UNHANDLED;
    for (i = 0; i < 3; i++) {
        if (tag[i + 1] < '0' || tag[i + 1] > '9')
            return ASI_DCP_IOMFB_UNHANDLED;
        d[i] = (uint32_t)(tag[i + 1] - '0');
    }
    number = (int)(d[0] * 100u + d[1] * 10u + d[2]);

    switch (number) {
    /* create_*_service and the boolean-true replies: task requires these to
     * return true, matching Asahi's trampoline_true rows. */
    case ASI_DCP_IOMFB_CB_DID_BOOT_SIGNAL:
    case ASI_DCP_IOMFB_CB_DID_POWER_ON_SIGNAL:
    case ASI_DCP_IOMFB_CB_CREATE_PROVIDER_SERVICE:
    case ASI_DCP_IOMFB_CB_CREATE_PRODUCT_SERVICE:
    case ASI_DCP_IOMFB_CB_CREATE_PMU_SERVICE:
    case ASI_DCP_IOMFB_CB_CREATE_IOMFB_SERVICE:
    case ASI_DCP_IOMFB_CB_CREATE_BACKLIGHT_SERVICE:
    case ASI_DCP_IOMFB_CB_CREATE_NVRAM_SERVICE:
    case ASI_DCP_IOMFB_CB_CREATE_DEFAULT_FB_SURFACE:
    case ASI_DCP_IOMFB_CB_SET_PROPERTY_DICT_0:
    case ASI_DCP_IOMFB_CB_SET_PROPERTY_DICT:
    case ASI_DCP_IOMFB_CB_SET_PROPERTY_INT:
    case ASI_DCP_IOMFB_CB_SET_PROPERTY_BOOL:
    case ASI_DCP_IOMFB_CB_SET_PROPERTY_STR:
    case ASI_DCP_IOMFB_CB_SR_SET_PROPERTY_DICT:
    case ASI_DCP_IOMFB_CB_SR_SET_PROPERTY_INT: /* iomfbep_cb_sr_set_property_int returns 1 */
    case ASI_DCP_IOMFB_CB_SR_SET_PROPERTY_BOOL:
        status = wr_u8(output, output_len, 0u, 1u) ? ASI_DCP_IOMFB_OK
                                                   : ASI_DCP_IOMFB_UNHANDLED;
        break;

    /* Void replies (trampoline_nop) and the zeroed-u32/false replies
     * (trampoline_zero / trampoline_false): the pre-zeroed output is already
     * the correct answer, so claim them explicitly rather than declining. */
    case ASI_DCP_IOMFB_CB_WILL_POWER_OFF_SIGNAL:
    case ASI_DCP_IOMFB_CB_SET_NUMBER_PROPERTY:
    case ASI_DCP_IOMFB_CB_TRIGGER_USER_CAL_LOADER:
    case ASI_DCP_IOMFB_CB_SET_BOOLEAN_PROPERTY:
    case ASI_DCP_IOMFB_CB_REMOVE_PROPERTY:
    case ASI_DCP_IOMFB_CB_SET_FRAME_SYNC_PROPS:
    case ASI_DCP_IOMFB_CB_GET_DISPLAY_DEFAULT_STRIDE: /* trampoline_zero */
    case ASI_DCP_IOMFB_CB_SET_TILING_STATE:           /* trampoline_false */
    case ASI_DCP_IOMFB_CB_IS_DARK_BOOT:               /* trampoline_false */
    case ASI_DCP_IOMFB_CB_IS_WAKING_FROM_HIBERNATE:   /* trampoline_false */
    case ASI_DCP_IOMFB_CB_UPDATE_BACKLIGHT_FACTOR_PROP:
    case ASI_DCP_IOMFB_CB_PR_PUBLISH:
    case ASI_DCP_IOMFB_CB_SR_SET_UINT_PROP:
    case ASI_DCP_IOMFB_CB_SET_FX_PROP:
    case ASI_DCP_IOMFB_CB_POWER_UP_DART:  /* trampoline_zero */
    case ASI_DCP_IOMFB_CB_POWERSTATE_NOTIFY:
    case ASI_DCP_IOMFB_CB_CLEAR_DEFAULT_SURFACE:
    case ASI_DCP_IOMFB_CB_RESIZE_DEFAULT_FB_SURFACE:
    case ASI_DCP_IOMFB_CB_SET_SYSTEM_CONSOLE_MODE:
    case ASI_DCP_IOMFB_CB_IS_DFB_ALLOCATED:  /* trampoline_false */
    case ASI_DCP_IOMFB_CB_PRESERVE_CONTENTS: /* trampoline_false */
    case ASI_DCP_IOMFB_CB_FIND_SWAP_FUNCTION:
    case ASI_DCP_IOMFB_CB_SET_IDLE_CACHING_STATE:
    case ASI_DCP_IOMFB_CB_ENABLE_BACKLIGHT_MESSAGE:
    case ASI_DCP_IOMFB_CB_SWAP_COMPLETE_INTENT: /* trace only, void ack */
        status = ASI_DCP_IOMFB_OK;
        break;

    case ASI_DCP_IOMFB_CB_GET_TILING_STATE:
        /* dcpep_cb_get_tiling_state -> {value=0, ret=1}
         * (iomfb_template.c:1060-1068). value@0=0 (zeroed), ret@4=1. */
        status = wr_u32(output, output_len, 4u, 1u) ? ASI_DCP_IOMFB_OK
                                                    : ASI_DCP_IOMFB_UNHANDLED;
        break;

    case ASI_DCP_IOMFB_CB_RT_BANDWIDTH_SETUP:
        status = iomfb_cb_rt_bandwidth(client, output, output_len);
        break;
    case ASI_DCP_IOMFB_CB_ALLOCATE_BANDWIDTH:
        status = iomfb_cb_allocate_bandwidth(input, input_len, output,
                                             output_len);
        break;
    case ASI_DCP_IOMFB_CB_GET_TIME:
        status = iomfb_cb_get_time(client, output, output_len);
        break;
    case ASI_DCP_IOMFB_CB_SR_GET_CLOCK_FREQUENCY:
        status = iomfb_cb_get_frequency(output, output_len);
        break;
    case ASI_DCP_IOMFB_CB_MATCH_PMU_SERVICE:
        status = iomfb_cb_match_pmu_service(client);
        break;
    case ASI_DCP_IOMFB_CB_MATCH_PMU_SERVICE_2:
        status = iomfb_cb_match_pmu_service_2(client, output, output_len);
        break;
    case ASI_DCP_IOMFB_CB_MATCH_BACKLIGHT_SERVICE:
        status = iomfb_cb_match_backlight_service(client, output, output_len);
        break;
    case ASI_DCP_IOMFB_CB_BOOT_1:
        status = iomfb_cb_boot_1(client, output, output_len);
        break;
    case ASI_DCP_IOMFB_CB_READ_EDT_DATA:
        status = iomfb_cb_read_edt_data(input, input_len, output, output_len);
        break;
    case ASI_DCP_IOMFB_CB_PROP_START:
        status = iomfb_cb_prop_start(client, input, input_len, output,
                                     output_len);
        break;
    case ASI_DCP_IOMFB_CB_PROP_CHUNK:
        status = iomfb_cb_prop_chunk(client, input, input_len, output,
                                     output_len);
        break;
    case ASI_DCP_IOMFB_CB_PROP_END:
        status = iomfb_cb_prop_end(client, input, input_len, output,
                                   output_len, property_result);
        break;
    case ASI_DCP_IOMFB_CB_SR_GET_UINT_PROP:
        /* Asahi cb_handlers[401] = trampoline_get_uint_prop, the mini-LED
         * SUMP/Temperature reader (iomfb_template.c:218-238); the same slot
         * m1n1 calls sr_get_uint_prop. */
        status = iomfb_cb_get_uint_prop(client, input, input_len, output,
                                        output_len);
        break;
    case ASI_DCP_IOMFB_CB_ALLOCATE_BUFFER:
        status = iomfb_cb_allocate_buffer(client, input, input_len, output,
                                          output_len);
        break;
    case ASI_DCP_IOMFB_CB_MAP_PHYSICAL:
        status = iomfb_cb_map_physical(client, input, input_len, output,
                                       output_len);
        break;
    case ASI_DCP_IOMFB_CB_RELEASE_MEM_DESC:
        status = iomfb_cb_release_mem_desc(client, input, input_len, output,
                                           output_len);
        break;
    case ASI_DCP_IOMFB_CB_SR_MAP_DEVICE_MEMORY:
        status = iomfb_cb_map_reg(client, input, input_len, output, output_len);
        break;
    case ASI_DCP_IOMFB_CB_MAP_PIODMA:
        status = iomfb_cb_map_piodma(client, input, input_len, output,
                                     output_len);
        break;
    case ASI_DCP_IOMFB_CB_UNMAP_PIODMA:
        status = iomfb_cb_unmap_piodma(client, input, input_len);
        break;
    case ASI_DCP_IOMFB_CB_HOTPLUG:
        status = iomfb_cb_hotplug(client, input, input_len);
        break;

    default:
        status = ASI_DCP_IOMFB_UNHANDLED;
        break;
    }

    if (status == ASI_DCP_IOMFB_OK) {
        client->callbacks_handled++;
    } else if (status == ASI_DCP_IOMFB_UNHANDLED) {
        if (client->callbacks_unknown == 0u)
            client->last_unknown_id = (uint32_t)number;
        client->callbacks_unknown++;
    } else {
        /* A nested call failed (ERR_CALL) inside a service-match/boot
         * handler: still record which callback, then propagate so the open
         * chain sees the failure and the caller falls back. */
        if (client->size_mismatches == 0u)
            client->last_mismatch_id = (uint32_t)number;
        client->size_mismatches++;
    }
    return status;
}

int asi_dcp_iomfb_client_callback(struct asi_dcp_iomfb_client *client,
                                  const char tag[4], const uint8_t *input,
                                  uint32_t input_len, uint8_t *output,
                                  uint32_t output_len)
{
    return asi_dcp_iomfb_client_callback_result(
        client, tag, input, input_len, output, output_len, NULL);
}

/* ---- Init / open / reset ---- */

int asi_dcp_iomfb_client_init(struct asi_dcp_iomfb_client *client,
                              enum asi_dcp_iomfb_fw fw,
                              const struct asi_dcp_iomfb_ops *ops,
                              void *opaque,
                              const struct asi_dcp_iomfb_reg *regs,
                              uint32_t reg_count, uint32_t bw_scratch_index,
                              uint32_t bw_scratch_offset, bool has_mini_led)
{
    uint32_t i;

    if (client == NULL || ops == NULL || ops->call == NULL ||
        fw != ASI_DCP_IOMFB_FW_V13_5 ||
        reg_count > ASI_DCP_IOMFB_MAX_DISP_REGISTERS ||
        (reg_count != 0u && regs == NULL) ||
        (bw_scratch_index != 0u && bw_scratch_index >= reg_count)) {
        return ASI_DCP_IOMFB_ERR_ARGUMENT;
    }
    memset(client, 0, sizeof(*client));
    client->fw = fw;
    client->ops = *ops;
    client->opaque = opaque;
    client->reg_count = reg_count;
    for (i = 0u; i < reg_count; i++)
        client->regs[i] = regs[i];
    client->bw_scratch_index = bw_scratch_index;
    client->bw_scratch_offset = bw_scratch_offset;
    client->has_mini_led = has_mini_led ? 1u : 0u;
    return ASI_DCP_IOMFB_OK;
}

int asi_dcp_iomfb_client_open(struct asi_dcp_iomfb_client *client)
{
    uint8_t out4[4];
    int status;

    if (client == NULL || client->ops.call == NULL)
        return ASI_DCP_IOMFB_ERR_ARGUMENT;
    if (client->open_attempted)
        return ASI_DCP_IOMFB_ERR_STATE;
    client->open_attempted = 1u;
    client->open_status = ASI_DCP_IOMFB_OK;

    /* A401 start_signal.  This is the call that provokes the entire boot
     * callback storm; the storm is serviced through
     * asi_dcp_iomfb_client_callback while this call is outstanding. */
    client->open_step = ASI_DCP_IOMFB_STEP_START_SIGNAL;
    iomfb_note(client, ASI_DCP_IOMFB_NOTE_OPEN, ASI_DCP_IOMFB_STEP_START_SIGNAL);
    status = iomfb_call(client, ASI_DCP_IOMFB_START_SIGNAL, NULL, 0u,
                        sizeof(out4), out4, sizeof(out4));
    if (status != ASI_DCP_IOMFB_OK)
        goto fail;
    client->start_signal_ret = (uint32_t)out4[0] | ((uint32_t)out4[1] << 8) |
                               ((uint32_t)out4[2] << 16) |
                               ((uint32_t)out4[3] << 24);
    /* A boot_1 chain that failed a nested call leaves the client half-open;
     * treat that as an open failure even though A401 itself returned. */
    if (client->boot1_seen && client->boot1_status != ASI_DCP_IOMFB_OK) {
        status = client->boot1_status;
        goto fail;
    }

    /* A426 get_color_remap_mode(mode=6) -> dcp_started (iomfb_template.c:
     * 1462-1471).  in: mode(4)=6 + mode_null(1) padded; out: mode(4)+ret(4). */
    client->open_step = ASI_DCP_IOMFB_STEP_COLOR_REMAP;
    iomfb_note(client, ASI_DCP_IOMFB_NOTE_OPEN, ASI_DCP_IOMFB_STEP_COLOR_REMAP);
    {
        uint8_t remap_in[8] = {6u, 0, 0, 0, 0, 0, 0, 0};
        uint8_t remap_out[8];

        status = iomfb_call(client, ASI_DCP_IOMFB_GET_COLOR_REMAP_MODE,
                            remap_in, sizeof(remap_in), sizeof(remap_out),
                            remap_out, sizeof(remap_out));
        if (status != ASI_DCP_IOMFB_OK)
            goto fail;
        client->color_remap_ret = (uint32_t)remap_out[0] |
                                  ((uint32_t)remap_out[1] << 8) |
                                  ((uint32_t)remap_out[2] << 16) |
                                  ((uint32_t)remap_out[3] << 24);
    }

    /* A449 enable_disable_video_power_savings(0) -> init_1
     * (iomfb_template.c:1447-1451).  in: u32 0; out: int. */
    client->open_step = ASI_DCP_IOMFB_STEP_POWER_SAVINGS;
    iomfb_note(client, ASI_DCP_IOMFB_NOTE_OPEN, ASI_DCP_IOMFB_STEP_POWER_SAVINGS);
    {
        uint8_t ps_in[4] = {0, 0, 0, 0};
        uint8_t ps_out[4];

        status = iomfb_call(client, ASI_DCP_IOMFB_VIDEO_POWER_SAVINGS, ps_in,
                            sizeof(ps_in), sizeof(ps_out), ps_out,
                            sizeof(ps_out));
        if (status != ASI_DCP_IOMFB_OK)
            goto fail;
        client->power_savings_ret = (int32_t)((uint32_t)ps_out[0] |
                                              ((uint32_t)ps_out[1] << 8) |
                                              ((uint32_t)ps_out[2] << 16) |
                                              ((uint32_t)ps_out[3] << 24));
    }

    /* A456 first_client_open -> init_2 (iomfb_template.c:1453-1456).  This
     * is the call that creates the AP client session D589 is delivered to.
     * void in, void out. */
    client->open_step = ASI_DCP_IOMFB_STEP_FIRST_CLIENT_OPEN;
    iomfb_note(client, ASI_DCP_IOMFB_NOTE_OPEN, ASI_DCP_IOMFB_STEP_FIRST_CLIENT_OPEN);
    status = iomfb_call(client, ASI_DCP_IOMFB_FIRST_CLIENT_OPEN, NULL, 0u, 0u,
                        NULL, 0u);
    if (status != ASI_DCP_IOMFB_OK)
        goto fail;

    /* A411 is_main_display -> init_3/res_is_main_display, dcp->active = true
     * (iomfb_template.c:1428-1444).  void in; out: bool padded to 4 (m1n1
     * ipc.py:135-136; Asahi reads it as *(int *)out, iomfb_template.c:1418). */
    client->open_step = ASI_DCP_IOMFB_STEP_IS_MAIN_DISPLAY;
    iomfb_note(client, ASI_DCP_IOMFB_NOTE_OPEN, ASI_DCP_IOMFB_STEP_IS_MAIN_DISPLAY);
    status = iomfb_call(client, ASI_DCP_IOMFB_IS_MAIN_DISPLAY, NULL, 0u,
                        sizeof(out4), out4, sizeof(out4));
    if (status != ASI_DCP_IOMFB_OK)
        goto fail;
    client->is_main_display = out4[0] != 0u ? 1u : 0u;

    client->open_step = ASI_DCP_IOMFB_STEP_DONE;
    iomfb_note(client, ASI_DCP_IOMFB_NOTE_OPEN, ASI_DCP_IOMFB_STEP_DONE);
    client->open_complete = 1u;
    client->open_status = ASI_DCP_IOMFB_OK;
    return ASI_DCP_IOMFB_OK;

fail:
    client->open_status = (int32_t)status;
    return status;
}

void asi_dcp_iomfb_client_reset(struct asi_dcp_iomfb_client *client)
{
    uint32_t i;

    if (client == NULL)
        return;
    if (client->ops.release_mapping != NULL) {
        for (i = 0u; i < ASI_DCP_IOMFB_MAX_MEMDESC; i++) {
            if (client->memdesc[i].used) {
                if (client->memdesc[i].piodma_mapped &&
                    client->ops.unmap_piodma != NULL) {
                    client->ops.unmap_piodma(client->opaque,
                                             client->memdesc[i].cookie);
                }
                client->ops.release_mapping(client->opaque,
                                            client->memdesc[i].cookie);
            }
        }
        for (i = 0u; i < ASI_DCP_IOMFB_MAX_DISP_REGISTERS; i++) {
            if (client->reg_mapping[i].mapped) {
                client->ops.release_mapping(client->opaque,
                                            client->reg_mapping[i].cookie);
            }
        }
    }
    if (client->chunk_data != NULL && client->ops.chunk_free != NULL)
        client->ops.chunk_free(client->opaque, client->chunk_data);
    /* Preserve nothing but the static configuration; a re-open starts clean. */
    {
        enum asi_dcp_iomfb_fw fw = client->fw;
        struct asi_dcp_iomfb_ops ops = client->ops;
        void *opaque = client->opaque;
        uint32_t reg_count = client->reg_count;
        uint32_t bw_index = client->bw_scratch_index;
        uint32_t bw_offset = client->bw_scratch_offset;
        uint8_t mini = client->has_mini_led;
        struct asi_dcp_iomfb_reg regs[ASI_DCP_IOMFB_MAX_DISP_REGISTERS];

        memcpy(regs, client->regs, sizeof(regs));
        memset(client, 0, sizeof(*client));
        client->fw = fw;
        client->ops = ops;
        client->opaque = opaque;
        client->reg_count = reg_count;
        memcpy(client->regs, regs, sizeof(client->regs));
        client->bw_scratch_index = bw_index;
        client->bw_scratch_offset = bw_offset;
        client->has_mini_led = mini;
    }
}
