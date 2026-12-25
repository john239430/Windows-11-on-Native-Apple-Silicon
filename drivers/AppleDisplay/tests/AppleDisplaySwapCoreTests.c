/* SPDX-License-Identifier: MIT */
#include "../AppleDisplaySwapCore.h"

#include <stdio.h>
#include <stdlib.h>

static void check(int condition, const char *what)
{
    if (!condition) {
        printf("apple-display-swap: FAIL: %s\n", what);
        exit(1);
    }
}

#define FRAME ASI_DISP_SWAP_FRAME_NS_120HZ

/* ---- Asahi's flip-time correction, reproduced exactly (dcp.c:106-129) ---- */

static void test_flip_estimate(void)
{
    /* No recorded submission: the callback instant is used unchanged. */
    check(asi_disp_swap_flip_estimate(0, 1000000) == 1000000,
          "no submit time -> callback instant (Asahi KTIME_MIN branch)");

    /* delta <= 500us -> flip = now. */
    check(asi_disp_swap_flip_estimate(1000000, 1000000 + 400000) ==
              1000000 + 400000,
          "delta 400us -> no correction");
    check(asi_disp_swap_flip_estimate(1000000, 1000000 + 500000) ==
              1000000 + 500000,
          "delta exactly 500us -> no correction");

    /* delta >= 2500us -> flip = now - 1000us. */
    check(asi_disp_swap_flip_estimate(0 + 1, 1 + 2500000) ==
              1 + 2500000 - 1000000,
          "delta exactly 2500us -> 1000us correction");
    check(asi_disp_swap_flip_estimate(1, 1 + 8000000) == 1 + 8000000 - 1000000,
          "delta far beyond the ceiling -> correction stays 1000us");

    /* Between the two: flip = now - (delta-500)/2. */
    check(asi_disp_swap_flip_estimate(1, 1 + 2300000) ==
              1 + 2300000 - (2300000 - 500000) / 2,
          "Asahi's measured 2.3 ms HDMI floor lands on the ramp");
    check(asi_disp_swap_flip_estimate(1, 1 + 1500000) ==
              1 + 1500000 - (1500000 - 500000) / 2,
          "delta 1500us -> 500us correction");

    /* The estimate never predates the submission or postdates the callback. */
    check(asi_disp_swap_flip_estimate(1000, 900) == 900,
          "a callback before its submission is passed through unchanged");
}

/* ---- Retirement: the rule that makes double buffering possible ---- */

static void test_surface_retirement(void)
{
    struct asi_disp_swap_tracker t;
    uint64_t now = 1000000;

    check(asi_disp_swap_tracker_init(&t, FRAME) == ASI_DISP_SWAP_OK, "init");

    /* An untracked surface must never read as retired. */
    check(!asi_disp_swap_surface_retired(&t, 0xAAAA),
          "an unknown surface is never reported retired");

    check(asi_disp_swap_surface_track(&t, 0xAAAA) == ASI_DISP_SWAP_OK,
          "track surface A");
    check(asi_disp_swap_surface_track(&t, 0xBBBB) == ASI_DISP_SWAP_OK,
          "track surface B");
    check(asi_disp_swap_surface_retired(&t, 0xAAAA),
          "a mapped surface which was never presented is safe");

    /* Put A on screen first, then use the exact {7,B,A} transaction to
     * displace it. */
    check(asi_disp_swap_submitted(&t, 6, 0xAAAA, now) == ASI_DISP_SWAP_OK,
          "submit swap 6 for A");
    check(asi_disp_swap_completed(&t, 6, now + 1000000, NULL) ==
              ASI_DISP_SWAP_OK,
          "swap 6 completes");
    check(!asi_disp_swap_surface_retired(&t, 0xAAAA), "A is active");
    check(asi_disp_swap_submitted(&t, 7, 0xBBBB, now + FRAME) ==
              ASI_DISP_SWAP_OK,
          "reserve exact swap {7,B,A}");
    check(!asi_disp_swap_surface_retired(&t, 0xAAAA) &&
              !asi_disp_swap_surface_retired(&t, 0xBBBB),
          "both sides stay pinned while swap 7 is pending");

    check(asi_disp_swap_completed(&t, 7, now + FRAME + 2000000, NULL) ==
              ASI_DISP_SWAP_OK,
          "swap 7 completes");
    check(asi_disp_swap_surface_retired(&t, 0xAAAA),
          "only swap 7's exact completion retires its old surface A");
    check(!asi_disp_swap_surface_retired(&t, 0xBBBB),
          "B is on screen and must not be retired by its own completion");

    check(asi_disp_swap_submitted(&t, 8, 0xAAAA, now + FRAME) ==
              ASI_DISP_SWAP_OK,
          "submit swap 8");
    check(asi_disp_swap_abandoned(&t, 8, ASI_DISP_SWAP_ABANDON_ABORTED) ==
              ASI_DISP_SWAP_OK,
          "swap 8 aborted");
    check(!asi_disp_swap_surface_retired(&t, 0xBBBB),
          "a definitive abort leaves the old active surface B pinned");
    check(asi_disp_swap_surface_retired(&t, 0xAAAA),
          "the rejected new surface is safe after the definitive verdict");

    check(asi_disp_swap_surface_forget(&t, 0xAAAA) == ASI_DISP_SWAP_OK,
          "forget A");
    check(!asi_disp_swap_surface_retired(&t, 0xAAAA),
          "a forgotten surface reverts to unknown, not retired");
}

