/* SPDX-License-Identifier: MIT */
#include "AppleDcpDcpepRuntimeCore.h"

#include <string.h>

static int service_once(struct asi_dcp_dcpep_runtime *runtime,
                        struct ntasi_asc_message *message)
{
    int status;

    status = ntasi_rtkit_runtime_service(runtime->rtkit, message);
    if (status == NTASI_RTKIT_RUNTIME_NO_MESSAGE)
        return ASI_DCP_DCPEP_RUNTIME_NO_MESSAGE;
    if (status == NTASI_RTKIT_RUNTIME_OK)
        return ASI_DCP_DCPEP_RUNTIME_OK;
    if (status != NTASI_RTKIT_RUNTIME_APP_MESSAGE)
        return ASI_DCP_DCPEP_RUNTIME_ERR_TRANSPORT;
    if (message->endpoint == ASI_DCPEP_ENDPOINT)
        return ASI_DCP_DCPEP_RUNTIME_APP_MESSAGE;
    if (runtime->ops.other_application != NULL &&
        runtime->ops.other_application(runtime->opaque, message) == 0)
        return ASI_DCP_DCPEP_RUNTIME_OK;
    /*
     * Governing rule: unrecognised is ignorable-and-logged. An endpoint this
     * runtime does not model is not this endpoint's error -- failing the
     * outstanding dcpep call because some other coprocessor service spoke
     * would make correctness depend on which services happen to be chatty.
     * Dropping the message can stall that endpoint; it cannot corrupt ours.
     */
    if (runtime->foreign_messages == 0)
        runtime->first_foreign_endpoint = (uint8_t)message->endpoint;
    runtime->foreign_messages++;
    return ASI_DCP_DCPEP_RUNTIME_OK;
}

/*
 * Service one DCP-initiated dcpep callback: locate it, zero its reply region,
 * offer it to the consumer, then acknowledge on the context it arrived on.
 * Mirrors Asahi's dcpep_handle_cb + dcp_ack
 * (drivers/gpu/drm/apple/iomfb.c:262-291, 218-224); the only divergence is
 * that an unhandled callback is still acknowledged -- see the note on
 * asi_dcp_dcpep_runtime_call.
 */
static int dispatch_callback(struct asi_dcp_dcpep_runtime *runtime,
                             uint64_t payload)
{
    struct asi_dcpep_cb_plan plan;
    uint8_t *output;
    int status;

    status = asi_dcpep_cb_plan_build(runtime->shmem, runtime->shmem_size,
                                     payload, &plan);
    if (status == ASI_DCPEP_ERR_RANGE)
        return ASI_DCP_DCPEP_RUNTIME_ERR_RANGE;
    if (status != ASI_DCPEP_OK)
        return ASI_DCP_DCPEP_RUNTIME_ERR_PROTOCOL;

    output = NULL;
    if (plan.out_len != 0) {
        output = runtime->shmem + plan.out_offset;
        memset(output, 0, plan.out_len);
    }
    memcpy(runtime->cb_tag_ring[runtime->callbacks_seen %
                                ASI_DCP_DCPEP_CB_RING],
           plan.tag, sizeof(plan.tag));
    runtime->callbacks_seen++;
    /* The handler may issue nested calls back into this runtime (D120
     * boot_1's A373..A463 chain).  in_callback is what admits those calls
     * and selects CTX=CB for them -- the m1n1 rule (manager.py:55-59). */
    runtime->in_callback++;
    if (runtime->ops.callback == NULL ||
        runtime->ops.callback(runtime->opaque, plan.tag,
                              runtime->shmem + plan.in_offset, plan.in_len,
                              output, plan.out_len) != 0) {
        if (runtime->callbacks_declined == 0)
            memcpy(runtime->last_declined_tag, plan.tag, sizeof(plan.tag));
        runtime->callbacks_declined++;
    }
    runtime->in_callback--;
    if (ntasi_rtkit_runtime_send_application(
            runtime->rtkit, ASI_DCPEP_ENDPOINT, plan.ack_message) !=
        NTASI_RTKIT_RUNTIME_OK) {
        return ASI_DCP_DCPEP_RUNTIME_ERR_TRANSPORT;
    }
    return ASI_DCP_DCPEP_RUNTIME_OK;
}

static int wait_pump(struct asi_dcp_dcpep_runtime *runtime)
{
    if (runtime->ops.pump == NULL)
        return ASI_DCP_DCPEP_RUNTIME_OK;
    return runtime->ops.pump(runtime->opaque) == 0
               ? ASI_DCP_DCPEP_RUNTIME_OK
               : ASI_DCP_DCPEP_RUNTIME_ERR_TRANSPORT;
}

int asi_dcp_dcpep_runtime_init(
    struct asi_dcp_dcpep_runtime *runtime,
    struct ntasi_rtkit_runtime *rtkit, uint8_t *shmem, size_t shmem_size,
    uint64_t shmem_dva,
    const struct asi_dcp_dcpep_runtime_ops *ops, void *opaque)
{
    if (runtime == NULL || rtkit == NULL || shmem == NULL || ops == NULL ||
        shmem_dva == 0 || shmem_size < ASI_DCPEP_SHMEM_SIZE ||
        ops->pump == NULL || ops->now_us == NULL ||
        rtkit->booted == false) {
        return ASI_DCP_DCPEP_RUNTIME_ERR_ARGUMENT;
    }
    memset(runtime, 0, sizeof(*runtime));
    runtime->rtkit = rtkit;
    runtime->ops = *ops;
    runtime->opaque = opaque;
    runtime->shmem = shmem;
    runtime->shmem_dva = shmem_dva;
    runtime->shmem_size = shmem_size;
    return ASI_DCP_DCPEP_RUNTIME_OK;
}

