/* SPDX-License-Identifier: MIT */
#ifndef ASI_APPLE_DCP_DCPEP_RUNTIME_CORE_H
#define ASI_APPLE_DCP_DCPEP_RUNTIME_CORE_H

#include "AppleDcpDcpepCore.h"
#include "../AppleRtkit/AppleRtkitRuntimeCore.h"

/*
 * ============================================================================
 * GOVERNING RULE FOR EVERY INBOUND MESSAGE ON THIS PATH
 *
 *   Dispatch by endpoint and type.
 *   Unrecognised is ignorable-and-logged.
 *   Fatal is reserved for recognised-and-impossible.
 * ============================================================================
 *
 * This is written down because violating it produced a could-never-have-worked
 * bug here, and the same shape was then found in the render driver's own
 * completion path. The failure mode is always the same: a drain loop decides
 * what it will accept by ALLOWLIST -- "anything that is not exactly the thing
 * I am waiting for is a protocol error" -- and then something perfectly legal
 * that the author did not think about arrives and poisons the whole path.
 *
 * The two instances found here:
 *
 *   1. A DCP-initiated callback arriving while an AP call was outstanding was
 *      treated as ERR_PROTOCOL. But DCP interleaves its callbacks with the
 *      AP's calls by design (Asahi dispatches both from one RTKit thread,
 *      drivers/gpu/drm/apple/iomfb.c:330-344), so any A407/A408 that provoked
 *      one would have failed -- including every swap that would have produced
 *      the D589 completion this driver exists to observe.
 *
 *   2. An RTKit application message from an endpoint this runtime does not
 *      model was treated as ERR_PROTOCOL. Another endpoint speaking is not
 *      this endpoint's error. Dropping it can only stall that endpoint;
 *      failing our call because it spoke is strictly worse, and it makes
 *      correctness depend on which coprocessor services happen to be chatty.
 *
 * Applying the rule concretely:
 *
 *   - Wrong endpoint            -> ignore, count. Not ours to interpret.
 *   - Unmodelled callback tag   -> answer with zeros, ACK, count. DCP is
 *                                  waiting on us; leaving it waiting is worse
 *                                  than a conservative answer.
 *   - Malformed dcpep framing   -> FATAL. This IS recognised-and-impossible:
 *                                  a length that overruns its own channel is
 *                                  not a message we failed to model, it is a
 *                                  message that cannot be true, and reading
 *                                  further would mean trusting shared memory
 *                                  a peer has already contradicted.
 *   - Transport failure         -> FATAL. Nothing can proceed.
 *
 * Every ignorable case is counted, and the first of each is identified, so
 * "we ignored something" is always visible in the telemetry snapshot rather
 * than silent.
 */

/*
 * Compile-time bisect switch (build with /DAGXW_ENABLE_IOMFB_CLIENT=0 to turn
 * off).  When 0, every line of the IOMFB load-regression-suspect DELTA -- the
 * wall-clock call deadline, the dirty-channel refusal, the dispatch entry,
 * the progress-watchdog gating, the platform bring-up hardening and the
 * breadcrumbs -- compiles OUT of the image, leaving this runtime's CODE
 * byte-equivalent to driver 0.1.321 (which loads on hardware).  Struct
 * FIELDS deliberately stay in both configurations: this runtime lives inside
 * the pool-allocated adapter, so fields contribute zero bytes to the PE
 * image a loader could object to, and keeping them pins AGXW_ADAPTER's
 * crash-forensics offsets across every bisect combination.
 */
#ifndef AGXW_ENABLE_IOMFB_CLIENT
#define AGXW_ENABLE_IOMFB_CLIENT 1
#endif

