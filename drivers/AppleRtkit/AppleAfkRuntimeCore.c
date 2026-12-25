/* SPDX-License-Identifier: MIT */
#include "AppleAfkRuntimeCore.h"

#include <string.h>

static uint32_t load_u32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void store_u32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static int send_payload(struct ntasi_afk_runtime *runtime, uint64_t payload)
{
    return runtime->ops.send(runtime->opaque, runtime->endpoint, payload) == 0
               ? NTASI_AFK_RUNTIME_OK
               : NTASI_AFK_RUNTIME_ERR_TRANSPORT;
}

static void release_buffer(struct ntasi_afk_runtime *runtime)
{
    if (runtime->buffer.cpu_address != NULL) {
        runtime->ops.release(runtime->opaque, &runtime->buffer);
    }
    memset(&runtime->buffer, 0, sizeof(runtime->buffer));
    memset(&runtime->tx, 0, sizeof(runtime->tx));
    memset(&runtime->rx, 0, sizeof(runtime->rx));
}

static bool ranges_overlap(uint32_t a, uint32_t as, uint32_t b, uint32_t bs)
{
    return (uint64_t)a < (uint64_t)b + bs && (uint64_t)b < (uint64_t)a + as;
}

static uint32_t ring_stride(const struct ntasi_afk_runtime_ring *ring)
{
    return (ring->stride_blocks != 0 ? ring->stride_blocks : 1u) *
           NTASI_AFK_BLOCK_SIZE;
}

static uint32_t ring_rptr(const struct ntasi_afk_runtime_ring *ring)
{
    return load_u32(ring->header + ring_stride(ring));
}

static uint32_t ring_wptr(const struct ntasi_afk_runtime_ring *ring)
{
    return load_u32(ring->header + 2u * ring_stride(ring));
}

static void ring_set_rptr(struct ntasi_afk_runtime_ring *ring, uint32_t value)
{
    store_u32(ring->header + ring_stride(ring), value);
}

/* Linux afk_ring_stride() (afk.h:120-133): the three header slots share the
 * INIT_TX/RX bytes not used by the ring, each a multiple of 0x40, and the
 * ring holds a whole number of strides. */
static bool ring_geometry(uint32_t size, uint32_t bufsz, uint32_t *stride)
{
    uint32_t header;
    uint32_t block;

    if (bufsz >= size)
        return false;
    header = size - bufsz;
    block = header / 3u;
    if (header % 3u != 0 || block < NTASI_AFK_BLOCK_SIZE ||
        block % NTASI_AFK_BLOCK_SIZE != 0 ||
        block / NTASI_AFK_BLOCK_SIZE > UINT8_MAX || bufsz < block ||
        bufsz % block != 0)
        return false;
    *stride = block;
    return true;
}

static int initialize_ring(struct ntasi_afk_runtime *runtime, uint64_t payload,
                           struct ntasi_afk_runtime_ring *ring)
{
    uint32_t base;
    uint32_t size;
    uint32_t bufsz;
    uint32_t stride;
    uint16_t tag;

    if (ntasi_afk_initrb_parse(payload, &base, &size, &tag) != NTASI_AFK_OK ||
        runtime->buffer.cpu_address == NULL || tag != runtime->tag ||
        (base & (NTASI_AFK_BLOCK_SIZE - 1u)) != 0 ||
        size < NTASI_AFK_RB_HDR_DATA_OFF ||
        (uint64_t)base + size > runtime->buffer.size) {
        return NTASI_AFK_RUNTIME_ERR_BUFFER;
    }
    bufsz = load_u32(runtime->buffer.cpu_address + base +
                     NTASI_AFK_RB_HDR_BUFSZ_OFF);
    if (!ring_geometry(size, bufsz, &stride)) {
        return NTASI_AFK_RUNTIME_ERR_BUFFER;
    }
    if ((load_u32(runtime->buffer.cpu_address + base + stride) %
         stride) != 0 ||
        (load_u32(runtime->buffer.cpu_address + base + 2u * stride) %
         stride) != 0) {
        return NTASI_AFK_RUNTIME_ERR_BUFFER;
    }
    ring->allocation_offset = base;
    ring->allocation_size = size;
    ring->header = runtime->buffer.cpu_address + base;
    ring->data = ring->header + 3u * stride;
    ring->size = bufsz;
    ring->stride_blocks = (uint8_t)(stride / NTASI_AFK_BLOCK_SIZE);
    ring->ready = true;
    return NTASI_AFK_RUNTIME_OK;
}

