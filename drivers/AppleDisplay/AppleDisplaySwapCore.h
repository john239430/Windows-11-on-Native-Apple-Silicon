/* SPDX-License-Identifier: MIT */
#ifndef ASI_APPLE_DISPLAY_SWAP_CORE_H
#define ASI_APPLE_DISPLAY_SWAP_CORE_H

/*
 * Swap lifetime, surface retirement, and flip-phase policy for the J414s
 * panel. Portable and host-tested: no WDK, no MMIO, no DCP wire format --
 * it consumes events the dcpep layer decodes (drivers/AppleDcp:
 * D589 swap_complete_ap_gated, D592 abort_swap_ap_gated) and answers the
 * three questions a present pipeline has to get right.
 *
 * ---- 1. WHEN IS A SURFACE SAFE TO UNMAP? (the important one) ----
 *
 * Asahi states the hazard and the rule in one comment
 * (drivers/gpu/drm/apple/iomfb_template.c:1335-1354): a framebuffer displaced
 * by a swap must stay alive "until after we get a swap complete for the swap
 * unbinding it", because losing that race means "the display gets IOVA faults
 * and the DCP crashes". Their mechanism is to tag the displaced framebuffer
 * with `dcp->last_swap_id` -- the id of the most recently COMPLETED swap at
 * the moment of displacement (only dcpep_cb_swap_complete writes it,
 * iomfb_template.c:124) -- and to free it once that tag no longer equals
 * `last_swap_id` (iomfb_template.c:741-751 and :1148-1158).
 *
 * This module keeps the rule and makes the transaction explicit. Every
 * reservation is `{swap_id,new,old,state}`; only that swap's exact D589 can
 * commit new and retire old. A local completion generation remains useful
 * telemetry, but never authorizes an unmap. An unknown or earlier D589 is
 * therefore physically powerless against a later surface.
 *
 * This is what replaces v2's requirement that a surface only be provably
 * retired by an adapter power-off plus RTKit quiesce barrier. That barrier
 * remains the correct answer when no completion source exists at all (the
 * iboot fallback path, or dcpep unavailable); it stops being the ONLY answer
 * once D589 is being delivered.
 *
 * ---- 2. WHEN WILL A SWAP NEVER COMPLETE? ----
 *
 * A present that silently never completes is worse on Windows than upstream:
 * it stalls the compositor queue and then TDRs. Three upstream-documented
 * ways a swap receives a definitive firmware verdict:
 *   - D592 abort_swap_ap_gated names the dead swap_id outright
 *     (m1n1 ipc.py:863; Asahi iomfb_template.c:1057-1061).
 *   - A408 returning non-zero: "we'll never get a swap complete event"
 *     (Asahi iomfb_template.c:1133-1143).
 *   - Loss of the display: "after unplug swap will not complete until the
 *     next set_digital_out_mode" (Asahi iomfb_template.c:1034-1039).
 * A bounded deadline does not prove what firmware did. Timeout, transport
 * failure, and parse failure become UNCERTAIN tombstones: both surfaces stay
 * pinned and further presents close until a late exact verdict or a panel-off
 * plus RTKit-quiesce barrier.
 *
 * ---- 3. WHEN DID THE PIXELS ACTUALLY LAND? (advisory only) ----
 *
 * The completion callback does not arrive at the flip. Asahi measured the
 * slack and compensates for it (drivers/gpu/drm/apple/dcp.c:91-129):
 * "Minimal observed duration on DCP with HDMI output was around 2.3 ms".
 * asi_disp_swap_flip_estimate reproduces their correction exactly. Treat the
 * result as ADVISORY: completion is an ordering signal, not a timing signal.
 * Nothing above the adapter should schedule on it.
 *
 * ---- PHASE MODEL (characterised here, deliberately not exported to the
 * render side) ----
 *
 * There is no periodic vblank on this hardware for anyone -- see the D589
 * commentary in drivers/AppleDcp/AppleDcpDcpepCore.h. Any periodic report
 * (for example a future DXGK_INTERRUPT_DISPLAYONLY_VSYNC) has to be
 * manufactured from these one-shot completions, so the phase model lives
 * here, with its failure modes named:
 *
 *   Jitter. A completion timestamp carries 0.5-2.5 ms of slack against an
 *   8.33 ms frame. Snapping the phase to each measurement would import all of
 *   that into the timebase, so corrections are filtered: a fraction
 *   (ASI_DISP_SWAP_PHASE_GAIN_SHIFT) of the error, clamped to
 *   +/- 1/ASI_DISP_SWAP_PHASE_CLAMP_DIVISOR of a frame. With the gain and
 *   resync threshold as they stand the largest correction that can survive
 *   filtering is (frame/2) >> 3 = frame/16, which is already inside the
 *   clamp -- so the clamp is unreachable today and exists so that changing
 *   either constant later cannot silently produce an unbounded step. The
 *   host test asserts that relationship rather than leaving it as a comment.
 *
 *   Discontinuity. A discontinuity CANNOT be detected from the size of the
 *   phase error. Because the estimate rounds to the nearest frame boundary,
 *   the error is bounded by half a frame by construction, and slipping by a
 *   whole frame is arithmetically identical to not slipping at all. Only
 *   three things reveal one: a measurement earlier than the anchor, a gap
 *   longer than the stale window (the anchor stopped being evidence before
 *   the measurement arrived), and the caller saying so with
 *   asi_disp_swap_phase_reset after a modeset, resume, or panel power cycle.
 *   Each resyncs outright and is counted. Anything else is treated as jitter,
 *   because there is no measurement that would distinguish it.
 *
 *   Drift with nothing in flight. No swap means no completion, ever. After
 *   ASI_DISP_SWAP_STALE_FRAMES frames without one the phase is reported
 *   STALE: predictions are still produced, because a caller driving a timer
 *   needs a number, but STALE says the number is extrapolation and not
 *   evidence. This is the honest form of Asahi's mdelay(5) fake vblank
 *   (dcp.c:213-220).
 *
 *   Double-reporting. A late completion landing just after a timer expiry
 *   would otherwise report two vblanks inside one frame.
 *   asi_disp_swap_should_report enforces a minimum spacing of
 *   ASI_DISP_SWAP_COALESCE_NUMERATOR/ASI_DISP_SWAP_COALESCE_DENOMINATOR of a
 *   frame and counts what it coalesces.
 *
 *   Submitting too late. Asahi flags a real penalty: a swap submitted close
 *   to its expected completion "gets a penalty of one frame duration",
 *   halving the effective rate for commit schedulers that aim just before the
 *   flip (dcp.c:96-104). asi_disp_swap_submit_advice reports that window so a
 *   caller can defer rather than earn the penalty.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Swaps tracked concurrently. DCP is driven one synchronous call at a time on
 * this path, so this is slack, not a queue depth target. */
