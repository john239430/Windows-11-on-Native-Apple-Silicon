/* SPDX-License-Identifier: MIT */
#include "../AppleDcpDcpepCore.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void check(int cond, const char *what)
{
    if (!cond) {
        printf("apple-dcp-dcpep: FAIL: %s\n", what);
        exit(1);
    }
}

static void check_bytes(const uint8_t *got, const uint8_t *want, size_t len, const char *what)
{
    if (memcmp(got, want, len) != 0) {
        printf("apple-dcp-dcpep: FAIL: %s (byte mismatch)\n", what);
        for (size_t i = 0; i < len; i++)
            printf("  [%2zu] got 0x%02x want 0x%02x%s\n", i, got[i], want[i],
                   got[i] != want[i] ? "  <--" : "");
        exit(1);
    }
}

static uint32_t test_get_u32le(const uint8_t *bytes)
{
    return (uint32_t)bytes[0] |
           ((uint32_t)bytes[1] << 8) |
           ((uint32_t)bytes[2] << 16) |
           ((uint32_t)bytes[3] << 24);
}

static uint64_t test_get_u64le(const uint8_t *bytes)
{
    return (uint64_t)test_get_u32le(bytes) |
           ((uint64_t)test_get_u32le(bytes + 4u) << 32);
}

/* ---- Constants ---- */

static void test_constants(void)
{
    check(ASI_DCPEP_ENDPOINT == 0x37u, "endpoint 0x37 (client.py:11)");

    check(ASI_DCPEP_TYPE_SET_SHMEM == 0, "TYPE SetShmem");
    check(ASI_DCPEP_TYPE_INIT_COMPLETE == 1, "TYPE InitComplete");
    check(ASI_DCPEP_TYPE_MSG == 2, "TYPE Msg");

    check(ASI_DCPEP_CTX_CB == 0, "CTX CB");
    check(ASI_DCPEP_CTX_CMD == 2, "CTX CMD");
    check(ASI_DCPEP_CTX_ASYNC == 3, "CTX ASYNC");
    check(ASI_DCPEP_CTX_OOBCB == 4, "CTX OOBCB");
    check(ASI_DCPEP_CTX_OOBCMD == 6, "CTX OOBCMD");
    check(ASI_DCPEP_CTX_OOBASYNC == 7, "CTX OOBASYNC");

    check(ASI_DCPEP_SHMEM_SIZE == 0x100000u, "shmem region size (dcpep.py:162)");
    check(ASI_DCPEP_CHANNEL_SIZE == 0x8000u, "channel size (dcpep.py:126-131)");
    check(ASI_DCPEP_CALL_HDR_SIZE == 12u, "call header size (dcpep.py:64)");
    check(ASI_DCPEP_STRIDE_ALIGN == 0x40u, "stride alignment (dcpep.py:73)");
    check(ASI_DCPEP_MSG_ACK_BIT == 6u, "ACK bit 6 (dcpep.py:34)");
}

/* ---- Message TYPE discrimination ---- */

static void test_msg_type(void)
{
    check(asi_dcpep_msg_type(0) == 0, "type of 0");
    check(asi_dcpep_msg_type(0xABCDEF1234567895ull) == 5, "type extracts low nibble regardless of rest");
    check(asi_dcpep_msg_type(0xFFFFFFFFFFFFFFF2ull) == 2, "type 2 with all other bits set");
}

/* ---- SetShmem (TYPE=0) ---- */

static void test_set_shmem(void)
{
    /* m1n1 commit 39f933ec: FLAG=4 installs the DVA; FLAG=0 only queries
     * the current shared-memory IOVA. */
    uint64_t want = ((uint64_t)0xF00000000ull << 16) |
                    ((uint64_t)ASI_DCPEP_SETSHMEM_FLAG_SET <<
                     ASI_DCPEP_SETSHMEM_FLAG_SHIFT);
    check(asi_dcpep_msg_set_shmem(0xF00000000ull) == want, "set_shmem worked vector");

    uint64_t msg = asi_dcpep_msg_set_shmem(0x1234ull);
    check(asi_dcpep_msg_type(msg) == ASI_DCPEP_TYPE_SET_SHMEM, "set_shmem TYPE field");

    uint64_t dva = 0;
    uint8_t flag = 0xff;
    check(asi_dcpep_msg_set_shmem_parse(msg, &dva, &flag) == ASI_DCPEP_OK, "set_shmem_parse ok");
    check(dva == 0x1234ull, "set_shmem_parse dva round trip");
    check(flag == ASI_DCPEP_SETSHMEM_FLAG_SET,
          "set_shmem_parse identifies the DVA-install operation");

    /* Exact .280 hardware regression vector: FLAG=0 sent a query and IOMFB
     * answered 0x140 instead of publishing InitComplete. */
    check(asi_dcpep_msg_set_shmem(UINT64_C(0x10010008000)) ==
              UINT64_C(0x0100100080000040),
          "J414s SetShmem installs .280's exact DVA with FLAG=4");

    /* Wrong TYPE is rejected. */
    check(asi_dcpep_msg_set_shmem_parse(asi_dcpep_msg_init_complete(), &dva, &flag) ==
              ASI_DCPEP_ERR_TYPE,
          "set_shmem_parse rejects TYPE=1");
    check(asi_dcpep_msg_set_shmem_parse(msg, NULL, &flag) == ASI_DCPEP_ERR_ARGUMENT,
          "set_shmem_parse null dva");
}

/* ---- InitComplete (TYPE=1) ---- */

static void test_init_complete(void)
{
    uint64_t msg = asi_dcpep_msg_init_complete();
    check(msg == 1, "init_complete word == TYPE 1, no other fields (dcpep.py:19-20)");
    check(asi_dcpep_msg_is_init_complete(msg), "is_init_complete true");
    check(!asi_dcpep_msg_is_init_complete(asi_dcpep_msg_set_shmem(0)), "is_init_complete false for SetShmem");
    check(!asi_dcpep_msg_is_init_complete(asi_dcpep_msg(0, false, 0, 0)), "is_init_complete false for Msg");
}

/* ---- Msg (TYPE=2), the ACK bit, and the worked vectors ---- */

static void test_msg_word(void)
{
    /* drivers/AppleDcp/README.md SS5.4: LEN=16, OFF=0, CTX=CMD(2), ACK=0. */
    uint64_t call = asi_dcpep_msg(ASI_DCPEP_CTX_CMD, false, 0, 16);
    check(call == 0x0000001000000202ull, "dcpep msg worked vector 0x0000001000000202");

    /* Callback ack, CTX=CB(0): 0x42. */
    uint64_t ack = asi_dcpep_msg(ASI_DCPEP_CTX_CB, true, 0, 0);
    check(ack == 0x42ull, "dcpep ack worked vector 0x42");
    check((ack & (1ull << ASI_DCPEP_MSG_ACK_BIT)) != 0, "ACK bit 6 is set in the ack word");
    check((call & (1ull << ASI_DCPEP_MSG_ACK_BIT)) == 0, "ACK bit 6 is clear in the call word");

    /* Round trip through the parser. */
    uint8_t ctx = 0xff;
    bool ackf = true;
    uint16_t off = 0xffff;
    uint32_t len = 0xffffffffu;
    check(asi_dcpep_msg_parse(call, &ctx, &ackf, &off, &len) == ASI_DCPEP_OK, "msg_parse ok");
    check(ctx == ASI_DCPEP_CTX_CMD && !ackf && off == 0 && len == 16, "msg_parse fields round trip");

    /* A large OFF/LEN combination, to exercise the full field width. */
    uint64_t big = asi_dcpep_msg(ASI_DCPEP_CTX_OOBASYNC, true, 0x7ff0, 0x12345678u);
    check(asi_dcpep_msg_parse(big, &ctx, &ackf, &off, &len) == ASI_DCPEP_OK, "msg_parse big ok");
    check(ctx == ASI_DCPEP_CTX_OOBASYNC, "msg_parse big ctx");
    check(ackf, "msg_parse big ack");
    check(off == 0x7ff0, "msg_parse big off");
    check(len == 0x12345678u, "msg_parse big len");

    /* Wrong TYPE rejected. */
    check(asi_dcpep_msg_parse(asi_dcpep_msg_set_shmem(0), &ctx, &ackf, &off, &len) ==
              ASI_DCPEP_ERR_TYPE,
          "msg_parse rejects TYPE=0");
    check(asi_dcpep_msg_parse(call, NULL, &ackf, &off, &len) == ASI_DCPEP_ERR_ARGUMENT,
          "msg_parse null ctx");
}