enum asi_dcp_dcpep_runtime_status {
    ASI_DCP_DCPEP_RUNTIME_OK = 0,
    ASI_DCP_DCPEP_RUNTIME_NO_MESSAGE = 1,
    ASI_DCP_DCPEP_RUNTIME_APP_MESSAGE = 2,
    ASI_DCP_DCPEP_RUNTIME_ERR_ARGUMENT = -180,
    ASI_DCP_DCPEP_RUNTIME_ERR_STATE = -181,
    ASI_DCP_DCPEP_RUNTIME_ERR_TIMEOUT = -182,
    ASI_DCP_DCPEP_RUNTIME_ERR_TRANSPORT = -183,
    ASI_DCP_DCPEP_RUNTIME_ERR_PROTOCOL = -184,
    ASI_DCP_DCPEP_RUNTIME_ERR_RANGE = -185,
    ASI_DCP_DCPEP_RUNTIME_ERR_FIRMWARE = -186,
};

/* Endpoint 0x37 start is asynchronous.  The old initialization wait inherited
 * RTKit's generic 4096-poll budget and the Windows pump stalled for one
 * microsecond, so a healthy endpoint that needed more than roughly 4 ms to
 * publish InitComplete was silently demoted to the iBoot-only path.  Use a
 * real elapsed-time contract instead. Asahi gives an AFK application endpoint
 * one second to start; use that endpoint-local allowance now that SYSTEM and
 * DCPEP are ordered identically. The three-second whole-DCP readiness bound
 * remains a separate outer policy. The monotonic clock, not the number of
 * polls, is authoritative. */
#define ASI_DCP_DCPEP_INIT_TIMEOUT_US UINT64_C(1000000)
/* A pushed command must either receive its ACK or poison the live command
 * channel within a bounded time. The display worker arms its wake for this
 * exact deadline, so a lost interrupt cannot leave CTX=CMD owned forever. */
/* Steady-state pushed commands (A407/A408) share DCP with login bursts,
 * brightness updates, and video composition. A 2 s deadline avoids false
 * runtime teardowns during scheduling/DCP stalls while keeping faults bounded. */
#define ASI_DCP_DCPEP_ASYNC_TIMEOUT_US UINT64_C(2000000)
#define ASI_DCP_DCPEP_WAIT_INTERVAL_US 100u

/*
 * Maximum depth of NESTED synchronous calls.
 *
 * dcpep is a strict call STACK, not a request/response pair: while an AP call
 * is outstanding, DCP interleaves callbacks, and some of those callbacks
 * (D120 boot_1 above all) require the AP to issue further A-calls BEFORE the
 * callback is acknowledged.  Both references implement this the same way:
 *
 *   - m1n1 stacks nested calls in the CMD channel buffer behind the
 *     outstanding call's packet and sends them with CTX=CB whenever it is
 *     inside a callback handler (manager.py:55-59 `if self.in_callback:
 *     ctx = CallContext.CB`, dcpep.py:62-75 `self.off += align_up(...)`).
 *   - Asahi does the same via its per-channel depth stack
 *     (iomfb.c:96-107 dcp_call_context: "callback contexts are used when
 *     replying to the DCP", iomfb.c:159-197 dcp_push), with
 *     DCP_MAX_CALL_DEPTH 8 (dcp-internal.h:67), which this constant mirrors.
 *
 * ACK completion is LIFO on one stack: an inbound ACK with CTX of either CMD
 * or CB completes the INNERMOST outstanding call, exactly as m1n1's
 * `self.ch_cmd.ack()` completes `pending[-1]` for both CTX values
 * (dcpep.py:56-60, 135-141).
 */
#define ASI_DCP_DCPEP_MAX_CALL_DEPTH 8u

struct asi_dcp_dcpep_runtime_ops {
    /* Called after an empty mailbox poll.  It must return within a bounded
     * interval; PASSIVE platform implementations should yield rather than
     * busy-spin. */
    int (*pump)(void *opaque);
    /* Optional handler for another RTKit application endpoint consumed while
     * a dcpep call is waiting. */
    int (*other_application)(void *opaque,
                             const struct ntasi_asc_message *message);
    /*
     * Optional handler for a DCP-initiated dcpep callback observed while this
     * runtime is waiting (for InitComplete or for a call's ACK).
     *
     * `input` points at `input_len` bytes inside the shared region and is
     * only valid for the duration of the call. `output` is the callee's
     * reply region, already zero-filled (Asahi
     * drivers/gpu/drm/apple/iomfb.c:281-283 does the same), or NULL when
     * `output_len` is zero. Write the reply in place.
     *
     * Return 0 if the callback was recognised and answered; non-zero to
     * decline it. Either way the runtime acknowledges the callback -- see
     * the acknowledgement note on asi_dcp_dcpep_runtime_call.
     */
    int (*callback)(void *opaque, const char tag[4], const uint8_t *input,
                    uint32_t input_len, uint8_t *output, uint32_t output_len);
    /* Monotonic microsecond clock used to enforce the InitComplete deadline.
     * It is required because a poll count is not a time bound. */
    uint64_t (*now_us)(void *opaque);
};