int asi_dcp_dcpep_runtime_initialize(
    struct asi_dcp_dcpep_runtime *runtime)
{
    uint64_t set_shmem_payload;
    uint64_t start_us;

    if (runtime == NULL || runtime->rtkit == NULL || runtime->shmem == NULL ||
        runtime->initialized != 0 || runtime->rtkit->booted == false) {
        if (runtime != NULL)
            runtime->init_core_status = ASI_DCP_DCPEP_RUNTIME_ERR_STATE;
        return ASI_DCP_DCPEP_RUNTIME_ERR_STATE;
    }
    runtime->init_poll_count = 0;
    runtime->init_elapsed_us = 0;
    runtime->init_core_status = ASI_DCP_DCPEP_RUNTIME_ERR_STATE;
    runtime->init_message_count = 0;
    runtime->init_ignored_messages = 0;
    runtime->init_shmem_dva = runtime->shmem_dva;
    runtime->init_first_payload = 0;
    runtime->init_last_payload = 0;
    start_us = runtime->ops.now_us(runtime->opaque);
    memset(runtime->shmem, 0, ASI_DCPEP_SHMEM_SIZE);
    set_shmem_payload = asi_dcpep_msg_set_shmem(runtime->shmem_dva);
    runtime->init_set_shmem_payload = set_shmem_payload;
    if (ntasi_rtkit_runtime_send_application(
            runtime->rtkit, ASI_DCPEP_ENDPOINT,
            set_shmem_payload) !=
        NTASI_RTKIT_RUNTIME_OK) {
        runtime->init_core_status = ASI_DCP_DCPEP_RUNTIME_ERR_TRANSPORT;
        return ASI_DCP_DCPEP_RUNTIME_ERR_TRANSPORT;
    }
    for (;;) {
        struct ntasi_asc_message message;
        int status = service_once(runtime, &message);
        uint64_t now_us;

        runtime->init_poll_count++;

        if (status == ASI_DCP_DCPEP_RUNTIME_APP_MESSAGE) {
            uint8_t type;

            runtime->init_message_count++;
            if (runtime->init_message_count == 1)
                runtime->init_first_payload = message.payload;
            runtime->init_last_payload = message.payload;
            type = asi_dcpep_msg_type(message.payload);
            if (asi_dcpep_msg_is_init_complete(message.payload)) {
                now_us = runtime->ops.now_us(runtime->opaque);
                if (now_us < start_us) {
                    runtime->init_core_status =
                        ASI_DCP_DCPEP_RUNTIME_ERR_TRANSPORT;
                    return ASI_DCP_DCPEP_RUNTIME_ERR_TRANSPORT;
                }
                runtime->init_elapsed_us = now_us - start_us;
                runtime->initialized = 1;
                runtime->command_offset = 0;
                runtime->init_core_status = ASI_DCP_DCPEP_RUNTIME_OK;
                return ASI_DCP_DCPEP_RUNTIME_OK;
            }
            /* Only a non-ACK Msg is a DCP callback.  START_ENDPOINT is
             * asynchronous and the endpoint can expose a stale ACK or a
             * message type this AP does not model before its fresh
             * InitComplete.  The governing rule says unrecognised is
             * ignorable-and-logged; interpreting every non-InitComplete word
             * as a callback instead turned a harmless type/ACK into a fatal
             * protocol error before callback accounting even began. */
            if (type != ASI_DCPEP_TYPE_MSG) {
                runtime->init_ignored_messages++;
                status = ASI_DCP_DCPEP_RUNTIME_OK;
            } else {
                uint8_t ctx;
                bool ack;
                uint16_t offset;
                uint32_t length;
                enum asi_dcpep_rx_route route;

                status = asi_dcpep_msg_parse(message.payload, &ctx, &ack,
                                              &offset, &length);
                if (status != ASI_DCPEP_OK) {
                    runtime->init_core_status =
                        ASI_DCP_DCPEP_RUNTIME_ERR_PROTOCOL;
                    return ASI_DCP_DCPEP_RUNTIME_ERR_PROTOCOL;
                }
                (void)ctx;
                (void)offset;
                (void)length;
                if (ack) {
                    runtime->init_ignored_messages++;
                    status = ASI_DCP_DCPEP_RUNTIME_OK;
                } else if (asi_dcpep_rx_classify(ctx, false, &route) !=
                           ASI_DCPEP_OK) {
                    /* This inherited firmware epoch can retain traffic from
                     * the previous owner.  An unmodelled context/direction
                     * names no channel we can safely inspect, so the
                     * governing ignore-and-log rule is safer than treating
                     * that old wire word as malformed callback framing. */
                    runtime->init_ignored_messages++;
                    status = ASI_DCP_DCPEP_RUNTIME_OK;
                } else {
                    status = dispatch_callback(runtime, message.payload);
                }
            }
            if (status != ASI_DCP_DCPEP_RUNTIME_OK) {
                runtime->init_core_status = status;
                return status;
            }
        }
        if (status < 0) {
            runtime->init_core_status = status;
            return status;
        }
        now_us = runtime->ops.now_us(runtime->opaque);
        if (now_us < start_us) {
            runtime->init_core_status =
                ASI_DCP_DCPEP_RUNTIME_ERR_TRANSPORT;
            return ASI_DCP_DCPEP_RUNTIME_ERR_TRANSPORT;
        }
        runtime->init_elapsed_us = now_us - start_us;
        if (runtime->init_elapsed_us >= ASI_DCP_DCPEP_INIT_TIMEOUT_US) {
            runtime->init_core_status = ASI_DCP_DCPEP_RUNTIME_ERR_TIMEOUT;
            return ASI_DCP_DCPEP_RUNTIME_ERR_TIMEOUT;
        }
        if (wait_pump(runtime) != ASI_DCP_DCPEP_RUNTIME_OK) {
            runtime->init_core_status = ASI_DCP_DCPEP_RUNTIME_ERR_TRANSPORT;
            return ASI_DCP_DCPEP_RUNTIME_ERR_TRANSPORT;
        }
    }
}

