/* SPDX-License-Identifier: MIT */
/*
 * Host tests for AppleIspIpcCore.
 *
 * The channel-table tests are the point of this file: the firmware allocates
 * its own channels and describes them in shared memory, so every field in that
 * table is untrusted input that the driver is about to turn into a kernel-mode
 * pointer.  Each rejection case below is a bug we would otherwise ship.
 */

#include <stdio.h>
#include <string.h>

#include "../AppleIspIpcCore.h"

static int failures;

#define check(cond)                                                                      \
    do {                                                                                 \
        if (!(cond)) {                                                                   \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                       \
            failures++;                                                                  \
        }                                                                                \
    } while (0)

/* The IPC surface the firmware hands the host. */
#define SURFACE_IOVA 0x00c48000ull
#define SURFACE_SIZE 0x1c000ull

static void put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
    p[2] = (uint8_t)((v >> 16) & 0xffu);
    p[3] = (uint8_t)((v >> 24) & 0xffu);
}

static void put64(uint8_t *p, uint64_t v)
{
    put32(p, (uint32_t)(v & 0xffffffffu));
    put32(p + 4, (uint32_t)((v >> 32) & 0xffffffffu));
}

static void write_desc(uint8_t *raw, const char *name, uint32_t type, uint32_t src,
                       uint32_t num, uint64_t iova)
{
    size_t i;

    memset(raw, 0, NTASI_ISP_CHAN_DESC_SIZE);
    for (i = 0; i < strlen(name) && i < NTASI_ISP_CHAN_DESC_NAME_SIZE; i++)
        raw[NTASI_ISP_CHAN_DESC_NAME_OFFSET + i] = (uint8_t)name[i];
    put32(raw + NTASI_ISP_CHAN_DESC_TYPE_OFFSET, type);
    put32(raw + NTASI_ISP_CHAN_DESC_SRC_OFFSET, src);
    put32(raw + NTASI_ISP_CHAN_DESC_NUM_OFFSET, num);
    put64(raw + NTASI_ISP_CHAN_DESC_IOVA_OFFSET, iova);
}

/*
 * A plausible seven-channel table: rings packed back to back inside the
 * surface, one doorbell bit each, types matching the reference's roles.
 */
static void build_good_table(uint8_t *table)
{
    static const char *const names[7] = {
        "TERMINAL", "IO", "DEBUG", "BUF_H2T", "BUF_T2H", "SHAREDMALLOC", "IO_T2H",
    };
    static const uint32_t types[7] = {
        NTASI_ISP_IPC_CHAN_TYPE_REPORT,  /* TERMINAL */
        NTASI_ISP_IPC_CHAN_TYPE_COMMAND, /* IO */
        NTASI_ISP_IPC_CHAN_TYPE_REPORT,  /* DEBUG */
        NTASI_ISP_IPC_CHAN_TYPE_COMMAND, /* BUF_H2T */
        NTASI_ISP_IPC_CHAN_TYPE_REPORT,  /* BUF_T2H */
        NTASI_ISP_IPC_CHAN_TYPE_REPORT,  /* SHAREDMALLOC */
        NTASI_ISP_IPC_CHAN_TYPE_REPLY,   /* IO_T2H */
    };
    uint64_t iova = SURFACE_IOVA + 0x1000u;
    uint32_t i;

    for (i = 0; i < 7u; i++) {
        write_desc(table + (size_t)i * NTASI_ISP_CHAN_DESC_SIZE, names[i], types[i],
                   i, 8u, iova);
        iova += 8u * NTASI_ISP_IPC_MESSAGE_SIZE;
    }
}

