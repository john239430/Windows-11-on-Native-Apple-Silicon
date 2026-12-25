/* SPDX-License-Identifier: MIT */
#include "AppleSmcSessionCore.h"

#include <string.h>

/*
 * RTKit management-endpoint message constants, transcribed from m1n1
 * src/rtkit.c (the same values AppleRtkitRuntimeCore.c pins privately;
 * they are protocol constants, not shared code).
 */
#define MGMT_POWER_STATE_MASK UINT64_C(0xffff)
#define MGMT_IOP_POWER_STATE 6u
#define MGMT_IOP_POWER_STATE_ACK 7u
#define MGMT_START_ENDPOINT 5u
#define MGMT_START_ENDPOINT_FLAG (UINT64_C(1) << 1)
#define MGMT_START_ENDPOINT_SHIFT 32u
#define MGMT_AP_POWER_STATE 0x0bu

#define RTKIT_POWER_SLEEP 0x01u
#define RTKIT_POWER_ON 0x20u
#define RTKIT_POWER_INIT 0x220u

#define BUFFER_REQUEST 1u
#define BUFFER_REQUEST_SIZE_SHIFT 44u
#define BUFFER_REQUEST_SIZE_MASK (UINT64_C(0xff) << BUFFER_REQUEST_SIZE_SHIFT)
#define BUFFER_REQUEST_IOVA_MASK ((UINT64_C(1) << 44) - 1u)

#define SYSLOG_INIT 8u
#define SYSLOG_LOG 5u
#define IOREPORT_ACK_A 8u
#define IOREPORT_ACK_B 0x0cu

#define TRACEKIT_ENDPOINT 0x0au
#define OSLOG_TYPE_SHIFT 56u
#define OSLOG_TYPE_MASK (UINT64_C(0xff) << OSLOG_TYPE_SHIFT)
#define OSLOG_BUFFER_REQUEST 1u
#define OSLOG_SIZE_SHIFT 36u
#define OSLOG_SIZE_MASK (UINT64_C(0xfffff) << OSLOG_SIZE_SHIFT)
#define OSLOG_IOVA_MASK ((UINT64_C(1) << 36) - 1u)

static uint64_t with_type(uint8_t type)
{
    return ntasi_rtkit_with_mgmt_type(0, type);
}

static int send_message(struct ntasi_smc_session *session,
                        uint8_t endpoint, uint64_t payload)
{
    struct ntasi_asc_message message = {
        .payload = payload,
        .endpoint = endpoint,
    };

    return ntasi_asc_send(session->asc, &message) == NTASI_ASC_OK
               ? NTASI_SMC_SESSION_OK
               : NTASI_SMC_SESSION_ERR_TRANSPORT;
}

static int receive_bounded(struct ntasi_smc_session *session,
                           struct ntasi_asc_message *message)
{
    uint32_t attempt;

    for (attempt = 0; attempt < session->poll_limit; ++attempt) {
        int status = ntasi_asc_receive(session->asc, message);

        if (status == NTASI_ASC_OK)
            return NTASI_SMC_SESSION_OK;
        if (status != NTASI_ASC_NO_MESSAGE)
            return NTASI_SMC_SESSION_ERR_TRANSPORT;
    }
    return NTASI_SMC_SESSION_ERR_TIMEOUT;
}

/*
 * A window check with the same shape as Linux apple_smc_rtkit_shmem_setup
 * (macsmc.c:307-332): the address must be nonzero, must not overflow, and
 * [address, address + size) must lie entirely inside the SRAM aperture.
 */
static bool sram_window_contains(const struct ntasi_smc_session *session,
                                 uint64_t address, uint64_t size)
{
    uint64_t end;

    if (address == 0 || size == 0)
        return false;
    end = address + size;
    if (end < address)
        return false;
    if (address < session->sram_base)
        return false;
    if (end > session->sram_base + session->sram_size)
        return false;
    return true;
}

