/* SPDX-License-Identifier: MIT */
#include "AppleDisplaySwapCore.h"

#include <string.h>

static int record_is_terminal(const struct asi_disp_swap_record *record);

uint64_t asi_disp_swap_flip_estimate(uint64_t submit_ns, uint64_t callback_ns)
{
    uint64_t delta;
    uint64_t correction;

    /* Asahi's KTIME_MIN branch: no recorded submission, no correction
     * (dcp.c:124-126). */
    if (submit_ns == 0 || callback_ns <= submit_ns)
        return callback_ns;

    delta = callback_ns - submit_ns;
    if (delta <= ASI_DISP_SWAP_SLACK_FLOOR_NS)
        return callback_ns; /* delta <= 500us -> flip = now */
    if (delta >= ASI_DISP_SWAP_SLACK_CEILING_NS)
        correction = ASI_DISP_SWAP_SLACK_MAX_CORRECTION_NS; /* now - 1000us */
    else
        correction = (delta - ASI_DISP_SWAP_SLACK_FLOOR_NS) / 2u;

    /* The correction is bounded by construction, but a flip cannot predate
     * the submission that caused it. */
    if (correction > callback_ns - submit_ns)
        correction = callback_ns - submit_ns;
    return callback_ns - correction;
}

int asi_disp_swap_tracker_init(struct asi_disp_swap_tracker *tracker,
                               uint64_t frame_period_ns)
{
    if (tracker == NULL || frame_period_ns == 0)
        return ASI_DISP_SWAP_ERR_ARGUMENT;
    memset(tracker, 0, sizeof(*tracker));
    tracker->frame_period_ns = frame_period_ns;
    return ASI_DISP_SWAP_OK;
}

int asi_disp_swap_begin_epoch(struct asi_disp_swap_tracker *tracker,
                              uint64_t frame_period_ns)
{
    uint32_t i;

    if (tracker == NULL || frame_period_ns == 0)
        return ASI_DISP_SWAP_ERR_ARGUMENT;
    for (i = 0; i < ASI_DISP_SWAP_MAX_TRACKED; i++) {
        if (tracker->records[i].used != 0 &&
            !record_is_terminal(&tracker->records[i])) {
            return ASI_DISP_SWAP_ERR_STATE;
        }
    }
    for (i = 0; i < ASI_DISP_SWAP_MAX_SURFACES; i++) {
        if (tracker->surfaces[i].used != 0 &&
            tracker->surfaces[i].retired == 0) {
            return ASI_DISP_SWAP_ERR_STATE;
        }
    }

    tracker->frame_period_ns = frame_period_ns;
    tracker->committed_sequence = 0;
    tracker->active_surface_token = 0;
    tracker->logical_surface_token = 0;
    tracker->phase_anchor_ns = 0;
    tracker->last_report_ns = 0;
    tracker->last_completion_ns = 0;
    tracker->last_completed_swap_id = 0;
    tracker->have_report = 0;
    tracker->phase_valid = 0;
    tracker->has_completion_source = 0;
    tracker->presents_closed = 0;
    tracker->quiesced = 0;
    memset(tracker->records, 0, sizeof(tracker->records));
    return ASI_DISP_SWAP_OK;
}

static struct asi_disp_swap_record *find_record(
    struct asi_disp_swap_tracker *tracker, uint32_t swap_id)
{
    uint32_t i;

    for (i = 0; i < ASI_DISP_SWAP_MAX_TRACKED; i++) {
        if (tracker->records[i].used != 0 &&
            tracker->records[i].swap_id == swap_id) {
            return &tracker->records[i];
        }
    }
    return NULL;
}

static int record_is_terminal(const struct asi_disp_swap_record *record)
{
    return record->state == ASI_DISP_SWAP_RECORD_COMPLETED ||
           record->state == ASI_DISP_SWAP_RECORD_ABANDONED ||
           record->state == ASI_DISP_SWAP_RECORD_QUIESCED;
}

