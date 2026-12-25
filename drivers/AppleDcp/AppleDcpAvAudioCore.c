/* SPDX-License-Identifier: MIT */
#include "AppleDcpAvAudioCore.h"

#include <string.h>

#define OS_TYPE_DICT   1u
#define OS_TYPE_ARRAY  2u
#define OS_TYPE_INT64  4u
#define OS_TYPE_SYMBOL 8u
#define OS_TYPE_STRING 9u
#define OS_TYPE_BLOB   10u
#define OS_TYPE_BOOL   11u
#define OS_PARSE_MAX_DEPTH 32u

/*
 * Service call header, 64 bytes: pad[2], le16 group, le32 command,
 * le32 data_len, le32 magic, pad[48].
 */
#define EPIC_SVC_CALL_MAGIC UINT32_C(0x69706378)
#define CALL_GROUP          2u
#define CALL_COMMAND        4u
#define CALL_DATA_LEN       8u
#define CALL_MAGIC          12u

static uint16_t rd16(const uint8_t *p)
{
    return (uint16_t)(p[0] | (p[1] << 8));
}

static uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t rd64(const uint8_t *p)
{
    return (uint64_t)rd32(p) | ((uint64_t)rd32(p + 4) << 32);
}

static void wr16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
}

static void wr32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
    p[2] = (uint8_t)((v >> 16) & 0xffu);
    p[3] = (uint8_t)((v >> 24) & 0xffu);
}

static void wr64(uint8_t *p, uint64_t v)
{
    wr32(p, (uint32_t)(v & 0xffffffffu));
    wr32(p + 4, (uint32_t)(v >> 32));
}

static const char *strip_role_prefix(const char *name)
{
    const char *colon;

    if (!name)
        return NULL;
    /* Compact announcements may prepend "dispext0:" or "dispext1:". */
    colon = strchr(name, ':');
    if (colon && strncmp(name, "dispext", 7u) == 0)
        return colon + 1;
    return name;
}

static bool name_matches(const char *name, const char *full)
{
    const char *s = strip_role_prefix(name);
    size_t full_len = strlen(full);
    size_t len;

    if (!s)
        return false;
    len = strlen(s);
    if (len >= full_len)
        return strncmp(s, full, full_len) == 0 && (s[full_len] == '\0' || s[full_len] == ':');
    return strlen(name) >= ASI_DCP_AV_WIRE_NAME_LEN - 1u &&
           len >= ASI_DCP_AV_NAME_CUT_MIN && strncmp(full, s, len) == 0;
}

bool asi_dcp_av_name_is_audio(const char *name)
{
    return name_matches(name, ASI_DCP_AV_AUDIO_SVC_NAME);
}

bool asi_dcp_av_name_is_cec(const char *name)
{
    return name_matches(name, ASI_DCP_AV_CEC_SVC_NAME);
}

bool asi_dcp_av_name_is_video(const char *name)
{
    return name_matches(name, ASI_DCP_AV_VIDEO_SVC_NAME);
}

static void rx_msg_reset(struct asi_dcp_av_rx_msg *msg)
{
    msg->total = 0u;
    msg->received = 0u;
    msg->intf_id = 0u;
    msg->next_seq = 0u;
}