/* ---------------------------------------------------------------------------
 * Asynchronous calls: push, then complete from the receive path.
 *
 * State is file scope rather than runtime fields because struct
 * asi_dcp_dcpep_runtime is embedded in APPLE_DISPLAY_RTKIT_PLATFORM, which is
 * embedded in AGXW_ADAPTER ahead of every crash-decoder anchor -- growing it
 * would move all of them. There is exactly one DCP complex on this part, and
 * the runtime that owns the stack is recorded so a second one cannot silently
 * share it.
 * ------------------------------------------------------------------------- */
struct dcpep_async_slot {
    asi_dcp_dcpep_runtime_done_fn done;
    void *cookie;
    uint8_t *output;
    uint32_t output_len;
    uint32_t input_len;
    uint32_t call_offset;
    uint64_t deadline_us;
};

static struct dcpep_async_slot dcpep_async_stack[ASI_DCP_DCPEP_MAX_CALL_DEPTH];
static const struct asi_dcp_dcpep_runtime *dcpep_async_owner;
static uint32_t dcpep_async_depth;

uint32_t asi_dcp_dcpep_runtime_outstanding(
    const struct asi_dcp_dcpep_runtime *runtime)
{
    if (runtime == NULL || dcpep_async_owner != runtime)
        return 0u;
    return dcpep_async_depth;
}

uint64_t asi_dcp_dcpep_runtime_async_deadline_us(
    const struct asi_dcp_dcpep_runtime *runtime)
{
    if (runtime == NULL || dcpep_async_owner != runtime ||
        dcpep_async_depth == 0u) {
        return 0u;
    }
    return dcpep_async_stack[dcpep_async_depth - 1u].deadline_us;
}

