/* SPDX-License-Identifier: MIT */
/* WDK-free C11 port of public Linux drivers/gpu/drm/asahi/m5/channel.rs,
 * sksm.rs, submission.rs and completion.rs at
 * e50ba38b24140fc0751b811ea093c8f843bcec76 (GPL-2.0-only OR MIT; this port
 * uses the MIT option). Pure encoders and predicates: they map nothing,
 * publish no producer and ring no doorbell. Byte equality with the unchanged
 * Rust is proven by integration/agx-wddm-g17-encoders/run.py. */
#ifndef AGXW_G17_SKSM_H
#define AGXW_G17_SKSM_H

#include <stddef.h>
#include <stdint.h>

/* ---- channel.rs: tag-15 channel configuration record ---- */

#define AGXW_G17_CHANNEL_CONFIG_BYTES 0x86u
/* The configuration's gpu_state_update, set and value: the queue's completion word. */
#define AGXW_G17_CHANNEL_HAS_COMPLETION 0x26u
#define AGXW_G17_CHANNEL_COMPLETION 0x2au
/* The configuration's update_scheduler word: 1 registers the scheduler again. */
#define AGXW_G17_CHANNEL_UPDATE_SCHEDULER 0x52u

enum agxw_g17_channel_status
{
    AGXW_G17_CHANNEL_OK = 0,
    AGXW_G17_CHANNEL_QUEUE_ID = 1,
    AGXW_G17_CHANNEL_PRIORITY = 2,
    AGXW_G17_CHANNEL_ADDRESS = 3,
    AGXW_G17_CHANNEL_CONTEXT = 4,
    AGXW_G17_CHANNEL_DATA_MASTER = 5
};

/* M5ParameterBufferEvent */
struct agxw_g17_parameter_buffer_event
{
    uint64_t address;
    uint64_t timestamp;
    uint32_t hardware_buffer_id;
    uint32_t manager_id;
};

/* M5ChannelEvent */
struct agxw_g17_channel_event
{
    uint64_t address;
    uint64_t timestamp;
    uint32_t index;
};

/* M5ChannelConfig. `event` is Option<M5ChannelEvent>: has_event = 0 is None.
 * Flags are bool (nonzero encodes 1). */
struct agxw_g17_channel_config
{
    uint64_t ring_low;
    uint64_t ring_high;
    uint8_t queue_id;
    uint8_t priority;
    uint8_t install_queue;
    uint8_t gpu_context;
    uint8_t has_event;
    struct agxw_g17_channel_event event;
    uint64_t channel_control;
    uint8_t update_scheduler;
    uint32_t scheduler_index;
    uint32_t channel_stamp_index;
    uint8_t update_context;
    uint32_t owner_context;
    uint8_t extended_command;
};

/* encode_m5_channel_config = encode_m5_channel_config_for(p, 2, 2, None, None). */
int agxw_g17_encode_channel_config(const struct agxw_g17_channel_config *p,
                                   uint8_t out[AGXW_G17_CHANNEL_CONFIG_BYTES]);
/* encode_m5_channel_config_for. gpu_state_update / parameter_buffer are
 * Option<..>: NULL is None. Refusals leave out unchanged. */
int agxw_g17_encode_channel_config_for(const struct agxw_g17_channel_config *p,
                                       uint32_t data_master, uint32_t channel_data_master,
                                       const uint64_t *gpu_state_update,
                                       const struct agxw_g17_parameter_buffer_event *parameter_buffer,
                                       uint8_t out[AGXW_G17_CHANNEL_CONFIG_BYTES]);

/* ---- sksm.rs: HAL300 SKSM entry and tag-14 add-kicks ---- */

#define AGXW_G17_SKSM_ENTRY_BYTES 0x200u
#define AGXW_G17_SKSM_ENTRY_COUNT 256u
#define AGXW_G17_SKSM_ADD_KICKS_BYTES 21u

/* M5DataMaster (#[repr(u32)]). Values other than these three are encoded
 * verbatim; the Rust type cannot hold them, so the caller must not pass them. */