int asi_dcp_av_rx_fragment(struct asi_dcp_av_rx_msg *msg, const uint8_t *entry, size_t size)
{
    uint32_t total, body;
    uint16_t intf_id;
    uint8_t seq;

    if (!msg || !msg->buf || !entry)
        return ASI_DCP_AV_ERR_ARGUMENT;
    if (size <= ASI_DCP_AV_FRAG_HDR_SIZE ||
        size - ASI_DCP_AV_FRAG_HDR_SIZE > ASI_DCP_AV_MSG_MAX)
        return ASI_DCP_AV_ERR_PROTO;
    body = (uint32_t)(size - ASI_DCP_AV_FRAG_HDR_SIZE);
    seq = entry[0];
    intf_id = rd16(entry + 2u);
    total = rd32(entry + 4u);

    if (msg->received != 0u &&
        (msg->total != total || msg->intf_id != intf_id || msg->next_seq != seq ||
         body > total - msg->received)) {
        /* The rest never came: this entry starts the next message. */
        rx_msg_reset(msg);
        msg->dropped++;
    }
    if (msg->received == 0u) {
        if (total == 8u && body == 8u)
            return ASI_DCP_AV_RX_EMPTY;
        if (total < ASI_DCP_AV_MSG_MIN || total > ASI_DCP_AV_MSG_MAX || body > total)
            return ASI_DCP_AV_ERR_PROTO;
        msg->total = total;
        msg->intf_id = intf_id;
        if (msg->cap >= ASI_DCP_AV_FRAG_HDR_SIZE)
            memcpy(msg->buf, entry, ASI_DCP_AV_FRAG_HDR_SIZE);
    }
    if ((size_t)total + ASI_DCP_AV_FRAG_HDR_SIZE <= msg->cap)
        memcpy(msg->buf + ASI_DCP_AV_FRAG_HDR_SIZE + msg->received,
               entry + ASI_DCP_AV_FRAG_HDR_SIZE, body);
    msg->received += body;
    msg->next_seq = (uint8_t)(seq + 1u);
    if (msg->received < total)
        return ASI_DCP_AV_RX_PARTIAL;

    rx_msg_reset(msg);
    if ((size_t)total + ASI_DCP_AV_FRAG_HDR_SIZE > msg->cap) {
        msg->dropped++;
        return ASI_DCP_AV_ERR_RANGE;
    }
    return ASI_DCP_AV_RX_COMPLETE;
}

int asi_dcp_av_pack_inline_call(uint32_t tag, uint16_t group, uint32_t command,
                                const void *data, size_t data_len, size_t data_field,
                                size_t wire_len, uint8_t *out, size_t cap, size_t *out_len)
{
    uint8_t *call;
    size_t total;

    if (!out || !out_len || (!data && data_len != 0u))
        return ASI_DCP_AV_ERR_ARGUMENT;
    if (wire_len > ASI_DCP_AV_MSG_MAX || data_field > wire_len || data_len > data_field)
        return ASI_DCP_AV_ERR_RANGE;
    total = ASI_DCP_AV_INLINE_DESC_SIZE + ASI_DCP_AV_CALL_HDR_SIZE + wire_len;
    if (total > cap)
        return ASI_DCP_AV_ERR_RANGE;

    memset(out, 0, total);
    wr32(out, tag);
    wr32(out + 4u, (uint32_t)(ASI_DCP_AV_CALL_HDR_SIZE + wire_len));
    call = out + ASI_DCP_AV_INLINE_DESC_SIZE;
    wr16(call + CALL_GROUP, group);
    wr32(call + CALL_COMMAND, command);
    wr32(call + CALL_DATA_LEN, (uint32_t)data_field);
    wr32(call + CALL_MAGIC, EPIC_SVC_CALL_MAGIC);
    if (data_len != 0u)
        memcpy(call + ASI_DCP_AV_CALL_HDR_SIZE, data, data_len);
    *out_len = total;
    return ASI_DCP_AV_OK;
}

int asi_dcp_av_parse_inline_reply(const uint8_t *payload, size_t len, uint32_t tag,
                                  uint16_t group, uint32_t command,
                                  const uint8_t **data_out, size_t *data_len_out,
                                  uint32_t *ioreturn)
{
    const uint8_t *call;
    size_t data_len;

    if (!payload || !data_out || !data_len_out || !ioreturn)
        return ASI_DCP_AV_ERR_ARGUMENT;
    if (len < ASI_DCP_AV_INLINE_DESC_SIZE || rd32(payload) != tag)
        return ASI_DCP_AV_ERR_NOT_FOUND;
    if (len == ASI_DCP_AV_INLINE_DESC_SIZE) {
        /* Refused: the descriptor alone, an IOReturn in place of the length. */
        *ioreturn = rd32(payload + 4u);
        return ASI_DCP_AV_ERR_FIRMWARE;
    }
    if (len < ASI_DCP_AV_INLINE_DESC_SIZE + ASI_DCP_AV_CALL_HDR_SIZE)
        return ASI_DCP_AV_ERR_PROTO;
    call = payload + ASI_DCP_AV_INLINE_DESC_SIZE;
    if (rd32(call + CALL_MAGIC) != EPIC_SVC_CALL_MAGIC ||
        rd16(call + CALL_GROUP) != group || rd32(call + CALL_COMMAND) != command)
        return ASI_DCP_AV_ERR_NOT_FOUND;
    data_len = len - ASI_DCP_AV_INLINE_DESC_SIZE - ASI_DCP_AV_CALL_HDR_SIZE;
    if (rd32(call + CALL_DATA_LEN) > data_len)
        return ASI_DCP_AV_ERR_PROTO;
    *ioreturn = 0u;
    *data_out = call + ASI_DCP_AV_CALL_HDR_SIZE;
    *data_len_out = data_len;
    return ASI_DCP_AV_OK;
}