/* ---- Channel geometry / index math ---- */

static void test_channel_geometry(void)
{
    uint32_t base = 0, size = 0;

    /* dcpep.py:126-131 channel table. */
    struct {
        uint8_t ctx;
        uint32_t want_base;
    } table[] = {
        {ASI_DCPEP_CTX_CMD, 0x00000u},      {ASI_DCPEP_CTX_OOBCMD, 0x08000u},
        {ASI_DCPEP_CTX_ASYNC, 0x40000u},    {ASI_DCPEP_CTX_OOBASYNC, 0x48000u},
        {ASI_DCPEP_CTX_CB, 0x60000u},       {ASI_DCPEP_CTX_OOBCB, 0x68000u},
    };
    for (size_t i = 0; i < sizeof(table) / sizeof(table[0]); i++) {
        check(asi_dcpep_channel_base(table[i].ctx, &base, &size) == ASI_DCPEP_OK,
              "channel_base ok");
        check(base == table[i].want_base, "channel_base value");
        check(size == ASI_DCPEP_CHANNEL_SIZE, "channel_base size");
    }

    /* The gaps (1, 5) and out-of-range values have no channel. */
    check(asi_dcpep_channel_base(1, &base, &size) == ASI_DCPEP_ERR_ARGUMENT, "channel_base gap 1");
    check(asi_dcpep_channel_base(5, &base, &size) == ASI_DCPEP_ERR_ARGUMENT, "channel_base gap 5");
    check(asi_dcpep_channel_base(8, &base, &size) == ASI_DCPEP_ERR_ARGUMENT, "channel_base ctx 8");
    check(asi_dcpep_channel_base(ASI_DCPEP_CTX_CMD, NULL, &size) == ASI_DCPEP_ERR_ARGUMENT,
          "channel_base null base");

    uint64_t addr = 0;
    check(asi_dcpep_channel_addr(0x1000000000ull, ASI_DCPEP_CTX_OOBCMD, 0x40, &addr) ==
              ASI_DCPEP_OK,
          "channel_addr ok");
    check(addr == 0x1000000000ull + 0x08000u + 0x40u, "channel_addr value");
    check(asi_dcpep_channel_addr(0, 1, 0, &addr) == ASI_DCPEP_ERR_ARGUMENT,
          "channel_addr rejects invalid ctx");

    /* dcpep.py:66: assert (self.off + data_size) <= self.bufsize. */
    check(asi_dcpep_channel_offset_valid(0x7fc0u, 0x40u), "channel_offset_valid exact fit");
    check(!asi_dcpep_channel_offset_valid(0x7fc0u, 0x41u), "channel_offset_valid overflow by 1");
    check(asi_dcpep_channel_offset_valid(0, ASI_DCPEP_CHANNEL_SIZE), "channel_offset_valid whole channel");
    check(!asi_dcpep_channel_offset_valid(0xffffffffu, 1u), "channel_offset_valid does not wrap 32-bit");
}

/* ---- Rx dispatch classification (dcpep.py:133-153) ---- */

static void test_rx_classify(void)
{
    enum asi_dcpep_rx_route route;

    /* ACK branch (dcpep.py:135-141). */
    check(asi_dcpep_rx_classify(ASI_DCPEP_CTX_CMD, true, &route) == ASI_DCPEP_OK &&
              route == ASI_DCPEP_RX_ACK_CMD,
          "rx_classify ack CMD");
    check(asi_dcpep_rx_classify(ASI_DCPEP_CTX_CB, true, &route) == ASI_DCPEP_OK &&
              route == ASI_DCPEP_RX_ACK_CMD,
          "rx_classify ack CB routes to ACK_CMD too");
    check(asi_dcpep_rx_classify(ASI_DCPEP_CTX_OOBCMD, true, &route) == ASI_DCPEP_OK &&
              route == ASI_DCPEP_RX_ACK_OOBCMD,
          "rx_classify ack OOBCMD");
    check(asi_dcpep_rx_classify(ASI_DCPEP_CTX_OOBCB, true, &route) == ASI_DCPEP_OK &&
              route == ASI_DCPEP_RX_ACK_OOBCMD,
          "rx_classify ack OOBCB routes to ACK_OOBCMD too");
    check(asi_dcpep_rx_classify(ASI_DCPEP_CTX_ASYNC, true, &route) == ASI_DCPEP_ERR_TYPE,
          "rx_classify ack on ASYNC is unknown (dcpep.py:141)");

    /* Non-ACK (new callback) branch (dcpep.py:143-152). */
    check(asi_dcpep_rx_classify(ASI_DCPEP_CTX_CB, false, &route) == ASI_DCPEP_OK &&
              route == ASI_DCPEP_RX_CB,
          "rx_classify cb CB");
    check(asi_dcpep_rx_classify(ASI_DCPEP_CTX_ASYNC, false, &route) == ASI_DCPEP_OK &&
              route == ASI_DCPEP_RX_ASYNC,
          "rx_classify cb ASYNC");
    check(asi_dcpep_rx_classify(ASI_DCPEP_CTX_OOBASYNC, false, &route) == ASI_DCPEP_OK &&
              route == ASI_DCPEP_RX_OOBASYNC,
          "rx_classify cb OOBASYNC");
    /* The gotcha: ctx==OOBCMD with ack=0 reads from the OOBCB channel, not
     * the OOBCMD channel (dcpep.py:145-146). */
    check(asi_dcpep_rx_classify(ASI_DCPEP_CTX_OOBCMD, false, &route) == ASI_DCPEP_OK &&
              route == ASI_DCPEP_RX_OOBCB,
          "rx_classify cb OOBCMD ctx routes to OOBCB channel");
    /* H17G/v27.2 DCP firmware sends callbacks during OOBCMD calls with ctx==OOBCB
     * (Linux iomfb.c dcpep_got_msg -> dcp_channel_offset(DCP_CONTEXT_OOBCB) = 0x68000). */
    check(asi_dcpep_rx_classify(ASI_DCPEP_CTX_OOBCB, false, &route) == ASI_DCPEP_OK &&
              route == ASI_DCPEP_RX_OOBCB,
          "rx_classify cb OOBCB ctx routes to OOBCB channel");
    /* CMD has no meaning in the non-ack branch. */
    check(asi_dcpep_rx_classify(ASI_DCPEP_CTX_CMD, false, &route) == ASI_DCPEP_ERR_TYPE,
          "rx_classify cb on CMD is unknown (dcpep.py:152)");

    check(asi_dcpep_rx_classify(0, false, NULL) == ASI_DCPEP_ERR_ARGUMENT, "rx_classify null route");

    /* route -> actual channel buffer base. */
    uint32_t base = 0, size = 0;
    check(asi_dcpep_route_channel_base(ASI_DCPEP_RX_CB, &base, &size) == ASI_DCPEP_OK &&
              base == ASI_DCPEP_CH_CB_BASE,
          "route_channel_base RX_CB");
    check(asi_dcpep_route_channel_base(ASI_DCPEP_RX_OOBCB, &base, &size) == ASI_DCPEP_OK &&
              base == ASI_DCPEP_CH_OOBCB_BASE,
          "route_channel_base RX_OOBCB is 0x68000, not OOBCMD's 0x8000");
    check(asi_dcpep_route_channel_base(ASI_DCPEP_RX_ASYNC, &base, &size) == ASI_DCPEP_OK &&
              base == ASI_DCPEP_CH_ASYNC_BASE,
          "route_channel_base RX_ASYNC");
    check(asi_dcpep_route_channel_base(ASI_DCPEP_RX_OOBASYNC, &base, &size) == ASI_DCPEP_OK &&
              base == ASI_DCPEP_CH_OOBASYNC_BASE,
          "route_channel_base RX_OOBASYNC");
    check(asi_dcpep_route_channel_base(ASI_DCPEP_RX_ACK_CMD, &base, &size) ==
              ASI_DCPEP_ERR_ARGUMENT,
          "route_channel_base has no buffer for an ack route (ACK_CMD)");
    check(asi_dcpep_route_channel_base(ASI_DCPEP_RX_ACK_OOBCMD, &base, &size) ==
              ASI_DCPEP_ERR_ARGUMENT,
          "route_channel_base has no buffer for an ack route (ACK_OOBCMD)");
}