/*
 * SRAM buffer-request policy, m1n1 rtkit.c:371-379 (`rtk->sram` branch):
 * the IOP provides the buffer address itself; accept it without allocating
 * and without sending a reply, or fail closed. Linux enforces the identical
 * containment rule for every SMC buffer (macsmc.c:307-332).
 */
static int handle_buffer_request(struct ntasi_smc_session *session,
                                 const struct ntasi_asc_message *message)
{
    uint64_t pages;
    uint64_t address;
    uint64_t size;

    if (message->endpoint == NTASI_RTKIT_EP_OSLOG) {
        uint64_t raw_size =
            (message->payload & OSLOG_SIZE_MASK) >> OSLOG_SIZE_SHIFT;

        address = (message->payload & OSLOG_IOVA_MASK) << 12;
        size = raw_size;
    } else {
        pages = (message->payload & BUFFER_REQUEST_SIZE_MASK) >>
                BUFFER_REQUEST_SIZE_SHIFT;
        address = message->payload & BUFFER_REQUEST_IOVA_MASK;
        size = pages << 12;
    }

    if (!sram_window_contains(session, address, size))
        return NTASI_SMC_SESSION_ERR_BUFFER;

    if (message->endpoint == NTASI_RTKIT_EP_CRASHLOG) {
        if (session->crashlog_granted) {
            /* A second crashlog grant is the crash signal (m1n1
             * rtkit.c handle path; AppleRtkitRuntimeCore mirrors it). */
            session->crashed = true;
            return NTASI_SMC_SESSION_ERR_CRASHED;
        }
        session->crashlog_granted = true;
        session->crashlog_address = address;
    }

    /* IOP-provided buffer: no reply is sent (rtkit.c:371-379). */
    return NTASI_SMC_SESSION_OK;
}

/* smc_handle_msg (smc.c:44-58) with Linux's id check (macsmc.c:91-95). */
static int handle_smc_message(struct ntasi_smc_session *session, uint64_t payload)
{
    uint8_t id;

    if (!session->shmem_valid) {
        /* First endpoint-0x20 message after SMC_INITIALIZE is the shared
         * memory address (smc.c:46-47; macsmc.c:346-348). Validate it
         * against the SRAM aperture before believing it. */
        if (!sram_window_contains(session, payload, NTASI_SMC_SHMEM_SIZE))
            return NTASI_SMC_SESSION_ERR_BUFFER;
        session->shmem_address = payload;
        session->shmem_valid = true;
        return NTASI_SMC_SESSION_OK;
    }

    if (ntasi_smc_result_is_notification(payload)) {
        session->notification_count++;
        session->last_notification = ntasi_smc_result_value(payload);
        return NTASI_SMC_SESSION_NOTIFICATION;
    }

    id = ntasi_smc_result_id(payload);
    if (!session->outstanding[id])
        return NTASI_SMC_SESSION_ERR_PROTOCOL;
    session->outstanding[id] = false;
    session->completion[id] = payload;
    return NTASI_SMC_SESSION_OK;
}

