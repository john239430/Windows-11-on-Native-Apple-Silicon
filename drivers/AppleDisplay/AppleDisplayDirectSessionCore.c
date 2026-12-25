/* SPDX-License-Identifier: MIT */
#include "AppleDisplayDirectSessionCore.h"
#include "AppleDisplayModeCore.h"
#include "../AppleDart/AppleDartT8110HandoffMmioCore.h"

#include <string.h>

static uint32_t board_stream_sid(const struct asi_dcp_board_config *board,
                                 uint32_t stream)
{
    if (board == NULL)
        board = &asi_dcp_board_j813;
    switch (stream) {
    case ASI_DIRECT_STREAM_DCP:
        return board->sid_dcp;
    case ASI_DIRECT_STREAM_PIODMA:
        return board->sid_piodma;
    case ASI_DIRECT_STREAM_SCANOUT:
        return board->sid_scanout;
    default:
        return 0;
    }
}

static int session_proto_is_v27(const struct asi_direct_session *s)
{
    return s != NULL &&
           (s->proto == ASI_DCP_PROTO_V27_2 || s->proto == ASI_DCP_PROTO_V27_3);
}

static const char *session_swap_tag(const struct asi_direct_session *s,
                                    enum asi_dcp_h17g_method m)
{
    if (s != NULL && s->proto == ASI_DCP_PROTO_V27_3) {
        if (m == ASI_DCP_H17G_SWAP_START)
            return asi_dcp_v27_3_method_tag(ASI_DCP_V27_SWAP_START);
        if (m == ASI_DCP_H17G_SWAP_SUBMIT)
            return asi_dcp_v27_3_method_tag(ASI_DCP_V27_SWAP_SUBMIT);
    }
    if (s != NULL && s->proto == ASI_DCP_PROTO_V27_2) {
        if (m == ASI_DCP_H17G_SWAP_START)
            return asi_dcp_v27_2_method_tag(ASI_DCP_V27_SWAP_START);
        if (m == ASI_DCP_H17G_SWAP_SUBMIT)
            return asi_dcp_v27_2_method_tag(ASI_DCP_V27_SWAP_SUBMIT);
    }
    return asi_dcp_h17g_method_tag(m);
}

static const char *session_done_tag(const struct asi_direct_session *s)
{
    return session_proto_is_v27(s) ? "D594" : "D590";
}

static struct ntasi_rtkit_runtime *rtkit_of(struct asi_direct_session *s)
{
    return &s->rtkit.rtkit;
}

static void fail(struct asi_direct_session *s, int status, int cause)
{
    if (s->status == ASI_DIRECT_SESSION_OK) {
        s->status = status;
        s->cause = cause;
    }
}

static uint64_t now_us(struct asi_direct_session *s)
{
    return s->ops.now_us(s->opaque);
}

static uint64_t session_rtkit_now_us(void *opaque)
{
    struct asi_direct_session *s = opaque;

    return (s != NULL && s->ops.now_us != NULL) ? s->ops.now_us(s->opaque) : 0u;
}

static void enter(struct asi_direct_session *s, uint32_t step)
{
    s->step = step;
    if (step <= ASI_DIRECT_STEP_RUNNING)
        s->step_us[step] = now_us(s) - s->start_us;
}

/* Item 78: one timeline event, after the start only (the start chain is
 * fixed and would flood the ring). */
static void note_event(struct asi_direct_session *s, uint32_t kind,
                       const char tag[4], uint32_t value)
{
    struct asi_direct_event *e;
    uint64_t t;

    if (!s->started)
        return;
    e = &s->timeline[s->events % ASI_DIRECT_TIMELINE];
    t = (now_us(s) - s->start_us) / 10u;
    e->t10us = t > UINT32_MAX ? UINT32_MAX : (uint32_t)t;
    e->kind = (uint8_t)kind;
    memcpy(e->tag, tag != NULL ? tag : "    ", 4);
    e->value = value;
    s->events++;
}

const struct asi_dcp_h17g_window
    asi_direct_dcp_registers[ASI_DCP_H17G_REGISTER_WINDOWS] = {
        {ASI_J813_DISP_0_BASE, ASI_J813_DISP_0_LENGTH},
        {ASI_J813_DISP_1_BASE, ASI_J813_DISP_1_LENGTH},
        {ASI_J813_DISP_2_BASE, ASI_J813_DISP_2_LENGTH},
        {ASI_J813_DISP_3_BASE, ASI_J813_DISP_3_LENGTH},
        {ASI_J813_DISP_4_BASE, ASI_J813_DISP_4_LENGTH},
        {UINT64_C(0x382720000), 0x8}, /* apple,bw-scratch */
        {UINT64_C(0x3827a4000), 0x4}, /* apple,bw-doorbell */
};

/* ---- ASC: reads and the mailbox pass through, CPU writes never do ---- */

static uint32_t asc_cpu_read32(void *opaque, uint32_t offset)
{
    struct asi_direct_session *s = opaque;
    return s->ops.cpu_read32(s->opaque, offset);
}

static void asc_cpu_write32(void *opaque, uint32_t offset, uint32_t value)
{
    struct asi_direct_session *s = opaque;
    if (s->ops.cpu_write32 != NULL) {
        s->ops.cpu_write32(s->opaque, offset, value);
        return;
    }
    s->cpu_writes_refused++;
    s->cpu_write_last_offset = offset;
}

static uint32_t asc_mailbox_read32(void *opaque, uint32_t offset)
{
    struct asi_direct_session *s = opaque;
    return s->ops.mailbox_read32(s->opaque, offset);
}

static uint64_t asc_mailbox_read64(void *opaque, uint32_t offset)
{
    struct asi_direct_session *s = opaque;
    uint64_t value = s->ops.mailbox_read64(s->opaque, offset);

    /* Items 88, 94: ntasi_asc_receive() reads RECV0 (the payload), then
     * RECV1 (the endpoint). Note syslog traffic; change nothing. */
    if (offset == NTASI_ASC_MBOX_I2A_RECV0)
        s->rx_payload = value;
    else if (offset == NTASI_ASC_MBOX_I2A_RECV1 &&
             (uint32_t)value == NTASI_RTKIT_EP_SYSLOG)
        asi_direct_session_note_syslog(s, s->rx_payload);
    return value;
}

static void asc_mailbox_write64(void *opaque, uint32_t offset, uint64_t value)
{
    struct asi_direct_session *s = opaque;
    s->ops.mailbox_write64(s->opaque, offset, value);
}

static void asc_mailbox_read_pair(void *opaque, uint32_t offset, uint64_t *lo,
                                  uint64_t *hi)
{
    struct asi_direct_session *s = opaque;
    uint64_t l = 0, h = 0;

    if (s->ops.mailbox_read_pair != NULL)
        s->ops.mailbox_read_pair(s->opaque, offset, &l, &h);
    if (offset == 0u && (uint32_t)h == NTASI_RTKIT_EP_SYSLOG)
        asi_direct_session_note_syslog(s, l);
    if (lo != NULL)
        *lo = l;
    if (hi != NULL)
        *hi = h;
}

static void asc_mailbox_write_pair(void *opaque, uint32_t offset, uint64_t lo,
                                   uint64_t hi)
{
    struct asi_direct_session *s = opaque;
    if (s->ops.mailbox_write_pair != NULL)
        s->ops.mailbox_write_pair(s->opaque, offset, lo, hi);
}

static void asc_read_barrier(void *opaque)
{
    struct asi_direct_session *s = opaque;
    s->ops.dma_read_barrier(s->opaque);
}

static void asc_write_barrier(void *opaque)
{
    struct asi_direct_session *s = opaque;
    s->ops.dma_write_barrier(s->opaque);
}

static void asc_service(void *opaque)
{
    struct asi_direct_session *s = opaque;
    (void)s->ops.pump(s->opaque);
}

static const struct ntasi_asc_ops asc_ops = {
    .cpu_read32 = asc_cpu_read32,
    .cpu_write32 = asc_cpu_write32,
    .mailbox_read32 = asc_mailbox_read32,
    .mailbox_read64 = asc_mailbox_read64,
    .mailbox_write64 = asc_mailbox_write64,
    .dma_read_barrier = asc_read_barrier,
    .dma_write_barrier = asc_write_barrier,
    .service = asc_service,
    .mailbox_read_pair = asc_mailbox_read_pair,
    .mailbox_write_pair = asc_mailbox_write_pair,
};

/* ---- DART streams ---- */

static int dart_allocate_table(void *opaque, uint64_t **cpu_address,
                               uint64_t *physical_address)
{
    struct asi_direct_stream_context *c = opaque;
    return c->session->ops.allocate_table(c->session->opaque, cpu_address,
                                          physical_address);
}

static void dart_release_table(void *opaque, uint64_t *cpu_address,
                               uint64_t physical_address)
{
    struct asi_direct_stream_context *c = opaque;
    c->session->ops.release_table(c->session->opaque, cpu_address,
                                  physical_address);
}

static void dart_publish_barrier(void *opaque)
{
    struct asi_direct_stream_context *c = opaque;
    c->session->ops.publish_barrier(c->session->opaque);
}

/* Range build, R2-R5, R8: the scanout stream invalidates only the pages
 * map_scanout just changed, by range, and only inside one L1 slot of our
 * arena that no swap has named yet (Linux e50ba38 apple_dart_fw_invalidate
 * never touches a slot the firmware or the pipe is using, :1403-1500).
 * Without a pending range, or outside those bounds, it refuses: the
 * handoff call fails and nothing is flushed. Never the whole stream. */
#define ASI_DIRECT_SLOT_SHIFT 25u /* one L1 slot: 2048 x 16 KiB = 32 MiB */

/* Rulings E, F: record why the owner stops, once; nothing is retried. */
static void dart_stop(struct asi_direct_session *s, uint8_t reason,
                      uint32_t stream, uint32_t command, uint32_t elapsed_us,
                      uint32_t chunk)
{
    if (s->dart_stopped != 0)
        return;
    s->dart_stopped = reason;
    s->stop_stream = stream;
    s->stop_command = command;
    s->stop_elapsed_us = elapsed_us;
    s->stop_chunk = chunk;
    asi_direct_session_dart_snapshot(s, &s->dart_stop,
                                   reason == ASI_DIRECT_STOP_TIMEOUT ? 8u : 9u,
                                   chunk);
}

/* Ruling F, narrowed after boot 149: the fault state against the owner-start
 * baseline. Both DARTs' exception bitmaps, BLOCK_ERROR and DIAG_LOCK always;
 * a stream's STATUS and ADDR_LO/HI only while its bit is set in its DART's
 * bitmap in either snapshot (Linux reads a stream's record only for a set
 * bit, apple-dart.c e50ba38:3819-3841). STATUS bit 12 of sid 0, the stream
 * the owner maps, stays always compared: its meaning is not established.
 * Reads only; nothing is written or cleared, and the baseline is unchanged. */
#define ASI_DIRECT_DART_STATUS_BIT12 UINT32_C(0x1000)
static int dart_moved(const struct asi_dcp_board_config *board,
                      const struct asi_direct_dart_snapshot *b,
                      const struct asi_direct_dart_snapshot *n)
{
    const uint32_t sid0 = UINT32_C(1) << board->sid_scanout;
    const uint32_t sid23 = UINT32_C(1) << board->sid_dcp;
    const int sid0_pending = ((b->disp0_bitmap | n->disp0_bitmap) & sid0) != 0;
    const int sid23_pending = ((b->dcp_bitmap | n->dcp_bitmap) & sid23) != 0;

    return n->status != 0 || b->status != 0 ||
           n->disp0_bitmap != b->disp0_bitmap ||
           n->disp0_block != b->disp0_block ||
           n->disp0_diag != b->disp0_diag || n->dcp_bitmap != b->dcp_bitmap ||
           n->dcp_block != b->dcp_block || n->dcp_diag != b->dcp_diag ||
           ((n->sid0_status ^ b->sid0_status) &
            ASI_DIRECT_DART_STATUS_BIT12) != 0 ||
           (sid0_pending &&
            (n->sid0_status != b->sid0_status || n->sid0_lo != b->sid0_lo ||
             n->sid0_hi != b->sid0_hi)) ||
           (sid23_pending &&
            (n->sid23_status != b->sid23_status ||
             n->sid23_lo != b->sid23_lo || n->sid23_hi != b->sid23_hi));
}
static int call_invalidate(struct asi_direct_session *s, uint32_t stream,
                           uint32_t sid)
{
    if (s->ops.invalidate_stream != NULL)
        return s->ops.invalidate_stream(s->opaque, stream, sid);
    return s->ops.invalidate(s->opaque, sid);
}

static int scanout_invalidate(struct asi_direct_stream_context *c)
{
    struct asi_direct_session *s = c->session;
    uint64_t first = c->range_first, last = c->range_last, slot, t0;
    uint32_t command;
    int status;

    if (s->dart_stopped != 0)
        return -1; /* E: nothing after a stop */
    if (!c->range_pending || first > last || first < s->board->arena_base ||
        last >= s->board->arena_base + s->board->arena_length ||
        ((first - s->board->arena_base) >> ASI_DIRECT_SLOT_SHIFT) !=
            ((last - s->board->arena_base) >> ASI_DIRECT_SLOT_SHIFT)) {
        s->range_refused++;
        return -1;
    }
    c->range_pending = 0;
    slot = (first - s->board->arena_base) >> ASI_DIRECT_SLOT_SHIFT;
    if ((s->live_slots & (UINT32_C(1) << slot)) != 0) {
        s->range_refused++;
        return -1; /* R4: the pipe may be scanning it */
    }
    if (c->range_dark != 0) {
        /* The DART has no power: only its tables in RAM can change. */
        s->dark_slots |= UINT32_C(1) << slot;
        s->dark_unmaps++;
        return 0;
    }
    t0 = s->ops.now_us(s->opaque);
    if (!s->board->require_range_inv) {
        /* Older DART (< v2.2, e.g. T6031, or T8020 on T8103): issue whole-SID
         * flush for the scanout stream while keeping the same live-slot and
         * fault-baseline guards. */
        command = s->board->dart_t8020
                      ? NTASI_DART_T8020_HANDOFF_TLB_INVALIDATE
                      : (0x100u | c->sid);
        s->whole_sid0++;
        status = call_invalidate(s, c->stream, c->sid);
    } else {
        command = 0xe100u | c->sid; /* FLUSH_SID|V2|RANGE|STT */
        status = s->ops.invalidate_range(s->opaque, c->sid, first, last);
        s->range_invalidates++;
        s->range_last_start = (uint32_t)((first >> 14) << 2);
        s->range_last_end = (uint32_t)((last >> 14) << 2);
    }
    if (status == ASI_DIRECT_INVALIDATE_TIMEOUT) {
        /* E: stop: no retry, no whole-stream fallback, no unlock. */
        dart_stop(s, ASI_DIRECT_STOP_TIMEOUT, c->sid, command,
                  (uint32_t)(s->ops.now_us(s->opaque) - t0),
                  s->board->require_range_inv ? s->range_invalidates
                                              : s->whole_sid0);
        return -1;
    }
    if (status == 0 && s->dart_baseline.taken != 0) {
        /* F: after every chunk, the DART record against the baseline. */
        struct asi_direct_dart_snapshot now;

        memset(&now, 0, sizeof(now));
        asi_direct_session_dart_snapshot(
            s, &now, 1u,
            s->board->require_range_inv ? s->range_invalidates : s->whole_sid0);
        if (dart_moved(s->board, &s->dart_baseline, &now)) {
            dart_stop(s, ASI_DIRECT_STOP_MOVED, c->sid, command, 0,
                      s->board->require_range_inv ? s->range_invalidates
                                                  : s->whole_sid0);
            return -1;
        }
    }
    return status;
}

/* The invalidates the scanout stream owes from unmaps done while the display
 * domains were off. The DART has power again, its streams are still disabled
 * and the firmware has not started, so nothing can have used an old entry. A
 * slot stays owed until its command completed: the caller fails the resume and
 * the next one turns the domains off and on again before it retries, so a
 * timeout here is no dart_stop. */
static int scanout_flush_dark(struct asi_direct_session *s)
{
    const uint32_t sid = s->streams[ASI_DIRECT_STREAM_SCANOUT].sid;

    for (uint32_t slot = 0; s->dark_slots != 0 && slot < 32u; slot++) {
        const uint32_t bit = UINT32_C(1) << slot;
        const uint64_t first = s->board->arena_base +
                               ((uint64_t)slot << ASI_DIRECT_SLOT_SHIFT);
        const uint64_t last =
            first + (UINT64_C(1) << ASI_DIRECT_SLOT_SHIFT) - 1u;
        int status;

        if ((s->dark_slots & bit) == 0)
            continue;
        if (s->board->require_range_inv) {
            status = s->ops.invalidate_range(s->opaque, sid, first, last);
            s->range_invalidates++;
        } else {
            status = call_invalidate(s, ASI_DIRECT_STREAM_SCANOUT, sid);
            s->whole_sid0++;
        }
        if (status != 0)
            return status;
        s->dark_flushes++;
        /* Without the range form one command covered every slot. */
        s->dark_slots &= s->board->require_range_inv ? ~bit : 0u;
    }
    return 0;
}

static int dart_invalidate(void *opaque)
{
    struct asi_direct_stream_context *c = opaque;

    struct asi_direct_session *s = c->session;
    uint64_t t0;
    int status;

    if (c->stream == ASI_DIRECT_STREAM_SCANOUT)
        return scanout_invalidate(c);
    if (s->dart_stopped != 0)
        return -1;
    t0 = s->ops.now_us(s->opaque);
    status = call_invalidate(s, c->stream, c->sid);
    if (status == ASI_DIRECT_INVALIDATE_TIMEOUT) {
        uint32_t command = s->board->dart_t8020
                               ? NTASI_DART_T8020_HANDOFF_TLB_INVALIDATE
                               : (0x100u | c->sid);
        dart_stop(s, ASI_DIRECT_STOP_TIMEOUT, c->sid, command,
                  (uint32_t)(s->ops.now_us(s->opaque) - t0), 0);
        return -1;
    }
    return status;
}

static const struct ntasi_dart_handoff_ops dart_ops = {
    .allocate_table = dart_allocate_table,
    .release_table = dart_release_table,
    .publish_barrier = dart_publish_barrier,
    .invalidate = dart_invalidate,
};

void asi_direct_session_dart_snapshot(struct asi_direct_session *session,
                                    struct asi_direct_dart_snapshot *snap,
                                    uint32_t kind, uint32_t batch)
{
    uint32_t taken;

    if (session == NULL || snap == NULL)
        return;
    taken = snap->taken + 1u;
    memset(snap, 0, sizeof(*snap));
    snap->taken = taken;
    snap->kind = kind;
    snap->batch = batch;
    snap->t10us = (uint32_t)((session->ops.now_us(session->opaque) -
                              session->start_us) / 10u);
    if (session->s2r_state == ASI_DIRECT_S2R_DOMAINS_OFF ||
        session->s2r_state == ASI_DIRECT_S2R_FAULTED) {
        snap->status = ASI_DIRECT_SESSION_ERR_STATE;
        return;
    }
    snap->status = session->ops.dart_errors != NULL
                       ? session->ops.dart_errors(session->opaque, snap)
                       : ASI_DIRECT_SESSION_ERR_STATE;
}

/* Range build, inventory: the DCP-driven unmaps on streams 23 and 16 stay
 * whole-stream; count each one. */
static int unmap_counted(struct asi_direct_session *s, uint32_t stream,
                         uint64_t iova, uint64_t length)
{
    uint32_t k = s->unmap_seq % ASI_DIRECT_UNMAP_LOG;
    uint32_t phase = s->dart_d590.taken != 0 ? 3u
                     : s->map_batches < 2u   ? s->map_batches
                                             : 2u;

    s->runtime_unmaps[stream]++;
    /* Ruling C: which stream, where in the order of events. */
    s->unmap_log[k].stream = (uint8_t)stream;
    s->unmap_log[k].phase =
        (uint16_t)(phase | (s->burst_batch_now & 0xffu) << 8);
    s->unmap_log[k].seq = ++s->unmap_seq;
    return ntasi_dart_handoff_unmap(&s->dart[stream], iova, length);
}

/* ---- Pages for the RTKit and AFK transports ---- */

static int take_pages(struct asi_direct_session *s, size_t size,
                      struct asi_direct_pages *pages)
{
    memset(pages, 0, sizeof(*pages));
    if (size == 0 || size % ASI_DIRECT_SESSION_PAGE_SIZE != 0 ||
        s->ops.allocate_pages(s->opaque, size, pages) != 0)
        return -1;
    if (pages->cpu_address == NULL || pages->physical_pages == NULL ||
        pages->size < size ||
        pages->page_count != size / ASI_DIRECT_SESSION_PAGE_SIZE) {
        s->ops.release_pages(s->opaque, pages);
        memset(pages, 0, sizeof(*pages));
        return -1;
    }
    return 0;
}

static int rtkit_allocate_pages(void *opaque, uint8_t endpoint, size_t size,
                                size_t alignment,
                                struct asi_dcp_rtkit_page_allocation *out)
{
    struct asi_direct_session *s = opaque;
    struct asi_direct_pages pages;

    (void)endpoint;
    if (alignment > ASI_DIRECT_SESSION_PAGE_SIZE || take_pages(s, size, &pages))
        return -1;
    out->cpu_address = pages.cpu_address;
    out->size = pages.size;
    out->physical_pages = pages.physical_pages;
    out->page_count = pages.page_count;
    out->cookie = pages.cookie;
    return 0;
}

static void rtkit_release_pages(void *opaque, uint8_t endpoint,
                                struct asi_dcp_rtkit_page_allocation *in)
{
    struct asi_direct_session *s = opaque;
    struct asi_direct_pages pages = {in->cpu_address, in->size,
                                   in->physical_pages, in->page_count,
                                   in->cookie};
    (void)endpoint;
    s->ops.release_pages(s->opaque, &pages);
}

static void rtkit_crashed(void *opaque,
                          const struct ntasi_rtkit_shared_buffer *crashlog)
{
    struct asi_direct_session *s = opaque;

    s->crashed = 1;
    if (s->ops.crashed != NULL)
        s->ops.crashed(s->opaque, crashlog);
}

static const struct asi_dcp_rtkit_transport_ops rtkit_ops = {
    .allocate_pages = rtkit_allocate_pages,
    .release_pages = rtkit_release_pages,
    .crashed = rtkit_crashed,
};

static int afk_allocate_pages(void *opaque, size_t size, size_t alignment,
                              struct asi_dcp_afk_page_allocation *out)
{
    struct asi_direct_session *s = opaque;
    struct asi_direct_pages pages;

    if (alignment > ASI_DIRECT_SESSION_PAGE_SIZE || take_pages(s, size, &pages))
        return -1;
    out->cpu_address = pages.cpu_address;
    out->size = pages.size;
    out->physical_pages = pages.physical_pages;
    out->page_count = pages.page_count;
    out->cookie = pages.cookie;
    return 0;
}

static void afk_release_pages(void *opaque,
                              struct asi_dcp_afk_page_allocation *in)
{
    struct asi_direct_session *s = opaque;
    struct asi_direct_pages pages = {in->cpu_address, in->size,
                                   in->physical_pages, in->page_count,
                                   in->cookie};
    s->ops.release_pages(s->opaque, &pages);
}

static int afk_send(void *opaque, uint8_t endpoint, uint64_t payload)
{
    struct asi_direct_session *s = opaque;
    return ntasi_rtkit_runtime_send_application(rtkit_of(s), endpoint,
                                                payload) ==
                   NTASI_RTKIT_RUNTIME_OK
               ? 0
               : -1;
}

static void afk_read_barrier(void *opaque)
{
    struct asi_direct_session *s = opaque;
    s->ops.dma_read_barrier(s->opaque);
}

static void afk_write_barrier(void *opaque)
{
    struct asi_direct_session *s = opaque;
    s->ops.dma_write_barrier(s->opaque);
}

static const struct asi_dcp_afk_transport_ops afk_ops = {
    .allocate_pages = afk_allocate_pages,
    .release_pages = afk_release_pages,
    .send = afk_send,
    .read_barrier = afk_read_barrier,
    .write_barrier = afk_write_barrier,
};

/* ---- System endpoint 0x20: rings only, nothing sent on them ---- */

static void sample(uint32_t value, uint32_t *reports, uint32_t *min,
                   uint32_t *last)
{
    if (reports != NULL) {
        if (min != NULL && (*reports == 0 || value < *min))
            *min = value;
        (*reports)++;
    }
    if (last != NULL)
        *last = value;
}


static void afk_error(struct asi_direct_session *s, int status, uint64_t payload)
{
    if (s->afk_errors++ == 0) {
        s->afk_first_error = status;
        s->afk_first_error_payload = payload;
    }
}

/* Linux afk_recv() loop: copy nothing, consume every entry so the firmware
 * never finds its ring full. EPIC announces and powerlog reports are not
 * acted on here; the channel and type of the last one are kept. */
static void afk_drain(struct asi_direct_session *s)
{
    uint32_t n;

    for (n = 0; n < ASI_DIRECT_SESSION_AFK_DRAIN_LIMIT; n++) {
        struct ntasi_afk_runtime_entry entry;
        int status = asi_dcp_afk_transport_rx_peek(&s->afk, &entry);

        if (status == NTASI_AFK_RUNTIME_OK)
            return;
        if (status != NTASI_AFK_RUNTIME_DATA_READY) {
            afk_error(s, status, 0);
            return;
        }
        /* Item 88: where it sat (rx_peek keeps it inside the ring). */
        asi_direct_session_note_rx(
            s,
            (uint32_t)(entry.payload - s->afk.afk.rx.data) - NTASI_AFK_QE_SIZE,
            entry.size, entry.channel, entry.type);
        s->afk_last_channel = entry.channel;
        s->afk_last_type = entry.type;
        {
            struct asi_dcp_h17g_system_msg msg;

            if (asi_dcp_h17g_system_parse(entry.type, entry.payload,
                                          entry.size, &msg) !=
                ASI_DCP_H17G_SYSTEM_OK) {
                s->sys_parse_errors++;
            } else if (msg.kind == ASI_DCP_H17G_SYSTEM_ANNOUNCE) {
                s->sys_announces++;
                if (strcmp(msg.name, "powerlog-service") == 0)
                    s->powerlog_channel = msg.channel;
            } else if (msg.kind == ASI_DCP_H17G_SYSTEM_MNITS) {
                s->mnits_reports++;
                s->last_millinits = msg.millinits;
                s->last_idac = msg.idac;
                s->last_mnits_timestamp = msg.timestamp;
                if (s->window != NULL)
                    sample(msg.millinits, s->window->mnits_reports,
                           s->window->mnits_min, s->window->mnits_last);
            }
        }
        status = asi_dcp_afk_transport_rx_ack(&s->afk);
        if (status != NTASI_AFK_RUNTIME_OK) {
            afk_error(s, status, 0);
            return;
        }
    }
}

