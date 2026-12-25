/* SPDX-License-Identifier: MIT */
#include "AppleRtkitRuntimeCore.h"

#include <limits.h>
#include <string.h>

#define MGMT_POWER_STATE_MASK UINT64_C(0xffff)
#define MGMT_IOP_POWER_STATE 6u
#define MGMT_IOP_POWER_STATE_ACK 7u
#define MGMT_START_ENDPOINT 5u
#define MGMT_START_ENDPOINT_FLAG (UINT64_C(1) << 1)
#define MGMT_START_ENDPOINT_SHIFT 32u
#define MGMT_AP_POWER_STATE 0x0bu

#define BUFFER_REQUEST 1u
#define BUFFER_REQUEST_SIZE_SHIFT 44u
#define BUFFER_REQUEST_SIZE_MASK (UINT64_C(0xff) << BUFFER_REQUEST_SIZE_SHIFT)
#define BUFFER_REQUEST_IOVA_MASK ((UINT64_C(1) << 44) - 1u)

#define SYSLOG_INIT 8u
#define SYSLOG_LOG 5u
#define IOREPORT_ACK_A 8u
#define IOREPORT_ACK_B 0x0cu

#define OSLOG_ENDPOINT 8u
#define TRACEKIT_ENDPOINT 0x0au
#define OSLOG_TYPE_SHIFT 56u
#define OSLOG_TYPE_MASK (UINT64_C(0xff) << OSLOG_TYPE_SHIFT)
#define OSLOG_BUFFER_REQUEST 1u
#define OSLOG_LOG 2u
#define OSLOG_SIZE_SHIFT 36u
#define OSLOG_SIZE_MASK (UINT64_C(0xfffff) << OSLOG_SIZE_SHIFT)
#define OSLOG_IOVA_MASK ((UINT64_C(1) << 36) - 1u)

/* CoreAnalytics (EP 7) wire format from Linux drivers/soc/apple/rtkit.c. */
#define CA_TYPE_SHIFT 54u
#define CA_TYPE_MASK (UINT64_C(0x3) << CA_TYPE_SHIFT)
#define CA_UNIT_1M (UINT64_C(1) << 53)
#define CA_UNIT_4K (UINT64_C(1) << 52)
#define CA_COUNT_SHIFT 44u
#define CA_COUNT_MASK (UINT64_C(0xff) << CA_COUNT_SHIFT)
#define CA_IOVA_MASK ((UINT64_C(1) << 44) - 1u)
#define CA_EVENT_ID_MASK (UINT64_C(0xffff) << 32)
#define CA_BUFFER_REQUEST 0u
#define CA_BUFFER_REPLY 1u
#define CA_EVENT 2u
#define CA_EVENT_ACK 3u

static uint64_t with_type(uint8_t type)
{
    return ntasi_rtkit_with_mgmt_type(0, type);
}

static int send_message(struct ntasi_rtkit_runtime *runtime,
                        uint8_t endpoint, uint64_t payload)
{
    struct ntasi_asc_message message = {
        .payload = payload,
        .endpoint = endpoint,
    };

    if (ntasi_asc_send(runtime->asc, &message) != NTASI_ASC_OK)
        return NTASI_RTKIT_RUNTIME_ERR_TRANSPORT;
    runtime->last_tx_payload = payload;
    runtime->last_tx_endpoint = endpoint;
    runtime->messages_sent++;
    return NTASI_RTKIT_RUNTIME_OK;
}

/*
 * Single point at which an inbound mailbox message is taken.  Both the bounded
 * boot waits and ntasi_rtkit_runtime_service() go through it so the "last
 * message the coprocessor sent" is recorded exactly once and can never drift
 * between the two paths.
 */
static int receive_once(struct ntasi_rtkit_runtime *runtime,
                        struct ntasi_asc_message *message)
{
    int status = ntasi_asc_receive(runtime->asc, message);

    if (status == NTASI_ASC_OK) {
        runtime->last_rx_payload = message->payload;
        runtime->last_rx_endpoint = message->endpoint;
        runtime->messages_received++;
    } else if (status == NTASI_ASC_NO_MESSAGE && runtime->ops.poll_idle != NULL) {
        runtime->ops.poll_idle(runtime->opaque);
    }
    return status;
}

struct ntasi_rtkit_wait_deadline {
    uint64_t (*now_us)(void *opaque);
    void *opaque;
    uint64_t deadline_us;
};

static bool wait_deadline_expired(const struct ntasi_rtkit_wait_deadline *dl)
{
    return dl != NULL && dl->deadline_us != 0 && dl->now_us != NULL &&
           dl->now_us(dl->opaque) >= dl->deadline_us;
}

static int receive_bounded(struct ntasi_rtkit_runtime *runtime,
                           struct ntasi_asc_message *message,
                           const struct ntasi_rtkit_wait_deadline *dl)
{
    uint32_t attempt;

    runtime->poll_attempts = 0;
    for (attempt = 0; attempt < runtime->poll_limit; ++attempt) {
        int status;

        if (attempt > 0u && wait_deadline_expired(dl))
            return NTASI_RTKIT_RUNTIME_ERR_TIMEOUT;
        runtime->poll_attempts = attempt + 1u;
        status = receive_once(runtime, message);
        if (status == NTASI_ASC_OK)
            return NTASI_RTKIT_RUNTIME_OK;
        if (status != NTASI_ASC_NO_MESSAGE)
            return NTASI_RTKIT_RUNTIME_ERR_TRANSPORT;
    }
    return NTASI_RTKIT_RUNTIME_ERR_TIMEOUT;
}

static struct ntasi_rtkit_shared_buffer *buffer_for_endpoint(
    struct ntasi_rtkit_runtime *runtime, uint8_t endpoint)
{
    switch (endpoint) {
    case NTASI_RTKIT_EP_CRASHLOG:
        return &runtime->crashlog;
    case NTASI_RTKIT_EP_SYSLOG:
        return &runtime->syslog;
    case NTASI_RTKIT_EP_IOREPORT:
        return &runtime->ioreport;
    case OSLOG_ENDPOINT:
        return &runtime->oslog;
    default:
        return NULL;
    }
}