int asi_dcp_dcpep_runtime_push(
    struct asi_dcp_dcpep_runtime *runtime, const char tag[4],
    uint32_t input_len, uint32_t output_len, uint8_t *output,
    size_t output_capacity, asi_dcp_dcpep_runtime_input_builder builder,
    void *builder_opaque, asi_dcp_dcpep_runtime_done_fn done, void *cookie)
{
    struct dcpep_async_slot *slot;
    uint8_t *channel;
    uint32_t data_size;
    uint32_t call_offset;
    uint8_t call_ctx;

#if AGXW_ENABLE_IOMFB_CLIENT
    if (runtime != NULL && runtime->channel_dirty != 0)
        return ASI_DCP_DCPEP_RUNTIME_ERR_STATE;
#endif
    if (runtime == NULL || tag == NULL || done == NULL ||
        (output == NULL && output_len != 0) ||
        output_capacity < output_len || runtime->initialized == 0 ||
        runtime->call_pending >= ASI_DCP_DCPEP_MAX_CALL_DEPTH) {
        return ASI_DCP_DCPEP_RUNTIME_ERR_ARGUMENT;
    }
    /* One owner. A second runtime pushing here would complete against the
     * wrong stack, which is worse than refusing. */
    if (dcpep_async_owner != NULL && dcpep_async_owner != runtime)
        return ASI_DCP_DCPEP_RUNTIME_ERR_STATE;
    /* A pushed call and a blocking call cannot be outstanding together: the
     * blocking wait consumes ACKs itself and would eat this one. */
    if (runtime->call_pending != dcpep_async_depth)
        return ASI_DCP_DCPEP_RUNTIME_ERR_STATE;
    /* Asahi's command channel is single-owner for independent top-level
     * flushes: dcp_flush refuses while ch_cmd.depth != 0. Stacking is legal
     * only from a DCP callback, where CTX=CB makes the wire nesting explicit.
     * Admitting a second CTX=CMD packet here would make an ordinary FIFO peer
     * complete it against this runtime's LIFO slot and corrupt both callers. */
    if (runtime->call_pending != 0u && runtime->in_callback == 0u)
        return ASI_DCP_DCPEP_RUNTIME_ERR_STATE;

    data_size = asi_dcpep_call_data_size(input_len, output_len);
    call_offset = runtime->command_offset;
    if (call_offset > UINT16_MAX ||
        !asi_dcpep_channel_offset_valid(call_offset, data_size)) {
        return ASI_DCP_DCPEP_RUNTIME_ERR_RANGE;
    }
    channel = runtime->shmem + ASI_DCPEP_CH_CMD_BASE + call_offset;
    asi_dcpep_call_hdr_pack(tag, input_len, output_len, channel);
    if (builder != NULL &&
        builder(builder_opaque, channel + ASI_DCPEP_CALL_HDR_SIZE,
                input_len) != 0) {
        return ASI_DCP_DCPEP_RUNTIME_ERR_ARGUMENT;
    }

    slot = &dcpep_async_stack[dcpep_async_depth];
    slot->done = done;
    slot->cookie = cookie;
    slot->output = output;
    slot->output_len = output_len;
    slot->input_len = input_len;
    slot->call_offset = call_offset;
    slot->deadline_us = runtime->ops.now_us(runtime->opaque);
    if (runtime->call_deadline_us != 0u)
        slot->deadline_us = runtime->call_deadline_us;
    else if (slot->deadline_us > UINT64_MAX - ASI_DCP_DCPEP_ASYNC_TIMEOUT_US)
        slot->deadline_us = UINT64_MAX;
    else
        slot->deadline_us += ASI_DCP_DCPEP_ASYNC_TIMEOUT_US;

    call_ctx = runtime->in_callback != 0 ? (uint8_t)ASI_DCPEP_CTX_CB
                                         : (uint8_t)ASI_DCPEP_CTX_CMD;
    runtime->call_pending++;
    dcpep_async_depth++;
    dcpep_async_owner = runtime;
    runtime->command_offset =
        call_offset + asi_dcpep_call_stride(input_len, output_len);
    if (ntasi_rtkit_runtime_send_application(
            runtime->rtkit, ASI_DCPEP_ENDPOINT,
            asi_dcpep_msg(call_ctx, false, (uint16_t)call_offset,
                          data_size)) != NTASI_RTKIT_RUNTIME_OK) {
        /* Nothing reached the wire, so unwind completely and do NOT call the
         * completion: the contract is that a failed push never completes. */
        runtime->call_pending--;
        dcpep_async_depth--;
        runtime->command_offset = call_offset;
        if (dcpep_async_depth == 0u)
            dcpep_async_owner = NULL;
        return ASI_DCP_DCPEP_RUNTIME_ERR_TRANSPORT;
    }
    return ASI_DCP_DCPEP_RUNTIME_OK;
}

static int dcpep_async_dispatch_payload(
    struct asi_dcp_dcpep_runtime *runtime, uint64_t payload)
{
    struct dcpep_async_slot slot;
    uint32_t output_offset;
    uint8_t ctx;
    bool ack;
    uint16_t message_offset;
    uint32_t message_length;
    enum asi_dcpep_rx_route route;
    int status;

    if (asi_dcpep_msg_type(payload) != ASI_DCPEP_TYPE_MSG) {
        if (runtime->unrecognised_messages == 0)
            runtime->first_unrecognised_payload = payload;
        runtime->unrecognised_messages++;
        return ASI_DCP_DCPEP_RUNTIME_OK;
    }
    if (asi_dcpep_msg_parse(payload, &ctx, &ack, &message_offset,
                            &message_length) != ASI_DCPEP_OK)
        return ASI_DCP_DCPEP_RUNTIME_ERR_PROTOCOL;
    if (!ack) {
        if (asi_dcpep_rx_classify(ctx, false, &route) != ASI_DCPEP_OK) {
            if (runtime->unrecognised_messages == 0)
                runtime->first_unrecognised_payload = payload;
            runtime->unrecognised_messages++;
            return ASI_DCP_DCPEP_RUNTIME_OK;
        }
        /* A DCP-initiated callback -- D589 swap-complete arrives this way. */
        return dispatch_callback(runtime, payload);
    }
    if (dcpep_async_owner != runtime || dcpep_async_depth == 0u) {
        /* An ACK with nothing pushed is stale traffic from a prior epoch, or
         * belongs to a blocking call that is consuming its own ACKs. Neither
         * is ours to complete. */
        if (runtime->unrecognised_messages == 0)
            runtime->first_unrecognised_payload = payload;
        runtime->unrecognised_messages++;
        return ASI_DCP_DCPEP_RUNTIME_OK;
    }
    if (asi_dcpep_rx_classify(ctx, true, &route) != ASI_DCPEP_OK ||
        route != ASI_DCPEP_RX_ACK_CMD || message_offset != 0 ||
        message_length != 0) {
        return ASI_DCP_DCPEP_RUNTIME_ERR_PROTOCOL;
    }
    /* LIFO: an ACK completes the innermost outstanding call, exactly as the
     * command_offset stack and m1n1's DCPCallChannel model it. */
    slot = dcpep_async_stack[dcpep_async_depth - 1u];
    dcpep_async_depth--;
    runtime->call_pending--;
    runtime->command_offset = slot.call_offset;
    if (dcpep_async_depth == 0u)
        dcpep_async_owner = NULL;