/*
 * A completion whose swap_id was never submitted still advances the
 * retirement clock: scanout demonstrably moved on. It is counted separately
 * so the divergence is visible.
 */
static void test_unknown_completion_never_retires(void)
{
    struct asi_disp_swap_tracker t;

    check(asi_disp_swap_tracker_init(&t, FRAME) == ASI_DISP_SWAP_OK, "init");
    check(asi_disp_swap_surface_track(&t, 1) == ASI_DISP_SWAP_OK, "track");
    check(asi_disp_swap_surface_displaced(&t, 1) == ASI_DISP_SWAP_OK,
          "displace");
    check(asi_disp_swap_completed(&t, 4242, 5000000, NULL) == ASI_DISP_SWAP_OK,
          "completion for an unsubmitted swap remains usable for phase");
    check(t.unknown_completion_count == 1, "unknown completion counted");
    check(!asi_disp_swap_surface_retired(&t, 1),
          "an unknown completion cannot retire a specific surface");
    check(asi_disp_swap_presents_closed(&t),
          "a protocol-divergent completion closes further presents");
}

/* A foreign D589 remains in the totals after a firmware restart. The
 * watchdog must keep polling until the new epoch's own swap completes. */
static void test_polling_after_foreign_completion(void)
{
    struct asi_disp_swap_tracker t;

    check(asi_disp_swap_tracker_init(&t, FRAME) == ASI_DISP_SWAP_OK, "init");
    (void)asi_disp_swap_completed(&t, 4242, 5000000, NULL);
    check(asi_disp_swap_begin_epoch(&t, FRAME) == ASI_DISP_SWAP_OK,
          "new epoch after foreign completion");
    check(asi_disp_swap_submitted(&t, 7, 0, 6000000) == ASI_DISP_SWAP_OK &&
              t.completed_count == t.submitted_count &&
              asi_disp_swap_has_pending(&t),
          "equal lifetime counters must not cancel the new poll");
    check(asi_disp_swap_completed(&t, 7, 7000000, NULL) == ASI_DISP_SWAP_OK &&
              !asi_disp_swap_has_pending(&t),
          "exact completion stops polling");
}

/* Failure modes for external-ownership checks during failed StartDevice
 * cleanup:
 *  1. NULL tracker must fail closed (true).
 *  2. Pending inherited-only boot swap (surface_token == 0) must return false
 *     so failed-start quiesce can stop DCP and fall back to iBoot.
 *  3. Pending or uncertain swap with external surface_token != 0 must return
 *     true so external pages are never released before a physical barrier.
 *  4. Active non-retired external surface must return true until retired. */
static void test_external_ownership_query(void)
{
    struct asi_disp_swap_tracker t;

    check(asi_disp_swap_has_external_ownership(NULL),
          "null tracker fails closed for external ownership");
    check(asi_disp_swap_tracker_init(&t, FRAME) == ASI_DISP_SWAP_OK, "init");
    check(!asi_disp_swap_has_external_ownership(&t),
          "fresh tracker has no external ownership");
    check(asi_disp_swap_submitted(&t, 10, 0, 1000) == ASI_DISP_SWAP_OK &&
              asi_disp_swap_has_live_ownership(&t) &&
              !asi_disp_swap_has_external_ownership(&t),
          "inherited-only boot swap does not count as external ownership");
    check(asi_disp_swap_submitted(&t, 11, 0xCAFEu, 2000) == ASI_DISP_SWAP_OK &&
              asi_disp_swap_has_external_ownership(&t),
          "pending external swap counts as external ownership");
    check(asi_disp_swap_completed(&t, 11, 3000, NULL) == ASI_DISP_SWAP_OK &&
              asi_disp_swap_has_external_ownership(&t),
          "latched external surface remains externally owned until displaced");
    check(asi_disp_swap_submitted(&t, 12, 0, 4000) == ASI_DISP_SWAP_OK &&
              asi_disp_swap_has_external_ownership(&t),
          "displacing swap holds external old_surface_token until completed");
    check(asi_disp_swap_completed(&t, 12, 5000, NULL) == ASI_DISP_SWAP_OK &&
              !asi_disp_swap_has_external_ownership(&t),
          "retired external surface clears external ownership");
}

/* ---- The dead-swap edge ---- */

