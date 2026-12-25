/* SPDX-License-Identifier: MIT */
#ifdef _KERNEL_MODE
#include <ntddk.h>
#endif
#include "AppleDisplayDirectScanoutCore.h"
#include <string.h>
#define PAGE ASI_DIRECT_SESSION_PAGE_SIZE
#define WINDOW ((uint64_t)NTASI_DART_HANDOFF_TABLE_ENTRIES * PAGE)

static struct asi_direct_external_surface *find(struct asi_direct_external *b,
                                              uint64_t token)
{
    uint32_t i;
    if (token != 0)
        for (i = 0; i < ASI_DIRECT_EXTERNAL_SURFACES; i++)
            if (b->surfaces[i].token == token)
                return &b->surfaces[i];
    return NULL;
}
static int healthy(const struct asi_direct_external *b)
{
    const struct asi_direct_session *s = b->session;
    /* Reject MMIO/DART operations when S2R has domains powered off */
    if (s == NULL || !s->started || s->crashed || s->dart_stopped)
        return 0;
    if (s->s2r_state == ASI_DIRECT_S2R_DOMAINS_OFF ||
        s->s2r_state == ASI_DIRECT_S2R_FAULTED)
        return 0;
    return !s->dcpep.channel_dirty && !s->dart[ASI_DIRECT_STREAM_SCANOUT].faulted;
}
/* The display domains are off and everything else is as healthy() wants it:
 * the page tables in RAM may change, no register may be touched. */