/* ---- Tag encode/decode, the A###/D### namespace ---- */

static void test_tags(void)
{
    /* "A000" reversed -> bytes 30 30 30 41 (dcpep.py:64, worked vector). */
    uint8_t out[4];
    asi_dcpep_tag_encode("A000", out);
    uint8_t want[4] = {0x30, 0x30, 0x30, 0x41};
    check_bytes(out, want, 4, "tag_encode A000 worked vector");

    char back[4];
    asi_dcpep_tag_decode(out, back);
    check(memcmp(back, "A000", 4) == 0, "tag_decode round trip");

    /* A second tag, exercising a non-symmetric byte pattern. */
    uint8_t out2[4];
    asi_dcpep_tag_encode("A407", out2);
    uint8_t want2[4] = {0x37, 0x30, 0x34, 0x41}; /* "7","0","4","A" */
    check_bytes(out2, want2, 4, "tag_encode A407");

    check(asi_dcpep_tag_is_call("A407"), "tag_is_call A407");
    check(!asi_dcpep_tag_is_call("D000"), "tag_is_call rejects D000");
    check(asi_dcpep_tag_is_callback("D000"), "tag_is_callback D000 (manager.py:53)");
    check(!asi_dcpep_tag_is_callback("A000"), "tag_is_callback rejects A000");

    char kind = 0;
    uint16_t num = 0xffff;
    check(asi_dcpep_tag_parse_num("A407", &kind, &num) == ASI_DCPEP_OK, "tag_parse_num A407 ok");
    check(kind == 'A' && num == 407, "tag_parse_num A407 fields");
    check(asi_dcpep_tag_parse_num("D208", &kind, &num) == ASI_DCPEP_OK, "tag_parse_num D208 ok");
    check(kind == 'D' && num == 208, "tag_parse_num D208 fields");
    check(asi_dcpep_tag_parse_num("A000", &kind, &num) == ASI_DCPEP_OK && num == 0,
          "tag_parse_num A000 num 0");

    check(asi_dcpep_tag_parse_num("X000", &kind, &num) == ASI_DCPEP_ERR_ARGUMENT,
          "tag_parse_num rejects non-A/D kind");
    check(asi_dcpep_tag_parse_num("A0X0", &kind, &num) == ASI_DCPEP_ERR_ARGUMENT,
          "tag_parse_num rejects non-digit");

    char fmt[4];
    check(asi_dcpep_tag_format('A', 407, fmt) == ASI_DCPEP_OK, "tag_format A407 ok");
    check(memcmp(fmt, "A407", 4) == 0, "tag_format A407 bytes");
    check(asi_dcpep_tag_format('D', 8, fmt) == ASI_DCPEP_OK, "tag_format D008 ok");
    check(memcmp(fmt, "D008", 4) == 0, "tag_format D008 zero pads");
    check(asi_dcpep_tag_format('A', 1000, fmt) == ASI_DCPEP_ERR_ARGUMENT,
          "tag_format rejects num > 999");
    check(asi_dcpep_tag_format('B', 1, fmt) == ASI_DCPEP_ERR_ARGUMENT,
          "tag_format rejects kind other than A/D");
}

/* ---- 12-byte call header ---- */

static void test_call_hdr(void)
{
    uint8_t out[ASI_DCPEP_CALL_HDR_SIZE];
    check(asi_dcpep_call_hdr_pack("A000", 0, 4, out) == ASI_DCPEP_OK, "call_hdr_pack ok");
    uint8_t want[12] = {0x30, 0x30, 0x30, 0x41, 0, 0, 0, 0, 4, 0, 0, 0};
    check_bytes(out, want, 12, "call_hdr_pack A000 in=0 out=4");

    char tag[4];
    uint32_t in_len = 0xff, out_len = 0xff;
    check(asi_dcpep_call_hdr_parse(out, tag, &in_len, &out_len) == ASI_DCPEP_OK,
          "call_hdr_parse ok");
    check(memcmp(tag, "A000", 4) == 0 && in_len == 0 && out_len == 4, "call_hdr_parse round trip");

    check(asi_dcpep_call_hdr_pack(NULL, 0, 0, out) == ASI_DCPEP_ERR_ARGUMENT,
          "call_hdr_pack null tag");
    check(asi_dcpep_call_hdr_parse(out, NULL, &in_len, &out_len) == ASI_DCPEP_ERR_ARGUMENT,
          "call_hdr_parse null tag_out");
}

/* ---- data_size / stride / out_off ---- */

static void test_stride_math(void)
{
    /* drivers/AppleDcp/README.md SS5.4: call_stride(0,4) == 0x40. */
    check(asi_dcpep_call_data_size(0, 4) == 16, "call_data_size(0,4) == 16 worked vector");
    check(asi_dcpep_call_stride(0, 4) == 0x40u, "call_stride(0,4) == 0x40 worked vector");

    /* A non-trivial alignment: data_size 112 -> stride 128. */
    check(asi_dcpep_call_data_size(100, 0) == 112, "call_data_size(100,0)");
    check(asi_dcpep_call_stride(100, 0) == 128u, "call_stride(100,0) rounds up to 0x80");

    /* Exactly on a 0x40 boundary already. */
    check(asi_dcpep_call_stride(52, 0) == 64u, "call_stride(52,0) exact 0x40 boundary (12+52=64)");

    check(asi_dcpep_call_out_off(0, 0) == 12, "call_out_off(0,0)");
    check(asi_dcpep_call_out_off(0x40, 17) == 0x40 + 12 + 17, "call_out_off(0x40,17)");
}

/* ---- Full call pack ---- */