static int handle_buffer_request(struct ntasi_rtkit_runtime *runtime,
                                 const struct ntasi_asc_message *message)
{
    struct ntasi_rtkit_shared_buffer *buffer;
    uint64_t requested_address;
    uint64_t pages;
    uint64_t reply;
    size_t size;
    int status;

    buffer = buffer_for_endpoint(runtime, (uint8_t)message->endpoint);
    if (buffer == NULL || runtime->ops.allocate_shared == NULL)
        return NTASI_RTKIT_RUNTIME_ERR_BUFFER;
    if (message->endpoint == OSLOG_ENDPOINT) {
        uint64_t raw_size = (message->payload & OSLOG_SIZE_MASK) >>
                            OSLOG_SIZE_SHIFT;

        requested_address = (message->payload & OSLOG_IOVA_MASK) << 12;
        if (raw_size != 0 && raw_size <= SIZE_MAX && requested_address != 0 &&
            (runtime->compat_flags & NTASI_RTKIT_COMPAT_LINUX_BUFFERS)) {
            /* Firmware-placed OSLog buffer: recorded, not answered. */
            runtime->inherited_buffers |= UINT32_C(1) << OSLOG_ENDPOINT;
            buffer->device_address = requested_address;
            buffer->size = (size_t)raw_size;
            return NTASI_RTKIT_RUNTIME_OK;
        }
        if (raw_size == 0 || raw_size > SIZE_MAX || requested_address != 0)
            return NTASI_RTKIT_RUNTIME_ERR_BUFFER;
        size = (size_t)raw_size;
        pages = (raw_size + ((UINT64_C(1) << 12) - 1u)) >> 12;
    } else {
        pages = (message->payload & BUFFER_REQUEST_SIZE_MASK) >>
                BUFFER_REQUEST_SIZE_SHIFT;
        requested_address = message->payload & BUFFER_REQUEST_IOVA_MASK;
        if (pages == 0 || pages > SIZE_MAX >> 12)
            return NTASI_RTKIT_RUNTIME_ERR_BUFFER;
        size = (size_t)pages << 12;
        if (requested_address != 0 &&
            (runtime->compat_flags & NTASI_RTKIT_COMPAT_LINUX_BUFFERS)) {
            /*
             * Linux's DCP rtkit_ops (no APPLE_RTKIT_COPROC_PLACES_BUFFERS)
             * record a firmware-placed buffer and send NO reply
             * (rtkit.c:444-468). A crashlog request after its buffer is
             * already known is a crash, exactly as below.
             */
            if (message->endpoint == NTASI_RTKIT_EP_CRASHLOG &&
                (runtime->inherited_buffers &
                 (UINT32_C(1) << NTASI_RTKIT_EP_CRASHLOG)) != 0) {
                runtime->crashed = true;
                if (runtime->ops.crashed != NULL)
                    runtime->ops.crashed(runtime->opaque, buffer);
                return NTASI_RTKIT_RUNTIME_ERR_CRASHED;
            }
            runtime->inherited_buffers |=
                UINT32_C(1) << (message->endpoint & 31u);
            buffer->device_address = requested_address;
            buffer->size = size;
            return NTASI_RTKIT_RUNTIME_OK;
        }
        if (requested_address != 0) {
            /*
             * THE COPROCESSOR ALREADY HAS THIS BUFFER.
             *
             * A buffer request that names an IOVA is not a malformed request,
             * it is the firmware saying "I already own this region" -- which is
             * exactly what an inherited, still-running coprocessor says when a
             * new owner re-initialises the mailbox under it. Measured on J414s
             * 2026-08-03: EP_CRASHLOG payload 0x00104103d9870000, i.e. 4 pages
             * at IOVA 0x103d9870000 -- inside the guest DRAM span Mu was
             * using -- held over from Mu's session.
             *
             * Rejecting it with ERR_BUFFER was fatal in practice and not what
             * either reference does: Linux's apple_rtkit_common_rx_get_buffer()
             * takes a supplied address and uses that region rather than
             * allocating, and m1n1 behaves the same way. Worse, this driver's
             * NvmeService() turns any negative service status except CRASHED
             * into adapter->Fatal, so one logging-endpoint negotiation could
             * kill an otherwise healthy NVMe bring-up.
             *
             * The region is recorded and acknowledged, never allocated and
             * never dereferenced -- nothing here reads crash logs, and memory
             * a previous owner reserved must not be written by this driver.
             */
            runtime->inherited_buffers |=
                UINT32_C(1) << (message->endpoint & 31u);
            buffer->device_address = requested_address;
            buffer->size = size;
            return send_message(runtime, (uint8_t)message->endpoint,
                                with_type(BUFFER_REQUEST) |
                                    (pages << BUFFER_REQUEST_SIZE_SHIFT) |
                                    (requested_address &
                                     BUFFER_REQUEST_IOVA_MASK));
        }
    }

    if (buffer->cpu_address == NULL) {
        status = runtime->ops.allocate_shared(runtime->opaque,
                                               (uint8_t)message->endpoint,
                                               size, buffer);
        if (status != 0 || buffer->cpu_address == NULL ||
            buffer->size < size || buffer->device_address == 0)
            return NTASI_RTKIT_RUNTIME_ERR_BUFFER;
    } else if (message->endpoint != NTASI_RTKIT_EP_CRASHLOG &&
               (runtime->compat_flags & NTASI_RTKIT_COMPAT_LINUX_BUFFERS) &&
               buffer->size < size) {
        /* Changed geometry: Linux refuses with -EBUSY and sends nothing
         * (rtkit.c:404-421); answering with the smaller buffer would let
         * the firmware overrun it. */
        return NTASI_RTKIT_RUNTIME_OK;
    } else if (message->endpoint == NTASI_RTKIT_EP_CRASHLOG) {
        runtime->crashed = true;
        if (runtime->ops.crashed != NULL)
            runtime->ops.crashed(runtime->opaque, buffer);
        return NTASI_RTKIT_RUNTIME_ERR_CRASHED;
    }

    if (message->endpoint == OSLOG_ENDPOINT) {
        if ((buffer->device_address & ((UINT64_C(1) << 12) - 1u)) != 0 ||
            (buffer->device_address >> 12) > OSLOG_IOVA_MASK)
            return NTASI_RTKIT_RUNTIME_ERR_BUFFER;
        reply = ((uint64_t)OSLOG_BUFFER_REQUEST << OSLOG_TYPE_SHIFT) |
                ((uint64_t)size << OSLOG_SIZE_SHIFT) |
                (buffer->device_address >> 12);
    } else {
        reply = with_type(BUFFER_REQUEST) |
                (pages << BUFFER_REQUEST_SIZE_SHIFT) |
                (buffer->device_address & BUFFER_REQUEST_IOVA_MASK);
    }
    return send_message(runtime, (uint8_t)message->endpoint, reply);
}

int ntasi_rtkit_runtime_service(struct ntasi_rtkit_runtime *runtime,
                                struct ntasi_asc_message *application_message)
{
    struct ntasi_asc_message message;
    uint8_t type;
    int status;

    if (runtime == NULL || runtime->asc == NULL)
        return NTASI_RTKIT_RUNTIME_ERR_ARGUMENT;
    if (runtime->crashed)
        return NTASI_RTKIT_RUNTIME_ERR_CRASHED;

    status = receive_once(runtime, &message);
    if (status == NTASI_ASC_NO_MESSAGE)
        return NTASI_RTKIT_RUNTIME_NO_MESSAGE;
    if (status != NTASI_ASC_OK)
        return NTASI_RTKIT_RUNTIME_ERR_TRANSPORT;
    if (!ntasi_rtkit_ep_valid(message.endpoint))
        return NTASI_RTKIT_RUNTIME_ERR_PROTOCOL;
    if (message.endpoint >= NTASI_RTKIT_SYSTEM_ENDPOINT_LIMIT) {
        if (application_message != NULL)
            *application_message = message;
        return NTASI_RTKIT_RUNTIME_APP_MESSAGE;
    }