static int dark(const struct asi_direct_external *b)
{
    const struct asi_direct_session *s = b->session;

    return s != NULL && s->started && !s->crashed && !s->dart_stopped &&
           s->s2r_state == ASI_DIRECT_S2R_DOMAINS_OFF &&
           !s->dcpep.channel_dirty &&
           !s->dart[ASI_DIRECT_STREAM_SCANOUT].faulted;
}
static int healthy_for_power_on(const struct asi_direct_external *b)
{
    const struct asi_direct_session *s = b->session;
    /* Wake must be allowed to reach asi_direct_session_s2r_resume() while
     * S2R holds domains off, idle/stopped, or faulted. */
    if (s == NULL || !s->started || s->crashed || s->dart_stopped)
        return 0;
    if (s->s2r_state == ASI_DIRECT_S2R_DOMAINS_OFF ||
        s->s2r_state == ASI_DIRECT_S2R_IDLE_OR_STOPPED ||
        s->s2r_state == ASI_DIRECT_S2R_REFUSED_OFF ||
        s->s2r_state == ASI_DIRECT_S2R_FAULTED)
        return !s->dart[ASI_DIRECT_STREAM_SCANOUT].faulted;
    return !s->dcpep.channel_dirty && !s->dart[ASI_DIRECT_STREAM_SCANOUT].faulted;
}
static void release_if_empty(struct asi_direct_external *b)
{
    uint32_t i;
    if (b->current != 0 || b->pending || b->cursor_pending || b->event_ready ||
        b->closed || (b->closing && !b->restore_issued))
        return;
    for (i = 0; i < ASI_DIRECT_EXTERNAL_SURFACES; i++)
        if (b->surfaces[i].token != 0)
            return;
    b->session->scanout_prepare = NULL;
    b->session->scanout_event = NULL;
    b->session->scanout_opaque = NULL;
    b->active = 0;
}
static void event(struct asi_direct_external *b, uint32_t status)
{
    if (b->event_ready) {
        b->closed = 1;
        return;
    }
    memset(&b->event, 0, sizeof(b->event));
    b->event.swap_id = b->pending_id;
    b->event.status = status;
    b->event.reason = status == APPLE_DISPLAY_PRESENT_ABANDONED
                          ? APPLE_DISPLAY_ABANDON_REJECTED : 0u;
    b->event.completion_generation = b->generation;
    /* Zero: D590 arrival is not a measured physical flip instant. */
    b->event_ready = 1;
    b->last_id = b->pending_id;
    b->pending = 0;
}
static int prepare(void *opaque, uint32_t id)
{
    struct asi_direct_external *b = opaque;
    if (b->internal_op) {
        if (b->internal_id != 0 || id == 0 || id <= b->last_id) {
            b->closed = 1;
            return -1;
        }
        b->internal_id = id;
        return 0;
    }
    if (b->cursor_pending) {
        if (b->cursor_id != 0 || id == 0 || id <= b->last_id) {
            b->closed = 1;
            return -1;
        }
        b->cursor_id = id;
        return 0;
    }
    if (!b->pending || b->pending_id != 0 || id == 0 || id <= b->last_id ||
        b->published_id == NULL) {
        b->closed = 1;
        return -1;
    }
    b->pending_id = id;
    *b->published_id = id;
    return 0;
}
static void completion(void *opaque, uint32_t id, int completed)
{
    struct asi_direct_external *b = opaque;
    struct asi_direct_external_surface *old;
    if (id == b->last_id) /* duplicate terminal notification */
        return;
    if (b->internal_op) {
        if (b->internal_id != 0 && id == b->internal_id && completed) {
            b->last_id = id;
            b->internal_done = 1;
            return;
        }
        /* Unexpected swap completion during an internal power/brightness op. */
        b->closed = 1;
        return;
    }
    if (b->cursor_pending) {
        if (b->cursor_id != 0 && id == b->cursor_id && completed) {
            b->last_id = id;
            b->cursor_pending = 0;
            b->cursor_id = 0;
            return;
        }
        b->closed = 1;
        return;
    }
    if (!b->pending || b->pending_id == 0 || id != b->pending_id ||
        !completed) {
        /* H17G D593 has no proven terminal ownership contract. */
        b->closed = 1;
        return;
    }
    old = find(b, b->previous);
    if (old != NULL && b->previous != b->target) {
        old->retired = 1;
        /* Only external allocations get this exact-retirement exemption.
         * The inherited DOD slots remain permanently protected. */
        b->session->live_slots &= ~(UINT32_C(1) <<
            ((old->fb.iova - b->session->board->arena_base) / WINDOW));
    }
    b->current = b->target;
    b->generation++;
    event(b, APPLE_DISPLAY_PRESENT_COMPLETED);
}
void asi_direct_external_init(struct asi_direct_external *b)
{
    memset(b, 0, sizeof(*b));
    b->next_token = 1;
}
int asi_direct_external_acquire(struct asi_direct_external *b,
    struct asi_direct_session *s, struct asi_direct_owner *o)
{
    int status;
    if (b == NULL || s == NULL || o == NULL)
        return ASI_DIRECT_SESSION_ERR_ARGUMENT;
    if (b->closing)
        return ASI_DIRECT_SESSION_ERR_STATE;
    if (b->active)
        return healthy(b) && !b->closed ? 0 : ASI_DIRECT_SESSION_ERR_STATE;
    if (b->closed || !s->started || s->crashed || s->dart_stopped ||
        s->dcpep.channel_dirty || s->scanout_opaque != NULL ||
        !o->panel_on || !o->surface_attached || !o->attach.completed ||
        o->flip.drawing || o->flip.degraded || o->first_failure_kind != 0)
        return ASI_DIRECT_SESSION_ERR_STATE;
    status = asi_direct_owner_flip_settle(o, s);
    if (status != 0 || o->flip.in_flight)
        return ASI_DIRECT_SESSION_ERR_BUSY;
    b->session = s;
    b->inherited = o->surface;
    b->last_id = s->client.last_swap_id;
    b->active = 1;
    s->scanout_opaque = b;
    s->scanout_prepare = prepare;
    s->scanout_event = completion;
    return 0;
}
int asi_direct_external_map(struct asi_direct_external *b, const uint64_t *pages,
    uint32_t count, uint32_t width, uint32_t height, uint32_t stride,
    uint32_t format, uint64_t *token, uint64_t *dva)
{
    struct asi_direct_external_surface *f = NULL;
    struct ntasi_dart_handoff_runtime *dart;
    struct asi_direct_stream_context *sc;
    uint64_t bytes, base = 0, pte;
    uint32_t i, done = 0;
    int status = NTASI_DART_HANDOFF_ERR_CAPACITY;
    if (b == NULL || token == NULL || dva == NULL || pages == NULL)
        return ASI_DIRECT_SESSION_ERR_ARGUMENT;
    *token = *dva = 0;
    bytes = (uint64_t)stride * height;
    if (!b->active || b->closed || b->closing || !healthy(b))
        return ASI_DIRECT_SESSION_ERR_STATE;
    uint32_t max_stride = (width <= 16384u) ? ((width * 4u + 127u) & ~127u) : 0u;
    if ((format != APPLE_DISPLAY_FMT_BGRA8888 &&
         format != APPLE_DISPLAY_FMT_X2R10G10B10) ||
        width < 32u || height < 32u ||
        width > b->inherited.width || height > b->inherited.height ||
        (uint64_t)b->inherited.width > (uint64_t)width * 4u ||
        (uint64_t)b->inherited.height > (uint64_t)height * 4u ||
        stride < width * 4u || (stride & 63u) != 0u ||
        stride > max_stride ||
        bytes == 0 || count == 0 || count > NTASI_DART_HANDOFF_TABLE_ENTRIES ||
        (bytes + PAGE - 1u) / PAGE != count || b->next_token == UINT64_MAX)
        { release_if_empty(b); return ASI_DIRECT_SESSION_ERR_ARGUMENT; }
    {
        const bool is_t8020 =
            b->session->board != NULL && b->session->board->dart_t8020 != 0u;
        const bool is_gen3 =
            b->session->board != NULL && b->session->board->dart_gen3 != 0u;
        const struct ntasi_dart_params *dart_params =
            is_t8020 ? &ntasi_dart_params_t8020
                     : (is_gen3 ? &ntasi_dart_params_gen3
                                : &ntasi_dart_params_t8110);
        for (i = 0; i < count; i++)
            if (pages[i] == 0 ||
                (is_t8020 && (pages[i] >> 36u) != 0u) ||
                ntasi_dart_pte_encode(dart_params, pages[i], 0, &pte) !=
                    NTASI_DART_OK)
                { release_if_empty(b); return ASI_DIRECT_SESSION_ERR_ARGUMENT; }
    }
    for (i = 0; i < ASI_DIRECT_EXTERNAL_SURFACES; i++)
        if (b->surfaces[i].token == 0) { f = &b->surfaces[i]; break; }
    if (f == NULL)
        return ASI_DIRECT_SESSION_ERR_BUSY;
    dart = &b->session->dart[ASI_DIRECT_STREAM_SCANOUT];
    sc = &b->session->streams[ASI_DIRECT_STREAM_SCANOUT];
    for (i = 0; i < dart->window_count; i++) {
        base = dart->iova_base + (uint64_t)i * WINDOW;
        if ((b->session->live_slots & (UINT32_C(1) << i)) == 0 &&
            ntasi_dart_handoff_range_available(dart, base,
                NTASI_DART_HANDOFF_TABLE_ENTRIES) == 0) {
            status = 0;
            break;
        }
    }
    if (status != 0) {
        release_if_empty(b);
        return ASI_DIRECT_SESSION_ERR_BUSY;
    }
    memset(f, 0, sizeof(*f));
    f->token = b->next_token++;
    f->fb = b->inherited;
    f->fb.width = width;
    f->fb.height = height;
    f->fb.stride = stride;
    f->fb.iova = base;
    f->fb.length = (uint64_t)count * PAGE;
    f->fb.format = format == APPLE_DISPLAY_FMT_X2R10G10B10
                       ? ASI_DIRECT_SCANOUT_L10R
                       : ASI_DIRECT_SCANOUT_BGRA8;
    f->fb.colorspace = 0u;
    f->fb.xfer_func = 0u;
    f->fb.edr_headroom_x1000 = 0u;
    f->retired = 1; /* never submitted */
    {
        uint32_t max_chunk = b->session->board->require_range_inv ? 64u : count;
        while (done < count) {
            uint32_t n = count - done > max_chunk ? max_chunk : count - done;
            sc->range_first = base + (uint64_t)done * PAGE;
            sc->range_last = sc->range_first + (uint64_t)n * PAGE - 1u;
            sc->range_pending = 1;
            status = ntasi_dart_handoff_map_pages_at(dart, sc->range_first,
                                                    pages + done, n);
            sc->range_pending = 0;
            if (status == 0 || status == NTASI_DART_HANDOFF_ERR_INVALIDATE ||
                dart->faulted) {
                done += n;
                f->mapped = (uint64_t)done * PAGE;
            }
            if (status != 0)
                break;
        }
    }
    if (status != 0 && f->mapped == 0) {
        memset(f, 0, sizeof(*f));
        release_if_empty(b);
        return ASI_DIRECT_SESSION_ERR_SCANOUT;
    }
    /* Failure with ownership is deliberately not rolled back invisibly. */
    f->ready = status == 0;
    *token = f->token;
    *dva = base;
    return status == 0 ? 0 : ASI_DIRECT_SESSION_ERR_BUSY;
}
static int settle_cursor(struct asi_direct_external *b)
{
    struct asi_direct_session *s = b->session;
    uint64_t deadline;
    uint32_t quiet = 0;

    if (!b->cursor_pending)
        return 0;
    if (!healthy(b) || b->closed)
        return ASI_DIRECT_SESSION_ERR_STATE;
    deadline = s->ops.now_us(s->opaque) + ASI_DIRECT_SWAP_COMPLETE_US;
    while (b->cursor_pending && !b->closed && healthy(b) &&
           s->ops.now_us(s->opaque) < deadline) {
        uint32_t handled = 0;
        int status = asi_direct_session_service(s, 64, &handled);
        if (status != ASI_DIRECT_SESSION_OK)
            return status;
        if (!b->cursor_pending)
            break;
        if (handled == 0) {
            if (++quiet >= s->config.poll_limit || s->ops.pump(s->opaque) != 0)
                break;
        } else {
            quiet = 0;
        }
    }
    return (!b->cursor_pending && !b->closed && healthy(b))
               ? ASI_DIRECT_SESSION_OK
               : ASI_DIRECT_SESSION_ERR_BUSY;
}
int asi_direct_external_settle_cursor(struct asi_direct_external *b)
{
    if (b == NULL)
        return ASI_DIRECT_SESSION_ERR_ARGUMENT;
    return settle_cursor(b);
}
int asi_direct_external_set_surface_color(struct asi_direct_external *b,
    uint64_t token, uint8_t colorspace, uint8_t xfer_func,
    uint32_t edr_headroom_x1000)
{
    struct asi_direct_external_surface *f;
    if (b == NULL || token == 0)
        return ASI_DIRECT_SESSION_ERR_ARGUMENT;
    if (!b->active || b->closed || !healthy(b))
        return ASI_DIRECT_SESSION_ERR_STATE;
    f = find(b, token);
    if (f == NULL || !f->ready)
        return ASI_DIRECT_SESSION_ERR_ARGUMENT;
    f->fb.colorspace = colorspace;
    f->fb.xfer_func = xfer_func;
    f->fb.edr_headroom_x1000 = edr_headroom_x1000;
    return 0;
}
int asi_direct_external_reconfigure(struct asi_direct_external *b,
    uint64_t token, uint32_t width, uint32_t height, uint32_t stride)
{
    struct asi_direct_external_surface *f;
    uint32_t max_stride;
    uint64_t bytes;

    if (b == NULL)
        return ASI_DIRECT_SESSION_ERR_ARGUMENT;
    if (!b->active || b->closed || b->closing || !healthy(b))
        return ASI_DIRECT_SESSION_ERR_STATE;
    f = find(b, token);
    if (f == NULL || !f->ready)
        return ASI_DIRECT_SESSION_ERR_ARGUMENT;
    if (!f->retired)
        return ASI_DIRECT_SESSION_ERR_BUSY;
    max_stride = (width <= 16384u) ? ((width * 4u + 127u) & ~127u) : 0u;
    bytes = (uint64_t)stride * height;
    if (width < 32u || height < 32u ||
        width > b->inherited.width || height > b->inherited.height ||
        (uint64_t)b->inherited.width > (uint64_t)width * 4u ||
        (uint64_t)b->inherited.height > (uint64_t)height * 4u ||
        stride < width * 4u || (stride & 63u) != 0u ||
        stride > max_stride || bytes == 0u || bytes > f->mapped)
        return ASI_DIRECT_SESSION_ERR_ARGUMENT;
    f->fb.width = width;
    f->fb.height = height;
    f->fb.stride = stride;
    return 0;
}
int asi_direct_external_present(struct asi_direct_external *b, uint64_t token,
    uint32_t nits, uint32_t *swap_id)
{
    struct asi_direct_external_surface *f;
    struct asi_direct_swap_result r;
    int status;
    if (b == NULL || swap_id == NULL)
        return ASI_DIRECT_SESSION_ERR_ARGUMENT;
    *swap_id = 0;
    if (!b->active || b->closed || !healthy(b))
        return ASI_DIRECT_SESSION_ERR_STATE;
    if (b->closing && token != 0)
        return ASI_DIRECT_SESSION_ERR_BUSY;
    if (b->pending || b->event_ready)
        return ASI_DIRECT_SESSION_ERR_BUSY;
    if (b->cursor_pending) {
        status = settle_cursor(b);
        if (status != ASI_DIRECT_SESSION_OK)
            return status;
    }
    f = find(b, token);
    if (token != 0 && (f == NULL || !f->ready))
        return ASI_DIRECT_SESSION_ERR_ARGUMENT;
    b->pending = 1;
    b->pending_id = 0;
    b->previous = b->current;
    b->target = token;
    b->published_id = swap_id;
    if (f != NULL) f->retired = 0;
    status = asi_direct_session_present_scanout(b->session,
        f != NULL ? &f->fb : &b->inherited, nits, &r);
    b->published_id = NULL;
    if (!b->pending) /* exact reentrant D590 wins */
        return 0;
    if (b->pending_id == 0) {
        b->pending = 0; /* no A408 was issued */
        if (f != NULL && token != b->current) {
            f->retired = 1;
            b->session->live_slots &= ~(UINT32_C(1) <<
                ((f->fb.iova - b->session->board->arena_base) / WINDOW));
        }
        if (!healthy(b)) b->closed = 1;
        return status;
    }
    if (status != 0) {
        if (r.submit_ret != 0) { /* syntactically valid rejection */
            if (f != NULL && token != b->current) {
                f->retired = 1;
                b->session->live_slots &= ~(UINT32_C(1) <<
                    ((f->fb.iova - b->session->board->arena_base) / WINDOW));
            }
            event(b, APPLE_DISPLAY_PRESENT_ABANDONED);
        } else {
            b->closed = 1; /* exact late D590 can still retire old */
        }
    }
    return status;
}
int asi_direct_external_retired(struct asi_direct_external *b, uint64_t token,
    uint32_t *retired)
{
    struct asi_direct_external_surface *f;
    if (b == NULL || retired == NULL)
        return ASI_DIRECT_SESSION_ERR_ARGUMENT;
    *retired = 0;
    f = find(b, token);
    if (f == NULL) return ASI_DIRECT_SESSION_ERR_ARGUMENT;
    *retired = f->retired && token != b->current &&
        (!b->pending || (token != b->previous && token != b->target));
    return 0;
}
int asi_direct_external_unmap(struct asi_direct_external *b, uint64_t token)
{
    struct asi_direct_external_surface *f;
    struct asi_direct_stream_context *sc;
    uint32_t retired;
    int status;
    if (asi_direct_external_retired(b, token, &retired) != 0)
        return ASI_DIRECT_SESSION_ERR_ARGUMENT;
    if (!retired || !(healthy(b) || dark(b)))
        return ASI_DIRECT_SESSION_ERR_BUSY;
    f = find(b, token);
    sc = &b->session->streams[ASI_DIRECT_STREAM_SCANOUT];
    sc->range_first = f->fb.iova;
    sc->range_last = f->fb.iova + f->mapped - 1u;
    sc->range_pending = 1;
    sc->range_dark = dark(b) ? 1u : 0u;
    status = ntasi_dart_handoff_unmap(
        &b->session->dart[ASI_DIRECT_STREAM_SCANOUT], f->fb.iova, f->mapped);
    sc->range_pending = 0;
    sc->range_dark = 0;
    if (status != 0) return ASI_DIRECT_SESSION_ERR_BUSY;
    memset(f, 0, sizeof(*f));
    release_if_empty(b);
    return 0;
}
int asi_direct_external_event(struct asi_direct_external *b,
    struct apple_display_present_completion *out)
{
    if (!b->event_ready) return 0;
    *out = b->event;
    b->event_ready = 0;
    release_if_empty(b);
    return 1;
}

