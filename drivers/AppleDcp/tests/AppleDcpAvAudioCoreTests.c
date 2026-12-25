/* SPDX-License-Identifier: MIT */
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "../AppleDcpAvAudioCore.h"

struct os_writer {
    uint8_t buf[2048];
    size_t pos;
};

static void ow_u32(struct os_writer *w, uint32_t v)
{
    assert(w->pos + 4u <= sizeof(w->buf));
    w->buf[w->pos + 0u] = (uint8_t)(v & 0xffu);
    w->buf[w->pos + 1u] = (uint8_t)((v >> 8) & 0xffu);
    w->buf[w->pos + 2u] = (uint8_t)((v >> 16) & 0xffu);
    w->buf[w->pos + 3u] = (uint8_t)((v >> 24) & 0xffu);
    w->pos += 4u;
}

static void ow_u64(struct os_writer *w, uint64_t v)
{
    ow_u32(w, (uint32_t)(v & 0xffffffffu));
    ow_u32(w, (uint32_t)(v >> 32));
}

static void ow_align4(struct os_writer *w)
{
    while ((w->pos & 3u) != 0u)
        w->buf[w->pos++] = 0u;
}

static void ow_tag(struct os_writer *w, uint32_t type, uint32_t size)
{
    ow_align4(w);
    ow_u32(w, ((type & 0x1fu) << 24) | (size & 0x00ffffffu));
}

static void ow_str(struct os_writer *w, const char *s)
{
    size_t n = strlen(s);
    ow_tag(w, 9u, (uint32_t)n);
    assert(w->pos + n <= sizeof(w->buf));
    memcpy(w->buf + w->pos, s, n);
    w->pos += n;
}

static void ow_int(struct os_writer *w, int64_t v)
{
    ow_tag(w, 4u, 8u);
    ow_u64(w, (uint64_t)v);
}

static void ow_blob(struct os_writer *w, const uint8_t *data, size_t n)
{
    ow_tag(w, 10u, (uint32_t)n);
    assert(w->pos + n <= sizeof(w->buf));
    memcpy(w->buf + w->pos, data, n);
    w->pos += n;
}

static void test_names_and_cmds(void)
{
    assert(asi_dcp_av_name_is_audio("dcpav-audio-interface-epic"));
    assert(asi_dcp_av_name_is_audio("dcpav-audio-interface-epic:0"));
    assert(asi_dcp_av_name_is_audio("dispext0:dcpav-audio-interface-epic:0"));
    /* What the 32-byte field leaves of it */
    assert(asi_dcp_av_name_is_audio("dispext0:dcpav-audio-interface-"));
    assert(asi_dcp_av_name_is_audio("dispext1:dcpav-audio-interface-"));
    assert(asi_dcp_av_name_is_cec("dispext0:dcpav-cec-interface-ep"));
    assert(asi_dcp_av_name_is_video("dispext0:dcpav-video-interface-"));
    assert(!asi_dcp_av_name_is_audio("dispext0:dcpav-video-interface-"));
    assert(!asi_dcp_av_name_is_audio("dispext0:dcpav-cec-interface-ep"));
    assert(!asi_dcp_av_name_is_video("dispext0:dcpav-audio-interface-"));
    /* Short without filling the field, or too little left to tell */
    assert(!asi_dcp_av_name_is_audio("dcpav-audio-interface-"));
    assert(!asi_dcp_av_name_is_audio("dispext0:dcpav-audio-interface"));
    assert(!asi_dcp_av_name_is_audio("dispext0-long-role-name:dcpav-audio"));
    assert(!asi_dcp_av_name_is_audio("dcpav-audio-interface-epicure"));
    assert(!asi_dcp_av_name_is_audio(""));
    assert(!asi_dcp_av_name_is_audio(NULL));
    assert(!asi_dcp_av_name_is_audio("disp0-service"));

    assert(asi_dcp_av_name_is_cec("dispext0:dcpav-cec-interface-epic:0"));
    assert(!asi_dcp_av_name_is_cec("dcpav-audio-interface-epic"));

    assert(asi_dcp_av_v27_command(ASI_DCP_AV_OP_OPEN) == 4u);
    assert(asi_dcp_av_v27_command(ASI_DCP_AV_OP_CLOSE) == 5u);
    assert(asi_dcp_av_v27_command(ASI_DCP_AV_OP_PREPARE) == 6u);
    assert(asi_dcp_av_v27_command(ASI_DCP_AV_OP_START) == 7u);
    assert(asi_dcp_av_v27_command(ASI_DCP_AV_OP_STOP) == 10u);
    assert(asi_dcp_av_v27_command(ASI_DCP_AV_OP_UNPREPARE) == 11u);
}