static void afk_message(struct asi_direct_session *s, uint64_t payload)
{
    uint8_t type = ntasi_afk_rbep_type(payload);
    int status;

    s->afk_messages++;
    /* Linux ignores RBEP_INIT_ACK and serves GETBUF in any state (afk.c);
     * the shared runtime insists on the ack first. Accept a GETBUF that
     * arrives without it, and count that it did. */
    if (type == NTASI_AFK_RBEP_GETBUF &&
        s->afk.afk.state == NTASI_AFK_STATE_INIT_SENT) {
        s->afk.afk.state = NTASI_AFK_STATE_INIT_ACKED;
        s->afk_init_ack_missing++;
    }
    status = asi_dcp_afk_transport_handle(&s->afk, payload);
    if (status == NTASI_AFK_RUNTIME_DATA_READY) {
        afk_drain(s);
    } else if (status < 0) {
        afk_error(s, status, payload);
    }
    if (s->afk.afk.state == NTASI_AFK_STATE_STARTED && !s->afk_started) {
        s->afk_started = 1;
        s->afk_stride_blocks = s->afk.afk.rx.stride_blocks;
    }
}

static int owed_reply(struct asi_direct_session *s, uint64_t payload);

/* Every application message not consumed by a dcpep wait lands here. */
static void route_application(struct asi_direct_session *s,
                              const struct ntasi_asc_message *message)
{
    switch (message->endpoint) {
    case ASI_DIRECT_EP_SYSTEM:
        afk_message(s, message->payload);
        break;
    case ASI_DIRECT_EP_REMOTE_ALLOC:
        /* Never answered (Linux drops it: dcp_fail_stop is true on H17P). */
        s->remote_alloc_messages++;
        break;
    case ASI_DIRECT_EP_IOMFB:
        if (s->dcpep.initialized != 0) {
            if (s->owed.active && owed_reply(s, message->payload))
                break; /* item 73: the abandoned call's late reply */
            (void)asi_dcp_dcpep_runtime_dispatch(&s->dcpep, message->payload);
        } else
            s->iomfb_messages_outside_wait++;
        break;
    default:
        s->foreign_messages++;
        break;
    }
}

/* Item 72: a crashlog message after RTKit came up, on a firmware that did
 * not announce one at boot, is the DCP's crash. Marks the session and the
 * RTKit runtime crashed (so every later poll and call fails at once instead
 * of waiting out a deadline) and reports it once. Returns 1 when crashed. */
static int crash_seen(struct asi_direct_session *s)
{
    struct ntasi_rtkit_runtime *rt = rtkit_of(s);

    if (s->crashed)
        return 1;
    if (rt->crashed) {
        s->crashed = 1; /* the runtime's own second-request rule */
    } else if (s->serviceable && !s->crashlog_at_boot &&
               (rt->inherited_buffers &
                (UINT32_C(1) << NTASI_RTKIT_EP_CRASHLOG)) != 0) {
        rt->crashed = true;
        s->crashed = 1;
        /* D1: the DARTs as the crash left them (reads only). */
        asi_direct_session_dart_snapshot(s, &s->dart_crash, 4u, s->map_batches);
        if (s->ops.crashed != NULL)
            s->ops.crashed(s->opaque, &rt->crashlog);
    } else {
        return 0;
    }
    s->crash_us = now_us(s) - s->start_us;
    if (s->crash_us == 0)
        s->crash_us = 1;
    note_event(s, ASI_DIRECT_EV_CRASH, "CRSH", (uint32_t)rt->last_rx_payload);
    return 1;
}

/* Item 73: the late reply of the call abandoned at its deadline. Only a CMD
 * ACK while nothing else is outstanding qualifies: the owed packet is then
 * the only one on the channel, so the ACK can be no one else's. Its reply
 * region is still ours (nothing was sent since), so it is read as the
 * synchronous wait would have read it. */
static int owed_reply(struct asi_direct_session *s, uint64_t payload)
{
    enum asi_dcpep_rx_route route;
    uint32_t out_off, length;
    uint16_t offset;
    uint8_t ctx;
    bool ack;
    uint64_t late;

    if (asi_dcpep_msg_type(payload) != ASI_DCPEP_TYPE_MSG ||
        asi_dcpep_msg_parse(payload, &ctx, &ack, &offset, &length) !=
            ASI_DCPEP_OK ||
        !ack || asi_dcpep_rx_classify(ctx, true, &route) != ASI_DCPEP_OK ||
        route != ASI_DCPEP_RX_ACK_CMD || offset != 0 || length != 0 ||
        s->dcpep.call_pending != 0 ||
        asi_dcp_dcpep_runtime_outstanding(&s->dcpep) != 0)
        return 0;
    out_off = asi_dcpep_call_out_off(ASI_DCPEP_CH_CMD_BASE + s->owed.offset,
                                     s->owed.in_len);
    if ((uint64_t)out_off + s->owed.out_len > s->dcpep.shmem_size)
        return 0;
    memcpy(s->owed.reply, s->dcpep.shmem + out_off, s->owed.out_len);
    s->owed.active = 0;
    s->dcpep.channel_dirty = 0;
    s->late_replies++;
    late = now_us(s) - s->owed.since_us;
    if (late > s->max_late_us)
        s->max_late_us = late;
    note_event(s, ASI_DIRECT_EV_LATE,
               session_swap_tag(s, (enum asi_dcp_h17g_method)s->owed.method),
               (uint32_t)(late / 1000u));
    if (s->owed.draining) {
        s->owed.matched = 1; /* swap_call hands it to its caller */
        return 1;
    }
    /* The caller already failed. Keep the firmware's swap state machine
     * whole: a started swap is submitted by the next swap; an accepted
     * submit changed the panel behind the owner's back. */
    if (s->owed.method == ASI_DCP_H17G_SWAP_START) {
        uint32_t id = 0, ret = 1;

        if ((session_proto_is_v27(s)
                 ? asi_dcp_v27_start_reply(s->owed.reply, s->owed.out_len, &id,
                                           &ret) == ASI_DCP_V27_OK
                 : asi_dcp_h17g_start_reply(s->owed.reply, s->owed.out_len, &id,
                                            &ret) == ASI_DCP_H17G_OK) &&
            ret == 0 && id != 0)
            s->open_swap_id = id;
    } else if (s->owed.method == ASI_DCP_H17G_SWAP_SUBMIT) {
        if (session_proto_is_v27(s)) {
            struct asi_dcp_v27_submit_reply v27_reply;

            if (asi_dcp_v27_submit_reply_parse(s->owed.reply, s->owed.out_len,
                                               &v27_reply) == ASI_DCP_V27_OK &&
                v27_reply.firmware_status == 0)
                s->late_submits_accepted++;
        } else {
            struct asi_dcp_h17g_submit_reply reply;

            if (asi_dcp_h17g_submit_reply_parse(s->owed.reply, s->owed.out_len,
                                                &reply) == ASI_DCP_H17G_OK &&
                reply.firmware_status == 0)
                s->late_submits_accepted++;
        }
    }
    return 1;
}

/* ---- dcpep runtime ---- */

static int dcpep_pump(void *opaque)
{
    struct asi_direct_session *s = opaque;

    /* Item 72: a crash ends the call wait now; it is not an abandoned call
     * and leaves the channel clean. */
    if (crash_seen(s))
        return 1;
    return s->ops.pump(s->opaque);
}

static int dcpep_other_application(void *opaque,
                                   const struct ntasi_asc_message *message)
{
    route_application(opaque, message);
    return 0;
}

static int dcpep_callback(void *opaque, const char tag[4],
                          const uint8_t *input, uint32_t input_len,
                          uint8_t *output, uint32_t output_len)
{
    struct asi_direct_session *s = opaque;
    uint32_t before = s->client.nits_reports;
    int status = asi_dcp_h17g_client_callback(&s->client, tag, input,
                                              input_len, output, output_len);

    if (s->window != NULL && s->client.nits_reports != before)
        sample(s->client.reported_nits, s->window->d300_reports,
               s->window->d300_min, s->window->d300_last);
    note_event(s, ASI_DIRECT_EV_CALLBACK, tag, s->client.last_swap_id);
    if (s->started && status == ASI_DCP_H17G_CLIENT_OK &&
        memcmp(tag, session_done_tag(s), 4) == 0) {
        struct asi_direct_frame_done *d =
            &s->frame_done[s->frame_done_count % ASI_DIRECT_FRAME_DONE_RING];
        uint64_t t = (now_us(s) - s->start_us) / 10u;

        d->t10us = t > UINT32_MAX ? UINT32_MAX : (uint32_t)t;
        d->swap_id = s->client.last_swap_id;
        d->source = s->dispatch_source;
        s->frame_done_count++;
    }
    return status == ASI_DCP_H17G_CLIENT_OK ? 0 : 1;
}

static uint64_t dcpep_now_us(void *opaque)
{
    return now_us(opaque);
}

static const struct asi_dcp_dcpep_runtime_ops dcpep_ops = {
    .pump = dcpep_pump,
    .other_application = dcpep_other_application,
    .callback = dcpep_callback,
    .now_us = dcpep_now_us,
};

/* ---- H17G client: calls and the buffers the firmware asks for ---- */

static int client_call(void *opaque, const char wire_tag[4],
                       const void *input, uint32_t in_len, uint32_t out_len,
                       uint8_t *output)
{
    struct asi_direct_session *s = opaque;
    int rc = asi_dcp_dcpep_runtime_call(&s->dcpep, wire_tag, input, in_len,
                                        out_len, output, out_len);
    s->s2r_last_call_idx++;
    s->s2r_last_dcpep_status = rc;
    return rc == ASI_DCP_DCPEP_RUNTIME_OK ? 0 : -1;
}

static int client_call_oob(void *opaque, const char wire_tag[4],
                           const void *input, uint32_t in_len, uint32_t out_len,
                           uint8_t *output)
{
    struct asi_direct_session *s = opaque;
    int rc = asi_dcp_dcpep_runtime_call_oob(&s->dcpep, wire_tag, input, in_len,
                                            out_len, output, out_len);
    s->s2r_last_call_idx++;
    s->s2r_last_dcpep_status = rc;
    return rc == ASI_DCP_DCPEP_RUNTIME_OK ? 0 : -1;
}

static struct asi_direct_session_buffer *buffer_slot(struct asi_direct_session *s)
{
    for (uint32_t i = 0; i < ASI_DIRECT_SESSION_MAX_BUFFERS; i++) {
        if (!s->buffers[i].used)
            return &s->buffers[i];
    }
    return NULL;
}

static int buffer_failed(struct asi_direct_session *s, int status)
{
    s->buffer_failures++;
    s->last_buffer_failure = status;
    return -1;
}

/* D451: zeroed pages at a DVA that is free in the DCP stream and in the
 * PIODMA stream, mapped in the DCP stream now (D201 adds PIODMA). The
 * physical address in the reply stays 0, as in Linux. */
static int client_alloc_buffer(void *opaque, uint64_t size, uint64_t *paddr,
                               uint64_t *dva, void **cookie)
{
    struct asi_direct_session *s = opaque;
    struct asi_direct_session_buffer *b = buffer_slot(s);
    uint64_t iova;
    int status;

    if (b == NULL || size == 0 || size % ASI_DIRECT_SESSION_PAGE_SIZE != 0 ||
        size > s->board->arena_length)
        return buffer_failed(s, ASI_DIRECT_SESSION_ERR_ARGUMENT);
    memset(b, 0, sizeof(*b));
    if (take_pages(s, (size_t)size, &b->pages) != 0)
        return buffer_failed(s, ASI_DIRECT_SESSION_ERR_SHMEM);
    status = ntasi_dart_handoff_find_common_range(
        &s->dart[ASI_DIRECT_STREAM_DCP], &s->dart[ASI_DIRECT_STREAM_PIODMA],
        b->pages.page_count, &iova);
    if (status == NTASI_DART_HANDOFF_OK)
        status = ntasi_dart_handoff_map_pages_at(
            &s->dart[ASI_DIRECT_STREAM_DCP], iova, b->pages.physical_pages,
            b->pages.page_count);
    if (status != NTASI_DART_HANDOFF_OK) {
        if (status == NTASI_DART_HANDOFF_ERR_INVALIDATE) {
            /* The leaves were written: the pages stay owned. */
            b->used = 1;
            b->release_pending = 1;
            b->iova = iova;
            b->length = size;
        } else {
            s->ops.release_pages(s->opaque, &b->pages);
            memset(b, 0, sizeof(*b));
        }
        return buffer_failed(s, status);
    }
    b->used = 1;
    b->iova = iova;
    b->length = size;
    s->buffers_mapped++;
    *paddr = 0;
    *dva = iova;
    *cookie = b;
    return 0;
}

/* D452: one of our register windows (the client checked) mapped in the DCP
 * stream; the DVA keeps the offset inside the first 16-KiB page. */
static int client_map_physical(void *opaque, uint64_t paddr, uint64_t size,
                               uint64_t *dva, void **cookie)
{
    struct asi_direct_session *s = opaque;
    struct asi_direct_session_buffer *b = buffer_slot(s);
    const uint64_t mask = ASI_DIRECT_SESSION_PAGE_SIZE - 1u;
    uint64_t base, end, iova, mapped = 0;
    size_t pages;
    int status;

    if (b == NULL || size == 0 || size > UINT64_MAX - mask ||
        paddr > UINT64_MAX - size - mask)
        return buffer_failed(s, ASI_DIRECT_SESSION_ERR_ARGUMENT);
    base = paddr & ~mask;
    end = (paddr + size + mask) & ~mask;
    if (end - base > s->board->arena_length)
        return buffer_failed(s, ASI_DIRECT_SESSION_ERR_ARGUMENT);
    pages = (size_t)((end - base) / ASI_DIRECT_SESSION_PAGE_SIZE);
    status = ntasi_dart_handoff_find_common_range(
        &s->dart[ASI_DIRECT_STREAM_DCP], &s->dart[ASI_DIRECT_STREAM_DCP], pages,
        &iova);
    while (status == NTASI_DART_HANDOFF_OK && mapped < end - base) {
        uint64_t chunk[64];
        size_t n = 0;

        while (n < 64u && mapped + (uint64_t)n * ASI_DIRECT_SESSION_PAGE_SIZE <
                              end - base) {
            chunk[n] = base + mapped + (uint64_t)n * ASI_DIRECT_SESSION_PAGE_SIZE;
            n++;
        }
        status = ntasi_dart_handoff_map_pages_at(
            &s->dart[ASI_DIRECT_STREAM_DCP], iova + mapped, chunk, n);
        if (status == NTASI_DART_HANDOFF_OK ||
            status == NTASI_DART_HANDOFF_ERR_INVALIDATE)
            mapped += (uint64_t)n * ASI_DIRECT_SESSION_PAGE_SIZE;
    }
    memset(b, 0, sizeof(*b));
    if (status != NTASI_DART_HANDOFF_OK) {
        if (mapped != 0 &&
            unmap_counted(s, ASI_DIRECT_STREAM_DCP, iova,
                                     mapped) != NTASI_DART_HANDOFF_OK) {
            b->used = 1;
            b->physical = 1;
            b->release_pending = 1;
            b->iova = iova;
            b->length = mapped;
        }
        return buffer_failed(s, status);
    }
    b->used = 1;
    b->physical = 1;
    b->iova = iova;
    b->length = end - base;
    s->buffers_mapped++;
    *dva = iova + (paddr - base);
    *cookie = b;
    return 0;
}

/* D454: the firmware is done with the buffer. */
static void client_release(void *opaque, void *cookie)
{
    struct asi_direct_session *s = opaque;
    struct asi_direct_session_buffer *b = cookie;

    if (b == NULL || !b->used || b->release_pending)
        return;
    if (b->piodma_mapped) {
        if (unmap_counted(s, ASI_DIRECT_STREAM_PIODMA,
                                     b->iova, b->length) !=
            NTASI_DART_HANDOFF_OK) {
            b->release_pending = 1;
            return;
        }
        b->piodma_mapped = 0;
    }
    if (unmap_counted(s, ASI_DIRECT_STREAM_DCP, b->iova,
                                 b->length) != NTASI_DART_HANDOFF_OK) {
        b->release_pending = 1;
        return;
    }
    if (!b->physical)
        s->ops.release_pages(s->opaque, &b->pages);
    memset(b, 0, sizeof(*b));
}

/* D201: the same pages at the same DVA in the PIODMA stream. */
static int client_map_piodma(void *opaque, void *cookie, uint64_t dva)
{
    struct asi_direct_session *s = opaque;
    struct asi_direct_session_buffer *b = cookie;
    int status;

    if (b == NULL || !b->used || b->physical || b->release_pending ||
        dva != b->iova)
        return buffer_failed(s, ASI_DIRECT_SESSION_ERR_ARGUMENT);
    if (b->piodma_mapped)
        return 0;
    status = ntasi_dart_handoff_map_pages_at(
        &s->dart[ASI_DIRECT_STREAM_PIODMA], b->iova, b->pages.physical_pages,
        b->pages.page_count);
    if (status == NTASI_DART_HANDOFF_ERR_INVALIDATE) {
        b->piodma_mapped = 1;
        b->release_pending = 1;
    }
    if (status != NTASI_DART_HANDOFF_OK)
        return buffer_failed(s, status);
    b->piodma_mapped = 1;
    return 0;
}

/* D202. */
static void client_unmap_piodma(void *opaque, void *cookie)
{
    struct asi_direct_session *s = opaque;
    struct asi_direct_session_buffer *b = cookie;

    if (b == NULL || !b->used || !b->piodma_mapped || b->release_pending)
        return;
    if (unmap_counted(s, ASI_DIRECT_STREAM_PIODMA, b->iova,
                                 b->length) != NTASI_DART_HANDOFF_OK) {
        b->release_pending = 1;
        return;
    }
    b->piodma_mapped = 0;
}

static uint64_t client_wall_clock_ms(void *opaque)
{
    struct asi_direct_session *s = opaque;
    return s->ops.wall_clock_ms(s->opaque);
}

static int client_prop_alloc(void *opaque, size_t size, void **buffer)
{
    struct asi_direct_session *s = opaque;
    return s->ops.prop_alloc(s->opaque, size, buffer);
}

static void client_prop_free(void *opaque, void *buffer)
{
    struct asi_direct_session *s = opaque;
    s->ops.prop_free(s->opaque, buffer);
}

static void client_swap_event(void *opaque, uint32_t id, int completed)
{
    struct asi_direct_session *s = opaque;
    if (s->scanout_event != NULL)
        s->scanout_event(s->scanout_opaque, id, completed);
}

static void client_dart_power(void *opaque, uint32_t on)
{
    struct asi_direct_session *s = opaque;
    s->s2r_d572_seen = 1;
    s->s2r_d572_on = on;
    if (s->ops.s2r_disp_dart_streams != NULL)
        (void)s->ops.s2r_disp_dart_streams(s->opaque, on);
}

static const struct asi_dcp_h17g_client_ops client_ops = {
    .call = client_call,
    .call_oob = client_call_oob,
    .alloc_buffer = client_alloc_buffer,
    .map_physical = client_map_physical,
    .release = client_release,
    .map_piodma = client_map_piodma,
    .unmap_piodma = client_unmap_piodma,
    .wall_clock_ms = client_wall_clock_ms,
    .prop_alloc = client_prop_alloc,
    .prop_free = client_prop_free,
    .note = NULL,
    .swap_event = client_swap_event,
    .dart_power = client_dart_power,
};

/* ---- Start ---- */

static int advertised(const struct ntasi_rtkit_runtime *rt, uint8_t endpoint)
{
    return (int)((rt->advertised_endpoints[endpoint / 32u] >> (endpoint % 32u)) & 1u);
}

int asi_direct_session_init(struct asi_direct_session *session,
                          const struct asi_direct_session_ops *ops, void *opaque,
                          const struct asi_direct_session_config *config)
{
    const struct asi_dcp_board_config *board;

    if (session == NULL || ops == NULL || config == NULL ||
        ops->cpu_read32 == NULL || ops->mailbox_read32 == NULL ||
        ops->mailbox_read64 == NULL || ops->mailbox_write64 == NULL ||
        ops->dma_read_barrier == NULL || ops->dma_write_barrier == NULL ||
        ops->allocate_pages == NULL || ops->release_pages == NULL ||
        ops->allocate_table == NULL || ops->release_table == NULL ||
        ops->publish_barrier == NULL || ops->invalidate == NULL ||
        ops->pump == NULL || ops->now_us == NULL ||
        ops->dart_errors == NULL ||
        ops->wall_clock_ms == NULL || ops->prop_alloc == NULL ||
        ops->prop_free == NULL || config->poll_limit == 0 ||
        config->clock_hz == 0 ||
        (config->last_step != 0 && config->last_step != ASI_DIRECT_STEP_POWER))
        return ASI_DIRECT_SESSION_ERR_ARGUMENT;
    board = config->board != NULL ? config->board : &asi_dcp_board_j813;
    if (board->require_range_inv && ops->invalidate_range == NULL)
        return ASI_DIRECT_SESSION_ERR_ARGUMENT;
    if (board->asc_v8_postoffice &&
        (ops->mailbox_read_pair == NULL || ops->mailbox_write_pair == NULL))
        return ASI_DIRECT_SESSION_ERR_ARGUMENT;
    for (uint32_t i = 0; i < ASI_DIRECT_STREAM_COUNT; i++) {
        if (config->roots[i] == NULL)
            return ASI_DIRECT_SESSION_ERR_ARGUMENT;
    }
    memset(session, 0, sizeof(*session));
    session->ops = *ops;
    session->opaque = opaque;
    session->config = *config;
    session->board = board;
    if (config->proto_override == ASI_DCP_PROTO_OVERRIDE_H17G_26)
        session->proto = ASI_DCP_PROTO_H17G_26;
    else if (config->proto_override == ASI_DCP_PROTO_OVERRIDE_V27_2)
        session->proto = ASI_DCP_PROTO_V27_2;
    else if (config->proto_override == ASI_DCP_PROTO_OVERRIDE_V27_3)
        session->proto = ASI_DCP_PROTO_V27_3;
    else
        session->proto = board->proto;
    for (uint32_t i = 0; i < ASI_DIRECT_STREAM_COUNT; i++) {
        session->streams[i].session = session;
        session->streams[i].sid = board_stream_sid(board, i);
        session->streams[i].stream = i;
    }
    return ASI_DIRECT_SESSION_OK;
}

/* Bounded wait for the AFK start ack while routing everything else. A
 * missing ack is recorded and not fatal: systemep_init() ignores it. */
static int wait_afk_started(struct asi_direct_session *s)
{
    uint64_t deadline = now_us(s) + ASI_DIRECT_SESSION_AFK_START_US;
    uint32_t quiet = 0;

    while (s->afk.afk.state != NTASI_AFK_STATE_STARTED &&
           s->afk.afk.state != NTASI_AFK_STATE_FAILED &&
           now_us(s) < deadline && !crash_seen(s)) {
        struct ntasi_asc_message message;
        int status = ntasi_rtkit_runtime_service(rtkit_of(s), &message);

        if (status < 0)
            return status;
        if (status == NTASI_RTKIT_RUNTIME_APP_MESSAGE) {
            route_application(s, &message);
            quiet = 0;
            continue;
        }
        if (status == NTASI_RTKIT_RUNTIME_NO_MESSAGE &&
            (++quiet >= s->config.poll_limit || s->ops.pump(s->opaque) != 0))
            break;
    }
    return NTASI_RTKIT_RUNTIME_OK;
}

static int start_firmware(struct asi_direct_session *s);

int asi_direct_session_start(struct asi_direct_session *session)
{
    struct asi_direct_session *s = session;
    int status;

    if (s == NULL || s->ops.now_us == NULL || s->started ||
        s->step != ASI_DIRECT_STEP_IDLE)
        return ASI_DIRECT_SESSION_ERR_STATE;
    s->start_us = now_us(s);

    /* Every root slot of the arena must be empty in all three streams. */
    enter(s, ASI_DIRECT_STEP_ARENA);
    for (uint32_t i = 0; i < ASI_DIRECT_STREAM_COUNT; i++) {
        uint32_t busy = 0;

        if (asi_direct_arena_check_ex(s->board, s->config.roots[i], &busy) !=
            ASI_DIRECT_OK) {
            s->first_busy_slot = (i << 16) | busy;
            fail(s, ASI_DIRECT_SESSION_ERR_ARENA, (int)i);
            return s->status;
        }
    }

    enter(s, ASI_DIRECT_STEP_DART);
    for (uint32_t i = 0; i < ASI_DIRECT_STREAM_COUNT; i++) {
        uint64_t *const roots[NTASI_DART_HANDOFF_ROOT_COUNT] = {
            s->config.roots[i]};
        const struct ntasi_dart_params *dart_params =
            s->board->dart_t8020
                ? &ntasi_dart_params_t8020
                : (s->board->dart_gen3 ? &ntasi_dart_params_gen3
                                       : &ntasi_dart_params_t8110);

        status = ntasi_dart_handoff_init_with_params(
            &s->dart[i], roots, s->board->arena_base, s->board->arena_length,
            &dart_ops, &s->streams[i], dart_params);
        if (status != NTASI_DART_HANDOFF_OK) {
            fail(s, ASI_DIRECT_SESSION_ERR_DART, status);
            return s->status;
        }
    }

    return start_firmware(s);
}

/* From RTKit WAKE to RUNNING, on DART runtimes that are already in place:
 * the first start, and a cold restart after hibernation. */