#define ASI_DISP_SWAP_MAX_TRACKED 8u
/* Surfaces whose retirement is being tracked (inherited + a small number of
 * render-owned buffers). */
#define ASI_DISP_SWAP_MAX_SURFACES 8u

/* J414s native timing: 120 Hz -> 8 333 333 ns. */
#define ASI_DISP_SWAP_FRAME_NS_60HZ UINT64_C(16666667)
#define ASI_DISP_SWAP_FRAME_NS_120HZ UINT64_C(8333333)

/* Asahi's compensation constants, in nanoseconds (dcp.c:115-126). */
#define ASI_DISP_SWAP_SLACK_FLOOR_NS UINT64_C(500000)   /* 500 us */
#define ASI_DISP_SWAP_SLACK_CEILING_NS UINT64_C(2500000) /* 2500 us */
#define ASI_DISP_SWAP_SLACK_MAX_CORRECTION_NS UINT64_C(1000000) /* 1000 us */

/* Phase loop filter. */
#define ASI_DISP_SWAP_PHASE_GAIN_SHIFT 3u      /* apply error >> 3 */
#define ASI_DISP_SWAP_PHASE_CLAMP_DIVISOR 8u   /* clamp to +/- frame/8 */
/* Rounding to the nearest boundary bounds the phase error at frame/2; this
 * names that structural bound so the clamp invariant can be asserted. */