static void test_abandonment(void)
{
    struct asi_disp_swap_tracker t;
    enum asi_disp_swap_outcome outcome;
    enum asi_disp_swap_abandon_reason reason;

    check(asi_disp_swap_tracker_init(&t, FRAME) == ASI_DISP_SWAP_OK, "init");
    check(asi_disp_swap_submitted(&t, 1, 0, 1000) == ASI_DISP_SWAP_OK, "submit 1");
    check(asi_disp_swap_outcome(&t, 1, &outcome, NULL) == ASI_DISP_SWAP_OK &&
              outcome == ASI_DISP_SWAP_OUTCOME_PENDING,
          "a submitted swap starts pending");

    check(asi_disp_swap_abandoned(&t, 1, ASI_DISP_SWAP_ABANDON_REJECTED) ==
              ASI_DISP_SWAP_OK,
          "A408 rejection abandons the swap");
    check(asi_disp_swap_outcome(&t, 1, &outcome, &reason) == ASI_DISP_SWAP_OK &&
              outcome == ASI_DISP_SWAP_OUTCOME_ABANDONED &&
              reason == ASI_DISP_SWAP_ABANDON_REJECTED,
          "abandon reason preserved");
    check(asi_disp_swap_abandoned(&t, 1, ASI_DISP_SWAP_ABANDON_ABORTED) ==
              ASI_DISP_SWAP_ERR_STATE,
          "a terminal swap cannot be abandoned twice");
    check(asi_disp_swap_submitted(&t, 1, 0, 2000) == ASI_DISP_SWAP_OK,
          "a definitively terminal id may be reused");
    check(asi_disp_swap_abandoned(&t, 1, ASI_DISP_SWAP_ABANDON_ABORTED) ==
              ASI_DISP_SWAP_OK,
          "the reused id owns a distinct exact transaction");
    check(asi_disp_swap_abandoned(&t, 99, ASI_DISP_SWAP_ABANDON_ABORTED) ==
              ASI_DISP_SWAP_ERR_NOT_FOUND,
          "abandoning an unknown swap is reported, not ignored");

    /* A deadline is transport-uncertain, not a physical verdict. */
    check(asi_disp_swap_submitted(&t, 2, 0, 1000000) == ASI_DISP_SWAP_OK,
          "submit 2");
    check(asi_disp_swap_expire(&t, 1000000 + FRAME, 4 * FRAME) == 0,
          "a swap inside its deadline is not expired");
    check(asi_disp_swap_expire(&t, 1000000 + 5 * FRAME, 4 * FRAME) == 1,
          "a swap past its deadline becomes uncertain");
    check(asi_disp_swap_outcome(&t, 2, &outcome, &reason) == ASI_DISP_SWAP_OK &&
              outcome == ASI_DISP_SWAP_OUTCOME_UNCERTAIN &&
              reason == ASI_DISP_SWAP_ABANDON_DEADLINE,
          "deadline tombstone preserves its diagnostic reason");
    check(asi_disp_swap_expire(&t, 1000000 + 9 * FRAME, 4 * FRAME) == 0,
          "expiry is idempotent");

    check(asi_disp_swap_presents_closed(&t),
          "uncertainty closes all subsequent presents");
    check(asi_disp_swap_submitted(&t, 3, 0, 2000000) ==
              ASI_DISP_SWAP_ERR_STATE,
          "no present can pass an unresolved tombstone");
}

/* A full tracker must never evict a pending swap to make room. */
static void test_capacity_protects_pending(void)
{
    struct asi_disp_swap_tracker t;
    uint32_t i;

    check(asi_disp_swap_tracker_init(&t, FRAME) == ASI_DISP_SWAP_OK, "init");
    for (i = 0; i < ASI_DISP_SWAP_MAX_TRACKED; i++)
        check(asi_disp_swap_submitted(&t, i + 1u, 0, 1000 + i) ==
                  ASI_DISP_SWAP_OK,
              "fill the tracker with pending swaps");
    check(asi_disp_swap_submitted(&t, 1000, 0, 9999) == ASI_DISP_SWAP_ERR_FULL,
          "a full tracker refuses rather than forgetting a pending swap");

    check(asi_disp_swap_completed(&t, 1, 20000, NULL) == ASI_DISP_SWAP_OK,
          "retire one slot");
    check(asi_disp_swap_submitted(&t, 1000, 0, 30000) == ASI_DISP_SWAP_OK,
          "a terminal slot is reusable");
}

static void test_reentrant_exact_transactions(void)
{
    struct asi_disp_swap_tracker t;
    struct asi_disp_swap_event event;

    check(asi_disp_swap_tracker_init(&t, FRAME) == ASI_DISP_SWAP_OK, "init");
    check(asi_disp_swap_submitted(&t, 10, 0xA, 1000) == ASI_DISP_SWAP_OK,
          "present A");
    check(asi_disp_swap_completed(&t, 10, 2000, NULL) == ASI_DISP_SWAP_OK,
          "A active");

    check(asi_disp_swap_reserve(&t, 11, 0xB, 3000) == ASI_DISP_SWAP_OK,
          "reserve {11,B,A} before A408");
    check(asi_disp_swap_accept(&t, 11) == ASI_DISP_SWAP_OK,
          "A408 accepts B");
    check(asi_disp_swap_reserve(&t, 12, 0xC, 4000) == ASI_DISP_SWAP_OK,
          "reserve {12,C,B} before entering the next A408");
    check(asi_disp_swap_completed_event(&t, 11, 4500, &event) ==
              ASI_DISP_SWAP_OK,
          "prior D589 is drained reentrantly by A408 for swap 12");
    check(event.old_surface_token == 0xA && event.new_surface_token == 0xB,
          "prior completion retains its own exact transaction");
    check(asi_disp_swap_surface_retired(&t, 0xA),
          "prior D589 retires only A");
    check(!asi_disp_swap_surface_retired(&t, 0xB),
          "prior D589 cannot retire swap 12's old surface B");
    check(asi_disp_swap_accept(&t, 12) == ASI_DISP_SWAP_OK,
          "current A408 acceptance survives prior reentrancy");
    check(asi_disp_swap_completed(&t, 12, 5000, NULL) == ASI_DISP_SWAP_OK,
          "current exact D589");
    check(asi_disp_swap_surface_retired(&t, 0xB) &&
              !asi_disp_swap_surface_retired(&t, 0xC),
          "only swap 12 retires B and activates C");
}