static int start_firmware(struct asi_direct_session *s)
{
    struct ntasi_rtkit_runtime *rt;
    int status;

    /* RTKit WAKE with Linux's t8142 behaviour: no CPU_CONTROL write, INIT
     * then HELLO, placed buffers recorded without a reply, OSLog silent,
     * system endpoints started in ascending order. */
    enter(s, ASI_DIRECT_STEP_RTKIT);
    status = ntasi_asc_init_variant(
        &s->asc, &asc_ops,
        s->board->asc_v8_postoffice ? &ntasi_asc_hw_v8 : &ntasi_asc_hw_v4, s,
        s->config.poll_limit);
    if (status == NTASI_ASC_OK)
        status = asi_dcp_rtkit_transport_init(
            &s->rtkit, &s->dart[ASI_DIRECT_STREAM_DCP], &s->asc, &rtkit_ops, s,
            s->config.poll_limit);
    if (status != 0) {
        fail(s, ASI_DIRECT_SESSION_ERR_ARGUMENT, status);
        return s->status;
    }
    rt = rtkit_of(s);
    rt->boot_mode = NTASI_RTKIT_BOOT_MODE_WAKE;
    rt->compat_flags = NTASI_RTKIT_COMPAT_LINUX_DCP_T8142;
    /* Linux dcp.c: after an S2R warm restart DCP holds its OSLog counter and
     * refuses its next AP_PWR_STATE(IDLE) until OSLog counters are echoed. */
    if (s->ops.s2r_power_down != NULL && s->ops.s2r_power_up != NULL &&
        !s->config.s2r_panel_off_only)
        rt->compat_flags |= NTASI_RTKIT_COMPAT_OSLOG_ECHO;
    status = asi_dcp_rtkit_transport_boot(&s->rtkit);
    if (status != NTASI_RTKIT_RUNTIME_OK || s->crashed) {
        fail(s, s->crashed ? ASI_DIRECT_SESSION_ERR_CRASHED
                           : ASI_DIRECT_SESSION_ERR_RTKIT,
             status);
        return s->status;
    }

    enter(s, ASI_DIRECT_STEP_ENDPOINTS);
    if (!advertised(rt, ASI_DIRECT_EP_SYSTEM) ||
        (!session_proto_is_v27(s) &&
         !advertised(rt, ASI_DIRECT_EP_REMOTE_ALLOC)) ||
        !advertised(rt, ASI_DIRECT_EP_IOMFB)) {
        fail(s, ASI_DIRECT_SESSION_ERR_ENDPOINT, 0);
        return s->status;
    }

    /* Linux sends to application endpoints only with the IOP ON and fails
     * the boot unless the AP power ack says ON. */
    enter(s, ASI_DIRECT_STEP_POWER);
    if ((rt->iop_power & 0xffu) != NTASI_RTKIT_POWER_ON ||
        !rt->ap_power_acked || rt->ap_power != NTASI_RTKIT_POWER_ON) {
        fail(s, ASI_DIRECT_SESSION_ERR_POWER, (int)rt->iop_power);
        return s->status;
    }
    s->serviceable = 1;
    s->crashlog_at_boot =
        (rt->inherited_buffers & (UINT32_C(1) << NTASI_RTKIT_EP_CRASHLOG)) != 0;
    if (s->config.last_step == ASI_DIRECT_STEP_POWER) {
        /* Gate 5b: RTKit only, no application endpoint. */
        s->stopped_early = 1;
        return ASI_DIRECT_SESSION_OK;
    }

    enter(s, ASI_DIRECT_STEP_AFK);
    status = asi_dcp_afk_transport_init(&s->afk,
                                        &s->dart[ASI_DIRECT_STREAM_DCP],
                                        ASI_DIRECT_EP_SYSTEM, &afk_ops, s);
    if (status == ASI_DCP_AFK_TRANSPORT_OK)
        status = ntasi_rtkit_runtime_start_endpoint(rt, ASI_DIRECT_EP_SYSTEM);
    if (status == NTASI_RTKIT_RUNTIME_OK)
        status = asi_dcp_afk_transport_start(&s->afk);
    if (status != 0) {
        fail(s, ASI_DIRECT_SESSION_ERR_RTKIT, status);
        return s->status;
    }
    status = wait_afk_started(s);
    if (status != NTASI_RTKIT_RUNTIME_OK || s->crashed) {
        fail(s, s->crashed ? ASI_DIRECT_SESSION_ERR_CRASHED
                           : ASI_DIRECT_SESSION_ERR_RTKIT,
             status);
        return s->status;
    }

    /* "Without this one the display DART faults" (iomfb.c:3455; H17P/v27.0 only,
     * not advertised on T6031 v27.2 DCP). */
    enter(s, ASI_DIRECT_STEP_REMOTE_ALLOC);
    if (advertised(rt, ASI_DIRECT_EP_REMOTE_ALLOC)) {
        status = ntasi_rtkit_runtime_start_endpoint(rt, ASI_DIRECT_EP_REMOTE_ALLOC);
        if (status != NTASI_RTKIT_RUNTIME_OK) {
            fail(s, ASI_DIRECT_SESSION_ERR_RTKIT, status);
            return s->status;
        }
    }

    enter(s, ASI_DIRECT_STEP_IOMFB_EP);
    status = ntasi_rtkit_runtime_start_endpoint(rt, ASI_DIRECT_EP_IOMFB);
    if (status != NTASI_RTKIT_RUNTIME_OK) {
        fail(s, ASI_DIRECT_SESSION_ERR_RTKIT, status);
        return s->status;
    }

    enter(s, ASI_DIRECT_STEP_SHMEM);
    status = asi_dcp_rtkit_transport_allocate_application(
        &s->rtkit, ASI_DIRECT_EP_IOMFB, ASI_DIRECT_SESSION_SHMEM_SIZE, &s->shmem);
    if (status != ASI_DCP_RTKIT_TRANSPORT_OK) {
        fail(s, ASI_DIRECT_SESSION_ERR_SHMEM, status);
        return s->status;
    }
    if (session_proto_is_v27(s)) {
        struct asi_dcp_h17g_window v27_regs[ASI_DCP_H17G_REGISTER_WINDOWS];
        uint32_t rc = s->board->d411_reg_count;

        if (rc > ASI_DCP_H17G_REGISTER_WINDOWS)
            rc = ASI_DCP_H17G_REGISTER_WINDOWS;
        for (uint32_t i = 0; i < rc; i++) {
            v27_regs[i].base = s->board->d411_regs[i].start;
            v27_regs[i].length = s->board->d411_regs[i].length;
        }
        status = (s->proto == ASI_DCP_PROTO_V27_3)
                     ? asi_dcp_h17g_client_init_v27_3(
                           &s->client, &client_ops, s, v27_regs, rc,
                           s->board->bw_scratch_addr, s->board->bw_doorbell_addr,
                           s->board->clocks_hz, s->board->clock_count,
                           s->config.dfb_region_size)
                     : asi_dcp_h17g_client_init_v27_2(
                           &s->client, &client_ops, s, v27_regs, rc,
                           s->board->bw_scratch_addr, s->board->bw_doorbell_addr,
                           s->board->clocks_hz, s->board->clock_count,
                           s->config.dfb_region_size);
    } else {
        status = asi_dcp_h17g_client_init(&s->client, &client_ops, s,
                                          s->config.regs, s->config.clock_hz);
    }
    if (status == ASI_DCP_H17G_CLIENT_OK)
        status = asi_dcp_dcpep_runtime_init(
            &s->dcpep, rt, s->shmem.cpu_address, s->shmem.size,
            s->shmem.device_address, &dcpep_ops, s);
    if (status != 0) {
        fail(s, ASI_DIRECT_SESSION_ERR_ARGUMENT, status);
        return s->status;
    }

    /* SET_SHMEM ((dva << 16) | 0x40), then INITIALIZED within 1 s. */
    enter(s, ASI_DIRECT_STEP_INIT_COMPLETE);
    status = asi_dcp_dcpep_runtime_initialize(&s->dcpep);
    if (status != ASI_DCP_DCPEP_RUNTIME_OK || s->crashed) {
        fail(s, s->crashed ? ASI_DIRECT_SESSION_ERR_CRASHED
                           : ASI_DIRECT_SESSION_ERR_DCPEP,
             status);
        return s->status;
    }

    /* A401 .. A412 under one absolute deadline (Linux start_done, 3 s). The
     * quiet-poll limit makes a callback storm progress, not a timeout. */
    enter(s, ASI_DIRECT_STEP_CLIENT);
    s->client.timing_match_width = s->board->panel_width;
    s->client.timing_match_height = s->board->panel_height;
    s->dcpep.call_quiet_poll_limit = s->config.poll_limit;
    s->dcpep.call_deadline_us = now_us(s) + ASI_DIRECT_SESSION_START_US;
    status = asi_dcp_h17g_client_start(&s->client);
    s->dcpep.call_deadline_us = 0;
    if (status != ASI_DCP_H17G_CLIENT_OK || s->crashed) {
        fail(s, s->crashed ? ASI_DIRECT_SESSION_ERR_CRASHED
                           : ASI_DIRECT_SESSION_ERR_CLIENT,
             s->client.start_status != 0 ? s->client.start_status : status);
        return s->status;
    }

    /* Firmware 27.2 multi-mode ProMotion panel (e.g. J516c 3456x2234 @ 120 Hz):
     * switch to 120 Hz when TimingElements advertised multiple modes and a
     * valid 120 Hz entry. Strictly skipped on single-mode panels (J813) and
     * fail-safe (keeps 60 Hz inherited mode if the mode switch is rejected). */
    s->active_refresh_hz = 60u;
    if (session_proto_is_v27(s) &&
        s->board->preferred_refresh_hz == 120u &&
        s->client.timings_parsed &&
        s->client.timings.modes_seen > 1u &&
        s->client.timings.hz120.valid) {
        s->dcpep.call_quiet_poll_limit = s->config.poll_limit;
        s->dcpep.call_deadline_us = now_us(s) + UINT64_C(8500000);
        if (asi_dcp_v27_set_refresh_mode(&s->client, 120u, 0u) ==
                ASI_DCP_H17G_CLIENT_OK &&
            !s->crashed) {
            s->active_refresh_hz = 120u;
        }
        s->dcpep.call_deadline_us = 0;
        if (s->crashed) {
            fail(s, ASI_DIRECT_SESSION_ERR_CRASHED, 0);
            return s->status;
        }
    }

    enter(s, ASI_DIRECT_STEP_RUNNING);
    s->started = 1;
    return ASI_DIRECT_SESSION_OK;
}

/* ---- Cold restart after hibernation (F16) ----
 *
 * On S4 resume iBoot cold-boots DCP and rebuilds every stream's root table in
 * its own carveout. Windows RAM comes back as it was: our leaf tables, the
 * surfaces and every firmware buffer, still filled in, but no root names our
 * tables any more and the firmware remembers nothing. The session puts its
 * tables back under the new roots, takes back what the old firmware held,
 * and runs the start again from RTKit WAKE. See DIRECT-SESSION-FAILURE-MODEL.md,
 * "Cold restart after hibernation", for C1-C18. */

#define PS_TARGET(w) ((w) & 0xfu)
#define PS_ACTUAL(w) (((w) >> 4) & 0xfu)
#define PS_FULL 0xfu
#define PS_PARENT_OFF (UINT32_C(1) << 11) /* parent off, or still moving */
#define PS_AUTO_ENABLE (UINT32_C(1) << 28)

static int ps_domain_on(uint32_t w)
{
    if ((w & PS_PARENT_OFF) != 0u)
        return 0;
    return PS_ACTUAL(w) == PS_FULL ||
           ((w & PS_AUTO_ENABLE) != 0u && PS_TARGET(w) == PS_FULL);
}

/* What s2r_power_down leaves: told to go off, not managing itself, and off.
 * A domain below one that went off as well may also read PARENT_OFF. */
static int ps_domain_lowered(uint32_t w)
{
    return (w & PS_AUTO_ENABLE) == 0u && PS_TARGET(w) == 0u &&
           PS_ACTUAL(w) == 0u;
}

int asi_direct_session_resume_power(const struct asi_direct_session *session,
                                    uint32_t ps_sys, uint32_t ps_fe,
                                    uint32_t ps_cpu)
{
    if (session == NULL)
        return ASI_DIRECT_RESUME_POWER_REFUSE;
    /* s2r_state came back with the image, so it says what we did before the
     * D3, not what the domains are now: the words decide first. */
    if (ps_domain_on(ps_sys) && ps_domain_on(ps_fe) && ps_domain_on(ps_cpu))
        return ASI_DIRECT_RESUME_POWER_ON;
    if ((session->s2r_state == ASI_DIRECT_S2R_DOMAINS_OFF ||
         session->s2r_state == ASI_DIRECT_S2R_FAULTED) &&
        ps_domain_lowered(ps_sys) && ps_domain_lowered(ps_fe) &&
        ps_domain_lowered(ps_cpu))
        return ASI_DIRECT_RESUME_POWER_S2R;
    return ASI_DIRECT_RESUME_POWER_REFUSE;
}

int asi_direct_session_dart_resume_state(
    const struct asi_direct_session *session,
    uint64_t *const roots[ASI_DIRECT_STREAM_COUNT])
{
    uint32_t owned = 0, empty = 0, ours = 0;

    if (session == NULL || roots == NULL)
        return ASI_DIRECT_DART_RESUME_MIXED;
    for (uint32_t i = 0; i < ASI_DIRECT_STREAM_COUNT; i++) {
        const struct ntasi_dart_handoff_runtime *d = &session->dart[i];

        if (roots[i] == NULL || d->initialized == 0)
            return ASI_DIRECT_DART_RESUME_MIXED;
        for (uint32_t w = 0; w < d->window_count; w++) {
            const struct ntasi_dart_handoff_table *t = &d->tables[w];
            uint64_t entry;

            if (t->owned == 0)
                continue;
            if (t->root_number >= NTASI_DART_HANDOFF_ROOT_COUNT)
                return ASI_DIRECT_DART_RESUME_MIXED;
            owned++;
            entry = roots[i][t->root_index];
            if (entry == 0)
                empty++;
            else if (entry == t->root_entry)
                ours++;
        }
    }
    /* C1, C2, C3: all ours, all gone, or not ours to decide. */
    if (owned != 0 && ours == owned)
        return ASI_DIRECT_DART_RESUME_LIVE;
    if (owned != 0 && empty == owned)
        return ASI_DIRECT_DART_RESUME_COLD;
    return ASI_DIRECT_DART_RESUME_MIXED;
}

/* C4: what the old firmware held goes back to Windows, unmapped through the
 * republished tables first. Pages whose unmap fails stay owned. */
static int reclaim_firmware_state(struct asi_direct_session *s)
{
    int status = ASI_DIRECT_SESSION_OK;

    asi_dcp_dcpep_runtime_abort_pending_after_quiesce(&s->dcpep);
    asi_dcp_dcpep_runtime_stop(&s->dcpep);
    for (uint32_t i = 0; i < ASI_DIRECT_SESSION_MAX_BUFFERS; i++) {
        struct asi_direct_session_buffer *b = &s->buffers[i];

        if (!b->used)
            continue;
        b->release_pending = 0; /* retry an unmap that failed before S4 */
        client_release(s, b);
        if (b->used)
            status = ASI_DIRECT_SESSION_ERR_DART;
    }
    if (s->rtkit.dart != NULL) {
        (void)asi_dcp_rtkit_transport_mark_firmware_quiesced(&s->rtkit);
        if (asi_dcp_rtkit_transport_release(&s->rtkit) !=
            ASI_DCP_RTKIT_TRANSPORT_OK)
            status = ASI_DIRECT_SESSION_ERR_DART;
    }
    if (s->afk.dart != NULL) {
        (void)asi_dcp_afk_transport_mark_firmware_quiesced(&s->afk);
        if (asi_dcp_afk_transport_release(&s->afk) != ASI_DCP_AFK_TRANSPORT_OK)
            status = ASI_DIRECT_SESSION_ERR_DART;
    }
    /* C16: a D127 property read left open by the old firmware. */
    if (s->client.prop != NULL)
        s->ops.prop_free(s->opaque, s->client.prop);
    s->client.prop = NULL;
    s->client.prop_length = 0;
    return status;
}

int asi_direct_session_restart_cold(
    struct asi_direct_session *session,
    uint64_t *const roots[ASI_DIRECT_STREAM_COUNT])
{
    struct asi_direct_session *s = session;
    int had_baseline;
    int status;

    if (s == NULL || roots == NULL)
        return ASI_DIRECT_SESSION_ERR_ARGUMENT;
    for (uint32_t i = 0; i < ASI_DIRECT_STREAM_COUNT; i++) {
        if (roots[i] == NULL ||
            ((uintptr_t)roots[i] & (sizeof(uint64_t) - 1u)) != 0)
            return ASI_DIRECT_SESSION_ERR_ARGUMENT;
    }
    /* C1, C3, C15: only a session with tables of its own, all of whose root
     * entries are gone. Nothing is written otherwise. */
    if (asi_direct_session_dart_resume_state(s, roots) !=
        ASI_DIRECT_DART_RESUME_COLD)
        return ASI_DIRECT_SESSION_ERR_STATE;
    for (uint32_t i = 0; i < ASI_DIRECT_STREAM_COUNT; i++) {
        if (ntasi_dart_handoff_rebase(&s->dart[i], &roots[i]) !=
            NTASI_DART_HANDOFF_OK)
            return ASI_DIRECT_SESSION_ERR_STATE; /* checked above */
        s->config.roots[i] = roots[i];
    }

    /* From here the session is down until the start finishes (C14). */
    s->started = 0;
    s->serviceable = 0;
    s->status = ASI_DIRECT_SESSION_OK;
    s->cause = 0;
    s->restarts_cold++;
    /* C8: the fault baseline was taken against the DARTs iBoot reset. */
    had_baseline = s->dart_baseline.taken != 0;
    memset(&s->dart_baseline, 0, sizeof(s->dart_baseline));
    s->dart_stopped = 0;
    /* C7: the cold pipe scans nothing of ours; the next present names its
     * slots again. */
    s->live_slots = 0;

    enter(s, ASI_DIRECT_STEP_DART);
    for (uint32_t i = 0; i < ASI_DIRECT_STREAM_COUNT; i++) {
        struct ntasi_dart_handoff_runtime *d = &s->dart[i];
        struct asi_direct_stream_context *c = &s->streams[i];

        for (uint32_t w = 0; w < d->window_count; w++) {
            uint64_t first = d->iova_base +
                             (uint64_t)w * NTASI_DART_HANDOFF_WINDOW_SIZE;

            if (d->tables[w].owned == 0)
                continue;
            /* C7: the scanout stream flushes by range, one window. */
            c->range_first = first;
            c->range_last = first + NTASI_DART_HANDOFF_WINDOW_SIZE - 1u;
            c->range_pending = 1;
            status = ntasi_dart_handoff_republish(d, w);
            c->range_pending = 0;
            if (status != NTASI_DART_HANDOFF_OK) {
                fail(s, ASI_DIRECT_SESSION_ERR_DART, status);
                return s->status;
            }
        }
    }
    s->dark_slots = 0; /* every window was just invalidated */

    status = reclaim_firmware_state(s);
    if (status != ASI_DIRECT_SESSION_OK) {
        fail(s, status, 0);
        return s->status;
    }

    /* The firmware side starts from nothing, as at the first start. */
    memset(&s->asc, 0, sizeof(s->asc));
    memset(&s->rtkit, 0, sizeof(s->rtkit));
    memset(&s->afk, 0, sizeof(s->afk));
    memset(&s->dcpep, 0, sizeof(s->dcpep));
    memset(&s->client, 0, sizeof(s->client));
    memset(&s->shmem, 0, sizeof(s->shmem));
    s->crashed = 0;
    s->crash_us = 0;
    s->stopped_early = 0;
    s->crashlog_at_boot = 0;
    /* C9: a suspend before the image was written may have left any state. */
    s->s2r_state = ASI_DIRECT_S2R_RUNNING;
    s->s2r_d572_seen = 0;
    s->s2r_d572_on = 0;
    s->s2r_534_failed = 0;
    /* C10: no call is owed to, and no swap is open in, the new firmware. */
    memset(&s->owed, 0, sizeof(s->owed));
    s->open_swap_id = 0;
    s->afk_started = 0;
    s->afk_stride_blocks = 0;
    s->powerlog_channel = 0;
    s->syslog_entries = 0;
    s->syslog_msg_size = 0;
    s->rx_payload = 0;
    s->last_swap_submit_ticks = 0;
    s->burst_batch_now = 0;
    /* C17: the new pipe shows no cursor. */
    s->cursor_hw_visible = 0;
    s->cursor_clear_pending = 0;

    status = start_firmware(s);
    if (status != ASI_DIRECT_SESSION_OK)
        return status;
    if (had_baseline)
        asi_direct_session_dart_snapshot(s, &s->dart_baseline, 3u, 0);
    return ASI_DIRECT_SESSION_OK;
}

int asi_direct_session_service(struct asi_direct_session *session,
                             uint32_t budget, uint32_t *handled)
{
    struct asi_direct_session *s = session;
    uint32_t taken = 0;
    uint32_t previous_source;
    int result = ASI_DIRECT_SESSION_OK;

    if (handled != NULL)
        *handled = 0;
    if (s == NULL || !s->serviceable)
        return ASI_DIRECT_SESSION_ERR_STATE;
    if (s->dart_stopped != 0) /* E, F: the owner stopped: no mailbox */
        return s->dart_stopped == ASI_DIRECT_STOP_TIMEOUT
                   ? ASI_DIRECT_SESSION_ERR_DART_TIMEOUT
                   : ASI_DIRECT_SESSION_ERR_DART_MOVED;
    previous_source = s->dispatch_source;
    s->dispatch_source = ASI_DIRECT_DISPATCH_SERVICE;
    while (budget-- != 0) {
        struct ntasi_asc_message message;
        int status = ntasi_rtkit_runtime_service(rtkit_of(s), &message);

        if (status == NTASI_RTKIT_RUNTIME_NO_MESSAGE)
            break;
        if (status < 0 || crash_seen(s)) {
            result = crash_seen(s) ? ASI_DIRECT_SESSION_ERR_CRASHED
                                : ASI_DIRECT_SESSION_ERR_RTKIT;
            fail(s, result, status);
            break;
        }
        taken++;
        if (status == NTASI_RTKIT_RUNTIME_APP_MESSAGE)
            route_application(s, &message);
    }
    if (handled != NULL)
        *handled = taken;
    s->dispatch_source = previous_source;
    return result;
}

/* ---- Swaps (gate 5d) ---- */

static uint64_t since_start(struct asi_direct_session *s)
{
    return now_us(s) - s->start_us;
}

/* One top-level call with Linux's 500 ms swap deadline. */
static int swap_call(struct asi_direct_session *s, enum asi_dcp_h17g_method m,
                     const void *in, uint32_t in_len, uint8_t *out,
                     uint32_t out_len)
{
    uint32_t want_in = 0, want_out = 0, offset;
    const char *tag = session_swap_tag(s, m);
    int status;

    if (session_proto_is_v27(s)) {
        if (m == ASI_DCP_H17G_SWAP_START) {
            want_in = ASI_DCP_V27_START_SIZE;
            want_out = ASI_DCP_H17G_START_REPLY_SIZE;
        } else if (m == ASI_DCP_H17G_SWAP_SUBMIT) {
            want_in = (s->proto == ASI_DCP_PROTO_V27_3)
                          ? ASI_DCP_V27_3_SWAP_SIZE
                          : ASI_DCP_V27_SWAP_SIZE;
            want_out = ASI_DCP_H17G_SUBMIT_REPLY_SIZE;
        } else {
            return ASI_DCP_DCPEP_RUNTIME_ERR_ARGUMENT;
        }
    } else if (asi_dcp_h17g_method_sizes(m, &want_in, &want_out) !=
               ASI_DCP_H17G_OK) {
        return ASI_DCP_DCPEP_RUNTIME_ERR_ARGUMENT;
    }
    if (tag == NULL || want_in != in_len || want_out != out_len)
        return ASI_DCP_DCPEP_RUNTIME_ERR_ARGUMENT;
    s->dcpep.call_quiet_poll_limit = s->config.poll_limit;
    s->dcpep.call_deadline_us = now_us(s) + ASI_DIRECT_SWAP_CALL_US;
    offset = s->dcpep.command_offset;
    {
        const uint32_t sid_off =
            (s->proto == ASI_DCP_PROTO_V27_3) ? 0xd8u : 0x98u;
        note_event(s, ASI_DIRECT_EV_SEND, tag,
                   m == ASI_DCP_H17G_SWAP_SUBMIT && in_len >= sid_off + 4u
                       ? (uint32_t)((const uint8_t *)in)[sid_off] |
                             (uint32_t)((const uint8_t *)in)[sid_off + 1u] << 8 |
                             (uint32_t)((const uint8_t *)in)[sid_off + 2u] << 16 |
                             (uint32_t)((const uint8_t *)in)[sid_off + 3u] << 24
                       : 0u);
    }
    status = asi_dcp_dcpep_runtime_call(&s->dcpep, tag,
                                        in, in_len, out_len, out, out_len);
    s->dcpep.call_deadline_us = 0;
    /* Item 73: abandoned with its packet un-ACKed, at the deadline (the
     * runtime marked the channel dirty) or by the quiet-poll watchdog (it did
     * not). Either way nothing else may go out on CMD until it is answered:
     * mark the channel dirty, owe it, then look once more -- a thread
     * descheduled across the deadline never polled after it, and the reply
     * may already be queued. */
    if (status == ASI_DCP_DCPEP_RUNTIME_ERR_TIMEOUT && !s->crashed &&
        out_len <= sizeof(s->owed.reply)) {
        s->dcpep.channel_dirty = 1;
        memset(&s->owed, 0, sizeof(s->owed));
        s->owed.active = 1;
        s->owed.method = (uint32_t)m;
        s->owed.offset = offset;
        s->owed.in_len = in_len;
        s->owed.out_len = out_len;
        s->owed.since_us = now_us(s);
        s->owed.draining = 1;
        for (uint32_t n = 0; n < 64u && s->owed.active; n++) {
            struct ntasi_asc_message message;
            int got = ntasi_rtkit_runtime_service(rtkit_of(s), &message);

            if (got == NTASI_RTKIT_RUNTIME_NO_MESSAGE || got < 0 ||
                crash_seen(s))
                break;
            if (got == NTASI_RTKIT_RUNTIME_APP_MESSAGE)
                route_application(s, &message);
        }
        s->owed.draining = 0;
        if (s->owed.matched) {
            s->owed.matched = 0;
            s->late_in_drain++;
            memcpy(out, s->owed.reply, out_len);
            status = ASI_DCP_DCPEP_RUNTIME_OK;
        }
    }
    if (status == ASI_DCP_DCPEP_RUNTIME_OK)
        note_event(s, ASI_DIRECT_EV_REPLY, tag,
                   out_len >= 4u ? (uint32_t)out[0] | (uint32_t)out[1] << 8 |
                                       (uint32_t)out[2] << 16 |
                                       (uint32_t)out[3] << 24
                                 : 0u);
    else
        note_event(s, ASI_DIRECT_EV_FAIL, tag,
                   (uint32_t)status);
    return status;
}

static int swap_fail(struct asi_direct_swap_result *r, int status, int call)
{
    r->status = status;
    r->call_status = call;
    return status;
}