    status = ASI_DCP_DCPEP_RUNTIME_OK;
    if (slot.output_len != 0) {
        output_offset = asi_dcpep_call_out_off(
            ASI_DCPEP_CH_CMD_BASE + slot.call_offset, slot.input_len);
        if ((uint64_t)output_offset + slot.output_len > runtime->shmem_size)
            status = ASI_DCP_DCPEP_RUNTIME_ERR_RANGE;
        else
            memcpy(slot.output, runtime->shmem + output_offset,
                   slot.output_len);
    }
    slot.done(slot.cookie, status, slot.output, slot.output_len);
    return ASI_DCP_DCPEP_RUNTIME_OK;
}

int asi_dcp_dcpep_runtime_service(struct asi_dcp_dcpep_runtime *runtime)
{
    struct ntasi_asc_message message;
    uint64_t deadline_us;
    uint32_t outstanding;
    int status;

    if (runtime == NULL || runtime->initialized == 0)
        return ASI_DCP_DCPEP_RUNTIME_ERR_ARGUMENT;
    outstanding = asi_dcp_dcpep_runtime_outstanding(runtime);
    /* A blocking call consumes its own ACK. An async service running under it
     * would steal that ACK before the caller can validate the command stack. */
    if (runtime->call_pending != outstanding)
        return ASI_DCP_DCPEP_RUNTIME_ERR_STATE;
    deadline_us = asi_dcp_dcpep_runtime_async_deadline_us(runtime);
    status = service_once(runtime, &message);
    /* The deadline forbids waiting for a future word. Evidence already
     * captured by the ISR still wins: consume one queued ACK or callback
     * before declaring an otherwise empty command timed out. */
    if (status == ASI_DCP_DCPEP_RUNTIME_NO_MESSAGE &&
        deadline_us != 0u &&
        runtime->ops.now_us(runtime->opaque) >= deadline_us) {
        return ASI_DCP_DCPEP_RUNTIME_ERR_TIMEOUT;
    }
    if (status != ASI_DCP_DCPEP_RUNTIME_APP_MESSAGE)
        return status;
    return dcpep_async_dispatch_payload(runtime, message.payload);
}

int asi_dcp_dcpep_runtime_fail_pending(
    struct asi_dcp_dcpep_runtime *runtime, int status)
{
    struct dcpep_async_slot pending[ASI_DCP_DCPEP_MAX_CALL_DEPTH];
    uint32_t count;
    uint32_t index;

    if (runtime == NULL || status >= ASI_DCP_DCPEP_RUNTIME_OK ||
        dcpep_async_owner != runtime || dcpep_async_depth == 0u) {
        return ASI_DCP_DCPEP_RUNTIME_ERR_STATE;
    }
    if (runtime->call_pending != dcpep_async_depth)
        return ASI_DCP_DCPEP_RUNTIME_ERR_STATE;
    count = dcpep_async_depth;
    memcpy(pending, dcpep_async_stack,
           (size_t)count * sizeof(pending[0]));
    memset(dcpep_async_stack, 0, sizeof(dcpep_async_stack));
    dcpep_async_depth = 0u;
    dcpep_async_owner = NULL;
    runtime->call_pending =
        runtime->call_pending >= count
            ? (uint8_t)(runtime->call_pending - count)
            : 0u;
    runtime->command_offset = pending[0].call_offset;
#if AGXW_ENABLE_IOMFB_CLIENT
    runtime->channel_dirty = 1u;
    if (status == ASI_DCP_DCPEP_RUNTIME_ERR_TIMEOUT)
        runtime->deadline_abandoned_calls++;
#endif
    for (index = count; index != 0u; index--) {
        struct dcpep_async_slot *slot = &pending[index - 1u];

        slot->done(slot->cookie, status, slot->output, slot->output_len);
    }
    return ASI_DCP_DCPEP_RUNTIME_OK;
}