static void test_descriptor_offsets_are_the_packed_layout(void)
{
    /*
     * These are computed from the __packed struct, not copied from its field
     * names.  0x40 + 4 + 4 + 4 + 4 = 0x50 for the iova, then 0x2a u32s of
     * padding lands exactly on 0x100.
     */
    check(NTASI_ISP_CHAN_DESC_NAME_OFFSET == 0x00);
    check(NTASI_ISP_CHAN_DESC_NAME_SIZE == 64);
    check(NTASI_ISP_CHAN_DESC_TYPE_OFFSET == 0x40);
    check(NTASI_ISP_CHAN_DESC_SRC_OFFSET == 0x44);
    check(NTASI_ISP_CHAN_DESC_NUM_OFFSET == 0x48);
    check(NTASI_ISP_CHAN_DESC_IOVA_OFFSET == 0x50);
    check(NTASI_ISP_CHAN_DESC_IOVA_OFFSET + 8u + 0x2au * 4u ==
          NTASI_ISP_CHAN_DESC_SIZE);
    check(NTASI_ISP_CHAN_DESC_SIZE == 0x100);
    check(NTASI_ISP_IPC_MESSAGE_SIZE == 64);
    check(NTASI_ISP_IPC_MESSAGE_ARGS * 8u == NTASI_ISP_IPC_MESSAGE_SIZE);
}

static void test_role_names_and_matching(void)
{
    uint32_t i;

    check(NTASI_ISP_CHAN_ROLE_COUNT == 7);
    for (i = 0; i < (uint32_t)NTASI_ISP_CHAN_ROLE_COUNT; i++) {
        const char *name = ntasi_isp_chan_role_name((enum ntasi_isp_chan_role)i);

        check(name != NULL);
        check(ntasi_isp_chan_role_from_name(name) == (enum ntasi_isp_chan_role)i);
    }
    check(ntasi_isp_chan_role_name(NTASI_ISP_CHAN_ROLE_COUNT) == NULL);

    /* The reference matches with strcasecmp, so case must not matter... */
    check(ntasi_isp_chan_role_from_name("terminal") == NTASI_ISP_CHAN_TERMINAL);
    check(ntasi_isp_chan_role_from_name("SharedMalloc") ==
          NTASI_ISP_CHAN_SHAREDMALLOC);
    check(ntasi_isp_chan_role_from_name("buf_t2h") == NTASI_ISP_CHAN_BUF_T2H);
    /* ...but a prefix, a suffix or an unknown name must not match. */
    check(ntasi_isp_chan_role_from_name("IO_") == NTASI_ISP_CHAN_ROLE_COUNT);
    check(ntasi_isp_chan_role_from_name("I") == NTASI_ISP_CHAN_ROLE_COUNT);
    check(ntasi_isp_chan_role_from_name("IO_T2HX") == NTASI_ISP_CHAN_ROLE_COUNT);
    check(ntasi_isp_chan_role_from_name("") == NTASI_ISP_CHAN_ROLE_COUNT);
    check(ntasi_isp_chan_role_from_name(NULL) == NTASI_ISP_CHAN_ROLE_COUNT);

    /* IO and IO_T2H differ only by a suffix; make sure they never alias. */
    check(ntasi_isp_chan_role_from_name("IO") == NTASI_ISP_CHAN_IO);
    check(ntasi_isp_chan_role_from_name("IO_T2H") == NTASI_ISP_CHAN_IO_T2H);
}

static void test_translate_bounds(void)
{
    uint64_t offset = 0xdeadbeefu;

    check(ntasi_isp_ipc_translate(SURFACE_IOVA, 1, SURFACE_IOVA, SURFACE_SIZE,
                                  &offset));
    check(offset == 0u);
    check(ntasi_isp_ipc_translate(SURFACE_IOVA + SURFACE_SIZE - 1, 1, SURFACE_IOVA,
                                  SURFACE_SIZE, &offset));
    check(offset == SURFACE_SIZE - 1u);
    check(ntasi_isp_ipc_translate(SURFACE_IOVA, SURFACE_SIZE, SURFACE_IOVA,
                                  SURFACE_SIZE, &offset));

    /* One byte past the end, before the start, zero length, and a wrap. */
    check(!ntasi_isp_ipc_translate(SURFACE_IOVA, SURFACE_SIZE + 1, SURFACE_IOVA,
                                   SURFACE_SIZE, &offset));
    check(!ntasi_isp_ipc_translate(SURFACE_IOVA - 1, 1, SURFACE_IOVA, SURFACE_SIZE,
                                   &offset));
    check(!ntasi_isp_ipc_translate(SURFACE_IOVA, 0, SURFACE_IOVA, SURFACE_SIZE,
                                   &offset));
    check(!ntasi_isp_ipc_translate(UINT64_MAX - 1, 4, SURFACE_IOVA, SURFACE_SIZE,
                                   &offset));
    check(!ntasi_isp_ipc_translate(SURFACE_IOVA, 1, SURFACE_IOVA, 0, &offset));
}