#define ASI_DISP_SWAP_PHASE_MAX_ERROR_DIVISOR 2u
#define ASI_DISP_SWAP_STALE_FRAMES 4u
#define ASI_DISP_SWAP_COALESCE_NUMERATOR 3u
#define ASI_DISP_SWAP_COALESCE_DENOMINATOR 4u
/* How close to the predicted flip a submission earns Asahi's one-frame
 * penalty. Their observed floor was 2.3 ms on HDMI; the guard is expressed as
 * a fraction of the frame so it tracks the mode. */
#define ASI_DISP_SWAP_SUBMIT_GUARD_DIVISOR 4u  /* last frame/4 is the penalty window */

enum asi_disp_swap_status {
    ASI_DISP_SWAP_OK = 0,
    ASI_DISP_SWAP_ERR_ARGUMENT = -200,
    ASI_DISP_SWAP_ERR_STATE = -201,
    ASI_DISP_SWAP_ERR_FULL = -202,
    ASI_DISP_SWAP_ERR_NOT_FOUND = -203,
};

enum asi_disp_swap_outcome {
    ASI_DISP_SWAP_OUTCOME_PENDING = 0,
    ASI_DISP_SWAP_OUTCOME_COMPLETED = 1,
    ASI_DISP_SWAP_OUTCOME_ABANDONED = 2,
    /* No firmware verdict was observed.  This is deliberately non-terminal:
     * both sides of the transaction remain pinned until an exact late D589,
     * D592, or a D3 + RTKit quiesce barrier resolves it. */
    ASI_DISP_SWAP_OUTCOME_UNCERTAIN = 3,
};

enum asi_disp_swap_record_state {
    ASI_DISP_SWAP_RECORD_FREE = 0,
    ASI_DISP_SWAP_RECORD_RESERVED = 1,
    ASI_DISP_SWAP_RECORD_PENDING = 2,
    ASI_DISP_SWAP_RECORD_UNCERTAIN = 3,
    ASI_DISP_SWAP_RECORD_COMPLETED = 4,
    ASI_DISP_SWAP_RECORD_ABANDONED = 5,
    ASI_DISP_SWAP_RECORD_QUIESCED = 6,
};

/* Why a swap will never complete. Kept distinct because they need different
 * recovery: ABORTED and REJECTED are firmware verdicts, DISPLAY_LOST clears
 * on the next modeset, DEADLINE means this driver gave up and the firmware
 * may yet be alive. */
enum asi_disp_swap_abandon_reason {
    ASI_DISP_SWAP_ABANDON_ABORTED = 0,      /* D592 abort_swap_ap_gated */
    ASI_DISP_SWAP_ABANDON_REJECTED = 1,     /* A408 returned non-zero */
    ASI_DISP_SWAP_ABANDON_DISPLAY_LOST = 2, /* HPD/mode invalidated */
    ASI_DISP_SWAP_ABANDON_DEADLINE = 3,     /* bounded wait elapsed */
};

enum asi_disp_swap_phase {
    ASI_DISP_SWAP_PHASE_UNLOCKED = 0, /* no completion has ever been observed */
    ASI_DISP_SWAP_PHASE_LOCKED = 1,   /* a recent completion anchors the phase */
    ASI_DISP_SWAP_PHASE_STALE = 2,    /* extrapolating; not evidence */
};

enum asi_disp_swap_submit_advice {
    ASI_DISP_SWAP_SUBMIT_NOW = 0,
    /* Inside the window where Asahi observed a full-frame penalty; a caller
     * that can wait should. */
    ASI_DISP_SWAP_SUBMIT_DEFER = 1,
};