int ntasi_afk_runtime_init(struct ntasi_afk_runtime *runtime, uint8_t endpoint,
                           const struct ntasi_afk_runtime_ops *ops,
                           void *opaque)
{
    if (runtime == NULL || ops == NULL || ops->allocate == NULL ||
        ops->release == NULL || ops->send == NULL || endpoint < 0x20u ||
        endpoint >= 0x30u) {
        return NTASI_AFK_RUNTIME_ERR_ARGUMENT;
    }
    memset(runtime, 0, sizeof(*runtime));
    runtime->ops = *ops;
    runtime->opaque = opaque;
    runtime->endpoint = endpoint;
    runtime->state = NTASI_AFK_STATE_RESET;
    return NTASI_AFK_RUNTIME_OK;
}

int ntasi_afk_runtime_start(struct ntasi_afk_runtime *runtime)
{
    int status;

    if (runtime == NULL || runtime->ops.send == NULL ||
        runtime->state != NTASI_AFK_STATE_RESET) {
        return NTASI_AFK_RUNTIME_ERR_STATE;
    }
    status = send_payload(runtime, ntasi_afk_msg_init());
    if (status == NTASI_AFK_RUNTIME_OK) {
        runtime->state = NTASI_AFK_STATE_INIT_SENT;
    }
    return status;
}