static void test_good_table_parses(void)
{
    uint8_t table[7 * NTASI_ISP_CHAN_DESC_SIZE];
    struct ntasi_isp_channel_table parsed;
    uint32_t i;

    build_good_table(table);
    check(ntasi_isp_channel_table_parse(table, sizeof(table), 7, SURFACE_IOVA,
                                        SURFACE_SIZE, &parsed) == NTASI_ISP_IPC_OK);
    check(parsed.count == 7);

    for (i = 0; i < (uint32_t)NTASI_ISP_CHAN_ROLE_COUNT; i++) {
        const struct ntasi_isp_channel *chan =
            ntasi_isp_channel_for_role(&parsed, (enum ntasi_isp_chan_role)i);

        check(chan != NULL);
        if (chan == NULL)
            continue;
        check(chan->role == (enum ntasi_isp_chan_role)i);
        check(chan->num == 8);
        check(chan->size == 8u * NTASI_ISP_IPC_MESSAGE_SIZE);
        check(chan->doorbell == (1u << chan->src));
        /* The ring must be inside the surface at the offset we computed. */
        check(chan->offset + chan->size <= SURFACE_SIZE);
        check(chan->iova == SURFACE_IOVA + chan->offset);
    }

    /* IO is the command channel; BUF_T2H is a report channel. */
    check(ntasi_isp_channel_for_role(&parsed, NTASI_ISP_CHAN_IO)->type ==
          NTASI_ISP_IPC_CHAN_TYPE_COMMAND);
    check(ntasi_isp_channel_for_role(&parsed, NTASI_ISP_CHAN_BUF_T2H)->type ==
          NTASI_ISP_IPC_CHAN_TYPE_REPORT);
}

