/* SPDX-License-Identifier: MIT */
#include "AppleDcpIbootRuntimeCore.h"

#include <string.h>

static uint32_t load_u32le(const uint8_t *bytes)
{
    return (uint32_t)bytes[0] | ((uint32_t)bytes[1] << 8) |
           ((uint32_t)bytes[2] << 16) | ((uint32_t)bytes[3] << 24);
}

static int release_buffer(
    struct asi_dcp_iboot_runtime *runtime,
    struct asi_dcp_iboot_mapped_buffer *buffer)
{
    int status;

    if (buffer->allocation_active == 0) {
        return ASI_DCP_IBOOT_RUNTIME_OK;
    }
    if (buffer->mapping_owned != 0) {
        status = ntasi_dart_handoff_unmap(runtime->dart, buffer->iova,
                                          buffer->mapped_length);
        if (status != NTASI_DART_HANDOFF_OK) {
            buffer->release_pending = 1;
            return ASI_DCP_IBOOT_RUNTIME_ERR_RELEASE;
        }
        buffer->mapping_owned = 0;
    }
    runtime->ops.release_pages(runtime->opaque, &buffer->allocation);
    memset(buffer, 0, sizeof(*buffer));
    return ASI_DCP_IBOOT_RUNTIME_OK;
}

static int allocate_buffer(
    struct asi_dcp_iboot_runtime *runtime,
    struct asi_dcp_iboot_mapped_buffer *buffer, size_t size)
{
    size_t aligned_size;
    size_t expected_pages;
    int status;

    if (size == 0 || size > SIZE_MAX - (NTASI_DART_PAGE_SIZE - 1u) ||
        buffer->allocation_active != 0) {
        return ASI_DCP_IBOOT_RUNTIME_ERR_ARGUMENT;
    }
    aligned_size = (size + (NTASI_DART_PAGE_SIZE - 1u)) &
                   ~((size_t)NTASI_DART_PAGE_SIZE - 1u);
    expected_pages = aligned_size / NTASI_DART_PAGE_SIZE;
    memset(buffer, 0, sizeof(*buffer));
    status = runtime->ops.allocate_pages(
        runtime->opaque, aligned_size, NTASI_DART_PAGE_SIZE,
        &buffer->allocation);
    if (status != 0) {
        memset(buffer, 0, sizeof(*buffer));
        return ASI_DCP_IBOOT_RUNTIME_ERR_ALLOCATE;
    }
    buffer->allocation_active = 1;
    if (buffer->allocation.cpu_address == NULL ||
        buffer->allocation.physical_pages == NULL ||
        buffer->allocation.size < aligned_size ||
        buffer->allocation.page_count != expected_pages) {
        (void)release_buffer(runtime, buffer);
        return ASI_DCP_IBOOT_RUNTIME_ERR_ALLOCATE;
    }
    status = ntasi_dart_handoff_map_pages(
        runtime->dart, buffer->allocation.physical_pages,
        buffer->allocation.page_count, &buffer->iova);
    if (status != NTASI_DART_HANDOFF_OK) {
        if (status == NTASI_DART_HANDOFF_ERR_INVALIDATE) {
            buffer->mapping_owned = 1;
            buffer->mapped_length = aligned_size;
            buffer->release_pending = 1;
        } else {
            (void)release_buffer(runtime, buffer);
        }
        return ASI_DCP_IBOOT_RUNTIME_ERR_MAP;
    }
    buffer->mapping_owned = 1;
    buffer->mapped_length = aligned_size;
    return ASI_DCP_IBOOT_RUNTIME_OK;
}

static int acknowledge(
    struct asi_dcp_iboot_runtime *runtime)
{
    return asi_dcp_afk_transport_rx_ack(runtime->afk) ==
                   NTASI_AFK_RUNTIME_OK
               ? ASI_DCP_IBOOT_RUNTIME_OK
               : ASI_DCP_IBOOT_RUNTIME_ERR_PROTOCOL;
}