int ntasi_afk_runtime_handle(struct ntasi_afk_runtime *runtime,
                             uint64_t payload)
{
    uint8_t type;
    int status;

    if (runtime == NULL) {
        return NTASI_AFK_RUNTIME_ERR_ARGUMENT;
    }
    type = ntasi_afk_rbep_type(payload);
    switch (type) {
    case NTASI_AFK_RBEP_INIT_ACK:
        if (runtime->state != NTASI_AFK_STATE_INIT_SENT) {
            return NTASI_AFK_RUNTIME_ERR_STATE;
        }
        runtime->state = NTASI_AFK_STATE_INIT_ACKED;
        return NTASI_AFK_RUNTIME_OK;
    case NTASI_AFK_RBEP_GETBUF: {
        uint32_t size;
        uint16_t tag;

        if (runtime->state != NTASI_AFK_STATE_INIT_ACKED ||
            ntasi_afk_getbuf_parse(payload, &size, &tag) != NTASI_AFK_OK ||
            size == 0 || runtime->buffer.cpu_address != NULL) {
            return NTASI_AFK_RUNTIME_ERR_STATE;
        }
        status = runtime->ops.allocate(runtime->opaque, size, &runtime->buffer);
        if (status != 0 || runtime->buffer.cpu_address == NULL ||
            runtime->buffer.size < size || runtime->buffer.device_address == 0 ||
            (runtime->buffer.device_address & (NTASI_AFK_BLOCK_SIZE - 1u)) != 0 ||
            (runtime->buffer.device_address & ~NTASI_AFK_GETBUF_ACK_DVA_MASK) != 0) {
            release_buffer(runtime);
            runtime->state = NTASI_AFK_STATE_FAILED;
            return NTASI_AFK_RUNTIME_ERR_BUFFER;
        }
        runtime->tag = tag;
        status = send_payload(runtime,
                              ntasi_afk_msg_getbuf_ack(
                                  runtime->buffer.device_address));
        if (status == NTASI_AFK_RUNTIME_OK) {
            runtime->state = NTASI_AFK_STATE_BUFFER_READY;
        } else {
            release_buffer(runtime);
            runtime->state = NTASI_AFK_STATE_FAILED;
        }
        return status;
    }
    case NTASI_AFK_RBEP_INIT_TX:
    case NTASI_AFK_RBEP_INIT_RX: {
        struct ntasi_afk_runtime_ring *ring;

        if (runtime->state != NTASI_AFK_STATE_BUFFER_READY) {
            return NTASI_AFK_RUNTIME_ERR_STATE;
        }
        ring = type == NTASI_AFK_RBEP_INIT_RX ? &runtime->rx : &runtime->tx;
        if (ring->ready) {
            return NTASI_AFK_RUNTIME_ERR_STATE;
        }
        status = initialize_ring(runtime, payload, ring);
        if (status != NTASI_AFK_RUNTIME_OK) {
            runtime->state = NTASI_AFK_STATE_FAILED;
            return status;
        }
        if (runtime->tx.ready && runtime->rx.ready) {
            if (ranges_overlap(runtime->tx.allocation_offset,
                               runtime->tx.allocation_size,
                               runtime->rx.allocation_offset,
                               runtime->rx.allocation_size)) {
                runtime->state = NTASI_AFK_STATE_FAILED;
                return NTASI_AFK_RUNTIME_ERR_BUFFER;
            }
            status = send_payload(runtime, ntasi_afk_msg_start());
            if (status == NTASI_AFK_RUNTIME_OK) {
                runtime->state = NTASI_AFK_STATE_START_SENT;
            } else {
                runtime->state = NTASI_AFK_STATE_FAILED;
            }
            return status;
        }
        return NTASI_AFK_RUNTIME_OK;
    }
    case NTASI_AFK_RBEP_START_ACK:
        if (runtime->state != NTASI_AFK_STATE_START_SENT) {
            return NTASI_AFK_RUNTIME_ERR_STATE;
        }
        runtime->state = NTASI_AFK_STATE_STARTED;
        return NTASI_AFK_RUNTIME_OK;
    case NTASI_AFK_RBEP_RECV:
        if (runtime->state != NTASI_AFK_STATE_STARTED) {
            return NTASI_AFK_RUNTIME_ERR_STATE;
        }
        if (runtime->ops.read_barrier != NULL) {
            runtime->ops.read_barrier(runtime->opaque);
        }
        return ring_rptr(&runtime->rx) != ring_wptr(&runtime->rx)
                   ? NTASI_AFK_RUNTIME_DATA_READY
                   : NTASI_AFK_RUNTIME_OK;
    case NTASI_AFK_RBEP_SHUTDOWN_ACK:
        if (runtime->state != NTASI_AFK_STATE_SHUTDOWN_SENT) {
            return NTASI_AFK_RUNTIME_ERR_STATE;
        }
        runtime->state = NTASI_AFK_STATE_STOPPED;
        return NTASI_AFK_RUNTIME_OK;
    default:
        return NTASI_AFK_RUNTIME_ERR_PROTOCOL;
    }
}