/* A406/A456, then pack (blank or present), then A408/A458. */
static int swap_run(struct asi_direct_session *s, struct asi_direct_swap_result *r,
                    const struct asi_dcp_h17g_swap *present)
{
    uint8_t start_in[ASI_DCP_H17G_START_SIZE];
    uint8_t start_out[ASI_DCP_H17G_START_REPLY_SIZE];
    uint8_t submit_out[ASI_DCP_H17G_SUBMIT_REPLY_SIZE];
    const int is_v27_3 = s->proto == ASI_DCP_PROTO_V27_3;
    const int is_v27 = session_proto_is_v27(s);
    const uint32_t submit_len = is_v27_3 ? ASI_DCP_V27_3_SWAP_SIZE
                                         : (is_v27 ? ASI_DCP_V27_SWAP_SIZE
                                                   : ASI_DCP_H17G_SUBMIT_SIZE);
    int status;

    memset(r, 0, sizeof(*r));
    r->start_us = since_start(s);
    if (crash_seen(s))
        return swap_fail(r, ASI_DIRECT_SESSION_ERR_CRASHED, 0);
    if (!s->started || s->dcpep.channel_dirty)
        return swap_fail(r, ASI_DIRECT_SESSION_ERR_STATE, 0);
    if (s->dart_stopped != 0) /* E, F: no DCP exchange after a stop */
        return swap_fail(r, s->dart_stopped == ASI_DIRECT_STOP_TIMEOUT
                                ? ASI_DIRECT_SESSION_ERR_DART_TIMEOUT
                                : ASI_DIRECT_SESSION_ERR_DART_MOVED,
                         0);
    /* Range build, R4: from here the pipe may scan these slots. */
    if (present != NULL) {
        for (uint32_t i = 0; i < ASI_DCP_H17G_SURFACES; i++) {
            uint64_t iova = present->planes[i].surface.iova;

            if (present->planes[i].present && iova >= s->board->arena_base &&
                iova < s->board->arena_base + s->board->arena_length)
                s->live_slots |= UINT32_C(1)
                                 << ((iova - s->board->arena_base) >>
                                     ASI_DIRECT_SLOT_SHIFT);
        }
    }
    if (s->open_swap_id != 0) {
        /* Item 73: a late A406/A456 reply left this swap started; this present
         * is its A408/A458 (the firmware has one open swap at a time). */
        r->swap_id = s->open_swap_id;
        r->start_ret = 0;
        s->open_swap_id = 0;
        s->late_swaps_reused++;
    } else {
        if (is_v27)
            (void)asi_dcp_v27_start_pack(start_in, sizeof(start_in), 0, 0,
                                         false);
        else
            (void)asi_dcp_h17g_start_pack(start_in, sizeof(start_in));
        status = swap_call(s, ASI_DCP_H17G_SWAP_START, start_in,
                           sizeof(start_in), start_out, sizeof(start_out));
        if (status != ASI_DCP_DCPEP_RUNTIME_OK)
            return swap_fail(r, crash_seen(s) ? ASI_DIRECT_SESSION_ERR_CRASHED
                                              : ASI_DIRECT_SESSION_ERR_SWAP,
                             status);
        if ((is_v27 ? asi_dcp_v27_start_reply(start_out, sizeof(start_out),
                                              &r->swap_id, &r->start_ret) !=
                          ASI_DCP_V27_OK
                    : asi_dcp_h17g_start_reply(start_out, sizeof(start_out),
                                               &r->swap_id, &r->start_ret) !=
                          ASI_DCP_H17G_OK) ||
            r->start_ret != 0)
            return swap_fail(r, ASI_DIRECT_SESSION_ERR_SWAP, 0);
    }

    if (is_v27) {
        if (present == NULL) {
            status = is_v27_3
                         ? asi_dcp_v27_3_blank_pack(s->swap_record, submit_len,
                                                    r->swap_id,
                                                    s->board->panel_max_nits)
                         : asi_dcp_v27_blank_pack(s->swap_record, submit_len,
                                                  r->swap_id,
                                                  s->board->panel_max_nits);
            if (status == ASI_DCP_V27_OK && s->cursor_slot_valid &&
                s->cursor_slot < ASI_DCP_H17G_SURFACES &&
                (s->cursor_hw_visible || s->cursor_clear_pending)) {
                /* Ensure an active cursor slot (e.g. slot 1 on J516c) is cleared during blank. */
                uint8_t bit = (uint8_t)(1u << s->cursor_slot);
                const uint32_t en_off = is_v27_3 ? 0x18cu : 0x14cu;
                s->swap_record[en_off] |= bit;
                s->swap_record[en_off + 4u] |= bit;
            }
        } else {
            struct asi_dcp_h17g_swap swap = *present;

            swap.swap_id = r->swap_id;
            status = is_v27_3
                         ? asi_dcp_v27_3_swap_pack_h17g(s->swap_record, submit_len,
                                                        &swap)
                         : asi_dcp_v27_swap_pack_h17g(s->swap_record, submit_len,
                                                      &swap);
        }
        if (status != ASI_DCP_V27_OK)
            return swap_fail(r, ASI_DIRECT_SESSION_ERR_SWAP, status);
    } else {
        if (present == NULL) {
            status = asi_dcp_h17g_blank_pack(s->swap_record, submit_len,
                                             r->swap_id,
                                             s->board->panel_max_nits);
            if (status == ASI_DCP_H17G_OK && s->cursor_slot_valid &&
                s->cursor_slot < ASI_DCP_H17G_SURFACES &&
                (s->cursor_hw_visible || s->cursor_clear_pending)) {
                /* Ensure an active cursor slot (e.g. slot 3) is cleared during blank. */
                uint8_t bit = (uint8_t)(1u << s->cursor_slot);
                s->swap_record[0x14cu] |= bit;
                s->swap_record[0x150u] |= bit;
            }
        } else {
            struct asi_dcp_h17g_swap swap = *present;

            swap.swap_id = r->swap_id;
            status = asi_dcp_h17g_swap_pack(s->swap_record, submit_len, &swap);
        }
        if (status != ASI_DCP_H17G_OK)
            return swap_fail(r, ASI_DIRECT_SESSION_ERR_SWAP, status);
    }

    /* Publish/reserve before A408/A458 can dispatch a reentrant completion. */
    if (s->scanout_prepare != NULL &&
        s->scanout_prepare(s->scanout_opaque, r->swap_id) != 0)
        return swap_fail(r, ASI_DIRECT_SESSION_ERR_STATE, 0);
    r->completions_before = s->client.swap_completions;
    status = swap_call(s, ASI_DCP_H17G_SWAP_SUBMIT, s->swap_record,
                       submit_len, submit_out, sizeof(submit_out));
    if (status != ASI_DCP_DCPEP_RUNTIME_OK)
        return swap_fail(r, crash_seen(s) ? ASI_DIRECT_SESSION_ERR_CRASHED
                                          : ASI_DIRECT_SESSION_ERR_SWAP,
                         status);
    if (is_v27) {
        struct asi_dcp_v27_submit_reply v27_reply;

        if (asi_dcp_v27_submit_reply_parse(submit_out, sizeof(submit_out),
                                           &v27_reply) != ASI_DCP_V27_OK)
            return swap_fail(r, ASI_DIRECT_SESSION_ERR_SWAP, 0);
        r->submit_ret = v27_reply.firmware_status;
    } else {
        struct asi_dcp_h17g_submit_reply reply;

        if (asi_dcp_h17g_submit_reply_parse(submit_out, sizeof(submit_out),
                                            &reply) != ASI_DCP_H17G_OK)
            return swap_fail(r, ASI_DIRECT_SESSION_ERR_SWAP, 0);
        r->submit_ret = reply.firmware_status;
    }
    if (r->submit_ret != 0)
        return swap_fail(r, ASI_DIRECT_SESSION_ERR_SWAP, 0);
    if (present == NULL) {
        s->last_swap_submit_ticks = 0;
    } else if (is_v27 && s->active_refresh_hz == 120u &&
               s->ops.now_ticks_24mhz != NULL) {
        s->last_swap_submit_ticks = s->ops.now_ticks_24mhz(s->opaque);
    }
    r->submitted = 1;
    if (present == NULL) {
        s->cursor_hw_visible = 0u;
        s->cursor_clear_pending = 0u;
    } else if (s->cursor_slot_valid &&
               s->cursor_slot < ASI_DCP_H17G_SURFACES) {
        s->cursor_hw_visible =
            present->planes[s->cursor_slot].present ? 1u : 0u;
        s->cursor_clear_pending = 0u;
    }
    r->submit_us = since_start(s);
    /* A completion that came inside the A408 wait still counts. */
    if (s->client.swap_completions != r->completions_before &&
        s->client.last_swap_id == r->swap_id) {
        r->completed = 1;
        r->complete_us = r->submit_us;
    }
    r->status = ASI_DIRECT_SESSION_OK;
    return ASI_DIRECT_SESSION_OK;
}

int asi_direct_session_blank(struct asi_direct_session *session,
                           struct asi_direct_swap_result *result)
{
    if (session == NULL || result == NULL)
        return ASI_DIRECT_SESSION_ERR_ARGUMENT;
    return swap_run(session, result, NULL);
}

int asi_direct_session_present_scanout(struct asi_direct_session *session,
                                     const struct asi_direct_scanout *fb,
                                     uint32_t nits,
                                     struct asi_direct_swap_result *result)
{
    struct asi_dcp_h17g_swap swap;
    struct asi_dcp_h17g_plane *plane;
    struct asi_disp_rect dst_rect;
    uint64_t bytes;
    int dst_ok;

    if (session == NULL || fb == NULL || result == NULL)
        return ASI_DIRECT_SESSION_ERR_ARGUMENT;
    bytes = (uint64_t)fb->stride * fb->height;
    /* Item 20: the DCP's own DFB size (or a scaled lower source mode within
     * DCP's hardware scaler limits when a non-identity scaling mode is active),
     * a 64-byte stride of 4-byte pixels, inside the probe's run and DVA window. */
    dst_ok = (fb->width >= 32u && fb->height >= 32u &&
              asi_disp_compute_scaled_dst_rect(
                  fb->width, fb->height,
                  session->client.dfb_width, session->client.dfb_height,
                  (enum asi_disp_scaling)session->scaling_mode,
                  &dst_rect) == ASI_DISP_OK);
    if (!dst_ok ||
        fb->stride < fb->width * 4u || (fb->stride & 63u) != 0 ||
        bytes > fb->length || fb->iova < session->board->dva_base ||
        (fb->iova & (ASI_DIRECT_SESSION_PAGE_SIZE - 1u)) != 0 ||
        fb->iova - session->board->dva_base >=
            (session->board->dart_t8020 ? ASI_J313_DVA_LIMIT
                                        : (UINT64_C(1) << 36)) ||
        (fb->format != ASI_DIRECT_SCANOUT_L10R &&
         fb->format != ASI_DIRECT_SCANOUT_BGRA8) ||
        nits == 0 || nits > session->board->panel_max_nits) {
        memset(result, 0, sizeof(*result));
        result->status = ASI_DIRECT_SESSION_ERR_SCANOUT;
        return ASI_DIRECT_SESSION_ERR_SCANOUT;
    }
    memset(&swap, 0, sizeof(swap));
    /* Firmware 27.x ProMotion 120 Hz requires continuous-time swap timestamps
     * in DCP's 24 MHz timebase (Linux iomfb_template.c dcp_swap_time() /
     * dcp_swap_prev_time()). Left 0 on a 120 Hz panel, DCP completes swaps
     * only every second vblank (60 Hz). */
    if (session_proto_is_v27(session) &&
        session->active_refresh_hz == 120u &&
        session->ops.now_ticks_24mhz != NULL) {
        uint64_t now_ts = session->ops.now_ticks_24mhz(session->opaque);

        if (now_ts != 0u) {
            uint64_t prev_ts = session->last_swap_submit_ticks;

            if (prev_ts == 0u || prev_ts > now_ts ||
                now_ts - prev_ts > UINT64_C(24000000)) {
                prev_ts = now_ts;
            } else if (now_ts - prev_ts > UINT64_C(192000)) {
                /* Clamp the reported submit interval to <= 8.0 ms (192,000
                 * ticks at 24 MHz) so DCP v27.2 ProMotion does not downshift
                 * to 80 Hz (12.5 ms) and trap DWM in an 80 Hz feedback loop
                 * after a single >8.33 ms frame. */
                prev_ts = now_ts - UINT64_C(192000);
            }
            swap.timestamp = now_ts;
            swap.previous_submit_timestamp = prev_ts;
        }
    }
    /* The flush plane loop's first swap after a clear (iomfb_template.c):
     * slots 0..2 and the background updated, black behind the plane. */
    swap.enabled = (1u << session->board->primary_slot) |
                   ASI_DCP_H17G_BACKGROUND | 7u;
    swap.background = ASI_DCP_H17G_BLACK;
    plane = &swap.planes[session->board->primary_slot];
    plane->present = true;
    plane->surface.width = fb->width;
    plane->surface.height = fb->height;
    plane->surface.stride = fb->stride;
    plane->surface.mapped_size = fb->length;
    plane->surface.iova = fb->iova;
    plane->surface.colorspace =
        fb->colorspace != 0u
            ? (enum asi_dcp_h17g_colorspace)fb->colorspace
            : ASI_DCP_H17G_COLORSPACE_P3_D65;
    plane->surface.format = fb->format == ASI_DIRECT_SCANOUT_BGRA8
                                ? ASI_DCP_H17G_FORMAT_BGRA8
                                : ASI_DCP_H17G_FORMAT_L10R;
    plane->surface.xfer_func = (enum asi_dcp_h17g_xfer_func)fb->xfer_func;
    plane->src = (struct asi_dcp_h17g_rect){0, 0, fb->width, fb->height};
    plane->dst = (struct asi_dcp_h17g_rect){
        dst_rect.x, dst_rect.y, dst_rect.width, dst_rect.height};
    if (session->cursor_slot_valid &&
        session->cursor_slot < ASI_DCP_H17G_SURFACES &&
        session->cursor_slot != session->board->primary_slot) {
        if (session->cursor_plane.present) {
            swap.enabled |= UINT32_C(1) << session->cursor_slot;
            swap.planes[session->cursor_slot] = session->cursor_plane;
        } else if (session->cursor_hw_visible || session->cursor_clear_pending) {
            swap.enabled |= UINT32_C(1) << session->cursor_slot;
            swap.planes[session->cursor_slot].present = false;
        }
    }
    swap.brightness_update = true;
    swap.brightness_nits = nits;
    swap.brightness_max_nits = session->board->panel_max_nits;
    if (fb->edr_headroom_x1000 > 1000u &&
        session->board->panel_peak_nits > session->board->panel_max_nits) {
        uint32_t hm = fb->edr_headroom_x1000;
        if (session->board->edr_ceiling_x1000 > 1000u &&
            hm > session->board->edr_ceiling_x1000)
            hm = session->board->edr_ceiling_x1000;
        swap.edr_headroom_x1000 = hm;
        swap.edr_peak_nits = session->board->panel_peak_nits;
    }
    return swap_run(session, result, &swap);
}

void asi_direct_session_set_scaling(struct asi_direct_session *session,
                                    uint8_t scaling_mode)
{
    if (session == NULL)
        return;
    session->scaling_mode = scaling_mode;
}

void asi_direct_session_set_cursor_plane(struct asi_direct_session *session,
                                       uint32_t slot,
                                       const struct asi_dcp_h17g_plane *plane)
{
    uint32_t primary_slot = (session != NULL && session->board != NULL)
                                ? session->board->primary_slot
                                : ASI_DIRECT_PRIMARY_SLOT;
    if (session == NULL || slot >= ASI_DCP_H17G_SURFACES ||
        slot == primary_slot)
        return;
    session->cursor_slot = (uint8_t)slot;
    session->cursor_slot_valid = 1u;
    if (plane != NULL && plane->present) {
        session->cursor_plane = *plane;
    } else {
        if (session->cursor_hw_visible || session->cursor_plane.present)
            session->cursor_clear_pending = 1u;
        memset(&session->cursor_plane, 0, sizeof(session->cursor_plane));
    }
}

int asi_direct_session_map_cursor_pages(struct asi_direct_session *session,
                                      uint64_t physical, uint64_t length,
                                      uint64_t *iova)
{
    struct asi_direct_session *s = session;
    struct ntasi_dart_handoff_runtime *dart;
    struct asi_direct_stream_context *sc;
    const uint64_t mask = ASI_DIRECT_SESSION_PAGE_SIZE - 1u;
    uint64_t base;
    uint64_t chunk[32];
    size_t pages, n;
    int status;

    if (s == NULL || iova == NULL || physical == 0 || length == 0 ||
        ((physical | length) & mask) != 0 ||
        length > ASI_DIRECT_CURSOR_ARENA_MAX_BYTES ||
        physical > UINT64_MAX - length)
        return ASI_DIRECT_SESSION_ERR_ARGUMENT;
    if (!s->started || s->dart_stopped != 0)
        return ASI_DIRECT_SESSION_ERR_STATE;
    pages = (size_t)(length / ASI_DIRECT_SESSION_PAGE_SIZE);
    if (pages == 0 || pages > 32u)
        return ASI_DIRECT_SESSION_ERR_ARGUMENT;
    dart = &s->dart[ASI_DIRECT_STREAM_SCANOUT];
    sc = &s->streams[ASI_DIRECT_STREAM_SCANOUT];
    base = s->board->arena_base + ASI_DIRECT_CURSOR_ARENA_OFFSET;
    if ((s->live_slots & UINT32_C(1)) != 0 ||
        ntasi_dart_handoff_range_available(dart, base, pages) !=
            NTASI_DART_HANDOFF_OK)
        return ASI_DIRECT_SESSION_ERR_SCANOUT;
    for (n = 0; n < pages; n++)
        chunk[n] = physical + (uint64_t)n * ASI_DIRECT_SESSION_PAGE_SIZE;
    sc->range_first = base;
    sc->range_last = base + length - 1u;
    sc->range_pending = 1;
    status = ntasi_dart_handoff_map_pages_at(dart, base, chunk, pages);
    sc->range_pending = 0;
    if (status != NTASI_DART_HANDOFF_OK)
        return ASI_DIRECT_SESSION_ERR_SCANOUT;
    *iova = base;
    return ASI_DIRECT_SESSION_OK;
}

int asi_direct_session_map_scanout(struct asi_direct_session *session,
                                 uint64_t physical, uint64_t length,
                                 uint64_t *iova)
{
    struct asi_direct_session *s = session;
    struct ntasi_dart_handoff_runtime *dart;
    struct asi_direct_stream_context *sc;
    const uint64_t mask = ASI_DIRECT_SESSION_PAGE_SIZE - 1u;
    uint64_t base, mapped = 0;
    size_t pages;
    int status;

    if (s == NULL || iova == NULL || physical == 0 || length == 0 ||
        ((physical | length) & mask) != 0 ||
        length > ASI_DIRECT_SCANOUT_MAP_MAX ||
        physical > UINT64_MAX - length)
        return ASI_DIRECT_SESSION_ERR_ARGUMENT;
    if (!s->started)
        return ASI_DIRECT_SESSION_ERR_STATE;
    dart = &s->dart[ASI_DIRECT_STREAM_SCANOUT];
    sc = &s->streams[ASI_DIRECT_STREAM_SCANOUT];
    pages = (size_t)(length / ASI_DIRECT_SESSION_PAGE_SIZE);
    /* Item 70: each scanout buffer at the start of its own DART window (one
     * L2 table per buffer, never shared or straddled), as gate 7's attach. */
    status = NTASI_DART_HANDOFF_ERR_CAPACITY;
    if (pages <= NTASI_DART_HANDOFF_TABLE_ENTRIES) {
        const uint64_t window = (uint64_t)NTASI_DART_HANDOFF_TABLE_ENTRIES *
                                ASI_DIRECT_SESSION_PAGE_SIZE;
        uint64_t w;

        for (w = 0; (w + 1u) * NTASI_DART_HANDOFF_TABLE_ENTRIES <=
                    dart->page_count;
             ++w) {
            base = dart->iova_base + w * window;
            if (ntasi_dart_handoff_range_available(dart, base, pages) ==
                NTASI_DART_HANDOFF_OK) {
                status = NTASI_DART_HANDOFF_OK;
                break;
            }
        }
    }
    while (status == NTASI_DART_HANDOFF_OK && mapped < length) {
        uint64_t chunk[64];
        size_t n = 0;

        while (n < 64u &&
               mapped + (uint64_t)n * ASI_DIRECT_SESSION_PAGE_SIZE < length) {
            chunk[n] = physical + mapped +
                       (uint64_t)n * ASI_DIRECT_SESSION_PAGE_SIZE;
            n++;
        }
        /* R2: exactly this chunk, [base + mapped, + n pages - 1]. */
        sc->range_first = base + mapped;
        sc->range_last = base + mapped +
                         (uint64_t)n * ASI_DIRECT_SESSION_PAGE_SIZE - 1u;
        sc->range_pending = 1;
        status = ntasi_dart_handoff_map_pages_at(dart, base + mapped, chunk, n);
        sc->range_pending = 0;
        if (status == NTASI_DART_HANDOFF_OK ||
            status == NTASI_DART_HANDOFF_ERR_INVALIDATE)
            mapped += (uint64_t)n * ASI_DIRECT_SESSION_PAGE_SIZE;
    }
    /* D1: after this batch of invalidates (reads only): front, then back. */
    s->map_batches++;
    asi_direct_session_dart_snapshot(
        s, &s->dart_batch[s->map_batches >= 2u ? 1u : 0u], 1u, s->map_batches);
    if (status != NTASI_DART_HANDOFF_OK) {
        if (mapped != 0) {
            /* R9: the unmap's invalidate covers exactly what is removed. */
            sc->range_first = base;
            sc->range_last = base + mapped - 1u;
            sc->range_pending = 1;
            (void)ntasi_dart_handoff_unmap(dart, base, mapped);
            sc->range_pending = 0;
        }
        return ASI_DIRECT_SESSION_ERR_SCANOUT;
    }
    *iova = base;
    return ASI_DIRECT_SESSION_OK;
}

int asi_direct_session_wait_swap(struct asi_direct_session *session,
                               struct asi_direct_swap_result *r,
                               uint64_t timeout_us)
{
    struct asi_direct_session *s = session;
    uint64_t deadline;
    uint32_t quiet = 0;

    if (s == NULL || r == NULL || !r->submitted)
        return ASI_DIRECT_SESSION_ERR_ARGUMENT;
    if (crash_seen(s))
        return ASI_DIRECT_SESSION_ERR_CRASHED; /* item 72: it will never come */
    deadline = now_us(s) + timeout_us;
    while (!r->completed && now_us(s) < deadline) {
        struct ntasi_asc_message message;
        int status = ntasi_rtkit_runtime_service(rtkit_of(s), &message);

        if (status < 0 || crash_seen(s))
            return crash_seen(s) ? ASI_DIRECT_SESSION_ERR_CRASHED
                                 : ASI_DIRECT_SESSION_ERR_RTKIT;
        if (status == NTASI_RTKIT_RUNTIME_APP_MESSAGE) {
            route_application(s, &message);
            quiet = 0;
        } else if (status == NTASI_RTKIT_RUNTIME_NO_MESSAGE &&
                   (++quiet >= s->config.poll_limit ||
                    s->ops.pump(s->opaque) != 0)) {
            break;
        }
        if (s->client.swap_completions != r->completions_before &&
            s->client.last_swap_id == r->swap_id) {
            r->completed = 1;
            r->complete_us = since_start(s);
        }
    }
    /* D1: the first swap's D590 (prediction part i). */
    if (r->completed && s->dart_d590.taken == 0)
        asi_direct_session_dart_snapshot(s, &s->dart_d590, 6u, s->map_batches);
    return r->completed ? ASI_DIRECT_SESSION_OK : ASI_DIRECT_SESSION_ERR_STATE;
}

/* ---- Gate record ---- */

static void put32le(uint8_t *p, size_t off, uint32_t v)
{
    p[off] = (uint8_t)v;
    p[off + 1] = (uint8_t)(v >> 8);
    p[off + 2] = (uint8_t)(v >> 16);
    p[off + 3] = (uint8_t)(v >> 24);
}

static void put64le(uint8_t *p, size_t off, uint64_t v)
{
    put32le(p, off, (uint32_t)v);
    put32le(p, off + 4, (uint32_t)(v >> 32));
}

static void put_swap(uint8_t *p, size_t off,
                     const struct asi_direct_swap_result *r)
{
    put32le(p, off + 0x00, r->swap_id);
    put32le(p, off + 0x04, (uint32_t)r->status);
    put32le(p, off + 0x08, (uint32_t)r->call_status);
    put32le(p, off + 0x0c, r->start_ret);
    put32le(p, off + 0x10, r->submit_ret);
    put32le(p, off + 0x14, r->submitted);
    put32le(p, off + 0x18, r->completed);
    put64le(p, off + 0x20, r->start_us);
    put64le(p, off + 0x28, r->submit_us);
    put64le(p, off + 0x30, r->complete_us);
}

static void put_shared(uint8_t *p, size_t off,
                       const struct ntasi_rtkit_shared_buffer *b)
{
    put64le(p, off, b->device_address);
    put32le(p, off + 8, (uint32_t)b->size);
    put32le(p, off + 12, b->cpu_address == NULL ? 1u : 0u); /* placed */
}

/*
 * Layout (little endian, offsets in hex), decoded by
 * tools/decode-apple-display-direct-session.py:
 *   000 magic, version, total size, arm, platform status, probe status,
 *       probe CPU_CONTROL, probe I2A, probe A2I            (9 x u32)
 *   024 start status, service status, service rounds, service messages
 *   034 allocations, tables; 03c allocated bytes; 044 gate us
 *   04c streams[3] x 0x28: attach, tcr, ttbr, pa width, root, invalidations,
 *       invalidate failures
 *   0c4 session present, step, status, cause, first busy slot, flags
 *       (started, crashed, serviceable, stopped early), cpu writes refused,
 *       cpu write last offset
 *   0e4 step_us[13] (u64)
 *   14c RTKit: boot step, hello version, poll attempts, rx, tx, iop power,
 *       ap power, ap acked, optional failed, inherited buffers, unexpected
 *       mgmt, last unexpected type, cpu control/status sampled, epmap rounds
 *       (15 x u32), advertised endpoints (8 x u32), last rx, last tx (u64)
 *   1b8 RTKit buffers crashlog, syslog, ioreport, oslog x 0x10 (iova, size,
 *       placed)
 *   1f8 AFK: started, stride, messages, init ack missing, errors, first
 *       error, entries, last channel, last type (9 x u32), first error
 *       payload (u64)
 *   224 remote alloc, foreign, iomfb outside wait
 *   230 dcpep: initialized, init status, init messages, init ignored,
 *       callbacks seen, declined, last declined tag, foreign, unrecognised,
 *       abandoned, channel dirty (11 x u32), init elapsed us, SET_SHMEM,
 *       first, last init payload (4 x u64), cb tag ring (8 x 4 bytes)
 *   2a4 client: start step, start status, complete, main display, boot seen,
 *       boot step, boot status, boot ok, dfb w, h, handled, unknown, last
 *       unknown, short req, short rep, last short, nested failures, swap
 *       completions, nits valid, nits, hotplug, memdesc active, piodma
 *       rejects, prop rejects (24 x u32)
 *   304 buffers mapped, buffer failures, last buffer failure
 *   310 shmem iova, shmem size (u64, u32); 31c crash ms (u32, 0 = none)
 *   320 gate 5d: ran, status, nits before, restore nits, hold D300 reports,
 *       min, last, after reports, nits after; 344 scanout iova, length (u64),
 *       width, height, stride; 360 blank swap, 398 restore swap (0x38 each:
 *       id, status, call status, start ret, submit ret, submitted,
 *       completed, pad, start/submit/complete us)
 *   3d0 system endpoint: announces, powerlog channel, mNits reports, last
 *       millinits, parse errors
 *   3e4 gate 5d powerlog: millinits before, hold reports, hold min, after
 *       reports, after last
 *   3fc syslog length; 400 syslog bytes
 */
