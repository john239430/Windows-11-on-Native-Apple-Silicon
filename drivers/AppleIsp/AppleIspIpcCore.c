/* SPDX-License-Identifier: MIT */
/*
 * Apple ISP IPC layer.  See AppleIspIpcCore.h for the wire layout and for why
 * every field in the channel table is treated as untrusted input.
 */

#include "AppleIspIpcCore.h"

/* -- little-endian accessors -------------------------------------------- *
 *
 * Done byte-wise rather than by casting to a uint32_t or uint64_t pointer: the
 * descriptor
 * table is a packed structure inside a DMA surface with no alignment guarantee
 * beyond 4, and an unaligned 64-bit load is undefined behaviour even on ARM64
 * where it would usually work.  The sanitizer pass in run-host-tests.sh checks
 * this.
 */

static uint32_t isp_read_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static uint64_t isp_read_le64(const uint8_t *p)
{
    return (uint64_t)isp_read_le32(p) | ((uint64_t)isp_read_le32(p + 4) << 32);
}

static void isp_write_le32(uint8_t *p, uint32_t value)
{
    p[0] = (uint8_t)(value & 0xffu);
    p[1] = (uint8_t)((value >> 8) & 0xffu);
    p[2] = (uint8_t)((value >> 16) & 0xffu);
    p[3] = (uint8_t)((value >> 24) & 0xffu);
}

static void isp_write_le64(uint8_t *p, uint64_t value)
{
    isp_write_le32(p, (uint32_t)(value & 0xffffffffu));
    isp_write_le32(p + 4, (uint32_t)((value >> 32) & 0xffffffffu));
}

/* -- role names ---------------------------------------------------------- */

static const char *const isp_role_names[NTASI_ISP_CHAN_ROLE_COUNT] = {
    "TERMINAL", "IO", "DEBUG", "BUF_H2T", "BUF_T2H", "SHAREDMALLOC", "IO_T2H",
};

const char *ntasi_isp_chan_role_name(enum ntasi_isp_chan_role role)
{
    if ((unsigned)role >= (unsigned)NTASI_ISP_CHAN_ROLE_COUNT)
        return NULL;
    return isp_role_names[(unsigned)role];
}

/* ASCII-only, locale-independent tolower. */
static char isp_ascii_lower(char c)
{
    if (c >= 'A' && c <= 'Z')
        return (char)(c - 'A' + 'a');
    return c;
}

static bool isp_ascii_equal_nocase(const char *a, const char *b)
{
    size_t i = 0;

    for (;;) {
        char ca = isp_ascii_lower(a[i]);
        char cb = isp_ascii_lower(b[i]);

        if (ca != cb)
            return false;
        if (ca == '\0')
            return true;
        i++;
    }
}

enum ntasi_isp_chan_role ntasi_isp_chan_role_from_name(const char *name)
{
    unsigned i;

    if (name == NULL)
        return NTASI_ISP_CHAN_ROLE_COUNT;

    for (i = 0; i < (unsigned)NTASI_ISP_CHAN_ROLE_COUNT; i++) {
        if (isp_ascii_equal_nocase(name, isp_role_names[i]))
            return (enum ntasi_isp_chan_role)i;
    }

    return NTASI_ISP_CHAN_ROLE_COUNT;
}

/* -- translation --------------------------------------------------------- */

bool ntasi_isp_ipc_translate(uint64_t iova, uint64_t size, uint64_t surface_iova,
                             uint64_t surface_size, uint64_t *offset)
{
    uint64_t end;
    uint64_t surface_end;

    if (offset == NULL)
        return false;
    if (size == 0u || surface_size == 0u)
        return false;

    end = iova + size;
    if (end < iova)
        return false; /* wrapped */

    surface_end = surface_iova + surface_size;
    if (surface_end < surface_iova)
        return false;

    if (iova < surface_iova || end > surface_end)
        return false;

    *offset = iova - surface_iova;
    return true;
}

/* -- channel descriptors -------------------------------------------------- */

uint32_t ntasi_isp_channel_doorbell(uint32_t src)
{
    if (src >= 32u)
        return 0u;
    return 1u << src;
}