int ntasi_afk_runtime_tx(struct ntasi_afk_runtime *runtime, uint32_t channel,
                         uint32_t type, const void *payload,
                         uint32_t payload_size)
{
    ntasi_afk_txslot_t slot;
    uint32_t rptr;
    uint32_t wptr;
    uint8_t header[NTASI_AFK_QE_SIZE];
    int status;

    if (runtime == NULL || (payload == NULL && payload_size != 0)) {
        return NTASI_AFK_RUNTIME_ERR_ARGUMENT;
    }
    if (runtime->state != NTASI_AFK_STATE_STARTED || !runtime->tx.ready) {
        return NTASI_AFK_RUNTIME_ERR_STATE;
    }
    uint32_t stride = ring_stride(&runtime->tx);
    if (stride == 0 || (stride & (stride - 1u)) != 0) {
        return NTASI_AFK_RUNTIME_ERR_STATE;
    }
    rptr = ring_rptr(&runtime->tx);
    wptr = ring_wptr(&runtime->tx);
    if (rptr >= runtime->tx.size || wptr >= runtime->tx.size ||
        ((rptr | wptr) & (stride - 1u)) != 0) {
        runtime->state = NTASI_AFK_STATE_FAILED;
        return NTASI_AFK_RUNTIME_ERR_BUFFER;
    }
    if (stride == NTASI_AFK_BLOCK_SIZE) {
        status = ntasi_afk_tx_plan(rptr, wptr, runtime->tx.size, payload_size,
                                   &slot);
        if (status == NTASI_AFK_ERR_FULL) {
            return NTASI_AFK_RUNTIME_ERR_FULL;
        }
        if (status != NTASI_AFK_OK) {
            return NTASI_AFK_RUNTIME_ERR_BUFFER;
        }
    } else {
        uint32_t bufsz = runtime->tx.size;
        uint32_t total = NTASI_AFK_QE_SIZE + payload_size;
        uint32_t buf_adv = (total + stride - 1u) & ~(stride - 1u);
        uint32_t hdr_off = wptr;
        uint32_t cursor = wptr + NTASI_AFK_QE_SIZE;
        bool wrapped = false;

        if (bufsz <= NTASI_AFK_QE_SIZE || total >= bufsz) {
            return NTASI_AFK_RUNTIME_ERR_BUFFER;
        }
        if (wptr < rptr && buf_adv >= (rptr - wptr)) {
            return NTASI_AFK_RUNTIME_ERR_FULL;
        }
        if (wptr >= rptr) {
            bool fits_above = (buf_adv < bufsz - wptr) ||
                              (buf_adv == bufsz - wptr && rptr != 0);
            if (!fits_above && buf_adv >= rptr) {
                return NTASI_AFK_RUNTIME_ERR_FULL;
            }
        }
        if (payload_size > bufsz - cursor) {
            hdr_off = 0;
            cursor = NTASI_AFK_QE_SIZE;
            wrapped = true;
        }
        slot.hdr_off = hdr_off;
        slot.data_off = cursor;
        cursor += payload_size;
        cursor = (cursor + stride - 1u) & ~(stride - 1u);
        if (cursor >= bufsz) {
            cursor = 0;
        }
        slot.new_wptr = cursor;
        slot.wrapped = wrapped;
    }
    (void)ntasi_afk_qe_pack(channel, type, payload_size, header);
    if (slot.wrapped) {
        if (wptr + NTASI_AFK_QE_SIZE > runtime->tx.size) {
            return NTASI_AFK_RUNTIME_ERR_BUFFER;
        }
        memcpy(runtime->tx.data + wptr, header, sizeof(header));
    }
    memcpy(runtime->tx.data + slot.hdr_off, header, sizeof(header));
    if (payload_size != 0) {
        memcpy(runtime->tx.data + slot.data_off, payload, payload_size);
    }
    if (runtime->ops.write_barrier != NULL) {
        runtime->ops.write_barrier(runtime->opaque);
    }
    store_u32(runtime->tx.header + 2u * stride, slot.new_wptr);
    if (runtime->ops.write_barrier != NULL) {
        runtime->ops.write_barrier(runtime->opaque);
    }
    status = send_payload(runtime, ntasi_afk_msg_send(slot.new_wptr));
    if (status != NTASI_AFK_RUNTIME_OK) {
        runtime->state = NTASI_AFK_STATE_FAILED;
    }
    return status;
}

int ntasi_afk_runtime_rx_peek(struct ntasi_afk_runtime *runtime,
                              struct ntasi_afk_runtime_entry *entry)
{
    uint32_t rptr;
    uint32_t wptr;
    uint32_t size;
    uint32_t channel;
    uint32_t type;