static int dcpep_runtime_call_common(
    struct asi_dcp_dcpep_runtime *runtime, const char tag[4],
    const void *input, uint32_t input_len, uint32_t output_len,
    uint8_t *output, size_t output_capacity,
    asi_dcp_dcpep_runtime_input_builder builder, void *builder_opaque,
    bool oob)
{
    uint8_t *channel;
    uint32_t data_size;
    uint32_t ch_base;
    uint32_t output_offset;
    uint32_t call_offset;
    uint32_t prev_command_offset;
    uint32_t quiet_limit;
    uint8_t call_ctx;
    enum asi_dcpep_rx_route expected_ack;
    uint8_t ctx;
    bool ack;
    uint16_t message_offset;
    uint32_t message_length;
    uint32_t attempt;
#if AGXW_ENABLE_IOMFB_CLIENT
    uint64_t total;
    bool progress_watchdog;
#endif
    enum asi_dcpep_rx_route route;
    int status;

#if AGXW_ENABLE_IOMFB_CLIENT
    /*
     * A previous call abandoned its wait at the wall-clock deadline with its
     * packet still un-ACKed (channel_dirty).  A late ACK for that packet
     * would complete THIS call with the wrong output, so the channel refuses
     * new transactions for the rest of the epoch.  Checked before argument
     * validation so the refusal is unmistakably a state, not a usage error.
     */
    if (runtime != NULL && runtime->channel_dirty != 0)
        return ASI_DCP_DCPEP_RUNTIME_ERR_STATE;
#endif
    /*
     * Admission: depth zero, or a NESTED call issued from inside a callback
     * handler (in_callback != 0) -- the m1n1 rule (manager.py:55-59).  A
     * second depth-zero call while one is outstanding is a concurrency bug
     * in the caller, not a protocol feature, and stays rejected.
     *
     * A VOID-RETURN call carries output_len == 0 and no output buffer: both
     * references send exactly that shape (Asahi DCP_THUNK_VOID pushes
     * in_len 0 / out_len 0 / data NULL, iomfb_internal.h:14-19; m1n1's
     * `Call(void, ...)` serializes an empty out struct, ipc.py:387,138-139),
     * and A373 set_create_DFB -- the FIRST call of the D120 boot chain -- is
     * one of them.  Rejecting output == NULL unconditionally therefore
     * failed the IOMFB bring-up before A373 ever reached the mailbox, which
     * on hardware read as "DCP never answers set_create_DFB" (J414s
     * 2026-08-15: OpenStep=1 Boot1Step=1, DeadlineHits=1 -- one abandoned
     * call, the OUTER A401, because the nested call was refused here
     * instantly instead of ever waiting).  Only a missing buffer for a
     * nonzero reply length is a caller error.
     */
    if (runtime == NULL || tag == NULL ||
        (output == NULL && output_len != 0) ||
        output_capacity < output_len || runtime->initialized == 0 ||
        (oob && (runtime->call_pending != 0 || runtime->in_callback != 0)) ||
        (runtime->call_pending != 0 && runtime->in_callback == 0) ||
        runtime->call_pending >= ASI_DCP_DCPEP_MAX_CALL_DEPTH ||
        (input_len != 0 && input == NULL && builder == NULL) ||
        (input != NULL && builder != NULL)) {
        return ASI_DCP_DCPEP_RUNTIME_ERR_ARGUMENT;
    }
    data_size = asi_dcpep_call_data_size(input_len, output_len);
    /* Stack this packet behind every outstanding call's packet, exactly as
     * m1n1's channel cursor does (dcpep.py:66 `assert (self.off + data_size)
     * <= self.bufsize`, :73 `self.off += align_up(data_size, 0x40)`). */
    prev_command_offset = runtime->command_offset;
    ch_base = oob ? ASI_DCPEP_CH_OOBCMD_BASE : ASI_DCPEP_CH_CMD_BASE;
    call_offset = oob ? 0u : runtime->command_offset;
    if (call_offset > UINT16_MAX ||
        !asi_dcpep_channel_offset_valid(call_offset, data_size)) {
        return ASI_DCP_DCPEP_RUNTIME_ERR_RANGE;
    }
    channel = runtime->shmem + ch_base + call_offset;
    memset(channel, 0, data_size);
    asi_dcpep_call_hdr_pack(tag, input_len, output_len, channel);
    if (builder != NULL) {
        if (builder(builder_opaque, channel + ASI_DCPEP_CALL_HDR_SIZE,
                    input_len) != 0) {
            return ASI_DCP_DCPEP_RUNTIME_ERR_ARGUMENT;
        }
    } else if (input_len != 0) {
        memcpy(channel + ASI_DCPEP_CALL_HDR_SIZE, input, input_len);
    }
    /* A call made while servicing a callback goes out on the CB context;
     * a top-level call goes out on CMD.  m1n1 manager.py:55-59 keys this on
     * in_callback; Asahi keys the same decision on channel depth
     * (iomfb.c:96-107).  The two agree in every situation this runtime can
     * produce, because nested calls only ever originate in callback
     * handlers. */
    call_ctx = oob ? (uint8_t)ASI_DCPEP_CTX_OOBCMD
                   : (runtime->in_callback != 0 ? (uint8_t)ASI_DCPEP_CTX_CB
                                                : (uint8_t)ASI_DCPEP_CTX_CMD);
    expected_ack = oob ? ASI_DCPEP_RX_ACK_OOBCMD : ASI_DCPEP_RX_ACK_CMD;
    runtime->call_pending++;
    if (!oob) {
        runtime->command_offset =
            call_offset + asi_dcpep_call_stride(input_len, output_len);
    }
    if (ntasi_rtkit_runtime_send_application(
            runtime->rtkit, ASI_DCPEP_ENDPOINT,
            asi_dcpep_msg(call_ctx, false, (uint16_t)call_offset,
                            data_size)) !=
        NTASI_RTKIT_RUNTIME_OK) {
        status = ASI_DCP_DCPEP_RUNTIME_ERR_TRANSPORT;
        goto out;
    }
    /*
     * Wait semantics are selected by the override -- see the header note on
     * call_quiet_poll_limit.
     *
     * Override set (IOMFB client-open only): the attempt counter bounds
     * consecutive polls WITHOUT an endpoint-0x37 message; consuming one
     * resets it, so a boot-callback storm cannot exhaust the budget while
     * making progress -- only sustained silence times the call out.  Because
     * that makes the quiet counter a PROGRESS watchdog, a peer that never
     * stops talking could starve it forever; the 50x absolute ceiling
     * guarantees termination against that pathology.
     *
     * Override zero (every other caller, i.e. the proven IBOOT-mode
     * A407/A408 path): the attempt counter advances on EVERY iteration,
     * message or silence, and there is no ceiling and no reset -- the exact
     * pre-IOMFB behavior, preserved so this rework cannot change the timing
     * of the only working display path.
     *
     * Neither counter is a time bound.  The wall-clock authority is
     * call_deadline_us, tested at the TOP of every iteration (so every
     * `continue` path re-evaluates it): no combination of counter resets,
     * nested calls, or pump tick-rounding can extend a bring-up past it.
     */
    quiet_limit = runtime->call_quiet_poll_limit != 0
                      ? runtime->call_quiet_poll_limit
                      : runtime->rtkit->poll_limit;
#if AGXW_ENABLE_IOMFB_CLIENT
    progress_watchdog = runtime->call_quiet_poll_limit != 0;
    total = 0;
#endif
    for (attempt = 0; attempt < quiet_limit;) {
        struct ntasi_asc_message message;

#if AGXW_ENABLE_IOMFB_CLIENT
        /* Wall-clock deadline: bounds the whole (possibly nested) bring-up
         * chain regardless of what the peer sends. */
        if (runtime->call_deadline_us != 0 &&
            runtime->ops.now_us(runtime->opaque) >=
                runtime->call_deadline_us) {
            runtime->deadline_abandoned_calls++;
            runtime->channel_dirty = 1;
            status = ASI_DCP_DCPEP_RUNTIME_ERR_TIMEOUT;
            goto out;
        }
        /* Progress-watchdog ceiling: only when the IOMFB open armed the
         * quiet-poll override; guarantees termination against a peer that
         * never goes silent. */
        if (progress_watchdog && ++total >= (uint64_t)quiet_limit * 50u) {
            status = ASI_DCP_DCPEP_RUNTIME_ERR_TIMEOUT;
            goto out;
        }
#endif
        status = service_once(runtime, &message);
        if (status == ASI_DCP_DCPEP_RUNTIME_APP_MESSAGE) {
#if AGXW_ENABLE_IOMFB_CLIENT
            /* Progress watchdog resets on any message; the plain caller
             * counts every iteration toward the absolute budget. */
            if (progress_watchdog)
                attempt = 0;
            else
                attempt++;
#else
            /* 0.1.321 semantics: one attempt consumed per loop iteration,
             * message or not, bounded absolutely by poll_limit -- no reset,
             * no ceiling. */
            attempt++;
#endif
            if (asi_dcpep_msg_parse(message.payload, &ctx, &ack,
                                      &message_offset, &message_length) !=
                ASI_DCPEP_OK) {
                status = ASI_DCP_DCPEP_RUNTIME_ERR_PROTOCOL;
                goto out;
            }
            if (!ack) {
                if (asi_dcpep_rx_classify(ctx, false, &route) !=
                    ASI_DCPEP_OK) {
                    if (runtime->unrecognised_messages == 0)
                        runtime->first_unrecognised_payload = message.payload;
                    runtime->unrecognised_messages++;
                    continue;
                }
                /* A DCP-initiated callback interleaved with our own
                 * outstanding call. Service it and keep waiting for the ACK
                 * (Asahi iomfb.c:330-344 does the same from its RTKit
                 * thread). */
                status = dispatch_callback(runtime, message.payload);
                if (status != ASI_DCP_DCPEP_RUNTIME_OK)
                    goto out;
                continue;
            }
            /* An ACK completes the INNERMOST outstanding call -- this one.
             * Both CMD and CB ACK contexts land here (m1n1 dcpep.py:135-137
             * folds them into one channel stack). */
            if (asi_dcpep_rx_classify(ctx, true, &route) != ASI_DCPEP_OK ||
                route != expected_ack || message_offset != 0 ||
                message_length != 0) {
                status = ASI_DCP_DCPEP_RUNTIME_ERR_PROTOCOL;
                goto out;
            }
            output_offset = asi_dcpep_call_out_off(
                ch_base + call_offset, input_len);
            if ((uint64_t)output_offset + output_len > runtime->shmem_size) {
                status = ASI_DCP_DCPEP_RUNTIME_ERR_RANGE;
                goto out;
            }
            /* Void-return calls have no reply region and may pass
             * output == NULL; memcpy with a null destination is undefined
             * even for zero bytes. */
            if (output_len != 0)
                memcpy(output, runtime->shmem + output_offset, output_len);
            status = ASI_DCP_DCPEP_RUNTIME_OK;
            goto out;
        }
        if (status < 0)
            goto out;
        attempt++;
        if (wait_pump(runtime) != ASI_DCP_DCPEP_RUNTIME_OK) {
            status = ASI_DCP_DCPEP_RUNTIME_ERR_TRANSPORT;
            goto out;
        }
    }
    status = ASI_DCP_DCPEP_RUNTIME_ERR_TIMEOUT;
out:
    runtime->command_offset = prev_command_offset;
    runtime->call_pending--;
    return status;
}