bool asi_dcp_av_ioreturn_is_replacing(uint32_t ioreturn)
{
    return ioreturn == ASI_DCP_AV_IORET_NO_DEVICE || ioreturn == ASI_DCP_AV_IORET_OFFLINE ||
           ioreturn == ASI_DCP_AV_IORET_NOT_READY;
}

uint32_t asi_dcp_av_v27_command(enum asi_dcp_av_link_op op)
{
    switch (op) {
    case ASI_DCP_AV_OP_OPEN:      return ASI_DCP_AV_V27_CMD_OPEN;
    case ASI_DCP_AV_OP_CLOSE:     return ASI_DCP_AV_V27_CMD_CLOSE;
    case ASI_DCP_AV_OP_PREPARE:   return ASI_DCP_AV_V27_CMD_PREPARE;
    case ASI_DCP_AV_OP_START:     return ASI_DCP_AV_V27_CMD_START_LINK;
    case ASI_DCP_AV_OP_STOP:      return ASI_DCP_AV_V27_CMD_STOP_LINK;
    case ASI_DCP_AV_OP_UNPREPARE: return ASI_DCP_AV_V27_CMD_UNPREPARE;
    case ASI_DCP_AV_OP_QUERY:     return ASI_DCP_AV_V27_CMD_LINK_QUERY;
    default:                      return 0u;
    }
}

void asi_dcp_av_default_sink_caps(struct asi_dcp_av_sink_caps *caps)
{
    if (!caps)
        return;
    caps->present = true;
    caps->max_channels = 2u;
    caps->rate_mask = ASI_DCP_AV_RATE_32000 | ASI_DCP_AV_RATE_44100 | ASI_DCP_AV_RATE_48000;
    caps->bitdepth_mask = ASI_DCP_AV_BITS_16 | ASI_DCP_AV_BITS_24;
    caps->speaker_alloc = 0x01u; /* FL/FR */
}

int asi_dcp_av_check_open_reply(const uint8_t *reply, size_t len)
{
    uint32_t status;
    uint64_t opened;

    if (!reply || len < ASI_DCP_AV_OPEN_SIZE)
        return ASI_DCP_AV_ERR_ARGUMENT;
    /* Linux av.c: status at +0 (must be 0), opened boolean at +16 (non-zero). */
    status = rd32(reply);
    opened = rd64(reply + 16u);
    if (status != 0u || opened == 0u)
        return ASI_DCP_AV_ERR_FIRMWARE;
    return ASI_DCP_AV_OK;
}

int asi_dcp_av_check_close_reply(const uint8_t *reply, size_t len)
{
    if (!reply || len < ASI_DCP_AV_CLOSE_SIZE)
        return ASI_DCP_AV_ERR_ARGUMENT;
    return (rd32(reply) == 0u) ? ASI_DCP_AV_OK : ASI_DCP_AV_ERR_FIRMWARE;
}

int asi_dcp_av_pack_link_body(const uint8_t *cookie, size_t cookie_len,
                              uint8_t body_out[ASI_DCP_AV_LINK_BODY_SIZE])
{
    if (!cookie || !body_out)
        return ASI_DCP_AV_ERR_ARGUMENT;
    if (cookie_len != ASI_DCP_AV_COOKIE_SIZE_V27 &&
        cookie_len != ASI_DCP_AV_COOKIE_SIZE_LEGACY)
        return ASI_DCP_AV_ERR_RANGE;
    memset(body_out, 0, ASI_DCP_AV_LINK_BODY_SIZE);
    memcpy(body_out, cookie, cookie_len);
    return ASI_DCP_AV_OK;
}