static int pump_once(struct asi_dcp_iboot_runtime *runtime)
{
    return runtime->ops.pump(runtime->opaque) == 0
               ? ASI_DCP_IBOOT_RUNTIME_OK
               : ASI_DCP_IBOOT_RUNTIME_ERR_TRANSPORT;
}

static int command_uncertain(
    struct asi_dcp_iboot_runtime *runtime, int status)
{
    runtime->command_active = 0;
    runtime->channel_dirty = 1;
    return status;
}

static void command_terminal(struct asi_dcp_iboot_runtime *runtime)
{
    runtime->command_active = 0;
    runtime->channel_dirty = 0;
}

int asi_dcp_iboot_runtime_init(
    struct asi_dcp_iboot_runtime *runtime,
    struct asi_dcp_afk_transport *afk,
    struct ntasi_dart_handoff_runtime *dart,
    const struct asi_dcp_iboot_runtime_ops *ops, void *opaque,
    uint32_t poll_limit)
{
    if (runtime == NULL || afk == NULL || dart == NULL || ops == NULL ||
        ops->allocate_pages == NULL || ops->release_pages == NULL ||
        ops->pump == NULL || poll_limit == 0 || dart->initialized == 0 ||
        dart->faulted != 0) {
        return ASI_DCP_IBOOT_RUNTIME_ERR_ARGUMENT;
    }
    memset(runtime, 0, sizeof(*runtime));
    runtime->afk = afk;
    runtime->dart = dart;
    runtime->ops = *ops;
    runtime->opaque = opaque;
    runtime->poll_limit = poll_limit;
    return ASI_DCP_IBOOT_RUNTIME_OK;
}

int asi_dcp_iboot_runtime_discover(
    struct asi_dcp_iboot_runtime *runtime)
{
    uint32_t attempt;

    if (runtime == NULL || runtime->afk == NULL ||
        runtime->afk->afk.state != NTASI_AFK_STATE_STARTED ||
        runtime->service_ready != 0 || runtime->buffers_ready != 0) {
        return ASI_DCP_IBOOT_RUNTIME_ERR_STATE;
    }
    for (attempt = 0; attempt < runtime->poll_limit; attempt++) {
        struct ntasi_afk_runtime_entry entry;
        int status = asi_dcp_afk_transport_rx_peek(runtime->afk, &entry);

        if (status == NTASI_AFK_RUNTIME_DATA_READY) {
            struct asi_dcp_service_announcement announcement;
            int parsed = ASI_DCP_SERVICE_ERR_WIRE;

            if (entry.type == NTASI_EPIC_TYPE_NOTIFY ||
                entry.type == NTASI_EPIC_TYPE_REPLY) {
                parsed = asi_dcp_service_announcement_parse(
                    entry.payload, entry.size, &announcement);
            }
            if (parsed == ASI_DCP_SERVICE_OK &&
                (strcmp(announcement.provider_class,
                        ASI_DCP_IBOOT_SERVICE_CLASS) == 0 ||
                 strcmp(announcement.provider_class,
                        "dispext-service") == 0)) {
                runtime->channel = entry.channel;
                if (acknowledge(runtime) != ASI_DCP_IBOOT_RUNTIME_OK) {
                    return ASI_DCP_IBOOT_RUNTIME_ERR_PROTOCOL;
                }
                status = allocate_buffer(runtime, &runtime->tx,
                                         ASI_DCP_IB_TXBUF_LEN);
                if (status != ASI_DCP_IBOOT_RUNTIME_OK) {
                    runtime->channel = 0;
                    return status;
                }
                status = allocate_buffer(runtime, &runtime->rx,
                                         ASI_DCP_IB_RXBUF_LEN);
                if (status != ASI_DCP_IBOOT_RUNTIME_OK) {
                    (void)release_buffer(runtime, &runtime->tx);
                    runtime->channel = 0;
                    return status;
                }
                runtime->service_ready = 1;
                runtime->buffers_ready = 1;
                /* A successful announcement and fresh OOL mapping establish
                 * a new firmware ownership epoch after a prior quiesce. */
                runtime->firmware_quiesced = 0;
                return ASI_DCP_IBOOT_RUNTIME_OK;
            }
            if (acknowledge(runtime) != ASI_DCP_IBOOT_RUNTIME_OK) {
                return ASI_DCP_IBOOT_RUNTIME_ERR_PROTOCOL;
            }
        } else if (status != NTASI_AFK_RUNTIME_OK) {
            return ASI_DCP_IBOOT_RUNTIME_ERR_PROTOCOL;
        }
        if (pump_once(runtime) != ASI_DCP_IBOOT_RUNTIME_OK) {
            return ASI_DCP_IBOOT_RUNTIME_ERR_TRANSPORT;
        }
    }
    return ASI_DCP_IBOOT_RUNTIME_ERR_TIMEOUT;
}