static int settle_pending(struct asi_direct_external *b)
{
    struct asi_direct_session *s = b->session;
    uint64_t deadline;
    uint32_t quiet = 0;

    if (!b->pending && !b->cursor_pending)
        return 0;
    if (!healthy(b) || b->closed)
        return ASI_DIRECT_SESSION_ERR_STATE;
    if (b->cursor_pending)
        return settle_cursor(b);
    deadline = s->ops.now_us(s->opaque) + ASI_DIRECT_SWAP_COMPLETE_US;
    while (b->pending && !b->closed && healthy(b) &&
           s->ops.now_us(s->opaque) < deadline) {
        uint32_t handled = 0;
        int status = asi_direct_session_service(s, 64, &handled);
        if (status != ASI_DIRECT_SESSION_OK)
            return status;
        if (!b->pending)
            break;
        if (handled == 0) {
            if (++quiet >= s->config.poll_limit || s->ops.pump(s->opaque) != 0)
                break;
        } else {
            quiet = 0;
        }
    }
    return (!b->pending && !b->closed && healthy(b))
               ? ASI_DIRECT_SESSION_OK
               : ASI_DIRECT_SESSION_ERR_BUSY;
}

static const struct asi_direct_scanout *active_surface(
    struct asi_direct_external *b, const struct asi_direct_owner *o)
{
    struct asi_direct_external_surface *f = find(b, b->current);
    if (f != NULL && f->ready)
        return &f->fb;
    return o->surface_attached ? &o->surface : &b->inherited;
}