static void test_uncertain_late_verdicts_and_quiesce(void)
{
    struct asi_disp_swap_tracker t;
    enum asi_disp_swap_outcome outcome;
    struct asi_disp_swap_event events[2];

    check(asi_disp_swap_tracker_init(&t, FRAME) == ASI_DISP_SWAP_OK, "init");
    check(asi_disp_swap_submitted(&t, 20, 0xA, 1000) == ASI_DISP_SWAP_OK,
          "present A");
    check(asi_disp_swap_completed(&t, 20, 2000, NULL) == ASI_DISP_SWAP_OK,
          "A active");
    check(asi_disp_swap_submitted(&t, 21, 0xB, 3000) == ASI_DISP_SWAP_OK,
          "present B");
    check(asi_disp_swap_uncertain(&t, 21, ASI_DISP_SWAP_ABANDON_DEADLINE) ==
              ASI_DISP_SWAP_OK,
          "transport timeout creates a tombstone");
    check(!asi_disp_swap_surface_retired(&t, 0xA) &&
              !asi_disp_swap_surface_retired(&t, 0xB),
          "uncertainty pins old and new");
    check(asi_disp_swap_reserve(&t, 21, 0xB, 4000) ==
              ASI_DISP_SWAP_ERR_STATE,
          "uncertain swap id cannot be reused");
    check(asi_disp_swap_completed(&t, 21, 5000, NULL) == ASI_DISP_SWAP_OK,
          "late exact D589 resolves the tombstone");
    check(asi_disp_swap_surface_retired(&t, 0xA) &&
              !asi_disp_swap_surface_retired(&t, 0xB),
          "late completion commits B and retires A");

    check(asi_disp_swap_tracker_init(&t, FRAME) == ASI_DISP_SWAP_OK,
          "reinit for late abort");
    check(asi_disp_swap_submitted(&t, 30, 0xA, 1000) == ASI_DISP_SWAP_OK,
          "present A");
    check(asi_disp_swap_uncertain(&t, 30, ASI_DISP_SWAP_ABANDON_DEADLINE) ==
              ASI_DISP_SWAP_OK,
          "uncertain A");
    check(asi_disp_swap_abandoned(&t, 30, ASI_DISP_SWAP_ABANDON_ABORTED) ==
              ASI_DISP_SWAP_OK,
          "late D592 is definitive");
    check(asi_disp_swap_outcome(&t, 30, &outcome, NULL) == ASI_DISP_SWAP_OK &&
              outcome == ASI_DISP_SWAP_OUTCOME_ABANDONED,
          "late abort resolves the tombstone");
    check(asi_disp_swap_surface_retired(&t, 0xA),
          "aborted never-active new surface becomes safe");

    check(asi_disp_swap_tracker_init(&t, FRAME) == ASI_DISP_SWAP_OK,
          "reinit for quiesce");
    check(asi_disp_swap_submitted(&t, 40, 0xA, 1000) == ASI_DISP_SWAP_OK,
          "present A pending");
    check(asi_disp_swap_uncertain(&t, 40, ASI_DISP_SWAP_ABANDON_DEADLINE) ==
              ASI_DISP_SWAP_OK,
          "A uncertain");
    check(asi_disp_swap_quiesce(&t, ASI_DISP_SWAP_ABANDON_DEADLINE, events,
                                2) == 1,
          "D3 + RTKit barrier resolves one tombstone");
    check(asi_disp_swap_surface_retired(&t, 0xA),
          "quiesce releases all render-owned surfaces");
    {
        uint64_t generation = t.completion_generation;
        uint64_t sequence = t.next_sequence;

        check(asi_disp_swap_begin_epoch(
                  &t, ASI_DISP_SWAP_FRAME_NS_60HZ) == ASI_DISP_SWAP_OK,
              "quiesced tracker begins a fixed 60 Hz resume epoch");
        check(t.frame_period_ns == ASI_DISP_SWAP_FRAME_NS_60HZ &&
                  !asi_disp_swap_presents_closed(&t),
              "resume epoch publishes its exact rate and reopens presents");
        check(t.completion_generation == generation &&
                  t.next_sequence == sequence,
              "resume preserves monotonic completion and sequence counters");
        check(asi_disp_swap_surface_retired(&t, 0xA),
              "resume preserves retired surface knowledge");
        check(asi_disp_swap_reserve(&t, 41, 0xA, 6000) == ASI_DISP_SWAP_OK,
              "retained surface can be presented in the resumed epoch");
        check(asi_disp_swap_begin_epoch(
                  &t, ASI_DISP_SWAP_FRAME_NS_120HZ) ==
                  ASI_DISP_SWAP_ERR_STATE,
              "live transaction prevents an epoch/rate reset");
    }
}