static int command(
    struct asi_dcp_iboot_runtime *runtime, uint32_t expected_op,
    const uint8_t *request, size_t request_size, uint8_t *response,
    size_t response_capacity, size_t *response_size,
    int no_response)
{
    uint8_t command[NTASI_EPIC_CMD_MSG_SIZE];
    uint32_t attempt;
    int status;

    if (runtime == NULL || request == NULL ||
        (no_response == 0 && (response == NULL || response_size == NULL))) {
        return ASI_DCP_IBOOT_RUNTIME_ERR_ARGUMENT;
    }
    if (runtime->service_ready == 0 || runtime->buffers_ready == 0 ||
        runtime->afk->afk.state != NTASI_AFK_STATE_STARTED ||
        runtime->firmware_quiesced != 0 ||
        runtime->command_active != 0 || runtime->channel_dirty != 0) {
        return ASI_DCP_IBOOT_RUNTIME_ERR_STATE;
    }
    if (request_size < ASI_DCP_IB_TXHDR_SIZE ||
        request_size > ASI_DCP_IB_TXBUF_LEN ||
        (no_response == 0 &&
         response_capacity < ASI_DCP_IB_RXHDR_SIZE) ||
        load_u32le(request) != expected_op ||
        load_u32le(request + 4u) != request_size) {
        return ASI_DCP_IBOOT_RUNTIME_ERR_RANGE;
    }
    if (no_response == 0) {
        *response_size = 0;
    }
    memcpy(runtime->tx.allocation.cpu_address, request, request_size);
    memset(runtime->rx.allocation.cpu_address, 0,
           runtime->rx.allocation.size);
    if (runtime->ops.write_barrier != NULL) {
        runtime->ops.write_barrier(runtime->opaque);
    }
    (void)ntasi_epic_cmd_pack(
        runtime->sequence++, ASI_DCP_IB_SUBTYPE, runtime->tx.iova,
        (uint32_t)request_size, runtime->rx.iova,
        (uint32_t)runtime->rx.mapped_length, command);
    /* Once the descriptor is committed to the AFK producer path, retain the
     * OOL pages until AFK shutdown or a proven DCP quiesce, even if the
     * mailbox doorbell itself fails. */
    runtime->firmware_has_buffers = 1;
    runtime->command_active = 1;
    status = asi_dcp_afk_transport_tx(
        runtime->afk, runtime->channel, NTASI_EPIC_TYPE_COMMAND, command,
        sizeof(command));
    if (status != NTASI_AFK_RUNTIME_OK) {
        return command_uncertain(
            runtime, ASI_DCP_IBOOT_RUNTIME_ERR_TRANSPORT);
    }

    for (attempt = 0; attempt < runtime->poll_limit; attempt++) {
        struct ntasi_afk_runtime_entry entry;

        status = asi_dcp_afk_transport_rx_peek(runtime->afk, &entry);
        if (status == NTASI_AFK_RUNTIME_DATA_READY) {
            if ((entry.type == NTASI_EPIC_TYPE_REPLY ||
                 entry.type == NTASI_EPIC_TYPE_NOTIFY) &&
                entry.channel == runtime->channel) {
                int32_t retcode;
                uint64_t rx_dva;
                uint32_t rx_length;

                status = ntasi_epic_cmd_reply_parse(
                    entry.payload, entry.size, ASI_DCP_IB_SUBTYPE,
                    &retcode, &rx_dva, &rx_length);
                if (status == NTASI_AFK_OK) {
                    uint32_t reply_op;
                    uint32_t reply_length;

                    if (acknowledge(runtime) !=
                        ASI_DCP_IBOOT_RUNTIME_OK) {
                        return command_uncertain(
                            runtime, ASI_DCP_IBOOT_RUNTIME_ERR_PROTOCOL);
                    }
                    if (retcode != 0) {
                        /* An explicit firmware NAK is terminal. EPIC hdr.seq
                         * is an endpoint-local transmit sequence, not a
                         * correlation cookie. m1n1 relies on the same
                         * one-owner rule instead of matching it. */
                        command_terminal(runtime);
                        return ASI_DCP_IBOOT_RUNTIME_ERR_FIRMWARE;
                    }
                    if (rx_dva != runtime->rx.iova ||
                        rx_length > runtime->rx.mapped_length ||
                        (no_response == 0 &&
                         rx_length > response_capacity)) {
                        return command_uncertain(
                            runtime, ASI_DCP_IBOOT_RUNTIME_ERR_RANGE);
                    }
                    /* m1n1's write-only iBoot calls accept the canonical
                     * successful EPIC reply with no OOL bytes.  POWER is the
                     * first such command in takeover, so forcing an iBoot
                     * header here makes the panel visibly switch and then
                     * falsely reports a protocol failure. */
                    if (no_response != 0 && rx_length == 0) {
                        command_terminal(runtime);
                        return ASI_DCP_IBOOT_RUNTIME_OK;
                    }
                    if (rx_length < ASI_DCP_IB_RXHDR_SIZE) {
                        return command_uncertain(
                            runtime, ASI_DCP_IBOOT_RUNTIME_ERR_RANGE);
                    }
                    if (runtime->ops.read_barrier != NULL) {
                        runtime->ops.read_barrier(runtime->opaque);
                    }
                    if (asi_dcp_ib_rxhdr_parse(
                            runtime->rx.allocation.cpu_address, rx_length,
                            &reply_op, &reply_length) != ASI_DCP_OK ||
                        reply_op != expected_op ||
                        /* The iBoot rx header length is the total message
                         * size, not the body size (iboot.py returns
                         * resp[8:rlen]).  Requiring equality also rejects
                         * stale/trailing bytes in the reusable RX buffer. */
                        reply_length != rx_length) {
                        return command_uncertain(
                            runtime, ASI_DCP_IBOOT_RUNTIME_ERR_PROTOCOL);
                    }
                    if (no_response != 0) {
                        if (rx_length != ASI_DCP_IB_RXHDR_SIZE) {
                            return command_uncertain(
                                runtime,
                                ASI_DCP_IBOOT_RUNTIME_ERR_PROTOCOL);
                        }
                        command_terminal(runtime);
                        return ASI_DCP_IBOOT_RUNTIME_OK;
                    }
                    memcpy(response, runtime->rx.allocation.cpu_address,
                           rx_length);
                    *response_size = rx_length;
                    command_terminal(runtime);
                    return ASI_DCP_IBOOT_RUNTIME_OK;
                }
            }
            if (acknowledge(runtime) != ASI_DCP_IBOOT_RUNTIME_OK) {
                return command_uncertain(
                    runtime, ASI_DCP_IBOOT_RUNTIME_ERR_PROTOCOL);
            }
        } else if (status != NTASI_AFK_RUNTIME_OK) {
            return command_uncertain(
                runtime, ASI_DCP_IBOOT_RUNTIME_ERR_PROTOCOL);
        }
        if (pump_once(runtime) != ASI_DCP_IBOOT_RUNTIME_OK) {
            return command_uncertain(
                runtime, ASI_DCP_IBOOT_RUNTIME_ERR_TRANSPORT);
        }
    }
    return command_uncertain(
        runtime, ASI_DCP_IBOOT_RUNTIME_ERR_TIMEOUT);
}