/* Never recycle a tombstone: RESERVED, PENDING, and UNCERTAIN all retain
 * physical-page ownership until an exact verdict or the quiesce barrier. */
static struct asi_disp_swap_record *take_record(
    struct asi_disp_swap_tracker *tracker)
{
    struct asi_disp_swap_record *oldest = NULL;
    uint32_t i;

    for (i = 0; i < ASI_DISP_SWAP_MAX_TRACKED; i++) {
        if (tracker->records[i].used == 0)
            return &tracker->records[i];
    }
    for (i = 0; i < ASI_DISP_SWAP_MAX_TRACKED; i++) {
        struct asi_disp_swap_record *record = &tracker->records[i];

        if (!record_is_terminal(record))
            continue;
        if (oldest == NULL || record->submit_ns < oldest->submit_ns)
            oldest = record;
    }
    return oldest;
}

static struct asi_disp_swap_surface *find_surface(
    struct asi_disp_swap_tracker *tracker, uint64_t token)
{
    uint32_t i;

    for (i = 0; i < ASI_DISP_SWAP_MAX_SURFACES; i++) {
        if (tracker->surfaces[i].used != 0 &&
            tracker->surfaces[i].token == token) {
            return &tracker->surfaces[i];
        }
    }
    return NULL;
}

static int ensure_surface(struct asi_disp_swap_tracker *tracker,
                          uint64_t token)
{
    uint32_t i;

    /* Token zero is the inherited framebuffer.  It has no render-owned pages
     * and therefore consumes no retirement slot. */
    if (token == 0)
        return ASI_DISP_SWAP_OK;
    if (find_surface(tracker, token) != NULL)
        return ASI_DISP_SWAP_OK;
    for (i = 0; i < ASI_DISP_SWAP_MAX_SURFACES; i++) {
        if (tracker->surfaces[i].used == 0) {
            tracker->surfaces[i].token = token;
            tracker->surfaces[i].retired = 1;
            tracker->surfaces[i].used = 1;
            return ASI_DISP_SWAP_OK;
        }
    }
    return ASI_DISP_SWAP_ERR_FULL;
}

static int record_holds_surface(const struct asi_disp_swap_record *record,
                                uint64_t token)
{
    if (record->used == 0 || record_is_terminal(record))
        return 0;
    return record->new_surface_token == token ||
           record->old_surface_token == token;
}

static void recompute_surface_retirement(struct asi_disp_swap_tracker *tracker)
{
    uint32_t i;
    uint32_t j;

    for (i = 0; i < ASI_DISP_SWAP_MAX_SURFACES; i++) {
        struct asi_disp_swap_surface *surface = &tracker->surfaces[i];

        if (surface->used == 0)
            continue;
        surface->retired = surface->token == tracker->active_surface_token
                               ? 0u
                               : 1u;
        for (j = 0; j < ASI_DISP_SWAP_MAX_TRACKED; j++) {
            if (record_holds_surface(&tracker->records[j], surface->token)) {
                surface->retired = 0;
                break;
            }
        }
    }
}

static void recompute_logical_surface(struct asi_disp_swap_tracker *tracker)
{
    uint64_t newest_sequence = 0;
    uint64_t token = tracker->active_surface_token;
    uint32_t i;

    for (i = 0; i < ASI_DISP_SWAP_MAX_TRACKED; i++) {
        const struct asi_disp_swap_record *record = &tracker->records[i];

        if (record->used == 0 || record_is_terminal(record) ||
            record->sequence < newest_sequence) {
            continue;
        }
        newest_sequence = record->sequence;
        token = record->new_surface_token;
    }
    tracker->logical_surface_token = token;
}

static void fill_event(const struct asi_disp_swap_tracker *tracker,
                       const struct asi_disp_swap_record *record,
                       struct asi_disp_swap_event *event)
{
    if (event == NULL)
        return;
    memset(event, 0, sizeof(*event));
    event->swap_id = record->swap_id;
    event->outcome = record->outcome;
    event->reason = record->reason;
    event->new_surface_token = record->new_surface_token;
    event->old_surface_token = record->old_surface_token;
    event->flip_ns = record->flip_ns;
    event->completion_generation = tracker->completion_generation;
}

