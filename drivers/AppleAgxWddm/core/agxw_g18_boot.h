/* SPDX-License-Identifier: MIT */
#ifndef AGXW_G18_BOOT_H
#define AGXW_G18_BOOT_H
/*
 * J804 / J873 (T8152, M6, G18G, 26A428 & 26B123, RTKit 3514.0.15)
 * dual-ASC (GFX + GFX1) ASCWrap-v8 / Post-Office GPU firmware startup,
 * runtime transport, TVB grow handling, and same-boot recovery.
 * WDK-free and polled.
 *
 * Clean-room C11 port of public aurora-silicon/linux
 * drivers/gpu/drm/asahi/g18/{boot/mod.rs,boot/recovery.rs,initdata/mod.rs,regs.rs}
 * (GPL-2.0-only OR MIT, MIT option used).
 */
#include <stddef.h>
#include <stdint.h>
#include "agxw_agx3_boot.h"
#include "agxw_g18_generated.h"

#if defined(__cplusplus)
extern "C" {
#endif

/* Fixed T8152 (J804 / J873) hardware addresses (public t8152-j873-gpu.dtsi
 * and live 27.2 J804 ADT). */
#define AGXW_G18_SGX_BASE UINT64_C(0x580000000)
#define AGXW_G18_SGX_SIZE UINT64_C(0x1000000)
#define AGXW_G18_GFX_WRAPPER_BASE UINT64_C(0x582600000)
#define AGXW_G18_GFX1_WRAPPER_BASE UINT64_C(0x582e00000)
#define AGXW_G18_WRAPPER_SIZE UINT64_C(0x74000)
#define AGXW_G18_MBOX_GFX_BASE UINT64_C(0x316020100)
#define AGXW_G18_MBOX_GFX1_BASE UINT64_C(0x316020200)
#define AGXW_G18_MBOX_SIZE UINT64_C(0x80)
#define AGXW_G18_PSD_SGX_BASE UINT64_C(0x303a10300)
#define AGXW_G18_PSD_GFX_BASE UINT64_C(0x303a15100)
#define AGXW_G18_PSD_GFX1_BASE UINT64_C(0x303a15200)
#define AGXW_G18_PSD_SIZE UINT64_C(0x100)

/* G18G firmware segment sizes (public 26A428/26B123 & 26C60/26C62 T8152). */
#define AGXW_G18_DATA_SIZE_GFX UINT64_C(0xbc000)
#define AGXW_G18_DATA_SIZE_GFX_26C62 UINT64_C(0xc0000)
#define AGXW_G18_DATA_SIZE_GFX1 UINT64_C(0xbc000)

/* G18G fixed kernel VA map (g18/address_map.rs). */
#define AGXW_G18_KERNEL_BASE UINT64_C(0xfffffc2000000000)
#define AGXW_G18_COMPACT_BIAS UINT64_C(0x1000000000)
#define AGXW_G18_PB_TABLE_VA (AGXW_G18_KERNEL_BASE + UINT64_C(0x015e0000))
#define AGXW_G18_UMA_TABLE_VA (AGXW_G18_KERNEL_BASE + UINT64_C(0x015e8000))
#define AGXW_G18_DYNAMIC_HIGH_START (AGXW_G18_KERNEL_BASE + UINT64_C(0x01688000))
#define AGXW_G18_DYNAMIC_HIGH_END (AGXW_G18_KERNEL_BASE + UINT64_C(0x10000000))

/* G18G doorbells on EP 0x21. */
#define AGXW_G18_DOORBELL_WORK_CL2 UINT64_C(0x008300000000000a)
#define AGXW_G18_DOORBELL_IDLE_WAKE UINT64_C(0x0084000000000011)
#define AGXW_G18_DOORBELL_HOST_RECOVER UINT64_C(0x0086000000000000)
#define AGXW_G18_DOORBELL_POWER_END UINT64_C(0x0089000000000000)

#define AGXW_G18_TVB_GROW_QUEUE 4u

struct agxw_g18_tvb_grow_request {
    uint32_t vm_slot;
    uint32_t buffer_slot;
    uint32_t counter;
    uint32_t subpipe;
    uint64_t halt_count;
};

struct agxw_g18_recovery_word {
    uint64_t epoch;
    uint32_t state;
    uint32_t host;
};

struct agxw_g18_recovery_cause {
    uint32_t emitted;
    uint32_t source_count;
    uint32_t command;
    uint32_t reason;
    uint64_t detail;
    uint64_t slot_mask;
    uint32_t valid_entries;
    uint32_t request[26];
};

struct agxw_g18_boot_state {
    struct agxw_g17_buffer self_buf;
    struct agxw_g17_buffer objects[AGXW_G18_OBJECT_COUNT];
    const struct agxw_g18_profile_layout *layout;
    uint32_t is_26a428;
    uint32_t is_26c62;
    uint32_t psd_before[3];
    uint32_t psd_after[3];
    uint32_t control_published;
    uint32_t cl2_producer;
    uint32_t report_counts[2][2];
    uint32_t recovery_events;
    uint32_t recoveries_ok;
    uint32_t recoveries_failed;
    uint64_t last_recovery_epoch;
    struct agxw_g18_recovery_cause last_cause;
    /* Stats ring telemetry snapshots (GFX1). */
    uint32_t stats_pstate;
    uint32_t stats_power_mw;
    uint32_t stats_temp_raw;
    uint32_t stats_samples;
    /* Pending TVB grow requests drained from role 0 ch0 (event type 6). */
    struct agxw_g18_tvb_grow_request tvb_queue[AGXW_G18_TVB_GROW_QUEUE];
    uint32_t tvb_count;
    /* Dynamic FW VA allocator bump cursor in [DYNAMIC_HIGH_START, DYNAMIC_HIGH_END). */
    uint64_t dynamic_next;
};

/* Core boot lifecycle (dispatched from agxw_agx3_boot.c when config.is_g18g != 0). */
int agxw_g18_boot_run(struct agxw_g17_boot *b, const struct agxw_g17_boot_ops *ops,
                      const struct agxw_g17_boot_config *config);
int agxw_g18_boot_poll(struct agxw_g17_boot *b);
int agxw_g18_boot_reports_pending(struct agxw_g17_boot *b);
int agxw_g18_boot_reports_need_wake(struct agxw_g17_boot *b);
int agxw_g18_boot_send_control(struct agxw_g17_boot *b, uint32_t role, uint64_t payload);
int agxw_g18_boot_publish_context(struct agxw_g17_boot *b, uint32_t ctx, uint64_t ttb0,
                                  uint64_t ttb1);
int agxw_g18_boot_replace_context(struct agxw_g17_boot *b, uint32_t ctx, uint64_t ttb0,
                                  uint64_t ttb1);
int agxw_g18_boot_redirect_context(struct agxw_g17_boot *b, uint32_t ctx, uint64_t ttb0,
                                   uint64_t ttb1);
void agxw_g18_boot_fault(struct agxw_g17_boot *b, int status, uint64_t detail);
int agxw_g18_boot_stop_retained(struct agxw_g17_boot *b);
int agxw_g18_boot_gpu_off(struct agxw_g17_boot *b, struct agxw_g17_gpu_off_result *out);
int agxw_g18_boot_set_effort(struct agxw_g17_boot *b, uint32_t effort);
int agxw_g18_boot_read_perf(const struct agxw_g17_boot *b, struct agxw_g17_perf_snapshot *out);
void agxw_g18_boot_read_stopped(struct agxw_g17_boot *b, struct agxw_g17_stopped_regs *out);
void agxw_g18_boot_read_live(struct agxw_g17_boot *b, struct agxw_g17_stopped_regs *out);

/* Helpers for agxw_g18_job.c */
struct agxw_g18_boot_state *agxw_g18_state(struct agxw_g17_boot *b);
const struct agxw_g18_boot_state *agxw_g18_state_const(const struct agxw_g17_boot *b);
uint8_t *agxw_g18_pb_table_cpu(struct agxw_g17_boot *b);
uint8_t *agxw_g18_uma_table_cpu(struct agxw_g17_boot *b);
int agxw_g18_boot_cl2_counters(struct agxw_g17_boot *b, uint32_t out[3]);
int agxw_g18_boot_publish_cl2_records(struct agxw_g17_boot *b, const uint8_t records[][24],
                                      uint32_t count, uint32_t *out_producer);
int agxw_g18_boot_take_tvb_grow(struct agxw_g17_boot *b, struct agxw_g18_tvb_grow_request *out);
int agxw_g18_boot_reply_tvb_grow(struct agxw_g17_boot *b,
                                 const struct agxw_g18_tvb_grow_request *req, int grew);
int agxw_g18_boot_recovery_word(struct agxw_g17_boot *b, struct agxw_g18_recovery_word *out);
int agxw_g18_boot_publish_queue_progress(struct agxw_g17_boot *b, uint32_t qid, uint32_t valid,
                                         uint64_t stamp);
int agxw_g18_boot_recover(struct agxw_g17_boot *b, int request_host,
                          void (*on_halted)(void *ctx), void *ctx);

#if defined(__cplusplus)
}
#endif
#endif /* AGXW_G18_BOOT_H */