static void test_table_rejections(void)
{
    uint8_t table[8 * NTASI_ISP_CHAN_DESC_SIZE];
    struct ntasi_isp_channel_table parsed;

    /* A count of zero, and a count above the ceiling. */
    build_good_table(table);
    check(ntasi_isp_channel_table_parse(table, sizeof(table), 0, SURFACE_IOVA,
                                        SURFACE_SIZE,
                                        &parsed) == NTASI_ISP_IPC_ERR_COUNT);
    check(ntasi_isp_channel_table_parse(table, sizeof(table), 17, SURFACE_IOVA,
                                        SURFACE_SIZE,
                                        &parsed) == NTASI_ISP_IPC_ERR_COUNT);

    /* A count larger than what the caller actually mapped. */
    check(ntasi_isp_channel_table_parse(table, 3 * NTASI_ISP_CHAN_DESC_SIZE, 7,
                                        SURFACE_IOVA, SURFACE_SIZE,
                                        &parsed) == NTASI_ISP_IPC_ERR_TRUNCATED);

    /* A ring that starts inside the surface but runs off the end. */
    build_good_table(table);
    put32(table + 2 * NTASI_ISP_CHAN_DESC_SIZE + NTASI_ISP_CHAN_DESC_NUM_OFFSET,
          0x10000u);
    check(ntasi_isp_channel_table_parse(table, sizeof(table), 7, SURFACE_IOVA,
                                        SURFACE_SIZE,
                                        &parsed) == NTASI_ISP_IPC_ERR_CHAN_BOUNDS);

    /* A ring entirely outside the surface -- the arbitrary-write primitive. */
    build_good_table(table);
    put64(table + 3 * NTASI_ISP_CHAN_DESC_SIZE + NTASI_ISP_CHAN_DESC_IOVA_OFFSET,
          0xffff000000000000ull);
    check(ntasi_isp_channel_table_parse(table, sizeof(table), 7, SURFACE_IOVA,
                                        SURFACE_SIZE,
                                        &parsed) == NTASI_ISP_IPC_ERR_CHAN_BOUNDS);

    /* An invalid channel type. */
    build_good_table(table);
    put32(table + 1 * NTASI_ISP_CHAN_DESC_SIZE + NTASI_ISP_CHAN_DESC_TYPE_OFFSET, 3u);
    check(ntasi_isp_channel_table_parse(table, sizeof(table), 7, SURFACE_IOVA,
                                        SURFACE_SIZE,
                                        &parsed) == NTASI_ISP_IPC_ERR_CHAN_TYPE);

    /* A zero-depth ring. */
    build_good_table(table);
    put32(table + 0 * NTASI_ISP_CHAN_DESC_SIZE + NTASI_ISP_CHAN_DESC_NUM_OFFSET, 0u);
    check(ntasi_isp_channel_table_parse(table, sizeof(table), 7, SURFACE_IOVA,
                                        SURFACE_SIZE,
                                        &parsed) == NTASI_ISP_IPC_ERR_CHAN_DEPTH);

    /* A src that would shift a 32-bit doorbell out of range. */
    build_good_table(table);
    put32(table + 4 * NTASI_ISP_CHAN_DESC_SIZE + NTASI_ISP_CHAN_DESC_SRC_OFFSET, 32u);
    check(ntasi_isp_channel_table_parse(table, sizeof(table), 7, SURFACE_IOVA,
                                        SURFACE_SIZE,
                                        &parsed) == NTASI_ISP_IPC_ERR_CHAN_SRC);

    /* An empty name. */
    build_good_table(table);
    memset(table + 5 * NTASI_ISP_CHAN_DESC_SIZE, 0, NTASI_ISP_CHAN_DESC_NAME_SIZE);
    check(ntasi_isp_channel_table_parse(table, sizeof(table), 7, SURFACE_IOVA,
                                        SURFACE_SIZE,
                                        &parsed) == NTASI_ISP_IPC_ERR_CHAN_NAME);

    /* A missing required role: rename SHAREDMALLOC to something else. */
    build_good_table(table);
    memset(table + 5 * NTASI_ISP_CHAN_DESC_SIZE, 0, NTASI_ISP_CHAN_DESC_NAME_SIZE);
    memcpy(table + 5 * NTASI_ISP_CHAN_DESC_SIZE, "SOMETHING", 9);
    check(ntasi_isp_channel_table_parse(table, sizeof(table), 7, SURFACE_IOVA,
                                        SURFACE_SIZE,
                                        &parsed) == NTASI_ISP_IPC_ERR_MISSING);

    /* Two channels claiming one role. */
    build_good_table(table);
    memset(table + 2 * NTASI_ISP_CHAN_DESC_SIZE, 0, NTASI_ISP_CHAN_DESC_NAME_SIZE);
    memcpy(table + 2 * NTASI_ISP_CHAN_DESC_SIZE, "TERMINAL", 8);
    check(ntasi_isp_channel_table_parse(table, sizeof(table), 7, SURFACE_IOVA,
                                        SURFACE_SIZE,
                                        &parsed) == NTASI_ISP_IPC_ERR_DUPLICATE);

    /* Two rings sharing memory. */
    build_good_table(table);
    put64(table + 6 * NTASI_ISP_CHAN_DESC_SIZE + NTASI_ISP_CHAN_DESC_IOVA_OFFSET,
          SURFACE_IOVA + 0x1000u);
    check(ntasi_isp_channel_table_parse(table, sizeof(table), 7, SURFACE_IOVA,
                                        SURFACE_SIZE,
                                        &parsed) == NTASI_ISP_IPC_ERR_OVERLAP);
}

static void test_unterminated_name_is_not_read_past(void)
{
    uint8_t table[NTASI_ISP_CHAN_DESC_SIZE];
    struct ntasi_isp_channel chan;
    uint32_t i;

    /*
     * A 64-byte name with no NUL.  kstrdup() on this in the reference reads
     * past the field and into `type`/`src`/`num`.  We must stop at 64 and
     * terminate ourselves.  The sanitizer build is what actually catches a
     * regression here; this check pins the observable result.
     */
    write_desc(table, "TERMINAL", NTASI_ISP_IPC_CHAN_TYPE_REPORT, 0, 4,
               SURFACE_IOVA + 0x100u);
    for (i = 0; i < NTASI_ISP_CHAN_DESC_NAME_SIZE; i++)
        table[NTASI_ISP_CHAN_DESC_NAME_OFFSET + i] = (uint8_t)'A';

    check(ntasi_isp_chan_desc_parse(table, SURFACE_IOVA, SURFACE_SIZE, &chan) ==
          NTASI_ISP_IPC_OK);
    check(strlen(chan.name) == NTASI_ISP_CHAN_DESC_NAME_SIZE);
    check(chan.name[NTASI_ISP_CHAN_DESC_NAME_SIZE] == '\0');
    check(chan.role == NTASI_ISP_CHAN_ROLE_COUNT);
}

