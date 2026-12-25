/* SPDX-License-Identifier: MIT */
#ifndef AGXW_G18_COMPUTE_H
#define AGXW_G18_COMPUTE_H
/*
 * T8152 / G18G (26A428 / 26B123) HAL400 compute command serializer (0x1020 bytes).
 *
 * WDK-free C11 port of public Linux drivers/gpu/drm/asahi/g18/fw/compute.rs
 * and compute_memory.rs (GPL-2.0-only OR MIT, MIT option used).
 */
#include <stddef.h>
#include <stdint.h>

#if defined(__cplusplus)
extern "C" {
#endif

#define AGXW_G18_COMPUTE_COMMAND_BYTES 0x1020u
#define AGXW_G18_COMPUTE_PREEMPT_BYTES 0xc000u /* 48 KiB driver-arena preempt */

struct agxw_g18_compute_register_inputs {
    uint64_t command_gpu;
    uint64_t program[6]; /* 0x1a510, 0x1a420, 0x1a4d0, 0x1a4d8, 0x1a4e0, 0x1a4e8 */
    uint64_t aliases[6]; /* 0x1a079, 0x1a081, 0x1a049, 0x1a051, 0x1a0a9, 0x1a0b1 */
    uint64_t d550;
    uint64_t d558;
    uint64_t d548;
    uint64_t d5a8;
    uint64_t d5b0;
    uint8_t d540;
    uint8_t d5d8;
    uint8_t d5d9;
    uint8_t d62a; /* DRM_ASAHI_COMPUTE_USES_TEXTURE_STATE -> 0x1a458 = 0x14c08a60 */
    uint8_t d62b;
    uint8_t d420;
    uint32_t d418;
    uint32_t d774;
    uint32_t d5c0;
    uint32_t d5c4;
    uint32_t d5c8;
    uint32_t d50c;
    uint32_t d510;
    uint32_t d514;
    uint32_t d630;
    uint32_t context_id;
    uint32_t pool_slot;
    uint64_t sma_units;
    uint64_t operands[2];
    uint64_t support_control;
    uint32_t clusters;
    uint32_t cluster_width;
    uint8_t a6b7;
    uint8_t a6b9;
    uint8_t a6d0;
    uint32_t a758;
    uint64_t a10aac;
    uint64_t a10ab4;
    uint32_t a10aec;
    uint8_t a10af0;
    uint32_t a10af4;
    uint8_t a10b04;
    uint32_t a10b08;
    uint32_t a10b18;
    uint8_t policy54;
    uint8_t policy2c;
};

struct agxw_g18_compute_completion_state {
    uint32_t stamp;
    uint32_t index;
    uint32_t entries;
    uint64_t generation;
    uint64_t base;
};

struct agxw_g18_compute_command_inputs {
    uint64_t sequence;
    struct agxw_g18_compute_completion_state completion;
    uint64_t stamp_addresses[2];
    uint32_t channel_ordinal;
    uint8_t has_wait;
    uint64_t d100;
    uint32_t d150;
    uint64_t d158;
    uint64_t d198;
    uint64_t d1b0;
    uint64_t d1b8;
    uint64_t d488;
    uint64_t d490;
    uint64_t d498;
    uint64_t d4a0;
    uint64_t d4a8;
    uint32_t d4b0;
    uint64_t d4b8;
    uint32_t d4c0;
    uint32_t d4d0;
    uint64_t d4e0;
    uint8_t d508;
    uint64_t d518;
    uint32_t d520;
    uint32_t d524;
    uint8_t d628;
    uint8_t d629;
    uint8_t d770;
    uint64_t d778;
    uint64_t d780;
    uint64_t d788;
    uint64_t d790;
    uint64_t d7b8; /* uma_pool_state FW VA -> +0xfac */
    uint8_t d7d4;
    uint8_t d8b0;
    uint64_t extra_addresses[4];
    uint8_t extra_policy;
};

struct agxw_g18_compute_register_summary {
    uint64_t main_gpu;
    uint16_t main_count;
    uint16_t total_main_count;
    uint64_t secondary_gpu;
    uint16_t secondary_count;
};

int agxw_g18_compute_completion(const struct agxw_g18_compute_completion_state *p,
                                uint64_t *out);

int agxw_g18_encode_compute_registers(uint8_t out[AGXW_G18_COMPUTE_COMMAND_BYTES],
                                      const struct agxw_g18_compute_register_inputs *p,
                                      struct agxw_g18_compute_register_summary *summary);

int agxw_g18_encode_compute_command(uint8_t out[AGXW_G18_COMPUTE_COMMAND_BYTES],
                                    const struct agxw_g18_compute_command_inputs *p,
                                    const struct agxw_g18_compute_register_inputs *registers,
                                    struct agxw_g18_compute_register_summary *summary);

/* Topology-derived per-operand working memory size (compute_memory.rs):
 * align_1k((width + 10*clusters - 10)*0x1800 + clusters*64). J873 (2x6) -> 0x18400. */
uint64_t agxw_g18_compute_operand_bytes(uint32_t clusters, uint32_t cluster_width);

#if defined(__cplusplus)
}
#endif
#endif /* AGXW_G18_COMPUTE_H */