int asi_dcp_av_check_link_reply(const uint8_t *reply, size_t len, uint32_t *fw_status)
{
    uint32_t status;

    if (!reply || len < ASI_DCP_AV_LINK_BODY_SIZE)
        return ASI_DCP_AV_ERR_ARGUMENT;
    /* Linux av.c: 14.7 external link methods return status at reply+48 (0 = OK). */
    status = rd32(reply + 48u);
    if (fw_status)
        *fw_status = status;
    return (status == 0u) ? ASI_DCP_AV_OK : ASI_DCP_AV_ERR_FIRMWARE;
}

int asi_dcp_av_v27_pack_link_format(uint32_t channels, uint32_t sample_bits,
                                    uint32_t sample_rate,
                                    uint8_t body_out[ASI_DCP_AV_LINK_BODY_SIZE])
{
    if (!body_out)
        return ASI_DCP_AV_ERR_ARGUMENT;
    if (channels == 0u || channels > 8u || sample_rate == 0u ||
        (sample_bits != 16u && sample_bits != 20u && sample_bits != 24u))
        return ASI_DCP_AV_ERR_RANGE;
    memset(body_out, 0, ASI_DCP_AV_LINK_BODY_SIZE);
    wr32(body_out + 0u, ASI_DCP_AV_FMT_LPCM);
    wr32(body_out + 4u, channels);
    wr32(body_out + 8u, sample_bits);
    wr32(body_out + 12u, sample_rate);
    return ASI_DCP_AV_OK;
}

int asi_dcp_av_v27_pack_link_query(uint8_t body_out[ASI_DCP_AV_LINK_BODY_SIZE])
{
    if (!body_out)
        return ASI_DCP_AV_ERR_ARGUMENT;
    memset(body_out, 0, ASI_DCP_AV_LINK_BODY_SIZE);
    wr32(body_out + ASI_DCP_AV_V27_QUERY_ARG, 1u);
    return ASI_DCP_AV_OK;
}

int asi_dcp_av_v27_check_link_reply(const uint8_t *reply, size_t len, uint32_t *fw_status)
{
    uint32_t status;

    if (!reply || len < ASI_DCP_AV_LINK_BODY_SIZE)
        return ASI_DCP_AV_ERR_ARGUMENT;
    status = rd32(reply);
    if (fw_status)
        *fw_status = status;
    return (status == 1u) ? ASI_DCP_AV_OK : ASI_DCP_AV_ERR_FIRMWARE;
}

int asi_dcp_av_pack_osobj_req(uint64_t max_output_size,
                              uint8_t hdr_out[ASI_DCP_AV_OSOBJ_HDR_SIZE])
{
    if (!hdr_out || max_output_size == 0u)
        return ASI_DCP_AV_ERR_ARGUMENT;
    memset(hdr_out, 0, ASI_DCP_AV_OSOBJ_HDR_SIZE);
    wr64(hdr_out, max_output_size);
    return ASI_DCP_AV_OK;
}

int asi_dcp_av_parse_osobj_reply(const uint8_t *reply, size_t reply_len,
                                 const uint8_t **payload_out, size_t *payload_len_out)
{
    uint64_t used;

    if (!reply || !payload_out || !payload_len_out)
        return ASI_DCP_AV_ERR_ARGUMENT;
    if (reply_len < ASI_DCP_AV_OSOBJ_HDR_SIZE)
        return ASI_DCP_AV_ERR_RANGE;

    /* Linux av.c: used_size sits at hdr+32 (after max_size + 24 pad bytes). */
    used = rd64(reply + 32u);
    if (used > (uint64_t)(reply_len - ASI_DCP_AV_OSOBJ_HDR_SIZE))
        return ASI_DCP_AV_ERR_RANGE;

    *payload_out = reply + ASI_DCP_AV_OSOBJ_HDR_SIZE;
    *payload_len_out = (size_t)used;
    return ASI_DCP_AV_OK;
}

/* ---- Apple OSSerialize binary (0xd3) parser (matches Linux parser.c) ---- */

struct os_ctx {
    const uint8_t *blob;
    size_t len;
    size_t pos;
};

struct os_tag {
    uint32_t size;
    uint32_t type;
    bool last;
};