struct asi_disp_swap_record {
    uint32_t swap_id;
    uint64_t new_surface_token;
    uint64_t old_surface_token;
    uint64_t submit_ns;
    uint64_t flip_ns; /* advisory; valid once outcome == COMPLETED */
    uint64_t sequence;
    uint8_t outcome;
    uint8_t reason; /* enum asi_disp_swap_abandon_reason when ABANDONED */
    uint8_t state;
    uint8_t used;
};

struct asi_disp_swap_surface {
    uint64_t token;
    uint8_t retired;
    uint8_t used;
};

struct asi_disp_swap_event {
    uint32_t swap_id;
    uint32_t outcome;
    uint32_t reason;
    uint32_t reserved;
    uint64_t new_surface_token;
    uint64_t old_surface_token;
    uint64_t flip_ns;
    uint64_t completion_generation;
};

struct asi_disp_swap_tracker {
    uint64_t frame_period_ns;
    /* Monotonic count of observed exact completions.  This is diagnostic and
     * callback ordering information only; retirement is transaction-exact. */
    uint64_t completion_generation;
    uint64_t next_sequence;
    uint64_t committed_sequence;
    uint64_t active_surface_token;
    uint64_t logical_surface_token;
    uint64_t phase_anchor_ns;
    uint64_t last_report_ns;
    uint64_t last_completion_ns;
    uint32_t last_completed_swap_id;
    uint8_t have_report;
    uint8_t phase_valid;
    /* Whether a D589 source is known to be delivering. Gates the retirement
     * model this tracker is allowed to advertise. */
    uint8_t has_completion_source;
    /* Once uncertainty or an unknown verdict is observed, no new present may
     * be reserved until the display is quiesced and the tracker reinitialized. */
    uint8_t presents_closed;
    uint8_t quiesced;
    struct asi_disp_swap_record records[ASI_DISP_SWAP_MAX_TRACKED];
    struct asi_disp_swap_surface surfaces[ASI_DISP_SWAP_MAX_SURFACES];
    /* Counters. Every one of these is a distinct failure story; they are the
     * offline-visible evidence a hardware run has to produce. */
    uint32_t submitted_count;
    uint32_t completed_count;
    uint32_t abandoned_count;
    uint32_t unknown_completion_count;
    uint32_t resync_count;
    uint32_t coalesced_count;
    uint32_t deferred_submit_count;
};

/*
 * Pure reproduction of Asahi's flip-time correction (dcp.c:106-129). If
 * `submit_ns` is zero (no recorded submission) the callback instant is
 * returned unchanged, matching their KTIME_MIN branch. Never returns a value
 * later than `callback_ns`, and never earlier than `submit_ns`.
 */
uint64_t asi_disp_swap_flip_estimate(uint64_t submit_ns, uint64_t callback_ns);

int asi_disp_swap_tracker_init(struct asi_disp_swap_tracker *tracker,
                               uint64_t frame_period_ns);

/* Open a new, fixed-rate firmware epoch without discarding surface-retirement
 * knowledge.  This is valid for a pristine tracker or after a physical
 * quiesce barrier; every retained surface must already be retired.  Exact
 * completion/sequence counters remain monotonic across D3 resume, while old
 * terminal transaction ids and phase state are cleared. */
int asi_disp_swap_begin_epoch(struct asi_disp_swap_tracker *tracker,
                              uint64_t frame_period_ns);

/* Record an accepted A408/SET_SURFACE submission. `surface_token` is the
 * caller's opaque handle for the surface this swap scans out; zero means the
 * inherited framebuffer. */
int asi_disp_swap_submitted(struct asi_disp_swap_tracker *tracker,
                            uint32_t swap_id, uint64_t surface_token,
                            uint64_t submit_ns);

/* Reserve {swap_id,new,old} before entering A408.  The caller must publish
 * swap_id to its client before the call, because D589 may run reentrantly.
 * old is captured from the logical submission chain, not inferred later. */
int asi_disp_swap_reserve(struct asi_disp_swap_tracker *tracker,
                          uint32_t swap_id, uint64_t new_surface_token,
                          uint64_t submit_ns);