int ntasi_smc_session_service(struct ntasi_smc_session *session)
{
    struct ntasi_asc_message message;
    uint8_t type;
    int status;

    if (session == NULL || session->asc == NULL)
        return NTASI_SMC_SESSION_ERR_ARGUMENT;
    if (session->crashed)
        return NTASI_SMC_SESSION_ERR_CRASHED;

    status = ntasi_asc_receive(session->asc, &message);
    if (status == NTASI_ASC_NO_MESSAGE)
        return NTASI_SMC_SESSION_NO_MESSAGE;
    if (status != NTASI_ASC_OK)
        return NTASI_SMC_SESSION_ERR_TRANSPORT;
    if (!ntasi_rtkit_ep_valid(message.endpoint))
        return NTASI_SMC_SESSION_ERR_PROTOCOL;

    if (message.endpoint == NTASI_SMC_ENDPOINT)
        return handle_smc_message(session, message.payload);
    if (message.endpoint >= NTASI_SMC_SYSTEM_ENDPOINT_LIMIT) {
        /* SMC exposes exactly one application endpoint; anything else is a
         * protocol violation, not something to ignore. */
        return NTASI_SMC_SESSION_ERR_PROTOCOL;
    }

    type = ntasi_rtkit_mgmt_type(message.payload);
    switch (message.endpoint) {
    case NTASI_RTKIT_EP_MGMT:
        if (type == MGMT_IOP_POWER_STATE_ACK) {
            session->iop_power =
                (uint32_t)(message.payload & MGMT_POWER_STATE_MASK);
            return NTASI_SMC_SESSION_OK;
        }
        if (type == MGMT_AP_POWER_STATE) {
            session->ap_power =
                (uint32_t)(message.payload & MGMT_POWER_STATE_MASK);
            return NTASI_SMC_SESSION_OK;
        }
        return NTASI_SMC_SESSION_ERR_PROTOCOL;
    case NTASI_RTKIT_EP_CRASHLOG:
    case NTASI_RTKIT_EP_SYSLOG:
    case NTASI_RTKIT_EP_IOREPORT:
        if (type == BUFFER_REQUEST)
            return handle_buffer_request(session, &message);
        if (message.endpoint == NTASI_RTKIT_EP_SYSLOG && type == SYSLOG_INIT)
            return NTASI_SMC_SESSION_OK;
        if (message.endpoint == NTASI_RTKIT_EP_SYSLOG && type == SYSLOG_LOG)
            return send_message(session, (uint8_t)message.endpoint,
                               message.payload);
        if (message.endpoint == NTASI_RTKIT_EP_IOREPORT &&
            (type == IOREPORT_ACK_A || type == IOREPORT_ACK_B))
            return send_message(session, (uint8_t)message.endpoint,
                               message.payload);
        return NTASI_SMC_SESSION_ERR_PROTOCOL;
    case NTASI_RTKIT_EP_DEBUG:
        return NTASI_SMC_SESSION_OK;
    case NTASI_RTKIT_EP_OSLOG:
        if (((message.payload & OSLOG_TYPE_MASK) >> OSLOG_TYPE_SHIFT) ==
            OSLOG_BUFFER_REQUEST)
            return handle_buffer_request(session, &message);
        /* OSLog chatter after the buffer grant carries no contract we
         * depend on; tolerate it (m1n1 ignores non-GETBUF oslog traffic). */
        return NTASI_SMC_SESSION_OK;
    case TRACEKIT_ENDPOINT:
        return NTASI_SMC_SESSION_OK;
    default:
        return NTASI_SMC_SESSION_ERR_PROTOCOL;
    }
}

int ntasi_smc_session_init(struct ntasi_smc_session *session,
                           struct ntasi_asc_transport *asc,
                           const struct ntasi_smc_shmem_ops *shmem_ops,
                           void *opaque,
                           uint32_t poll_limit,
                           uint64_t sram_base,
                           uint64_t sram_size)
{
    if (session == NULL || asc == NULL || shmem_ops == NULL ||
        shmem_ops->read == NULL || shmem_ops->write == NULL ||
        poll_limit == 0 || sram_base == 0 ||
        sram_size < NTASI_SMC_SHMEM_SIZE ||
        sram_base + sram_size < sram_base)
        return NTASI_SMC_SESSION_ERR_ARGUMENT;

    memset(session, 0, sizeof(*session));
    session->asc = asc;
    session->shmem_ops = *shmem_ops;
    session->opaque = opaque;
    session->poll_limit = poll_limit;
    session->sram_base = sram_base;
    session->sram_size = sram_size;
    return NTASI_SMC_SESSION_OK;
}

static int start_endpoint(struct ntasi_smc_session *session, uint8_t endpoint)
{
    uint64_t payload = with_type(MGMT_START_ENDPOINT) |
                       MGMT_START_ENDPOINT_FLAG |
                       (uint64_t)endpoint << MGMT_START_ENDPOINT_SHIFT;

    return send_message(session, NTASI_RTKIT_EP_MGMT, payload);
}

