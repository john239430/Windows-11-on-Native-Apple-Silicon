/* SPDX-License-Identifier: MIT */
/* WDK-free C11 port of public Linux drivers/gpu/drm/asahi/m5/channel.rs,
 * sksm.rs, submission.rs and completion.rs at
 * e50ba38b24140fc0751b811ea093c8f843bcec76, using the MIT option of their
 * GPL-2.0-only OR MIT license. Record layouts and refusal order are the
 * public Linux ones. */
#include "agxw_agx3_sksm.h"
#include <string.h>

#define FIRMWARE_BASE UINT64_C(0xfffffc0000000000)
#define STAMP_MASK ((UINT64_C(1) << 40) - 1)
#define PACKED_ADDRESS_MASK ((UINT64_C(1) << 38) - 1)

static void put32(uint8_t *bytes, size_t offset, uint32_t value)
{
    for (size_t i = 0; i < 4; i++)
        bytes[offset + i] = (uint8_t)(value >> (8 * i));
}

static void put64(uint8_t *bytes, size_t offset, uint64_t value)
{
    for (size_t i = 0; i < 8; i++)
        bytes[offset + i] = (uint8_t)(value >> (8 * i));
}

/* ---- channel.rs ---- */

static int firmware_address(uint64_t address)
{
    return address >= FIRMWARE_BASE && (address & 7) == 0;
}

int agxw_g17_encode_channel_config(const struct agxw_g17_channel_config *p,
                                   uint8_t out[AGXW_G17_CHANNEL_CONFIG_BYTES])
{
    return agxw_g17_encode_channel_config_for(p, 2, 2, NULL, NULL, out);
}

int agxw_g17_encode_channel_config_for(const struct agxw_g17_channel_config *p,
                                       uint32_t data_master, uint32_t channel_data_master,
                                       const uint64_t *gpu_state_update,
                                       const struct agxw_g17_parameter_buffer_event *parameter_buffer,
                                       uint8_t out[AGXW_G17_CHANNEL_CONFIG_BYTES])
{
    static const size_t offsets[11] = {0x1a, 0x1e, 0x22, 0x32, 0x52, 0x56,
                                       0x5a, 0x5e, 0x62, 0x66, 0x6a};
    uint32_t values[11];

    if (data_master > 2 || channel_data_master > 2 ||
        (parameter_buffer != NULL && data_master != 0))
        return AGXW_G17_CHANNEL_DATA_MASTER;
    if (p->queue_id > 127)
        return AGXW_G17_CHANNEL_QUEUE_ID;
    if (p->priority > 3)
        return AGXW_G17_CHANNEL_PRIORITY;
    if (p->gpu_context == 0)
        return AGXW_G17_CHANNEL_CONTEXT;
    if (p->ring_low == 0 || p->ring_low >= (UINT64_C(1) << 42) || (p->ring_low & 0x3fff) != 0 ||
        !firmware_address(p->ring_high) || (p->ring_high & 0x3fff) != 0 ||
        !firmware_address(p->channel_control))
        return AGXW_G17_CHANNEL_ADDRESS;
    if (p->has_event && !firmware_address(p->event.address))
        return AGXW_G17_CHANNEL_ADDRESS;
    if (parameter_buffer != NULL && !firmware_address(parameter_buffer->address))
        return AGXW_G17_CHANNEL_ADDRESS;

    memset(out, 0, AGXW_G17_CHANNEL_CONFIG_BYTES);
    put32(out, 0, 15);
    put64(out, 8, p->ring_low);
    put64(out, 0x10, p->ring_high);
    out[0x18] = p->queue_id;
    out[0x19] = 0;
    values[0] = p->install_queue ? 1u : 0u;
    values[1] = p->priority;
    values[2] = data_master;
    values[3] = p->gpu_context;
    values[4] = p->update_scheduler ? 1u : 0u;
    values[5] = p->scheduler_index;
    values[6] = p->channel_stamp_index;
    values[7] = channel_data_master;
    values[8] = p->update_context ? 1u : 0u;
    values[9] = p->owner_context;
    values[10] = p->extended_command ? 1u : 0u;
    for (size_t i = 0; i < 11; i++)
        put32(out, offsets[i], values[i]);
    if (gpu_state_update != NULL)
    {
        put32(out, 0x26, 1);
        put64(out, 0x2a, *gpu_state_update);
    }
    if (p->has_event)
    {
        put64(out, 0x36, p->event.address);
        put64(out, 0x3e, p->event.timestamp);
        put32(out, 0x46, p->event.index);
    }
    else
    {
        put64(out, 0x3e, UINT64_MAX);
        put32(out, 0x46, UINT32_MAX);
    }
    put64(out, 0x4a, p->channel_control);
    if (parameter_buffer != NULL)
    {
        put64(out, 0x6e, parameter_buffer->address);
        put64(out, 0x76, parameter_buffer->timestamp);
        put32(out, 0x7e, parameter_buffer->hardware_buffer_id);
        put32(out, 0x82, parameter_buffer->manager_id);
    }
    else
    {
        memset(out + 0x76, 0xff, 0x86 - 0x76);
    }
    return AGXW_G17_CHANNEL_OK;
}