size_t asi_direct_gate_record(const struct asi_direct_gate *gate,
                            const struct asi_direct_session *session,
                            uint8_t *out, size_t capacity)
{
    size_t total;
    size_t off;

    if (gate == NULL || out == NULL ||
        gate->syslog_length > ASI_DIRECT_GATE_SYSLOG_MAX)
        return 0;
    total = ASI_DIRECT_GATE_FIXED_SIZE + gate->syslog_length;
    if (capacity < total)
        return 0;
    memset(out, 0, total);
    put32le(out, 0x000, ASI_DIRECT_GATE_MAGIC);
    put32le(out, 0x004, ASI_DIRECT_GATE_VERSION);
    put32le(out, 0x008, (uint32_t)total);
    put32le(out, 0x00c, gate->arm);
    put32le(out, 0x010, (uint32_t)gate->platform_status);
    put32le(out, 0x014, (uint32_t)gate->probe_status);
    put32le(out, 0x018, gate->probe_cpu_control);
    put32le(out, 0x01c, gate->probe_i2a_control);
    put32le(out, 0x020, gate->probe_a2i_control);
    put32le(out, 0x024, (uint32_t)gate->start_status);
    put32le(out, 0x028, (uint32_t)gate->service_status);
    put32le(out, 0x02c, gate->service_rounds);
    put32le(out, 0x030, gate->service_messages);
    put32le(out, 0x034, gate->allocations);
    put32le(out, 0x038, gate->tables);
    put64le(out, 0x03c, gate->allocated_bytes);
    put64le(out, 0x044, gate->gate_us);
    for (unsigned i = 0; i < ASI_DIRECT_STREAM_COUNT; i++) {
        const struct asi_direct_gate_stream *g = &gate->streams[i];
        off = 0x04c + (size_t)i * 0x28u;
        put32le(out, off, (uint32_t)g->attach_status);
        put32le(out, off + 4, g->tcr);
        put32le(out, off + 8, g->ttbr);
        put32le(out, off + 12, g->pa_width);
        put64le(out, off + 16, g->root_physical);
        put32le(out, off + 24, g->invalidations);
        put32le(out, off + 28, g->invalidate_failures);
    }
    off = 0x320;
    put32le(out, off + 0x00, gate->sleep.ran);
    put32le(out, off + 0x04, (uint32_t)gate->sleep.status);
    put32le(out, off + 0x08, gate->sleep.nits_before);
    put32le(out, off + 0x0c, gate->sleep.restore_nits);
    put32le(out, off + 0x10, gate->sleep.hold_reports);
    put32le(out, off + 0x14, gate->sleep.hold_min_nits);
    put32le(out, off + 0x18, gate->sleep.hold_last_nits);
    put32le(out, off + 0x1c, gate->sleep.after_reports);
    put32le(out, off + 0x20, gate->sleep.nits_after);
    put64le(out, off + 0x24, gate->sleep.scanout.iova);
    put64le(out, off + 0x2c, gate->sleep.scanout.length);
    put32le(out, off + 0x34, gate->sleep.scanout.width);
    put32le(out, off + 0x38, gate->sleep.scanout.height);
    put32le(out, off + 0x3c, gate->sleep.scanout.stride);
    put_swap(out, 0x360, &gate->sleep.blank);
    put_swap(out, 0x398, &gate->sleep.restore);
    off = 0x3e4;
    put32le(out, off + 0x00, gate->sleep.millinits_before);
    put32le(out, off + 0x04, gate->sleep.hold_mnits_reports);
    put32le(out, off + 0x08, gate->sleep.hold_min_millinits);
    put32le(out, off + 0x0c, gate->sleep.after_mnits_reports);
    put32le(out, off + 0x10, gate->sleep.after_last_millinits);
    put32le(out, 0x3fc, gate->syslog_length);
    memcpy(out + ASI_DIRECT_GATE_FIXED_SIZE, gate->syslog, gate->syslog_length);
    if (session == NULL)
        return total;

    {
        const struct asi_direct_session *s = session;
        const struct ntasi_rtkit_runtime *rt = &s->rtkit.rtkit;
        const struct asi_dcp_dcpep_runtime *d = &s->dcpep;
        const struct asi_dcp_h17g_client *c = &s->client;

        put32le(out, 0x0c4, 1);
        put32le(out, 0x0c8, s->step);
        put32le(out, 0x0cc, (uint32_t)s->status);
        put32le(out, 0x0d0, (uint32_t)s->cause);
        put32le(out, 0x0d4, s->first_busy_slot);
        put32le(out, 0x0d8, (uint32_t)s->started | (uint32_t)s->crashed << 1 |
                                (uint32_t)s->serviceable << 2 |
                                (uint32_t)s->stopped_early << 3);
        put32le(out, 0x0dc, s->cpu_writes_refused);
        put32le(out, 0x0e0, s->cpu_write_last_offset);
        for (unsigned i = 0; i <= ASI_DIRECT_STEP_RUNNING; i++)
            put64le(out, 0x0e4 + (size_t)i * 8u, s->step_us[i]);

        off = 0x14c;
        put32le(out, off + 0x00, rt->boot_step);
        put32le(out, off + 0x04, rt->hello_version);
        put32le(out, off + 0x08, rt->poll_attempts);
        put32le(out, off + 0x0c, rt->messages_received);
        put32le(out, off + 0x10, rt->messages_sent);
        put32le(out, off + 0x14, (uint32_t)rt->iop_power);
        put32le(out, off + 0x18, (uint32_t)rt->ap_power);
        put32le(out, off + 0x1c, rt->ap_power_acked ? 1u : 0u);
        put32le(out, off + 0x20, rt->optional_endpoints_failed);
        put32le(out, off + 0x24, rt->inherited_buffers);
        put32le(out, off + 0x28, rt->unexpected_mgmt_messages);
        put32le(out, off + 0x2c, rt->last_unexpected_mgmt_type);
        put32le(out, off + 0x30, rt->cpu_control_before_start);
        put32le(out, off + 0x34, rt->cpu_status_before_start);
        put32le(out, off + 0x38, rt->epmap_rounds);
        for (unsigned i = 0; i < 8u && i < NTASI_RTKIT_ENDPOINT_BITMAP_WORDS;
             i++)
            put32le(out, off + 0x3c + (size_t)i * 4u,
                    rt->advertised_endpoints[i]);
        put64le(out, off + 0x5c, rt->last_rx_payload);
        put64le(out, off + 0x64, rt->last_tx_payload);
        put_shared(out, 0x1b8, &rt->crashlog);
        put_shared(out, 0x1c8, &rt->syslog);
        put_shared(out, 0x1d8, &rt->ioreport);
        put_shared(out, 0x1e8, &rt->oslog);

        off = 0x1f8;
        put32le(out, off + 0x00, s->afk_started);
        put32le(out, off + 0x04, (uint32_t)s->afk_stride_blocks * 0x40u);
        put32le(out, off + 0x08, s->afk_messages);
        put32le(out, off + 0x0c, s->afk_init_ack_missing);
        put32le(out, off + 0x10, s->afk_errors);
        put32le(out, off + 0x14, (uint32_t)s->afk_first_error);
        put32le(out, off + 0x18, s->afk_entries);
        put32le(out, off + 0x1c, s->afk_last_channel);
        put32le(out, off + 0x20, s->afk_last_type);
        put64le(out, off + 0x24, s->afk_first_error_payload);
        put32le(out, 0x224, s->remote_alloc_messages);
        put32le(out, 0x228, s->foreign_messages);
        put32le(out, 0x22c, s->iomfb_messages_outside_wait);

        off = 0x230;
        put32le(out, off + 0x00, d->initialized);
        put32le(out, off + 0x04, (uint32_t)d->init_core_status);
        put32le(out, off + 0x08, d->init_message_count);
        put32le(out, off + 0x0c, d->init_ignored_messages);
        put32le(out, off + 0x10, d->callbacks_seen);
        put32le(out, off + 0x14, d->callbacks_declined);
        memcpy(out + off + 0x18, d->last_declined_tag, 4);
        put32le(out, off + 0x1c, d->foreign_messages);
        put32le(out, off + 0x20, d->unrecognised_messages);
        put32le(out, off + 0x24, d->deadline_abandoned_calls);
        put32le(out, off + 0x28, d->channel_dirty);
        put64le(out, off + 0x2c, d->init_elapsed_us);
        put64le(out, off + 0x34, d->init_set_shmem_payload);
        put64le(out, off + 0x3c, d->init_first_payload);
        put64le(out, off + 0x44, d->init_last_payload);
        memcpy(out + off + 0x4c, d->cb_tag_ring, sizeof(d->cb_tag_ring));

        off = 0x2a4;
        put32le(out, off + 0x00, c->start_step);
        put32le(out, off + 0x04, (uint32_t)c->start_status);
        put32le(out, off + 0x08, c->start_complete);
        put32le(out, off + 0x0c, c->is_main_display);
        put32le(out, off + 0x10, c->boot_seen);
        put32le(out, off + 0x14, c->boot_step);
        put32le(out, off + 0x18, (uint32_t)c->boot_status);
        put32le(out, off + 0x1c, c->boot_ok);
        put32le(out, off + 0x20, c->dfb_width);
        put32le(out, off + 0x24, c->dfb_height);
        put32le(out, off + 0x28, c->callbacks_handled);
        put32le(out, off + 0x2c, c->callbacks_unknown);
        put32le(out, off + 0x30, c->last_unknown);
        put32le(out, off + 0x34, c->short_requests);
        put32le(out, off + 0x38, c->short_replies);
        put32le(out, off + 0x3c, c->last_short);
        put32le(out, off + 0x40, c->nested_failures);
        put32le(out, off + 0x44, c->swap_completions);
        put32le(out, off + 0x48, c->nits_valid);
        put32le(out, off + 0x4c, c->reported_nits);
        put32le(out, off + 0x50, c->hotplug_events);
        put32le(out, off + 0x54, c->memdesc_active);
        put32le(out, off + 0x58, c->piodma_rejects);
        put32le(out, off + 0x5c, c->prop_rejects);
        put32le(out, 0x304, s->buffers_mapped);
        put32le(out, 0x308, s->buffer_failures);
        put32le(out, 0x30c, (uint32_t)s->last_buffer_failure);
        put32le(out, 0x3d0, s->sys_announces);
        put32le(out, 0x3d4, s->powerlog_channel);
        put32le(out, 0x3d8, s->mnits_reports);
        put32le(out, 0x3dc, s->last_millinits);
        put32le(out, 0x3e0, s->sys_parse_errors);
        put64le(out, 0x310, s->shmem.device_address);
        put32le(out, 0x318, (uint32_t)s->shmem.size);
        /* Item 72: when the DCP crashed, ms from the session start. */
        put32le(out, 0x31c, s->crash_us == 0 ? 0u
                            : (uint32_t)((s->crash_us + 999u) / 1000u));
    }
    return total;
}

int asi_direct_gate_check_probe_ex(const struct asi_dcp_board_config *board,
                                 const struct asi_direct_probe_result *probe,
                                 uint64_t root_physical[ASI_DIRECT_STREAM_COUNT])
{
    const uint32_t empty = NTASI_ASC_MBOX_CONTROL_EMPTY;
    const uint32_t full = NTASI_ASC_MBOX_CONTROL_FULL;
    uint32_t seen = 0;

    if (board == NULL)
        board = &asi_dcp_board_j813;
    if (probe == NULL || root_physical == NULL || !probe->armed ||
        probe->status != ASI_DIRECT_OK || !probe->registers_read ||
        (probe->asc_cpu_control & ASI_J813_ASC_CPU_CONTROL_RUN) == 0 ||
        (!board->asc_v8_postoffice &&
         ((probe->mbox_a2i_control & (empty | full)) != empty ||
          (probe->mbox_i2a_control & (empty | full)) != empty)))
        return ASI_DIRECT_GATE_ERR_PROBE;
    for (unsigned i = 0; i < ASI_DIRECT_PROBE_STREAMS; i++) {
        const struct asi_direct_probe_stream *ps = &probe->streams[i];
        unsigned stream;

        if (ps->dart_role == ASI_DIRECT_DCP_DART ||
            ps->dart_role == ASI_DIRECT_DISP0_DART) {
            if (ps->dart_role == ASI_DIRECT_DCP_DART &&
                ps->sid == board->sid_dcp)
                stream = ASI_DIRECT_STREAM_DCP;
            else if (ps->dart_role == ASI_DIRECT_DISP0_DART &&
                     ps->sid == board->sid_piodma)
                stream = ASI_DIRECT_STREAM_PIODMA;
            else if (ps->dart_role == ASI_DIRECT_DISP0_DART &&
                     ps->sid == board->sid_scanout)
                stream = ASI_DIRECT_STREAM_SCANOUT;
            else
                return ASI_DIRECT_GATE_ERR_PROBE;
        } else if (ps->dart_role == 0u &&
                   board->sid_dcp != board->sid_scanout &&
                   board->sid_dcp != board->sid_piodma &&
                   board->sid_piodma != board->sid_scanout) {
            if (ps->sid == board->sid_dcp)
                stream = ASI_DIRECT_STREAM_DCP;
            else if (ps->sid == board->sid_piodma)
                stream = ASI_DIRECT_STREAM_PIODMA;
            else if (ps->sid == board->sid_scanout)
                stream = ASI_DIRECT_STREAM_SCANOUT;
            else
                return ASI_DIRECT_GATE_ERR_PROBE;
        } else {
            return ASI_DIRECT_GATE_ERR_PROBE;
        }
        if ((seen >> stream) & 1u || ps->attach_status != 0 || !ps->walked ||
            ps->walk_status != ASI_DIRECT_OK || ps->os_ram_pages != 0 ||
            ps->root_physical == 0)
            return ASI_DIRECT_GATE_ERR_PROBE;
        seen |= 1u << stream;
        root_physical[stream] = ps->root_physical;
    }
    return seen == 7u ? ASI_DIRECT_GATE_OK : ASI_DIRECT_GATE_ERR_PROBE;
}

int asi_direct_gate_check_probe(const struct asi_direct_probe_result *probe,
                              uint64_t root_physical[ASI_DIRECT_STREAM_COUNT])
{
    return asi_direct_gate_check_probe_ex(&asi_dcp_board_j813, probe,
                                        root_physical);
}

int asi_direct_gate_observe(struct asi_direct_session *session,
                          struct asi_direct_gate *gate, uint64_t duration_us)
{
    uint64_t until;

    if (session == NULL || gate == NULL || !session->serviceable)
        return ASI_DIRECT_SESSION_ERR_STATE;
    until = now_us(session) + duration_us;
    while (now_us(session) < until) {
        uint32_t handled = 0;

        gate->service_status =
            asi_direct_session_service(session, 64, &handled);
        gate->service_rounds++;
        gate->service_messages += handled;
        if (gate->service_status != ASI_DIRECT_SESSION_OK)
            return gate->service_status;
        if (handled == 0)
            (void)session->ops.pump(session->opaque);
    }
    return ASI_DIRECT_SESSION_OK;
}

/* Serve the mailbox for `duration_us`; reports land in session->window. */
static int sleep_watch(struct asi_direct_session *s, struct asi_direct_gate *g,
                       uint64_t duration_us)
{
    uint64_t until = now_us(s) + duration_us;

    while (now_us(s) < until) {
        uint32_t handled = 0;

        g->service_status = asi_direct_session_service(s, 64, &handled);
        g->service_rounds++;
        g->service_messages += handled;
        if (g->service_status != ASI_DIRECT_SESSION_OK)
            return g->service_status;
        if (handled == 0)
            (void)s->ops.pump(s->opaque);
    }
    return ASI_DIRECT_SESSION_OK;
}

static int sleep_end(struct asi_direct_session *s, struct asi_direct_gate *g,
                     int status)
{
    s->window = NULL;
    g->sleep.status = status;
    return status;
}

int asi_direct_gate_screen_sleep(struct asi_direct_session *session,
                               struct asi_direct_gate *gate,
                               const struct asi_direct_scanout *scanout)
{
    struct asi_direct_session *s = session;
    struct asi_direct_report_window hold, after;
    uint32_t nits;
    int status;

    if (s == NULL || gate == NULL || scanout == NULL)
        return ASI_DIRECT_SESSION_ERR_ARGUMENT;
    memset(&gate->sleep, 0, sizeof(gate->sleep));
    gate->sleep.ran = 1;
    gate->sleep.scanout = *scanout;
    if (!s->started)
        return sleep_end(s, gate, ASI_DIRECT_SESSION_ERR_STATE);

    /* The level the firmware runs at now (item 21). */
    s->window = NULL;
    status = sleep_watch(s, gate, ASI_DIRECT_GATE_BEFORE_BLANK_US);
    if (status != ASI_DIRECT_SESSION_OK)
        return sleep_end(s, gate, status);
    gate->sleep.nits_before = s->client.nits_valid ? s->client.reported_nits : 0;
    gate->sleep.millinits_before = s->mnits_reports ? s->last_millinits : 0;
    nits = gate->sleep.nits_before;
    if (nits == 0 && gate->sleep.millinits_before != 0)
        nits = gate->sleep.millinits_before / 1000u;
    if (nits == 0)
        nits = ASI_DIRECT_RESTORE_DEFAULT_NITS;
    if (nits > s->board->panel_max_nits)
        nits = s->board->panel_max_nits;
    gate->sleep.restore_nits = nits;

    /* Blank window: from the blank's A406 to the end of the hold. */
    hold = (struct asi_direct_report_window){
        &gate->sleep.hold_reports, &gate->sleep.hold_min_nits,
        &gate->sleep.hold_last_nits, &gate->sleep.hold_mnits_reports,
        &gate->sleep.hold_min_millinits, NULL};
    s->window = &hold;
    status = asi_direct_session_blank(s, &gate->sleep.blank);
    if (status != ASI_DIRECT_SESSION_OK)
        return sleep_end(s, gate, status);
    (void)asi_direct_session_wait_swap(s, &gate->sleep.blank,
                                     ASI_DIRECT_SWAP_COMPLETE_US);
    status = sleep_watch(s, gate, ASI_DIRECT_GATE_HOLD_US);
    if (status != ASI_DIRECT_SESSION_OK)
        return sleep_end(s, gate, status);

    /* Restore window: from the restore's A406 to the end of the watch. */
    after = (struct asi_direct_report_window){
        &gate->sleep.after_reports, NULL, &gate->sleep.nits_after,
        &gate->sleep.after_mnits_reports, NULL,
        &gate->sleep.after_last_millinits};
    s->window = &after;
    status = asi_direct_session_present_scanout(s, scanout, nits,
                                              &gate->sleep.restore);
    if (status != ASI_DIRECT_SESSION_OK)
        return sleep_end(s, gate, status);
    (void)asi_direct_session_wait_swap(s, &gate->sleep.restore,
                                     ASI_DIRECT_SWAP_COMPLETE_US);
    status = sleep_watch(s, gate, ASI_DIRECT_GATE_WATCH_US);
    return sleep_end(s, gate, status);
}

/* ---- Gate 6 owner ---- */

static uint32_t current_level(const struct asi_direct_session *s)
{
    uint32_t nits = 0;

    if (s->client.nits_valid)
        nits = s->client.reported_nits;
    if (nits == 0 && s->mnits_reports != 0)
        nits = s->last_millinits / 1000u;
    if (nits == 0)
        nits = ASI_DIRECT_RESTORE_DEFAULT_NITS;
    return nits > s->board->panel_max_nits ? s->board->panel_max_nits : nits;
}

int asi_direct_owner_init(struct asi_direct_owner *o, struct asi_direct_session *s,
                        struct asi_direct_gate *g,
                        const struct asi_direct_scanout *scanout)
{
    if (o == NULL || s == NULL || g == NULL || scanout == NULL)
        return ASI_DIRECT_SESSION_ERR_ARGUMENT;
    if (!s->started)
        return ASI_DIRECT_SESSION_ERR_STATE;
    memset(o, 0, sizeof(*o));
    memset(&g->sleep, 0, sizeof(g->sleep));
    o->panel_on = 1;
    o->scanout = *scanout;
    o->saved_nits = current_level(s);
    g->sleep.ran = 1;
    g->sleep.scanout = *scanout;
    o->off_window = (struct asi_direct_report_window){
        &g->sleep.hold_reports, &g->sleep.hold_min_nits,
        &g->sleep.hold_last_nits, &g->sleep.hold_mnits_reports,
        &g->sleep.hold_min_millinits, NULL};
    o->on_window = (struct asi_direct_report_window){
        &g->sleep.after_reports, NULL, &g->sleep.nits_after,
        &g->sleep.after_mnits_reports, NULL, &g->sleep.after_last_millinits};
    s->window = &o->on_window;
    o->late_seen = s->late_submits_accepted;
    /* D1: the baseline, before anything of the owner reaches a DART. */
    asi_direct_session_dart_snapshot(s, &s->dart_baseline, 3u, 0);
    return ASI_DIRECT_SESSION_OK;
}

static int flip_wait(struct asi_direct_owner *o, struct asi_direct_session *s);
static struct asi_direct_rect rect_full(const struct asi_direct_scanout *b);
static void note_failure(struct asi_direct_owner *o, struct asi_direct_session *s,
                         uint32_t kind, const struct asi_direct_swap_result *r);


static int s2r_wait_d572(struct asi_direct_session *s, uint64_t timeout_us)
{
    uint64_t deadline = now_us(s) + timeout_us;

    while (!s->s2r_d572_seen) {
        uint32_t handled = 0;
        int st = asi_direct_session_service(s, 32u, &handled);
        if (st != ASI_DIRECT_SESSION_OK)
            return st;
        if (s->s2r_d572_seen)
            return ASI_DIRECT_SESSION_OK;
        if (now_us(s) >= deadline)
            return ASI_DIRECT_SESSION_ERR_POWER;
        if (handled == 0 && s->ops.pump != NULL) {
            if (s->ops.pump(s->opaque) != 0)
                return ASI_DIRECT_SESSION_ERR_POWER;
        }
    }
    return ASI_DIRECT_SESSION_OK;
}

static void s2r_drain_us(struct asi_direct_session *s, uint64_t duration_us)
{
    uint64_t deadline = now_us(s) + duration_us;

    while (now_us(s) < deadline) {
        uint32_t handled = 0;
        if (asi_direct_session_service(s, 16u, &handled) !=
            ASI_DIRECT_SESSION_OK)
            break;
        if (handled == 0 && s->ops.pump != NULL) {
            if (s->ops.pump(s->opaque) != 0)
                break;
        }
    }
}

/* Service pending firmware callbacks until the mailbox has stayed quiet for
 * quiet_us (bounded by max_us), mirroring Linux dcp.c's iomfb_channels_idle
 * settle before A550 and before RTKit idle. */
static void s2r_drain_quiet_us(struct asi_direct_session *s,
                               uint64_t quiet_us,
                               uint64_t max_us)
{
    uint64_t start = now_us(s);
    uint64_t max_deadline = start + max_us;
    uint64_t quiet_since = start;

    for (;;) {
        uint32_t handled = 0;
        uint64_t t;
        if (asi_direct_session_service(s, 32u, &handled) !=
            ASI_DIRECT_SESSION_OK)
            break;
        t = now_us(s);
        if (handled != 0) {
            quiet_since = t;
            if (t >= max_deadline)
                break;
            continue;
        }
        if (t - quiet_since >= quiet_us || t >= max_deadline)
            break;
        if (s->ops.pump != NULL) {
            if (s->ops.pump(s->opaque) != 0)
                break;
        }
    }
}

static void s2r_route_app_cb(void *opaque,
                             const struct ntasi_asc_message *message)
{
    struct asi_direct_session *s = opaque;
    if (s != NULL && message != NULL)
        route_application(s, message);
}