static int os_read_bytes(struct os_ctx *c, size_t n, const uint8_t **out)
{
    if (c->pos > c->len || n > c->len - c->pos)
        return ASI_DCP_AV_ERR_PROTO;
    *out = c->blob + c->pos;
    c->pos += n;
    return ASI_DCP_AV_OK;
}

static int os_read_tag(struct os_ctx *c, struct os_tag *t)
{
    const uint8_t *p;
    uint32_t raw;

    /* Align up to 4 bytes */
    if (c->pos > (size_t)-4)
        return ASI_DCP_AV_ERR_PROTO;
    c->pos = (c->pos + 3u) & ~(size_t)3u;

    if (os_read_bytes(c, 4u, &p) != ASI_DCP_AV_OK)
        return ASI_DCP_AV_ERR_PROTO;
    raw = rd32(p);
    if (((raw >> 29) & 3u) != 0u)
        return ASI_DCP_AV_ERR_PROTO;

    t->size = raw & 0x00ffffffu;
    t->type = (raw >> 24) & 0x1fu;
    t->last = ((raw >> 31) & 1u) != 0u;
    return ASI_DCP_AV_OK;
}

static int os_skip_value(struct os_ctx *c, uint32_t depth)
{
    struct os_tag t;
    const uint8_t *dummy;
    uint32_t count;
    uint32_t i;
    int rc;

    if (depth >= OS_PARSE_MAX_DEPTH)
        return ASI_DCP_AV_ERR_PROTO;
    rc = os_read_tag(c, &t);
    if (rc != ASI_DCP_AV_OK)
        return rc;

    switch (t.type) {
    case OS_TYPE_DICT:
    case OS_TYPE_ARRAY:
        if (t.type == OS_TYPE_DICT && t.size > 0x7fffffu)
            return ASI_DCP_AV_ERR_PROTO;
        count = (t.type == OS_TYPE_DICT) ? (t.size * 2u) : t.size;
        for (i = 0u; i < count; ++i) {
            rc = os_skip_value(c, depth + 1u);
            if (rc != ASI_DCP_AV_OK)
                return rc;
        }
        return ASI_DCP_AV_OK;

    case OS_TYPE_INT64:
        return os_read_bytes(c, 8u, &dummy);

    case OS_TYPE_SYMBOL:
    case OS_TYPE_STRING:
    case OS_TYPE_BLOB:
        return os_read_bytes(c, t.size, &dummy);

    case OS_TYPE_BOOL:
        return ASI_DCP_AV_OK;

    default:
        return ASI_DCP_AV_ERR_PROTO;
    }
}

static bool os_consume_key(struct os_ctx *c, const char *specimen)
{
    struct os_ctx probe = *c;
    struct os_tag t;
    const uint8_t *p;
    size_t slen = strlen(specimen);

    if (os_read_tag(&probe, &t) != ASI_DCP_AV_OK)
        return false;
    if (t.type != OS_TYPE_STRING && t.type != OS_TYPE_SYMBOL)
        return false;
    if (os_read_bytes(&probe, t.size, &p) != ASI_DCP_AV_OK)
        return false;

    if (t.size == slen && memcmp(p, specimen, slen) == 0) {
        *c = probe;
        return true;
    }
    if (t.size == slen + 1u && p[slen] == 0u && memcmp(p, specimen, slen) == 0) {
        *c = probe;
        return true;
    }
    return false;
}

static int os_read_int64(struct os_ctx *c, int64_t *val)
{
    struct os_tag t;
    const uint8_t *p;
    int rc;

    rc = os_read_tag(c, &t);
    if (rc != ASI_DCP_AV_OK)
        return rc;
    if (t.type != OS_TYPE_INT64)
        return ASI_DCP_AV_ERR_PROTO;
    rc = os_read_bytes(c, 8u, &p);
    if (rc != ASI_DCP_AV_OK)
        return rc;
    *val = (int64_t)rd64(p);
    return ASI_DCP_AV_OK;
}