    type = ntasi_rtkit_mgmt_type(message.payload);
    switch (message.endpoint) {
    case NTASI_RTKIT_EP_MGMT:
        if (type == NTASI_RTKIT_MGMT_HELLO)
            return NTASI_RTKIT_RUNTIME_OK;
        if (type == MGMT_IOP_POWER_STATE_ACK) {
            runtime->iop_power = (enum ntasi_rtkit_power_state)
                (message.payload & MGMT_POWER_STATE_MASK);
            return NTASI_RTKIT_RUNTIME_OK;
        }
        if (type == MGMT_AP_POWER_STATE) {
            runtime->ap_power = (enum ntasi_rtkit_power_state)
                (message.payload & MGMT_POWER_STATE_MASK);
            return NTASI_RTKIT_RUNTIME_OK;
        }
        /*
         * Anything else on the management endpoint is NOTED, NOT FATAL.
         *
         * Linux's apple_rtkit_management_rx() ends in a default case that only
         * dev_warn()s (drivers/soc/apple/rtkit.c:253-258), and m1n1's
         * rtkit_recv() likewise ignores management types it does not model.
         * Returning ERR_PROTOCOL here made every bounded power wait abort on
         * the first unmodelled message -- i.e. one unknown type could fail a
         * handshake that had already completed.  The counter keeps it visible.
         */
        runtime->unexpected_mgmt_messages++;
        runtime->last_unexpected_mgmt_type = type;
        return NTASI_RTKIT_RUNTIME_OK;
    case NTASI_RTKIT_EP_CRASHLOG:
    case NTASI_RTKIT_EP_SYSLOG:
    case NTASI_RTKIT_EP_IOREPORT:
        if (type == BUFFER_REQUEST)
            return handle_buffer_request(runtime, &message);
        if (message.endpoint == NTASI_RTKIT_EP_SYSLOG && type == SYSLOG_INIT)
            return NTASI_RTKIT_RUNTIME_OK;
        if (message.endpoint == NTASI_RTKIT_EP_SYSLOG && type == SYSLOG_LOG)
            return send_message(runtime, (uint8_t)message.endpoint,
                                message.payload);
        if (message.endpoint == NTASI_RTKIT_EP_IOREPORT &&
            (type == IOREPORT_ACK_A || type == IOREPORT_ACK_B))
            return send_message(runtime, (uint8_t)message.endpoint,
                                message.payload);
        if (runtime->compat_flags & NTASI_RTKIT_COMPAT_TOLERATE_SYSTEM)
            return NTASI_RTKIT_RUNTIME_OK; /* Linux warns only */
        return NTASI_RTKIT_RUNTIME_ERR_PROTOCOL;
    case NTASI_RTKIT_EP_DEBUG:
        return NTASI_RTKIT_RUNTIME_OK;
    case NTASI_RTKIT_EP_COREANALYTICS:
        if ((runtime->compat_flags & NTASI_RTKIT_COMPAT_COREANALYTICS) != 0) {
            uint64_t ca_type = (message.payload & CA_TYPE_MASK) >> CA_TYPE_SHIFT;

            if (ca_type == CA_BUFFER_REQUEST) {
                uint64_t count = (message.payload & CA_COUNT_MASK) >> CA_COUNT_SHIFT;
                uint64_t unit = (message.payload & CA_UNIT_4K) ? UINT64_C(0x1000)
                              : ((message.payload & CA_UNIT_1M) ? UINT64_C(0x100000) : 0);
                uint64_t req_iova = message.payload & CA_IOVA_MASK;

                if (req_iova != 0) {
                    runtime->inherited_buffers |=
                        UINT32_C(1) << NTASI_RTKIT_EP_COREANALYTICS;
                    return NTASI_RTKIT_RUNTIME_OK;
                }
                if (unit == 0 || count == 0 || runtime->ops.allocate_shared == NULL)
                    return NTASI_RTKIT_RUNTIME_ERR_BUFFER;
                if (count > (uint64_t)(SIZE_MAX / (size_t)unit))
                    return NTASI_RTKIT_RUNTIME_ERR_BUFFER;
                {
                    struct ntasi_rtkit_shared_buffer ca_buf = {0};
                    size_t bytes = (size_t)(count * unit);
                    int alloc_status = runtime->ops.allocate_shared(
                        runtime->opaque, NTASI_RTKIT_EP_COREANALYTICS, bytes, &ca_buf);
                    uint64_t reply;

                    if (alloc_status != 0 || ca_buf.cpu_address == NULL ||
                        ca_buf.size < bytes || ca_buf.device_address == 0 ||
                        ca_buf.device_address > CA_IOVA_MASK)
                        return NTASI_RTKIT_RUNTIME_ERR_BUFFER;
                    reply = ((uint64_t)CA_BUFFER_REPLY << CA_TYPE_SHIFT) |
                            (unit == UINT64_C(0x1000) ? CA_UNIT_4K : CA_UNIT_1M) |
                            (count << CA_COUNT_SHIFT) |
                            (ca_buf.device_address & CA_IOVA_MASK);
                    return send_message(runtime, NTASI_RTKIT_EP_COREANALYTICS, reply);
                }
            }
            if (ca_type == CA_EVENT) {
                uint64_t reply = ((uint64_t)CA_EVENT_ACK << CA_TYPE_SHIFT) |
                                 (message.payload & CA_EVENT_ID_MASK);
                return send_message(runtime, NTASI_RTKIT_EP_COREANALYTICS, reply);
            }
            if (runtime->compat_flags & NTASI_RTKIT_COMPAT_TOLERATE_SYSTEM)
                return NTASI_RTKIT_RUNTIME_OK;
        }
        return NTASI_RTKIT_RUNTIME_ERR_PROTOCOL;
    case NTASI_RTKIT_EP_OSLOG: {
        uint8_t oslog_type = (uint8_t)((message.payload & OSLOG_TYPE_MASK) >>
                                       OSLOG_TYPE_SHIFT);
        if (oslog_type == OSLOG_BUFFER_REQUEST)
            return handle_buffer_request(runtime, &message);
        if (oslog_type == OSLOG_LOG &&
            (runtime->compat_flags & NTASI_RTKIT_COMPAT_OSLOG_ECHO) != 0)
            return send_message(runtime, NTASI_RTKIT_EP_OSLOG, message.payload);
        /* t8142: no OSLOG_LOG ack unless OSLOG_ECHO, types 3..5 ignored (rtkit.c:944-950). */
        if (runtime->compat_flags & NTASI_RTKIT_COMPAT_OSLOG_SILENT)
            return NTASI_RTKIT_RUNTIME_OK;
        return NTASI_RTKIT_RUNTIME_ERR_PROTOCOL;
    }
    case TRACEKIT_ENDPOINT:
        return NTASI_RTKIT_RUNTIME_OK;
    default:
        return NTASI_RTKIT_RUNTIME_ERR_PROTOCOL;
    }
}

int ntasi_rtkit_runtime_init(struct ntasi_rtkit_runtime *runtime,
                             struct ntasi_asc_transport *asc,
                             const struct ntasi_rtkit_runtime_ops *ops,
                             void *opaque,
                             uint32_t poll_limit)
{
    if (runtime == NULL || asc == NULL || ops == NULL || poll_limit == 0)
        return NTASI_RTKIT_RUNTIME_ERR_ARGUMENT;
    *runtime = (struct ntasi_rtkit_runtime){
        .asc = asc,
        .ops = *ops,
        .opaque = opaque,
        .poll_limit = poll_limit,
        .iop_power = NTASI_RTKIT_POWER_OFF,
        .ap_power = NTASI_RTKIT_POWER_OFF,
    };
    return NTASI_RTKIT_RUNTIME_OK;
}

static int start_endpoint(struct ntasi_rtkit_runtime *runtime,
                          uint8_t endpoint)
{
    uint64_t payload = with_type(MGMT_START_ENDPOINT) |
                       MGMT_START_ENDPOINT_FLAG |
                       (uint64_t)endpoint << MGMT_START_ENDPOINT_SHIFT;
    int status;

    status = send_message(runtime, NTASI_RTKIT_EP_MGMT, payload);
    if (status == 0) {
        runtime->started_endpoints[endpoint / 32u] |=
            UINT32_C(1) << (endpoint % 32u);
    }
    return status;
}

static bool endpoint_advertised(const struct ntasi_rtkit_runtime *runtime,
                                uint8_t endpoint)
{
    const unsigned int word = endpoint / 32u;
    const unsigned int bit = endpoint % 32u;

    return runtime != NULL && word < NTASI_RTKIT_ENDPOINT_BITMAP_WORDS &&
           (runtime->advertised_endpoints[word] & (UINT32_C(1) << bit)) != 0;
}

static bool power_is_on(enum ntasi_rtkit_power_state state)
{
    /* Asahi's power-state fields carry flags above the state byte. */
    return ((uint32_t)state & 0xffu) == NTASI_RTKIT_POWER_ON;
}

static bool runtime_is_running(const struct ntasi_rtkit_runtime *runtime)
{
    /* apple_rtkit_is_running(): both IOP and AP must be ON and the peer must
     * not have crashed before an application message is emitted. */
    return runtime != NULL && runtime->booted && !runtime->crashed &&
           power_is_on(runtime->iop_power) && power_is_on(runtime->ap_power);
}