/* A408 returned a syntactically valid response with Ret == 0.  A completion
 * that arrived reentrantly wins and makes this an idempotent success. */
int asi_disp_swap_accept(struct asi_disp_swap_tracker *tracker,
                         uint32_t swap_id);

/*
 * Record a D589 completion. An exact match commits new and retires old,
 * updates the diagnostic completion count/phase, and reports the advisory
 * flip instant. An unrecorded swap_id is counted and closes new presents but
 * retires no surface.
 */
int asi_disp_swap_completed(struct asi_disp_swap_tracker *tracker,
                            uint32_t swap_id, uint64_t callback_ns,
                            uint64_t *flip_ns);

int asi_disp_swap_completed_event(struct asi_disp_swap_tracker *tracker,
                                  uint32_t swap_id, uint64_t callback_ns,
                                  struct asi_disp_swap_event *event);

/* Record a definitive D592/A408-Ret verdict. Nothing reached the panel, so
 * the old surface remains active and the rejected new surface becomes safe. */
int asi_disp_swap_abandoned(struct asi_disp_swap_tracker *tracker,
                            uint32_t swap_id,
                            enum asi_disp_swap_abandon_reason reason);

int asi_disp_swap_abandoned_event(
    struct asi_disp_swap_tracker *tracker, uint32_t swap_id,
    enum asi_disp_swap_abandon_reason reason,
    struct asi_disp_swap_event *event);

/* Mark a transport/parse/deadline result indeterminate.  This never emits a
 * terminal event and never releases either surface. */
int asi_disp_swap_uncertain(struct asi_disp_swap_tracker *tracker,
                            uint32_t swap_id,
                            enum asi_disp_swap_abandon_reason reason);

/* D3 panel-off plus successful RTKit quiesce is the physical retirement
 * barrier.  It resolves all remaining tombstones and makes tracked surfaces
 * safe to forget.  Returns the number of terminal events copied. */
uint32_t asi_disp_swap_quiesce(struct asi_disp_swap_tracker *tracker,
                              enum asi_disp_swap_abandon_reason reason,
                              struct asi_disp_swap_event *events,
                              uint32_t event_capacity);

bool asi_disp_swap_presents_closed(
    const struct asi_disp_swap_tracker *tracker);

/* A latched surface alone needs no further completion polling. */
bool asi_disp_swap_has_pending(const struct asi_disp_swap_tracker *tracker);

/* True while any nonterminal swap or non-retired external surface still owns
 * physical pages. A NULL tracker fails closed. */
bool asi_disp_swap_has_live_ownership(
    const struct asi_disp_swap_tracker *tracker);

/* True while any nonterminal swap with an external surface token (!= 0) or
 * any non-retired external surface still owns physical pages. Inherited-only
 * boot swaps (token == 0) do not count. A NULL tracker fails closed. */
bool asi_disp_swap_has_external_ownership(
    const struct asi_disp_swap_tracker *tracker);

/* Fail closed when firmware has opened a transaction that the host cannot
 * represent safely. Existing records and surfaces remain owned until their
 * exact verdict or a physical quiesce barrier. */
void asi_disp_swap_close_presents(struct asi_disp_swap_tracker *tracker);

/* Look up a tracked swap's outcome. */
int asi_disp_swap_outcome(const struct asi_disp_swap_tracker *tracker,
                          uint32_t swap_id, enum asi_disp_swap_outcome *outcome,
                          enum asi_disp_swap_abandon_reason *reason);

/* Mark swaps with no exact verdict by their deadline UNCERTAIN.  Returns the
 * number newly marked; it does not authorize retirement. */
uint32_t asi_disp_swap_expire(struct asi_disp_swap_tracker *tracker,
                              uint64_t now_ns, uint64_t deadline_ns);

/* Begin tracking a surface's retirement. */
int asi_disp_swap_surface_track(struct asi_disp_swap_tracker *tracker,
                                uint64_t surface_token);