enum agxw_g17_data_master
{
    AGXW_G17_DATA_MASTER_TILING = 0,
    AGXW_G17_DATA_MASTER_FRAGMENT = 1,
    AGXW_G17_DATA_MASTER_COMPUTE = 2
};

enum agxw_g17_sksm_status
{
    AGXW_G17_SKSM_OK = 0,
    AGXW_G17_SKSM_QUEUE_ID = 1,
    AGXW_G17_SKSM_PRIORITY = 2,
    AGXW_G17_SKSM_STAMP = 3,
    AGXW_G17_SKSM_QUEUE_FULL = 4,
    AGXW_G17_SKSM_DEPENDENCIES = 5,
    AGXW_G17_SKSM_DEPENDENCY_TYPE = 6,
    AGXW_G17_SKSM_ADDRESS = 7,
    AGXW_G17_SKSM_MCACHE = 8,
    AGXW_G17_SKSM_RCE = 9,
    AGXW_G17_SKSM_QOS = 10,
    AGXW_G17_SKSM_ADD_COUNT = 11
};

/* M5SksmDependency */
struct agxw_g17_sksm_dependency
{
    uint8_t queue_id;
    uint64_t stamp;
    uint8_t kind;
};

/* M5SksmRce */
struct agxw_g17_sksm_rce
{
    uint64_t address;
    uint8_t tag;
};

/* M5SksmMcache */
struct agxw_g17_sksm_mcache
{
    uint64_t address;
    uint8_t index;
    uint8_t count;
};

/* M5SksmQueue; previous_stamp is Option<u64> (has_previous_stamp = 0: None). */
struct agxw_g17_sksm_queue
{
    uint8_t id;
    uint8_t priority;
    uint64_t current_stamp;
    uint32_t submitted;
    uint8_t has_previous_stamp;
    uint64_t previous_stamp;
};

/* M5SksmOperands. `barriers` is the borrowed slice (NULL allowed when empty);
 * mcache is Option<M5SksmMcache>. Flags are bool (nonzero encodes 1). */
struct agxw_g17_sksm_operands
{
    const struct agxw_g17_sksm_dependency *barriers;
    size_t barrier_count;
    uint64_t first_predecessor;
    uint8_t implicit_dependency_type;
    uint8_t has_mcache;
    struct agxw_g17_sksm_mcache mcache;
    uint8_t flag_bit1;
    uint8_t flag_bit61;
    uint8_t flag_bit63;
    uint64_t payload[2];
    uint8_t qos_byte_32;
    uint8_t qos_class_40;
    uint16_t qos_word_48;
    uint64_t event_mask[4];
    uint8_t rce_kind;
    struct agxw_g17_sksm_rce rce[4];
    uint64_t auxiliary;
};

/* PreparedM5SksmEntry */
struct agxw_g17_sksm_prepared
{
    uint8_t bytes[AGXW_G17_SKSM_ENTRY_BYTES];
    uint32_t offset;
    struct agxw_g17_sksm_queue queue_after;
};

/* prepare_m5_sksm_entry. Validates everything (in the Rust order) before
 * writing; a refusal leaves *out unchanged. */
int agxw_g17_prepare_sksm_entry(const struct agxw_g17_sksm_queue *queue,
                                const struct agxw_g17_sksm_operands *operands,
                                struct agxw_g17_sksm_prepared *out);
/* encode_m5_sksm_add_kicks (compute) and encode_m5_sksm_add_kicks_for. */
int agxw_g17_encode_sksm_add_kicks(uint8_t queue_id, uint8_t priority, uint64_t first_stamp,
                                   uint16_t count, uint8_t out[AGXW_G17_SKSM_ADD_KICKS_BYTES]);
int agxw_g17_encode_sksm_add_kicks_for(enum agxw_g17_data_master data_master, uint8_t queue_id,
                                       uint8_t priority, uint64_t first_stamp, uint16_t count,
                                       uint8_t out[AGXW_G17_SKSM_ADD_KICKS_BYTES]);

/* ---- submission.rs ---- */

#define AGXW_G17_CHANNEL_STATE_RESET_SIZE 0xc0u