static void test_open_close_link_replies(void)
{
    uint8_t open_rep[ASI_DCP_AV_OPEN_SIZE];
    uint8_t close_rep[ASI_DCP_AV_CLOSE_SIZE];
    uint8_t link_rep[ASI_DCP_AV_LINK_BODY_SIZE];
    uint8_t link_req[ASI_DCP_AV_LINK_BODY_SIZE];
    uint8_t cookie[ASI_DCP_AV_COOKIE_SIZE_V27];
    uint32_t fw_st = 99u;

    memset(open_rep, 0, sizeof(open_rep));
    assert(asi_dcp_av_check_open_reply(open_rep, sizeof(open_rep)) == ASI_DCP_AV_ERR_FIRMWARE);
    open_rep[16] = 1u;
    assert(asi_dcp_av_check_open_reply(open_rep, sizeof(open_rep)) == ASI_DCP_AV_OK);
    open_rep[0] = 1u; /* nonzero status */
    assert(asi_dcp_av_check_open_reply(open_rep, sizeof(open_rep)) == ASI_DCP_AV_ERR_FIRMWARE);

    memset(close_rep, 0, sizeof(close_rep));
    assert(asi_dcp_av_check_close_reply(close_rep, sizeof(close_rep)) == ASI_DCP_AV_OK);
    close_rep[0] = 0x10u;
    assert(asi_dcp_av_check_close_reply(close_rep, sizeof(close_rep)) == ASI_DCP_AV_ERR_FIRMWARE);

    memset(cookie, 0x5Au, sizeof(cookie));
    assert(asi_dcp_av_pack_link_body(cookie, sizeof(cookie), link_req) == ASI_DCP_AV_OK);
    assert(memcmp(link_req, cookie, sizeof(cookie)) == 0);
    assert(link_req[32] == 0u && link_req[63] == 0u);

    memset(link_rep, 0, sizeof(link_rep));
    assert(asi_dcp_av_check_link_reply(link_rep, sizeof(link_rep), &fw_st) == ASI_DCP_AV_OK);
    assert(fw_st == 0u);
    link_rep[48] = 0x05u;
    assert(asi_dcp_av_check_link_reply(link_rep, sizeof(link_rep), &fw_st) == ASI_DCP_AV_ERR_FIRMWARE);

    assert(fw_st == 5u);

    /* Firmware 27: the stream's format in, 1 at +0 back. */
    {
        static const uint8_t want[16] = {
            1, 0, 0, 0, 2, 0, 0, 0, 24, 0, 0, 0, 0x80, 0xbb, 0, 0
        };
        size_t i;

        assert(asi_dcp_av_v27_pack_link_format(2u, 24u, 48000u, link_req) == ASI_DCP_AV_OK);
        assert(memcmp(link_req, want, sizeof(want)) == 0);
        for (i = sizeof(want); i < sizeof(link_req); ++i)
            assert(link_req[i] == 0u);
        assert(asi_dcp_av_v27_pack_link_format(0u, 24u, 48000u, link_req) == ASI_DCP_AV_ERR_RANGE);
        assert(asi_dcp_av_v27_pack_link_format(2u, 32u, 48000u, link_req) == ASI_DCP_AV_ERR_RANGE);

        assert(asi_dcp_av_v27_pack_link_query(link_req) == ASI_DCP_AV_OK);
        for (i = 0; i < sizeof(link_req); ++i)
            assert(link_req[i] == (i == 0x20u ? 1u : 0u));
        assert(asi_dcp_av_v27_command(ASI_DCP_AV_OP_QUERY) == 13u);

        memset(link_rep, 0, sizeof(link_rep));
        assert(asi_dcp_av_v27_check_link_reply(link_rep, sizeof(link_rep), &fw_st) ==
               ASI_DCP_AV_ERR_FIRMWARE && fw_st == 0u);
        link_rep[0] = 1u;
        assert(asi_dcp_av_v27_check_link_reply(link_rep, sizeof(link_rep), &fw_st) ==
               ASI_DCP_AV_OK && fw_st == 1u);
        assert(asi_dcp_av_v27_check_link_reply(link_rep, 16u, &fw_st) == ASI_DCP_AV_ERR_ARGUMENT);
    }
}