struct asi_dcp_dcpep_runtime {
    struct ntasi_rtkit_runtime *rtkit;
    struct asi_dcp_dcpep_runtime_ops ops;
    void *opaque;
    uint8_t *shmem;
    uint64_t shmem_dva;
    size_t shmem_size;
    /* Stacking cursor for the CMD/CB transmit buffer (base 0x0): the byte
     * offset the NEXT call packet will occupy.  Advances by
     * asi_dcpep_call_stride() while a call is outstanding and is restored
     * when that call completes, mirroring m1n1's DCPCallChannel.off
     * (dcpep.py:66-87). */
    uint32_t command_offset;
    uint8_t initialized;
    /* Number of outstanding synchronous calls (the call stack depth), NOT a
     * boolean; zero still means "no call outstanding" everywhere it is
     * tested.  Bounded by ASI_DCP_DCPEP_MAX_CALL_DEPTH. */
    uint8_t call_pending;
    /* Depth of DCP-initiated callback handlers currently executing.  A new
     * call is admitted either at depth zero or from inside a callback
     * handler (the m1n1 `in_callback` rule, manager.py:55-59); the latter is
     * sent with CTX=CB instead of CTX=CMD. */
    uint8_t in_callback;
    /*
     * Optional override for how many consecutive EMPTY mailbox polls a call
     * tolerates before ERR_TIMEOUT; zero selects rtkit->poll_limit.
     *
     * The override also selects the PROGRESS-WATCHDOG wait semantics: the
     * quiet counter resets every time an endpoint-0x37 message is consumed,
     * so a busy boot-callback storm cannot exhaust the budget while making
     * progress -- only sustained silence can -- and a 50x absolute poll
     * ceiling guarantees termination against a peer that never stops
     * talking.  With the override at zero (every caller except the IOMFB
     * client-open chain) the wait keeps the original absolute-count
     * semantics: rtkit->poll_limit loop iterations TOTAL, messages included,
     * exactly as the proven IBOOT-mode A407/A408 path has always behaved.
     *
     * Poll counts are NOT time bounds (the platform pump's "100 us" sleep
     * really lasts one scheduler clock tick, 1-15.6 ms).  Anything that must
     * finish by a wall-clock time uses call_deadline_us, not this.
     */
    uint32_t call_quiet_poll_limit;
    /*
     * HARD WALL-CLOCK DEADLINE for calls, in the ops.now_us timebase;
     * absolute, not relative; zero disables it (the default -- the IBOOT
     * path never arms it, so its timing is untouched).
     *
     * A boot swap also shares this deadline across pushed A407 and A408
     * and the D589 wait. A push snapshots it before the caller restores it.
     * The IOMFB bring-up chain arms this ONCE for the WHOLE A401..A411 chain
     * before its first call and clears it after.  Every call -- outer or
     * nested -- checks it on every wait iteration, message or silence, so no
     * combination of quiet-counter resets, nested-call stacking, or pump
     * tick-rounding can extend the chain past the deadline.  Nested calls
     * deliberately share the same absolute value: absolute deadlines compose
     * across nesting, per-call relative budgets multiply.
     *
     * Expiry returns ERR_TIMEOUT, counts into deadline_abandoned_calls, and
     * sets channel_dirty (below).
     */
    uint64_t call_deadline_us;
    /*
     * Set when a call abandoned its wait at the deadline with its command
     * packet still un-ACKed.  The CMD channel cursor can no longer be
     * trusted: DCP may ACK the abandoned packet later, and that stale ACK
     * would complete whatever call happened to be innermost by then, handing
     * the caller output bytes from the wrong transaction.  While set, every
     * new call is refused with ERR_STATE for the rest of this endpoint
     * epoch; asi_dcp_dcpep_runtime_poll / _dispatch still run, so inbound
     * callbacks keep being answered and acknowledged and DCP is never left
     * waiting on this driver.
     */
    uint8_t channel_dirty;
    uint32_t deadline_abandoned_calls;
    /* Diagnostics. `callbacks_declined` counting up while `callbacks_seen`
     * grows is the signature of a firmware revision whose callback set this
     * driver does not model; `last_declined_tag` names the first one. */
    uint32_t callbacks_seen;
    uint32_t callbacks_declined;
    char last_declined_tag[4];
    /* Rolling record of the most recent inbound callback TAGS, written
     * BEFORE the handler runs so a hang inside a handler still names the
     * callback.  Slot = (callbacks_seen at arrival) % RING; with the total
     * in callbacks_seen the arrival order is fully reconstructable.  This
     * exists because a firmware-side stall (A000 on J414s 0.1.331: 178
     * callbacks then silence) is only diagnosable by what DCP said LAST. */
#define ASI_DCP_DCPEP_CB_RING 8u
    char cb_tag_ring[ASI_DCP_DCPEP_CB_RING][4];
    /* Application messages from an endpoint this runtime does not model, and
     * the first such endpoint. Non-zero is not an error; it is the record
     * that the governing rule above was exercised. */
    uint32_t foreign_messages;
    uint8_t first_foreign_endpoint;
    uint32_t unrecognised_messages;
    uint64_t first_unrecognised_payload;
    /* InitComplete handshake observability.  These remain available after a
     * failed initialize so the caller can distinguish a quick protocol error
     * from a healthy but late endpoint. */
    uint32_t init_poll_count;
    uint64_t init_elapsed_us;
    /* Exact SetShmem handshake transcript.  These fields deliberately
     * survive asi_dcp_dcpep_runtime_stop() so a failed optional bring-up can
     * be copied into durable start telemetry after the runtime has released
     * its shared-memory ownership.  first/last are endpoint-0x37 payloads,
     * not shared-memory contents. */
    int32_t init_core_status;
    uint32_t init_message_count;
    uint32_t init_ignored_messages;
    uint64_t init_shmem_dva;
    uint64_t init_set_shmem_payload;
    uint64_t init_first_payload;
    uint64_t init_last_payload;
};