int asi_dcp_iboot_runtime_command(
    struct asi_dcp_iboot_runtime *runtime, uint32_t expected_op,
    const uint8_t *request, size_t request_size, uint8_t *response,
    size_t response_capacity, size_t *response_size)
{
    return command(runtime, expected_op, request, request_size, response,
                   response_capacity, response_size, 0);
}

int asi_dcp_iboot_runtime_command_no_response(
    struct asi_dcp_iboot_runtime *runtime, uint32_t expected_op,
    const uint8_t *request, size_t request_size)
{
    return command(runtime, expected_op, request, request_size, NULL, 0,
                   NULL, 1);
}

int asi_dcp_iboot_runtime_mark_firmware_quiesced(
    struct asi_dcp_iboot_runtime *runtime)
{
    if (runtime == NULL) {
        return ASI_DCP_IBOOT_RUNTIME_ERR_ARGUMENT;
    }
    runtime->firmware_has_buffers = 0;
    runtime->firmware_quiesced = 1;
    runtime->command_active = 0;
    runtime->channel_dirty = 0;
    return ASI_DCP_IBOOT_RUNTIME_OK;
}

int asi_dcp_iboot_runtime_release(
    struct asi_dcp_iboot_runtime *runtime)
{
    int tx_status;
    int rx_status;