int asi_direct_external_set_brightness(struct asi_direct_external *b,
    struct asi_direct_owner *o, uint32_t nits)
{
    struct asi_direct_swap_result result;
    const struct asi_direct_scanout *fb;
    int status;

    if (b == NULL || o == NULL)
        return ASI_DIRECT_SESSION_ERR_ARGUMENT;
    if (!b->active || b->closed || b->closing || !healthy(b))
        return ASI_DIRECT_SESSION_ERR_STATE;
    if (nits == 0)
        nits = 1;
    if (nits > b->session->board->panel_max_nits)
        nits = b->session->board->panel_max_nits;
    o->last_brightness_nits = nits;
    if (!o->panel_on) {
        o->saved_nits = nits;
        o->brightness_deferred++;
        o->last_brightness_status = ASI_DIRECT_SESSION_OK;
        return ASI_DIRECT_SESSION_OK;
    }
    status = settle_pending(b);
    if (status != ASI_DIRECT_SESSION_OK) {
        o->brightness_failures++;
        o->last_brightness_status = status;
        return status;
    }
    fb = active_surface(b, o);
    b->internal_op = 1;
    b->internal_id = 0;
    b->internal_done = 0;
    status = asi_direct_session_present_scanout(b->session, fb, nits, &result);
    if (status == ASI_DIRECT_SESSION_OK && !b->internal_done) {
        (void)asi_direct_session_wait_swap(b->session, &result,
                                         ASI_DIRECT_SWAP_COMPLETE_US);
    }
    if (status == ASI_DIRECT_SESSION_OK && !b->internal_done && result.submitted) {
        b->closed = 1;
        status = ASI_DIRECT_SESSION_ERR_BUSY;
    }
    b->internal_op = 0;
    b->internal_id = 0;
    b->internal_done = 0;
    if (status == ASI_DIRECT_SESSION_OK) {
        o->saved_nits = nits;
        o->brightness_sets++;
        o->late_seen = b->session->late_submits_accepted;
    } else {
        o->brightness_failures++;
    }
    o->last_brightness_status = status;
    return status;
}