/* ---- sksm.rs ---- */

static int check_queue(uint8_t id, uint8_t priority, uint64_t stamp)
{
    if (id > 0x7f)
        return AGXW_G17_SKSM_QUEUE_ID;
    if (priority > 3)
        return AGXW_G17_SKSM_PRIORITY;
    if ((stamp & ~STAMP_MASK) != 0)
        return AGXW_G17_SKSM_STAMP;
    return AGXW_G17_SKSM_OK;
}

static int packed_address(uint64_t address, uint64_t *packed)
{
    if ((address & 31) != 0 || (address >> 5) > PACKED_ADDRESS_MASK)
        return AGXW_G17_SKSM_ADDRESS;
    *packed = address >> 5;
    return AGXW_G17_SKSM_OK;
}

static struct agxw_g17_sksm_dependency dependency_at(const struct agxw_g17_sksm_operands *o,
                                                     const struct agxw_g17_sksm_dependency *last,
                                                     size_t i)
{
    return i < o->barrier_count ? o->barriers[i] : *last;
}

int agxw_g17_prepare_sksm_entry(const struct agxw_g17_sksm_queue *queue,
                                const struct agxw_g17_sksm_operands *operands,
                                struct agxw_g17_sksm_prepared *out)
{
    struct agxw_g17_sksm_dependency predecessor;
    uint64_t header, packed, kinds = 0;
    size_t count;
    uint32_t valid;
    int e;

    /* Validation, in the Rust order. Rust validates and fills a local
     * array in one pass; nothing reaches the caller on Err. */
    if ((e = check_queue(queue->id, queue->priority, queue->current_stamp)) != 0)
        return e;
    if (queue->submitted >= AGXW_G17_SKSM_ENTRY_COUNT)
        return AGXW_G17_SKSM_QUEUE_FULL;
    if (operands->barrier_count >= 32)
        return AGXW_G17_SKSM_DEPENDENCIES;
    if (operands->qos_class_40 > 31)
        return AGXW_G17_SKSM_QOS;
    if (operands->rce_kind > 3)
        return AGXW_G17_SKSM_RCE;
    for (size_t i = 0; i < 4; i++)
        if (operands->rce[i].tag > 0x7f)
            return AGXW_G17_SKSM_RCE;
    if (operands->has_mcache)
    {
        if (operands->mcache.index > 63 || operands->mcache.count == 0 ||
            operands->mcache.count > 64)
            return AGXW_G17_SKSM_MCACHE;
        if ((e = packed_address(operands->mcache.address, &packed)) != 0)
            return e;
    }
    predecessor.queue_id = queue->id;
    predecessor.stamp =
        queue->has_previous_stamp ? queue->previous_stamp : operands->first_predecessor;
    predecessor.kind = operands->implicit_dependency_type;
    count = operands->barrier_count + 1;
    for (size_t i = 0; i < count; i++)
    {
        struct agxw_g17_sksm_dependency d = dependency_at(operands, &predecessor, i);
        if ((e = check_queue(d.queue_id, 0, d.stamp)) != 0)
            return e;
        if (d.kind > 3)
            return AGXW_G17_SKSM_DEPENDENCY_TYPE;
    }
    for (size_t i = 0; i < 4; i++)
        if ((e = packed_address(operands->rce[i].address, &packed)) != 0)
            return e;