int ntasi_rtkit_runtime_start_endpoint(
    struct ntasi_rtkit_runtime *runtime, uint8_t endpoint)
{
    if (runtime == NULL || runtime->asc == NULL || !runtime->booted)
        return NTASI_RTKIT_RUNTIME_ERR_STATE;
    if (!ntasi_rtkit_ep_valid(endpoint) ||
        endpoint < NTASI_RTKIT_SYSTEM_ENDPOINT_LIMIT)
        return NTASI_RTKIT_RUNTIME_ERR_ARGUMENT;
    if (!endpoint_advertised(runtime, endpoint) ||
        !runtime_is_running(runtime))
        return NTASI_RTKIT_RUNTIME_ERR_STATE;
    return start_endpoint(runtime, endpoint);
}

int ntasi_rtkit_runtime_send_application(
    struct ntasi_rtkit_runtime *runtime, uint8_t endpoint, uint64_t payload)
{
    if (runtime == NULL || runtime->asc == NULL)
        return NTASI_RTKIT_RUNTIME_ERR_ARGUMENT;
    if (!runtime->booted)
        return NTASI_RTKIT_RUNTIME_ERR_STATE;
    if (!ntasi_rtkit_ep_valid(endpoint) ||
        endpoint < NTASI_RTKIT_SYSTEM_ENDPOINT_LIMIT)
        return NTASI_RTKIT_RUNTIME_ERR_ARGUMENT;
    if (!endpoint_advertised(runtime, endpoint) ||
        !runtime_is_running(runtime))
        return NTASI_RTKIT_RUNTIME_ERR_STATE;
    return send_message(runtime, endpoint, payload);
}

static int wait_for_iop_power_ex(struct ntasi_rtkit_runtime *runtime,
                                 enum ntasi_rtkit_power_state target,
                                 bool drain_application,
                                 const struct ntasi_rtkit_wait_deadline *dl,
                                 ntasi_rtkit_app_message_fn on_app,
                                 void *app_opaque)
{
    uint32_t attempt;

    runtime->poll_attempts = 0;
    for (attempt = 0; attempt < runtime->poll_limit; ++attempt) {
        struct ntasi_asc_message application_message;
        int status;

        if (runtime->iop_power == target)
            return NTASI_RTKIT_RUNTIME_OK;
        if (attempt > 0u && wait_deadline_expired(dl))
            return NTASI_RTKIT_RUNTIME_ERR_TIMEOUT;
        runtime->poll_attempts = attempt + 1u;
        status = ntasi_rtkit_runtime_service(
            runtime,
            (drain_application || on_app != NULL) ? &application_message : NULL);
        if (status < 0)
            return status;
        if (status == NTASI_RTKIT_RUNTIME_APP_MESSAGE) {
            if (on_app != NULL)
                on_app(app_opaque, &application_message);
            else if (!drain_application)
                return NTASI_RTKIT_RUNTIME_ERR_PROTOCOL;
        }
    }
    return NTASI_RTKIT_RUNTIME_ERR_TIMEOUT;
}

static int wait_for_iop_power(struct ntasi_rtkit_runtime *runtime,
                              enum ntasi_rtkit_power_state target,
                              bool drain_application,
                              const struct ntasi_rtkit_wait_deadline *dl)
{
    return wait_for_iop_power_ex(runtime, target, drain_application, dl,
                                 NULL, NULL);
}

static int wait_for_ap_power_ex(struct ntasi_rtkit_runtime *runtime,
                                enum ntasi_rtkit_power_state target,
                                bool drain_application,
                                const struct ntasi_rtkit_wait_deadline *dl,
                                ntasi_rtkit_app_message_fn on_app,
                                void *app_opaque)
{
    uint32_t attempt;

    runtime->poll_attempts = 0;
    for (attempt = 0; attempt < runtime->poll_limit; ++attempt) {
        struct ntasi_asc_message application_message;
        int status;

        if (runtime->ap_power == target)
            return NTASI_RTKIT_RUNTIME_OK;
        if (attempt > 0u && wait_deadline_expired(dl))
            return NTASI_RTKIT_RUNTIME_ERR_TIMEOUT;
        runtime->poll_attempts = attempt + 1u;
        status = ntasi_rtkit_runtime_service(
            runtime,
            (drain_application || on_app != NULL) ? &application_message : NULL);
        if (status < 0)
            return status;
        if (status == NTASI_RTKIT_RUNTIME_APP_MESSAGE) {
            if (on_app != NULL)
                on_app(app_opaque, &application_message);
            else if (!drain_application)
                return NTASI_RTKIT_RUNTIME_ERR_PROTOCOL;
        }
    }
    return NTASI_RTKIT_RUNTIME_ERR_TIMEOUT;
}

static int wait_for_ap_power(struct ntasi_rtkit_runtime *runtime,
                             enum ntasi_rtkit_power_state target,
                             bool drain_application,
                             const struct ntasi_rtkit_wait_deadline *dl)
{
    return wait_for_ap_power_ex(runtime, target, drain_application, dl,
                                NULL, NULL);
}