static int parse_chan_layout_array(struct os_ctx *c, uint32_t *chan_mask_out)
{
    struct os_tag arr;
    uint32_t i;
    int rc;

    rc = os_read_tag(c, &arr);
    if (rc != ASI_DCP_AV_OK || arr.type != OS_TYPE_ARRAY)
        return ASI_DCP_AV_ERR_PROTO;

    *chan_mask_out = 0u;
    for (i = 0u; i < arr.size; ++i) {
        struct os_tag dict;
        uint32_t k;

        rc = os_read_tag(c, &dict);
        if (rc != ASI_DCP_AV_OK || dict.type != OS_TYPE_DICT)
            return ASI_DCP_AV_ERR_PROTO;

        for (k = 0u; k < dict.size; ++k) {
            if (os_consume_key(c, "ActiveChannelCount")) {
                int64_t nch = 0;
                rc = os_read_int64(c, &nch);
                if (rc != ASI_DCP_AV_OK)
                    return rc;
                if (nch >= 1 && nch <= 16)
                    *chan_mask_out |= (1u << (uint32_t)nch);
            } else {
                rc = os_skip_value(c, 1u);
                if (rc == ASI_DCP_AV_OK)
                    rc = os_skip_value(c, 1u);
                if (rc != ASI_DCP_AV_OK)
                    return rc;
            }
        }
    }
    return ASI_DCP_AV_OK;
}

static uint8_t rate_to_cta_bit(uint32_t rate)
{
    switch (rate) {
    case 32000u:  return ASI_DCP_AV_RATE_32000;
    case 44100u:  return ASI_DCP_AV_RATE_44100;
    case 48000u:  return ASI_DCP_AV_RATE_48000;
    case 88200u:  return ASI_DCP_AV_RATE_88200;
    case 96000u:  return ASI_DCP_AV_RATE_96000;
    case 176400u: return ASI_DCP_AV_RATE_176400;
    case 192000u: return ASI_DCP_AV_RATE_192000;
    default:      return 0u;
    }
}

static uint8_t bits_to_cta_bit(uint32_t bits)
{
    switch (bits) {
    case 16u: return ASI_DCP_AV_BITS_16;
    case 20u: return ASI_DCP_AV_BITS_20;
    case 24u: return ASI_DCP_AV_BITS_24;
    default:  return 0u;
    }
}

int asi_dcp_av_parse_elements_blob(const uint8_t *blob, size_t len,
                                   struct asi_dcp_av_element_table *table_out,
                                   struct asi_dcp_av_sink_caps *caps_out)
{
    struct os_ctx c;
    struct os_tag top;
    uint32_t i;
    int rc;

    if (!blob || len < 8u || !table_out)
        return ASI_DCP_AV_ERR_ARGUMENT;

    memset(table_out, 0, sizeof(*table_out));
    if (caps_out)
        memset(caps_out, 0, sizeof(*caps_out));

    c.blob = blob;
    c.len = len;
    c.pos = (blob[0] == 0xd3u) ? 4u : 0u;

    rc = os_read_tag(&c, &top);
    if (rc != ASI_DCP_AV_OK || top.type != OS_TYPE_ARRAY)
        return ASI_DCP_AV_ERR_PROTO;