int asi_direct_session_s2r_suspend(struct asi_direct_session *s)
{
    int status;
    bool display_off = false;

    if (s == NULL || s->ops.s2r_power_down == NULL)
        return ASI_DIRECT_SESSION_ERR_ARGUMENT;
    if (!s->started || s->crashed)
        return ASI_DIRECT_SESSION_ERR_STATE;
    if (s->s2r_state == ASI_DIRECT_S2R_DOMAINS_OFF)
        return ASI_DIRECT_SESSION_OK;
    if (s->s2r_state == ASI_DIRECT_S2R_FAULTED)
        return ASI_DIRECT_SESSION_ERR_STATE;

    if (s->s2r_state == ASI_DIRECT_S2R_REFUSED_OFF) {
        if (s->config.s2r_panel_off_only)
            return ASI_DIRECT_SESSION_OK;
        /* Display is already off from a previous refused idle; do not issue a
         * second set_power_state(0) whose D572 may never arrive (Linux dcp.c). */
        display_off = true;
        goto display_is_off;
    }

    s->s2r_d572_seen = 0;
    s->s2r_d572_on = 0xffffffffu;
    s->s2r_534_failed = 0;

    /* Step 1: A464(0) -> A539 x2 -> A537(1) -> A539 -> A462 -> A534(0) in-band */
    s->s2r_last_step = 1;
    
    s->dcpep.call_deadline_us = now_us(s) + 1500000ull;
    status = asi_dcp_h17g_client_s2r_power(&s->client, false, true, false);
    s->dcpep.call_deadline_us = 0;
    if (status != ASI_DCP_H17G_CLIENT_OK || s->crashed) {
        s->s2r_last_status = status;
        s->s2r_state = ASI_DIRECT_S2R_FAULTED;
        return ASI_DIRECT_SESSION_ERR_CLIENT;
    }

    /* Step 2: Wait for D572(0) callback (disables dart-disp0 streams) */
    s->s2r_last_step = 2;
    
    status = s2r_wait_d572(s, 1500000ull);
    if (status != ASI_DIRECT_SESSION_OK) {
        s->s2r_last_status = status;
        s->s2r_state = ASI_DIRECT_S2R_FAULTED;
        return status;
    }
    display_off = true;

    if (s->config.s2r_panel_off_only) {
        /* Panel + TCON are powered down and dart-disp0 streams disabled via
         * A534(0)/D572(0). Keep DCP firmware and DISP PMGR domains alive on
         * SoCs where Linux dcp.c sets hw.s2r=false and pmp_report_disp is
         * always-on (T6031), preserving live PMP DVFS and full GPU BW. */
        s2r_drain_quiet_us(s, 5000ull, 100000ull);
        s->s2r_state = ASI_DIRECT_S2R_REFUSED_OFF;
        s->s2r_suspends++;
        s->s2r_last_step = 6;
        s->s2r_last_status = ASI_DIRECT_SESSION_OK;
        return ASI_DIRECT_SESSION_OK;
    }

display_is_off:
    /* Step 3: drain post-D572 callbacks until quiet, then A550 release (0xaaaa0000) */
    s2r_drain_quiet_us(s, 5000ull, 100000ull);
    s->s2r_last_step = 3;
    
    s->dcpep.call_deadline_us = now_us(s) + 1000000ull;
    status = asi_dcp_h17g_client_s2r_release(&s->client);
    s->dcpep.call_deadline_us = 0;
    if (status != ASI_DCP_H17G_CLIENT_OK || s->crashed) {
        s->s2r_last_status = status;
        if (display_off && !s->crashed) {
            s->s2r_state = ASI_DIRECT_S2R_REFUSED_OFF;
            return ASI_DIRECT_SESSION_OK;
        }
        s->s2r_state = ASI_DIRECT_S2R_FAULTED;
        return ASI_DIRECT_SESSION_ERR_CLIENT;
    }

    /* Step 4: drain post-A550 callbacks (including D575/OSLog echoes) until quiet,
     * then RTKit AP+IOP IDLE (0x201) with live callback servicing and 1x retry
     * after 30 ms (matching Linux dcp.c:dcp_s2r_quiesce). */
    s2r_drain_quiet_us(s, 5000ull, 100000ull);
    s->s2r_last_step = 4;

    status = ntasi_rtkit_runtime_idle_with_handler(
        &s->rtkit.rtkit, session_rtkit_now_us, s, now_us(s) + 1500000ull,
        s2r_route_app_cb, s);
    if (status != NTASI_RTKIT_RUNTIME_OK && !s->crashed) {
        s2r_drain_us(s, 30000ull);
        status = ntasi_rtkit_runtime_idle_with_handler(
            &s->rtkit.rtkit, session_rtkit_now_us, s, now_us(s) + 1500000ull,
            s2r_route_app_cb, s);
    }
    if (status != NTASI_RTKIT_RUNTIME_OK || s->crashed) {
        s->s2r_last_status = status;
        if (!s->crashed) {
            /* Linux dcp_s2r_idle_undo: restore AP_PWR_STATE=ON and leave DCP
             * running with the panel off; never hard-stop a live DCP. */
            (void)ntasi_rtkit_runtime_ap_power_on_bounded(
                &s->rtkit.rtkit, session_rtkit_now_us, s,
                now_us(s) + 500000ull, s2r_route_app_cb, s);
            s->serviceable = 1;
            s->s2r_state = ASI_DIRECT_S2R_REFUSED_OFF;
            return ASI_DIRECT_SESSION_OK;
        }
        s->s2r_state = ASI_DIRECT_S2R_FAULTED;
        return ASI_DIRECT_SESSION_ERR_RTKIT;
    }
    s->serviceable = 0;
    s->s2r_state = ASI_DIRECT_S2R_IDLE_OR_STOPPED;

    /* Step 5: CPU stop (x2), dart-dcp disable+flush+ps-wr-dis clear, PMGR domains off */
    s->s2r_last_step = 5;
    
    status = s->ops.s2r_power_down(s->opaque);
    if (status != 0) {
        s->s2r_last_status = status;
        /* Attempt rollback: power domains back on if we can */
        if (s->ops.s2r_power_up != NULL) {
            (void)s->ops.s2r_power_up(s->opaque);
        }
        s->s2r_state = ASI_DIRECT_S2R_FAULTED;
        return ASI_DIRECT_SESSION_ERR_POWER;
    }

    s->s2r_state = ASI_DIRECT_S2R_DOMAINS_OFF;
    s->s2r_suspends++;
    s->s2r_last_step = 6;
    s->s2r_last_status = ASI_DIRECT_SESSION_OK;
    return ASI_DIRECT_SESSION_OK;
}

int asi_direct_session_s2r_resume(struct asi_direct_session *s)
{
    int status;
    int oob_failed = 0;
    bool was_refused_off = false;

    if (s == NULL || s->ops.s2r_power_up == NULL)
        return ASI_DIRECT_SESSION_ERR_ARGUMENT;
    if (s->s2r_state == ASI_DIRECT_S2R_RUNNING)
        return ASI_DIRECT_SESSION_OK;
    if (s->s2r_state == ASI_DIRECT_S2R_REFUSED_OFF) {
        /* Firmware stayed running after a refused idle: skip domain power-up
         * and warm restart, and light the display directly via Step 13-14. */
        was_refused_off = true;
        s->serviceable = 1;
        s2r_drain_us(s, 5000ull);
        goto power_display_on;
    }
    if (s->s2r_state == ASI_DIRECT_S2R_FAULTED ||
        s->s2r_state == ASI_DIRECT_S2R_IDLE_OR_STOPPED) {
        /* Clean power-down before recovery so IRQ/CPU/DART/PMGR are quiescent */
        if (s->ops.s2r_power_down != NULL) {
            status = s->ops.s2r_power_down(s->opaque);
            if (status != 0) {
                s->s2r_last_status = status;
                s->s2r_state = ASI_DIRECT_S2R_FAULTED;
                return ASI_DIRECT_SESSION_ERR_POWER;
            }
        }
        s->s2r_state = ASI_DIRECT_S2R_DOMAINS_OFF;
    }

    /* Step 11: PMGR domains on, ps-wr-dis set, dart-dcp streams on */
    s->s2r_last_step = 11;
    status = s->ops.s2r_power_up(s->opaque);
    if (status != 0) {
        s->s2r_last_status = status;
        s->s2r_state = ASI_DIRECT_S2R_FAULTED;
        return ASI_DIRECT_SESSION_ERR_POWER;
    }
    s->s2r_state = ASI_DIRECT_S2R_IDLE_OR_STOPPED;

    /* The surfaces freed while the domains were off, before the firmware
     * runs and before D572(1) enables the scanout stream. */
    status = scanout_flush_dark(s);
    if (status != 0) {
        s->s2r_last_status = status;
        s->s2r_state = ASI_DIRECT_S2R_FAULTED;
        return ASI_DIRECT_SESSION_ERR_DART;
    }

    /* Step 12: Warm RTKit boot (CPU_CONTROL=RUN, HELLO, warm EPMAP, IOP/AP ON)
     * under a 3.0 s wall-clock deadline matching Steps 13-14. */
    s->s2r_last_step = 12;
    status = ntasi_rtkit_runtime_warm_restart_bounded(
        &s->rtkit.rtkit, session_rtkit_now_us, s, now_us(s) + 3000000ull);
    if (status != NTASI_RTKIT_RUNTIME_OK || s->crashed) {
        s->s2r_last_status = status;
        s->s2r_state = ASI_DIRECT_S2R_FAULTED;
        return ASI_DIRECT_SESSION_ERR_RTKIT;
    }
    s->serviceable = 1;

    /* Settle 5 ms after warm RTKit boot to drain any post-boot messages. */
    s2r_drain_us(s, 5000ull);

power_display_on:
    /* Step 13: set_power_state(1) (A464..A534(1) OOB, with in-band fallback) */
    s->s2r_d572_seen = 0;
    s->s2r_d572_on = 0xffffffffu;
    s->s2r_last_call_idx = 0;
    s->s2r_last_dcpep_status = 0;
    s->s2r_last_step = 13;
    s->dcpep.call_quiet_poll_limit = 300000u;
    s->dcpep.call_deadline_us = now_us(s) + 3000000ull;
    status = asi_dcp_h17g_client_s2r_power(&s->client, true, true, true);
    s->dcpep.call_deadline_us = 0;
    
    /* Scope in-band A534(1) fallback strictly to OOBCMD A534(1) failure */
    if (s->s2r_last_call_idx == 7u &&
        (status != ASI_DCP_H17G_CLIENT_OK || s->crashed)) {
        oob_failed = 1;
        s->s2r_534_failed = 1;
    }
    
    if (oob_failed && !s->crashed) {
        /* A464..A462 succeeded, OOBCMD A534(1) failed -> try in-band A534(1). */
        s->dcpep.channel_dirty = 0;
        s->dcpep.call_deadline_us = now_us(s) + 3000000ull;
        status = asi_dcp_h17g_client_s2r_power(&s->client, true, false, false);
        s->dcpep.call_deadline_us = 0;
    }
    s->dcpep.call_quiet_poll_limit = 0;
    if (status != ASI_DCP_H17G_CLIENT_OK || s->crashed) {
        /* Pack (crashed << 24) | (call_idx << 16) | (dcpep_status & 0xFFFF). */
        s->s2r_last_status = (int32_t)(((uint32_t)(s->crashed ? 1u : 0u) << 24) |
                                       (s->s2r_last_call_idx << 16) |
                                       ((uint32_t)s->s2r_last_dcpep_status & 0xffffu));
        s->s2r_state = ASI_DIRECT_S2R_FAULTED;
        return ASI_DIRECT_SESSION_ERR_CLIENT;
    }

    /* Step 14: Wait for D572(1) callback (re-enables dart-disp0 streams) */
    s->s2r_last_step = 14;
    status = s2r_wait_d572(s, 1500000ull);
    if (status != ASI_DIRECT_SESSION_OK) {
        s->s2r_last_status = status;
        s->s2r_state = ASI_DIRECT_S2R_FAULTED;
        return status;
    }

    s->s2r_state = ASI_DIRECT_S2R_RUNNING;
    if (!was_refused_off || s->config.s2r_panel_off_only)
        s->s2r_resumes++;
    s->s2r_last_step = 15;
    s->s2r_last_status = ASI_DIRECT_SESSION_OK;
    return ASI_DIRECT_SESSION_OK;
}

int asi_direct_owner_panel_power(struct asi_direct_owner *o,
                               struct asi_direct_session *s,
                               struct asi_direct_gate *g, int on)
{
    int status;

    if (s != NULL && s->scanout_opaque != NULL)
        return ASI_DIRECT_SESSION_ERR_BUSY; /* exclusive external scanout */
    if (o == NULL || s == NULL || g == NULL)
        return ASI_DIRECT_SESSION_ERR_ARGUMENT;
    if (on)
        o->d0_requests++;
    else
        o->d3_requests++;
    if (!s->started) {
        o->last_status = ASI_DIRECT_SESSION_ERR_STATE;
        return o->last_status;
    }
    /* Item 73: after a late-accepted A408 the panel may not be what the
     * owner thinks, so the request is carried out, not skipped. Likewise, if
     * a prior S2R suspend faulted while panel_on stayed 1, never skip wake. */
    if ((on != 0) == (o->panel_on != 0) &&
        o->late_seen == s->late_submits_accepted &&
        (!on || s->s2r_state == ASI_DIRECT_S2R_RUNNING)) {
        o->redundant_requests++;
        return ASI_DIRECT_SESSION_OK;
    }
    if (o->flip.enabled) {
        status = flip_wait(o, s);
        if (status != ASI_DIRECT_SESSION_OK) {
            o->last_status = status;
            return status;
        }
    }
    if (!on) {
        uint32_t level = current_level(s);

        /* A new cycle: the off window collects what the firmware reports
         * from the blank on (item 34 saves the level first). */
        g->sleep.nits_before = s->client.nits_valid ? s->client.reported_nits : 0;
        g->sleep.millinits_before = s->mnits_reports ? s->last_millinits : 0;
        g->sleep.restore_nits = level;
        g->sleep.hold_reports = g->sleep.hold_min_nits = 0;
        g->sleep.hold_last_nits = 0;
        g->sleep.hold_mnits_reports = g->sleep.hold_min_millinits = 0;
        s->window = &o->off_window;
        if (s->ops.s2r_power_down != NULL && s->ops.s2r_power_up != NULL) {
            status = asi_direct_session_s2r_suspend(s);
            if (status != ASI_DIRECT_SESSION_OK) {
                s->window = &o->on_window;
                o->blank_failures++;
                o->last_status = status;
                /* State machine is FAULTED - do not proceed with panel off */
                return status;
            }
        } else {
            status = asi_direct_session_blank(s, &g->sleep.blank);
            if (status != ASI_DIRECT_SESSION_OK) {
                note_failure(o, s, ASI_DIRECT_FAILURE_POWER, &g->sleep.blank);
                s->window = &o->on_window;
                o->blank_failures++;
                o->last_status = status;
                return status;
            }
            (void)asi_direct_session_wait_swap(s, &g->sleep.blank,
                                             ASI_DIRECT_SWAP_COMPLETE_US);
        }
        o->saved_nits = level;
        o->panel_on = 0;
        o->blanks++;
    } else {
        g->sleep.after_reports = g->sleep.nits_after = 0;
        g->sleep.after_mnits_reports = g->sleep.after_last_millinits = 0;
        s->window = &o->on_window;
        if (s->s2r_state == ASI_DIRECT_S2R_DOMAINS_OFF ||
            s->s2r_state == ASI_DIRECT_S2R_IDLE_OR_STOPPED ||
            s->s2r_state == ASI_DIRECT_S2R_REFUSED_OFF ||
            s->s2r_state == ASI_DIRECT_S2R_FAULTED) {
            status = asi_direct_session_s2r_resume(s);
            if (status != ASI_DIRECT_SESSION_OK) {
                s->window = &o->off_window;
                o->restore_failures++;
                o->last_status = status;
                return status;
            }
        }
        status = asi_direct_session_present_scanout(
            s, o->surface_attached ? &o->surface : &o->scanout, o->saved_nits,
            &g->sleep.restore);
        if (status != ASI_DIRECT_SESSION_OK) {
            note_failure(o, s, ASI_DIRECT_FAILURE_POWER, &g->sleep.restore);
            s->window = &o->off_window;
            o->restore_failures++;
            o->last_status = status;
            return status;
        }
        (void)asi_direct_session_wait_swap(s, &g->sleep.restore,
                                         ASI_DIRECT_SWAP_COMPLETE_US);
        o->panel_on = 1;
        o->restores++;
    }
    o->last_change_us = since_start(s);
    o->last_status = ASI_DIRECT_SESSION_OK;
    o->late_seen = s->late_submits_accepted;
    return ASI_DIRECT_SESSION_OK;
}

int asi_direct_owner_cold_restarted(struct asi_direct_owner *o,
                                    struct asi_direct_session *s,
                                    const struct asi_direct_scanout *boot)
{
    int was_on;

    if (o == NULL || s == NULL)
        return ASI_DIRECT_SESSION_ERR_ARGUMENT;
    if (!s->started)
        return ASI_DIRECT_SESSION_ERR_STATE;
    if (boot != NULL)
        o->scanout = *boot; /* C18 */
    if (o->flip.in_flight) {
        struct asi_direct_flip *f = &o->flip;

        f->in_flight = 0;
        memset(&f->pending, 0, sizeof(f->pending));
        f->front = f->target;
        o->surface = f->buffer[f->front];
        o->surface_physical = f->physical[f->front];
    }
    was_on = o->panel_on != 0;
    /* C12: off, so the next D0 is carried out, not skipped as redundant. */
    o->panel_on = 0;
    o->late_seen = s->late_submits_accepted;
    return was_on;
}

int asi_direct_owner_attach_surface(struct asi_direct_owner *o,
                                  struct asi_direct_session *s,
                                  struct asi_direct_gate *g, uint64_t physical,
                                  uint32_t width, uint32_t height,
                                  uint32_t stride)
{
    return asi_direct_owner_attach_surfaces(o, s, g, physical, 0, 0, width,
                                          height, stride);
}

int asi_direct_owner_attach_surfaces(struct asi_direct_owner *o,
                                   struct asi_direct_session *s,
                                   struct asi_direct_gate *g, uint64_t physical,
                                   uint64_t back_physical,
                                   uint64_t back_length, uint32_t width,
                                   uint32_t height, uint32_t stride)
{
    struct asi_direct_scanout surface;
    uint64_t length;
    int status;

    (void)g;
    if (s != NULL && s->scanout_opaque != NULL)
        return ASI_DIRECT_SESSION_ERR_BUSY; /* exclusive external scanout */
    if (o == NULL || s == NULL)
        return ASI_DIRECT_SESSION_ERR_ARGUMENT;
    /* Item 77: after a crash, no DART write and no swap. */
    if (crash_seen(s)) {
        o->attach_status = ASI_DIRECT_SESSION_ERR_CRASHED;
        return o->attach_status;
    }
    memset(&surface, 0, sizeof(surface));
    {
        uint64_t bytes = (uint64_t)stride * height;
        length = (bytes + ASI_DIRECT_SESSION_PAGE_SIZE - 1u) &
                 ~(uint64_t)(ASI_DIRECT_SESSION_PAGE_SIZE - 1u);
    }
    /* Item 37: the DCP's own DFB size, 4-byte pixels, 64-byte stride. */
    if (width == 0 || height == 0 || width != s->client.dfb_width ||
        height != s->client.dfb_height || stride < width * 4u ||
        (stride & 63u) != 0) {
        o->attach_status = ASI_DIRECT_SESSION_ERR_SCANOUT;
        return o->attach_status;
    }
    status = asi_direct_session_map_scanout(s, physical, length, &surface.iova);
    if (status != ASI_DIRECT_SESSION_OK) {
        o->attach_status = status;
        return status;
    }
    surface.length = length;
    surface.width = width;
    surface.height = height;
    surface.stride = stride;
    surface.format = ASI_DIRECT_SCANOUT_BGRA8;
    o->surface_physical = physical;
    /* Items 69, 70: the back buffer is mapped now, before the DCP scans
     * anything we mapped; it becomes buffer 1 once the attach is accepted. */
    if (back_physical != 0) {
        struct asi_direct_flip *f = &o->flip;

        f->buffer[1] = surface;
        if (back_length != length && back_length != (uint64_t)stride * height) {
            f->enable_status = ASI_DIRECT_SESSION_ERR_SCANOUT;
        } else {
            f->enable_status = asi_direct_session_map_scanout(
                s, back_physical, length, &f->buffer[1].iova);
        }
        if (f->enable_status == ASI_DIRECT_SESSION_OK)
            f->physical[1] = back_physical;
    }
    if (!o->panel_on) {
        /* Item 38: shown by the next restore. */
        o->surface = surface;
        o->surface_attached = 1;
        o->attach_status = ASI_DIRECT_SESSION_OK;
    } else {
        status = asi_direct_session_present_scanout(s, &surface, o->saved_nits,
                                                  &o->attach);
        if (status == ASI_DIRECT_SESSION_OK) {
            (void)asi_direct_session_wait_swap(s, &o->attach,
                                             ASI_DIRECT_SWAP_COMPLETE_US);
            o->surface = surface;
            o->surface_attached = 1;
        } else {
            note_failure(o, s, ASI_DIRECT_FAILURE_ATTACH, &o->attach);
        }
        o->attach_status = status;
        if (status != ASI_DIRECT_SESSION_OK)
            return status;
    }
    if (back_physical != 0 && o->flip.enable_status == ASI_DIRECT_SESSION_OK) {
        struct asi_direct_flip *f = &o->flip;

        f->buffer[0] = o->surface;
        f->physical[0] = o->surface_physical;
        f->front = 0;
        f->lacks[0] = rect_full(&f->buffer[0]);
        f->lacks[1] = rect_full(&f->buffer[1]);
        f->enabled = 1;
    }
    return ASI_DIRECT_SESSION_OK;
}

int asi_direct_owner_set_brightness(struct asi_direct_owner *o,
                                  struct asi_direct_session *s,
                                  struct asi_direct_gate *g, uint32_t nits)
{
    struct asi_direct_swap_result result;
    int status;

    (void)g;
    if (s != NULL && s->scanout_opaque != NULL)
        return ASI_DIRECT_SESSION_ERR_BUSY; /* exclusive external scanout */
    if (o == NULL || s == NULL)
        return ASI_DIRECT_SESSION_ERR_ARGUMENT;
    /* Item 39: never 0 on a present, never past the panel. */
    if (nits == 0)
        nits = 1;
    if (nits > s->board->panel_max_nits)
        nits = s->board->panel_max_nits;
    o->last_brightness_nits = nits;
    if (!o->panel_on) {
        o->saved_nits = nits;
        o->brightness_deferred++;
        o->last_brightness_status = ASI_DIRECT_SESSION_OK;
        return ASI_DIRECT_SESSION_OK;
    }
    if (o->flip.enabled) {
        status = flip_wait(o, s);
        if (status != ASI_DIRECT_SESSION_OK) {
            o->brightness_failures++;
            o->last_brightness_status = status;
            return status;
        }
    }
    status = asi_direct_session_present_scanout(
        s, o->surface_attached ? &o->surface : &o->scanout, nits, &result);
    if (status == ASI_DIRECT_SESSION_OK) {
        (void)asi_direct_session_wait_swap(s, &result,
                                         ASI_DIRECT_SWAP_COMPLETE_US);
        o->saved_nits = nits; /* item 40: the last accepted level */
        o->brightness_sets++;
        o->late_seen = s->late_submits_accepted;
    } else {
        o->brightness_failures++;
        note_failure(o, s, ASI_DIRECT_FAILURE_BRIGHTNESS, &result);
    }
    o->last_brightness_status = status;
    return status;
}

/* ---- Gate 8: flips (failure model items 55-67) ---- */

static int rect_empty(const struct asi_direct_rect *r)
{
    return r->right <= r->left || r->bottom <= r->top;
}

static struct asi_direct_rect rect_full(const struct asi_direct_scanout *b)
{
    struct asi_direct_rect r = {0, 0, (int32_t)b->width, (int32_t)b->height};
    return r;
}

static struct asi_direct_rect rect_clip(struct asi_direct_rect r,
                                      const struct asi_direct_scanout *b)
{
    if (r.left < 0)
        r.left = 0;
    if (r.top < 0)
        r.top = 0;
    if (r.right > (int32_t)b->width)
        r.right = (int32_t)b->width;
    if (r.bottom > (int32_t)b->height)
        r.bottom = (int32_t)b->height;
    if (rect_empty(&r))
        r.left = r.top = r.right = r.bottom = 0;
    return r;
}

static void rect_add(struct asi_direct_rect *a, const struct asi_direct_rect *b)
{
    if (rect_empty(b))
        return;
    if (rect_empty(a)) {
        *a = *b;
        return;
    }
    if (b->left < a->left)
        a->left = b->left;
    if (b->top < a->top)
        a->top = b->top;
    if (b->right > a->right)
        a->right = b->right;
    if (b->bottom > a->bottom)
        a->bottom = b->bottom;
}

/* Item 71: keep the first failed swap, whatever asked for it. */
static void note_failure(struct asi_direct_owner *o, struct asi_direct_session *s,
                         uint32_t kind, const struct asi_direct_swap_result *r)
{
    if (o->first_failure_kind != ASI_DIRECT_FAILURE_NONE)
        return;
    o->first_failure_kind = kind;
    o->first_failure_us = since_start(s);
    if (r != NULL)
        o->first_failure = *r;
}

/* Item 71: no more swaps from the flip path; presents go to the front. */
static void flip_degrade(struct asi_direct_owner *o)
{
    o->flip.degraded = 1;
}

/* Item 56: the in-flight flip's D590, servicing the mailbox ourselves
 * (item 62). On completion the target is the front and the surface every
 * later restore or brightness swap presents (item 60). */
static int flip_wait(struct asi_direct_owner *o, struct asi_direct_session *s)
{
    struct asi_direct_flip *f = &o->flip;
    uint64_t t0, waited;
    uint32_t previous_source, bucket;
    int status;

    if (!f->in_flight)
        return ASI_DIRECT_SESSION_OK;
    f->waits++;
    t0 = now_us(s);
    note_event(s, ASI_DIRECT_EV_WAIT, session_done_tag(s), f->pending.swap_id);
    previous_source = s->dispatch_source;
    s->dispatch_source = ASI_DIRECT_DISPATCH_FLIP_WAIT;
    status = asi_direct_session_wait_swap(s, &f->pending, ASI_DIRECT_FLIP_WAIT_US);
    s->dispatch_source = previous_source;
    waited = now_us(s) - t0;
    bucket = waited >= 40000u ? 40u : (uint32_t)(waited / 1000u);
    f->wait_histogram[bucket]++;
    if (waited > ASI_DIRECT_NOMINAL_FRAME_US)
        f->waits_over_nominal_frame++;
    if (waited > f->max_wait_us)
        f->max_wait_us = waited;
    if (status == ASI_DIRECT_SESSION_ERR_CRASHED ||
        status == ASI_DIRECT_SESSION_ERR_RTKIT) {
        note_failure(o, s, ASI_DIRECT_FAILURE_WAIT, &f->pending);
        f->in_flight = 0;
        flip_degrade(o);
        return status;
    }
    if (!f->pending.completed) {
        f->wait_timeouts++;
        if (s->dcpep.channel_dirty || crash_seen(s)) { /* items 71, 72 */
            note_failure(o, s, ASI_DIRECT_FAILURE_WAIT, &f->pending);
            f->in_flight = 0;
            flip_degrade(o);
        }
        return ASI_DIRECT_SESSION_ERR_BUSY;
    }
    f->in_flight = 0;
    f->front = f->target;
    f->completed++;
    f->last_complete_us = f->pending.complete_us;
    o->surface = f->buffer[f->front];
    o->surface_physical = f->physical[f->front];
    return ASI_DIRECT_SESSION_OK;
}

int asi_direct_owner_flip_enable(struct asi_direct_owner *o,
                               struct asi_direct_session *s,
                               uint64_t back_physical, uint64_t length)
{
    struct asi_direct_flip *f;
    struct asi_direct_scanout back;
    int status;

    if (s != NULL && s->scanout_opaque != NULL)
        return ASI_DIRECT_SESSION_ERR_BUSY; /* exclusive external scanout */
    if (o == NULL || s == NULL)
        return ASI_DIRECT_SESSION_ERR_ARGUMENT;
    f = &o->flip;
    if (f->enabled)
        return ASI_DIRECT_SESSION_ERR_STATE;
    if (crash_seen(s)) { /* item 77 */
        f->enable_status = ASI_DIRECT_SESSION_ERR_CRASHED;
        return f->enable_status;
    }
    /* Item 61: only on top of an attached Windows framebuffer, with a back
     * buffer of the same size. */
    if (!o->surface_attached ||
        length != (uint64_t)o->surface.stride * o->surface.height) {
        f->enable_status = ASI_DIRECT_SESSION_ERR_SCANOUT;
        return f->enable_status;
    }
    back = o->surface;
    status = asi_direct_session_map_scanout(s, back_physical, length, &back.iova);
    if (status != ASI_DIRECT_SESSION_OK) {
        f->enable_status = status;
        return status;
    }
    back.length = length;
    f->buffer[0] = o->surface;
    f->physical[0] = o->surface_physical;
    f->buffer[1] = back;
    f->physical[1] = back_physical;
    f->front = 0;
    /* Item 57: neither buffer is known to hold the source's frame yet. */
    f->lacks[0] = rect_full(&f->buffer[0]);
    f->lacks[1] = rect_full(&f->buffer[1]);
    f->enabled = 1;
    f->enable_status = ASI_DIRECT_SESSION_OK;
    return ASI_DIRECT_SESSION_OK;
}