int asi_direct_external_panel_power(struct asi_direct_external *b,
    struct asi_direct_owner *o, struct asi_direct_gate *g, int on)
{
    struct asi_direct_session *s;
    int status;

    if (b == NULL || o == NULL || g == NULL)
        return ASI_DIRECT_SESSION_ERR_ARGUMENT;
    if (on)
        o->d0_requests++;
    else
        o->d3_requests++;
    if (!b->active || b->closed || b->closing ||
        !(on ? healthy_for_power_on(b) : healthy(b))) {
        o->last_status = ASI_DIRECT_SESSION_ERR_STATE;
        return o->last_status;
    }
    s = b->session;
    if ((on != 0) == (o->panel_on != 0) &&
        o->late_seen == s->late_submits_accepted &&
        (!on || s->s2r_state == ASI_DIRECT_S2R_RUNNING)) {
        o->redundant_requests++;
        o->last_status = ASI_DIRECT_SESSION_OK;
        return ASI_DIRECT_SESSION_OK;
    }
    if (s->s2r_state == ASI_DIRECT_S2R_RUNNING) {
        status = settle_pending(b);
        if (status != ASI_DIRECT_SESSION_OK) {
            o->last_status = status;
            return status;
        }
    }
    if (!on) {
        uint32_t level = o->saved_nits;
        if (o->brightness_sets == 0) {
            if (s->client.nits_valid && s->client.reported_nits != 0)
                level = s->client.reported_nits;
            else if (s->mnits_reports != 0 && s->last_millinits / 1000u != 0)
                level = s->last_millinits / 1000u;
        }
        if (level == 0)
            level = ASI_DIRECT_RESTORE_DEFAULT_NITS;
        if (level > s->board->panel_max_nits)
            level = s->board->panel_max_nits;

        g->sleep.nits_before = s->client.nits_valid ? s->client.reported_nits : 0;
        g->sleep.millinits_before = s->mnits_reports ? s->last_millinits : 0;
        g->sleep.restore_nits = level;
        g->sleep.hold_reports = g->sleep.hold_min_nits = 0;
        g->sleep.hold_last_nits = 0;
        g->sleep.hold_mnits_reports = g->sleep.hold_min_millinits = 0;
        s->window = &o->off_window;
        b->internal_op = 1;
        b->internal_id = 0;
        b->internal_done = 0;
        status = asi_direct_session_blank(s, &g->sleep.blank);
        if (status == ASI_DIRECT_SESSION_OK && !b->internal_done) {
            (void)asi_direct_session_wait_swap(s, &g->sleep.blank,
                                             ASI_DIRECT_SWAP_COMPLETE_US);
        }
        if (status == ASI_DIRECT_SESSION_OK && !b->internal_done &&
            g->sleep.blank.submitted) {
            b->closed = 1;
            status = ASI_DIRECT_SESSION_ERR_BUSY;
        }
        b->internal_op = 0;
        b->internal_id = 0;
        b->internal_done = 0;
        if (status != ASI_DIRECT_SESSION_OK) {
            s->window = &o->on_window;
            o->blank_failures++;
            o->last_status = status;
            return status;
        }
        o->saved_nits = level;
        if (s->ops.s2r_power_down != NULL && s->ops.s2r_power_up != NULL) {
            status = asi_direct_session_s2r_suspend(s);
            if (status != ASI_DIRECT_SESSION_OK) {
                s->window = &o->on_window;
                o->blank_failures++;
                o->last_status = status;
                return status;
            }
        }
        o->panel_on = 0;
        o->blanks++;
    } else {
        const struct asi_direct_scanout *fb = active_surface(b, o);
        uint32_t level = o->saved_nits;
        if (level == 0)
            level = ASI_DIRECT_RESTORE_DEFAULT_NITS;
        if (level > s->board->panel_max_nits)
            level = s->board->panel_max_nits;

        g->sleep.after_reports = g->sleep.nits_after = 0;
        g->sleep.after_mnits_reports = g->sleep.after_last_millinits = 0;
        s->window = &o->on_window;
        if (s->s2r_state == ASI_DIRECT_S2R_DOMAINS_OFF ||
            s->s2r_state == ASI_DIRECT_S2R_IDLE_OR_STOPPED ||
            s->s2r_state == ASI_DIRECT_S2R_FAULTED ||
            s->s2r_state == ASI_DIRECT_S2R_REFUSED_OFF) {
            status = asi_direct_session_s2r_resume(s);
            if (status != ASI_DIRECT_SESSION_OK) {
                s->window = &o->off_window;
                o->restore_failures++;
                o->last_status = status;
                return status;
            }
        }
        b->internal_op = 1;
        b->internal_id = 0;
        b->internal_done = 0;
        status = asi_direct_session_present_scanout(s, fb, level, &g->sleep.restore);
        if (status == ASI_DIRECT_SESSION_OK && !b->internal_done) {
            (void)asi_direct_session_wait_swap(s, &g->sleep.restore,
                                             ASI_DIRECT_SWAP_COMPLETE_US);
        }
        if (status == ASI_DIRECT_SESSION_OK && !b->internal_done &&
            g->sleep.restore.submitted) {
            b->closed = 1;
            status = ASI_DIRECT_SESSION_ERR_BUSY;
        }
        b->internal_op = 0;
        b->internal_id = 0;
        b->internal_done = 0;
        if (status != ASI_DIRECT_SESSION_OK) {
            s->window = &o->off_window;
            o->restore_failures++;
            o->last_status = status;
            return status;
        }
        o->panel_on = 1;
        o->restores++;
    }
    o->last_change_us = s->ops.now_us(s->opaque) - s->start_us;
    o->last_status = ASI_DIRECT_SESSION_OK;
    o->late_seen = s->late_submits_accepted;
    return ASI_DIRECT_SESSION_OK;
}