static void test_call_pack(void)
{
    uint8_t out[64];
    uint32_t data_size = 0;

    /* drivers/AppleDcp/README.md SS5.4 worked vector. */
    check(asi_dcpep_call_pack("A000", NULL, 0, 4, out, sizeof(out), &data_size) == ASI_DCPEP_OK,
          "call_pack A000 ok");
    uint8_t want[12] = {0x30, 0x30, 0x30, 0x41, 0, 0, 0, 0, 4, 0, 0, 0};
    check_bytes(out, want, 12, "call_pack A000 bytes");
    check(data_size == 16, "call_pack A000 data_size worked vector");

    /* With real input bytes. */
    uint8_t in[3] = {0xAA, 0xBB, 0xCC};
    check(asi_dcpep_call_pack("A407", in, sizeof(in), 8, out, sizeof(out), &data_size) ==
              ASI_DCPEP_OK,
          "call_pack A407 ok");
    uint8_t want2[15] = {0x37, 0x30, 0x34, 0x41, 3, 0, 0, 0, 8, 0, 0, 0, 0xAA, 0xBB, 0xCC};
    check_bytes(out, want2, 15, "call_pack A407 bytes (header + input, no output region written)");
    check(data_size == 12 + 3 + 8, "call_pack A407 data_size == 12+in_len+out_len");

    /* Bounds / argument checks. */
    check(asi_dcpep_call_pack("A407", in, sizeof(in), 8, out, 14, &data_size) ==
              ASI_DCPEP_ERR_RANGE,
          "call_pack rejects out_cap smaller than header+input");
    check(asi_dcpep_call_pack("A407", in, sizeof(in), 8, out, 15, &data_size) == ASI_DCPEP_OK,
          "call_pack accepts out_cap exactly header+input");
    check(asi_dcpep_call_pack(NULL, in, sizeof(in), 8, out, sizeof(out), &data_size) ==
              ASI_DCPEP_ERR_ARGUMENT,
          "call_pack null tag");
    check(asi_dcpep_call_pack("A407", NULL, sizeof(in), 8, out, sizeof(out), &data_size) ==
              ASI_DCPEP_ERR_ARGUMENT,
          "call_pack null in with nonzero in_len");
    check(asi_dcpep_call_pack("A000", NULL, 0, 4, out, sizeof(out), NULL) ==
              ASI_DCPEP_ERR_ARGUMENT,
          "call_pack null data_size out");
}

/* ---- Inbound callback parse ---- */

static void test_cb_parse(void)
{
    uint8_t chan_buf[128];
    memset(chan_buf, 0, sizeof(chan_buf));

    uint32_t off = 0x20;
    uint8_t hdr[ASI_DCPEP_CALL_HDR_SIZE];
    check(asi_dcpep_call_hdr_pack("D208", 5, 10, hdr) == ASI_DCPEP_OK, "cb build: hdr_pack");
    memcpy(chan_buf + off, hdr, sizeof(hdr));
    uint8_t indata[5] = {0x01, 0x02, 0x03, 0x04, 0x05};
    memcpy(chan_buf + off + ASI_DCPEP_CALL_HDR_SIZE, indata, sizeof(indata));

    uint32_t len = asi_dcpep_call_data_size(5, 10); /* 27: DCP reserves the out_len region too */
    check(len == 27, "cb build: data_size");

    char tag[4];
    uint32_t in_len = 0, out_len = 0, out_off = 0;
    size_t in_data_off = 0;
    check(asi_dcpep_cb_parse(chan_buf, sizeof(chan_buf), off, len, tag, &in_len, &out_len,
                               &in_data_off, &out_off) == ASI_DCPEP_OK,
          "cb_parse ok");
    check(memcmp(tag, "D208", 4) == 0, "cb_parse tag");
    check(in_len == 5 && out_len == 10, "cb_parse in_len/out_len");
    check(in_data_off == (size_t)off + ASI_DCPEP_CALL_HDR_SIZE, "cb_parse in_data_off");
    check(memcmp(chan_buf + in_data_off, indata, sizeof(indata)) == 0, "cb_parse in_data bytes");
    check(out_off == off + ASI_DCPEP_CALL_HDR_SIZE + 5, "cb_parse out_off");

    /* len shorter than the 12-byte header. */
    check(asi_dcpep_cb_parse(chan_buf, sizeof(chan_buf), off, 11, tag, &in_len, &out_len,
                               &in_data_off, &out_off) == ASI_DCPEP_ERR_RANGE,
          "cb_parse rejects len < 12");

    /* off+len overruns the supplied buffer. */
    check(asi_dcpep_cb_parse(chan_buf, 40, off, len, tag, &in_len, &out_len, &in_data_off,
                               &out_off) == ASI_DCPEP_ERR_RANGE,
          "cb_parse rejects off+len > chan_buf_len");

    /* A header claiming more input than len actually covers. */
    uint8_t bad[ASI_DCPEP_CALL_HDR_SIZE];
    check(asi_dcpep_call_hdr_pack("D000", 20, 0, bad) == ASI_DCPEP_OK, "cb build: bad hdr_pack");
    memcpy(chan_buf + off, bad, sizeof(bad));
    check(asi_dcpep_cb_parse(chan_buf, sizeof(chan_buf), off, 17 /* 12+5, not enough for in_len=20 */,
                               tag, &in_len, &out_len, &in_data_off, &out_off) == ASI_DCPEP_ERR_RANGE,
          "cb_parse rejects in_len overrunning len (stricter than dcpep.py's silent slice truncation)");

    check(asi_dcpep_cb_parse(NULL, sizeof(chan_buf), off, len, tag, &in_len, &out_len, &in_data_off,
                               &out_off) == ASI_DCPEP_ERR_ARGUMENT,
          "cb_parse null chan_buf");
}

/* ---- D589 swap_complete_ap_gated: the present-completion signal ---- */

static void test_swap_complete_parse(void)
{
    struct asi_dcpep_swap_complete sc;
    uint8_t prefix[ASI_DCPEP_SWAP_COMPLETE_COMMON_PREFIX_SIZE] = {
        0x78, 0x56, 0x34, 0x12, 0x01};

    /* Only the five bytes both upstream layouts agree on are required. */
    check(asi_dcpep_swap_complete_parse(prefix, sizeof(prefix), &sc) ==
              ASI_DCPEP_OK,
          "swap_complete parses the agreed prefix alone");
    check(sc.swap_id == 0x12345678u, "swap_complete swap_id is LE u32 at offset 0");
    check(sc.unk_bool == 1, "swap_complete unk_bool at offset 4");
    check(sc.input_size == ASI_DCPEP_SWAP_COMPLETE_COMMON_PREFIX_SIZE,
          "swap_complete records the observed input size");
    check(sc.layout == ASI_DCPEP_SWAP_COMPLETE_LAYOUT_UNKNOWN,
          "a prefix-only region matches neither candidate layout");

    check(asi_dcpep_swap_complete_parse(prefix, 4, &sc) == ASI_DCPEP_ERR_RANGE,
          "swap_complete rejects a region shorter than the agreed prefix");
    check(asi_dcpep_swap_complete_parse(NULL, sizeof(prefix), &sc) ==
              ASI_DCPEP_ERR_ARGUMENT,
          "swap_complete null input");
    check(asi_dcpep_swap_complete_parse(prefix, sizeof(prefix), NULL) ==
              ASI_DCPEP_ERR_ARGUMENT,
          "swap_complete null output");

    /* Layout classification is by observed length, and it never changes the
     * two fields the sources agree on. */
    static uint8_t full[ASI_DCPEP_SWAP_COMPLETE_M1N1_V13_5_INPUT_SIZE];
    memset(full, 0xEE, sizeof(full));
    memcpy(full, prefix, sizeof(prefix));

    check(asi_dcpep_swap_complete_parse(
              full, ASI_DCPEP_SWAP_COMPLETE_M1N1_V13_5_INPUT_SIZE, &sc) ==
              ASI_DCPEP_OK,
          "swap_complete parses the m1n1 V13_5 length");
    check(sc.layout == ASI_DCPEP_SWAP_COMPLETE_LAYOUT_M1N1_V13_5,
          "0x6F0 classifies as m1n1 V13_5 (ipc.py:426-430, 860)");
    check(sc.swap_id == 0x12345678u && sc.unk_bool == 1,
          "m1n1 layout leaves the agreed prefix decode unchanged");

    check(asi_dcpep_swap_complete_parse(
              full, ASI_DCPEP_SWAP_COMPLETE_ASAHI_V13_3_INPUT_SIZE, &sc) ==
              ASI_DCPEP_OK,
          "swap_complete parses the Asahi >= 13.2 length");
    check(sc.layout == ASI_DCPEP_SWAP_COMPLETE_LAYOUT_ASAHI_V13_3,
          "0x6D7 classifies as Asahi >= 13.2 (iomfb_template.h:117-127)");
    check(sc.swap_id == 0x12345678u && sc.unk_bool == 1,
          "Asahi layout leaves the agreed prefix decode unchanged");

    check(asi_dcpep_swap_complete_parse(full, 64, &sc) == ASI_DCPEP_OK &&
              sc.layout == ASI_DCPEP_SWAP_COMPLETE_LAYOUT_UNKNOWN &&
              sc.input_size == 64,
          "an unrecognised length still yields swap_id and is flagged UNKNOWN");

    /* The two candidate totals must stay far enough apart that a live capture
     * actually discriminates them. */
    check(ASI_DCPEP_SWAP_COMPLETE_M1N1_V13_5_INPUT_SIZE -
                  ASI_DCPEP_SWAP_COMPLETE_ASAHI_V13_3_INPUT_SIZE ==
              0x19u,
          "the m1n1 and Asahi D589 layouts differ by 25 bytes");
}