int asi_direct_owner_flip_settle(struct asi_direct_owner *o,
                               struct asi_direct_session *s)
{
    if (o == NULL || s == NULL)
        return ASI_DIRECT_SESSION_ERR_ARGUMENT;
    if (!o->flip.enabled)
        return ASI_DIRECT_SESSION_OK;
    return flip_wait(o, s);
}

int asi_direct_owner_flip_begin(struct asi_direct_owner *o,
                              struct asi_direct_session *s,
                              const struct asi_direct_rect *damage,
                              uint32_t *index, struct asi_direct_rect *copy,
                              int *copy_valid)
{
    struct asi_direct_flip *f;
    struct asi_direct_rect d;
    uint32_t b;
    int status;

    if (s != NULL && s->scanout_opaque != NULL)
        return ASI_DIRECT_SESSION_ERR_BUSY; /* exclusive external scanout */
    if (o == NULL || s == NULL || index == NULL || copy == NULL ||
        copy_valid == NULL)
        return ASI_DIRECT_SESSION_ERR_ARGUMENT;
    f = &o->flip;
    if (!f->enabled || f->drawing)
        return ASI_DIRECT_SESSION_ERR_STATE;
    d = damage != NULL ? rect_clip(*damage, &f->buffer[0])
                       : rect_full(&f->buffer[0]);
    for (b = 0; b < ASI_DIRECT_FLIP_BUFFERS; ++b)
        rect_add(&f->lacks[b], &d);
    if ((s->dcpep.channel_dirty || crash_seen(s)) && !f->degraded) {
        note_failure(o, s, ASI_DIRECT_FAILURE_WAIT, NULL);
        f->in_flight = 0;
        flip_degrade(o);
    }
    if (!f->degraded) {
        status = flip_wait(o, s);
        if (status == ASI_DIRECT_SESSION_ERR_BUSY && f->degraded)
            status = ASI_DIRECT_SESSION_OK; /* item 71: draw the front now */
        if (status != ASI_DIRECT_SESSION_OK && !f->degraded)
            return status; /* item 56: skipped, the damage stays owed */
    }
    /* Item 73: degraded, and a late-accepted A408 (possibly a flip) since
     * the owner last presented: show the front once more before drawing
     * into it, or the draws could go to a buffer the panel no longer
     * shows. */
    if (f->degraded && o->panel_on && !s->dcpep.channel_dirty &&
        !crash_seen(s) && o->late_seen != s->late_submits_accepted) {
        struct asi_direct_swap_result r;

        if (asi_direct_session_present_scanout(s, &f->buffer[f->front],
                                             o->saved_nits, &r) ==
            ASI_DIRECT_SESSION_OK) {
            (void)asi_direct_session_wait_swap(s, &r, ASI_DIRECT_SWAP_COMPLETE_US);
            o->late_seen = s->late_submits_accepted;
            f->resyncs++;
        }
    }
    /* Item 59: panel off, nothing may light it: draw the front. Item 71:
     * degraded, the same. */
    f->draw_front = (o->panel_on && !f->degraded) ? 0 : 1;
    b = f->draw_front ? f->front : (f->front ^ 1u);
    f->back = b;
    f->drawing = 1;
    *index = b;
    *copy = f->lacks[b];
    *copy_valid = !rect_empty(&f->lacks[b]);
    return ASI_DIRECT_SESSION_OK;
}

int asi_direct_owner_flip_commit(struct asi_direct_owner *o,
                               struct asi_direct_session *s, int drawn)
{
    struct asi_direct_flip *f;
    struct asi_direct_rect *owed;
    int status;

    if (o == NULL || s == NULL)
        return ASI_DIRECT_SESSION_ERR_ARGUMENT;
    f = &o->flip;
    if (!f->enabled || !f->drawing)
        return ASI_DIRECT_SESSION_ERR_STATE;
    f->drawing = 0;
    owed = &f->lacks[f->back];
    if (!drawn) {
        f->copy_failures++;
        return ASI_DIRECT_SESSION_OK; /* the region stays owed */
    }
    f->draws++;
    if (!rect_empty(owed))
        f->copied_pixels += (uint64_t)(owed->right - owed->left) *
                            (uint64_t)(owed->bottom - owed->top);
    owed->left = owed->top = owed->right = owed->bottom = 0;
    if (f->draw_front) {
        f->front_draws++;
        return ASI_DIRECT_SESSION_OK;
    }
    /* Item 55: the drawn buffer goes in with the current level (item 40). */
    status = asi_direct_session_present_scanout(s, &f->buffer[f->back],
                                              o->saved_nits, &f->pending);
    if (status != ASI_DIRECT_SESSION_OK) {
        f->failures++;
        note_failure(o, s, ASI_DIRECT_FAILURE_FLIP, &f->pending);
        flip_degrade(o); /* item 71: from now on, draw the front */
        return status;
    }
    f->in_flight = 1;
    f->target = f->back;
    f->flips++;
    return ASI_DIRECT_SESSION_OK;
}

int asi_direct_owner_flip_disable(struct asi_direct_owner *o,
                                struct asi_direct_session *s)
{
    struct asi_direct_flip *f;
    struct asi_direct_swap_result result;
    int status;

    if (s != NULL && s->scanout_opaque != NULL)
        return ASI_DIRECT_SESSION_ERR_BUSY; /* exclusive external scanout */
    if (o == NULL || s == NULL)
        return ASI_DIRECT_SESSION_ERR_ARGUMENT;
    f = &o->flip;
    if (!f->enabled)
        return ASI_DIRECT_SESSION_OK;
    status = flip_wait(o, s);
    if (status != ASI_DIRECT_SESSION_OK)
        return status;
    /* Item 66: the POST buffer back on the panel before AppleDisplay goes. */
    if (f->front != 0 && o->panel_on) {
        status = asi_direct_session_present_scanout(s, &f->buffer[0],
                                                  o->saved_nits, &result);
        if (status != ASI_DIRECT_SESSION_OK)
            return status;
        (void)asi_direct_session_wait_swap(s, &result, ASI_DIRECT_SWAP_COMPLETE_US);
    }
    f->front = 0;
    o->surface = f->buffer[0];
    o->surface_physical = f->physical[0];
    f->enabled = 0;
    return ASI_DIRECT_SESSION_OK;
}

/* 20 words: the v6 prefix (17 words) followed by display PIODMA sid16
 * status/address. The three appended words occupied reserved v6 space. */
static void put_snapshot(uint8_t *out, size_t at,
                         const struct asi_direct_dart_snapshot *d)
{
    const uint32_t v[ASI_DIRECT_DART_SNAPSHOT_WORDS] = {
        d->taken, (uint32_t)d->status, d->t10us, d->batch, d->kind,
        d->disp0_bitmap, d->disp0_block, d->disp0_diag, d->sid0_status,
        d->sid0_lo, d->sid0_hi, d->dcp_bitmap, d->dcp_block, d->dcp_diag,
        d->sid23_status, d->sid23_lo, d->sid23_hi,
        d->sid16_status, d->sid16_lo, d->sid16_hi};

    for (uint32_t w = 0; w < ASI_DIRECT_DART_SNAPSHOT_WORDS; w++)
        put32le(out, at + 4u * w, v[w]);
}

size_t asi_direct_owner_record(const struct asi_direct_owner *o,
                             const struct asi_direct_gate *g,
                             const struct asi_direct_session *s, uint8_t *out,
                             size_t capacity)
{
    if (o == NULL || g == NULL || out == NULL ||
        capacity < ASI_DIRECT_OWNER_RECORD_SIZE)
        return 0;
    memset(out, 0, ASI_DIRECT_OWNER_RECORD_SIZE);
    put32le(out, 0x00, ASI_DIRECT_OWNER_MAGIC);
    put32le(out, 0x04, ASI_DIRECT_OWNER_VERSION);
    put32le(out, 0x08, ASI_DIRECT_OWNER_RECORD_SIZE);
    put32le(out, 0x0c, o->panel_on);
    put32le(out, 0x10, o->d3_requests);
    put32le(out, 0x14, o->d0_requests);
    put32le(out, 0x18, o->redundant_requests);
    put32le(out, 0x1c, o->blanks);
    put32le(out, 0x20, o->restores);
    put32le(out, 0x24, o->blank_failures);
    put32le(out, 0x28, o->restore_failures);
    put32le(out, 0x2c, o->saved_nits);
    put32le(out, 0x30, (uint32_t)o->last_status);
    put64le(out, 0x34, o->last_change_us);
    put64le(out, 0x3c, o->max_service_gap_us);
    put32le(out, 0x44, g->service_rounds);
    put32le(out, 0x48, g->service_messages);
    put32le(out, 0x4c, (uint32_t)g->service_status);
    put32le(out, 0x50, o->surface_attached);
    put32le(out, 0x54, (uint32_t)o->attach_status);
    put64le(out, 0x58, o->surface.iova);
    put64le(out, 0x60, o->surface_physical);
    put32le(out, 0x68, o->attach.swap_id);
    put32le(out, 0x6c, o->attach.submit_ret | (uint32_t)o->attach.completed << 31);
    put32le(out, 0x70, o->brightness_sets);
    put32le(out, 0x74, o->brightness_deferred);
    put32le(out, 0x78, o->brightness_failures);
    put32le(out, 0x7c, o->last_brightness_nits);
    /* v3, gate 8. */
    put32le(out, 0x80, (uint32_t)o->flip.enabled |
                           (uint32_t)o->flip.in_flight << 8 |
                           (o->flip.front & 0xffu) << 16);
    put32le(out, 0x84, (uint32_t)o->flip.enable_status);
    put32le(out, 0x88, o->flip.flips);
    put32le(out, 0x8c, o->flip.completed);
    put32le(out, 0x90, o->flip.waits);
    put32le(out, 0x94, o->flip.wait_timeouts);
    put32le(out, 0x98, o->flip.failures);
    put32le(out, 0x9c, o->flip.front_draws);
    put32le(out, 0xa0, o->flip.draws);
    put32le(out, 0xa4, o->flip.copy_failures);
    put64le(out, 0xa8, o->flip.max_wait_us);
    put64le(out, 0xb0, o->flip.physical[1]);
    put64le(out, 0xb8, o->flip.copied_pixels);
    /* v4: items 70, 71. */
    put64le(out, 0xc0, o->flip.buffer[1].iova);
    put32le(out, 0xc8, (uint32_t)o->flip.degraded |
                           (o->first_failure_kind & 0xffu) << 8);
    put32le(out, 0xcc, o->first_failure.swap_id);
    put32le(out, 0xd0, (uint32_t)o->first_failure.call_status);
    put32le(out, 0xd4, o->first_failure.start_ret);
    put32le(out, 0xd8, o->first_failure.submit_ret |
                           (uint32_t)o->first_failure.submitted << 31);
    put32le(out, 0xdc, (uint32_t)(o->first_failure_us / 1000u));
    /* v5: items 73, 78, 79. */
    put32le(out, 0xec, o->flip.resyncs);
    put32le(out, 0xf0, o->max_lock_wait_us);
    put32le(out, 0xf4, o->max_sched_late_us);
    put32le(out, 0xf8, o->max_record_write_us);
    if (s != NULL) {
        uint32_t n = s->events < ASI_DIRECT_TIMELINE ? s->events
                                                   : ASI_DIRECT_TIMELINE;

        put32le(out, 0xe0, s->events);
        put32le(out, 0xe4, (s->late_replies & 0xffffu) |
                               (s->late_in_drain & 0xffffu) << 16);
        put32le(out, 0xe8, (s->late_swaps_reused & 0xffffu) |
                               (s->late_submits_accepted & 0xffffu) << 16);
        put32le(out, 0xfc, s->crash_us == 0
                               ? 0u
                               : (uint32_t)((s->crash_us + 999u) / 1000u));
        /* Oldest first. */
        for (uint32_t i = 0; i < n; i++) {
            const struct asi_direct_event *e =
                &s->timeline[(s->events - n + i) % ASI_DIRECT_TIMELINE];
            size_t off = 0x100u + (size_t)i * 16u;

            put32le(out, off, e->t10us);
            out[off + 4] = e->kind;
            memcpy(out + off + 8, e->tag, 4);
            put32le(out, off + 12, e->value);
        }
    }
    /* v6 (range build), 0x900 bytes:
     *  500 8 DART snapshots of 0x50 (17 words): baseline, after the front
     *      batch, after the back batch, the first swap's D590, at the crash,
     *      at collect, after the last burst batch, at the stop
     *  780 range commands, refused, last START/END, live slots, whole-stream
     *      sid-0 flushes, map batches, DCP-driven unmaps sid 23 | sid 16 << 16
     *  7a0 burst: switch, quiet, controls, batches, latched, last
     *  7c0 stop: reason, chunk, stream, command word, elapsed us
     *  7e0 unmap log count; 800 16 entries {stream | phase << 16, seq} */
    put32le(out, 0x7a0, o->burst_enabled);
    put32le(out, 0x7a4, o->burst_quiet);
    put32le(out, 0x7a8, o->burst_controls);
    put32le(out, 0x7ac, o->burst_batches);
    put32le(out, 0x7b0, (uint32_t)o->burst_latched);
    put32le(out, 0x7b4, (uint32_t)o->burst_last);
    if (s != NULL) {
        const struct asi_direct_dart_snapshot *snap[8] = {
            &s->dart_baseline, &s->dart_batch[0], &s->dart_batch[1],
            &s->dart_d590,     &s->dart_crash,    &s->dart_collect,
            &s->dart_burst,    &s->dart_stop};

        for (uint32_t k = 0; k < 8u; k++)
            put_snapshot(out, 0x500u + 0x50u * k, snap[k]);
        put32le(out, 0x780, s->range_invalidates);
        put32le(out, 0x784, s->range_refused);
        put32le(out, 0x788, s->range_last_start);
        put32le(out, 0x78c, s->range_last_end);
        put32le(out, 0x790, s->live_slots);
        put32le(out, 0x794, s->whole_sid0);
        put32le(out, 0x798, s->map_batches);
        put32le(out, 0x79c, s->runtime_unmaps[ASI_DIRECT_STREAM_DCP] |
                                s->runtime_unmaps[ASI_DIRECT_STREAM_PIODMA]
                                    << 16);
        put32le(out, 0x7c0, s->dart_stopped);
        put32le(out, 0x7c4, s->stop_chunk);
        put32le(out, 0x7c8, s->stop_stream);
        put32le(out, 0x7cc, s->stop_command);
        put32le(out, 0x7d0, s->stop_elapsed_us);
        put32le(out, 0x7e0, s->unmap_seq);
        /* 880: escape refusals, then by caller check: not admin, no token,
         * low impersonation level, query error. */
        put32le(out, 0x880, o->burst_refusals);
        for (uint32_t k = 1; k < ASI_DIRECT_CALLERS; k++)
            put32le(out, 0x880u + 4u * k, o->burst_caller_refusals[k]);
        for (uint32_t k = 0; k < ASI_DIRECT_UNMAP_LOG; k++) {
            put32le(out, 0x800u + 8u * k,
                    s->unmap_log[k].stream |
                        (uint32_t)s->unmap_log[k].phase << 16);
            put32le(out, 0x804u + 8u * k, s->unmap_log[k].seq);
        }
    }
    /* v7: keep v6 offsets stable; 0x900 wait histogram, 0xa00 a dedicated
     * oldest-first D590 dispatch ring, 0x1600 correlated service gap. */
    put32le(out, 0x900, ASI_DIRECT_NOMINAL_FRAME_US);
    put32le(out, 0x904, o->flip.waits_over_nominal_frame);
    for (uint32_t i = 0; i < ASI_DIRECT_FLIP_WAIT_BUCKETS; i++)
        put32le(out, 0x910u + 4u * i, o->flip.wait_histogram[i]);
    if (s != NULL) {
        uint32_t n = s->frame_done_count < ASI_DIRECT_FRAME_DONE_RING
                         ? s->frame_done_count : ASI_DIRECT_FRAME_DONE_RING;

        put32le(out, 0x908, s->frame_done_count);
        for (uint32_t i = 0; i < n; i++) {
            const struct asi_direct_frame_done *d = &s->frame_done[
                (s->frame_done_count - n + i) % ASI_DIRECT_FRAME_DONE_RING];
            size_t off = 0xa00u + 12u * i;

            put32le(out, off, d->t10us);
            put32le(out, off + 4u, d->swap_id);
            put32le(out, off + 8u, d->source);
        }
    }
    put32le(out, 0x1600, o->record_writes);
    put64le(out, 0x1608, o->record_write_total_us);
    put64le(out, 0x1610, o->gap_at_us);
    put32le(out, 0x1618, o->gap_prior_service_us);
    put32le(out, 0x161c, o->gap_prior_record_us);
    put32le(out, 0x1620, o->gap_sched_late_us);
    put32le(out, 0x1624, o->gap_lock_wait_us);
    put32le(out, 0x1628, o->collect_sequence);
    return ASI_DIRECT_OWNER_RECORD_SIZE;
}

/* ---- Range build, item 6: the burst ---- */

static uint32_t burst_get32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 |
           (uint32_t)p[3] << 24;
}

static uint32_t burst_pending(const struct asi_direct_session *s)
{
    return (s->owed.active ? 1u : 0u) | (s->open_swap_id != 0 ? 2u : 0u) |
           (s->dcpep.channel_dirty ? 4u : 0u);
}

/* The exchange: re-present the buffer on screen (A406, A408, D590). */
static int burst_exchange(struct asi_direct_owner *o, struct asi_direct_session *s,
                          struct asi_direct_swap_result *r)
{
    const struct asi_direct_scanout *shown =
        o->flip.enabled ? &o->flip.buffer[o->flip.front] : &o->surface;
    int status;

    status = asi_direct_session_present_scanout(
        s, shown, o->last_brightness_nits != 0 ? o->last_brightness_nits
                                                : s->board->panel_max_nits,
        r);
    if (status != ASI_DIRECT_SESSION_OK || !r->submitted)
        return status != ASI_DIRECT_SESSION_OK ? status : ASI_DIRECT_SESSION_ERR_SWAP;
    return asi_direct_session_wait_swap(s, r, ASI_DIRECT_BURST_WAIT_US);
}

int asi_direct_owner_burst(struct asi_direct_owner *o, struct asi_direct_session *s,
                         uint32_t caller, uint8_t *io, size_t size)
{
    struct asi_direct_swap_result r;
    uint32_t mode, number, flushes = 0;
    int32_t result = ASI_DIRECT_BURST_OK;
    struct asi_direct_dart_snapshot *snap = NULL, scratch;

    if (o == NULL || s == NULL || io == NULL || size != ASI_DIRECT_BURST_IO_SIZE)
        return ASI_DIRECT_BURST_ERR_INPUT;
    memset(&r, 0, sizeof(r));
    memset(&scratch, 0, sizeof(scratch));
    number = burst_get32(io + 8);
    mode = burst_get32(io + 12);
    memset(io + 0x10, 0, ASI_DIRECT_BURST_IO_SIZE - 0x10u);
    if (caller != ASI_DIRECT_CALLER_ADMIN) {
        /* B2, fail closed: not an administrator, no token, a token below
         * SecurityImpersonation, or a failed query. */
        o->burst_caller_refusals[caller < ASI_DIRECT_CALLERS
                                     ? caller
                                     : ASI_DIRECT_CALLER_ERROR]++;
        result = ASI_DIRECT_BURST_ERR_ADMIN;
        goto out;
    }
    if (!o->burst_enabled) {
        result = ASI_DIRECT_BURST_ERR_OFF; /* B1: inert, nothing touched */
        goto out;
    }
    if (burst_get32(io) != ASI_DIRECT_BURST_MAGIC ||
        burst_get32(io + 4) != ASI_DIRECT_BURST_VERSION || mode == 0 ||
        mode > ASI_DIRECT_BURST_MODE_COLLECT) {
        result = ASI_DIRECT_BURST_ERR_INPUT;
        goto out;
    }
    if (mode == ASI_DIRECT_BURST_MODE_COLLECT) {
        snap = &s->dart_collect; /* read-only, any time */
        asi_direct_session_dart_snapshot(s, snap, 5u, o->burst_batches);
        goto out;
    }
    if (o->burst_latched != 0) {
        result = ASI_DIRECT_BURST_ERR_LATCHED;
        goto out;
    }
    if (crash_seen(s)) {
        result = o->burst_latched = ASI_DIRECT_BURST_ERR_CRASHED;
        goto out;
    }
    if (s->dart_stopped != 0) {
        result = o->burst_latched = s->dart_stopped == ASI_DIRECT_STOP_TIMEOUT
                                        ? ASI_DIRECT_BURST_ERR_TIMEOUT
                                        : ASI_DIRECT_BURST_ERR_MOVED;
        goto out;
    }
    switch (mode) {
    case ASI_DIRECT_BURST_MODE_QUIET:
        if (o->burst_controls != 0 || o->burst_batches != 0) {
            result = ASI_DIRECT_BURST_ERR_ORDER;
            break;
        }
        /* Item 4 of the rulings: no flip in flight, no command pending. */
        if (o->flip.enabled) {
            (void)asi_direct_owner_flip_settle(o, s);
            (void)asi_direct_owner_flip_disable(o, s);
        }
        if (o->flip.in_flight || o->flip.enabled || burst_pending(s) != 0) {
            result = ASI_DIRECT_BURST_ERR_NOT_QUIET;
            break;
        }
        o->burst_quiet = 1;
        snap = &scratch;
        asi_direct_session_dart_snapshot(s, snap, 7u, 0);
        break;
    case ASI_DIRECT_BURST_MODE_CONTROL:
        if (!o->burst_quiet || o->burst_batches != 0 ||
            number != o->burst_controls + 1u ||
            o->burst_controls >= ASI_DIRECT_BURST_CONTROLS) {
            result = ASI_DIRECT_BURST_ERR_ORDER;
            break;
        }
        if (burst_exchange(o, s, &r) != ASI_DIRECT_SESSION_OK) {
            result = o->burst_latched = ASI_DIRECT_BURST_ERR_VOID;
            break;
        }
        o->burst_controls++;
        snap = &scratch;
        asi_direct_session_dart_snapshot(s, snap, 7u, number);
        break;
    default: /* BATCH */
        if (o->burst_batches >= ASI_DIRECT_BURST_MAX) {
            result = ASI_DIRECT_BURST_ERR_DONE;
            break;
        }
        if (o->burst_controls != ASI_DIRECT_BURST_CONTROLS ||
            number != o->burst_batches + 1u) {
            result = ASI_DIRECT_BURST_ERR_ORDER;
            break;
        }
        /* B6: exactly the pre-range form, through the same platform op. */
        s->burst_batch_now = number;
        for (; flushes < ASI_DIRECT_BURST_FLUSHES; flushes++) {
            uint64_t t0 = s->ops.now_us(s->opaque);
            int st;

            s->whole_sid0++;
            st = call_invalidate(s, ASI_DIRECT_STREAM_SCANOUT,
                                 s->board->sid_scanout);
            if (st == ASI_DIRECT_INVALIDATE_TIMEOUT) {
                uint32_t cmd = s->board->dart_t8020
                                   ? NTASI_DART_T8020_HANDOFF_TLB_INVALIDATE
                                   : (0x100u | s->board->sid_scanout);
                /* E: the burst ends here; a finding of its own. */
                dart_stop(s, ASI_DIRECT_STOP_TIMEOUT, s->board->sid_scanout,
                          cmd, (uint32_t)(s->ops.now_us(s->opaque) - t0),
                          number << 8 | (flushes + 1u));
                flushes++;
                result = o->burst_latched = ASI_DIRECT_BURST_ERR_TIMEOUT;
                break;
            }
            if (st != 0) {
                flushes++;
                result = o->burst_latched = ASI_DIRECT_BURST_ERR_FLUSH;
                break;
            }
        }
        if (result == ASI_DIRECT_BURST_OK &&
            burst_exchange(o, s, &r) != ASI_DIRECT_SESSION_OK)
            result = o->burst_latched = ASI_DIRECT_BURST_ERR_EXCHANGE;
        if (result == ASI_DIRECT_BURST_OK)
            o->burst_batches++;
        snap = &s->dart_burst;
        asi_direct_session_dart_snapshot(s, snap, 2u, number);
        break;
    }
out:
    if (result != ASI_DIRECT_BURST_OK)
        o->burst_refusals++;
    o->burst_last = result;
    put32le(io, 0x10, (uint32_t)result);
    put32le(io, 0x14, o->flip.in_flight);
    put32le(io, 0x18, burst_pending(s));
    put32le(io, 0x1c, flushes);
    put32le(io, 0x20, o->burst_controls);
    put32le(io, 0x24, o->burst_batches);
    put32le(io, 0x28, (uint32_t)o->burst_latched);
    put32le(io, 0x2c, r.swap_id);
    put32le(io, 0x30, (uint32_t)((s->ops.now_us(s->opaque) - s->start_us) /
                                 10u));
    put32le(io, 0x34, r.completed);
    if (snap != NULL)
        put_snapshot(io, 0x40, snap);
    return result;
}

/* ---- DCP crashlog capture (items 74-76) ---- */

int asi_direct_crashlog_locate_ex(const struct asi_dcp_board_config *board,
                                const struct asi_direct_probe_result *probe,
                                uint64_t iova, uint64_t size,
                                struct asi_direct_crashlog_where *where)
{
    const struct asi_direct_probe_stream *dcp = NULL;
    uint32_t index = 0;

