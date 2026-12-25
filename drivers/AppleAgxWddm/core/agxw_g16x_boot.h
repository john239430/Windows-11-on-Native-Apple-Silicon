/* SPDX-License-Identifier: MIT */
#ifndef AGXW_G16X_BOOT_H
#define AGXW_G16X_BOOT_H
/*
 * T6040 (M4 Pro, G16S) and T6041 (M4 Max, G16C) single-ASC merged-root
 * 26B123 GPU firmware startup, runtime transport, KSM queue registration,
 * TVB grow handling, and recovery handshake. WDK-free and polled.
 *
 * Clean-room C11 port of public aurora-silicon/linux
 * drivers/gpu/drm/asahi/g17/{mod.rs,initdata.rs,initdata/v26b123.rs,
 * fw/initdata.rs,fw/initdata/v26b123.rs,fw/channels.rs,fw/variant.rs,port.rs},
 * hw/{t6040.rs,t6041.rs,t604x.rs,t8140.rs}, regs.rs
 * (GPL-2.0-only OR MIT, MIT option used).
 */
#include <stddef.h>
#include <stdint.h>
#include "agxw_agx3_boot.h"

#if defined(__cplusplus)
extern "C" {
#endif

/* Fixed T6040/T6041 kernel VA map (hw/t8140.rs, hw/t604x.rs). */
#define AGXW_G16X_KERNEL_BASE UINT64_C(0xfffffc2000000000)
#define AGXW_G16X_MMIO_APERTURE UINT64_C(0xfffffc2180000000)
#define AGXW_G16X_COMPACT_BIAS UINT64_C(0x1000000000)

#define AGXW_G16X_PB_DESC_VA (AGXW_G16X_KERNEL_BASE + UINT64_C(0x015e0000))
#define AGXW_G16X_PAGE_POOL_DESC_VA (AGXW_G16X_KERNEL_BASE + UINT64_C(0x015e8000))
#define AGXW_G16X_PB_DESC_LOW_VA UINT64_C(0x7001838000)
#define AGXW_G16X_PAGE_POOL_DESC_LOW_VA UINT64_C(0x7001840000)
#define AGXW_G16X_PM_METRICS_LOW_VA UINT64_C(0x1000080000)
#define AGXW_G16X_PM_METRICS_SIZE UINT64_C(0x8000)

#define AGXW_G16X_DYNAMIC_HIGH_START (AGXW_G16X_KERNEL_BASE + UINT64_C(0x01684000))
#define AGXW_G16X_DYNAMIC_HIGH_END AGXW_G16X_MMIO_APERTURE

/* Single-ASC merged-root 26B123 private cluster offsets (g17/fw/initdata.rs). */
#define AGXW_G16X_CLUSTER_SIZE 0x178000u
#define AGXW_G16X_STATUS_B_OFF 0x340u
#define AGXW_G16X_STATUS_A_OFF 0xee40u
#define AGXW_G16X_SECONDARY_CFG_OFF 0x177400u

/* Bundle offsets (g17/fw/initdata.rs::bundle). */
#define AGXW_G16X_BUNDLE_SIZE 0x28000u
#define AGXW_G16X_BUNDLE_WORK_RINGS 0xc5c0u
#define AGXW_G16X_BUNDLE_WORK_RING_SIZE 0x1800u
#define AGXW_G16X_BUNDLE_MAIN_CONFIG 0x1e5c0u
#define AGXW_G16X_MAIN_CONTROL_RING 0x4c0u

/* Region C 26B123 live field offsets (+4 shift after +0x38). */
#define AGXW_G16X_REGION_C_EFFORT_OFF 0xe8u
#define AGXW_G16X_REGION_C_EFFORT_ZERO_OFF 0xecu
#define AGXW_G16X_REGION_C_POWER_TALLY_OFF 0xe55u

/* PrimaryStatusB recovery offsets relative to STATUS_B_OFF. */
#define AGXW_G16X_STATB_FWCTL_STATE 0x48e0u
#define AGXW_G16X_STATB_FWCTL_RING 0x48e8u
#define AGXW_G16X_STATB_RECOVERY_SLOT_MASK 0x48d8u
#define AGXW_G16X_STATB_RECOVERY_EPOCH 0x48f0u
#define AGXW_G16X_STATB_RECOVERY_STATE 0x4900u
#define AGXW_G16X_STATB_HOST_RECOVERY 0x4910u

/* TVB grow queue capacity. */
#define AGXW_G16X_TVB_GROW_QUEUE 4u

/* Work engines (DataMaster). */
#define AGXW_G16X_DM_TILING 0u
#define AGXW_G16X_DM_FRAGMENT 1u
#define AGXW_G16X_DM_COMPUTE 2u

struct agxw_g16x_tvb_grow_request {
    int32_t vm_slot;
    uint32_t buffer_slot;
    uint32_t counter;
    uint32_t subpipe;
    uint64_t halt_count;
};

struct agxw_g16x_boot_state {
    struct agxw_g17_buffer self_buf;

    /* Core 26B123 firmware-visible objects. */
    struct agxw_g17_buffer roots;
    struct agxw_g17_buffer cluster;
    struct agxw_g17_buffer bundle;
    struct agxw_g17_buffer hardware;
    struct agxw_g17_buffer power;
    struct agxw_g17_buffer region_a;
    struct agxw_g17_buffer region_c;
    struct agxw_g17_buffer power_state;
    struct agxw_g17_buffer aon;
    struct agxw_g17_buffer auxiliary;
    struct agxw_g17_buffer qos;
    struct agxw_g17_buffer fwctl;
    struct agxw_g17_buffer zero_page;
    struct agxw_g17_buffer pb_desc;
    struct agxw_g17_buffer page_pool_desc;
    struct agxw_g17_buffer index_table;
    struct agxw_g17_buffer completion_rings[2];
    struct agxw_g17_buffer views[5];
    struct agxw_g17_buffer firmware_area;
    struct agxw_g17_buffer pm_metrics;
    struct agxw_g17_buffer stamps[2];

    uint64_t roots_va;
    uint64_t cluster_va;
    uint64_t bundle_va;
    uint64_t hardware_va;
    uint64_t power_va;
    uint64_t region_a_va;
    uint64_t region_c_va;
    uint64_t power_state_va;
    uint64_t aon_va;
    uint64_t auxiliary_va;
    uint64_t qos_va;
    uint64_t fwctl_va;
    uint64_t zero_page_va;
    uint64_t index_table_va;
    uint64_t completion_high_va[2];
    uint64_t views_va[5];
    uint64_t firmware_area_va;
    uint64_t pm_metrics_fw_va;
    uint64_t stamps_va[2];

    /* Detected SoC topology. */
    uint32_t chip_id;        /* 0x6040 (M4 Pro) or 0x6041 (M4 Max) */
    uint32_t num_clusters;   /* 2 (T6040) or 4 (T6041) */
    uint32_t active_cores;   /* 16/20 (T6040) or 32/40 (T6041) */
    uint32_t ta_mode_1;      /* 1 on 40-core T6041, 0 on T6040 and 32-core T6041 */
    uint32_t max_power_mw;

    /* Ring producers / cursors. */
    uint32_t control_producer;
    uint32_t power_assert_tally;
    uint32_t work_producer[12];
    uint32_t event_consumer;
    uint32_t trace_consumer;
    uint32_t stats_consumer;

    /* Telemetry & recovery tracking. */
    uint32_t event_records;
    uint32_t channel_errors;
    uint32_t recovery_events;
    uint32_t recoveries_ok;
    uint32_t recoveries_failed;
    uint64_t last_recovery_epoch;
    uint32_t stats_pstate;
    uint32_t stats_power_mw;
    uint32_t stats_samples;
    uint32_t last_effort;

    /* Queued TVB grow requests drained from the event ring. */
    struct agxw_g16x_tvb_grow_request tvb_queue[AGXW_G16X_TVB_GROW_QUEUE];
    uint32_t tvb_count;

    /* Bump allocator inside [DYNAMIC_HIGH_START, DYNAMIC_HIGH_END). */
    uint64_t dynamic_next;
};

/* Core boot lifecycle (dispatched from agxw_agx3_boot.c when config.is_g16x != 0). */
int agxw_g16x_boot_run(struct agxw_g17_boot *b, const struct agxw_g17_boot_ops *ops,
                       const struct agxw_g17_boot_config *config);
int agxw_g16x_boot_poll(struct agxw_g17_boot *b);
int agxw_g16x_boot_reports_pending(struct agxw_g17_boot *b);
int agxw_g16x_boot_reports_need_wake(struct agxw_g17_boot *b);
int agxw_g16x_boot_send_control(struct agxw_g17_boot *b, uint32_t role, uint64_t payload);
int agxw_g16x_boot_publish_context(struct agxw_g17_boot *b, uint32_t ctx, uint64_t ttb0,
                                   uint64_t ttb1);
int agxw_g16x_boot_replace_context(struct agxw_g17_boot *b, uint32_t ctx, uint64_t ttb0,
                                   uint64_t ttb1);
int agxw_g16x_boot_redirect_context(struct agxw_g17_boot *b, uint32_t ctx, uint64_t ttb0,
                                    uint64_t ttb1);
void agxw_g16x_boot_fault(struct agxw_g17_boot *b, int status, uint64_t detail);
int agxw_g16x_boot_stop_retained(struct agxw_g17_boot *b);
int agxw_g16x_boot_gpu_off(struct agxw_g17_boot *b, struct agxw_g17_gpu_off_result *out);
int agxw_g16x_boot_set_effort(struct agxw_g17_boot *b, uint32_t effort);
int agxw_g16x_boot_read_perf(const struct agxw_g17_boot *b, struct agxw_g17_perf_snapshot *out);
void agxw_g16x_boot_read_stopped(struct agxw_g17_boot *b, struct agxw_g17_stopped_regs *out);
void agxw_g16x_boot_read_live(struct agxw_g17_boot *b, struct agxw_g17_stopped_regs *out);

/* Helpers for agxw_g16x_job.c */
struct agxw_g16x_boot_state *agxw_g16x_state(struct agxw_g17_boot *b);
const struct agxw_g16x_boot_state *agxw_g16x_state_const(const struct agxw_g17_boot *b);
int agxw_g16x_boot_alloc_high(struct agxw_g17_boot *b, uint64_t bytes, uint64_t *va_out);
int agxw_g16x_boot_register_ksm_queue(struct agxw_g17_boot *b, uint8_t qid, uint64_t ring_va,
                                      uint32_t data_master, uint8_t priority);
int agxw_g16x_boot_publish_work(struct agxw_g17_boot *b, uint32_t data_master, uint8_t priority,
                                uint64_t queue_va, uint8_t qid, uint16_t items_end, int first,
                                uint32_t *out_producer);
int agxw_g16x_boot_work_counters(struct agxw_g17_boot *b, uint32_t data_master, uint8_t priority,
                                 uint32_t out[3]);
int agxw_g16x_boot_take_tvb_grow(struct agxw_g17_boot *b, struct agxw_g16x_tvb_grow_request *out);
int agxw_g16x_boot_reply_tvb_grow(struct agxw_g17_boot *b,
                                  const struct agxw_g16x_tvb_grow_request *req, int grew);
int agxw_g16x_boot_recover(struct agxw_g17_boot *b, int request_host,
                           void (*on_halted)(void *ctx), void *ctx);

#if defined(__cplusplus)
}
#endif
#endif /* AGXW_G16X_BOOT_H */