/* M5ChannelStateResetValues */
struct agxw_g17_channel_state_reset_values
{
    uint64_t uncached_state;
    uint64_t command_pointer_ring;
    uint64_t gpu_va_10;
    uint32_t word_48;
    uint64_t gpu_va_9c;
};

/* encode_m5_25g76_channel_state_reset */
void agxw_g17_encode_channel_state_reset(const struct agxw_g17_channel_state_reset_values *values,
                                         uint8_t out[AGXW_G17_CHANNEL_STATE_RESET_SIZE]);

/* G17PRenderOrder (a plain value; no encoder). */
struct agxw_g17_render_order
{
    uint64_t sequence;
    uint8_t has_wait_through;
    uint64_t wait_through;
};

/* ---- completion.rs ---- */

#define AGXW_G17_MAX_GRAPHICS_GENERATION UINT32_C(0x00ffffff)
#define AGXW_G17_GRAPHICS_POINTER_COUNT UINT32_C(0x500)
/* In a queue's pointer block, beside consumer +0, +0x30 and producer +0x40: where
 * the firmware restarts the queue after a GPU reset. */
#define AGXW_G17_POINTER_RECOVERY_TARGET 0x50u

/* (1 + 3g) % 0x500. Kernel Rust with overflow checks panics for
 * g >= 0x55555555; this wraps like a release build. */
uint32_t agxw_g17_graphics_pointer_head(uint32_t generation);

/* M5GraphicsCompletion; `signalled` is the u128 as little-endian words
 * (signalled[0] holds bits 0..63). */
struct agxw_g17_graphics_completion
{
    uint32_t submitted;
    uint32_t completed;
    uint32_t linked;
    uint64_t list[2];
    uint32_t stamps[2];
    uint64_t signalled[2];
};

/* M5ComputeCompletion */
struct agxw_g17_compute_completion
{
    uint32_t submitted;
    uint32_t completed;
    uint32_t linked;
    uint64_t list[2];
    uint32_t stamp;
    uint64_t signalled[2];
};

/* M5GraphicsCompletion::pair_complete_at and M5ComputeCompletion::complete_at;
 * 1 = true, 0 = false. */
int agxw_g17_graphics_pair_complete_at(const struct agxw_g17_graphics_completion *completion,
                                       uint64_t list_address, uint32_t stamp);
int agxw_g17_compute_complete_at(const struct agxw_g17_compute_completion *completion,
                                 uint64_t list_address, uint8_t queue_id, uint32_t stamp);

/* ---- T8152 / G18G HAL400 extensions (g18/fw/render_command.rs) ---- */

#define AGXW_G18_CHANNEL_CONFIG_BYTES 0x98u
#define AGXW_G18_CHANNEL_STATE_RESET_SIZE 0x80u

struct agxw_g18_channel_config
{
    uint64_t ring_low;
    uint64_t ring_high;
    uint16_t queue_id;
    uint8_t install;
    uint32_t priority;
    uint32_t data_master;
    uint8_t state_update_flag;
    uint64_t state_update;
    uint32_t context_id;
    uint64_t uma_state;
    uint8_t has_uma_generation;
    uint64_t uma_generation;
    uint32_t uma_slot;
    uint64_t channel_control;
    uint8_t update_scheduler;
    uint32_t scheduler_index;
    uint32_t pid;
    uint32_t sub_priority;
    uint8_t update_context;
    uint8_t gart_flag;
    uint8_t extension_flag;
    uint64_t extension;
    uint8_t has_parameter_buffer;
    struct agxw_g17_parameter_buffer_event parameter_buffer;
};

int agxw_g18_encode_channel_config(const struct agxw_g18_channel_config *p,
                                   uint8_t out[AGXW_G18_CHANNEL_CONFIG_BYTES]);

struct agxw_g18_channel_state_reset_values
{
    uint64_t uncached_state;
    uint64_t command_pointer_ring;
    uint64_t gpu_va_10;
    uint32_t word_44;
    uint64_t channel_control;
};

void agxw_g18_encode_channel_state_reset(const struct agxw_g18_channel_state_reset_values *values,
                                         uint8_t out[AGXW_G18_CHANNEL_STATE_RESET_SIZE]);

#endif