static void test_cursor_wraps_at_num_minus_one(void)
{
    /* isp-ipc.c:98-105.  An off-by-one here desynchronises the rings forever. */
    check(ntasi_isp_channel_next_cursor(0, 4) == 1);
    check(ntasi_isp_channel_next_cursor(1, 4) == 2);
    check(ntasi_isp_channel_next_cursor(2, 4) == 3);
    check(ntasi_isp_channel_next_cursor(3, 4) == 0);
    check(ntasi_isp_channel_next_cursor(0, 1) == 0);
    /* A cursor already past the end must still land in range. */
    check(ntasi_isp_channel_next_cursor(99, 4) == 0);
    check(ntasi_isp_channel_next_cursor(0, 0) == 0);
}

static void test_message_flags(void)
{
    check(NTASI_ISP_IPC_FLAG_ACK == 0x1);
    check(NTASI_ISP_IPC_FLAG_TERMINAL_ACK == 0x3);

    /* Only the low nibble is examined, and only ACK / TERMINAL_ACK count. */
    check(ntasi_isp_message_rx_done(0x1));
    check(ntasi_isp_message_rx_done(0x3));
    check(ntasi_isp_message_rx_done(0xdeadbee1ull));
    check(ntasi_isp_message_rx_done(0xdeadbee3ull));
    check(!ntasi_isp_message_rx_done(0x0));
    check(!ntasi_isp_message_rx_done(0x2));
    check(!ntasi_isp_message_rx_done(0xdeadbee0ull));
    check(!ntasi_isp_message_rx_done(0xdeadbee4ull));

    /* A reply is the request with the ACK bit added, and nothing else. */
    check(ntasi_isp_message_tx_acked(0xc48000ull, 0xc48001ull));
    check(!ntasi_isp_message_tx_acked(0xc48000ull, 0xc48003ull));
    check(!ntasi_isp_message_tx_acked(0xc48000ull, 0xc48000ull));
}

static void test_message_round_trip_and_arg0_ordering(void)
{
    uint8_t raw[NTASI_ISP_IPC_MESSAGE_SIZE];
    struct ntasi_isp_message msg;
    struct ntasi_isp_message back;
    uint32_t i;

    memset(raw, 0xcc, sizeof(raw));
    for (i = 0; i < NTASI_ISP_IPC_MESSAGE_ARGS; i++)
        msg.arg[i] = 0x1122334455667700ull + i;

    ntasi_isp_message_encode_tail(raw, &msg);
    /*
     * arg0 must still be untouched: writing it is what publishes the message,
     * and the tail encoder must not do that.
     */
    check(raw[0] == 0xcc);
    check(raw[7] == 0xcc);

    ntasi_isp_message_encode_arg0(raw, msg.arg[0]);
    ntasi_isp_message_decode(raw, &back);
    for (i = 0; i < NTASI_ISP_IPC_MESSAGE_ARGS; i++)
        check(back.arg[i] == msg.arg[i]);

    /* Little-endian on the wire regardless of host order. */
    check(raw[0] == 0x00);
    check(raw[1] == 0x77);
    check(raw[7] == 0x11);
}