static int wait_for_iop_power(struct ntasi_smc_session *session,
                              uint32_t target)
{
    uint32_t attempt;

    for (attempt = 0; attempt < session->poll_limit; ++attempt) {
        int status;

        if (session->iop_power == target)
            return NTASI_SMC_SESSION_OK;
        status = ntasi_smc_session_service(session);
        if (status < 0)
            return status;
    }
    return NTASI_SMC_SESSION_ERR_TIMEOUT;
}

int ntasi_smc_session_boot(struct ntasi_smc_session *session)
{
    struct ntasi_asc_message message;
    uint16_t min_version;
    uint16_t max_version;
    uint16_t wanted_version;
    uint32_t epmap_count;
    bool done = false;
    int status;

    if (session == NULL || session->asc == NULL)
        return NTASI_SMC_SESSION_ERR_ARGUMENT;

    session->booted = false;
    session->crashed = false;
    session->iop_power = 0;
    session->ap_power = 0;
    session->system_endpoints = 0;
    session->smc_endpoint_present = false;
    session->crashlog_granted = false;
    session->shmem_valid = false;
    session->shmem_address = 0;
    session->msgid = 0;
    memset(session->outstanding, 0, sizeof(session->outstanding));

    /* Idempotent for the already-running SMC: a read-modify-write that only
     * sets the START bit (AppleAscCore preserves the other bits). */
    ntasi_asc_cpu_start(session->asc);

    /* "can be sent unconditionally to wake up a possibly sleeping IOP"
     * (m1n1 rtkit.c:678-680). */
    status = send_message(session, NTASI_RTKIT_EP_MGMT,
                          with_type(MGMT_IOP_POWER_STATE) | RTKIT_POWER_INIT);
    if (status != 0)
        return status;
    status = receive_bounded(session, &message);
    if (status != 0)
        return status;
    if (message.endpoint != NTASI_RTKIT_EP_MGMT ||
        ntasi_rtkit_mgmt_type(message.payload) != NTASI_RTKIT_MGMT_HELLO)
        return NTASI_SMC_SESSION_ERR_PROTOCOL;
    ntasi_rtkit_hello_parse(message.payload, &min_version, &max_version);
    if (!ntasi_rtkit_hello_negotiate(min_version, max_version,
                                     &wanted_version))
        return NTASI_SMC_SESSION_ERR_VERSION;
    status = send_message(session, NTASI_RTKIT_EP_MGMT,
                          ntasi_rtkit_hello_ack(wanted_version));
    if (status != 0)
        return status;

    for (epmap_count = 0; epmap_count < session->poll_limit && !done;
         ++epmap_count) {
        uint8_t base;
        uint32_t bitmap;
        unsigned int bit;
        uint64_t reply;

        status = receive_bounded(session, &message);
        if (status != 0)
            return status;
        if (message.endpoint != NTASI_RTKIT_EP_MGMT ||
            ntasi_rtkit_mgmt_type(message.payload) != NTASI_RTKIT_MGMT_EPMAP)
            return NTASI_SMC_SESSION_ERR_PROTOCOL;
        ntasi_rtkit_epmap_parse(message.payload, &base, &bitmap, &done);
        for (bit = 0; bit < 32; ++bit) {
            uint8_t endpoint;

            if ((bitmap & (UINT32_C(1) << bit)) == 0)
                continue;
            endpoint = ntasi_rtkit_epmap_endpoint(base, bit);
            if (endpoint < NTASI_SMC_SYSTEM_ENDPOINT_LIMIT)
                session->system_endpoints |= UINT32_C(1) << endpoint;
            else if (endpoint == NTASI_SMC_ENDPOINT)
                session->smc_endpoint_present = true;
        }
        reply = with_type(NTASI_RTKIT_MGMT_EPMAP) |
                (uint64_t)base << NTASI_RTKIT_EPMAP_BASE_SHIFT;
        reply |= done ? NTASI_RTKIT_EPMAP_DONE : UINT64_C(1);
        status = send_message(session, NTASI_RTKIT_EP_MGMT, reply);
        if (status != 0)
            return status;
    }
    if (!done)
        return NTASI_SMC_SESSION_ERR_TIMEOUT;

    /* Fail closed if the coprocessor did not advertise the one endpoint
     * this whole session exists for. */
    if (!session->smc_endpoint_present)
        return NTASI_SMC_SESSION_ERR_PROTOCOL;

    {
        static const uint8_t endpoints[] = {
            NTASI_RTKIT_EP_DEBUG,
            NTASI_RTKIT_EP_CRASHLOG,
            NTASI_RTKIT_EP_SYSLOG,
            NTASI_RTKIT_EP_IOREPORT,
            NTASI_RTKIT_EP_OSLOG,
            TRACEKIT_ENDPOINT,
        };
        size_t index;

        for (index = 0; index < sizeof(endpoints); ++index) {
            uint8_t endpoint = endpoints[index];

            if ((session->system_endpoints & (UINT32_C(1) << endpoint)) == 0)
                continue;
            status = start_endpoint(session, endpoint);
            if (status != 0)
                return status;
        }
    }

    status = wait_for_iop_power(session, RTKIT_POWER_ON);
    if (status != 0)
        return status;
    status = send_message(session, NTASI_RTKIT_EP_MGMT,
                          with_type(MGMT_AP_POWER_STATE) | RTKIT_POWER_ON);
    if (status != 0)
        return status;

    /* rtkit_start_ep(smc, 0x20) (smc.c:146-149). */
    status = start_endpoint(session, NTASI_SMC_ENDPOINT);
    if (status != 0)
        return status;

    /* smc_init() tail (smc.c:151-160): send INITIALIZE with the first id
     * from the free-running counter, then service until the shared-memory
     * address arrives. */
    status = send_message(
        session, NTASI_SMC_ENDPOINT,
        ntasi_smc_build_initialize(ntasi_smc_next_id(&session->msgid)));
    if (status != 0)
        return status;
    {
        uint32_t attempt;

        for (attempt = 0; attempt < session->poll_limit; ++attempt) {
            if (session->shmem_valid)
                break;
            status = ntasi_smc_session_service(session);
            if (status < 0)
                return status;
        }
        if (!session->shmem_valid)
            return NTASI_SMC_SESSION_ERR_TIMEOUT;
    }

    session->booted = true;
    return NTASI_SMC_SESSION_OK;
}