int asi_disp_swap_reserve(struct asi_disp_swap_tracker *tracker,
                          uint32_t swap_id, uint64_t new_surface_token,
                          uint64_t submit_ns)
{
    struct asi_disp_swap_record *record;
    int status;

    if (tracker == NULL || tracker->frame_period_ns == 0)
        return ASI_DISP_SWAP_ERR_ARGUMENT;
    if (tracker->presents_closed != 0 || tracker->quiesced != 0)
        return ASI_DISP_SWAP_ERR_STATE;
    record = find_record(tracker, swap_id);
    /* DCP ids may recur after a terminal verdict, but never while a tombstone
     * still exists.  Reusing an uncertain id would make a late D589 ambiguous. */
    if (record != NULL && !record_is_terminal(record))
        return ASI_DISP_SWAP_ERR_STATE;
    status = ensure_surface(tracker, new_surface_token);
    if (status != ASI_DISP_SWAP_OK)
        return status;
    if (record == NULL) {
        record = take_record(tracker);
        if (record == NULL)
            return ASI_DISP_SWAP_ERR_FULL;
    }
    memset(record, 0, sizeof(*record));
    record->swap_id = swap_id;
    record->new_surface_token = new_surface_token;
    record->old_surface_token = tracker->logical_surface_token;
    record->submit_ns = submit_ns;
    record->sequence = ++tracker->next_sequence;
    record->outcome = ASI_DISP_SWAP_OUTCOME_PENDING;
    record->state = ASI_DISP_SWAP_RECORD_RESERVED;
    record->used = 1;
    tracker->logical_surface_token = new_surface_token;
    tracker->submitted_count++;
    recompute_surface_retirement(tracker);
    return ASI_DISP_SWAP_OK;
}

int asi_disp_swap_accept(struct asi_disp_swap_tracker *tracker,
                         uint32_t swap_id)
{
    struct asi_disp_swap_record *record;

    if (tracker == NULL)
        return ASI_DISP_SWAP_ERR_ARGUMENT;
    record = find_record(tracker, swap_id);
    if (record == NULL)
        return ASI_DISP_SWAP_ERR_NOT_FOUND;
    /* D589 may have completed the exact reservation inside A408. */
    if (record->state == ASI_DISP_SWAP_RECORD_COMPLETED)
        return ASI_DISP_SWAP_OK;
    if (record->state != ASI_DISP_SWAP_RECORD_RESERVED)
        return ASI_DISP_SWAP_ERR_STATE;
    record->state = ASI_DISP_SWAP_RECORD_PENDING;
    return ASI_DISP_SWAP_OK;
}

int asi_disp_swap_submitted(struct asi_disp_swap_tracker *tracker,
                            uint32_t swap_id, uint64_t surface_token,
                            uint64_t submit_ns)
{
    int status = asi_disp_swap_reserve(tracker, swap_id, surface_token,
                                       submit_ns);

    return status == ASI_DISP_SWAP_OK
               ? asi_disp_swap_accept(tracker, swap_id)
               : status;
}

/* Fold a measured flip into the phase estimate. Returns nothing: the phase is
 * advisory and a caller cannot act on the difference between "filtered" and
 * "resynced" beyond reading tracker->resync_count. */