static void test_sharedmalloc_classification(void)
{
    struct ntasi_isp_message req;
    struct ntasi_isp_sm_request out;
    struct ntasi_isp_message rsp;
    uint32_t i;

    for (i = 0; i < NTASI_ISP_IPC_MESSAGE_ARGS; i++)
        req.arg[i] = 0;

    /* A plain allocation of an untyped surface: allocate, do not map. */
    req.arg[0] = 0;
    req.arg[1] = 0x8000;
    req.arg[2] = 0x12345678;
    ntasi_isp_sm_classify(&req, &out);
    check(out.action == NTASI_ISP_SM_ACTION_ALLOCATE);
    check(out.size == 0x8000);
    check(!out.want_mapping);
    check(!out.is_log);
    check(!out.is_buffer_return);

    /* "LOG" must be mapped so the firmware log can be read. */
    req.arg[2] = NTASI_ISP_SM_SURFACE_TYPE_LOG;
    ntasi_isp_sm_classify(&req, &out);
    check(out.is_log);
    check(out.want_mapping);

    /* "MISC" is only the buffer-return surface at exactly 0xc000 bytes. */
    req.arg[1] = NTASI_ISP_SM_BT_SURFACE_SIZE;
    req.arg[2] = NTASI_ISP_SM_SURFACE_TYPE_MISC;
    ntasi_isp_sm_classify(&req, &out);
    check(out.is_buffer_return);
    check(out.want_mapping);

    req.arg[1] = NTASI_ISP_SM_BT_SURFACE_SIZE + 0x4000u;
    ntasi_isp_sm_classify(&req, &out);
    check(!out.is_buffer_return);
    check(!out.want_mapping);

    /* A non-zero arg0 is a free request, which we ACK and deliberately ignore. */
    req.arg[0] = 0x1000;
    ntasi_isp_sm_classify(&req, &out);
    check(out.action == NTASI_ISP_SM_ACTION_ACK_ONLY);

    /* Zero-size and absurd allocations are refused rather than passed on. */
    req.arg[0] = 0;
    req.arg[1] = 0;
    ntasi_isp_sm_classify(&req, &out);
    check(out.action == NTASI_ISP_SM_ACTION_REJECT);
    req.arg[1] = NTASI_ISP_SM_MAX_ALLOC + 1u;
    ntasi_isp_sm_classify(&req, &out);
    check(out.action == NTASI_ISP_SM_ACTION_REJECT);

    /* Replies. */
    ntasi_isp_sm_reply_allocated(&rsp, 0x1234000);
    check(rsp.arg[0] == (0x1234000ull | NTASI_ISP_IPC_FLAG_ACK));
    check(rsp.arg[1] == 0 && rsp.arg[2] == 0);
    ntasi_isp_sm_reply_allocated_id(&rsp, 0x1234000, 42u);
    check(rsp.arg[0] == (0x1234000ull | NTASI_ISP_IPC_FLAG_ACK));
    check(rsp.arg[1] == 0 && rsp.arg[2] == 42u);
    ntasi_isp_sm_reply_ack(&rsp, 0x5550);
    check(rsp.arg[0] == (0x5550ull | NTASI_ISP_IPC_FLAG_ACK));
    ntasi_isp_tm_reply(&rsp);
    check(rsp.arg[0] == NTASI_ISP_IPC_FLAG_ACK);
    check(rsp.arg[1] == 0 && rsp.arg[2] == 0);
}

static void test_buflist_layout(void)
{
    uint8_t raw[NTASI_ISP_BUFLIST_HEADER_SIZE + 4 * NTASI_ISP_BUFLIST_ENTRY_SIZE];
    struct ntasi_isp_buflist_entry entry;
    struct ntasi_isp_buflist_entry back;
    uint64_t type = 0;
    uint64_t count = 0;

    check(NTASI_ISP_BUFLIST_ENTRY_SIZE == 0x40);
    check(NTASI_ISP_BUFLIST_HEADER_SIZE == 0x10);
    check(NTASI_ISP_BUFEXC_STAT_SIZE == 0x280);

    memset(raw, 0, sizeof(raw));
    check(ntasi_isp_buflist_write_header(raw, sizeof(raw), 2));
    check(ntasi_isp_buflist_read_header(raw, sizeof(raw), &type, &count));
    check(type == NTASI_ISP_BUFLIST_TYPE);
    check(count == 2);

    memset(&entry, 0, sizeof(entry));
    entry.num_planes = 2;
    entry.pool_type = NTASI_ISP_POOL_TYPE_RENDERED_SCL1;
    entry.iova[0] = 0x00d00000ull;
    entry.iova[1] = 0x00d20000ull;
    entry.flags[0] = NTASI_ISP_BUFLIST_PLANE_FLAG;
    entry.flags[1] = NTASI_ISP_BUFLIST_PLANE_FLAG;
    entry.tag = 7;

    check(ntasi_isp_buflist_write_entry(raw, sizeof(raw), 0, &entry));
    check(ntasi_isp_buflist_read_entry(raw, sizeof(raw), 0, &back));
    check(back.num_planes == 2);
    check(back.pool_type == NTASI_ISP_POOL_TYPE_RENDERED_SCL1);
    check(back.iova[0] == entry.iova[0]);
    check(back.iova[1] == entry.iova[1]);
    check(back.flags[0] == NTASI_ISP_BUFLIST_PLANE_FLAG);
    check(back.tag == 7);
    /* Unused plane slots must be zeroed, not left with stale data. */
    check(back.iova[2] == 0 && back.iova[3] == 0);
    check(back.flags[2] == 0 && back.flags[3] == 0);

    /* Bounds. */
    check(!ntasi_isp_buflist_write_entry(raw, sizeof(raw), 4, &entry));
    check(ntasi_isp_buflist_write_entry(raw, sizeof(raw), 3, &entry));
    entry.num_planes = 0;
    check(!ntasi_isp_buflist_write_entry(raw, sizeof(raw), 0, &entry));
    entry.num_planes = NTASI_ISP_BUFLIST_MAX_PLANES + 1u;
    check(!ntasi_isp_buflist_write_entry(raw, sizeof(raw), 0, &entry));
    check(!ntasi_isp_buflist_write_header(raw, 8, 1));
}