/*
 * smc_cmd (smc.c:93-113): allocate the next 4-bit id, mark it outstanding,
 * OR the id into the message, send it on endpoint 0x20, and service the
 * mailbox until the completion for that id arrives. Bounded, like Linux
 * (macsmc.c:86-89), instead of m1n1's unbounded spin.
 */
static int smc_command(struct ntasi_smc_session *session, uint64_t message,
                       uint64_t *result)
{
    uint8_t id;
    uint32_t attempt;
    int status;

    if (session == NULL)
        return NTASI_SMC_SESSION_ERR_ARGUMENT;
    if (session->crashed)
        return NTASI_SMC_SESSION_ERR_CRASHED;
    if (!session->booted || !session->shmem_valid)
        return NTASI_SMC_SESSION_ERR_NOT_BOOTED;

    id = ntasi_smc_next_id(&session->msgid);
    if (session->outstanding[id])
        return NTASI_SMC_SESSION_ERR_PROTOCOL;
    session->outstanding[id] = true;

    status = send_message(session, NTASI_SMC_ENDPOINT,
                          ntasi_smc_msg_set_id(message, id));
    if (status != 0) {
        session->outstanding[id] = false;
        return status;
    }

    for (attempt = 0; attempt < session->poll_limit; ++attempt) {
        if (!session->outstanding[id])
            break;
        status = ntasi_smc_session_service(session);
        if (status < 0) {
            session->outstanding[id] = false;
            return status;
        }
    }
    if (session->outstanding[id]) {
        session->outstanding[id] = false;
        return NTASI_SMC_SESSION_ERR_TIMEOUT;
    }

    *result = session->completion[id];
    session->last_result_code = ntasi_smc_result_code(*result);
    if (session->last_result_code != 0)
        return NTASI_SMC_SESSION_ERR_COMMAND;
    return NTASI_SMC_SESSION_OK;
}