    if (runtime == NULL || entry == NULL) {
        return NTASI_AFK_RUNTIME_ERR_ARGUMENT;
    }
    if (runtime->state != NTASI_AFK_STATE_STARTED || !runtime->rx.ready) {
        return NTASI_AFK_RUNTIME_ERR_STATE;
    }
    if (runtime->ops.read_barrier != NULL) {
        runtime->ops.read_barrier(runtime->opaque);
    }
    rptr = ring_rptr(&runtime->rx);
    wptr = ring_wptr(&runtime->rx);
    if (rptr >= runtime->rx.size || wptr >= runtime->rx.size ||
        rptr % ring_stride(&runtime->rx) != 0 ||
        wptr % ring_stride(&runtime->rx) != 0) {
        runtime->state = NTASI_AFK_STATE_FAILED;
        return NTASI_AFK_RUNTIME_ERR_BUFFER;
    }
    if (rptr == wptr) {
        return NTASI_AFK_RUNTIME_OK;
    }
    if (ntasi_afk_qe_parse(runtime->rx.data + rptr, &size, &channel, &type) !=
        NTASI_AFK_OK) {
        return NTASI_AFK_RUNTIME_ERR_PROTOCOL;
    }
    if ((uint64_t)rptr + NTASI_AFK_QE_SIZE + size > runtime->rx.size) {
        rptr = 0;
        if (ntasi_afk_qe_parse(runtime->rx.data, &size, &channel, &type) !=
            NTASI_AFK_OK) {
            return NTASI_AFK_RUNTIME_ERR_PROTOCOL;
        }
        ring_set_rptr(&runtime->rx, 0);
    }
    if ((uint64_t)rptr + NTASI_AFK_QE_SIZE + size > runtime->rx.size) {
        return NTASI_AFK_RUNTIME_ERR_BUFFER;
    }
    entry->payload = runtime->rx.data + rptr + NTASI_AFK_QE_SIZE;
    entry->size = size;
    entry->channel = channel;
    entry->type = type;
    return NTASI_AFK_RUNTIME_DATA_READY;
}

int ntasi_afk_runtime_rx_ack(struct ntasi_afk_runtime *runtime)
{
    struct ntasi_afk_runtime_entry entry;
    uint32_t rptr;
    uint32_t next;
    int status;

    status = ntasi_afk_runtime_rx_peek(runtime, &entry);
    if (status != NTASI_AFK_RUNTIME_DATA_READY) {
        return status == NTASI_AFK_RUNTIME_OK ? NTASI_AFK_RUNTIME_ERR_STATE
                                              : status;
    }
    rptr = ring_rptr(&runtime->rx);
    /* Linux afk_ring_advance(): round up to the stride, wrap at bufsz. */
    next = rptr + NTASI_AFK_QE_SIZE + entry.size;
    next += (ring_stride(&runtime->rx) - next % ring_stride(&runtime->rx)) %
            ring_stride(&runtime->rx);
    if (next >= runtime->rx.size)
        next = 0;
    if (runtime->ops.write_barrier != NULL) {
        runtime->ops.write_barrier(runtime->opaque);
    }
    ring_set_rptr(&runtime->rx, next);
    return NTASI_AFK_RUNTIME_OK;
}

int ntasi_afk_runtime_shutdown(struct ntasi_afk_runtime *runtime)
{
    int status;

    if (runtime == NULL || runtime->state != NTASI_AFK_STATE_STARTED) {
        return NTASI_AFK_RUNTIME_ERR_STATE;
    }
    status = send_payload(runtime, ntasi_afk_msg_shutdown());
    if (status == NTASI_AFK_RUNTIME_OK) {
        runtime->state = NTASI_AFK_STATE_SHUTDOWN_SENT;
    }
    return status;
}

void ntasi_afk_runtime_release(struct ntasi_afk_runtime *runtime)
{
    if (runtime == NULL) {
        return;
    }
    release_buffer(runtime);
    runtime->state = NTASI_AFK_STATE_RESET;
}