static void test_osobj_and_elements_parser(void)
{
    struct os_writer w;
    uint8_t cookie48[32], cookie44[32], picked[32];
    uint8_t osobj_req[ASI_DCP_AV_OSOBJ_HDR_SIZE];
    uint8_t osobj_rep[ASI_DCP_AV_OSOBJ_HDR_SIZE + 2048u];
    const uint8_t *payload = NULL;
    size_t payload_len = 0u;
    struct asi_dcp_av_element_table tbl;
    struct asi_dcp_av_sink_caps caps;
    uint8_t picked_len = 0u;
    size_t i;

    for (i = 0u; i < 32u; ++i) {
        cookie48[i] = (uint8_t)(0xA0u + i);
        cookie44[i] = (uint8_t)(0x40u + i);
    }

    memset(&w, 0, sizeof(w));
    ow_u32(&w, 0x000000d3u); /* Apple OSSerialize magic */
    ow_tag(&w, 2u, 2u);      /* top-level Array of 2 elements */

    /* Element 0: 48 kHz, 24-bit, 2ch + 6ch, unknown nested dict, 32B cookie */
    ow_tag(&w, 1u, 5u);
    ow_str(&w, "StreamSampleRate"); ow_int(&w, 48000);
    ow_str(&w, "SampleSize");       ow_int(&w, 24);
    ow_str(&w, "IgnoredKey");       ow_tag(&w, 11u, 1u); /* bool true */
    ow_str(&w, "AudioChannelLayoutElements");
    ow_tag(&w, 2u, 2u);
    ow_tag(&w, 1u, 1u); ow_str(&w, "ActiveChannelCount"); ow_int(&w, 2);
    ow_tag(&w, 1u, 2u); ow_str(&w, "ActiveChannelCount"); ow_int(&w, 6);
                        ow_str(&w, "ChannelLayout"); ow_tag(&w, 2u, 1u); ow_str(&w, "Front Left");
    ow_str(&w, "ElementData"); ow_blob(&w, cookie48, sizeof(cookie48));

    /* Element 1: 44.1 kHz, 16-bit, 2ch, 32B cookie */
    ow_tag(&w, 1u, 4u);
    ow_str(&w, "StreamSampleRate"); ow_int(&w, 44100);
    ow_str(&w, "SampleSize");       ow_int(&w, 16);
    ow_str(&w, "AudioChannelLayoutElements");
    ow_tag(&w, 2u, 1u);
    ow_tag(&w, 1u, 1u); ow_str(&w, "ActiveChannelCount"); ow_int(&w, 2);
    ow_str(&w, "ElementData"); ow_blob(&w, cookie44, sizeof(cookie44));

    assert(asi_dcp_av_pack_osobj_req(12000u, osobj_req) == ASI_DCP_AV_OK);
    memset(osobj_rep, 0, sizeof(osobj_rep));
    osobj_rep[32] = (uint8_t)(w.pos & 0xffu);
    osobj_rep[33] = (uint8_t)((w.pos >> 8) & 0xffu);
    memcpy(osobj_rep + ASI_DCP_AV_OSOBJ_HDR_SIZE, w.buf, w.pos);

    assert(asi_dcp_av_parse_osobj_reply(osobj_rep, ASI_DCP_AV_OSOBJ_HDR_SIZE + w.pos,
                                        &payload, &payload_len) == ASI_DCP_AV_OK);
    assert(payload_len == w.pos);

    assert(asi_dcp_av_parse_elements_blob(payload, payload_len, &tbl, &caps) == ASI_DCP_AV_OK);
    assert(tbl.count == 2u);
    assert(caps.present);
    assert(caps.max_channels == 6u);
    assert((caps.rate_mask & (ASI_DCP_AV_RATE_48000 | ASI_DCP_AV_RATE_44100)) ==
           (ASI_DCP_AV_RATE_48000 | ASI_DCP_AV_RATE_44100));
    assert((caps.bitdepth_mask & (ASI_DCP_AV_BITS_16 | ASI_DCP_AV_BITS_24)) ==
           (ASI_DCP_AV_BITS_16 | ASI_DCP_AV_BITS_24));

    assert(asi_dcp_av_select_cookie(&tbl, 48000u, 24u, 2u, picked, &picked_len) == ASI_DCP_AV_OK);
    assert(picked_len == 32u && memcmp(picked, cookie48, 32u) == 0);

    assert(asi_dcp_av_select_cookie(&tbl, 48000u, 24u, 6u, picked, &picked_len) == ASI_DCP_AV_OK);
    assert(picked_len == 32u && memcmp(picked, cookie48, 32u) == 0);

    assert(asi_dcp_av_select_cookie(&tbl, 44100u, 16u, 2u, picked, &picked_len) == ASI_DCP_AV_OK);
    assert(picked_len == 32u && memcmp(picked, cookie44, 32u) == 0);

    /* Fallback depth match (48 kHz 16-bit -> 48 kHz 24-bit element) */
    assert(asi_dcp_av_select_cookie(&tbl, 48000u, 16u, 2u, picked, &picked_len) == ASI_DCP_AV_OK);
    assert(memcmp(picked, cookie48, 32u) == 0);

    /* Unsupported rate */
    assert(asi_dcp_av_select_cookie(&tbl, 192000u, 24u, 2u, picked, &picked_len) ==
           ASI_DCP_AV_ERR_NOT_FOUND);

    /* Truncated blob must fail cleanly */
    assert(asi_dcp_av_parse_elements_blob(payload, 12u, &tbl, &caps) != ASI_DCP_AV_OK);
}