static void update_phase(struct asi_disp_swap_tracker *tracker,
                         uint64_t flip_ns)
{
    uint64_t period = tracker->frame_period_ns;
    uint64_t predicted;
    uint64_t elapsed;
    uint64_t phases;
    uint64_t clamp;
    uint64_t magnitude;
    int ahead;

    if (tracker->phase_valid == 0) {
        tracker->phase_anchor_ns = flip_ns;
        tracker->phase_valid = 1;
        return;
    }
    if (flip_ns < tracker->phase_anchor_ns) {
        /* Time moved backwards relative to the anchor: a resume or a mode
         * change, never jitter. */
        tracker->phase_anchor_ns = flip_ns;
        tracker->resync_count++;
        return;
    }
    /*
     * A gap longer than the stale window means the anchor stopped being
     * evidence before this measurement arrived -- nothing was in flight, so
     * nothing kept the phase honest. Filtering a fresh measurement against a
     * stale anchor would drag the new, correct phase toward an old, wrong
     * one, so snap instead.
     *
     * This, a backwards jump, and an explicit reset are the ONLY ways a
     * discontinuity can be detected. It cannot be inferred from the size of
     * the phase error: the prediction below rounds to the nearest frame
     * boundary, so the error is bounded by half a frame by construction and a
     * one-frame slip is arithmetically indistinguishable from zero slip. A
     * caller that knows the phase broke -- modeset, resume, panel power
     * cycle -- must say so with asi_disp_swap_phase_reset.
     */
    if (flip_ns - tracker->phase_anchor_ns >
        period * ASI_DISP_SWAP_STALE_FRAMES) {
        tracker->phase_anchor_ns = flip_ns;
        tracker->resync_count++;
        return;
    }

    /* Predict the frame boundary nearest this measurement. */
    elapsed = flip_ns - tracker->phase_anchor_ns;
    phases = elapsed / period;
    predicted = tracker->phase_anchor_ns + phases * period;
    if (flip_ns - predicted > period / 2u) {
        phases++;
        predicted = tracker->phase_anchor_ns + phases * period;
    }

    if (flip_ns >= predicted) {
        magnitude = flip_ns - predicted;
        ahead = 1;
    } else {
        magnitude = predicted - flip_ns;
        ahead = 0;
    }

    /* Loop filter: apply a fraction of the error so the 0.5-2.5 ms of
     * callback slack does not become the timebase's jitter. The anchor moves
     * to the PREDICTED boundary plus that fraction, so it advances with time
     * -- an anchor that only ever absorbed corrections would stay pinned to
     * the first completion forever. */
    magnitude >>= ASI_DISP_SWAP_PHASE_GAIN_SHIFT;
    clamp = period / ASI_DISP_SWAP_PHASE_CLAMP_DIVISOR;
    if (magnitude > clamp)
        magnitude = clamp;
    if (ahead != 0)
        tracker->phase_anchor_ns = predicted + magnitude;
    else if (predicted > magnitude)
        tracker->phase_anchor_ns = predicted - magnitude;
    else
        tracker->phase_anchor_ns = predicted;
}

void asi_disp_swap_phase_reset(struct asi_disp_swap_tracker *tracker)
{
    if (tracker == NULL)
        return;
    if (tracker->phase_valid != 0)
        tracker->resync_count++;
    tracker->phase_valid = 0;
    tracker->phase_anchor_ns = 0;
    tracker->have_report = 0;
    tracker->last_report_ns = 0;
    tracker->last_completion_ns = 0;
}

int asi_disp_swap_completed_event(struct asi_disp_swap_tracker *tracker,
                                  uint32_t swap_id, uint64_t callback_ns,
                                  struct asi_disp_swap_event *event)
{
    struct asi_disp_swap_record *record;
    uint64_t estimate;

    if (tracker == NULL || tracker->frame_period_ns == 0)
        return ASI_DISP_SWAP_ERR_ARGUMENT;

    record = find_record(tracker, swap_id);
    if (record == NULL) {
        /* An unknown D589 is evidence of a protocol disagreement, not proof
         * that any particular render-owned surface retired. */
        tracker->unknown_completion_count++;
        tracker->presents_closed = 1;
        estimate = callback_ns;
        tracker->completed_count++;
        tracker->last_completed_swap_id = swap_id;
        tracker->last_completion_ns = callback_ns;
        update_phase(tracker, estimate);
        return ASI_DISP_SWAP_ERR_NOT_FOUND;
    }
    if (record->state == ASI_DISP_SWAP_RECORD_COMPLETED)
        return ASI_DISP_SWAP_ERR_STATE;
    if (record->state == ASI_DISP_SWAP_RECORD_ABANDONED &&
        record->reason == (uint8_t)ASI_DISP_SWAP_ABANDON_ABORTED) {
        return ASI_DISP_SWAP_ERR_STATE;
    }
    if (record->state == ASI_DISP_SWAP_RECORD_QUIESCED)
        return ASI_DISP_SWAP_ERR_STATE;