static void test_explicit_admission_close_preserves_ownership(void)
{
    struct asi_disp_swap_tracker t;

    check(asi_disp_swap_tracker_init(&t, ASI_DISP_SWAP_FRAME_NS_60HZ) ==
              ASI_DISP_SWAP_OK,
          "explicit close init");
    check(asi_disp_swap_begin_epoch(&t, ASI_DISP_SWAP_FRAME_NS_60HZ) ==
              ASI_DISP_SWAP_OK,
          "explicit close epoch");
    check(asi_disp_swap_submitted(&t, 77u, 0x7700u, 100u) ==
              ASI_DISP_SWAP_OK,
          "explicit close owns live swap");
    asi_disp_swap_close_presents(&t);
    check(asi_disp_swap_presents_closed(&t),
          "explicit close refuses new presents");
    check(!asi_disp_swap_surface_retired(&t, 0x7700u),
          "explicit close does not retire firmware-owned surface");
    check(asi_disp_swap_reserve(&t, 78u, 0x7800u, 200u) ==
              ASI_DISP_SWAP_ERR_STATE,
          "explicit close fails later admission");
}

static void test_live_ownership_query(void)
{
    struct asi_disp_swap_tracker t;

    check(asi_disp_swap_has_live_ownership(NULL),
          "null live-ownership query fails closed");
    check(asi_disp_swap_tracker_init(&t, FRAME) == ASI_DISP_SWAP_OK,
          "live-ownership init");
    check(!asi_disp_swap_has_live_ownership(&t),
          "fresh tracker owns no external page");
    check(asi_disp_swap_submitted(&t, 90u, 0x9000u, 100u) ==
              ASI_DISP_SWAP_OK,
          "live-ownership submit");
    check(asi_disp_swap_has_live_ownership(&t),
          "pending swap reports live ownership");
    check(asi_disp_swap_completed(&t, 90u, 200u, NULL) ==
              ASI_DISP_SWAP_OK,
          "live-ownership complete");
    check(asi_disp_swap_has_live_ownership(&t),
          "active external surface remains owned after completion");
    check(asi_disp_swap_quiesce(
              &t, ASI_DISP_SWAP_ABANDON_DEADLINE, NULL, 0u) == 0u,
          "physical barrier needs no terminal event for completed swap");
    check(!asi_disp_swap_has_live_ownership(&t),
          "physical barrier releases external ownership");

    check(asi_disp_swap_tracker_init(&t, FRAME) == ASI_DISP_SWAP_OK,
          "token-zero live-ownership init");
    check(asi_disp_swap_submitted(&t, 91u, 0u, 300u) ==
              ASI_DISP_SWAP_OK,
          "token-zero transaction submit");
    check(asi_disp_swap_has_live_ownership(&t),
          "token-zero transaction is live until its exact verdict");
}

static void test_reentrant_completion_overrides_a408_error(void)
{
    struct asi_disp_swap_tracker t;

    check(asi_disp_swap_tracker_init(&t, FRAME) == ASI_DISP_SWAP_OK, "init");
    check(asi_disp_swap_begin_epoch(NULL, FRAME) ==
              ASI_DISP_SWAP_ERR_ARGUMENT,
          "epoch rejects null tracker");
    check(asi_disp_swap_begin_epoch(&t, 0) == ASI_DISP_SWAP_ERR_ARGUMENT,
          "epoch rejects zero period");
    check(asi_disp_swap_reserve(&t, 50, 0xA, 1000) == ASI_DISP_SWAP_OK,
          "reserve before A408");
    check(asi_disp_swap_completed(&t, 50, 1500, NULL) == ASI_DISP_SWAP_OK,
          "D589 arrives inside A408");
    check(asi_disp_swap_abandoned(&t, 50, ASI_DISP_SWAP_ABANDON_REJECTED) ==
              ASI_DISP_SWAP_ERR_STATE,
          "contradictory A408 error cannot roll back physical completion");
    check(t.active_surface_token == 0xA,
          "completed surface remains active");
}

/* ---- Phase model ---- */