static void test_terminate_report(void)
{
    uint8_t rep[64];
    memset(rep, 0, sizeof(rep));
    rep[2] = 2u; /* group 2 */
    rep[4] = 1u; /* command 1 = Terminate */
    memcpy(rep + 12, "xcpi", 4u);
    assert(asi_dcp_av_is_terminate_report(rep, sizeof(rep)));
    assert(!asi_dcp_av_is_terminate_report(rep, 15u));

    rep[4] = 2u;
    assert(!asi_dcp_av_is_terminate_report(rep, sizeof(rep)));
    rep[4] = 1u;
    rep[2] = 1u;
    assert(!asi_dcp_av_is_terminate_report(rep, sizeof(rep)));
}

static uint8_t frag_src[4096];

/* One ring entry: part of frag_src's message of total bytes. */
static size_t frag(uint8_t *out, uint8_t seq, uint16_t intf, uint32_t total, uint32_t off,
                   uint32_t len)
{
    memset(out, 0, 8u);
    out[0] = seq;
    out[2] = (uint8_t)intf;
    out[3] = (uint8_t)(intf >> 8);
    out[4] = (uint8_t)total;
    out[5] = (uint8_t)(total >> 8);
    out[6] = (uint8_t)(total >> 16);
    out[7] = (uint8_t)(total >> 24);
    memcpy(out + 8, frag_src + off, len);
    return 8u + len;
}