    estimate = asi_disp_swap_flip_estimate(record->submit_ns, callback_ns);
    record->outcome = ASI_DISP_SWAP_OUTCOME_COMPLETED;
    record->state = ASI_DISP_SWAP_RECORD_COMPLETED;
    record->flip_ns = estimate;

    tracker->completion_generation++;
    tracker->completed_count++;
    tracker->last_completed_swap_id = swap_id;
    tracker->last_completion_ns = callback_ns;
    if (record->sequence >= tracker->committed_sequence) {
        tracker->committed_sequence = record->sequence;
        tracker->active_surface_token = record->new_surface_token;
    }
    recompute_logical_surface(tracker);
    recompute_surface_retirement(tracker);
    update_phase(tracker, estimate);
    fill_event(tracker, record, event);
    return ASI_DISP_SWAP_OK;
}

int asi_disp_swap_completed(struct asi_disp_swap_tracker *tracker,
                            uint32_t swap_id, uint64_t callback_ns,
                            uint64_t *flip_ns)
{
    struct asi_disp_swap_event event;
    int status = asi_disp_swap_completed_event(tracker, swap_id, callback_ns,
                                                &event);

    /* Legacy phase-only callers historically fed uncorrelated D589 samples
     * through this wrapper.  Keep accepting those for timing, while the event
     * API exposes NOT_FOUND so no completion callback or retirement follows. */
    if (status == ASI_DISP_SWAP_ERR_NOT_FOUND)
        return ASI_DISP_SWAP_OK;
    if (status == ASI_DISP_SWAP_OK && flip_ns != NULL)
        *flip_ns = event.flip_ns;
    return status;
}

int asi_disp_swap_abandoned_event(
    struct asi_disp_swap_tracker *tracker, uint32_t swap_id,
    enum asi_disp_swap_abandon_reason reason,
    struct asi_disp_swap_event *event)
{
    struct asi_disp_swap_record *record;

    if (tracker == NULL)
        return ASI_DISP_SWAP_ERR_ARGUMENT;
    record = find_record(tracker, swap_id);
    if (record == NULL)
        return ASI_DISP_SWAP_ERR_NOT_FOUND;
    /* A current D589 may run from inside A408 before the contradictory A408
     * error is parsed.  Completion is the physical verdict and wins. */
    if (record->state == ASI_DISP_SWAP_RECORD_COMPLETED)
        return ASI_DISP_SWAP_ERR_STATE;
    if (record_is_terminal(record))
        return ASI_DISP_SWAP_ERR_STATE;
    record->outcome = ASI_DISP_SWAP_OUTCOME_ABANDONED;
    record->reason = (uint8_t)reason;
    record->state = ASI_DISP_SWAP_RECORD_ABANDONED;
    tracker->abandoned_count++;
    recompute_logical_surface(tracker);
    recompute_surface_retirement(tracker);
    fill_event(tracker, record, event);
    return ASI_DISP_SWAP_OK;
}

int asi_disp_swap_abandoned(struct asi_disp_swap_tracker *tracker,
                            uint32_t swap_id,
                            enum asi_disp_swap_abandon_reason reason)
{
    return asi_disp_swap_abandoned_event(tracker, swap_id, reason, NULL);
}

int asi_disp_swap_uncertain(struct asi_disp_swap_tracker *tracker,
                            uint32_t swap_id,
                            enum asi_disp_swap_abandon_reason reason)
{
    struct asi_disp_swap_record *record;