uint64_t ntasi_isp_channel_message_offset(const struct ntasi_isp_channel *chan,
                                          uint32_t index)
{
    if (chan == NULL || index >= chan->num)
        return 0u;
    return chan->offset + (uint64_t)index * NTASI_ISP_IPC_MESSAGE_SIZE;
}

uint32_t ntasi_isp_channel_next_cursor(uint32_t cursor, uint32_t num)
{
    if (num == 0u)
        return 0u;
    /*
     * isp-ipc.c:98-105 wraps when cursor >= num - 1, i.e. the last usable slot
     * is num - 1 and the ring holds num entries.  Reproduced exactly; an
     * off-by-one here desynchronises the host and firmware cursors permanently
     * and shows up as a hang, not as an error.
     */
    if (cursor >= num - 1u)
        return 0u;
    return cursor + 1u;
}

int ntasi_isp_chan_desc_parse(const uint8_t *raw, uint64_t surface_iova,
                              uint64_t surface_size,
                              struct ntasi_isp_channel *out)
{
    uint32_t i;
    uint64_t ring_size;
    uint64_t offset;

    if (raw == NULL || out == NULL)
        return NTASI_ISP_IPC_ERR_ARGUMENT;

    for (i = 0; i < NTASI_ISP_CHAN_DESC_NAME_SIZE + 1u; i++)
        out->name[i] = '\0';

    /*
     * The name is a fixed 64-byte field.  The firmware is not obliged to
     * NUL-terminate it, and the reference driver kstrdup()s it directly -- an
     * unterminated field there reads past the descriptor.  Copy at most 64
     * bytes and terminate ourselves.
     */
    for (i = 0; i < NTASI_ISP_CHAN_DESC_NAME_SIZE; i++) {
        char c = (char)raw[NTASI_ISP_CHAN_DESC_NAME_OFFSET + i];

        if (c == '\0')
            break;
        out->name[i] = c;
    }
    out->name[i] = '\0';

    if (out->name[0] == '\0')
        return NTASI_ISP_IPC_ERR_CHAN_NAME;

    out->type = isp_read_le32(raw + NTASI_ISP_CHAN_DESC_TYPE_OFFSET);
    out->src = isp_read_le32(raw + NTASI_ISP_CHAN_DESC_SRC_OFFSET);
    out->num = isp_read_le32(raw + NTASI_ISP_CHAN_DESC_NUM_OFFSET);
    out->iova = isp_read_le64(raw + NTASI_ISP_CHAN_DESC_IOVA_OFFSET);
    out->cursor = 0u;
    out->role = ntasi_isp_chan_role_from_name(out->name);

    if (out->type != NTASI_ISP_IPC_CHAN_TYPE_COMMAND &&
        out->type != NTASI_ISP_IPC_CHAN_TYPE_REPLY &&
        out->type != NTASI_ISP_IPC_CHAN_TYPE_REPORT)
        return NTASI_ISP_IPC_ERR_CHAN_TYPE;

    if (out->src >= 32u)
        return NTASI_ISP_IPC_ERR_CHAN_SRC;
    out->doorbell = ntasi_isp_channel_doorbell(out->src);

    if (out->num == 0u)
        return NTASI_ISP_IPC_ERR_CHAN_DEPTH;
    /*
     * The ring must fit in the IPC surface, which is 0x1c000 bytes, so a depth
     * beyond 0x700 messages cannot be legitimate.  Check the multiplication in
     * 64 bits so a huge `num` cannot wrap into a small size.
     */
    ring_size = (uint64_t)out->num * NTASI_ISP_IPC_MESSAGE_SIZE;
    if (ring_size / NTASI_ISP_IPC_MESSAGE_SIZE != (uint64_t)out->num)
        return NTASI_ISP_IPC_ERR_CHAN_DEPTH;
    out->size = ring_size;

    if (!ntasi_isp_ipc_translate(out->iova, out->size, surface_iova, surface_size,
                                 &offset))
        return NTASI_ISP_IPC_ERR_CHAN_BOUNDS;
    out->offset = offset;

    return NTASI_ISP_IPC_OK;
}

static bool isp_rings_overlap(const struct ntasi_isp_channel *a,
                              const struct ntasi_isp_channel *b)
{
    return a->offset < b->offset + b->size && b->offset < a->offset + a->size;
}