/* Builds a command input directly in the runtime's serialized command
 * channel.  Large fixed-layout methods such as V13.5 A408 are 0x1884 bytes;
 * constructing them here avoids both an oversized kernel stack frame and a
 * second copy.  The runtime zeroes the complete input/output region before
 * invoking the builder.  Return zero from the builder on success. */
typedef int (*asi_dcp_dcpep_runtime_input_builder)(
    void *opaque, uint8_t *input, uint32_t input_len);

/* The caller owns the 1 MiB DART-mapped allocation.  This layer only writes
 * the dcpep shared memory and sends endpoint 0x37 RTKit messages. */
int asi_dcp_dcpep_runtime_init(
    struct asi_dcp_dcpep_runtime *runtime,
    struct ntasi_rtkit_runtime *rtkit, uint8_t *shmem, size_t shmem_size,
    uint64_t shmem_dva,
    const struct asi_dcp_dcpep_runtime_ops *ops, void *opaque);

/* Send SetShmem and wait for InitComplete. */
int asi_dcp_dcpep_runtime_initialize(
    struct asi_dcp_dcpep_runtime *runtime);

/*
 * Synchronous command-channel call.  The response is copied from the shared
 * channel only after the DCP ACK has arrived.
 *
 * DCP-initiated callbacks are serviced inline while waiting, because DCP
 * interleaves them with the AP's own calls -- Asahi dispatches them from the
 * same RTKit thread that is carrying an outstanding call
 * (drivers/gpu/drm/apple/iomfb.c:330-344), and a runtime that treated one as
 * a protocol error could not complete A407/A408 at all.
 *
 * DELIBERATE DEVIATION FROM ASAHI: an unrecognised callback is still
 * acknowledged here, with its reply region left zeroed. Asahi warns and
 * returns without acknowledging (iomfb.c:271-274), which is survivable for a
 * driver whose caller is asynchronous; for a bounded synchronous caller it
 * would guarantee a timeout instead. Answering with zeros is the
 * conservative choice -- zero reads as false/0, which makes DCP abandon
 * whatever it was asking for rather than proceed on a value this driver
 * never supplied -- and the decline is counted so the failure is visible
 * rather than silent.
 *
 * REENTRANCY: this function may be called AGAIN from inside the ops.callback
 * handler it invokes (a nested call, see ASI_DCP_DCPEP_MAX_CALL_DEPTH above).
 * The nested call is stacked behind the outstanding one in the CMD buffer and
 * sent with CTX=CB; its ACK is consumed by the nested wait loop before the
 * outer loop resumes, preserving the LIFO discipline both references use.
 * A second call at depth zero while one is outstanding (i.e. from a second
 * thread rather than from a callback handler) remains ERR_ARGUMENT.
 *
 * VOID-RETURN CALLS: output_len == 0 with output == NULL is a legal --
 * and protocol-required -- shape.  Asahi's DCP_THUNK_VOID and m1n1's
 * `Call(void, ...)` both put in_len 0 / out_len 0 on the wire, and the
 * D120 boot chain OPENS with one (A373 set_create_DFB), so a runtime that
 * demands a buffer here cannot boot the IOMFB client at all.  A NULL
 * output with a NONZERO output_len is still ERR_ARGUMENT.
 */
