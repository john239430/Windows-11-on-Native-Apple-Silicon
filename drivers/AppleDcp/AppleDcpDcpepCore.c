/* SPDX-License-Identifier: MIT */
#include "AppleDcpDcpepCore.h"

#include <string.h>

/*
 * Little-endian byte marshaling helpers, mirroring apple_afk.c /
 * apple_dcp_iboot.c: the wire struct in apple_dcp_dcpep.h exists for
 * compile-time _Static_assert of sizeof()/offsetof() against dcpep.py's
 * struct.pack("<II", ...) layout; the functions below write/read explicit LE
 * bytes through those offsets instead of memcpy-ing the struct, so output
 * does not depend on host endianness or compiler struct-layout ABI.
 */

static void put_u32le(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
    p[2] = (uint8_t)((v >> 16) & 0xffu);
    p[3] = (uint8_t)((v >> 24) & 0xffu);
}

static void put_u64le(uint8_t *p, uint64_t v)
{
    put_u32le(p, (uint32_t)(v & UINT64_C(0xffffffff)));
    put_u32le(p + 4u, (uint32_t)(v >> 32));
}

static uint32_t get_u32le(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

/* ---- Message word pack/parse ---- */

uint8_t asi_dcpep_msg_type(uint64_t msg)
{
    return (uint8_t)(msg & ASI_DCPEP_TYPE_MASK);
}

uint64_t asi_dcpep_msg_set_shmem(uint64_t dva)
{
    uint64_t v = 0;
    v |= (dva << ASI_DCPEP_SETSHMEM_DVA_SHIFT) & ASI_DCPEP_SETSHMEM_DVA_MASK;
    v |= ((uint64_t)ASI_DCPEP_SETSHMEM_FLAG_SET <<
          ASI_DCPEP_SETSHMEM_FLAG_SHIFT) &
         ASI_DCPEP_SETSHMEM_FLAG_MASK;
    v |= (uint64_t)ASI_DCPEP_TYPE_SET_SHMEM;
    return v;
}

int asi_dcpep_msg_set_shmem_parse(uint64_t msg, uint64_t *dva, uint8_t *flag)
{
    if (dva == NULL || flag == NULL)
        return ASI_DCPEP_ERR_ARGUMENT;
    if (asi_dcpep_msg_type(msg) != ASI_DCPEP_TYPE_SET_SHMEM)
        return ASI_DCPEP_ERR_TYPE;

    *dva = (msg & ASI_DCPEP_SETSHMEM_DVA_MASK) >> ASI_DCPEP_SETSHMEM_DVA_SHIFT;
    *flag = (uint8_t)((msg & ASI_DCPEP_SETSHMEM_FLAG_MASK) >> ASI_DCPEP_SETSHMEM_FLAG_SHIFT);
    return ASI_DCPEP_OK;
}

uint64_t asi_dcpep_msg_init_complete(void)
{
    return (uint64_t)ASI_DCPEP_TYPE_INIT_COMPLETE;
}

bool asi_dcpep_msg_is_init_complete(uint64_t msg)
{
    return asi_dcpep_msg_type(msg) == ASI_DCPEP_TYPE_INIT_COMPLETE;
}

uint64_t asi_dcpep_msg(uint8_t ctx, bool ack, uint16_t off, uint32_t len)
{
    uint64_t v = 0;
    v |= ((uint64_t)len << ASI_DCPEP_MSG_LEN_SHIFT) & ASI_DCPEP_MSG_LEN_MASK;
    v |= ((uint64_t)off << ASI_DCPEP_MSG_OFF_SHIFT) & ASI_DCPEP_MSG_OFF_MASK;
    v |= ((uint64_t)ctx << ASI_DCPEP_MSG_CTX_SHIFT) & ASI_DCPEP_MSG_CTX_MASK;
    if (ack)
        v |= (uint64_t)1u << ASI_DCPEP_MSG_ACK_BIT;
    v |= (uint64_t)ASI_DCPEP_TYPE_MSG;
    return v;
}

int asi_dcpep_msg_parse(uint64_t msg, uint8_t *ctx, bool *ack, uint16_t *off, uint32_t *len)
{
    if (ctx == NULL || ack == NULL || off == NULL || len == NULL)
        return ASI_DCPEP_ERR_ARGUMENT;
    if (asi_dcpep_msg_type(msg) != ASI_DCPEP_TYPE_MSG)
        return ASI_DCPEP_ERR_TYPE;

    *len = (uint32_t)((msg & ASI_DCPEP_MSG_LEN_MASK) >> ASI_DCPEP_MSG_LEN_SHIFT);
    *off = (uint16_t)((msg & ASI_DCPEP_MSG_OFF_MASK) >> ASI_DCPEP_MSG_OFF_SHIFT);
    *ctx = (uint8_t)((msg & ASI_DCPEP_MSG_CTX_MASK) >> ASI_DCPEP_MSG_CTX_SHIFT);
    *ack = (msg & ((uint64_t)1u << ASI_DCPEP_MSG_ACK_BIT)) != 0;
    return ASI_DCPEP_OK;
}

/* ---- Channel geometry / index math ---- */

int asi_dcpep_channel_base(uint8_t ctx, uint32_t *base, uint32_t *size)
{
    if (base == NULL || size == NULL)
        return ASI_DCPEP_ERR_ARGUMENT;

    switch (ctx) {
    case ASI_DCPEP_CTX_CB:
        *base = ASI_DCPEP_CH_CB_BASE;
        break;
    case ASI_DCPEP_CTX_CMD:
        *base = ASI_DCPEP_CH_CMD_BASE;
        break;
    case ASI_DCPEP_CTX_ASYNC:
        *base = ASI_DCPEP_CH_ASYNC_BASE;
        break;
    case ASI_DCPEP_CTX_OOBCB:
        *base = ASI_DCPEP_CH_OOBCB_BASE;
        break;
    case ASI_DCPEP_CTX_OOBCMD:
        *base = ASI_DCPEP_CH_OOBCMD_BASE;
        break;
    case ASI_DCPEP_CTX_OOBASYNC:
        *base = ASI_DCPEP_CH_OOBASYNC_BASE;
        break;
    default:
        return ASI_DCPEP_ERR_ARGUMENT;
    }
    *size = ASI_DCPEP_CHANNEL_SIZE;
    return ASI_DCPEP_OK;
}

int asi_dcpep_channel_addr(uint64_t shmem_dva, uint8_t ctx, uint32_t off, uint64_t *addr)
{
    uint32_t base = 0, size = 0;
    int rc;

    if (addr == NULL)
        return ASI_DCPEP_ERR_ARGUMENT;

    rc = asi_dcpep_channel_base(ctx, &base, &size);
    if (rc != ASI_DCPEP_OK)
        return rc;

    *addr = shmem_dva + base + off;
    return ASI_DCPEP_OK;
}

bool asi_dcpep_channel_offset_valid(uint32_t off, uint32_t data_size)
{
    uint64_t end = (uint64_t)off + (uint64_t)data_size; /* dcpep.py:66 */
    return end <= ASI_DCPEP_CHANNEL_SIZE;
}

/* ---- Rx dispatch classification (dcpep.py:133-153) ---- */

int asi_dcpep_rx_classify(uint8_t ctx, bool ack, enum asi_dcpep_rx_route *route)
{
    if (route == NULL)
        return ASI_DCPEP_ERR_ARGUMENT;

    if (ack) {
        if (ctx == ASI_DCPEP_CTX_CMD || ctx == ASI_DCPEP_CTX_CB) {
            *route = ASI_DCPEP_RX_ACK_CMD;
            return ASI_DCPEP_OK;
        }
        if (ctx == ASI_DCPEP_CTX_OOBCMD || ctx == ASI_DCPEP_CTX_OOBCB) {
            *route = ASI_DCPEP_RX_ACK_OOBCMD;
            return ASI_DCPEP_OK;
        }
        return ASI_DCPEP_ERR_TYPE; /* dcpep.py:141 */
    }

    if (ctx == ASI_DCPEP_CTX_CB) {
        *route = ASI_DCPEP_RX_CB;
        return ASI_DCPEP_OK;
    }
    if (ctx == ASI_DCPEP_CTX_OOBCMD || ctx == ASI_DCPEP_CTX_OOBCB) {
        *route = ASI_DCPEP_RX_OOBCB; /* dcpep.py:145-146; H17G/v27 sends OOBCB */
        return ASI_DCPEP_OK;
    }
    if (ctx == ASI_DCPEP_CTX_ASYNC) {
        *route = ASI_DCPEP_RX_ASYNC;
        return ASI_DCPEP_OK;
    }
    if (ctx == ASI_DCPEP_CTX_OOBASYNC) {
        *route = ASI_DCPEP_RX_OOBASYNC;
        return ASI_DCPEP_OK;
    }
    return ASI_DCPEP_ERR_TYPE; /* dcpep.py:152 */
}

int asi_dcpep_route_channel_base(enum asi_dcpep_rx_route route, uint32_t *base, uint32_t *size)
{
    if (base == NULL || size == NULL)
        return ASI_DCPEP_ERR_ARGUMENT;

    switch (route) {
    case ASI_DCPEP_RX_CB:
        *base = ASI_DCPEP_CH_CB_BASE;
        break;
    case ASI_DCPEP_RX_OOBCB:
        *base = ASI_DCPEP_CH_OOBCB_BASE; /* not OOBCMD's base -- see header note */
        break;
    case ASI_DCPEP_RX_ASYNC:
        *base = ASI_DCPEP_CH_ASYNC_BASE;
        break;
    case ASI_DCPEP_RX_OOBASYNC:
        *base = ASI_DCPEP_CH_OOBASYNC_BASE;
        break;
    case ASI_DCPEP_RX_ACK_CMD:
    case ASI_DCPEP_RX_ACK_OOBCMD:
    default:
        return ASI_DCPEP_ERR_ARGUMENT;
    }
    *size = ASI_DCPEP_CHANNEL_SIZE;
    return ASI_DCPEP_OK;
}

/* ---- Tag encode/decode ---- */

void asi_dcpep_tag_encode(const char tag[4], uint8_t out[4])
{
    out[0] = (uint8_t)tag[3];
    out[1] = (uint8_t)tag[2];
    out[2] = (uint8_t)tag[1];
    out[3] = (uint8_t)tag[0];
}

void asi_dcpep_tag_decode(const uint8_t in[4], char tag_out[4])
{
    tag_out[0] = (char)in[3];
    tag_out[1] = (char)in[2];
    tag_out[2] = (char)in[1];
    tag_out[3] = (char)in[0];
}

bool asi_dcpep_tag_is_call(const char tag[4])
{
    return tag[0] == 'A';
}

bool asi_dcpep_tag_is_callback(const char tag[4])
{
    return tag[0] == 'D'; /* manager.py:53 */
}

int asi_dcpep_tag_parse_num(const char tag[4], char *kind, uint16_t *num)
{
    int i;

    if (tag == NULL || kind == NULL || num == NULL)
        return ASI_DCPEP_ERR_ARGUMENT;
    if (tag[0] != 'A' && tag[0] != 'D')
        return ASI_DCPEP_ERR_ARGUMENT;
    for (i = 1; i < 4; i++) {
        if (tag[i] < '0' || tag[i] > '9')
            return ASI_DCPEP_ERR_ARGUMENT;
    }

    *kind = tag[0];
    *num = (uint16_t)((tag[1] - '0') * 100 + (tag[2] - '0') * 10 + (tag[3] - '0'));
    return ASI_DCPEP_OK;
}

int asi_dcpep_tag_format(char kind, uint16_t num, char tag_out[4])
{
    if (tag_out == NULL)
        return ASI_DCPEP_ERR_ARGUMENT;
    if ((kind != 'A' && kind != 'D') || num > 999u)
        return ASI_DCPEP_ERR_ARGUMENT;

    tag_out[0] = kind;
    tag_out[1] = (char)('0' + (num / 100) % 10);
    tag_out[2] = (char)('0' + (num / 10) % 10);
    tag_out[3] = (char)('0' + num % 10);
    return ASI_DCPEP_OK;
}

/* ---- 12-byte call header pack/parse ---- */

int asi_dcpep_call_hdr_pack(const char tag[4], uint32_t in_len, uint32_t out_len,
                               uint8_t out[ASI_DCPEP_CALL_HDR_SIZE])
{
    if (tag == NULL || out == NULL)
        return ASI_DCPEP_ERR_ARGUMENT;

    asi_dcpep_tag_encode(tag, out + offsetof(struct asi_dcpep_call_hdr, tag));
    put_u32le(out + offsetof(struct asi_dcpep_call_hdr, in_len), in_len);
    put_u32le(out + offsetof(struct asi_dcpep_call_hdr, out_len), out_len);
    return ASI_DCPEP_OK;
}

int asi_dcpep_call_hdr_parse(const uint8_t in[ASI_DCPEP_CALL_HDR_SIZE], char tag_out[4],
                                uint32_t *in_len, uint32_t *out_len)
{
    if (in == NULL || tag_out == NULL || in_len == NULL || out_len == NULL)
        return ASI_DCPEP_ERR_ARGUMENT;

    asi_dcpep_tag_decode(in + offsetof(struct asi_dcpep_call_hdr, tag), tag_out);
    *in_len = get_u32le(in + offsetof(struct asi_dcpep_call_hdr, in_len));
    *out_len = get_u32le(in + offsetof(struct asi_dcpep_call_hdr, out_len));
    return ASI_DCPEP_OK;
}

uint32_t asi_dcpep_call_data_size(uint32_t in_len, uint32_t out_len)
{
    return ASI_DCPEP_CALL_HDR_SIZE + in_len + out_len; /* dcpep.py:65 */
}

uint32_t asi_dcpep_call_stride(uint32_t in_len, uint32_t out_len)
{
    uint32_t size = asi_dcpep_call_data_size(in_len, out_len);
    return (size + (ASI_DCPEP_STRIDE_ALIGN - 1)) & ~(ASI_DCPEP_STRIDE_ALIGN - 1); /* dcpep.py:73 */
}

uint32_t asi_dcpep_call_out_off(uint32_t off, uint32_t in_len)
{
    return off + ASI_DCPEP_CALL_HDR_SIZE + in_len; /* dcpep.py:71, 105 */
}

int asi_dcpep_call_pack(const char tag[4], const void *in, uint32_t in_len, uint32_t out_len,
                           uint8_t *out, size_t out_cap, uint32_t *data_size)
{
    size_t written;

    if (tag == NULL || out == NULL || data_size == NULL)
        return ASI_DCPEP_ERR_ARGUMENT;
    if (in_len > 0 && in == NULL)
        return ASI_DCPEP_ERR_ARGUMENT;

    written = (size_t)ASI_DCPEP_CALL_HDR_SIZE + in_len;
    if (out_cap < written)
        return ASI_DCPEP_ERR_RANGE;

    asi_dcpep_call_hdr_pack(tag, in_len, out_len, out);
    if (in_len > 0)
        memcpy(out + ASI_DCPEP_CALL_HDR_SIZE, in, in_len);

    *data_size = asi_dcpep_call_data_size(in_len, out_len);
    return ASI_DCPEP_OK;
}

int asi_dcpep_cb_parse(const uint8_t *chan_buf, size_t chan_buf_len, uint32_t off, uint32_t len,
                          char tag_out[4], uint32_t *in_len, uint32_t *out_len, size_t *in_data_off,
                          uint32_t *out_off)
{
    uint32_t il = 0, ol = 0;
    char tag[4];
    uint64_t end;

    if (chan_buf == NULL || tag_out == NULL || in_len == NULL || out_len == NULL ||
        in_data_off == NULL || out_off == NULL)
        return ASI_DCPEP_ERR_ARGUMENT;
    if (len < ASI_DCPEP_CALL_HDR_SIZE)
        return ASI_DCPEP_ERR_RANGE;

    end = (uint64_t)off + (uint64_t)len;
    if (end > (uint64_t)chan_buf_len)
        return ASI_DCPEP_ERR_RANGE;

    asi_dcpep_call_hdr_parse(chan_buf + off, tag, &il, &ol);
    if ((uint64_t)ASI_DCPEP_CALL_HDR_SIZE + il > len)
        return ASI_DCPEP_ERR_RANGE; /* in_data must fit inside [off, off+len) */

    memcpy(tag_out, tag, 4);
    *in_len = il;
    *out_len = ol;
    *in_data_off = (size_t)off + ASI_DCPEP_CALL_HDR_SIZE;
    *out_off = asi_dcpep_call_out_off(off, il);
    return ASI_DCPEP_OK;
}

/* ---- J414s / V13_5 A408 swap payload ---- */

#define SWAP_REC_FLAGS1_OFFSET 0x40u
#define SWAP_REC_FLAGS2_OFFSET 0x48u
#define SWAP_REC_SWAP_ID_OFFSET 0x50u
#define SWAP_REC_SURF_IDS_OFFSET 0x54u
#define SWAP_REC_RECT_SIZE 0x10u
#define SWAP_REC_SRC_RECTS_OFFSET 0x64u
#define SWAP_REC_SURF_FLAGS_OFFSET 0xA4u
#define SWAP_REC_DST_RECTS_OFFSET 0xC4u
#define SWAP_REC_SWAP_ENABLED_OFFSET 0x104u
#define SWAP_REC_SWAP_COMPLETED_OFFSET 0x108u
#define SWAP_REC_BG_COLOR_OFFSET 0x10Cu
#define SWAP_REC_BL_UNK_OFFSET 0x2E7u
#define SWAP_REC_BL_VALUE_OFFSET ASI_DCPEP_SWAP_BL_VALUE_OFFSET
#define SWAP_REC_BL_POWER_OFFSET ASI_DCPEP_SWAP_BL_POWER_OFFSET

#define IOSURFACE_FORMAT_OFFSET 11u
#define IOSURFACE_XFER_FUNC_OFFSET 19u
#define IOSURFACE_COLORSPACE_OFFSET 20u
#define IOSURFACE_STRIDE_OFFSET 21u
#define IOSURFACE_PIX_SIZE_OFFSET 25u
#define IOSURFACE_PEL_W_OFFSET 27u
#define IOSURFACE_PEL_H_OFFSET 28u
#define IOSURFACE_WIDTH_OFFSET 33u
#define IOSURFACE_HEIGHT_OFFSET 37u
#define IOSURFACE_BUF_SIZE_OFFSET 41u
#define IOSURFACE_SURFACE_ID_OFFSET 53u
#define IOSURFACE_COMPONENT_TYPES_OFFSET 57u
#define IOSURFACE_COMPONENT_TYPES_SIZE (3u * 8u)
#define IOSURFACE_HAS_COMP_OFFSET \
    (IOSURFACE_COMPONENT_TYPES_OFFSET + IOSURFACE_COMPONENT_TYPES_SIZE)
#define IOSURFACE_PLANES_OFFSET (IOSURFACE_HAS_COMP_OFFSET + 8u)
#define IOSURFACE_PLANES_SIZE (3u * 0x50u)
#define IOSURFACE_HAS_PLANES_OFFSET \
    (IOSURFACE_PLANES_OFFSET + IOSURFACE_PLANES_SIZE)
#define IOSURFACE_COMPRESSION_INFO_OFFSET (IOSURFACE_HAS_PLANES_OFFSET + 8u)
#define IOSURFACE_COMPRESSION_INFO_SIZE (3u * 0x34u)
#define IOSURFACE_HAS_COMPR_INFO_OFFSET \
    (IOSURFACE_COMPRESSION_INFO_OFFSET + \
     IOSURFACE_COMPRESSION_INFO_SIZE)
#define IOSURFACE_UNK_1F5_OFFSET (IOSURFACE_HAS_COMPR_INFO_OFFSET + 8u)
#define IOSURFACE_UNK_1F9_OFFSET (IOSURFACE_UNK_1F5_OFFSET + 4u)

static void put_rect(uint8_t *record, uint32_t offset, uint32_t width,
                     uint32_t height)
{
    put_u32le(record + offset, 0);
    put_u32le(record + offset + 4u, 0);
    put_u32le(record + offset + 8u, width);
    put_u32le(record + offset + 12u, height);
}

static void put_positioned_rect(uint8_t *record, uint32_t offset,
                                uint32_t x, uint32_t y, uint32_t width,
                                uint32_t height)
{
    put_u32le(record + offset, x);
    put_u32le(record + offset + 4u, y);
    put_u32le(record + offset + 8u, width);
    put_u32le(record + offset + 12u, height);
}

static void pack_linear_surface(uint8_t *surface, uint32_t surface_id,
                                uint32_t width, uint32_t height,
                                uint32_t stride, uint32_t buffer_size)
{
    memset(surface, 0, ASI_DCPEP_IOSURFACE_V13_5_SIZE);
    /* DCP_FORMAT_BGRA is fourcc('A','R','G','B'), serialized little-endian
     * as the ASCII bytes "ARGB" (iomfb_plane.h / m1n1 FourCC). */
    memcpy(surface + IOSURFACE_FORMAT_OFFSET, "ARGB", 4);
    surface[IOSURFACE_XFER_FUNC_OFFSET] = 13u; /* SDR */
    surface[IOSURFACE_COLORSPACE_OFFSET] = 1u;
    put_u32le(surface + IOSURFACE_STRIDE_OFFSET, stride);
    surface[IOSURFACE_PIX_SIZE_OFFSET] = 4u;
    surface[IOSURFACE_PEL_W_OFFSET] = 1u;
    surface[IOSURFACE_PEL_H_OFFSET] = 1u;
    put_u32le(surface + IOSURFACE_WIDTH_OFFSET, width);
    put_u32le(surface + IOSURFACE_HEIGHT_OFFSET, height);
    put_u32le(surface + IOSURFACE_BUF_SIZE_OFFSET, buffer_size);
    put_u32le(surface + IOSURFACE_SURFACE_ID_OFFSET, surface_id);
    /* V13.5 serializes the three fixed-capacity arrays even when plane_cnt is
     * zero.  m1n1's working J414s linear surface leaves those padded array
     * bytes zero but marks the component and plane pointers present.  The
     * old 0x88-byte shorthand omitted both regions, moved every later field,
     * and made DCP reject A408 with Ret=4 before any D589 could exist. */
    put_u64le(surface + IOSURFACE_HAS_COMP_OFFSET, 1);
    put_u64le(surface + IOSURFACE_HAS_PLANES_OFFSET, 1);
    put_u64le(surface + IOSURFACE_HAS_COMPR_INFO_OFFSET, 0);
    put_u32le(surface + IOSURFACE_UNK_1F5_OFFSET, 0);
    put_u32le(surface + IOSURFACE_UNK_1F9_OFFSET, 0);
}

int asi_dcpep_swap_start_v13_5_pack(
    uint32_t requested_swap_id,
    uint8_t out[ASI_DCPEP_SWAP_START_V13_5_INPUT_SIZE])
{
    if (out == NULL)
        return ASI_DCPEP_ERR_ARGUMENT;
    memset(out, 0, ASI_DCPEP_SWAP_START_V13_5_INPUT_SIZE);
    put_u32le(out, requested_swap_id);
    /* IOUserClient { handle, unk, flag1, flag2, padding }.  Asahi's
     * zero-handle client uses flag2=1 for the DCP-owned swap session. */
    out[17] = 1u;
    /* Both InOutPtr arguments are present; null markers follow the values. */
    out[20] = 0;
    out[21] = 0;
    return ASI_DCPEP_OK;
}

int asi_dcpep_swap_start_v13_5_response_parse(
    const uint8_t *response, size_t response_size, uint32_t *swap_id,
    uint32_t *ret)
{
    if (response == NULL || swap_id == NULL || ret == NULL)
        return ASI_DCPEP_ERR_ARGUMENT;
    if (response_size < ASI_DCPEP_SWAP_START_V13_5_OUTPUT_SIZE)
        return ASI_DCPEP_ERR_RANGE;
    *swap_id = get_u32le(response);
    *ret = get_u32le(response + 20u);
    return ASI_DCPEP_OK;
}

bool asi_dcpep_j414s_uses_timestamps(uint32_t width, uint32_t height,
                                       uint32_t refresh_hz)
{
    return refresh_hz == 120u &&
           ((width == 3024u && height == 1964u) ||
            (width == 3456u && height == 2234u));
}

int asi_dcpep_swap_rec_set_timestamps(
    uint8_t swap_record[ASI_DCPEP_SWAP_REC_V13_5_SIZE], uint64_t timestamp)
{
    if (swap_record == NULL || timestamp == 0)
        return ASI_DCPEP_ERR_ARGUMENT;
    put_u64le(swap_record + ASI_DCPEP_SWAP_TS1_OFFSET, timestamp);
    put_u64le(swap_record + ASI_DCPEP_SWAP_TS2_OFFSET, timestamp);
    put_u64le(swap_record + ASI_DCPEP_SWAP_TS3_OFFSET, timestamp);
    return ASI_DCPEP_OK;
}

int asi_dcpep_swap_submit_v13_5_validate(
    const struct asi_dcpep_swap_submit_v13_5 *config)
{
    uint64_t buffer_size64;

    if (config == NULL || config->surface_iova == 0 ||
        config->width == 0 || config->height == 0 || config->stride == 0 ||
        config->width > UINT32_MAX / 4u) {
        return ASI_DCPEP_ERR_ARGUMENT;
    }
    if (config->stride != config->width * 4u) {
        return ASI_DCPEP_ERR_RANGE;
    }
    /* Slot 0 is the inherited boot framebuffer and is documented unusable on
     * some machines; the blend range is 1..MAX_BLEND_SURFACES. */
    if (config->surface_slot == 0u ||
        config->surface_slot > ASI_DCPEP_SWAP_MAX_BLEND_SURFACES) {
        return ASI_DCPEP_ERR_ARGUMENT;
    }
    if (config->use_backlight &&
        config->backlight_power != 0u &&
        config->backlight_power != ASI_DCPEP_BACKLIGHT_POWER_ON) {
        return ASI_DCPEP_ERR_ARGUMENT;
    }
    if (config->cursor_visible) {
        if (config->cursor_surface_id == 0u ||
            config->cursor_surface_id == config->surface_id ||
            config->cursor_iova == 0u ||
            config->cursor_width == 0u || config->cursor_height == 0u ||
            config->cursor_width > ASI_DCPEP_CURSOR_SURFACE_MAX_WIDTH ||
            config->cursor_height > ASI_DCPEP_CURSOR_SURFACE_MAX_HEIGHT ||
            config->cursor_stride != config->cursor_width * 4u ||
            config->cursor_stride % ASI_DCPEP_BLEND_PITCH_ALIGNMENT != 0u ||
            config->cursor_rect_width < ASI_DCPEP_BLEND_MIN_WIDTH ||
            config->cursor_rect_height < ASI_DCPEP_BLEND_MIN_HEIGHT ||
            config->cursor_src_x >= config->cursor_width ||
            config->cursor_src_y >= config->cursor_height ||
            config->cursor_rect_width >
                config->cursor_width - config->cursor_src_x ||
            config->cursor_rect_height >
                config->cursor_height - config->cursor_src_y ||
            config->cursor_dst_x >= config->width ||
            config->cursor_dst_y >= config->height ||
            config->cursor_rect_width >
                config->width - config->cursor_dst_x ||
            config->cursor_rect_height >
                config->height - config->cursor_dst_y) {
            return ASI_DCPEP_ERR_RANGE;
        }
    }
    buffer_size64 = (uint64_t)config->stride * config->height;
    if (buffer_size64 > UINT32_MAX ||
        (config->use_timestamps && config->timestamp == 0)) {
        return config->use_timestamps ? ASI_DCPEP_ERR_ARGUMENT
                                      : ASI_DCPEP_ERR_RANGE;
    }
    return ASI_DCPEP_OK;
}

int asi_dcpep_swap_submit_v13_5_pack(
    const struct asi_dcpep_swap_submit_v13_5 *config,
    uint8_t out[ASI_DCPEP_SWAP_SUBMIT_V13_5_INPUT_SIZE])
{
    uint8_t *swap_record;
    uint8_t *surface;
    uint64_t buffer_size64;
    uint32_t index;
    uint32_t slot;
    uint32_t swap_enabled;
    const uint32_t cursor_slot = ASI_DCPEP_SWAP_PRIMARY_SLOT - 1u;
    size_t offset;
    int validate_status;

    if (out == NULL)
        return ASI_DCPEP_ERR_ARGUMENT;
    validate_status = asi_dcpep_swap_submit_v13_5_validate(config);
    if (validate_status != ASI_DCPEP_OK)
        return validate_status;
    buffer_size64 = (uint64_t)config->stride * config->height;

    memset(out, 0, ASI_DCPEP_SWAP_SUBMIT_V13_5_INPUT_SIZE);
    swap_record = out;
    put_u64le(swap_record + SWAP_REC_FLAGS1_OFFSET, UINT64_C(0x861202));
    put_u64le(swap_record + SWAP_REC_FLAGS2_OFFSET, UINT64_C(0x04));
    put_u32le(swap_record + SWAP_REC_SWAP_ID_OFFSET, config->swap_id);
    /* Every per-surface array in the swap record is slot-indexed: surf_ids
     * and surf_flags are u32[4], src_rect and dst_rect are dcp_rect[4].
     * Describe the surface in the same slot swap_enabled names. */
    slot = config->surface_slot;
    put_u32le(swap_record + SWAP_REC_SURF_IDS_OFFSET + slot * 4u,
              config->surface_id);
    put_rect(swap_record, SWAP_REC_SRC_RECTS_OFFSET + slot * SWAP_REC_RECT_SIZE,
             config->width, config->height);
    put_u32le(swap_record + SWAP_REC_SURF_FLAGS_OFFSET + slot * 4u, 1u);
    put_rect(swap_record, SWAP_REC_DST_RECTS_OFFSET + slot * SWAP_REC_RECT_SIZE,
             config->width, config->height);
    swap_enabled = UINT32_C(1) << slot;
    if (config->cursor_visible) {
        put_u32le(swap_record + SWAP_REC_SURF_IDS_OFFSET + cursor_slot * 4u,
                  config->cursor_surface_id);
        put_positioned_rect(
            swap_record,
            SWAP_REC_SRC_RECTS_OFFSET + cursor_slot * SWAP_REC_RECT_SIZE,
            config->cursor_src_x, config->cursor_src_y,
            config->cursor_rect_width, config->cursor_rect_height);
        put_u32le(swap_record + SWAP_REC_SURF_FLAGS_OFFSET +
                      cursor_slot * 4u,
                  1u);
        put_positioned_rect(
            swap_record,
            SWAP_REC_DST_RECTS_OFFSET + cursor_slot * SWAP_REC_RECT_SIZE,
            config->cursor_dst_x, config->cursor_dst_y,
            config->cursor_rect_width, config->cursor_rect_height);
        swap_enabled |= UINT32_C(1) << cursor_slot;
    } else if (config->cursor_clear) {
        /* Explicitly update cursor_slot with zeroed surface/rects/IOVA so DCP
         * disables the hardware cursor overlay instead of leaving the previous
         * cursor image frozen on screen when Windows hides/switches cursor. */
        swap_enabled |= UINT32_C(1) << cursor_slot;
    }
    if (config->clear_surfaces)
        swap_enabled |= ASI_DCPEP_SWAP_SET_BACKGROUND |
                        ASI_DCPEP_SWAP_STARTUP_CLEAR_MASK;
    put_u32le(swap_record + SWAP_REC_SWAP_ENABLED_OFFSET, swap_enabled);
    /* "These fields should be set together." */
    put_u32le(swap_record + SWAP_REC_SWAP_COMPLETED_OFFSET, swap_enabled);
    put_u32le(swap_record + SWAP_REC_BG_COLOR_OFFSET,
              config->clear_surfaces ? UINT32_C(0xFF000000) : 0u);
    put_u64le(swap_record + SWAP_REC_BL_UNK_OFFSET, 1u);
    put_u32le(swap_record + SWAP_REC_BL_VALUE_OFFSET,
              config->use_backlight ? config->backlight_dac
                                    : ASI_DCPEP_BACKLIGHT_DEFAULT_DAC);
    swap_record[SWAP_REC_BL_POWER_OFFSET] =
        config->use_backlight ? config->backlight_power
                              : ASI_DCPEP_BACKLIGHT_POWER_ON;
    if (config->use_timestamps &&
        asi_dcpep_swap_rec_set_timestamps(swap_record,
                                             config->timestamp) !=
            ASI_DCPEP_OK) {
        return ASI_DCPEP_ERR_ARGUMENT;
    }

    offset = ASI_DCPEP_SWAP_REC_V13_5_SIZE;
    for (index = 0; index < ASI_DCPEP_SWAP_SURFACE_COUNT; index++) {
        surface = out + offset;
        if (index == slot) {
            pack_linear_surface(surface, config->surface_id, config->width,
                                config->height, config->stride,
                                (uint32_t)buffer_size64);
        } else if (config->cursor_visible && index == cursor_slot) {
            pack_linear_surface(
                surface, config->cursor_surface_id, config->cursor_width,
                config->cursor_height, config->cursor_stride,
                config->cursor_stride * config->cursor_height);
        } else {
            memset(surface, 0, ASI_DCPEP_IOSURFACE_V13_5_SIZE);
        }
        offset += ASI_DCPEP_IOSURFACE_V13_5_SIZE;
    }
    for (index = 0; index < ASI_DCPEP_SWAP_SURFACE_COUNT; index++) {
        put_u64le(out + offset,
                  index == slot
                      ? config->surface_iova
                      : (config->cursor_visible && index == cursor_slot
                             ? config->cursor_iova
                             : 0));
        offset += sizeof(uint64_t);
    }
    /* V13.5's four opaque surface-address companions are zero for linear
     * scanout. */
    for (index = 0; index < ASI_DCPEP_SWAP_SURFACE_COUNT; index++) {
        put_u64le(out + offset, 0);
        offset += sizeof(uint64_t);
    }
    for (index = 0; index < ASI_DCPEP_SWAP_SURFACE2_COUNT; index++) {
        memset(out + offset, 0, ASI_DCPEP_IOSURFACE_V13_5_SIZE);
        offset += ASI_DCPEP_IOSURFACE_V13_5_SIZE;
    }
    for (index = 0; index < ASI_DCPEP_SWAP_SURFACE2_COUNT; index++) {
        put_u64le(out + offset, 0);
        offset += sizeof(uint64_t);
    }

    /* Scalar arguments: bool, double, ulong, bool, uint, and the input
     * pointer to the optional uint. */
    out[offset++] = 0;
    put_u64le(out + offset, 0);
    offset += sizeof(uint64_t);
    put_u64le(out + offset, 0);
    offset += sizeof(uint64_t);
    out[offset++] = 0;
    put_u32le(out + offset, 0);
    offset += sizeof(uint32_t);
    put_u32le(out + offset, 0);
    offset += sizeof(uint32_t);

    /* Pointer null markers are appended in method-argument order. */
    out[offset++] = 0; /* swap_rec */
    /* surf_null[]: false for each live slot, true for the rest. */
    for (index = 0; index < ASI_DCPEP_SWAP_SURFACE_COUNT; index++)
        out[offset++] =
            (index == slot ||
             (config->cursor_visible && index == cursor_slot)) ? 0 : 1;
    for (index = 0; index < ASI_DCPEP_SWAP_SURFACE2_COUNT; index++)
        out[offset++] = 1;
    out[offset++] = 0; /* unkOutBool is an output reference */
    out[offset++] = 1; /* unkCUintArray is unused */
    out[offset++] = 1; /* unkUintPtr is unused */

    if (offset > ASI_DCPEP_SWAP_SUBMIT_V13_5_INPUT_SIZE)
        return ASI_DCPEP_ERR_RANGE;
    /* Construct pads the input to a four-byte boundary. */
    while (offset < ASI_DCPEP_SWAP_SUBMIT_V13_5_INPUT_SIZE)
        out[offset++] = 0;
    return offset == ASI_DCPEP_SWAP_SUBMIT_V13_5_INPUT_SIZE
               ? ASI_DCPEP_OK
               : ASI_DCPEP_ERR_RANGE;
}

int asi_dcpep_swap_submit_v13_5_response_parse(
    const uint8_t *response, size_t response_size, uint8_t *out_bool,
    uint32_t *opaque_out, uint32_t *ret)
{
    if (response == NULL || out_bool == NULL || opaque_out == NULL || ret == NULL)
        return ASI_DCPEP_ERR_ARGUMENT;
    if (response_size < ASI_DCPEP_SWAP_SUBMIT_V13_5_OUTPUT_SIZE)
        return ASI_DCPEP_ERR_RANGE;
    *out_bool = response[0];
    *opaque_out = get_u32le(response + 1u);
    *ret = get_u32le(response + 5u);
    return ASI_DCPEP_OK;
}

/* ---- D589 swap_complete_ap_gated ---- */

int asi_dcpep_swap_complete_parse(const uint8_t *input, size_t input_size,
                                  struct asi_dcpep_swap_complete *out)
{
    if (input == NULL || out == NULL)
        return ASI_DCPEP_ERR_ARGUMENT;
    if (input_size < ASI_DCPEP_SWAP_COMPLETE_COMMON_PREFIX_SIZE)
        return ASI_DCPEP_ERR_RANGE;
    if (input_size > UINT32_MAX)
        return ASI_DCPEP_ERR_RANGE;

    memset(out, 0, sizeof(*out));
    out->swap_id = get_u32le(input + ASI_DCPEP_SWAP_COMPLETE_SWAP_ID_OFFSET);
    out->unk_bool = input[ASI_DCPEP_SWAP_COMPLETE_UNK_BOOL_OFFSET];
    out->input_size = (uint32_t)input_size;
    if (input_size == ASI_DCPEP_SWAP_COMPLETE_M1N1_V13_5_INPUT_SIZE)
        out->layout = ASI_DCPEP_SWAP_COMPLETE_LAYOUT_M1N1_V13_5;
    else if (input_size == ASI_DCPEP_SWAP_COMPLETE_ASAHI_V13_3_INPUT_SIZE)
        out->layout = ASI_DCPEP_SWAP_COMPLETE_LAYOUT_ASAHI_V13_3;
    else
        out->layout = ASI_DCPEP_SWAP_COMPLETE_LAYOUT_UNKNOWN;
    return ASI_DCPEP_OK;
}

int asi_dcpep_swap_abort_parse(const uint8_t *input, size_t input_size,
                               uint32_t *swap_id)
{
    if (input == NULL || swap_id == NULL)
        return ASI_DCPEP_ERR_ARGUMENT;
    if (input_size < ASI_DCPEP_SWAP_ABORT_INPUT_SIZE)
        return ASI_DCPEP_ERR_RANGE;
    *swap_id = get_u32le(input);
    return ASI_DCPEP_OK;
}

/* ---- Inbound callback plan ---- */

int asi_dcpep_cb_plan_build(const uint8_t *shmem, size_t shmem_size,
                            uint64_t message, struct asi_dcpep_cb_plan *out)
{
    uint8_t ctx;
    bool ack;
    uint16_t off;
    uint32_t len;
    uint32_t base;
    uint32_t size;
    size_t in_data_off;
    uint32_t out_off;
    int status;

    if (shmem == NULL || out == NULL)
        return ASI_DCPEP_ERR_ARGUMENT;

    status = asi_dcpep_msg_parse(message, &ctx, &ack, &off, &len);
    if (status != ASI_DCPEP_OK)
        return status;
    /* An ACK is the caller's own completion: dcpep.py:56-60 only flips a
     * pending-call flag and reads no channel buffer, so there is no plan to
     * build. */
    if (ack)
        return ASI_DCPEP_ERR_TYPE;

    status = asi_dcpep_rx_classify(ctx, false, &out->route);
    if (status != ASI_DCPEP_OK)
        return status;
    status = asi_dcpep_route_channel_base(out->route, &base, &size);
    if (status != ASI_DCPEP_OK)
        return status;
    if ((uint64_t)base + (uint64_t)size > (uint64_t)shmem_size)
        return ASI_DCPEP_ERR_RANGE;

    status = asi_dcpep_cb_parse(shmem + base, size, off, len, out->tag,
                                &out->in_len, &out->out_len, &in_data_off,
                                &out_off);
    if (status != ASI_DCPEP_OK)
        return status;
    /* asi_dcpep_cb_parse already proved off + len fits the channel, but the
     * reply region sits at off + 12 + in_len and is only reserved, never
     * carried in `len` when a callee under-declares. Re-check it against the
     * channel explicitly rather than trusting the header. */
    if ((uint64_t)out_off + (uint64_t)out->out_len > (uint64_t)size)
        return ASI_DCPEP_ERR_RANGE;

    out->ack_ctx = ctx;
    /* Asahi dcp_ack (iomfb.c:218-224): dcpep_msg(context, 0, 0) | ACK -- the
     * acknowledgement echoes the context the callback arrived on and carries
     * no offset or length. */
    out->ack_message = asi_dcpep_msg(ctx, true, 0, 0);
    out->channel_base = base;
    out->in_offset = base + (uint32_t)in_data_off;
    out->out_offset = base + out_off;
    return ASI_DCPEP_OK;
}

/* ---- Pinned methods (framing-level only; ipc.py, drivers/AppleDcp/README.md SS2.6) ---- */

const struct asi_dcpep_method asi_dcpep_pinned_methods[ASI_DCPEP_PINNED_METHODS_COUNT] = {
    {"A000", "late_init_signal", true}, /* ipc.py:595; payload Ver-gated (README UNKNOWN) */
    {"D000", "did_boot_signal", false}, /* ipc.py:603 */
    {"A407", "swap_start", true},       /* ipc.py:750 */
    {"A408", "swap_submit_dcp", true},  /* ipc.py:751; 7->14 params at V13_5, ipc.py:724,733 */
    /* The present-completion pair. Only D589's leading swap_id/unk_bool are
     * modeled; see the header's source-conflict note. */
    {"D589", "swap_complete_ap_gated", false},    /* ipc.py:860 */
    {"D591", "swap_complete_intent_gated", false}, /* ipc.py:862 */
    {"D592", "abort_swap_ap_gated", false},        /* ipc.py:863 */
};

int asi_dcpep_lookup_pinned(const char tag[4], const struct asi_dcpep_method **out)
{
    size_t i;

    if (tag == NULL || out == NULL)
        return ASI_DCPEP_ERR_ARGUMENT;

    for (i = 0; i < ASI_DCPEP_PINNED_METHODS_COUNT; i++) {
        if (memcmp(tag, asi_dcpep_pinned_methods[i].tag, 4) == 0) {
            *out = &asi_dcpep_pinned_methods[i];
            return ASI_DCPEP_OK;
        }
    }
    return ASI_DCPEP_ERR_NOT_FOUND;
}