int ntasi_isp_channel_table_parse(const uint8_t *raw, size_t raw_len,
                                  uint32_t count, uint64_t surface_iova,
                                  uint64_t surface_size,
                                  struct ntasi_isp_channel_table *out)
{
    uint32_t i;
    uint32_t j;
    size_t needed;

    if (raw == NULL || out == NULL)
        return NTASI_ISP_IPC_ERR_ARGUMENT;

    out->count = 0u;
    for (i = 0; i < (uint32_t)NTASI_ISP_CHAN_ROLE_COUNT; i++)
        out->role_index[i] = NTASI_ISP_IPC_MAX_CHANNELS;

    if (count == 0u || count > NTASI_ISP_IPC_MAX_CHANNELS)
        return NTASI_ISP_IPC_ERR_COUNT;

    needed = (size_t)count * NTASI_ISP_CHAN_DESC_SIZE;
    if (needed / NTASI_ISP_CHAN_DESC_SIZE != (size_t)count || raw_len < needed)
        return NTASI_ISP_IPC_ERR_TRUNCATED;

    for (i = 0; i < count; i++) {
        int status = ntasi_isp_chan_desc_parse(
            raw + (size_t)i * NTASI_ISP_CHAN_DESC_SIZE, surface_iova,
            surface_size, &out->channels[i]);

        if (status != NTASI_ISP_IPC_OK)
            return status;

        if (out->channels[i].role != NTASI_ISP_CHAN_ROLE_COUNT) {
            uint32_t role = (uint32_t)out->channels[i].role;

            if (out->role_index[role] != NTASI_ISP_IPC_MAX_CHANNELS)
                return NTASI_ISP_IPC_ERR_DUPLICATE;
            out->role_index[role] = i;
        }
    }

    /*
     * Two channels whose rings overlap would corrupt each other's messages in a
     * way that is essentially undebuggable from the host side.  The reference
     * driver does not check this; it costs 21 comparisons for the expected
     * seven channels.
     */
    for (i = 0; i < count; i++)
        for (j = i + 1u; j < count; j++)
            if (isp_rings_overlap(&out->channels[i], &out->channels[j]))
                return NTASI_ISP_IPC_ERR_OVERLAP;

    for (i = 0; i < (uint32_t)NTASI_ISP_CHAN_ROLE_COUNT; i++)
        if (out->role_index[i] == NTASI_ISP_IPC_MAX_CHANNELS)
            return NTASI_ISP_IPC_ERR_MISSING;

    out->count = count;
    return NTASI_ISP_IPC_OK;
}

const struct ntasi_isp_channel *
ntasi_isp_channel_for_role(const struct ntasi_isp_channel_table *table,
                           enum ntasi_isp_chan_role role)
{
    uint32_t index;

    if (table == NULL)
        return NULL;
    if ((unsigned)role >= (unsigned)NTASI_ISP_CHAN_ROLE_COUNT)
        return NULL;

    index = table->role_index[(unsigned)role];
    if (index >= table->count)
        return NULL;

    return &table->channels[index];
}

/* -- messages ------------------------------------------------------------- */

void ntasi_isp_message_decode(const uint8_t *raw, struct ntasi_isp_message *msg)
{
    uint32_t i;

    if (raw == NULL || msg == NULL)
        return;

    for (i = 0; i < NTASI_ISP_IPC_MESSAGE_ARGS; i++)
        msg->arg[i] = isp_read_le64(raw + (size_t)i * 8u);
}

void ntasi_isp_message_encode_tail(uint8_t *raw, const struct ntasi_isp_message *msg)
{
    uint32_t i;

    if (raw == NULL || msg == NULL)
        return;

    for (i = 1u; i < NTASI_ISP_IPC_MESSAGE_ARGS; i++)
        isp_write_le64(raw + (size_t)i * 8u, msg->arg[i]);
}

void ntasi_isp_message_encode_arg0(uint8_t *raw, uint64_t arg0)
{
    if (raw == NULL)
        return;
    isp_write_le64(raw, arg0);
}

bool ntasi_isp_message_rx_done(uint64_t arg0)
{
    uint64_t flags = arg0 & NTASI_ISP_IPC_FLAG_MASK;

    return flags == NTASI_ISP_IPC_FLAG_ACK ||
           flags == NTASI_ISP_IPC_FLAG_TERMINAL_ACK;
}