int ntasi_smc_session_write_u32(struct ntasi_smc_session *session,
                                uint32_t key, uint32_t value)
{
    uint8_t bytes[4];
    uint64_t result;

    if (session == NULL)
        return NTASI_SMC_SESSION_ERR_ARGUMENT;
    if (session->crashed)
        return NTASI_SMC_SESSION_ERR_CRASHED;
    if (!session->booted || !session->shmem_valid)
        return NTASI_SMC_SESSION_ERR_NOT_BOOTED;

    /* smc_write_u32 (smc.c:173-181): the value goes through shared memory
     * at offset 0, little-endian, and the message carries size 4. */
    bytes[0] = (uint8_t)(value & 0xFFu);
    bytes[1] = (uint8_t)((value >> 8) & 0xFFu);
    bytes[2] = (uint8_t)((value >> 16) & 0xFFu);
    bytes[3] = (uint8_t)((value >> 24) & 0xFFu);
    session->shmem_ops.write(session->opaque, session->shmem_address, 0,
                             bytes, sizeof(bytes));

    return smc_command(session,
                       ntasi_smc_build_write_key(key, sizeof(bytes)),
                       &result);
}

int ntasi_smc_session_write_u64(struct ntasi_smc_session *session,
                                uint32_t key, uint64_t value)
{
    uint8_t bytes[8];
    uint64_t result;

    if (session == NULL)
        return NTASI_SMC_SESSION_ERR_ARGUMENT;
    if (session->crashed)
        return NTASI_SMC_SESSION_ERR_CRASHED;
    if (!session->booted || !session->shmem_valid)
        return NTASI_SMC_SESSION_ERR_NOT_BOOTED;

    for (unsigned i = 0u; i < 8u; ++i)
        bytes[i] = (uint8_t)((value >> (8u * i)) & 0xFFu);
    session->shmem_ops.write(session->opaque, session->shmem_address, 0,
                             bytes, sizeof(bytes));

    return smc_command(session,
                       ntasi_smc_build_write_key(key, sizeof(bytes)),
                       &result);
}

int ntasi_smc_session_rw_u32(struct ntasi_smc_session *session,
                             uint32_t key, uint32_t wvalue, uint32_t *out)
{
    uint8_t bytes[4];
    uint64_t result;
    int status;

    if (session == NULL || out == NULL)
        return NTASI_SMC_SESSION_ERR_ARGUMENT;
    if (session->crashed)
        return NTASI_SMC_SESSION_ERR_CRASHED;
    if (!session->booted || !session->shmem_valid)
        return NTASI_SMC_SESSION_ERR_NOT_BOOTED;

    bytes[0] = (uint8_t)(wvalue & 0xFFu);
    bytes[1] = (uint8_t)((wvalue >> 8) & 0xFFu);
    bytes[2] = (uint8_t)((wvalue >> 16) & 0xFFu);
    bytes[3] = (uint8_t)((wvalue >> 24) & 0xFFu);
    session->shmem_ops.write(session->opaque, session->shmem_address, 0,
                             bytes, sizeof(bytes));

    status = smc_command(session,
                         ntasi_smc_build_rw_key(key, sizeof(bytes), sizeof(bytes)),
                         &result);
    if (status != 0)
        return status;
    if (ntasi_smc_result_size(result) != sizeof(bytes))
        return NTASI_SMC_SESSION_ERR_PROTOCOL;
    *out = ntasi_smc_result_value(result);
    return NTASI_SMC_SESSION_OK;
}