/* Compatibility helper: marks a tracked surface non-retired.  Exact present
 * transactions should use asi_disp_swap_reserve instead. */
int asi_disp_swap_surface_displaced(struct asi_disp_swap_tracker *tracker,
                                    uint64_t surface_token);

/*
 * True only after the exact transaction which named the surface as `old`
 * completed, or after a D3 + RTKit quiesce barrier.  An unknown surface is
 * reported not retired because "unknown" must never mean "safe to unmap".
 */
bool asi_disp_swap_surface_retired(const struct asi_disp_swap_tracker *tracker,
                                   uint64_t surface_token);

int asi_disp_swap_surface_forget(struct asi_disp_swap_tracker *tracker,
                                 uint64_t surface_token);

/*
 * Current phase state, and the next predicted flip instant strictly after
 * `now_ns`. `next_flip_ns` is only written when the result is LOCKED or
 * STALE. A STALE result still yields a number: a caller pacing a timer needs
 * one. It is extrapolation, and the enum says so.
 */
enum asi_disp_swap_phase asi_disp_swap_phase_state(
    const struct asi_disp_swap_tracker *tracker, uint64_t now_ns,
    uint64_t *next_flip_ns);

/*
 * Declare the phase broken. The only way a caller can report a discontinuity
 * the arithmetic cannot see: a modeset, a resume, or a panel power cycle.
 * Leaves swap and surface tracking untouched -- exact retirement owes
 * nothing to the phase.
 */
void asi_disp_swap_phase_reset(struct asi_disp_swap_tracker *tracker);

/* ---- Capability pairing ----
 *
 * Double buffering needs BOTH halves, and neither alone is any use:
 *
 *   - Completions without exact transaction correlation cannot prove that a
 *     SPECIFIC buffer left the panel.
 *   - Exact retirement without a completion source never receives a verdict,
 *     so normal-path retirement cannot occur.
 *
 * The render side asserts that pairing when it reads the v3 caps. This is the
 * producing half: the display side must never REPORT the pair unless it holds.
 * Reporting exact retirement with no completion source would be a
 * promise that a surface will eventually retire when in fact it never can --
 * the render driver would wait forever on an UnmapScanout that cannot succeed.
 *
 * Call asi_disp_swap_set_completion_source once the dcpep path is known to be
 * delivering D589; leave it false for the iboot fallback or when DCP takeover
 * is disabled. asi_disp_swap_caps then derives both fields together so they
 * cannot be set independently and drift apart.
 */
enum asi_disp_swap_retirement {
    /* Mirrors APPLE_DISPLAY_RETIREMENT_QUIESCE_BARRIER. */
    ASI_DISP_SWAP_RETIREMENT_QUIESCE = 0,
    /* Numeric value retained for ABI compatibility; semantics are now exact
     * swap-transaction retirement, never a generic generation advance. */
    ASI_DISP_SWAP_RETIREMENT_GENERATION = 1,
    ASI_DISP_SWAP_RETIREMENT_EXACT = 1,
};

void asi_disp_swap_set_completion_source(struct asi_disp_swap_tracker *tracker,
                                         bool present);

/* Derives the pair. `*has_completion` and `*retirement` are always written. */
void asi_disp_swap_caps(const struct asi_disp_swap_tracker *tracker,
                        bool *has_completion,
                        enum asi_disp_swap_retirement *retirement);

/*
 * Anti-double-report guard for a caller manufacturing a periodic signal.
 * Returns false, and counts a coalesce, when `now_ns` is closer than
 * 3/4 of a frame to the previous accepted report.
 */
bool asi_disp_swap_should_report(struct asi_disp_swap_tracker *tracker,
                                 uint64_t now_ns);

/* Whether submitting at `now_ns` lands in the window where Asahi observed a
 * full-frame penalty (dcp.c:96-104). */
enum asi_disp_swap_submit_advice asi_disp_swap_submit_advice(
    struct asi_disp_swap_tracker *tracker, uint64_t now_ns);

#endif