/* ---- D592 abort_swap_ap_gated: the dead-swap edge ---- */

static void test_swap_abort_parse(void)
{
    uint8_t input[ASI_DCPEP_SWAP_ABORT_INPUT_SIZE] = {0xEF, 0xBE, 0xAD, 0xDE};
    uint32_t swap_id = 0;

    check(asi_dcpep_swap_abort_parse(input, sizeof(input), &swap_id) ==
              ASI_DCPEP_OK,
          "swap_abort parses");
    check(swap_id == 0xDEADBEEFu, "swap_abort swap_id is a bare LE u32 (ipc.py:863)");
    check(asi_dcpep_swap_abort_parse(input, 3, &swap_id) == ASI_DCPEP_ERR_RANGE,
          "swap_abort rejects a short region");
    check(asi_dcpep_swap_abort_parse(NULL, sizeof(input), &swap_id) ==
              ASI_DCPEP_ERR_ARGUMENT,
          "swap_abort null input");
    check(asi_dcpep_swap_abort_parse(input, sizeof(input), NULL) ==
              ASI_DCPEP_ERR_ARGUMENT,
          "swap_abort null output");
}

/* ---- Inbound callback plan ---- */

static void build_cb(uint8_t *shmem, uint32_t channel_base, uint32_t off,
                     const char tag[4], uint32_t in_len, uint32_t out_len)
{
    uint8_t hdr[ASI_DCPEP_CALL_HDR_SIZE];

    check(asi_dcpep_call_hdr_pack(tag, in_len, out_len, hdr) == ASI_DCPEP_OK,
          "cb plan build: hdr_pack");
    memcpy(shmem + channel_base + off, hdr, sizeof(hdr));
}

static void test_cb_plan(void)
{
    uint8_t *shmem = calloc(1, ASI_DCPEP_SHMEM_SIZE);
    struct asi_dcpep_cb_plan plan;
    uint32_t off = 0x40;
    uint32_t in_len = ASI_DCPEP_SWAP_COMPLETE_ASAHI_V13_3_INPUT_SIZE;
    uint32_t len = asi_dcpep_call_data_size(in_len, 0);

    check(shmem != NULL, "cb plan: shmem allocated");

    /* The ordinary case: a D589 swap-complete arriving on the CB channel
     * while the AP has a call outstanding. */
    build_cb(shmem, ASI_DCPEP_CH_CB_BASE, off, "D589", in_len, 0);
    shmem[ASI_DCPEP_CH_CB_BASE + off + ASI_DCPEP_CALL_HDR_SIZE] = 0x11;
    check(asi_dcpep_cb_plan_build(
              shmem, ASI_DCPEP_SHMEM_SIZE,
              asi_dcpep_msg(ASI_DCPEP_CTX_CB, false, (uint16_t)off, len),
              &plan) == ASI_DCPEP_OK,
          "cb plan: CB-context callback");
    check(plan.route == ASI_DCPEP_RX_CB, "cb plan: route CB");
    check(plan.channel_base == ASI_DCPEP_CH_CB_BASE, "cb plan: CB channel base");
    check(memcmp(plan.tag, "D589", 4) == 0, "cb plan: tag D589");
    check(plan.in_len == in_len && plan.out_len == 0, "cb plan: header lengths");
    check(plan.in_offset ==
              ASI_DCPEP_CH_CB_BASE + off + ASI_DCPEP_CALL_HDR_SIZE,
          "cb plan: input offset is shared-region relative");
    check(shmem[plan.in_offset] == 0x11, "cb plan: input offset addresses the payload");
    check(plan.out_offset == plan.in_offset + in_len, "cb plan: reply offset");
    check(plan.ack_ctx == ASI_DCPEP_CTX_CB, "cb plan: ack echoes the arrival context");
    check(plan.ack_message == asi_dcpep_msg(ASI_DCPEP_CTX_CB, true, 0, 0),
          "cb plan: ack is dcpep_msg(ctx,0,0)|ACK (Asahi iomfb.c:218-224)");

    /* The OOBCMD/OOBCB wrinkle: an unsolicited callback announced with
     * CTX==OOBCMD is read from the OOBCB buffer, and the ack still echoes
     * OOBCMD. */
    build_cb(shmem, ASI_DCPEP_CH_OOBCB_BASE, off, "D000", 4, 4);
    check(asi_dcpep_cb_plan_build(
              shmem, ASI_DCPEP_SHMEM_SIZE,
              asi_dcpep_msg(ASI_DCPEP_CTX_OOBCMD, false, (uint16_t)off,
                            asi_dcpep_call_data_size(4, 4)),
              &plan) == ASI_DCPEP_OK,
          "cb plan: OOBCMD-context callback");
    check(plan.route == ASI_DCPEP_RX_OOBCB, "cb plan: route OOBCB");
    check(plan.channel_base == ASI_DCPEP_CH_OOBCB_BASE,
          "cb plan: OOBCMD reads the OOBCB buffer, not OOBCMD's own");
    check(plan.ack_ctx == ASI_DCPEP_CTX_OOBCMD,
          "cb plan: OOBCMD ack echoes OOBCMD even though the read came from OOBCB");
    check(plan.out_offset ==
              ASI_DCPEP_CH_OOBCB_BASE + off + ASI_DCPEP_CALL_HDR_SIZE + 4,
          "cb plan: OOBCB reply offset");

    /* An ACK is the caller's own completion and has no plan. */
    check(asi_dcpep_cb_plan_build(
              shmem, ASI_DCPEP_SHMEM_SIZE,
              asi_dcpep_msg(ASI_DCPEP_CTX_CMD, true, 0, 0), &plan) ==
              ASI_DCPEP_ERR_TYPE,
          "cb plan rejects an ACK");
    /* A non-Msg word (SetShmem/InitComplete) has no plan either. */
    check(asi_dcpep_cb_plan_build(shmem, ASI_DCPEP_SHMEM_SIZE,
                                  asi_dcpep_msg_init_complete(), &plan) ==
              ASI_DCPEP_ERR_TYPE,
          "cb plan rejects a non-Msg word");
    /* A context with no channel at all. */
    check(asi_dcpep_cb_plan_build(shmem, ASI_DCPEP_SHMEM_SIZE,
                                  asi_dcpep_msg(1, false, 0, 12), &plan) ==
              ASI_DCPEP_ERR_TYPE,
          "cb plan rejects a context outside the Rx table");

    /* A header whose reserved reply region would leave the channel. Place the
     * call so that off + 12 + in_len is inside the channel but the out_len
     * reservation is not. */
    {
        uint32_t tail_off = ASI_DCPEP_CHANNEL_SIZE - 0x40;
        build_cb(shmem, ASI_DCPEP_CH_CB_BASE, tail_off, "D999", 4, 0x100);
        check(asi_dcpep_cb_plan_build(
                  shmem, ASI_DCPEP_SHMEM_SIZE,
                  asi_dcpep_msg(ASI_DCPEP_CTX_CB, false, (uint16_t)tail_off,
                                ASI_DCPEP_CALL_HDR_SIZE + 4),
                  &plan) == ASI_DCPEP_ERR_RANGE,
              "cb plan rejects a reply region that leaves the channel");
    }

    /* A shared region too small to contain the selected channel. */
    check(asi_dcpep_cb_plan_build(
              shmem, ASI_DCPEP_CH_CB_BASE + 0x10,
              asi_dcpep_msg(ASI_DCPEP_CTX_CB, false, (uint16_t)off, len),
              &plan) == ASI_DCPEP_ERR_RANGE,
          "cb plan rejects a truncated shared region");

    check(asi_dcpep_cb_plan_build(NULL, ASI_DCPEP_SHMEM_SIZE, 0, &plan) ==
              ASI_DCPEP_ERR_ARGUMENT,
          "cb plan null shmem");
    check(asi_dcpep_cb_plan_build(shmem, ASI_DCPEP_SHMEM_SIZE, 0, NULL) ==
              ASI_DCPEP_ERR_ARGUMENT,
          "cb plan null output");

    free(shmem);
}