int ntasi_smc_session_write_small(struct ntasi_smc_session *session,
                                  uint32_t key, const uint8_t *data,
                                  uint8_t size)
{
    uint64_t result;

    if (session == NULL || data == NULL || size == 0 || size > 4)
        return NTASI_SMC_SESSION_ERR_ARGUMENT;
    if (session->crashed)
        return NTASI_SMC_SESSION_ERR_CRASHED;
    if (!session->booted || !session->shmem_valid)
        return NTASI_SMC_SESSION_ERR_NOT_BOOTED;

    /* Same shape as write_u32: payload through shared memory at offset 0,
     * message carries the exact size. */
    session->shmem_ops.write(session->opaque, session->shmem_address, 0,
                             data, size);

    return smc_command(session, ntasi_smc_build_write_key(key, size),
                       &result);
}

int ntasi_smc_session_read(struct ntasi_smc_session *session,
                           uint32_t key, uint8_t size, uint8_t *out)
{
    unsigned int transfer_size = size;
    uint64_t result;
    int status;

    if (session == NULL || out == NULL || transfer_size == 0u ||
        transfer_size > NTASI_SMC_MAX_XFER)
        return NTASI_SMC_SESSION_ERR_ARGUMENT;

    status = smc_command(session, ntasi_smc_build_read_key(key, size),
                         &result);
    if (status != 0)
        return status;

    if (size <= 4) {
        /* macsmc.c:164-165: small values ride inline in the result VALUE
         * field, little-endian. */
        uint32_t value = ntasi_smc_result_value(result);
        uint8_t index;

        for (index = 0; index < size; ++index)
            out[index] = (uint8_t)((value >> (8u * index)) & 0xFFu);
        return NTASI_SMC_SESSION_OK;
    }

    /* macsmc.c:166-167: larger values are copied from shared memory. */
    if (!sram_window_contains(session, session->shmem_address, size))
        return NTASI_SMC_SESSION_ERR_BUFFER;
    session->shmem_ops.read(session->opaque, session->shmem_address, 0, out,
                            size);
    return NTASI_SMC_SESSION_OK;
}

int ntasi_smc_session_read_u32(struct ntasi_smc_session *session,
                               uint32_t key, uint32_t *out)
{
    uint8_t bytes[4];
    int status;

    if (out == NULL)
        return NTASI_SMC_SESSION_ERR_ARGUMENT;
    status = ntasi_smc_session_read(session, key, sizeof(bytes), bytes);
    if (status != 0)
        return status;
    *out = (uint32_t)bytes[0] | ((uint32_t)bytes[1] << 8) |
           ((uint32_t)bytes[2] << 16) | ((uint32_t)bytes[3] << 24);
    return NTASI_SMC_SESSION_OK;
}

int ntasi_smc_session_get_key_by_index(struct ntasi_smc_session *session,
                                       uint32_t index, uint32_t *key_out)
{
    uint64_t result;
    int status;

    if (key_out == NULL)
        return NTASI_SMC_SESSION_ERR_ARGUMENT;
    status = smc_command(session, ntasi_smc_build_get_key_by_index(index),
                         &result);
    if (status != 0)
        return status;
    *key_out = ntasi_smc_key_by_index_result_key(result);
    return NTASI_SMC_SESSION_OK;
}

int ntasi_smc_session_get_key_info(struct ntasi_smc_session *session,
                                   uint32_t key,
                                   struct ntasi_smc_key_info *info)
{
    uint8_t raw[6];
    uint64_t result;
    int status;

    if (info == NULL)
        return NTASI_SMC_SESSION_ERR_ARGUMENT;
    status = smc_command(session, ntasi_smc_build_get_key_info(key),
                         &result);
    if (status != 0)
        return status;
    if (!sram_window_contains(session, session->shmem_address, sizeof(raw)))
        return NTASI_SMC_SESSION_ERR_BUFFER;
    session->shmem_ops.read(session->opaque, session->shmem_address, 0, raw,
                            sizeof(raw));
    ntasi_smc_key_info_parse(raw, info);
    return NTASI_SMC_SESSION_OK;
}