    if (board == NULL)
        board = &asi_dcp_board_j813;
    if (probe == NULL || where == NULL)
        return ASI_DIRECT_ERR_ARGUMENT;
    memset(where, 0, sizeof(*where));
    where->iova = iova;
    where->size = size;
    if (size == 0 || size > ASI_DIRECT_CRASHLOG_MAX || iova == 0 ||
        iova > UINT64_MAX - size || ((iova | size) & 0xfffu) != 0)
        return ASI_DIRECT_ERR_ARGUMENT;
    for (uint32_t i = 0; i < ASI_DIRECT_PROBE_STREAMS; i++) {
        if (probe->streams[i].sid == board->sid_dcp &&
            probe->streams[i].dart_role == ASI_DIRECT_DCP_DART) {
            dcp = &probe->streams[i];
            index = i;
            break;
        }
    }
    if (dcp == NULL || !dcp->walked || dcp->walk_status != ASI_DIRECT_OK)
        return ASI_DIRECT_ERR_INCOMPLETE;
    for (uint32_t r = 0; r < probe->run_count && r < ASI_DIRECT_PROBE_MAX_RUNS;
         r++) {
        const struct asi_direct_probe_run *run = &probe->runs[r];

        if (run->stream != index || run->length == 0 ||
            run->iova > UINT64_MAX - run->length || iova < run->iova ||
            iova + size > run->iova + run->length)
            continue;
        if (run->os_ram)
            return ASI_DIRECT_ERR_TABLE_IN_OS_RAM;
        if (run->physical_address == 0 ||
            run->physical_address > UINT64_MAX - run->length)
            return ASI_DIRECT_ERR_NOT_FOUND;
        where->physical = run->physical_address + (iova - run->iova);
        where->run_iova = run->iova;
        where->run_length = run->length;
        return ASI_DIRECT_OK;
    }
    return ASI_DIRECT_ERR_NOT_FOUND;
}

int asi_direct_crashlog_locate(const struct asi_direct_probe_result *probe,
                             uint64_t iova, uint64_t size,
                             struct asi_direct_crashlog_where *where)
{
    return asi_direct_crashlog_locate_ex(&asi_dcp_board_j813, probe, iova, size,
                                       where);
}

static uint32_t get32le(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 |
           (uint32_t)p[3] << 24;
}

uint32_t asi_direct_crashlog_used(const uint8_t *data, uint32_t captured)
{
    uint32_t size, count;

    if (data == NULL || captured < 4u)
        return captured;
    if (get32le(data) == ASI_DIRECT_CRASHLOG_CLHE) {
        if (captured < 0x20u)
            return captured;
        size = get32le(data + 8);
        if (size < 0x20u)
            size = 0x20u;
        return size < captured ? size : captured;
    }
    /* Item 83: a container keeps its own size; a size that does not even
     * cover its header and table keeps the whole read (evidence). */
    if (get32le(data) == ASI_DIRECT_CRASHLOG_CLGH &&
        captured >= ASI_DIRECT_CRASHLOG_CLGH_HEADER) {
        size = get32le(data + 8);
        count = get32le(data + 16);
        if (count <= ASI_DIRECT_CRASHLOG_CLGH_MAX_ENTRIES &&
            size >= ASI_DIRECT_CRASHLOG_CLGH_HEADER +
                        count * ASI_DIRECT_CRASHLOG_CLGH_ENTRY &&
            size < captured)
            return size;
    }
    return captured;
}

/* One RTKit log in data[0, avail). Its sections and flags count only when
 * it parses. A nested log (item 82) must end in a footer equal to its
 * header at exactly size - 0x20; a bare one (item 76) may end in any footer
 * or at the exact end. */
static int crashlog_walk_log(const uint8_t *data, uint32_t avail, int nested,
                             struct asi_direct_crashlog_shape *shape)
{
    uint32_t size, off, sections = 0, flags = 0;

    if (avail < 0x20u)
        return ASI_DIRECT_ERR_SIZE;
    size = get32le(data + 8);
    if (size < 0x20u || size > avail)
        return ASI_DIRECT_ERR_SIZE;
    for (off = 0x20u; off < size;) {
        uint32_t tag, len;

        if (size - off < 16u)
            return ASI_DIRECT_ERR_SIZE;
        tag = get32le(data + off);
        len = get32le(data + off + 12u);
        if (tag == ASI_DIRECT_CRASHLOG_CLHE) {
            if (nested) {
                if (size - off != 0x20u)
                    return ASI_DIRECT_ERR_SIZE; /* the size field is wrong */
                if (memcmp(data + off, data, 0x20u) != 0)
                    return ASI_DIRECT_ERR_INCOMPLETE; /* torn */
            }
            flags |= ASI_DIRECT_CRASHLOG_HAS_FOOTER;
            break;
        }
        if (len < 16u || len > size - off)
            return ASI_DIRECT_ERR_SIZE;
        switch (tag) {
        case UINT32_C(0x43737472): flags |= ASI_DIRECT_CRASHLOG_HAS_CSTR; break;
        case UINT32_C(0x43766572): flags |= ASI_DIRECT_CRASHLOG_HAS_CVER; break;
        case UINT32_C(0x4374696d): flags |= ASI_DIRECT_CRASHLOG_HAS_CTIM; break;
        case UINT32_C(0x436d6278): flags |= ASI_DIRECT_CRASHLOG_HAS_CMBX; break;
        case UINT32_C(0x43726738): flags |= ASI_DIRECT_CRASHLOG_HAS_CRG8; break;
        case UINT32_C(0x43637374): flags |= ASI_DIRECT_CRASHLOG_HAS_CCST; break;
        default: break;
        }
        sections++;
        off += len;
    }
    if (nested && (flags & ASI_DIRECT_CRASHLOG_HAS_FOOTER) == 0)
        return ASI_DIRECT_ERR_INCOMPLETE; /* no footer */
    shape->sections += sections;
    shape->flags |= flags;
    shape->logs++;
    return ASI_DIRECT_OK;
}

/* Items 81, 82: the container at data[base, base + avail), `depth` deep
 * (the top one is 1). Recursion is bounded by MAX_DEPTH. Every entry lies
 * past the entry table, so none can point back at its own container. */
static int crashlog_walk_container(const uint8_t *data, uint32_t base,
                                   uint32_t avail, uint32_t depth,
                                   struct asi_direct_crashlog_shape *shape)
{
    const uint8_t *c = data + base;
    uint32_t size, count, table;

    if (depth > ASI_DIRECT_CRASHLOG_CLGH_MAX_DEPTH)
        return ASI_DIRECT_ERR_UNSUPPORTED;
    if (depth > shape->depth)
        shape->depth = depth;
    if (avail < ASI_DIRECT_CRASHLOG_CLGH_HEADER)
        return ASI_DIRECT_ERR_SIZE;
    size = get32le(c + 8);
    count = get32le(c + 16);
    if (count > ASI_DIRECT_CRASHLOG_CLGH_MAX_ENTRIES)
        return ASI_DIRECT_ERR_COUNT;
    table = ASI_DIRECT_CRASHLOG_CLGH_HEADER + count * ASI_DIRECT_CRASHLOG_CLGH_ENTRY;
    if (size < table || size > avail)
        return ASI_DIRECT_ERR_SIZE;
    for (uint32_t i = 0; i < count; i++) {
        const uint8_t *e = c + ASI_DIRECT_CRASHLOG_CLGH_HEADER +
                           i * ASI_DIRECT_CRASHLOG_CLGH_ENTRY;
        uint32_t off = get32le(e + 16), len = get32le(e + 20), tag;
        int status;

        if (++shape->entries > ASI_DIRECT_CRASHLOG_CLGH_MAX_TOTAL)
            return ASI_DIRECT_ERR_COUNT;
        if (off < table || off > size || len == 0 || len > size - off)
            return ASI_DIRECT_ERR_SIZE;
        /* Earlier entries already passed the bounds check: no overflow. */
        for (uint32_t j = 0; j < i; j++) {
            const uint8_t *o = c + ASI_DIRECT_CRASHLOG_CLGH_HEADER +
                               j * ASI_DIRECT_CRASHLOG_CLGH_ENTRY;
            uint32_t o_off = get32le(o + 16), o_len = get32le(o + 20);

            if (off < o_off + o_len && o_off < off + len)
                return ASI_DIRECT_ERR_AMBIGUOUS;
        }
        tag = len >= 4u ? get32le(c + off) : 0u;
        if (tag == ASI_DIRECT_CRASHLOG_CLGH)
            status = crashlog_walk_container(data, base + off, len, depth + 1u,
                                             shape);
        else if (tag == ASI_DIRECT_CRASHLOG_CLHE)
            status = crashlog_walk_log(c + off, len, 1, shape);
        else {
            shape->flags |= ASI_DIRECT_CRASHLOG_HAS_OTHER; /* skipped */
            status = ASI_DIRECT_OK;
        }
        if (status != ASI_DIRECT_OK)
            return status;
    }
    return ASI_DIRECT_OK;
}

int asi_direct_crashlog_parse(const uint8_t *data, uint32_t length,
                            struct asi_direct_crashlog_shape *shape)
{
    uint32_t tag;
    int status;

    if (shape == NULL)
        return ASI_DIRECT_ERR_ARGUMENT;
    memset(shape, 0, sizeof(*shape));
    if (data == NULL || length < 4u)
        return ASI_DIRECT_ERR_WIRE;
    tag = get32le(data);
    if (tag == ASI_DIRECT_CRASHLOG_CLHE) {
        shape->layout = ASI_DIRECT_CRASHLOG_LAYOUT_CLHE;
        if (length < 0x20u)
            return ASI_DIRECT_ERR_WIRE;
        shape->version = get32le(data + 4);
        shape->size = get32le(data + 8);
        status = crashlog_walk_log(data, length, 0, shape);
    } else if (tag == ASI_DIRECT_CRASHLOG_CLGH) {
        shape->layout = ASI_DIRECT_CRASHLOG_LAYOUT_CLGH;
        if (length >= ASI_DIRECT_CRASHLOG_CLGH_HEADER) {
            shape->version = get32le(data + 4);
            shape->size = get32le(data + 8);
        }
        status = crashlog_walk_container(data, 0, length, 1u, shape);
    } else {
        return ASI_DIRECT_ERR_WIRE;
    }
    if (status != ASI_DIRECT_OK)
        return status;
    return (shape->flags & (ASI_DIRECT_CRASHLOG_HAS_CSTR |
                            ASI_DIRECT_CRASHLOG_HAS_CRG8)) != 0
               ? ASI_DIRECT_OK
               : ASI_DIRECT_ERR_INCOMPLETE;
}

/* ---- SHA-256 (FIPS 180-4) ---- */

static const uint32_t sha256_k[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu,
    0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u, 0xd807aa98u, 0x12835b01u,
    0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u,
    0xc19bf174u, 0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu,
    0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau, 0x983e5152u,
    0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u,
    0x06ca6351u, 0x14292967u, 0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu,
    0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
    0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u,
    0xd6990624u, 0xf40e3585u, 0x106aa070u, 0x19a4c116u, 0x1e376c08u,
    0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu,
    0x682e6ff3u, 0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
    0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u};

static uint32_t ror32(uint32_t v, unsigned n)
{
    return (v >> n) | (v << (32u - n));
}

static void sha256_block(uint32_t h[8], const uint8_t *p)
{
    uint32_t w[64], a, b, c, d, e, f, g, k, t1, t2;
    unsigned i;

    for (i = 0; i < 16u; i++)
        w[i] = (uint32_t)p[4 * i] << 24 | (uint32_t)p[4 * i + 1] << 16 |
               (uint32_t)p[4 * i + 2] << 8 | (uint32_t)p[4 * i + 3];
    for (i = 16; i < 64u; i++)
        w[i] = w[i - 16] +
               (ror32(w[i - 15], 7) ^ ror32(w[i - 15], 18) ^ (w[i - 15] >> 3)) +
               w[i - 7] +
               (ror32(w[i - 2], 17) ^ ror32(w[i - 2], 19) ^ (w[i - 2] >> 10));
    a = h[0]; b = h[1]; c = h[2]; d = h[3];
    e = h[4]; f = h[5]; g = h[6]; k = h[7];
    for (i = 0; i < 64u; i++) {
        t1 = k + (ror32(e, 6) ^ ror32(e, 11) ^ ror32(e, 25)) +
             ((e & f) ^ (~e & g)) + sha256_k[i] + w[i];
        t2 = (ror32(a, 2) ^ ror32(a, 13) ^ ror32(a, 22)) +
             ((a & b) ^ (a & c) ^ (b & c));
        k = g; g = f; f = e; e = d + t1;
        d = c; c = b; b = a; a = t1 + t2;
    }
    h[0] += a; h[1] += b; h[2] += c; h[3] += d;
    h[4] += e; h[5] += f; h[6] += g; h[7] += k;
}

void asi_direct_sha256(const uint8_t *data, size_t length, uint8_t digest[32])
{
    uint32_t h[8] = {0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
                     0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u};
    uint8_t tail[128];
    size_t full = length / 64u * 64u, rest = length - full, pad;
    uint64_t bits = (uint64_t)length * 8u;
    unsigned i;

    for (size_t off = 0; off < full; off += 64u)
        sha256_block(h, data + off);
    memset(tail, 0, sizeof(tail));
    if (rest != 0)
        memcpy(tail, data + full, rest);
    tail[rest] = 0x80u;
    pad = rest < 56u ? 64u : 128u;
    for (i = 0; i < 8u; i++)
        tail[pad - 1u - i] = (uint8_t)(bits >> (8u * i));
    sha256_block(h, tail);
    if (pad == 128u)
        sha256_block(h, tail + 64);
    for (i = 0; i < 8u; i++) {
        digest[4 * i] = (uint8_t)(h[i] >> 24);
        digest[4 * i + 1] = (uint8_t)(h[i] >> 16);
        digest[4 * i + 2] = (uint8_t)(h[i] >> 8);
        digest[4 * i + 3] = (uint8_t)h[i];
    }
}

size_t asi_direct_crashlog_record(int32_t status, uint32_t source,
                                const struct asi_direct_crashlog_where *where,
                                uint32_t crash_ms, const uint8_t *data,
                                uint32_t read,
                                const struct asi_direct_crashlog_extra *extra,
                                uint8_t *out, size_t capacity)
{
    struct asi_direct_crashlog_shape shape;
    uint32_t kept, tail = 0;
    int parsed, stable;
    size_t total;

    if (where == NULL || out == NULL || (read != 0 && data == NULL) ||
        read > ASI_DIRECT_CRASHLOG_MAX)
        return 0;
    if (extra != NULL && extra->tail != NULL) {
        if (extra->tail_size != ASI_DIRECT_CRASHLOG_TAIL_SIZE)
            return 0;
        tail = extra->tail_size;
    } else if (extra != NULL && extra->tail_size != 0) {
        return 0;
    }
    kept = read != 0 ? asi_direct_crashlog_used(data, read) : 0;
    total = ASI_DIRECT_CRASHLOG_HEADER + (size_t)kept + tail;
    if (capacity < total)
        return 0;
    parsed = asi_direct_crashlog_parse(data, kept, &shape);
    /* Item 84: every byte read twice, and the two reads agree. */
    stable = extra != NULL && read != 0 && extra->compared == read &&
             extra->mismatches == 0;
    memset(out, 0, ASI_DIRECT_CRASHLOG_HEADER);
    put32le(out, 0x00, ASI_DIRECT_CRASHLOG_MAGIC);
    put32le(out, 0x04, ASI_DIRECT_CRASHLOG_VERSION);
    put32le(out, 0x08, (uint32_t)total);
    put32le(out, 0x0c, (uint32_t)status);
    put32le(out, 0x10, source);
    put32le(out, 0x14, (uint32_t)where->size);
    put64le(out, 0x18, where->iova);
    put64le(out, 0x20, where->physical);
    put64le(out, 0x28, where->run_iova);
    put64le(out, 0x30, where->run_length);
    put32le(out, 0x38, kept);
    put32le(out, 0x3c, crash_ms);
    put32le(out, 0x40, (uint32_t)parsed);
    put32le(out, 0x44, shape.sections);
    put32le(out, 0x48, shape.flags |
                           ((status == ASI_DIRECT_OK && read != 0 &&
                             parsed == ASI_DIRECT_OK && stable)
                                ? UINT32_C(0x80000000)
                                : 0u));
    put32le(out, 0x4c, shape.size);
    put32le(out, 0x70, shape.layout);
    put32le(out, 0x74, shape.logs);
    put32le(out, 0x78, shape.version);
    put32le(out, 0x7c, shape.entries);
    put32le(out, 0x80, shape.depth);
    if (extra != NULL) {
        put32le(out, 0x84, extra->compared);
        put32le(out, 0x88, extra->mismatches);
        put32le(out, 0x8c, extra->first_mismatch);
    }
    for (uint32_t i = 0; i < ASI_DIRECT_CRASHLOG_DARTS; i++) {
        const struct asi_direct_crashlog_dart *d =
            extra != NULL ? &extra->dart[i] : NULL;
        size_t o = 0x90u + (size_t)i * 0x48u;

        put32le(out, o, d != NULL ? (uint32_t)d->status
                                  : (uint32_t)ASI_DIRECT_ERR_INCOMPLETE);
        if (d != NULL && d->status == ASI_DIRECT_OK) {
            put32le(out, o + 0x04, d->params3);
            put32le(out, o + 0x08, d->error);
            put32le(out, o + 0x0c, d->error_mask);
            put32le(out, o + 0x10, d->streams);
            put32le(out, o + 0x14, d->block_error);
            put32le(out, o + 0x18, d->exceptions);
            put32le(out, o + 0x1c, d->addr_lo);
            put32le(out, o + 0x20, d->addr_hi);
            for (uint32_t j = 0; j < ASI_DIRECT_CRASHLOG_DART_SIDS; j++) {
                put32le(out, o + 0x24 + 0x10u * j, d->sid[j].sid);
                put32le(out, o + 0x28 + 0x10u * j, d->sid[j].status);
                put32le(out, o + 0x2c + 0x10u * j, d->sid[j].addr_lo);
                put32le(out, o + 0x30 + 0x10u * j, d->sid[j].addr_hi);
            }
        }
    }
    put32le(out, 0x120, tail);
    if (kept != 0) {
        memcpy(out + ASI_DIRECT_CRASHLOG_HEADER, data, kept);
        asi_direct_sha256(out + ASI_DIRECT_CRASHLOG_HEADER, kept, out + 0x50);
    }
    if (tail != 0)
        memcpy(out + ASI_DIRECT_CRASHLOG_HEADER + kept, extra->tail, tail);
    return total;
}

/* ---- Items 88-95: the last syslog lines and ep 0x20 records ---- */

void asi_direct_session_note_syslog(struct asi_direct_session *session,
                                  uint64_t payload)
{
    struct asi_direct_session *s = session;
    uint32_t type = (uint32_t)(payload >> 52) & 0xffu;

    if (s == NULL)
        return;
    if (type == 8u) { /* SYSLOG_INIT (Linux rtkit.c:423-433) */
        s->syslog_inits++;
        s->syslog_entries = (uint32_t)payload & 0xffu;
        s->syslog_msg_size = (uint32_t)(payload >> 24) & 0xffu;
    } else if (type == 5u) { /* SYSLOG_LOG: the index (rtkit.c:442) */
        uint32_t index = (uint32_t)payload & 0xffu;
        uint32_t slot = s->syslog_logs % ASI_DIRECT_SYSLOG_LINES;
        uint8_t back = 0;

        if (s->syslog_logs != 0 &&
            index < s->syslog_index[(s->syslog_logs - 1u) %
                                    ASI_DIRECT_SYSLOG_LINES] &&
            index != 0) {
            back = 1; /* a step to 0 is the ring wrapping, not this */
            s->syslog_backwards++;
        }
        s->syslog_index[slot] = (uint8_t)index;
        s->syslog_back[slot] = back;
        s->syslog_logs++;
    }
}

void asi_direct_session_note_rx(struct asi_direct_session *session,
                              uint32_t offset, uint32_t size, uint32_t channel,
                              uint32_t type)
{
    uint32_t slot;

    if (session == NULL)
        return;
    slot = session->afk_entries % ASI_DIRECT_RING_RECORDS;
    session->afk_rx_offset[slot] = offset;
    session->afk_rx_size[slot] = size;
    session->afk_rx_channel[slot] = channel;
    session->afk_rx_type[slot] = type;
    session->afk_entries++;
}

/* Item 89, 90: `window` bytes of our buffer [base, base + size) from
 * `offset`, cut at its end; 0 when it starts past the end. */
static uint32_t tail_window(uint8_t *out, const uint8_t *base, size_t size,
                            uint32_t offset, uint32_t window)
{
    size_t n;

    if (base == NULL || offset >= size)
        return 0;
    n = size - offset < window ? size - offset : window;
    memcpy(out, base + offset, n);
    return (uint32_t)n;
}

size_t asi_direct_crashlog_tail(const struct asi_direct_session *session,
                              uint8_t *out, size_t capacity)
{
    const struct asi_direct_session *s = session;
    const struct ntasi_rtkit_shared_buffer *b;
    const struct ntasi_afk_runtime_ring *rx;
    uint32_t lines, records, stride, rptr, wptr;
    int32_t status;

    if (s == NULL || out == NULL || capacity < ASI_DIRECT_CRASHLOG_TAIL_SIZE)
        return 0;
    memset(out, 0, ASI_DIRECT_CRASHLOG_TAIL_SIZE);
    if (s->ops.dma_read_barrier != NULL)
        s->ops.dma_read_barrier(s->opaque);

    /* Syslog (items 89-92): our buffer, DCP's geometry places the lines. */
    b = &s->rtkit.rtkit.syslog;
    if (b->cpu_address == NULL || b->size == 0)
        status = b->device_address != 0 ? ASI_DIRECT_ERR_UNSUPPORTED
                                        : ASI_DIRECT_ERR_INCOMPLETE;
    else if (s->syslog_inits == 0)
        status = ASI_DIRECT_ERR_WIRE;
    else
        status = ASI_DIRECT_OK;
    lines = s->syslog_logs < ASI_DIRECT_SYSLOG_LINES ? s->syslog_logs
                                                   : ASI_DIRECT_SYSLOG_LINES;
    put32le(out, 0x00, (uint32_t)status);
    put32le(out, 0x04, b->cpu_address == NULL ? 0u
                       : b->size > UINT32_MAX ? UINT32_MAX
                                              : (uint32_t)b->size);
    put32le(out, 0x08, s->syslog_inits);
    put32le(out, 0x0c, s->syslog_entries);
    put32le(out, 0x10, s->syslog_msg_size);
    put32le(out, 0x14, s->syslog_logs);
    put32le(out, 0x18, s->syslog_backwards);
    put32le(out, 0x1c, lines);
    for (uint32_t k = 0; k < lines; k++) {
        uint32_t seq = s->syslog_logs - lines + k;
        uint32_t slot = seq % ASI_DIRECT_SYSLOG_LINES;
        uint32_t index = s->syslog_index[slot];
        uint32_t flags = s->syslog_back[slot] ? ASI_DIRECT_SYSLOG_LINE_BACKWARDS
                                              : 0u;
        uint32_t offset = UINT32_MAX, saved = 0;
        size_t o = 0x20u + (size_t)k * 0x140u;

        if (s->syslog_entries != 0 && index >= s->syslog_entries)
            flags |= ASI_DIRECT_SYSLOG_LINE_PAST_ENTRIES;
        if (s->syslog_entries != 0 &&
            s->syslog_logs - 1u - seq >= s->syslog_entries)
            flags |= ASI_DIRECT_SYSLOG_LINE_REUSED;
        if (status == ASI_DIRECT_OK) {
            /* At most 0xff * 0x11f: no overflow. */
            offset = index * (0x20u + s->syslog_msg_size);
            saved = tail_window(out + o + 0x20u, b->cpu_address, b->size,
                                offset, ASI_DIRECT_CRASHLOG_LINE_WINDOW);
            if (saved == 0)
                flags |= ASI_DIRECT_SYSLOG_LINE_OUTSIDE;
        }
        put32le(out, o, index);
        put32le(out, o + 0x04, seq + 1u);
        put32le(out, o + 0x08, offset);
        put32le(out, o + 0x0c, saved);
        put32le(out, o + 0x10, flags);
    }

    /* The ep 0x20 RX ring (items 89, 93): bounded by the size latched at
     * INIT_RX inside our GETBUF allocation; rptr and wptr are values. */
    rx = &s->afk.afk.rx;
    if (!rx->ready || rx->header == NULL || rx->data == NULL || rx->size == 0) {
        put32le(out, 0xa20, (uint32_t)ASI_DIRECT_ERR_INCOMPLETE);
        return ASI_DIRECT_CRASHLOG_TAIL_SIZE;
    }
    stride = (rx->stride_blocks != 0 ? rx->stride_blocks : 1u) *
             NTASI_AFK_BLOCK_SIZE;
    rptr = get32le(rx->header + stride);
    wptr = get32le(rx->header + 2u * stride);
    records = s->afk_entries < ASI_DIRECT_RING_RECORDS ? s->afk_entries
                                                     : ASI_DIRECT_RING_RECORDS;
    put32le(out, 0xa24, rx->size);
    put32le(out, 0xa28, stride);
    put32le(out, 0xa2c, rptr);
    put32le(out, 0xa30, wptr);
    put32le(out, 0xa34, s->afk_entries);
    put32le(out, 0xa38, records);
    for (uint32_t k = 0; k < records; k++) {
        uint32_t seq = s->afk_entries - records + k;
        uint32_t slot = seq % ASI_DIRECT_RING_RECORDS;
        size_t o = 0xa60u + (size_t)k * 0x120u;

        put32le(out, o, s->afk_rx_offset[slot]);
        put32le(out, o + 0x04, seq + 1u);
        put32le(out, o + 0x08, s->afk_rx_size[slot]);
        put32le(out, o + 0x0c, s->afk_rx_channel[slot]);
        put32le(out, o + 0x10, s->afk_rx_type[slot]);
        put32le(out, o + 0x14,
                tail_window(out + o + 0x20u, rx->data, rx->size,
                            s->afk_rx_offset[slot],
                            ASI_DIRECT_CRASHLOG_RECORD_WINDOW));
    }
    if (rptr < rx->size) {
        put32le(out, 0xa3c, rptr);
        put32le(out, 0xa40,
                tail_window(out + 0x1360u, rx->data, rx->size, rptr,
                            ASI_DIRECT_CRASHLOG_UNREAD_WINDOW));
        if (wptr < rptr) /* DCP wrapped: its newest records start at 0 */
            put32le(out, 0xa44,
                    tail_window(out + 0x1560u, rx->data, rx->size, 0,
                                ASI_DIRECT_CRASHLOG_UNREAD_WINDOW));
    } else {
        put32le(out, 0xa3c, UINT32_MAX);
    }
    return ASI_DIRECT_CRASHLOG_TAIL_SIZE;
}

void asi_direct_gate_snapshot_syslog(struct asi_direct_gate *gate,
                                   const struct asi_direct_session *session)
{
    const struct ntasi_rtkit_shared_buffer *b;
    size_t n;

    if (gate == NULL)
        return;
    gate->syslog_length = 0;
    if (session == NULL)
        return;
    b = &session->rtkit.rtkit.syslog;
    if (b->cpu_address == NULL || b->size == 0)
        return;
    n = b->size < ASI_DIRECT_GATE_SYSLOG_MAX ? b->size : ASI_DIRECT_GATE_SYSLOG_MAX;
    memcpy(gate->syslog, b->cpu_address, n);
    gate->syslog_length = (uint32_t)n;
}