    if (tracker == NULL)
        return ASI_DISP_SWAP_ERR_ARGUMENT;
    record = find_record(tracker, swap_id);
    if (record == NULL)
        return ASI_DISP_SWAP_ERR_NOT_FOUND;
    if (record->state == ASI_DISP_SWAP_RECORD_COMPLETED)
        return ASI_DISP_SWAP_ERR_STATE;
    if (record_is_terminal(record))
        return ASI_DISP_SWAP_ERR_STATE;
    record->outcome = ASI_DISP_SWAP_OUTCOME_UNCERTAIN;
    record->reason = (uint8_t)reason;
    record->state = ASI_DISP_SWAP_RECORD_UNCERTAIN;
    tracker->presents_closed = 1;
    recompute_surface_retirement(tracker);
    return ASI_DISP_SWAP_OK;
}

int asi_disp_swap_outcome(const struct asi_disp_swap_tracker *tracker,
                          uint32_t swap_id, enum asi_disp_swap_outcome *outcome,
                          enum asi_disp_swap_abandon_reason *reason)
{
    uint32_t i;

    if (tracker == NULL || outcome == NULL)
        return ASI_DISP_SWAP_ERR_ARGUMENT;
    for (i = 0; i < ASI_DISP_SWAP_MAX_TRACKED; i++) {
        const struct asi_disp_swap_record *record = &tracker->records[i];

        if (record->used == 0 || record->swap_id != swap_id)
            continue;
        *outcome = (enum asi_disp_swap_outcome)record->outcome;
        if (reason != NULL)
            *reason = (enum asi_disp_swap_abandon_reason)record->reason;
        return ASI_DISP_SWAP_OK;
    }
    return ASI_DISP_SWAP_ERR_NOT_FOUND;
}

uint32_t asi_disp_swap_expire(struct asi_disp_swap_tracker *tracker,
                              uint64_t now_ns, uint64_t deadline_ns)
{
    uint32_t expired = 0;
    uint32_t i;

    if (tracker == NULL || deadline_ns == 0)
        return 0;
    for (i = 0; i < ASI_DISP_SWAP_MAX_TRACKED; i++) {
        struct asi_disp_swap_record *record = &tracker->records[i];

        if (record->used == 0 ||
            record->outcome != ASI_DISP_SWAP_OUTCOME_PENDING) {
            continue;
        }
        if (now_ns < record->submit_ns ||
            now_ns - record->submit_ns < deadline_ns) {
            continue;
        }
        record->outcome = ASI_DISP_SWAP_OUTCOME_UNCERTAIN;
        record->reason = (uint8_t)ASI_DISP_SWAP_ABANDON_DEADLINE;
        record->state = ASI_DISP_SWAP_RECORD_UNCERTAIN;
        tracker->presents_closed = 1;
        expired++;
    }
    return expired;
}

uint32_t asi_disp_swap_quiesce(struct asi_disp_swap_tracker *tracker,
                              enum asi_disp_swap_abandon_reason reason,
                              struct asi_disp_swap_event *events,
                              uint32_t event_capacity)
{
    uint32_t count = 0;
    uint32_t i;

    if (tracker == NULL)
        return 0;
    tracker->presents_closed = 1;
    tracker->quiesced = 1;
    for (i = 0; i < ASI_DISP_SWAP_MAX_TRACKED; i++) {
        struct asi_disp_swap_record *record = &tracker->records[i];

        if (record->used == 0 || record_is_terminal(record))
            continue;
        record->outcome = ASI_DISP_SWAP_OUTCOME_ABANDONED;
        record->reason = (uint8_t)reason;
        record->state = ASI_DISP_SWAP_RECORD_QUIESCED;
        tracker->abandoned_count++;
        if (events != NULL && count < event_capacity)
            fill_event(tracker, record, &events[count]);
        count++;
    }
    tracker->active_surface_token = 0;
    tracker->logical_surface_token = 0;
    for (i = 0; i < ASI_DISP_SWAP_MAX_SURFACES; i++) {
        if (tracker->surfaces[i].used != 0)
            tracker->surfaces[i].retired = 1;
    }
    return count;
}