/* F16 C13: the firmware that owned the in-flight A408 is gone. Swap ids
 * restart with the new firmware, so the floor follows the client. */
int asi_direct_external_cold_restarted(struct asi_direct_external *b)
{
    struct asi_direct_external_surface *f;

    if (b == NULL)
        return ASI_DIRECT_SESSION_ERR_ARGUMENT;
    if (!b->active || b->session == NULL || !b->session->started)
        return ASI_DIRECT_SESSION_ERR_STATE;
    if (b->pending) {
        f = find(b, b->target);
        if (f != NULL && b->target != b->current) {
            f->retired = 1;
            b->session->live_slots &= ~(UINT32_C(1) <<
                ((f->fb.iova - b->session->board->arena_base) / WINDOW));
        }
        event(b, APPLE_DISPLAY_PRESENT_ABANDONED);
    }
    b->pending = 0;
    b->pending_id = 0;
    b->published_id = NULL;
    b->internal_op = 0;
    b->internal_id = 0;
    b->internal_done = 0;
    b->cursor_pending = 0;
    b->cursor_id = 0;
    b->last_id = b->session->client.last_swap_id;
    if (b->closing && !b->restore_complete)
        b->closed = 1; /* the restore swap died with the old firmware */
    return b->closed ? ASI_DIRECT_SESSION_ERR_STATE : ASI_DIRECT_SESSION_OK;
}