    /* Encoding. */
    memset(out->bytes, 0, sizeof(out->bytes));
    header = (queue->current_stamp << 2) | ((uint64_t)queue->id << 42) |
             ((uint64_t)queue->priority << 59) | ((uint64_t)(operands->flag_bit1 ? 1 : 0) << 1) |
             ((uint64_t)(operands->flag_bit61 ? 1 : 0) << 61) |
             ((uint64_t)(operands->flag_bit63 ? 1 : 0) << 63);
    if (operands->has_mcache)
    {
        (void)packed_address(operands->mcache.address, &packed);
        put64(out->bytes, 8,
              (uint64_t)operands->mcache.index | (packed << 6) |
                  ((uint64_t)(operands->mcache.count - 1u) << 54));
        header |= UINT64_C(1) << 58;
    }
    put64(out->bytes, 0, header);
    put64(out->bytes, 0x10, operands->payload[0]);
    put64(out->bytes, 0x18, operands->payload[1]);
    for (size_t i = 0; i < count; i++)
    {
        struct agxw_g17_sksm_dependency d = dependency_at(operands, &predecessor, i);
        put64(out->bytes, 0x28 + i * 8, d.stamp | ((uint64_t)d.queue_id << 40));
        kinds |= (uint64_t)d.kind << (i * 2);
    }
    valid = count == 32 ? UINT32_MAX : (UINT32_C(1) << count) - 1;
    put64(out->bytes, 0x20,
          (uint64_t)valid | ((uint64_t)operands->qos_byte_32 << 32) |
              ((uint64_t)operands->qos_class_40 << 40) | ((uint64_t)operands->qos_word_48 << 48));
    put64(out->bytes, 0x180, kinds);
    for (size_t i = 0; i < 4; i++)
        put64(out->bytes, 0x128 + i * 8, operands->event_mask[i]);
    out->bytes[0x148] = operands->rce_kind;
    for (size_t i = 0; i < 4; i++)
    {
        (void)packed_address(operands->rce[i].address, &packed);
        put64(out->bytes, 0x150 + i * 8, packed | ((uint64_t)operands->rce[i].tag << 43));
    }
    put64(out->bytes, 0x178, operands->auxiliary);
    out->offset = ((uint32_t)queue->current_stamp & 255u) * AGXW_G17_SKSM_ENTRY_BYTES;
    out->queue_after.id = queue->id;
    out->queue_after.priority = queue->priority;
    out->queue_after.current_stamp = (queue->current_stamp + 1) & STAMP_MASK;
    out->queue_after.submitted = queue->submitted + 1;
    out->queue_after.has_previous_stamp = 1;
    out->queue_after.previous_stamp = queue->current_stamp;
    return AGXW_G17_SKSM_OK;
}

int agxw_g17_encode_sksm_add_kicks(uint8_t queue_id, uint8_t priority, uint64_t first_stamp,
                                   uint16_t count, uint8_t out[AGXW_G17_SKSM_ADD_KICKS_BYTES])
{
    return agxw_g17_encode_sksm_add_kicks_for(AGXW_G17_DATA_MASTER_COMPUTE, queue_id, priority,
                                              first_stamp, count, out);
}

int agxw_g17_encode_sksm_add_kicks_for(enum agxw_g17_data_master data_master, uint8_t queue_id,
                                       uint8_t priority, uint64_t first_stamp, uint16_t count,
                                       uint8_t out[AGXW_G17_SKSM_ADD_KICKS_BYTES])
{
    int e;
    if ((e = check_queue(queue_id, priority, first_stamp)) != 0)
        return e;
    if (count == 0 || count > 256)
        return AGXW_G17_SKSM_ADD_COUNT;
    memset(out, 0, AGXW_G17_SKSM_ADD_KICKS_BYTES);
    put32(out, 0, 14);
    out[4] = queue_id;
    out[5] = 0;
    out[6] = (uint8_t)count;
    out[7] = (uint8_t)(count >> 8);
    out[8] = priority;
    put64(out, 9, first_stamp);
    put32(out, 17, (uint32_t)data_master);
    return AGXW_G17_SKSM_OK;
}

/* ---- submission.rs ---- */

void agxw_g17_encode_channel_state_reset(const struct agxw_g17_channel_state_reset_values *values,
                                         uint8_t out[AGXW_G17_CHANNEL_STATE_RESET_SIZE])
{
    memset(out, 0, AGXW_G17_CHANNEL_STATE_RESET_SIZE);
    put64(out, 0x00, values->uncached_state);
    put64(out, 0x08, values->command_pointer_ring);
    put64(out, 0x10, values->gpu_va_10);
    put32(out, 0x24, UINT32_MAX);
    put32(out, 0x28, 4);
    put32(out, 0x44, UINT32_MAX);
    put32(out, 0x48, values->word_48);
    put64(out, 0x9c, values->gpu_va_9c);
}

/* ---- completion.rs ---- */

uint32_t agxw_g17_graphics_pointer_head(uint32_t generation)
{
    return (1u + generation * 3u) % AGXW_G17_GRAPHICS_POINTER_COUNT;
}