static void test_rx_fragments(void)
{
    static uint8_t buf[4096 + 8];
    uint8_t e[8 + 1028];
    struct asi_dcp_av_rx_msg m;
    size_t i, n;

    for (i = 0; i < sizeof(frag_src); i++)
        frag_src[i] = (uint8_t)(i * 7u + 3u);
    memset(&m, 0, sizeof(m));
    m.buf = buf;
    m.cap = sizeof(buf);

    /* Whole in one entry */
    n = frag(e, 9u, 1u, 324u, 0u, 324u);
    assert(asi_dcp_av_rx_fragment(&m, e, n) == ASI_DCP_AV_RX_COMPLETE);
    assert(memcmp(buf, e, n) == 0);

    /* Three entries, the sequence number wraps */
    n = frag(e, 254u, 1u, 2100u, 0u, 1028u);
    assert(asi_dcp_av_rx_fragment(&m, e, n) == ASI_DCP_AV_RX_PARTIAL);
    n = frag(e, 255u, 1u, 2100u, 1028u, 1028u);
    assert(asi_dcp_av_rx_fragment(&m, e, n) == ASI_DCP_AV_RX_PARTIAL);
    n = frag(e, 0u, 1u, 2100u, 2056u, 44u);
    assert(asi_dcp_av_rx_fragment(&m, e, n) == ASI_DCP_AV_RX_COMPLETE);
    assert(memcmp(buf + 8, frag_src, 2100u) == 0);
    assert(m.dropped == 0u && m.received == 0u);

    /* An 8-byte control message between messages; an 8-byte tail is a tail */
    n = frag(e, 1u, 1u, 8u, 0u, 8u);
    assert(asi_dcp_av_rx_fragment(&m, e, n) == ASI_DCP_AV_RX_EMPTY);
    n = frag(e, 2u, 1u, 1036u, 0u, 1028u);
    assert(asi_dcp_av_rx_fragment(&m, e, n) == ASI_DCP_AV_RX_PARTIAL);
    n = frag(e, 3u, 1u, 1036u, 1028u, 8u);
    assert(asi_dcp_av_rx_fragment(&m, e, n) == ASI_DCP_AV_RX_COMPLETE);

    /* Wrong sequence number, interface or length: the entry starts anew */
    n = frag(e, 4u, 1u, 2100u, 0u, 1028u);
    assert(asi_dcp_av_rx_fragment(&m, e, n) == ASI_DCP_AV_RX_PARTIAL);
    n = frag(e, 6u, 1u, 200u, 0u, 200u);
    assert(asi_dcp_av_rx_fragment(&m, e, n) == ASI_DCP_AV_RX_COMPLETE);
    assert(m.dropped == 1u && memcmp(buf + 8, frag_src, 200u) == 0);
    n = frag(e, 7u, 1u, 2100u, 0u, 1028u);
    assert(asi_dcp_av_rx_fragment(&m, e, n) == ASI_DCP_AV_RX_PARTIAL);
    n = frag(e, 8u, 2u, 2100u, 0u, 1028u);
    assert(asi_dcp_av_rx_fragment(&m, e, n) == ASI_DCP_AV_RX_PARTIAL);
    assert(m.dropped == 2u && m.received == 1028u && m.intf_id == 2u);
    /* More than the message has left */
    n = frag(e, 9u, 2u, 2100u, 0u, 1028u);
    assert(asi_dcp_av_rx_fragment(&m, e, n) == ASI_DCP_AV_RX_PARTIAL);
    n = frag(e, 10u, 2u, 2100u, 0u, 1028u);
    assert(asi_dcp_av_rx_fragment(&m, e, n) == ASI_DCP_AV_RX_PARTIAL);
    assert(m.dropped == 3u && m.received == 1028u);

    /* Not compact, or cut short */
    memset(&m, 0, sizeof(m));
    m.buf = buf;
    m.cap = sizeof(buf);
    n = frag(e, 1u, 1u, 12u, 0u, 12u);
    assert(asi_dcp_av_rx_fragment(&m, e, n) == ASI_DCP_AV_ERR_PROTO);
    n = frag(e, 1u, 1u, 0x200000u, 0u, 100u);
    assert(asi_dcp_av_rx_fragment(&m, e, n) == ASI_DCP_AV_ERR_PROTO);
    n = frag(e, 1u, 1u, 64u, 0u, 100u);
    assert(asi_dcp_av_rx_fragment(&m, e, n) == ASI_DCP_AV_ERR_PROTO);
    assert(asi_dcp_av_rx_fragment(&m, e, 8u) == ASI_DCP_AV_ERR_PROTO);

    /* Longer than the buffer: followed to its end without touching memory past it */
    m.cap = 1100u;
    buf[1100] = 0x5au;
    n = frag(e, 1u, 1u, 2000u, 0u, 1028u);
    assert(asi_dcp_av_rx_fragment(&m, e, n) == ASI_DCP_AV_RX_PARTIAL);
    n = frag(e, 2u, 1u, 2000u, 1028u, 972u);
    assert(asi_dcp_av_rx_fragment(&m, e, n) == ASI_DCP_AV_ERR_RANGE);
    assert(buf[1100] == 0x5au && m.dropped == 1u && m.received == 0u);
    n = frag(e, 3u, 1u, 100u, 0u, 100u);
    assert(asi_dcp_av_rx_fragment(&m, e, n) == ASI_DCP_AV_RX_COMPLETE);
}