int asi_dcp_dcpep_runtime_call(
    struct asi_dcp_dcpep_runtime *runtime, const char tag[4],
    const void *input, uint32_t input_len, uint32_t output_len,
    uint8_t *output, size_t output_capacity);

/*
 * Top-level synchronous call on the out-of-band command channel (OOBCMD).
 * Used for firmware 27.2 / H17P display S2R wake set_power_state(1).
 * Must be called at depth zero (no pending CMD call, not inside a callback).
 */
int asi_dcp_dcpep_runtime_call_oob(
    struct asi_dcp_dcpep_runtime *runtime, const char tag[4],
    const void *input, uint32_t input_len, uint32_t output_len,
    uint8_t *output, size_t output_capacity);

/*
 * ASYNCHRONOUS CALLS -- Asahi's model, and the one this transport should have
 * had from the start.
 *
 * Every DCP call in Asahi is `static void func(..., dcp_callback_t cb, void
 * *cookie)` forwarding to dcp_push(), which queues the packet and RETURNS.
 * The ACK is matched later from the receive path and the callback runs then
 * (drivers/gpu/drm/apple/iomfb_internal.h DCP_THUNK_INOUT). Asahi never blocks
 * on swap_start, on swap_submit, or on anything else, which is why it sustains
 * 60 and 120 Hz on this same coprocessor.
 *
 * Blocking is what costs us a present. Measured on this machine: swap_start
 * 9.4 ms, A408 swap_submit 15.2 ms, then a 15.4 ms wait for D589 -- three
 * serialised waits of about one frame each, 40 ms per present, a 25 fps
 * ceiling with the CPU 0% busy the whole time. None of that is DCP being slow;
 * it is us waiting where Asahi queues.
 *
 * push() sends and returns. The reply lands through service(), which is also
 * where DCP-initiated callbacks are dispatched, so one drain point handles
 * both directions exactly as Asahi's receive path does.
 *
 * Completion order is LIFO only for explicit callback nesting. Independent
 * top-level pushes are refused while one owns CTX=CMD, matching Asahi's
 * dcp_flush check for ch_cmd.depth != 0. The display layer queues independent
 * work before calling this function again.
 */