static int rtkit_runtime_boot_internal(
    struct ntasi_rtkit_runtime *runtime,
    const struct ntasi_rtkit_wait_deadline *dl)
{
    struct ntasi_asc_message message;
    uint16_t min_version;
    uint16_t max_version;
    uint16_t wanted_version;
    uint32_t epmap_count;
    bool done = false;
    bool hello_seen = false;
    int status;

    if (runtime == NULL || runtime->asc == NULL)
        return NTASI_RTKIT_RUNTIME_ERR_ARGUMENT;
    runtime->booted = false;
    runtime->crashed = false;
    runtime->iop_power = NTASI_RTKIT_POWER_OFF;
    runtime->ap_power = NTASI_RTKIT_POWER_OFF;
    runtime->system_endpoints = 0;
    for (unsigned int word = 0;
         word < NTASI_RTKIT_ENDPOINT_BITMAP_WORDS; word++)
        runtime->advertised_endpoints[word] = 0;
    runtime->optional_endpoints_failed = 0;
    runtime->poll_attempts = 0;
    runtime->epmap_rounds = 0;
    runtime->messages_received = 0;
    runtime->messages_sent = 0;
    runtime->hello_version = 0;
    runtime->last_rx_payload = 0;
    runtime->last_tx_payload = 0;
    runtime->last_rx_endpoint = 0;
    runtime->last_tx_endpoint = 0;
    runtime->ap_power_acked = false;
    runtime->ap_ack_poll_attempts = 0;
    runtime->inherited_buffers = 0;
    runtime->unexpected_mgmt_messages = 0;
    runtime->last_unexpected_mgmt_type = 0;
    runtime->cpu_control_before_start = 0;
    runtime->cpu_control_written = 0;
    runtime->cpu_control_readback = 0;
    runtime->cpu_status_before_start = 0;
    runtime->cpu_status_after_start = 0;
    runtime->cpu_status_first_change = 0;
    runtime->cpu_status_change_polls = 0;
    runtime->cpu_status_transitions = 0;
    runtime->stale_messages_drained = 0;
    runtime->stale_first_endpoint = 0;
    runtime->stale_first_payload = 0;
    for (unsigned int slot = 0; slot < NTASI_RTKIT_CPU_STATUS_TRACE_SLOTS;
         ++slot) {
        runtime->cpu_status_trace[slot] = 0;
        runtime->cpu_status_trace_polls[slot] = 0;
    }

    if (runtime->boot_mode == NTASI_RTKIT_BOOT_MODE_COLD) {
        /*
         * THE apple_rtkit_reinit() MAILBOX TEARDOWN, in the only form a polled
         * transport can take.
         *
         * Linux brackets its cold path with apple_mbox_stop() /
         * apple_mbox_start() (rtkit.c:741,768) precisely so no message queued
         * before the reset can be mistaken for part of the new handshake.  We
         * have no interrupt to mask, so we read I2A dry HERE -- while the core
         * is still held with its run bit clear, so nothing can be racing us --
         * and count what came out.
         *
         * The count is evidence in its own right.  On a genuinely cold core it
         * MUST be zero; a non-zero drain on the cold path means the
         * coprocessor was alive and talking, which is the one observation that
         * would put the "left running by the previous stage" theory back on
         * the table.
         */
        uint32_t drain;

        runtime->boot_step = NTASI_RTKIT_BOOT_STEP_DRAIN;
        for (drain = 0; drain < NTASI_RTKIT_STALE_DRAIN_LIMIT; ++drain) {
            struct ntasi_asc_message stale;

            /*
             * Deliberately NOT receive_once(): messages_received counts the
             * handshake, and a drained leftover is not part of it.
             */
            if (ntasi_asc_receive(runtime->asc, &stale) != NTASI_ASC_OK)
                break;
            if (runtime->stale_messages_drained == 0) {
                runtime->stale_first_payload = stale.payload;
                runtime->stale_first_endpoint = stale.endpoint;
            }
            runtime->stale_messages_drained++;
        }
    }

    runtime->boot_step = NTASI_RTKIT_BOOT_STEP_CPU_START;
    if (runtime->boot_mode == NTASI_RTKIT_BOOT_MODE_WAKE ||
        runtime->boot_mode == NTASI_RTKIT_BOOT_MODE_ALREADY_RELEASED) {
        /*
         * apple_rtkit_wake() NEVER TOUCHES CPU_CONTROL (rtkit.c:920-942), and
         * neither does the caller that selects it (apple.c:1119-1121).  The
         * already-released GPU path has the same ownership rule: its caller
         * started ASC before constructing RTKit.  The register is still
         * SAMPLED so the record says what the live core was doing;
         * cpu_control_written stays 0, which distinguishes "we did not write
         * it" from "we wrote 0".
         */
        runtime->cpu_control_before_start =
            runtime->asc->ops.cpu_read32(runtime->asc->opaque,
                                         NTASI_ASC_CPU_CONTROL);
        runtime->cpu_status_before_start = ntasi_asc_cpu_status(runtime->asc);
        runtime->cpu_control_readback = runtime->cpu_control_before_start;
        runtime->cpu_status_after_start = runtime->cpu_status_before_start;
        runtime->cpu_status_first_change = runtime->cpu_status_after_start;
        runtime->cpu_status_change_polls = 0;
    } else {
        /*
         * THE LAST-INSTANT GATE.  Nothing may go between this and the write
         * below -- not a log line, not a telemetry sample -- because the whole
         * point is that the answer is only valid at this instruction boundary.
         * See the ready_to_release comment in the header for the J414s
         * measurement that put it here.
         */
        if (runtime->ops.ready_to_release != NULL &&
            runtime->ops.ready_to_release(runtime->opaque) != 0)
            return NTASI_RTKIT_RUNTIME_ERR_NOT_READY;
        /*
         * RELEASE THE CORE, AND WATCH IT.
         *
         * Everything here except the two writes is diagnostic, and it exists
         * because a coprocessor that accepts the run bit and never executes has
         * exactly three explanations that a single post-mortem sample cannot
         * tell apart: the write did not stick, the core never started, or the
         * core started and stopped again before anything was sampled.
         */
        runtime->cpu_control_before_start =
            runtime->asc->ops.cpu_read32(runtime->asc->opaque,
                                         NTASI_ASC_CPU_CONTROL);
        runtime->cpu_status_before_start = ntasi_asc_cpu_status(runtime->asc);
        if (runtime->cpu_start_exclusive) {
            runtime->cpu_control_written = NTASI_ASC_CPU_CONTROL_START;
            ntasi_asc_cpu_start_exclusive(runtime->asc);
        } else {
            runtime->cpu_control_written =
                runtime->cpu_control_before_start | NTASI_ASC_CPU_CONTROL_START;
            ntasi_asc_cpu_start(runtime->asc);
        }
        runtime->cpu_control_readback =
            runtime->asc->ops.cpu_read32(runtime->asc->opaque,
                                         NTASI_ASC_CPU_CONTROL);
        runtime->cpu_status_after_start = ntasi_asc_cpu_status(runtime->asc);
        /*
         * The caller's one chance to observe device state at the instant after
         * the release.  Diagnostic only: it cannot fail the boot, and it runs
         * before the watch below so it is not separated from the write by 1 ms
         * of polling.
         */
        if (runtime->ops.after_release != NULL)
            runtime->ops.after_release(runtime->opaque);
        runtime->cpu_status_first_change = runtime->cpu_status_after_start;
        runtime->cpu_status_change_polls = 0;
        {
            /*
             * RUN THE WHOLE BUDGET.  This used to break on the first
             * transition, which on J414s is always the STOPPED bit clearing at
             * the release -- so it returned instantly and never saw the IDLE
             * bit clear later.  first_change/change_polls keep their original
             * meaning (the FIRST transition) for ABI compatibility; the trace
             * records the rest.
             */
            uint32_t watch;
            uint32_t last = runtime->cpu_status_after_start;

            for (watch = 0; watch < NTASI_RTKIT_CPU_STATUS_WATCH_POLLS;
                 ++watch) {
                uint32_t status_word = ntasi_asc_cpu_status(runtime->asc);

                if (status_word != last) {
                    if (runtime->cpu_status_transitions == 0) {
                        runtime->cpu_status_first_change = status_word;
                        runtime->cpu_status_change_polls = watch + 1u;
                    }
                    if (runtime->cpu_status_transitions <
                        NTASI_RTKIT_CPU_STATUS_TRACE_SLOTS) {
                        runtime->cpu_status_trace[
                            runtime->cpu_status_transitions] = status_word;
                        runtime->cpu_status_trace_polls[
                            runtime->cpu_status_transitions] = watch + 1u;
                    }
                    /* Counted even once the slots are full, so a trajectory
                     * richer than four steps is still reported as such. */
                    runtime->cpu_status_transitions++;
                    last = status_word;
                }
                if (runtime->asc->ops.service != NULL)
                    runtime->asc->ops.service(runtime->asc->opaque);
            }
        }
    }
    if (runtime->boot_mode == NTASI_RTKIT_BOOT_MODE_M1N1 ||
        runtime->boot_mode == NTASI_RTKIT_BOOT_MODE_WAKE) {
        /*
         * SEND INIT ONLY ON THE M1N1 AND WAKE SHAPES.  In RTKit the COLD and
         * already-released GPU paths let the COPROCESSOR open the conversation:
         * Linux's cold path (apple.c:1103-1118) releases the core and then
         * calls apple_rtkit_boot(), which transmits nothing until after the
         * endpoint map and IOP power ACK (rtkit.c:817-838).  The GPU path has
         * already released ASC before reaching this function, so it follows
         * the same handshake and must not send INIT before HELLO.  Only
         * apple_rtkit_wake() sends SET_IOP_PWR_STATE(INIT), and only to a core
         * that is already running.
         *
         * m1n1 sends it on both paths (src/rtkit.c:501-509) and boots this
         * silicon, so the historical blend remains available as mode 0.  The
         * explicit modes keep a message the AP puts in the A2I FIFO before
         * HELLO out of protocol on the Linux-shaped paths, and make the GPU's
         * ownership boundary observable in the boot record.
         */
        runtime->boot_step = NTASI_RTKIT_BOOT_STEP_SEND_INIT;
        status = send_message(runtime, NTASI_RTKIT_EP_MGMT,
                              with_type(MGMT_IOP_POWER_STATE) |
                                  NTASI_RTKIT_POWER_INIT);
        if (status != 0)
            return status;
    }
    /*
     * WAIT FOR HELLO, DO NOT DEMAND IT BE FIRST.
     *
     * Measured on J414s 2026-08-03 with 0.23.0.0, telemetry record v14: the
     * cold attempt's very first message was endpoint 1 (EP_CRASHLOG), payload
     * 0x00104103d9870000 -- a crashlog buffer request naming an IOVA the
     * coprocessor already had from the previous owner's session. This code
     * rejected it outright, so `start_status` came back
     * NTASI_RTKIT_RUNTIME_ERR_PROTOCOL (-23) at boot_step WAIT_HELLO and the
     * whole start died on the FIRST message rather than on the absence of the
     * one it wanted.
     *
     * Neither reference behaves that way. Linux's rtkit rx work dispatches on
     * the endpoint (drivers/soc/apple/rtkit.c apple_rtkit_rx) and its
     * management handler only dev_warn()s on types it does not model; m1n1's
     * rtkit_recv() likewise ignores what it does not model. Requiring HELLO to
     * be the literal first message is a constraint this driver invented.
     *
     * So: dispatch non-HELLO traffic through the same bounded service path used
     * after boot, and keep waiting inside a bounded budget. In particular, a
     * pre-HELLO buffer request must be acknowledged: dropping it leaves the
     * firmware and host with different ownership of a shared buffer, which is
     * exactly the kind of split state that can corrupt the later initdata boot.
     * The messages are counted and the last one recorded, so "HELLO never
     * came" and "HELLO came after other traffic" stay distinguishable in the
     * record instead of collapsing into one status. A budget is still enforced
     * -- a coprocessor that talks forever without ever saying HELLO must fail,
     * not hang.
     */
    runtime->boot_step = NTASI_RTKIT_BOOT_STEP_WAIT_HELLO;
    runtime->poll_attempts = 0;
    for (uint32_t attempt = 0; attempt < runtime->poll_limit; ++attempt) {
        uint32_t unexpected_before = runtime->unexpected_mgmt_messages;

        if (attempt > 0u && wait_deadline_expired(dl))
            return NTASI_RTKIT_RUNTIME_ERR_TIMEOUT;
        runtime->poll_attempts = attempt + 1u;
        status = ntasi_rtkit_runtime_service(runtime, &message);
        if (status == NTASI_RTKIT_RUNTIME_NO_MESSAGE)
            continue;
        if (status < 0)
            return status;
        message.payload = runtime->last_rx_payload;
        message.endpoint = runtime->last_rx_endpoint;
        if (message.endpoint == NTASI_RTKIT_EP_MGMT &&
            ntasi_rtkit_mgmt_type(message.payload) == NTASI_RTKIT_MGMT_HELLO) {
            hello_seen = true;
            break;
        }
        /* Unknown management traffic is already counted by service(). */
        if (runtime->unexpected_mgmt_messages == unexpected_before) {
            runtime->unexpected_mgmt_messages++;
            runtime->last_unexpected_mgmt_type =
                (uint32_t)ntasi_rtkit_mgmt_type(message.payload);
        }
        if (runtime->unexpected_mgmt_messages >
            NTASI_RTKIT_PRE_HELLO_MESSAGE_BUDGET)
            return NTASI_RTKIT_RUNTIME_ERR_PROTOCOL;
    }
    if (!hello_seen)
        return NTASI_RTKIT_RUNTIME_ERR_TIMEOUT;
    ntasi_rtkit_hello_parse(message.payload, &min_version, &max_version);
    runtime->hello_version = (uint32_t)min_version |
                             ((uint32_t)max_version << 16);
    if (!ntasi_rtkit_hello_negotiate(min_version, max_version,
                                     &wanted_version))
        return NTASI_RTKIT_RUNTIME_ERR_VERSION;
    runtime->boot_step = NTASI_RTKIT_BOOT_STEP_SEND_HELLO_ACK;
    status = send_message(runtime, NTASI_RTKIT_EP_MGMT,
                          ntasi_rtkit_hello_ack(wanted_version));
    if (status != 0)
        return status;

    for (epmap_count = 0; epmap_count < runtime->poll_limit && !done;
         ++epmap_count) {
        uint8_t base;
        uint32_t bitmap;
        unsigned int bit;
        uint64_t reply;

        runtime->epmap_rounds = epmap_count + 1u;
        runtime->boot_step = NTASI_RTKIT_BOOT_STEP_WAIT_EPMAP;
        status = receive_bounded(runtime, &message, dl);
        if (status != 0)
            return status;
        if (message.endpoint != NTASI_RTKIT_EP_MGMT ||
            ntasi_rtkit_mgmt_type(message.payload) != NTASI_RTKIT_MGMT_EPMAP)
            return NTASI_RTKIT_RUNTIME_ERR_PROTOCOL;
        ntasi_rtkit_epmap_parse(message.payload, &base, &bitmap, &done);
        for (bit = 0; bit < 32; ++bit) {
            uint32_t endpoint_value;
            uint8_t endpoint;

            if ((bitmap & (UINT32_C(1) << bit)) == 0)
                continue;
            endpoint_value = 32u * (uint32_t)base + bit;
            if (!ntasi_rtkit_ep_valid(endpoint_value))
                return NTASI_RTKIT_RUNTIME_ERR_PROTOCOL;
            endpoint = (uint8_t)endpoint_value;
            runtime->advertised_endpoints[endpoint / 32u] |=
                UINT32_C(1) << (endpoint % 32u);
            if (endpoint < NTASI_RTKIT_SYSTEM_ENDPOINT_LIMIT)
                runtime->system_endpoints |= UINT32_C(1) << endpoint;
        }
        reply = with_type(NTASI_RTKIT_MGMT_EPMAP) |
                (uint64_t)base << NTASI_RTKIT_EPMAP_BASE_SHIFT;
        if (runtime->warm_restart) {
            /*
             * WARM RESTART EPMAP REPLY, per Linux drivers/soc/apple/rtkit.c
             * (rtkit.c:434-441) and the hardware-verified 0ffeec0 revision:
             *
             *   if (!done)  reply |= bitmap | BIT_ULL(1);
             *   else        reply |= started_endpoints[base] & bitmap;
             *
             * The ap_power_up path echoes the advertised map with MORE (bit
             * 0) set, so the coprocessor sees it may send the next part.  The
             * final word carries only the endpoints we actually started.
             *
             * Two things the previous revision got wrong:
             *  - On base == 0 it ANDed with started_endpoints[0], which drops
             *    CRASHLOG (bit 1): J813 firmware does not advertise endpoint 1
             *    in EPMAP, so our started mask never has it, while the
             *    reference reply is bitmap | (1 << 1) (0x51d -> 0x51f).
             *  - On base == 1 bit 0 is endpoint 0x20, the first application
             *    endpoint, NOT the MORE flag; failing the boot whenever it
             *    was started broke every warm restart on a client that
             *    started it.  MORE only exists in the reply, in its own bit 0.
             *
             * base is the 32-endpoint word index, not an endpoint number.
             * Layout: bits 59:52 = MGMT_EPMAP, bit 51 = DONE, bits 34:32 =
             *         base, bits 31:0 = (done ? 0 : 1) | mask.
             */
            if (!done) {
                /* MORE stays set in reply bit 0, exactly as the reference. */
                reply |= UINT64_C(1) | (uint64_t)bitmap |
                         (UINT64_C(1) << 1);
            } else {
                uint32_t started_mask = 0;

                if (base < NTASI_RTKIT_ENDPOINT_BITMAP_WORDS)
                    started_mask = runtime->started_endpoints[base] & bitmap;
                /* started_mask goes in bits 31:0, NOT shifted by 32. */
                reply |= (uint64_t)started_mask;
                /* Set DONE bit when done. */
                reply |= NTASI_RTKIT_EPMAP_DONE;
            }
        } else {
            reply |= done ? NTASI_RTKIT_EPMAP_DONE : UINT64_C(1);
        }
        runtime->boot_step = NTASI_RTKIT_BOOT_STEP_REPLY_EPMAP;
        status = send_message(runtime, NTASI_RTKIT_EP_MGMT, reply);
        if (status != 0)
            return status;
    }
    if (!done)
        return NTASI_RTKIT_RUNTIME_ERR_TIMEOUT;
    runtime->boot_step = NTASI_RTKIT_BOOT_STEP_START_ENDPOINTS;

    if (!runtime->warm_restart) {
        /*
         * `required` endpoints abort the boot if they are advertised but
         * refuse to start.  TRACEKIT (0x0a) is deliberately optional: m1n1's
         * rtkit.c, which is hardware-verified to bring ANS up on this exact
         * J414s/T6020 silicon, does not start it at all -- it advertises in
         * the endpoint map, m1n1 logs "unknown system endpoint 0x0a", skips
         * it, and NVMe initialises and reads successfully.  Treating it as
         * required would let an endpoint that is provably unnecessary for
         * storage fail the whole controller start.  It is still attempted, so
         * we keep its telemetry when the firmware does support it.
         */
        static const uint8_t required[] = {
            NTASI_RTKIT_EP_DEBUG,
            NTASI_RTKIT_EP_CRASHLOG,
            NTASI_RTKIT_EP_SYSLOG,
            NTASI_RTKIT_EP_IOREPORT,
            NTASI_RTKIT_EP_OSLOG,
        };
        static const uint8_t ascending[] = {
            NTASI_RTKIT_EP_CRASHLOG,
            NTASI_RTKIT_EP_SYSLOG,
            NTASI_RTKIT_EP_DEBUG,
            NTASI_RTKIT_EP_IOREPORT,
            NTASI_RTKIT_EP_OSLOG,
        };
        static const uint8_t optional[] = {
            TRACEKIT_ENDPOINT,
        };
        const uint8_t *order =
            (runtime->compat_flags & NTASI_RTKIT_COMPAT_ASCENDING_STARTEP)
                ? ascending
                : required;
        size_t index;

        _Static_assert(sizeof(ascending) == sizeof(required),
                       "the same required endpoints in either order");
        for (index = 0; index < sizeof(required); ++index) {
            uint8_t endpoint = order[index];

            if ((runtime->system_endpoints &
                 (UINT32_C(1) << endpoint)) == 0)
                continue;
            status = start_endpoint(runtime, endpoint);
            if (status != 0)
                return status;
        }
        if ((runtime->compat_flags & NTASI_RTKIT_COMPAT_COREANALYTICS) != 0 &&
            (runtime->system_endpoints &
             (UINT32_C(1) << NTASI_RTKIT_EP_COREANALYTICS)) != 0) {
            status = start_endpoint(runtime, NTASI_RTKIT_EP_COREANALYTICS);
            if (status != 0)
                return status;
        }
        for (index = 0; index < sizeof(optional); ++index) {
            uint8_t endpoint = optional[index];

            if ((runtime->system_endpoints &
                 (UINT32_C(1) << endpoint)) == 0)
                continue;
            if (start_endpoint(runtime, endpoint) != 0)
                runtime->optional_endpoints_failed |=
                    UINT32_C(1) << endpoint;
        }
    }

    runtime->boot_step = NTASI_RTKIT_BOOT_STEP_WAIT_IOP_POWER;
    status = wait_for_iop_power(
        runtime, NTASI_RTKIT_POWER_ON, false, dl);
    if (status != 0)
        return status;
    runtime->boot_step = NTASI_RTKIT_BOOT_STEP_SEND_AP_POWER;
    status = send_message(runtime, NTASI_RTKIT_EP_MGMT,
                          with_type(MGMT_AP_POWER_STATE) |
                              NTASI_RTKIT_POWER_ON);
    if (status != 0)
        return status;

    /*
     * WAIT FOR THE AP POWER ACK -- bounded, and deliberately NOT fatal.
     *
     * Linux does wait: apple_rtkit_boot() ends in
     * apple_rtkit_set_ap_power_state(rtk, PWR_STATE_ON)
     * (drivers/soc/apple/rtkit.c:838), which blocks on ap_pwr_ack_completion
     * and then verifies rtk->ap_power_state == state (rtkit.c:785-791).
     * m1n1's plain rtkit_boot() does not (src/rtkit.c:820-826).
     *
     * Not waiting at all was wrong for one concrete reason: it left
     * runtime->ap_power at the POWER_OFF assigned on entry FOREVER, including
     * on a completely successful boot -- so the telemetry field could never
     * distinguish "the AP side is on" from "we never asked". Failing on it
     * would have been wrong too, because m1n1 boots this exact silicon
     * without the wait, so a firmware that answers late must not lose the
     * controller. Hence: measure, record, continue.
     *
     * poll_attempts is left untouched. It belongs to whichever bounded wait
     * FAILED, and this one cannot fail; a boot that timed out at WAIT_HELLO
     * must not have its budget evidence overwritten by a later success.
     */
    if ((runtime->compat_flags & NTASI_RTKIT_COMPAT_SKIP_AP_POWER_WAIT) == 0) {
        uint32_t attempt;

        runtime->boot_step = NTASI_RTKIT_BOOT_STEP_WAIT_AP_POWER;
        for (attempt = 0; attempt < runtime->poll_limit; ++attempt) {
            int service_status;

            if (runtime->ap_power == NTASI_RTKIT_POWER_ON) {
                runtime->ap_power_acked = true;
                break;
            }
            if (attempt > 0u && wait_deadline_expired(dl))
                break;
            runtime->ap_ack_poll_attempts = attempt + 1u;
            service_status = ntasi_rtkit_runtime_service(runtime, NULL);
            /*
             * A transport/protocol failure or a firmware crash during this
             * window is still fatal: those are not "the ACK is late", they
             * are the coprocessor going away or an unowned message being
             * consumed, and continuing would publish a booted runtime over
             * dead/desynchronised hardware. In particular, never discard an
             * application endpoint message here; the passive GPU completion
             * path owns those doorbells after boot and there is no replay
             * queue in this bounded boot handshake.
             */
            if (service_status == NTASI_RTKIT_RUNTIME_APP_MESSAGE)
                return NTASI_RTKIT_RUNTIME_ERR_PROTOCOL;
            if (service_status < 0)
                return service_status;
        }
        if (runtime->ap_power == NTASI_RTKIT_POWER_ON)
            runtime->ap_power_acked = true;
    } else {
        /*
         * Callers opting into SKIP_AP_POWER_WAIT (e.g. PMP firmware that does
         * not echo MGMT_AP_POWER_STATE(ON) synchronously) still consider the
         * AP side powered once the state word has been queued, so subsequent
         * start_endpoint()/send_application() calls see runtime_is_running().
         */
        runtime->ap_power = NTASI_RTKIT_POWER_ON;
    }

    runtime->warm_restart = false;
    runtime->boot_step = NTASI_RTKIT_BOOT_STEP_DONE;
    runtime->booted = true;
    return NTASI_RTKIT_RUNTIME_OK;
}