bool asi_disp_swap_presents_closed(
    const struct asi_disp_swap_tracker *tracker)
{
    return tracker == NULL || tracker->presents_closed != 0 ||
           tracker->quiesced != 0;
}

bool asi_disp_swap_has_pending(
    const struct asi_disp_swap_tracker *tracker)
{
    uint32_t i;

    if (tracker == NULL)
        return true;
    for (i = 0u; i < ASI_DISP_SWAP_MAX_TRACKED; i++) {
        if (tracker->records[i].used != 0u &&
            !record_is_terminal(&tracker->records[i])) {
            return true;
        }
    }
    return false;
}

bool asi_disp_swap_has_live_ownership(
    const struct asi_disp_swap_tracker *tracker)
{
    uint32_t i;

    if (asi_disp_swap_has_pending(tracker))
        return true;
    for (i = 0u; i < ASI_DISP_SWAP_MAX_SURFACES; i++) {
        if (tracker->surfaces[i].used != 0u &&
            tracker->surfaces[i].retired == 0u) {
            return true;
        }
    }
    return false;
}

bool asi_disp_swap_has_external_ownership(
    const struct asi_disp_swap_tracker *tracker)
{
    uint32_t i;

    if (tracker == NULL)
        return true;
    if (tracker->active_surface_token != 0u ||
        tracker->logical_surface_token != 0u) {
        return true;
    }
    for (i = 0u; i < ASI_DISP_SWAP_MAX_TRACKED; i++) {
        if (tracker->records[i].used != 0u &&
            !record_is_terminal(&tracker->records[i]) &&
            (tracker->records[i].new_surface_token != 0u ||
             tracker->records[i].old_surface_token != 0u)) {
            return true;
        }
    }
    for (i = 0u; i < ASI_DISP_SWAP_MAX_SURFACES; i++) {
        if (tracker->surfaces[i].used != 0u &&
            tracker->surfaces[i].retired == 0u) {
            return true;
        }
    }
    return false;
}

void asi_disp_swap_close_presents(struct asi_disp_swap_tracker *tracker)
{
    if (tracker != NULL)
        tracker->presents_closed = 1u;
}

int asi_disp_swap_surface_track(struct asi_disp_swap_tracker *tracker,
                                uint64_t surface_token)
{
    if (tracker == NULL)
        return ASI_DISP_SWAP_ERR_ARGUMENT;
    return ensure_surface(tracker, surface_token);
}

int asi_disp_swap_surface_displaced(struct asi_disp_swap_tracker *tracker,
                                    uint64_t surface_token)
{
    struct asi_disp_swap_surface *surface;

    if (tracker == NULL)
        return ASI_DISP_SWAP_ERR_ARGUMENT;
    surface = find_surface(tracker, surface_token);
    if (surface == NULL)
        return ASI_DISP_SWAP_ERR_NOT_FOUND;
    surface->retired = 0;
    return ASI_DISP_SWAP_OK;
}

bool asi_disp_swap_surface_retired(const struct asi_disp_swap_tracker *tracker,
                                   uint64_t surface_token)
{
    uint32_t i;

    if (tracker == NULL)
        return false;
    for (i = 0; i < ASI_DISP_SWAP_MAX_SURFACES; i++) {
        const struct asi_disp_swap_surface *surface = &tracker->surfaces[i];

        if (surface->used == 0 || surface->token != surface_token)
            continue;
        return surface->retired != 0;
    }
    /* Unknown surface. "Not tracked" must never read as "safe to unmap". */
    return false;
}

int asi_disp_swap_surface_forget(struct asi_disp_swap_tracker *tracker,
                                 uint64_t surface_token)
{
    struct asi_disp_swap_surface *surface;

    if (tracker == NULL)
        return ASI_DISP_SWAP_ERR_ARGUMENT;
    surface = find_surface(tracker, surface_token);
    if (surface == NULL)
        return ASI_DISP_SWAP_ERR_NOT_FOUND;
    if (surface->retired == 0)
        return ASI_DISP_SWAP_ERR_STATE;
    memset(surface, 0, sizeof(*surface));
    return ASI_DISP_SWAP_OK;
}