static void test_buflist_request_length_floor(void)
{
    /*
     * The firmware writes an isp_bufexc_stat back over this buffer, so the
     * declared length must never be less than 0x280 even for a tiny list.
     */
    check(ntasi_isp_buflist_request_length(0) == NTASI_ISP_BUFEXC_STAT_SIZE);
    check(ntasi_isp_buflist_request_length(1) == NTASI_ISP_BUFEXC_STAT_SIZE);
    check(ntasi_isp_buflist_request_length(9) == NTASI_ISP_BUFEXC_STAT_SIZE);
    /* 0x10 + 10 * 0x40 = 0x290, which is finally above the floor. */
    check(ntasi_isp_buflist_request_length(10) == 0x290);
    check(ntasi_isp_buflist_request_length(16) == 0x10 + 16 * 0x40);

    /* Return-path sanity. */
    check(ntasi_isp_buflist_return_is_sane(0x290, 10, 0x1000));
    check(!ntasi_isp_buflist_return_is_sane(0x290, 11, 0x1000));
    check(!ntasi_isp_buflist_return_is_sane(0x8, 0, 0x1000));
    check(!ntasi_isp_buflist_return_is_sane(0x2000, 1, 0x1000));
}

static void test_message_offsets(void)
{
    uint8_t table[NTASI_ISP_CHAN_DESC_SIZE];
    struct ntasi_isp_channel chan;

    write_desc(table, "IO", NTASI_ISP_IPC_CHAN_TYPE_COMMAND, 2, 4,
               SURFACE_IOVA + 0x2000u);
    check(ntasi_isp_chan_desc_parse(table, SURFACE_IOVA, SURFACE_SIZE, &chan) ==
          NTASI_ISP_IPC_OK);
    check(chan.doorbell == 4u);
    check(chan.offset == 0x2000u);
    check(ntasi_isp_channel_message_offset(&chan, 0) == 0x2000u);
    check(ntasi_isp_channel_message_offset(&chan, 3) == 0x2000u + 3u * 64u);
    /* Out of range must not produce a pointer past the ring. */
    check(ntasi_isp_channel_message_offset(&chan, 4) == 0u);
    check(ntasi_isp_channel_doorbell(31) == 0x80000000u);
    check(ntasi_isp_channel_doorbell(32) == 0u);
}

int main(void)
{
    test_descriptor_offsets_are_the_packed_layout();
    test_role_names_and_matching();
    test_translate_bounds();
    test_good_table_parses();
    test_table_rejections();
    test_unterminated_name_is_not_read_past();
    test_cursor_wraps_at_num_minus_one();
    test_message_flags();
    test_message_round_trip_and_arg0_ordering();
    test_sharedmalloc_classification();
    test_buflist_layout();
    test_buflist_request_length_floor();
    test_message_offsets();

    if (failures != 0) {
        printf("apple-isp-ipc: %d check(s) FAILED\n", failures);
        return 1;
    }
    printf("apple-isp-ipc: channel discovery, messages and buffer lists passed\n");
    return 0;
}