    for (i = 0u; i < top.size; ++i) {
        struct os_tag dict;
        struct asi_dcp_av_element elem;
        uint32_t k;

        memset(&elem, 0, sizeof(elem));
        rc = os_read_tag(&c, &dict);
        if (rc != ASI_DCP_AV_OK || dict.type != OS_TYPE_DICT)
            return ASI_DCP_AV_ERR_PROTO;

        for (k = 0u; k < dict.size; ++k) {
            if (os_consume_key(&c, "StreamSampleRate")) {
                int64_t v = 0;
                rc = os_read_int64(&c, &v);
                if (rc != ASI_DCP_AV_OK)
                    return rc;
                if (v > 0 && v <= 384000)
                    elem.sample_rate = (uint32_t)v;
            } else if (os_consume_key(&c, "SampleSize")) {
                int64_t v = 0;
                rc = os_read_int64(&c, &v);
                if (rc != ASI_DCP_AV_OK)
                    return rc;
                if (v > 0 && v <= 32)
                    elem.sample_bits = (uint32_t)v;
            } else if (os_consume_key(&c, "AudioChannelLayoutElements")) {
                rc = parse_chan_layout_array(&c, &elem.channel_mask);
                if (rc != ASI_DCP_AV_OK)
                    return rc;
            } else if (os_consume_key(&c, "ElementData")) {
                struct os_tag bt;
                const uint8_t *bp;
                rc = os_read_tag(&c, &bt);
                if (rc != ASI_DCP_AV_OK || bt.type != OS_TYPE_BLOB)
                    return ASI_DCP_AV_ERR_PROTO;
                rc = os_read_bytes(&c, bt.size, &bp);
                if (rc != ASI_DCP_AV_OK)
                    return rc;
                if (bt.size == ASI_DCP_AV_COOKIE_SIZE_V27 ||
                    bt.size == ASI_DCP_AV_COOKIE_SIZE_LEGACY) {
                    memcpy(elem.cookie, bp, bt.size);
                    elem.cookie_len = (uint8_t)bt.size;
                }
            } else {
                rc = os_skip_value(&c, 1u);
                if (rc == ASI_DCP_AV_OK)
                    rc = os_skip_value(&c, 1u);
                if (rc != ASI_DCP_AV_OK)
                    return rc;
            }
        }

        if (elem.sample_rate != 0u && elem.sample_bits != 0u &&
            elem.channel_mask != 0u && elem.cookie_len != 0u) {
            if (table_out->count < ASI_DCP_AV_MAX_ELEMENTS)
                table_out->items[table_out->count++] = elem;

            if (caps_out) {
                uint32_t ch;
                caps_out->present = true;
                caps_out->rate_mask |= rate_to_cta_bit(elem.sample_rate);
                caps_out->bitdepth_mask |= bits_to_cta_bit(elem.sample_bits);
                for (ch = 2u; ch <= 8u; ++ch) {
                    if ((elem.channel_mask & (1u << ch)) != 0u &&
                        ch > caps_out->max_channels)
                        caps_out->max_channels = (uint8_t)ch;
                }
            }
        }
    }

    if (caps_out && caps_out->present) {
        if (caps_out->max_channels < 2u)
            caps_out->max_channels = 2u;
        caps_out->speaker_alloc = 0x01u;
    }

    return (table_out->count > 0u) ? ASI_DCP_AV_OK : ASI_DCP_AV_ERR_NOT_FOUND;
}

int asi_dcp_av_select_cookie(const struct asi_dcp_av_element_table *table,
                             uint32_t sample_rate, uint32_t sample_bits,
                             uint32_t channels,
                             uint8_t cookie_out[ASI_DCP_AV_COOKIE_SIZE_V27],
                             uint8_t *cookie_len_out)
{
    uint32_t i;

    if (!table || !cookie_out || !cookie_len_out || channels == 0u || channels > 16u)
        return ASI_DCP_AV_ERR_ARGUMENT;

    for (i = 0u; i < table->count; ++i) {
        const struct asi_dcp_av_element *e = &table->items[i];
        if (e->sample_rate == sample_rate &&
            e->sample_bits == sample_bits &&
            (e->channel_mask & (1u << channels)) != 0u &&
            e->cookie_len != 0u) {
            memset(cookie_out, 0, ASI_DCP_AV_COOKIE_SIZE_V27);
            memcpy(cookie_out, e->cookie, e->cookie_len);
            *cookie_len_out = e->cookie_len;
            return ASI_DCP_AV_OK;
        }
    }

    /* Fallback: if 24-bit requested and sink only advertises 16-bit (or vice versa)
     * at the same rate & channel count, match on rate + channels. */
    for (i = 0u; i < table->count; ++i) {
        const struct asi_dcp_av_element *e = &table->items[i];
        if (e->sample_rate == sample_rate &&
            (e->channel_mask & (1u << channels)) != 0u &&
            e->cookie_len != 0u) {
            memset(cookie_out, 0, ASI_DCP_AV_COOKIE_SIZE_V27);
            memcpy(cookie_out, e->cookie, e->cookie_len);
            *cookie_len_out = e->cookie_len;
            return ASI_DCP_AV_OK;
        }
    }

    return ASI_DCP_AV_ERR_NOT_FOUND;
}

bool asi_dcp_av_is_terminate_report(const uint8_t *data, size_t len)
{
    if (!data || len < CALL_MAGIC + 4u)
        return false;
    return rd32(data + CALL_MAGIC) == EPIC_SVC_CALL_MAGIC &&
           rd16(data + CALL_GROUP) == ASI_DCP_AV_GROUP_REPORT &&
           rd32(data + CALL_COMMAND) == ASI_DCP_AV_REPORT_TERMINATE;
}