int ntasi_rtkit_runtime_boot(struct ntasi_rtkit_runtime *runtime)
{
    return rtkit_runtime_boot_internal(runtime, NULL);
}

static int switch_power_state(struct ntasi_rtkit_runtime *runtime,
                              enum ntasi_rtkit_power_state target,
                              bool drain_application)
{
    int status;

    if (runtime == NULL || runtime->asc == NULL || !runtime->booted)
        return NTASI_RTKIT_RUNTIME_ERR_ARGUMENT;
    runtime->boot_step = NTASI_RTKIT_BOOT_STEP_SLEEP;
    status = send_message(runtime, NTASI_RTKIT_EP_MGMT,
                          with_type(MGMT_AP_POWER_STATE) |
                              NTASI_RTKIT_POWER_QUIESCED);
    if (status != 0)
        return status;
    status = wait_for_ap_power(
        runtime, NTASI_RTKIT_POWER_QUIESCED, drain_application, NULL);
    if (status != 0)
        return status;
    status = send_message(runtime, NTASI_RTKIT_EP_MGMT,
                          with_type(MGMT_IOP_POWER_STATE) |
                              target);
    if (status != 0)
        return status;
    status = wait_for_iop_power(runtime, target, drain_application, NULL);
    if (status != 0)
        return status;
    return NTASI_RTKIT_RUNTIME_OK;
}