int asi_dcp_dcpep_runtime_call(
    struct asi_dcp_dcpep_runtime *runtime, const char tag[4],
    const void *input, uint32_t input_len, uint32_t output_len,
    uint8_t *output, size_t output_capacity)
{
    return dcpep_runtime_call_common(
        runtime, tag, input, input_len, output_len, output, output_capacity,
        NULL, NULL, false);
}

int asi_dcp_dcpep_runtime_call_oob(
    struct asi_dcp_dcpep_runtime *runtime, const char tag[4],
    const void *input, uint32_t input_len, uint32_t output_len,
    uint8_t *output, size_t output_capacity)
{
    return dcpep_runtime_call_common(
        runtime, tag, input, input_len, output_len, output, output_capacity,
        NULL, NULL, true);
}

int asi_dcp_dcpep_runtime_call_build(
    struct asi_dcp_dcpep_runtime *runtime, const char tag[4],
    uint32_t input_len, uint32_t output_len, uint8_t *output,
    size_t output_capacity, asi_dcp_dcpep_runtime_input_builder builder,
    void *builder_opaque)
{
    if (builder == NULL)
        return ASI_DCP_DCPEP_RUNTIME_ERR_ARGUMENT;
    return dcpep_runtime_call_common(
        runtime, tag, NULL, input_len, output_len, output, output_capacity,
        builder, builder_opaque, false);
}