int agxw_g17_graphics_pair_complete_at(const struct agxw_g17_graphics_completion *c,
                                       uint64_t list_address, uint32_t stamp)
{
    return list_address != 0 && stamp != 0 && (stamp & 0xff) == 0 && c->submitted == 2 &&
           c->completed == c->submitted && c->linked == 0 && c->list[0] == 0 &&
           c->list[1] == list_address && c->stamps[0] == stamp && c->stamps[1] == stamp &&
           (c->signalled[0] & 0xc00) == 0xc00;
}

int agxw_g17_compute_complete_at(const struct agxw_g17_compute_completion *c,
                                 uint64_t list_address, uint8_t queue_id, uint32_t stamp)
{
    return list_address != 0 && queue_id < 128 && stamp != 0 && (stamp & 0xff) == 0 &&
           c->submitted == 1 && c->completed == 1 && c->linked == 0 && c->list[0] == 0 &&
           c->list[1] == list_address && c->stamp == stamp &&
           ((c->signalled[queue_id / 64] >> (queue_id % 64)) & 1) != 0;
}

/* ---- T8152 / G18G HAL400 extensions ---- */

int agxw_g18_encode_channel_config(const struct agxw_g18_channel_config *p,
                                   uint8_t out[AGXW_G18_CHANNEL_CONFIG_BYTES])
{
    if (p == NULL || out == NULL)
        return AGXW_G17_CHANNEL_ADDRESS;
    if (p->queue_id >= 128u)
        return AGXW_G17_CHANNEL_QUEUE_ID;
    if (p->priority >= 4u)
        return AGXW_G17_CHANNEL_PRIORITY;
    if (p->data_master > 2u)
        return AGXW_G17_CHANNEL_DATA_MASTER;
    if (p->context_id >= 64u)
        return AGXW_G17_CHANNEL_CONTEXT;
    memset(out, 0, AGXW_G18_CHANNEL_CONFIG_BYTES);
    put64(out, 0x00, UINT64_C(15));
    put64(out, 0x08, p->ring_low);
    put64(out, 0x10, p->ring_high);
    out[0x18] = (uint8_t)(p->queue_id & 0xffu);
    out[0x19] = (uint8_t)((p->queue_id >> 8) & 0xffu);
    put32(out, 0x1a, p->install ? 1u : 0u);
    put32(out, 0x1e, p->priority);
    put32(out, 0x22, p->data_master);
    put32(out, 0x26, p->state_update_flag ? 1u : 0u);
    put64(out, 0x2a, p->state_update);
    put32(out, 0x32, p->context_id);
    put64(out, 0x36, p->uma_state);
    put64(out, 0x3e, p->has_uma_generation ? p->uma_generation : UINT64_MAX);
    put32(out, 0x46, p->uma_slot);
    put64(out, 0x4a, p->channel_control);
    put32(out, 0x52, p->update_scheduler ? 1u : 0u);
    put32(out, 0x56, p->scheduler_index);
    put32(out, 0x5a, p->pid);
    put32(out, 0x5e, p->sub_priority);
    put32(out, 0x62, p->update_context ? 1u : 0u);
    put32(out, 0x66, p->gart_flag ? 1u : 0u);
    put32(out, 0x6a, 0u);
    put32(out, 0x6e, p->extension_flag ? 1u : 0u);
    put64(out, 0x72, p->extension);
    if (p->has_parameter_buffer)
    {
        put64(out, 0x7a, p->parameter_buffer.address);
        put64(out, 0x82, p->parameter_buffer.timestamp);
        put32(out, 0x8a, p->parameter_buffer.hardware_buffer_id);
        put32(out, 0x8e, p->parameter_buffer.manager_id);
    }
    else
    {
        put64(out, 0x7a, 0u);
        put64(out, 0x82, UINT64_MAX);
        put64(out, 0x8a, UINT64_MAX);
    }
    return AGXW_G17_CHANNEL_OK;
}

void agxw_g18_encode_channel_state_reset(const struct agxw_g18_channel_state_reset_values *values,
                                         uint8_t out[AGXW_G18_CHANNEL_STATE_RESET_SIZE])
{
    memset(out, 0, AGXW_G18_CHANNEL_STATE_RESET_SIZE);
    put64(out, 0x00, values->uncached_state);
    put64(out, 0x08, values->command_pointer_ring);
    put64(out, 0x10, values->gpu_va_10);
    put32(out, 0x24, UINT32_MAX);
    put32(out, 0x28, 4u);
    put32(out, 0x40, UINT32_MAX);
    put32(out, 0x44, values->word_44);
    put64(out, 0x70, values->channel_control);
}