int ntasi_rtkit_runtime_quiesce(struct ntasi_rtkit_runtime *runtime)
{
    int status = switch_power_state(
        runtime, NTASI_RTKIT_POWER_QUIESCED, false);

    if (status == NTASI_RTKIT_RUNTIME_OK) {
        runtime->booted = false;
        runtime->boot_step = NTASI_RTKIT_BOOT_STEP_IDLE;
    }
    return status;
}

int ntasi_rtkit_runtime_sleep(struct ntasi_rtkit_runtime *runtime)
{
    int status = switch_power_state(
        runtime, NTASI_RTKIT_POWER_SLEEP, false);

    if (status != NTASI_RTKIT_RUNTIME_OK)
        return status;
    ntasi_asc_cpu_stop(runtime->asc);
    runtime->booted = false;
    runtime->boot_step = NTASI_RTKIT_BOOT_STEP_IDLE;
    return NTASI_RTKIT_RUNTIME_OK;
}

int ntasi_rtkit_runtime_sleep_drain_application(
    struct ntasi_rtkit_runtime *runtime)
{
    int status = switch_power_state(
        runtime, NTASI_RTKIT_POWER_SLEEP, true);

    if (status != NTASI_RTKIT_RUNTIME_OK)
        return status;
    ntasi_asc_cpu_stop(runtime->asc);
    runtime->booted = false;
    runtime->boot_step = NTASI_RTKIT_BOOT_STEP_IDLE;
    return NTASI_RTKIT_RUNTIME_OK;
}