int asi_direct_external_release_dark(struct asi_direct_external *b,
    const struct asi_direct_owner *o)
{
    struct asi_direct_external_surface *f;

    if (b == NULL || o == NULL)
        return ASI_DIRECT_SESSION_ERR_ARGUMENT;
    if (!b->active || b->closed || b->closing || !healthy(b))
        return ASI_DIRECT_SESSION_ERR_STATE;
    if (o->panel_on || b->pending || b->cursor_pending || b->internal_op)
        return ASI_DIRECT_SESSION_ERR_BUSY;
    if (b->current == 0)
        return ASI_DIRECT_SESSION_OK;
    f = find(b, b->current);
    if (f == NULL)
        return ASI_DIRECT_SESSION_ERR_STATE;
    /* R4: only a swap that replaced the surface, or a cold restart, says the
     * pipe is done with this slot. A blank alone does not. */
    if ((b->session->live_slots & (UINT32_C(1) <<
            ((f->fb.iova - b->session->board->arena_base) / WINDOW))) != 0)
        return ASI_DIRECT_SESSION_ERR_BUSY;
    f->retired = 1;
    if (b->previous == b->current)
        b->previous = 0;
    if (b->target == b->current)
        b->target = 0;
    b->current = 0;
    b->generation++;
    return ASI_DIRECT_SESSION_OK;
}