/* ---- J414s V13_5 A408 timestamp workaround ---- */

static void test_j414s_swap_payload(void)
{
    uint8_t payload[ASI_DCPEP_SWAP_SUBMIT_V13_5_INPUT_SIZE];
    uint8_t call[ASI_DCPEP_CALL_HDR_SIZE +
                 ASI_DCPEP_SWAP_SUBMIT_V13_5_INPUT_SIZE];
    uint8_t response[ASI_DCPEP_SWAP_SUBMIT_V13_5_OUTPUT_SIZE] = {
        1, 0x78, 0x56, 0x34, 0x12, 0x04, 0x00, 0x00, 0x00,
        0, 0, 0,
    };
    struct asi_dcpep_swap_submit_v13_5 config = {
        .swap_id = 0x21u,
        .surface_id = 3u,
        .surface_iova = UINT64_C(0x12345000),
        .width = 3024u,
        .height = 1964u,
        .stride = 12096u,
        .use_timestamps = true,
        .timestamp = 120u,
        .surface_slot = ASI_DCPEP_SWAP_PRIMARY_SLOT,
    };
    uint8_t timestamp[8] = {120, 0, 0, 0, 0, 0, 0, 0};
    uint8_t no_timestamp[8] = {0};
    uint32_t data_size = 0;
    uint8_t out_bool = 0;
    uint32_t opaque = 0;
    uint32_t ret = 0;
    uint64_t fnv = UINT64_C(14695981039346656037);
    size_t byte_index;

    check(ASI_DCPEP_SWAP_REC_V13_5_SIZE == 0x468u,
          "V13_5 swap record size");
    check(ASI_DCPEP_IOSURFACE_V13_5_SIZE == 0x22Cu,
          "V13_5 IOSurface size");
    check(ASI_DCPEP_SWAP_SUBMIT_V13_5_INPUT_SIZE == 0x1884u,
          "V13_5 A408 input size");
    check(asi_dcpep_j414s_uses_timestamps(3024, 1964, 120),
          "J414s 120 Hz timestamp policy");
    check(!asi_dcpep_j414s_uses_timestamps(3024, 1964, 60),
          "J414s 60 Hz leaves timestamps clear");
    check(!asi_dcpep_j414s_uses_timestamps(3024, 1964, 121),
          "J414s non-fixed rate cannot enable timestamps");
    check(asi_dcpep_j414s_uses_timestamps(3456, 2234, 120),
          "16-inch ProMotion 120 Hz timestamp policy");
    check(!asi_dcpep_j414s_uses_timestamps(2560, 1664, 120),
          "non-ProMotion Air geometry leaves timestamps clear");

    check(asi_dcpep_swap_submit_v13_5_pack(&config, payload) == ASI_DCPEP_OK,
          "V13_5 A408 pack");
    check_bytes(payload + ASI_DCPEP_SWAP_TS1_OFFSET, timestamp, sizeof(timestamp),
                "A408 ts1 = 120");
    check_bytes(payload + ASI_DCPEP_SWAP_TS2_OFFSET, timestamp, sizeof(timestamp),
                "A408 ts2 = 120");
    check_bytes(payload + ASI_DCPEP_SWAP_TS3_OFFSET, timestamp, sizeof(timestamp),
                "A408 ts3 = 120");
    check(payload[0x50] == 0x21, "A408 swap ID");
    /*
     * Everything describing the surface must land in the slot swap_enabled
     * names, and that slot must not be 0.
     *
     * Asahi computes l = MAX_BLEND_SURFACES - normalized_zpos (== 2 for a
     * single unblended plane) and says why: "Despite having 4 surfaces, we can
     * only blend two. Surface 0 is also unusable on some machines, so ignore
     * it." (iomfb_template.c:1325-1333)
     *
     * The record's per-surface arrays are u32 surf_ids[4] @0x54,
     * dcp_rect src_rect[4] @0x64, u32 surf_flags[4] @0xA4, u32 surf_unk[4]
     * @0xB4, dcp_rect dst_rect[4] @0xC4.
     */
    check(test_get_u32le(payload + 0x54u + 4u * ASI_DCPEP_SWAP_PRIMARY_SLOT) ==
              3u,
          "A408 surface ID lands in the primary slot");
    check(test_get_u32le(payload + 0x54u) == 0u,
          "A408 leaves the unusable slot 0 surface ID clear");
    check(test_get_u32le(payload + 0x64u +
                         0x10u * ASI_DCPEP_SWAP_PRIMARY_SLOT + 8u) == 3024u &&
              test_get_u32le(payload + 0xC4u +
                             0x10u * ASI_DCPEP_SWAP_PRIMARY_SLOT + 8u) == 3024u,
          "A408 src/dst rects land in the primary slot");
    check(test_get_u32le(payload + 0xA4u + 4u * ASI_DCPEP_SWAP_PRIMARY_SLOT) ==
              1u,
          "A408 surface flags land in the primary slot");
    /*
     * The regression this pins: swap_enabled is a per-slot bitmask, and
     * IOMFB_SET_BACKGROUND|0x7 is Asahi's ONE-TIME startup clear, not a flip.
     * Sending it on every present enables slots 0/1/2 while supplying one
     * surface and marking the rest null -- DCP acks the A408 and never
     * completes the swap, which is the submitted=1 completed=0 signature
     * measured on 0.1.316.
     */
    check(test_get_u32le(payload + 0x104u) ==
              (UINT32_C(1) << ASI_DCPEP_SWAP_PRIMARY_SLOT),
          "steady-state A408 enables only the primary slot");
    check(test_get_u32le(payload + 0x108u) == test_get_u32le(payload + 0x104u),
          "A408 swap_enabled and swap_completed are set together");
    check(test_get_u32le(payload + 0x10Cu) == 0u,
          "steady-state A408 carries no background clear");
    check(test_get_u64le(payload + 0x468u +
                         4u * ASI_DCPEP_IOSURFACE_V13_5_SIZE +
                         8u * ASI_DCPEP_SWAP_PRIMARY_SLOT) ==
              UINT64_C(0x12345000),
          "A408 surf_iova lands in the primary slot");
    check(test_get_u32le(payload + ASI_DCPEP_SWAP_BL_VALUE_OFFSET) ==
              ASI_DCPEP_BACKLIGHT_DEFAULT_DAC &&
              payload[ASI_DCPEP_SWAP_BL_POWER_OFFSET] ==
                  ASI_DCPEP_BACKLIGHT_POWER_ON,
          "A408 unset brightness preserves the historical 99-nit default");
    /* The IOSurface descriptor moves with the slot too. */
    check(memcmp(payload + 0x468u +
                     ASI_DCPEP_IOSURFACE_V13_5_SIZE *
                         ASI_DCPEP_SWAP_PRIMARY_SLOT + 11u,
                 "ARGB", 4) == 0,
          "A408 BGRA fourcc wire bytes");
    check(test_get_u64le(payload + 0x468u +
                         ASI_DCPEP_IOSURFACE_V13_5_SIZE *
                             ASI_DCPEP_SWAP_PRIMARY_SLOT + 0x51u) == 1u &&
              test_get_u64le(payload + 0x468u +
                             ASI_DCPEP_IOSURFACE_V13_5_SIZE *
                                 ASI_DCPEP_SWAP_PRIMARY_SLOT + 0x149u) == 1u &&
              test_get_u64le(payload + 0x468u +
                             ASI_DCPEP_IOSURFACE_V13_5_SIZE *
                                 ASI_DCPEP_SWAP_PRIMARY_SLOT + 0x1EDu) == 0u,
          "A408 linear IOSurface pointer-presence fields match m1n1 V13_5");
    check(asi_dcpep_swap_submit_v13_5_validate(&config) == ASI_DCPEP_OK,
          "primary slot validates");
    check(asi_dcpep_call_pack(
              "A408", payload, ASI_DCPEP_SWAP_SUBMIT_V13_5_INPUT_SIZE,
              ASI_DCPEP_SWAP_SUBMIT_V13_5_OUTPUT_SIZE, call, sizeof(call),
              &data_size) == ASI_DCPEP_OK,
          "A408 framing pack");
    check(data_size == ASI_DCPEP_CALL_HDR_SIZE +
                           ASI_DCPEP_SWAP_SUBMIT_V13_5_INPUT_SIZE +
                           ASI_DCPEP_SWAP_SUBMIT_V13_5_OUTPUT_SIZE,
          "A408 call data size");

    check(asi_dcpep_swap_submit_v13_5_response_parse(
              response, sizeof(response), &out_bool, &opaque, &ret) ==
              ASI_DCPEP_OK,
          "A408 response parse");
    check(out_bool == 1 && opaque == 0x12345678u && ret == 4u,
          "A408 Ret=4 rejection response fields");
    check(asi_dcpep_swap_rec_set_timestamps(payload, 0) ==
              ASI_DCPEP_ERR_ARGUMENT,
          "A408 rejects zero timestamp");

    config.use_timestamps = false;
    config.timestamp = 0;
    check(asi_dcpep_swap_submit_v13_5_pack(&config, payload) == ASI_DCPEP_OK,
          "60 Hz A408 packs without timestamp fields");
    check_bytes(payload + ASI_DCPEP_SWAP_TS1_OFFSET, no_timestamp,
                sizeof(no_timestamp), "60 Hz A408 ts1 clear");
    check_bytes(payload + ASI_DCPEP_SWAP_TS2_OFFSET, no_timestamp,
                sizeof(no_timestamp), "60 Hz A408 ts2 clear");
    check_bytes(payload + ASI_DCPEP_SWAP_TS3_OFFSET, no_timestamp,
                sizeof(no_timestamp), "60 Hz A408 ts3 clear");

    /* Slot 0 is the inherited boot framebuffer and is rejected outright. */
    config.surface_slot = 0u;
    check(asi_dcpep_swap_submit_v13_5_pack(&config, payload) ==
              ASI_DCPEP_ERR_ARGUMENT,
          "A408 rejects the unusable surface slot 0");
    config.surface_slot = ASI_DCPEP_SWAP_MAX_BLEND_SURFACES + 1u;
    check(asi_dcpep_swap_submit_v13_5_pack(&config, payload) ==
              ASI_DCPEP_ERR_ARGUMENT,
          "A408 rejects a slot beyond the blend range");
    config.surface_slot = ASI_DCPEP_SWAP_PRIMARY_SLOT;

    /*
     * The startup clear is additive and one-shot: Asahi ORs
     * IOMFB_SET_BACKGROUND|0x7 with bg_color 0xFF000000 into the first swap
     * only, then flips normally forever after (iomfb_template.c:1302-1310,
     * dcp->surfaces_cleared).  0x7 already covers the primary slot, so the
     * enabled mask is unchanged by the OR -- what distinguishes the two is the
     * background bit and the colour.
     */
    config.clear_surfaces = true;
    check(asi_dcpep_swap_submit_v13_5_pack(&config, payload) == ASI_DCPEP_OK,
          "startup-clear A408 packs");
    check(test_get_u32le(payload + 0x104u) ==
              (ASI_DCPEP_SWAP_SET_BACKGROUND |
               ASI_DCPEP_SWAP_STARTUP_CLEAR_MASK |
               (UINT32_C(1) << ASI_DCPEP_SWAP_PRIMARY_SLOT)),
          "startup-clear A408 adds the background clear to the primary slot");
    check(test_get_u32le(payload + 0x108u) == test_get_u32le(payload + 0x104u),
          "startup-clear A408 keeps the enabled/completed pair together");
    check(test_get_u32le(payload + 0x10Cu) == UINT32_C(0xFF000000),
          "startup-clear A408 carries opaque black");
    config.clear_surfaces = false;

    config.cursor_visible = true;
    config.cursor_surface_id = 4u;
    config.cursor_iova = UINT64_C(0x22344000);
    config.cursor_width = 128u;
    config.cursor_height = 128u;
    config.cursor_stride = 512u;
    config.cursor_src_x = 32u;
    config.cursor_src_y = 32u;
    config.cursor_dst_x = 0u;
    config.cursor_dst_y = 0u;
    config.cursor_rect_width = 32u;
    config.cursor_rect_height = 32u;
    check(asi_dcpep_swap_submit_v13_5_pack(&config, payload) == ASI_DCPEP_OK,
          "A408 primary plus cursor packs");
    check(test_get_u32le(payload + 0x104u) ==
              ((UINT32_C(1) << ASI_DCPEP_SWAP_PRIMARY_SLOT) |
               (UINT32_C(1) << (ASI_DCPEP_SWAP_PRIMARY_SLOT - 1u))),
          "cursor enables only the second usable blend slot");
    check(test_get_u32le(payload + 0x54u +
                         4u * (ASI_DCPEP_SWAP_PRIMARY_SLOT - 1u)) == 4u,
          "cursor surface id lands in zpos-1 slot");
    check(test_get_u32le(payload + 0x64u +
                             0x10u * (ASI_DCPEP_SWAP_PRIMARY_SLOT - 1u)) == 32u &&
              test_get_u32le(payload + 0x64u +
                             0x10u * (ASI_DCPEP_SWAP_PRIMARY_SLOT - 1u) +
                             4u) == 32u &&
              test_get_u32le(payload + 0xC4u +
                             0x10u * (ASI_DCPEP_SWAP_PRIMARY_SLOT - 1u)) ==
                  0u,
          "cursor source crop and destination position are encoded");
    check(test_get_u64le(payload + 0x468u +
                         4u * ASI_DCPEP_IOSURFACE_V13_5_SIZE +
                         8u * (ASI_DCPEP_SWAP_PRIMARY_SLOT - 1u)) ==
              UINT64_C(0x22344000),
          "cursor IOVA lands in zpos-1 slot");
    config.cursor_rect_width = 31u;
    check(asi_dcpep_swap_submit_v13_5_validate(&config) ==
              ASI_DCPEP_ERR_RANGE,
          "cursor destination below Asahi's 32-pixel floor is rejected");
    config.cursor_rect_width = 32u;
    config.cursor_width = 40u;
    config.cursor_stride = 160u;
    check(asi_dcpep_swap_submit_v13_5_validate(&config) ==
              ASI_DCPEP_ERR_RANGE,
          "cursor pitch not aligned to 64 bytes is rejected");
    config.cursor_width = 128u;
    config.cursor_stride = 512u;
    config.cursor_dst_x = 3024u;
    check(asi_dcpep_swap_submit_v13_5_validate(&config) ==
              ASI_DCPEP_ERR_RANGE,
          "cursor rectangle outside primary is rejected");
    config.cursor_dst_x = 0u;
    config.cursor_visible = false;

    /*
     * Regression pin over the whole payload.
     *
     * This replaces a byte-exact oracle taken from m1n1's V13_5
     * IOMobileFramebufferAP.A408.in_struct.  That oracle was a faithful
     * capture of m1n1's *boot* swap -- one swap, surface in slot 0, the
     * startup-clear mask -- and the driver had cloned it as its steady-state
     * flip, which is the defect fixed here.  It is no longer the right
     * expectation, so it is retired rather than quietly re-hashed: the field
     * placement it used to pin is now pinned explicitly by the slot assertions
     * above, and this hash covers the remaining fixed-capacity array padding,
     * scalar ordering and pointer-null markers.
     */
    config.swap_id = 13u;
    config.surface_iova = UINT64_C(0x10010118000);
    config.use_backlight = false;
    check(asi_dcpep_swap_submit_v13_5_pack(&config, payload) == ASI_DCPEP_OK,
          "captured J414s V13_5 geometry packs");
    for (byte_index = 0; byte_index < sizeof(payload); byte_index++) {
        fnv ^= payload[byte_index];
        fnv *= UINT64_C(1099511628211);
    }
    check(fnv == UINT64_C(0x1007A0065048078F),
          "A408 steady-state payload regression pin");

    config.use_backlight = true;
    config.backlight_dac = UINT32_C(0x12345670);
    config.backlight_power = ASI_DCPEP_BACKLIGHT_POWER_ON;
    check(asi_dcpep_swap_submit_v13_5_pack(&config, payload) == ASI_DCPEP_OK,
          "A408 custom brightness pack");
    check(test_get_u32le(payload + ASI_DCPEP_SWAP_BL_VALUE_OFFSET) ==
              UINT32_C(0x12345670) &&
              payload[ASI_DCPEP_SWAP_BL_POWER_OFFSET] ==
                  ASI_DCPEP_BACKLIGHT_POWER_ON,
          "A408 carries the requested brightness DAC and power");
    config.backlight_dac = 0;
    check(asi_dcpep_swap_submit_v13_5_pack(&config, payload) == ASI_DCPEP_OK &&
              test_get_u32le(payload + ASI_DCPEP_SWAP_BL_VALUE_OFFSET) == 0,
          "A408 custom minimum brightness preserves DAC zero");
    config.backlight_power = 1;
    check(asi_dcpep_swap_submit_v13_5_pack(&config, payload) ==
              ASI_DCPEP_ERR_ARGUMENT,
          "A408 rejects unknown backlight power flags");
}