int ntasi_rtkit_runtime_idle_with_handler(struct ntasi_rtkit_runtime *runtime,
                                          uint64_t (*now_us)(void *opaque),
                                          void *now_opaque,
                                          uint64_t deadline_us,
                                          ntasi_rtkit_app_message_fn on_app,
                                          void *app_opaque)
{
    struct ntasi_rtkit_wait_deadline dl = {
        .now_us = now_us,
        .opaque = now_opaque,
        .deadline_us = deadline_us,
    };
    const struct ntasi_rtkit_wait_deadline *dlp =
        (now_us != NULL && deadline_us != 0) ? &dl : NULL;
    int status;

    if (runtime == NULL || runtime->asc == NULL || !runtime->booted)
        return NTASI_RTKIT_RUNTIME_ERR_ARGUMENT;
    runtime->boot_step = NTASI_RTKIT_BOOT_STEP_SLEEP;
    status = send_message(runtime, NTASI_RTKIT_EP_MGMT,
                          with_type(MGMT_AP_POWER_STATE) |
                              NTASI_RTKIT_POWER_IDLE);
    if (status != 0)
        return status;
    status = wait_for_ap_power_ex(runtime, NTASI_RTKIT_POWER_IDLE, true, dlp,
                                  on_app, app_opaque);
    if (status != 0)
        return status;
    status = send_message(runtime, NTASI_RTKIT_EP_MGMT,
                          with_type(MGMT_IOP_POWER_STATE) |
                              NTASI_RTKIT_POWER_IDLE);
    if (status != 0)
        return status;
    status = wait_for_iop_power_ex(runtime, NTASI_RTKIT_POWER_IDLE, true, dlp,
                                   on_app, app_opaque);
    if (status != 0)
        return status;
    runtime->booted = false;
    runtime->boot_step = NTASI_RTKIT_BOOT_STEP_IDLE;
    return NTASI_RTKIT_RUNTIME_OK;
}

int ntasi_rtkit_runtime_idle_bounded(struct ntasi_rtkit_runtime *runtime,
                                     uint64_t (*now_us)(void *opaque),
                                     void *now_opaque,
                                     uint64_t deadline_us)
{
    return ntasi_rtkit_runtime_idle_with_handler(runtime, now_us, now_opaque,
                                                 deadline_us, NULL, NULL);
}

int ntasi_rtkit_runtime_ap_power_on_bounded(struct ntasi_rtkit_runtime *runtime,
                                            uint64_t (*now_us)(void *opaque),
                                            void *now_opaque,
                                            uint64_t deadline_us,
                                            ntasi_rtkit_app_message_fn on_app,
                                            void *app_opaque)
{
    struct ntasi_rtkit_wait_deadline dl = {
        .now_us = now_us,
        .opaque = now_opaque,
        .deadline_us = deadline_us,
    };
    const struct ntasi_rtkit_wait_deadline *dlp =
        (now_us != NULL && deadline_us != 0) ? &dl : NULL;
    int status;

    if (runtime == NULL || runtime->asc == NULL || !runtime->booted)
        return NTASI_RTKIT_RUNTIME_ERR_ARGUMENT;
    status = send_message(runtime, NTASI_RTKIT_EP_MGMT,
                          with_type(MGMT_AP_POWER_STATE) |
                              NTASI_RTKIT_POWER_ON);
    if (status != 0)
        return status;
    return wait_for_ap_power_ex(runtime, NTASI_RTKIT_POWER_ON, true, dlp,
                                on_app, app_opaque);
}

int ntasi_rtkit_runtime_idle(struct ntasi_rtkit_runtime *runtime)
{
    return ntasi_rtkit_runtime_idle_bounded(runtime, NULL, NULL, 0);
}

int ntasi_rtkit_runtime_warm_restart_bounded(struct ntasi_rtkit_runtime *runtime,
                                             uint64_t (*now_us)(void *opaque),
                                             void *now_opaque,
                                             uint64_t deadline_us)
{
    struct ntasi_rtkit_wait_deadline dl = {
        .now_us = now_us,
        .opaque = now_opaque,
        .deadline_us = deadline_us,
    };
    const struct ntasi_rtkit_wait_deadline *dlp =
        (now_us != NULL && deadline_us != 0) ? &dl : NULL;
    enum ntasi_rtkit_boot_mode saved_mode;
    int status;

    if (runtime == NULL || runtime->asc == NULL)
        return NTASI_RTKIT_RUNTIME_ERR_ARGUMENT;
    saved_mode = runtime->boot_mode;
    runtime->boot_mode = NTASI_RTKIT_BOOT_MODE_COLD;
    runtime->warm_restart = true;
    status = rtkit_runtime_boot_internal(runtime, dlp);
    runtime->warm_restart = false;
    runtime->boot_mode = saved_mode;
    return status;
}

int ntasi_rtkit_runtime_warm_restart(struct ntasi_rtkit_runtime *runtime)
{
    return ntasi_rtkit_runtime_warm_restart_bounded(runtime, NULL, NULL, 0);
}

void ntasi_rtkit_runtime_release_buffers(struct ntasi_rtkit_runtime *runtime)
{
    struct ntasi_rtkit_shared_buffer *buffers[4];
    const uint8_t endpoints[] = {
        NTASI_RTKIT_EP_CRASHLOG,
        NTASI_RTKIT_EP_SYSLOG,
        NTASI_RTKIT_EP_IOREPORT,
        NTASI_RTKIT_EP_OSLOG,
    };
    size_t index;

    if (runtime == NULL || runtime->ops.release_shared == NULL)
        return;
    buffers[0] = &runtime->crashlog;
    buffers[1] = &runtime->syslog;
    buffers[2] = &runtime->ioreport;
    buffers[3] = &runtime->oslog;
    for (index = 0; index < sizeof(buffers) / sizeof(buffers[0]); ++index) {
        if (buffers[index]->cpu_address == NULL)
            continue;
        runtime->ops.release_shared(runtime->opaque, endpoints[index],
                                    buffers[index]);
        *buffers[index] = (struct ntasi_rtkit_shared_buffer){0};
    }
}