    if (runtime == NULL) {
        return ASI_DCP_IBOOT_RUNTIME_ERR_ARGUMENT;
    }
    if (runtime->firmware_has_buffers != 0) {
        return ASI_DCP_IBOOT_RUNTIME_ERR_STATE;
    }
    tx_status = release_buffer(runtime, &runtime->tx);
    rx_status = release_buffer(runtime, &runtime->rx);
    if (tx_status != ASI_DCP_IBOOT_RUNTIME_OK ||
        rx_status != ASI_DCP_IBOOT_RUNTIME_OK) {
        return ASI_DCP_IBOOT_RUNTIME_ERR_RELEASE;
    }
    runtime->service_ready = 0;
    runtime->buffers_ready = 0;
    runtime->channel = 0;
    runtime->sequence = 0;
    runtime->command_active = 0;
    runtime->channel_dirty = 0;
    return ASI_DCP_IBOOT_RUNTIME_OK;
}

int asi_dcp_iboot_runtime_retry_release(
    struct asi_dcp_iboot_runtime *runtime)
{
    int result = ASI_DCP_IBOOT_RUNTIME_OK;

    if (runtime == NULL ||
        (runtime->tx.release_pending == 0 &&
         runtime->rx.release_pending == 0)) {
        return ASI_DCP_IBOOT_RUNTIME_ERR_STATE;
    }
    if (runtime->firmware_has_buffers != 0) {
        return ASI_DCP_IBOOT_RUNTIME_ERR_STATE;
    }
    if (runtime->tx.release_pending != 0 &&
        release_buffer(runtime, &runtime->tx) !=
            ASI_DCP_IBOOT_RUNTIME_OK) {
        result = ASI_DCP_IBOOT_RUNTIME_ERR_RELEASE;
    }
    if (runtime->rx.release_pending != 0 &&
        release_buffer(runtime, &runtime->rx) !=
            ASI_DCP_IBOOT_RUNTIME_OK) {
        result = ASI_DCP_IBOOT_RUNTIME_ERR_RELEASE;
    }
    if (result == ASI_DCP_IBOOT_RUNTIME_OK) {
        runtime->service_ready = 0;
        runtime->buffers_ready = 0;
        runtime->channel = 0;
        runtime->sequence = 0;
        runtime->command_active = 0;
        runtime->channel_dirty = 0;
    }
    return result;
}