/* ---- Pinned methods ---- */

static void test_pinned_methods(void)
{
    check(ASI_DCPEP_PINNED_METHODS_COUNT == 7, "pinned methods count");

    const struct asi_dcpep_method *m = NULL;
    check(asi_dcpep_lookup_pinned("A000", &m) == ASI_DCPEP_OK, "lookup A000");
    check(strcmp(m->name, "late_init_signal") == 0 && m->is_call, "A000 late_init_signal (ipc.py:595)");

    check(asi_dcpep_lookup_pinned("D000", &m) == ASI_DCPEP_OK, "lookup D000");
    check(strcmp(m->name, "did_boot_signal") == 0 && !m->is_call, "D000 did_boot_signal (ipc.py:603)");

    check(asi_dcpep_lookup_pinned("A407", &m) == ASI_DCPEP_OK, "lookup A407");
    check(strcmp(m->name, "swap_start") == 0 && m->is_call, "A407 swap_start (ipc.py:750)");

    check(asi_dcpep_lookup_pinned("A408", &m) == ASI_DCPEP_OK, "lookup A408");
    check(strcmp(m->name, "swap_submit_dcp") == 0 && m->is_call, "A408 swap_submit_dcp (ipc.py:751)");

    check(asi_dcpep_lookup_pinned("D589", &m) == ASI_DCPEP_OK, "lookup D589");
    check(strcmp(m->name, "swap_complete_ap_gated") == 0 && !m->is_call,
          "D589 swap_complete_ap_gated (ipc.py:860)");

    check(asi_dcpep_lookup_pinned("D591", &m) == ASI_DCPEP_OK, "lookup D591");
    check(strcmp(m->name, "swap_complete_intent_gated") == 0 && !m->is_call,
          "D591 swap_complete_intent_gated (ipc.py:862)");

    check(asi_dcpep_lookup_pinned("D592", &m) == ASI_DCPEP_OK, "lookup D592");
    check(strcmp(m->name, "abort_swap_ap_gated") == 0 && !m->is_call,
          "D592 abort_swap_ap_gated (ipc.py:863)");

    check(asi_dcpep_lookup_pinned("A999", &m) == ASI_DCPEP_ERR_NOT_FOUND, "lookup unknown tag");
    check(asi_dcpep_lookup_pinned(NULL, &m) == ASI_DCPEP_ERR_ARGUMENT, "lookup null tag");

    /* Cross-check every pinned entry's is_call flag against the A/D naming
     * convention it's also expected to satisfy. */
    for (unsigned i = 0; i < ASI_DCPEP_PINNED_METHODS_COUNT; i++) {
        const struct asi_dcpep_method *e = &asi_dcpep_pinned_methods[i];
        check(asi_dcpep_tag_is_call(e->tag) == e->is_call, "pinned method is_call matches tag prefix");
        char kind = 0;
        uint16_t num = 0;
        check(asi_dcpep_tag_parse_num(e->tag, &kind, &num) == ASI_DCPEP_OK,
              "pinned method tag follows the A###/D### convention");
    }
}

int main(void)
{
    test_constants();
    test_msg_type();
    test_set_shmem();
    test_init_complete();
    test_msg_word();
    test_channel_geometry();
    test_rx_classify();
    test_tags();
    test_call_hdr();
    test_stride_math();
    test_call_pack();
    test_cb_parse();
    test_swap_complete_parse();
    test_swap_abort_parse();
    test_cb_plan();
    test_j414s_swap_payload();
    test_pinned_methods();

    printf("apple-dcp-dcpep: classic dcpep full-RPC endpoint codec contract passed\n");
    return 0;
}