static void test_inline_calls(void)
{
    static uint8_t out[0x9000];
    static const uint8_t arg[4] = { 1u, 2u, 3u, 4u };
    const uint8_t *data = NULL;
    size_t len = 0, got = 0;
    uint32_t io = 0;

    /* GET_ELEMENTS with room for a 32 KiB reply */
    assert(asi_dcp_av_pack_inline_call(0x300u, 1u, 16u, arg, 4u, 0x8030u, 0x8030u,
                                       out, sizeof(out), &len) == ASI_DCP_AV_OK);
    assert(len + 16u == 0x8088u);
    assert(out[0] == 0u && out[1] == 3u && out[4] == 0x70u && out[5] == 0x80u);
    assert(out[10] == 1u && out[12] == 16u && out[16] == 0x30u && out[17] == 0x80u);
    assert(memcmp(out + 20, "xcpi", 4u) == 0 && memcmp(out + 72, arg, 4u) == 0);

    /* A reply has the same shape */
    assert(asi_dcp_av_parse_inline_reply(out, len, 0x300u, 1u, 16u, &data, &got, &io) ==
           ASI_DCP_AV_OK);
    assert(data == out + 72 && got == 0x8030u && io == 0u);
    assert(asi_dcp_av_parse_inline_reply(out, len, 0x400u, 1u, 16u, &data, &got, &io) ==
           ASI_DCP_AV_ERR_NOT_FOUND);
    assert(asi_dcp_av_parse_inline_reply(out, len, 0x300u, 0u, 16u, &data, &got, &io) ==
           ASI_DCP_AV_ERR_NOT_FOUND);
    assert(asi_dcp_av_parse_inline_reply(out, len - 1u, 0x300u, 1u, 16u, &data, &got, &io) ==
           ASI_DCP_AV_ERR_PROTO);
    assert(asi_dcp_av_parse_inline_reply(out, 40u, 0x300u, 1u, 16u, &data, &got, &io) ==
           ASI_DCP_AV_ERR_PROTO);
    assert(asi_dcp_av_parse_inline_reply(out, 4u, 0x300u, 1u, 16u, &data, &got, &io) ==
           ASI_DCP_AV_ERR_NOT_FOUND);

    /* Refused */
    out[4] = 0xd7u; out[5] = 0x02u; out[6] = 0x00u; out[7] = 0xe0u;
    assert(asi_dcp_av_parse_inline_reply(out, 8u, 0x300u, 1u, 16u, &data, &got, &io) ==
           ASI_DCP_AV_ERR_FIRMWARE);
    assert(io == 0xe00002d7u && asi_dcp_av_ioreturn_is_replacing(io));
    assert(!asi_dcp_av_ioreturn_is_replacing(0xe00002bcu));

    assert(asi_dcp_av_pack_inline_call(0u, 0u, 4u, NULL, 0u, 32u, 32u, out, 103u, &len) ==
           ASI_DCP_AV_ERR_RANGE);
    assert(asi_dcp_av_pack_inline_call(0u, 0u, 4u, NULL, 0u, 32u, 32u, out, 104u, &len) ==
           ASI_DCP_AV_OK && len == 104u);
}

int main(void)
{
    test_names_and_cmds();
    test_open_close_link_replies();
    test_osobj_and_elements_parser();
    test_terminate_report();
    test_rx_fragments();
    test_inline_calls();
    printf("AppleDcpAvAudioCoreTests: ALL PASSED\n");
    return 0;
}