bool ntasi_isp_message_tx_acked(uint64_t req_arg0, uint64_t rsp_arg0)
{
    return rsp_arg0 == (req_arg0 | NTASI_ISP_IPC_FLAG_ACK);
}

/* -- SHAREDMALLOC --------------------------------------------------------- */

void ntasi_isp_sm_classify(const struct ntasi_isp_message *req,
                           struct ntasi_isp_sm_request *out)
{
    if (out == NULL)
        return;

    out->action = NTASI_ISP_SM_ACTION_REJECT;
    out->size = 0u;
    out->surface_type = 0u;
    out->want_mapping = false;
    out->is_log = false;
    out->is_buffer_return = false;

    if (req == NULL)
        return;

    if (req->arg[0] != 0u) {
        /*
         * A free request.  The reference driver ACKs it and does NOT free:
         * "the fw doesn't request to free all of what it requested" and "the fw
         * continues to access the surface after".  Surfaces are instead linked
         * into a garbage-collection list that runs after firmware shutdown.
         * Honouring the free here is a use-after-free by the coprocessor.
         */
        out->action = NTASI_ISP_SM_ACTION_ACK_ONLY;
        return;
    }

    if (req->arg[1] == 0u || req->arg[1] > NTASI_ISP_SM_MAX_ALLOC)
        return; /* REJECT */

    out->action = NTASI_ISP_SM_ACTION_ALLOCATE;
    out->size = req->arg[1];
    out->surface_type = (uint32_t)(req->arg[2] & 0xffffffffu);
    out->is_log = out->surface_type == NTASI_ISP_SM_SURFACE_TYPE_LOG;
    out->is_buffer_return = out->surface_type == NTASI_ISP_SM_SURFACE_TYPE_MISC &&
                            out->size == NTASI_ISP_SM_BT_SURFACE_SIZE;
    /*
     * Only these two need a CPU mapping.  Everything else is firmware-private
     * and mapping it wastes kernel VA for no reason (isp-ipc.c:244-256).
     */
    out->want_mapping = out->is_log || out->is_buffer_return;
}

void ntasi_isp_sm_reply_allocated_id(struct ntasi_isp_message *rsp, uint64_t iova,
                                     uint32_t surface_id)
{
    uint32_t i;

    if (rsp == NULL)
        return;

    for (i = 0; i < NTASI_ISP_IPC_MESSAGE_ARGS; i++)
        rsp->arg[i] = 0u;

    rsp->arg[0] = iova | NTASI_ISP_IPC_FLAG_ACK;
    rsp->arg[2] = surface_id;
}

void ntasi_isp_sm_reply_allocated(struct ntasi_isp_message *rsp, uint64_t iova)
{
    ntasi_isp_sm_reply_allocated_id(rsp, iova, 0u);
}

void ntasi_isp_sm_reply_ack(struct ntasi_isp_message *rsp, uint64_t req_arg0)
{
    uint32_t i;

    if (rsp == NULL)
        return;

    for (i = 0; i < NTASI_ISP_IPC_MESSAGE_ARGS; i++)
        rsp->arg[i] = 0u;

    rsp->arg[0] = req_arg0 | NTASI_ISP_IPC_FLAG_ACK;
}

void ntasi_isp_tm_reply(struct ntasi_isp_message *rsp)
{
    uint32_t i;

    if (rsp == NULL)
        return;

    for (i = 0; i < NTASI_ISP_IPC_MESSAGE_ARGS; i++)
        rsp->arg[i] = 0u;

    rsp->arg[0] = NTASI_ISP_IPC_FLAG_ACK;
}

/* -- buffer exchange ------------------------------------------------------ */

bool ntasi_isp_buflist_write_header(uint8_t *raw, size_t raw_len,
                                    uint64_t num_buffers)
{
    if (raw == NULL || raw_len < NTASI_ISP_BUFLIST_HEADER_SIZE)
        return false;

    isp_write_le64(raw, NTASI_ISP_BUFLIST_TYPE);
    isp_write_le64(raw + 8u, num_buffers);
    return true;
}