int asi_dcp_dcpep_runtime_poll(
    struct asi_dcp_dcpep_runtime *runtime)
{
    struct ntasi_asc_message message;
    int status;
#if !AGXW_ENABLE_IOMFB_CLIENT
    enum asi_dcpep_rx_route route;
    uint16_t offset;
    uint32_t length;
    uint8_t ctx;
    bool ack;
#endif

    if (runtime == NULL || runtime->rtkit == NULL ||
        runtime->shmem == NULL || runtime->initialized == 0 ||
        runtime->call_pending != 0) {
        return ASI_DCP_DCPEP_RUNTIME_ERR_STATE;
    }
    status = service_once(runtime, &message);
    if (status == ASI_DCP_DCPEP_RUNTIME_NO_MESSAGE)
        return status;
    if (status != ASI_DCP_DCPEP_RUNTIME_APP_MESSAGE) {
        return status;
    }
#if AGXW_ENABLE_IOMFB_CLIENT
    return asi_dcp_dcpep_runtime_dispatch(runtime, message.payload);
#else
    /* Bisect configuration: the exact 0.1.321 inline classification. */
    if (asi_dcpep_msg_type(message.payload) != ASI_DCPEP_TYPE_MSG) {
        if (runtime->unrecognised_messages == 0)
            runtime->first_unrecognised_payload = message.payload;
        runtime->unrecognised_messages++;
        return ASI_DCP_DCPEP_RUNTIME_OK;
    }
    if (asi_dcpep_msg_parse(message.payload, &ctx, &ack, &offset,
                            &length) != ASI_DCPEP_OK) {
        return ASI_DCP_DCPEP_RUNTIME_ERR_PROTOCOL;
    }
    if (ack || asi_dcpep_rx_classify(ctx, false, &route) != ASI_DCPEP_OK) {
        if (runtime->unrecognised_messages == 0)
            runtime->first_unrecognised_payload = message.payload;
        runtime->unrecognised_messages++;
        return ASI_DCP_DCPEP_RUNTIME_OK;
    }
    (void)offset;
    (void)length;
    status = dispatch_callback(runtime, message.payload);
    return status;
#endif
}

#if AGXW_ENABLE_IOMFB_CLIENT
int asi_dcp_dcpep_runtime_dispatch(
    struct asi_dcp_dcpep_runtime *runtime, uint64_t payload)
{
    uint32_t pushed;

    if (runtime == NULL || runtime->rtkit == NULL ||
        runtime->shmem == NULL || runtime->initialized == 0) {
        return ASI_DCP_DCPEP_RUNTIME_ERR_STATE;
    }
    pushed = asi_dcp_dcpep_runtime_outstanding(runtime);
    if (runtime->call_pending != pushed)
        return ASI_DCP_DCPEP_RUNTIME_ERR_STATE;
    return dcpep_async_dispatch_payload(runtime, payload);
}
#endif /* AGXW_ENABLE_IOMFB_CLIENT */

void asi_dcp_dcpep_runtime_stop(
    struct asi_dcp_dcpep_runtime *runtime)
{
    if (runtime != NULL) {
        runtime->initialized = 0;
        runtime->call_pending = 0;
        runtime->in_callback = 0;
        runtime->command_offset = 0;
        runtime->call_quiet_poll_limit = 0;
#if AGXW_ENABLE_IOMFB_CLIENT
        runtime->call_deadline_us = 0;
        runtime->channel_dirty = 0;
#endif
        runtime->rtkit = NULL;
        runtime->shmem = NULL;
        runtime->shmem_dva = 0;
        runtime->shmem_size = 0;
    }
}

void asi_dcp_dcpep_runtime_abort_pending_after_quiesce(
    struct asi_dcp_dcpep_runtime *runtime)
{
    if (runtime == NULL)
        return;
    if (dcpep_async_owner == runtime) {
        memset(dcpep_async_stack, 0, sizeof(dcpep_async_stack));
        dcpep_async_depth = 0u;
        dcpep_async_owner = NULL;
    }
    runtime->call_pending = 0u;
    runtime->in_callback = 0u;
    runtime->command_offset = 0u;
}