int asi_direct_external_cursor_present(struct asi_direct_external *b,
    const struct asi_direct_owner *o, uint32_t *submit_ret_out)
{
    struct asi_direct_swap_result r;
    const struct asi_direct_scanout *fb;
    uint32_t level;
    int status;

    if (submit_ret_out != NULL)
        *submit_ret_out = 0u;
    if (b == NULL || o == NULL)
        return ASI_DIRECT_SESSION_ERR_ARGUMENT;
    if (!b->active || b->closed || b->closing || !healthy(b) || !o->panel_on)
        return ASI_DIRECT_SESSION_ERR_STATE;
    if (b->pending || b->cursor_pending || b->event_ready || b->internal_op)
        return ASI_DIRECT_SESSION_ERR_BUSY;
    fb = active_surface(b, o);
    level = o->saved_nits != 0u ? o->saved_nits : ASI_DIRECT_RESTORE_DEFAULT_NITS;
    if (level > b->session->board->panel_max_nits)
        level = b->session->board->panel_max_nits;
    b->cursor_pending = 1;
    b->cursor_id = 0;
    status = asi_direct_session_present_scanout(b->session, fb, level, &r);
    if (submit_ret_out != NULL)
        *submit_ret_out = r.submit_ret;
    if (!b->cursor_pending) /* reentrant D590 already completed it */
        return ASI_DIRECT_SESSION_OK;
    if (b->cursor_id == 0 || status != ASI_DIRECT_SESSION_OK) {
        if (b->cursor_id == 0 || r.submit_ret != 0) {
            /* No A408 submitted, or syntactically rejected by firmware: leave
             * primary scanout healthy and un-poisoned. */
            b->cursor_pending = 0;
            b->cursor_id = 0;
        } else {
            b->closed = 1;
        }
        return status != 0 ? status : ASI_DIRECT_SESSION_ERR_SWAP;
    }
    return ASI_DIRECT_SESSION_OK;
}

int asi_direct_external_quiesce(struct asi_direct_external *b,
    struct asi_direct_session *s, struct asi_direct_owner *o)
{
    int status;
    if (b == NULL || s == NULL || o == NULL)
        return ASI_DIRECT_SESSION_ERR_ARGUMENT;
    if (!b->closing) {
        /* This also settles the final DOD flip before its state is frozen. */
        status = asi_direct_external_acquire(b, s, o);
        if (status != 0) return ASI_DIRECT_SESSION_ERR_BUSY;
        b->closing = 1;
        /* o->surface may be the DOD back buffer. NULL restore for shutdown
         * must instead name the permanently mapped POST buffer0. */
        b->inherited = o->flip.enabled ? o->flip.buffer[0] : o->surface;
        b->restore_physical = o->flip.enabled ? o->flip.physical[0]
                                              : o->surface_physical;
    }
    if (b->closed || !healthy(b))
        return ASI_DIRECT_SESSION_ERR_BUSY;
    if (b->restore_complete) return 0;
    if (b->cursor_pending && settle_cursor(b) != ASI_DIRECT_SESSION_OK)
        return ASI_DIRECT_SESSION_ERR_BUSY;
    if (b->pending || b->event_ready)
        return ASI_DIRECT_SESSION_ERR_BUSY;
    if (!b->restore_issued) {
        uint32_t level = o->saved_nits != 0 ? o->saved_nits
                                            : ASI_DIRECT_RESTORE_DEFAULT_NITS;
        if (level > b->session->board->panel_max_nits)
            level = b->session->board->panel_max_nits;
        b->restore_generation = b->generation;
        b->restore_issued = 1;
        /* Publish once before A408. Failure never authorizes a blind retry;
         * only the same exact completion may resolve this transaction. */
        status = asi_direct_external_present(b, 0, level, &b->restore_id);
        if (status != 0) return ASI_DIRECT_SESSION_ERR_BUSY;
    }
    if (b->pending || b->event_ready || b->restore_id == 0 ||
        b->last_id != b->restore_id || b->current != 0 ||
        b->generation != b->restore_generation + 1u)
        return ASI_DIRECT_SESSION_ERR_BUSY;
    o->panel_on = 1;
    b->restore_complete = 1;
    return 0;
}

int asi_direct_external_stop_ready(struct asi_direct_external *b,
    struct asi_direct_owner *o)
{
    uint32_t i;
    if (b == NULL || o == NULL)
        return ASI_DIRECT_SESSION_ERR_ARGUMENT;
    if (!b->closing || !b->restore_complete || b->closed || !healthy(b) ||
        b->current != 0 || b->pending || b->cursor_pending || b->event_ready)
        return ASI_DIRECT_SESSION_ERR_BUSY;
    for (i = 0; i < ASI_DIRECT_EXTERNAL_SURFACES; i++)
        if (b->surfaces[i].token != 0)
            return ASI_DIRECT_SESSION_ERR_BUSY;
    if (b->active || b->session->scanout_opaque != NULL)
        return ASI_DIRECT_SESSION_ERR_BUSY;
    /* Exact POST completion already occurred; no second legacy flip_disable
     * RPC (whose old best-effort wait is not a retirement proof) is needed. */
    o->flip.front = 0;
    o->flip.enabled = 0;
    o->surface = b->inherited;
    o->surface_physical = b->restore_physical;
    return 0;
}