typedef void (*asi_dcp_dcpep_runtime_done_fn)(
    void *cookie, int status, const uint8_t *output, uint32_t output_len);

/*
 * Queue a call and return immediately. `output` must stay valid until the
 * completion runs. On a non-zero return nothing was queued and `done` will not
 * be called.
 */
int asi_dcp_dcpep_runtime_push(
    struct asi_dcp_dcpep_runtime *runtime, const char tag[4],
    uint32_t input_len, uint32_t output_len, uint8_t *output,
    size_t output_capacity, asi_dcp_dcpep_runtime_input_builder builder,
    void *builder_opaque, asi_dcp_dcpep_runtime_done_fn done, void *cookie);

/*
 * Drain at most one message, dispatching a DCP-initiated callback or
 * completing the innermost outstanding pushed call. Never waits and never
 * pumps: the caller owns pacing. Returns ASI_DCP_DCPEP_RUNTIME_NO_MESSAGE
 * when the mailbox had nothing.
 */
int asi_dcp_dcpep_runtime_service(struct asi_dcp_dcpep_runtime *runtime);

/* How many pushed calls have not completed yet. */
uint32_t asi_dcp_dcpep_runtime_outstanding(
    const struct asi_dcp_dcpep_runtime *runtime);

/* Absolute deadline of the innermost pushed call, or zero when none exists. */
uint64_t asi_dcp_dcpep_runtime_async_deadline_us(
    const struct asi_dcp_dcpep_runtime *runtime);

/* Terminalize every pushed call after a live receive-path failure or command
 * deadline. The command channel is marked dirty before callbacks run, so a
 * late ACK cannot be mistaken for a newer transaction. */
int asi_dcp_dcpep_runtime_fail_pending(
    struct asi_dcp_dcpep_runtime *runtime, int status);

int asi_dcp_dcpep_runtime_call_build(
    struct asi_dcp_dcpep_runtime *runtime, const char tag[4],
    uint32_t input_len, uint32_t output_len, uint8_t *output,
    size_t output_capacity, asi_dcp_dcpep_runtime_input_builder builder,
    void *builder_opaque);

/*
 * Service at most one message while no AP call is outstanding.  D589/D592
 * are asynchronous callbacks: on a polling-only platform they may arrive
 * after A408's ACK, when dcpep_runtime_call_common() is no longer pumping the
 * mailbox.  The PASSIVE display owner calls this entry until its exact swap
 * reaches a terminal state.  It never waits and never consumes an ACK as a
 * callback; stale/unmodelled messages follow the governing ignore-and-log
 * rule above.
 */
int asi_dcp_dcpep_runtime_poll(
    struct asi_dcp_dcpep_runtime *runtime);

/*
 * Dispatch one ALREADY-RECEIVED endpoint-0x37 payload while no blocking AP
 * call is outstanding. Pushed calls may be completed here; callbacks are
 * serviced and acknowledged, and stale or unmodelled words follow the
 * governing ignore-and-log rule.
 *
 * This exists for the platform's shared mailbox pumps.  While the iboot
 * endpoint is being pumped, a dcpep word can surface in the same FIFO --
 * steady-state client callbacks (D209 get_time, D576 hotplug) after a
 * successful open, or the tail of an abandoned boot storm after a failed
 * one.  Before this entry existed the pump's only options were to drop the
 * word (stranding DCP mid-callback) or fail the iboot command (poisoning the
 * one working display path because an unrelated endpoint spoke).
 */
int asi_dcp_dcpep_runtime_dispatch(
    struct asi_dcp_dcpep_runtime *runtime, uint64_t payload);

void asi_dcp_dcpep_runtime_stop(
    struct asi_dcp_dcpep_runtime *runtime);

/* Physical RTKit/DCP quiesce has been proven. Drop any pushed command whose
 * ACK can no longer arrive, including the file-scope async owner used to keep
 * the embedded runtime ABI fixed. Never call this on a live transport. */
void asi_dcp_dcpep_runtime_abort_pending_after_quiesce(
    struct asi_dcp_dcpep_runtime *runtime);

#endif