void asi_disp_swap_set_completion_source(struct asi_disp_swap_tracker *tracker,
                                         bool present)
{
    if (tracker != NULL)
        tracker->has_completion_source = present ? 1u : 0u;
}

void asi_disp_swap_caps(const struct asi_disp_swap_tracker *tracker,
                        bool *has_completion,
                        enum asi_disp_swap_retirement *retirement)
{
    bool present = tracker != NULL && tracker->has_completion_source != 0;

    if (has_completion != NULL)
        *has_completion = present;
    if (retirement != NULL) {
        /* The pairing, enforced in one place so the two fields cannot be set
         * independently and drift. Generation retirement is only reportable
         * when something can actually advance the generation. */
        *retirement = present ? ASI_DISP_SWAP_RETIREMENT_GENERATION
                              : ASI_DISP_SWAP_RETIREMENT_QUIESCE;
    }
}

enum asi_disp_swap_phase asi_disp_swap_phase_state(
    const struct asi_disp_swap_tracker *tracker, uint64_t now_ns,
    uint64_t *next_flip_ns)
{
    uint64_t period;
    uint64_t elapsed;
    uint64_t phases;
    uint64_t next;

    if (tracker == NULL || tracker->phase_valid == 0)
        return ASI_DISP_SWAP_PHASE_UNLOCKED;

    period = tracker->frame_period_ns;
    if (now_ns <= tracker->phase_anchor_ns) {
        next = tracker->phase_anchor_ns + period;
    } else {
        elapsed = now_ns - tracker->phase_anchor_ns;
        phases = elapsed / period + 1u;
        next = tracker->phase_anchor_ns + phases * period;
    }
    if (next_flip_ns != NULL)
        *next_flip_ns = next;

    if (now_ns > tracker->last_completion_ns &&
        now_ns - tracker->last_completion_ns >
            period * ASI_DISP_SWAP_STALE_FRAMES) {
        return ASI_DISP_SWAP_PHASE_STALE;
    }
    return ASI_DISP_SWAP_PHASE_LOCKED;
}

bool asi_disp_swap_should_report(struct asi_disp_swap_tracker *tracker,
                                 uint64_t now_ns)
{
    uint64_t minimum;

    if (tracker == NULL || tracker->frame_period_ns == 0)
        return false;
    minimum = tracker->frame_period_ns * ASI_DISP_SWAP_COALESCE_NUMERATOR /
              ASI_DISP_SWAP_COALESCE_DENOMINATOR;
    if (tracker->have_report != 0 && now_ns >= tracker->last_report_ns &&
        now_ns - tracker->last_report_ns < minimum) {
        tracker->coalesced_count++;
        return false;
    }
    tracker->last_report_ns = now_ns;
    tracker->have_report = 1;
    return true;
}

enum asi_disp_swap_submit_advice asi_disp_swap_submit_advice(
    struct asi_disp_swap_tracker *tracker, uint64_t now_ns)
{
    uint64_t next = 0;
    uint64_t guard;
    enum asi_disp_swap_phase phase;

    if (tracker == NULL)
        return ASI_DISP_SWAP_SUBMIT_NOW;
    phase = asi_disp_swap_phase_state(tracker, now_ns, &next);
    /* With no trustworthy phase there is no penalty window to avoid, and
     * deferring on a guess would only add latency. */
    if (phase != ASI_DISP_SWAP_PHASE_LOCKED)
        return ASI_DISP_SWAP_SUBMIT_NOW;
    guard = tracker->frame_period_ns / ASI_DISP_SWAP_SUBMIT_GUARD_DIVISOR;
    if (next > now_ns && next - now_ns <= guard) {
        tracker->deferred_submit_count++;
        return ASI_DISP_SWAP_SUBMIT_DEFER;
    }
    return ASI_DISP_SWAP_SUBMIT_NOW;
}