static void test_phase_lock_and_jitter_rejection(void)
{
    struct asi_disp_swap_tracker t;
    uint64_t now;
    uint64_t next = 0;
    uint32_t i;

    check(asi_disp_swap_tracker_init(&t, FRAME) == ASI_DISP_SWAP_OK, "init");
    check(asi_disp_swap_phase_state(&t, 0, &next) ==
              ASI_DISP_SWAP_PHASE_UNLOCKED,
          "no completion yet -> UNLOCKED");

    /* A perfectly periodic sequence, measured with alternating slack inside
     * the jitter band. The filter must not let that slack walk the phase. */
    now = 100 * FRAME;
    check(asi_disp_swap_submitted(&t, 1, 0, now - 2000000) == ASI_DISP_SWAP_OK,
          "submit");
    check(asi_disp_swap_completed(&t, 1, now, NULL) == ASI_DISP_SWAP_OK,
          "first completion anchors the phase");
    check(asi_disp_swap_phase_state(&t, now, &next) ==
              ASI_DISP_SWAP_PHASE_LOCKED,
          "a fresh completion -> LOCKED");

    /*
     * A single measurement 800 us late, well inside the jitter band. Snapping
     * would move the anchor the full 800 us; the filter must move it by
     * exactly error >> ASI_DISP_SWAP_PHASE_GAIN_SHIFT.
     *
     * Swap 2 uses a submit instant equal to its callback instant, so the
     * estimator passes it through unchanged while preserving exact
     * correlation (an unknown D589 now correctly closes presents).
     */
    {
        uint64_t anchor = t.phase_anchor_ns;
        uint64_t predicted = anchor + FRAME;

        check(asi_disp_swap_submitted(&t, 2, 0, predicted + 800000) ==
                  ASI_DISP_SWAP_OK,
              "correlate the jitter sample");
        check(asi_disp_swap_completed(&t, 2, predicted + 800000, NULL) ==
                  ASI_DISP_SWAP_OK,
              "a completion 800us late");
        check(t.phase_anchor_ns ==
                  predicted + (800000u >> ASI_DISP_SWAP_PHASE_GAIN_SHIFT),
              "the anchor advances a frame and absorbs only 1/8 of the error");
        check(t.phase_anchor_ns < predicted + 800000u,
              "the anchor is not snapped to the jittered measurement");
        check(t.resync_count == 0, "in-band jitter is not a resync");
    }

    /*
     * Forty frames on a TRUE periodic grid with alternating slack. The anchor
     * must track the grid rather than run away with the noise.
     *
     * Every submission here sits 3 ms before its callback, which is past
     * Asahi's 2.5 ms ceiling, so the estimator subtracts a flat 1 ms from
     * every one of them (dcp.c:120-121). The grid the anchor should converge
     * on is therefore the COMPENSATED one -- comparing against the raw
     * callback instants would be measuring the compensation, not the filter.
     */
    {
        uint64_t true_flip = t.phase_anchor_ns;
        uint64_t expected;
        uint64_t error;

        for (i = 0; i < 40; i++) {
            uint64_t jitter = (i % 2u) == 0 ? 300000u : 0u;

            true_flip += FRAME;
            check(asi_disp_swap_submitted(&t, 100u + i, 0,
                                          true_flip - 3000000) ==
                      ASI_DISP_SWAP_OK,
                  "periodic submit");
            check(asi_disp_swap_flip_estimate(true_flip - 3000000,
                                              true_flip + jitter) ==
                      true_flip + jitter -
                          ASI_DISP_SWAP_SLACK_MAX_CORRECTION_NS,
                  "a 3 ms submit-to-callback gap takes the flat 1 ms correction");
            check(asi_disp_swap_completed(&t, 100u + i, true_flip + jitter,
                                          NULL) == ASI_DISP_SWAP_OK,
                  "periodic completion");
        }
        expected = true_flip - ASI_DISP_SWAP_SLACK_MAX_CORRECTION_NS;
        error = t.phase_anchor_ns > expected ? t.phase_anchor_ns - expected
                                             : expected - t.phase_anchor_ns;
        check(error < FRAME / 16u,
              "the anchor stays locked to the compensated grid across 40 frames");
        check(t.resync_count == 0, "steady state produces no resyncs");
    }

    /*
     * The clamp is unreachable given the current gain and resync threshold:
     * anything the filter accepts is at most half a frame, and half a frame
     * shifted right by the gain is a sixteenth. Assert the relationship so
     * that changing either constant fails here rather than silently allowing
     * an unbounded phase step.
     */
    check((FRAME / ASI_DISP_SWAP_PHASE_MAX_ERROR_DIVISOR) >>
                  ASI_DISP_SWAP_PHASE_GAIN_SHIFT <=
              FRAME / ASI_DISP_SWAP_PHASE_CLAMP_DIVISOR,
          "the largest filtered correction stays inside the clamp");
}

static void test_phase_discontinuity_resyncs(void)
{
    struct asi_disp_swap_tracker t;
    uint64_t base = 500 * FRAME;
    uint64_t next = 0;

    check(asi_disp_swap_tracker_init(&t, FRAME) == ASI_DISP_SWAP_OK, "init");
    check(asi_disp_swap_completed(&t, 1, base, NULL) == ASI_DISP_SWAP_OK,
          "anchor");
    check(t.resync_count == 0, "the anchoring completion is not a resync");

    /*
     * A large phase error is NOT a discontinuity signal. Rounding to the
     * nearest boundary bounds the error at half a frame, so this arrives as
     * ordinary in-band jitter and must be filtered, not snapped. Asserting
     * the filtered outcome pins the property that the size of the error
     * carries no discontinuity information.
     */
    {
        uint64_t measurement = base + FRAME + FRAME / 2u + 1000u;
        uint64_t predicted = base + 2u * FRAME;
        uint64_t error = predicted - measurement;

        check(asi_disp_swap_completed(&t, 2, measurement, NULL) ==
                  ASI_DISP_SWAP_OK,
              "a completion far off phase");
        check(t.resync_count == 0,
              "a large phase error alone never resyncs: it is not distinguishable from jitter");
        check(t.phase_anchor_ns ==
                  predicted - (error >> ASI_DISP_SWAP_PHASE_GAIN_SHIFT),
              "it is filtered against the nearest boundary like any other jitter");
    }

    /* A gap longer than the stale window: the anchor stopped being evidence
     * before this measurement arrived, so snap rather than filter. */
    {
        uint64_t far = t.phase_anchor_ns +
                       (ASI_DISP_SWAP_STALE_FRAMES + 2u) * FRAME + 12345u;

        check(asi_disp_swap_completed(&t, 3, far, NULL) == ASI_DISP_SWAP_OK,
              "a completion after a long idle gap");
        check(t.resync_count == 1, "a stale gap resyncs");
        check(t.phase_anchor_ns == far, "resync snaps the anchor to the measurement");
    }

    /* Time moving backwards (resume, mode change) also resyncs. */
    check(asi_disp_swap_completed(&t, 4, 10, NULL) == ASI_DISP_SWAP_OK,
          "a completion before the anchor");
    check(t.resync_count == 2, "a backwards jump resyncs");
    check(t.phase_anchor_ns == 10, "backwards resync snaps too");

    /* An explicit reset is the caller's way to report what arithmetic cannot
     * see. Retirement state must survive it. */
    check(asi_disp_swap_surface_track(&t, 0xC0FFEE) == ASI_DISP_SWAP_OK,
          "track a surface");
    check(asi_disp_swap_surface_retired(&t, 0xC0FFEE),
          "never-presented surface is retired");

    asi_disp_swap_phase_reset(&t);
    check(t.resync_count == 3, "an explicit reset over a valid phase counts as a resync");
    check(asi_disp_swap_phase_state(&t, 1000000, &next) ==
              ASI_DISP_SWAP_PHASE_UNLOCKED,
          "reset returns the phase to UNLOCKED");
    check(asi_disp_swap_surface_retired(&t, 0xC0FFEE),
          "a phase reset does not disturb exact retirement state");
    asi_disp_swap_phase_reset(&t);
    check(t.resync_count == 3, "resetting an already-unlocked phase is not a resync");
    asi_disp_swap_phase_reset(NULL);
}