bool ntasi_isp_buflist_read_header(const uint8_t *raw, size_t raw_len,
                                   uint64_t *type, uint64_t *num_buffers)
{
    if (raw == NULL || raw_len < NTASI_ISP_BUFLIST_HEADER_SIZE)
        return false;

    if (type != NULL)
        *type = isp_read_le64(raw);
    if (num_buffers != NULL)
        *num_buffers = isp_read_le64(raw + 8u);
    return true;
}

static bool isp_buflist_entry_span(size_t raw_len, size_t index, size_t *offset)
{
    size_t base;

    if (index > (SIZE_MAX - NTASI_ISP_BUFLIST_HEADER_SIZE) /
                    NTASI_ISP_BUFLIST_ENTRY_SIZE)
        return false;

    base = NTASI_ISP_BUFLIST_HEADER_SIZE +
           index * NTASI_ISP_BUFLIST_ENTRY_SIZE;
    if (base > raw_len || raw_len - base < NTASI_ISP_BUFLIST_ENTRY_SIZE)
        return false;

    *offset = base;
    return true;
}

bool ntasi_isp_buflist_write_entry(uint8_t *raw, size_t raw_len, uint32_t index,
                                   const struct ntasi_isp_buflist_entry *entry)
{
    size_t base;
    uint32_t i;

    if (raw == NULL || entry == NULL)
        return false;
    if (entry->num_planes == 0u || entry->num_planes > NTASI_ISP_BUFLIST_MAX_PLANES)
        return false;
    if (!isp_buflist_entry_span(raw_len, index, &base))
        return false;

    for (i = 0; i < NTASI_ISP_BUFLIST_MAX_PLANES; i++) {
        isp_write_le64(raw + base + (size_t)i * 8u,
                       i < entry->num_planes ? entry->iova[i] : 0u);
        isp_write_le32(raw + base + 0x20u + (size_t)i * 4u,
                       i < entry->num_planes ? entry->flags[i] : 0u);
    }
    isp_write_le32(raw + base + 0x30u, entry->num_planes);
    isp_write_le32(raw + base + 0x34u, entry->pool_type);
    isp_write_le32(raw + base + 0x38u, entry->tag);
    isp_write_le32(raw + base + 0x3cu, 0u);
    return true;
}

bool ntasi_isp_buflist_read_entry(const uint8_t *raw, size_t raw_len,
                                  uint32_t index,
                                  struct ntasi_isp_buflist_entry *entry)
{
    size_t base;
    uint32_t i;

    if (raw == NULL || entry == NULL)
        return false;
    if (!isp_buflist_entry_span(raw_len, index, &base))
        return false;

    for (i = 0; i < NTASI_ISP_BUFLIST_MAX_PLANES; i++) {
        entry->iova[i] = isp_read_le64(raw + base + (size_t)i * 8u);
        entry->flags[i] = isp_read_le32(raw + base + 0x20u + (size_t)i * 4u);
    }
    entry->num_planes = isp_read_le32(raw + base + 0x30u);
    entry->pool_type = isp_read_le32(raw + base + 0x34u);
    entry->tag = isp_read_le32(raw + base + 0x38u);

    return entry->num_planes != 0u &&
           entry->num_planes <= NTASI_ISP_BUFLIST_MAX_PLANES;
}

uint64_t ntasi_isp_buflist_request_length(uint32_t entry_count)
{
    uint64_t written = (uint64_t)NTASI_ISP_BUFLIST_HEADER_SIZE +
                       (uint64_t)entry_count * NTASI_ISP_BUFLIST_ENTRY_SIZE;

    /*
     * The floor is not cosmetic.  The firmware writes an isp_bufexc_stat
     * (0x280 bytes) back into this same buffer; declaring a shorter length lets
     * it write past what the host reserved.
     */
    if (written < NTASI_ISP_BUFEXC_STAT_SIZE)
        return NTASI_ISP_BUFEXC_STAT_SIZE;
    return written;
}

bool ntasi_isp_buflist_return_is_sane(uint64_t declared, uint64_t num_buffers,
                                      uint64_t surface_space)
{
    uint64_t capacity;

    if (declared < NTASI_ISP_BUFLIST_HEADER_SIZE)
        return false;
    if (declared > surface_space)
        return false;

    capacity = (declared - NTASI_ISP_BUFLIST_HEADER_SIZE) /
               NTASI_ISP_BUFLIST_ENTRY_SIZE;
    return num_buffers <= capacity;
}