static void test_phase_goes_stale_without_swaps(void)
{
    struct asi_disp_swap_tracker t;
    uint64_t base = 1000 * FRAME;
    uint64_t next = 0;

    check(asi_disp_swap_tracker_init(&t, FRAME) == ASI_DISP_SWAP_OK, "init");
    check(asi_disp_swap_completed(&t, 1, base, NULL) == ASI_DISP_SWAP_OK,
          "anchor");

    check(asi_disp_swap_phase_state(&t, base + 2 * FRAME, &next) ==
              ASI_DISP_SWAP_PHASE_LOCKED,
          "still locked two frames later");
    check(next > base + 2 * FRAME && next <= base + 3 * FRAME,
          "prediction is the next frame boundary strictly after now");

    /* Nothing in flight means no completion will ever arrive; the phase
     * becomes extrapolation and must say so. */
    check(asi_disp_swap_phase_state(
              &t, base + (ASI_DISP_SWAP_STALE_FRAMES + 1u) * FRAME, &next) ==
              ASI_DISP_SWAP_PHASE_STALE,
          "no completion for longer than the stale window -> STALE");
    check(next > base + (ASI_DISP_SWAP_STALE_FRAMES + 1u) * FRAME,
          "STALE still yields a usable prediction");

    /* A completion re-locks it. */
    check(asi_disp_swap_completed(
              &t, 2, base + (ASI_DISP_SWAP_STALE_FRAMES + 1u) * FRAME, NULL) ==
              ASI_DISP_SWAP_OK,
          "a new completion");
    check(asi_disp_swap_phase_state(
              &t, base + (ASI_DISP_SWAP_STALE_FRAMES + 1u) * FRAME, &next) ==
              ASI_DISP_SWAP_PHASE_LOCKED,
          "a completion re-locks the phase");
}

static void test_report_coalescing(void)
{
    struct asi_disp_swap_tracker t;
    uint64_t base = 42 * FRAME;

    check(asi_disp_swap_tracker_init(&t, FRAME) == ASI_DISP_SWAP_OK, "init");
    check(asi_disp_swap_should_report(&t, base), "the first report is accepted");
    /* A late completion landing just after a timer expiry: one frame, two
     * candidate reports. Only one may escape. */
    check(!asi_disp_swap_should_report(&t, base + FRAME / 4u),
          "a second report inside the guard is coalesced");
    check(t.coalesced_count == 1, "coalesce counted");
    check(asi_disp_swap_should_report(&t, base + FRAME),
          "a report a full frame later is accepted");
    check(t.coalesced_count == 1, "an accepted report does not count as coalesced");
}

static void test_submit_advice(void)
{
    struct asi_disp_swap_tracker t;
    uint64_t base = 7 * FRAME;
    uint64_t next = 0;

    check(asi_disp_swap_tracker_init(&t, FRAME) == ASI_DISP_SWAP_OK, "init");
    /* Without a locked phase there is no penalty window to avoid, and
     * deferring on a guess would only add latency. */
    check(asi_disp_swap_submit_advice(&t, base) == ASI_DISP_SWAP_SUBMIT_NOW,
          "an unlocked phase never defers");

    check(asi_disp_swap_completed(&t, 1, base, NULL) == ASI_DISP_SWAP_OK,
          "anchor");
    check(asi_disp_swap_phase_state(&t, base, &next) ==
              ASI_DISP_SWAP_PHASE_LOCKED,
          "locked");
    check(asi_disp_swap_submit_advice(&t, base + FRAME / 8u) ==
              ASI_DISP_SWAP_SUBMIT_NOW,
          "early in the frame is a fine time to submit");
    check(asi_disp_swap_submit_advice(&t, next - FRAME / 8u) ==
              ASI_DISP_SWAP_SUBMIT_DEFER,
          "submitting just before the predicted flip earns Asahi's one-frame penalty");
    check(t.deferred_submit_count == 1, "deferral counted");
}

/*
 * The producing half of the property the render side asserts: double
 * buffering needs BOTH a completion source and exact transaction retirement, and
 * this side must never report the pair unless it holds. Reporting exact
 * retirement with no completion source would promise a retirement that can
 * never happen -- the render driver would wait forever on an UnmapScanout
 * that cannot succeed.
 */
static void test_capability_pairing(void)
{
    struct asi_disp_swap_tracker t;
    bool has_completion = true;
    enum asi_disp_swap_retirement retirement = ASI_DISP_SWAP_RETIREMENT_GENERATION;

    check(asi_disp_swap_tracker_init(&t, FRAME) == ASI_DISP_SWAP_OK, "init");

    /* Default must be the safe pair, not the optimistic one. */
    asi_disp_swap_caps(&t, &has_completion, &retirement);
    check(!has_completion, "a fresh tracker claims no completion source");
    check(retirement == ASI_DISP_SWAP_RETIREMENT_QUIESCE,
          "no completion source implies quiesce retirement");

    asi_disp_swap_set_completion_source(&t, true);
    asi_disp_swap_caps(&t, &has_completion, &retirement);
    check(has_completion && retirement == ASI_DISP_SWAP_RETIREMENT_GENERATION,
          "a completion source implies exact transaction retirement");

    asi_disp_swap_set_completion_source(&t, false);
    asi_disp_swap_caps(&t, &has_completion, &retirement);
    check(!has_completion && retirement == ASI_DISP_SWAP_RETIREMENT_QUIESCE,
          "withdrawing the source withdraws exact retirement with it");

    /* A NULL tracker must read as the safe pair too. */
    has_completion = true;
    retirement = ASI_DISP_SWAP_RETIREMENT_GENERATION;
    asi_disp_swap_caps(NULL, &has_completion, &retirement);
    check(!has_completion && retirement == ASI_DISP_SWAP_RETIREMENT_QUIESCE,
          "a null tracker reports the safe pair");
    asi_disp_swap_set_completion_source(NULL, true);
    asi_disp_swap_caps(&t, NULL, NULL);

    /*
     * The structural half: with no completion source nothing advances the
     * exact verdict source, so retirement can never fire regardless of what is
     * reported. This is why the pairing is safe rather than merely tidy.
     */
    check(asi_disp_swap_surface_track(&t, 0x1234) == ASI_DISP_SWAP_OK, "track");
    check(asi_disp_swap_surface_displaced(&t, 0x1234) == ASI_DISP_SWAP_OK,
          "displace");
    check(!asi_disp_swap_surface_retired(&t, 0x1234),
          "without exact completions a displaced surface does not retire");
}

static void test_argument_guards(void)
{
    struct asi_disp_swap_tracker t;

    check(asi_disp_swap_tracker_init(NULL, FRAME) == ASI_DISP_SWAP_ERR_ARGUMENT,
          "init null tracker");
    check(asi_disp_swap_tracker_init(&t, 0) == ASI_DISP_SWAP_ERR_ARGUMENT,
          "init zero frame period");
    check(asi_disp_swap_tracker_init(&t, FRAME) == ASI_DISP_SWAP_OK, "init");
    check(asi_disp_swap_submitted(NULL, 1, 0, 0) == ASI_DISP_SWAP_ERR_ARGUMENT,
          "submit null tracker");
    check(asi_disp_swap_completed(NULL, 1, 0, NULL) ==
              ASI_DISP_SWAP_ERR_ARGUMENT,
          "complete null tracker");
    check(asi_disp_swap_abandoned(NULL, 1, ASI_DISP_SWAP_ABANDON_ABORTED) ==
              ASI_DISP_SWAP_ERR_ARGUMENT,
          "abandon null tracker");
    check(!asi_disp_swap_surface_retired(NULL, 1),
          "retirement query on a null tracker is never true");
    check(asi_disp_swap_phase_state(NULL, 0, NULL) ==
              ASI_DISP_SWAP_PHASE_UNLOCKED,
          "phase query on a null tracker");
    check(!asi_disp_swap_should_report(NULL, 0),
          "report guard on a null tracker refuses");
    check(asi_disp_swap_surface_forget(&t, 12345) ==
              ASI_DISP_SWAP_ERR_NOT_FOUND,
          "forgetting an untracked surface is reported");
    check(asi_disp_swap_expire(NULL, 0, 1) == 0, "expire null tracker");
}

int main(void)
{
    test_flip_estimate();
    test_surface_retirement();
    test_unknown_completion_never_retires();
    test_polling_after_foreign_completion();
    test_external_ownership_query();
    test_abandonment();
    test_capacity_protects_pending();
    test_reentrant_exact_transactions();
    test_uncertain_late_verdicts_and_quiesce();
    test_explicit_admission_close_preserves_ownership();
    test_live_ownership_query();
    test_reentrant_completion_overrides_a408_error();
    test_phase_lock_and_jitter_rejection();
    test_phase_discontinuity_resyncs();
    test_phase_goes_stale_without_swaps();
    test_report_coalescing();
    test_submit_advice();
    test_capability_pairing();
    test_argument_guards();

    printf("apple-display-swap: exact retirement, tombstones and phase policy passed\n");
    return 0;
}
