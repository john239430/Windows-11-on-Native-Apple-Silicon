/* SPDX-License-Identifier: MIT */
#ifndef AGXW_G14_V27_2_BOOT_H
#define AGXW_G14_V27_2_BOOT_H
/*
 * J313 (T8103, Apple M1 G13G, macOS 27.2.1 / 26B131 / RTKit v12)
 * single-ASC GPU firmware startup and runtime transport, polled and WDK-free.
 *
 * Implements Linux's hardware-verified g14_v27_2 (26B131) firmware protocol:
 *   - PMGR ps_pmp/ps_gfx active + auto-PM clear
 *   - 39-bit IAS / 40-bit OAS UAT + shared_l2 mirroring + Dekker handoff
 *   - RTKit v12 boot (COPROC_PLACES_BUFFERS, EP 0x20 & 0x21)
 *   - 27.2 RootV27_2, 34-entry channel directory, T8103 60-slot MMIO table,
 *     7-state OPP table, T8103 controller/globals/control/power records
 *   - Persistent TA/FS/CP queues, 48-slot double-buffered command pool,
 *     boot compute job retirement, GrowTVB replies, and 4-phase recovery.
 */
#include <stddef.h>
#include <stdint.h>
#include "agxw_agx3_boot.h"
#include "agxw_g14_v27_2_abi.h"
#include "agxw_g15_boot.h"

#if defined(__cplusplus)
extern "C" {
#endif

struct agxw_g14v27_fw_obj {
    struct agxw_g17_buffer buf;
    uint64_t va;
    uint32_t size;
    uint32_t prot_class;
};

/* Persistent firmware DmQueue (0=TA, 1=FS, 2=CP). */
struct agxw_g14v27_dm_queue {
    struct agxw_g14v27_fw_obj queue;     /* 0x2cc0 B */
    struct agxw_g14v27_fw_obj positions; /* 0x2860 B */
    struct agxw_g14v27_fw_obj pointers;  /* 0x2860 B */
    struct agxw_g14v27_fw_obj scheduler; /* 0x40 B */
    struct agxw_g14v27_fw_obj qstamps;   /* 0x18 B */
    uint64_t engine_state_va;            /* directory +0x254/+0x25c/+0x264 */
    uint32_t event_slot;                 /* stamp slot in stamps/fw_stamps arrays */
    uint32_t submit_ring;                /* 0=TA, 1=FS, 8=CP */
    uint32_t priority;                   /* 0=render, 2=compute */
    uint32_t head;                       /* host queue position cursor (mod 0x500) */
    uint32_t stamp_cur;                  /* last allocated stamp (step 0x100) */
    uint8_t announced;                   /* 0 -> first=1 on submit, then 0 */
    uint8_t pad[3];
};

/* 48-slot double-buffered command pool (Linux v27_2.rs CommandPool). */
struct agxw_g14v27_cmd_pool {
    struct agxw_g14v27_fw_obj commands; /* 2 * 48 * 0x1000 = 384 KiB */
    struct agxw_g14v27_fw_obj streams;  /* 48 * 0x400 = 48 KiB */
    struct agxw_g14v27_fw_obj tracking; /* 48 * 0x100 = 12 KiB */
    struct agxw_g14v27_fw_obj cursors;  /* 48 * 0x40  = 3 KiB */
    struct agxw_g14v27_fw_obj stamps;   /* 48 * 0x80  = 6 KiB */
    struct agxw_g14v27_fw_obj render_ts; /* 16 KiB in timestamp aperture */
    uint64_t published_mask;            /* bit i = which buffer (0/1) last published */
    uint64_t busy_mask;                 /* bit i = slot holds an in-flight command */
    uint64_t unacked_mask;              /* bit i = retired, cursor awaits tracking+0xc */
    uint32_t next_slot;
    uint32_t skipped;
};

/* GrowTVB callback registered by agxw_g14_v27_2_job when open. */
typedef int (*agxw_g14v27_grow_fn)(void *ctx, uint32_t vm_slot, uint32_t buffer_slot);

/* VA arena selectors for agxw_g14_v27_2_boot_alloc_fw(). */
#define G14V27_ARENA_PRIV 0u
#define G14V27_ARENA_SHARED 1u
#define G14V27_ARENA_SHARED_RO 2u
#define G14V27_ARENA_GPU 3u
#define G14V27_ARENA_TIMESTAMP 4u

/* Per-boot G13/G14 27.2 runtime state stored in boot->g14. */
struct agxw_g14v27_boot_state {
    struct agxw_g17_buffer self_buf;
    const struct agxw_g14v27_chip_spec *chip;
    struct agxw_kernel_uat_page shadow_upper;

    /* Bump VA allocators per kernel half arena. */
    uint64_t va_priv;
    uint64_t va_shared;
    uint64_t va_shared_ro;
    uint64_t va_gpu;
    uint64_t va_ts;
    uint64_t va_mmio;

    /* Root & top-level 27.2 objects. */
    struct agxw_g14v27_fw_obj root;
    struct agxw_g14v27_fw_obj directory;
    struct agxw_g14v27_fw_obj hardware;
    struct agxw_g14v27_fw_obj controller;
    struct agxw_g14v27_fw_obj globals;
    struct agxw_g14v27_fw_obj control;
    struct agxw_g14v27_fw_obj power;
    struct agxw_g14v27_fw_obj status;
    struct agxw_g14v27_fw_obj extra;
    struct agxw_g14v27_fw_obj boot_page;
    struct agxw_g14v27_fw_obj ids;
    struct agxw_g14v27_fw_obj flush_ring;
    struct agxw_g14v27_fw_obj log_payloads;
    struct agxw_g14v27_fw_obj bufmgr_ctl;
    struct agxw_g14v27_fw_obj pb_desc; /* G14X GPU-accessible PB descriptor page (dir+0x2d0/+0x2d8) */
    struct agxw_g14v27_fw_obj gpu_anchor;

    /* 5 directory engine records: 0x10, 0x254(TA), 0x25c(FS), 0x264(CP), 0x26c(recov). */
    struct agxw_g14v27_fw_obj dir_records[5];

    /* 34 channel buffers (even=state, odd=ring). */
    struct agxw_g14v27_fw_obj channels[G14V27_CHANNEL_COUNT];

    /* Stamp arrays (128 slots x 64 bytes each, matching Linux event.rs). */
    struct agxw_g14v27_fw_obj stamps;
    struct agxw_g14v27_fw_obj fw_stamps;

    /* Persistent queues (0=TA, 1=FS, 2=CP) and 48-slot command pool. */
    struct agxw_g14v27_dm_queue queues[3];
    struct agxw_g14v27_cmd_pool pool;

    /* Boot compute job buffers (ctx 0 client page + boot cmd/stream/tracking/cursor/ts). */
    struct agxw_g14v27_fw_obj boot_client;
    struct agxw_g14v27_fw_obj boot_cmd;
    struct agxw_g14v27_fw_obj boot_stream;
    struct agxw_g14v27_fw_obj boot_tracking;
    struct agxw_g14v27_fw_obj boot_cursor;
    struct agxw_g14v27_fw_obj boot_ts;

    /* Cached hardware identity (read dynamically from SGX ID regs). */
    uint32_t gpu_rev_id;
    uint32_t num_dies;
    uint32_t num_clusters;
    uint32_t num_cores;
    uint32_t total_active_cores;
    uint32_t core_mask_0;
    uint32_t core_mask_1;
    uint32_t core_mask_2;
    uint32_t id_unk18;
    uint32_t id_clusters;
    uint64_t sram_va;

    /* Runtime tracking & telemetry. */
    uint32_t pstate_ceiling; /* current Globals ceiling (100..600) */
    uint32_t stage_events;
    uint32_t compute_events;
    uint32_t recovery_events;
    uint32_t error_events;
    uint32_t grow_events;
    uint32_t last_error_words[18];
    uint64_t fault_info_reg;
    uint64_t fault_addr;
    uint32_t fender_state;
    uint32_t pad0;
    uint64_t diag_words[8];

    /* Recovery tracking. */
    uint64_t last_recovery_gen;
    uint32_t recoveries_succeeded;
    uint32_t recoveries_failed;
    uint8_t has_fault_snapshot;
    uint8_t halted;
    uint8_t boot_ready;
    uint8_t has_pmgr_window;

    /* Optional GrowTVB handler owned by active job. */
    agxw_g14v27_grow_fn grow_fn;
    void *grow_ctx;

    /* Shared recovery diagnostic record (reuses AgxwG15RecoverDiag layout). */
    struct agxw_g15_recover_diag recover_diag;
};

/* ---- Primary boot/runtime API (dispatched by agxw_agx3_boot.c) --------------------- */

int agxw_g14_v27_2_boot_run(struct agxw_g17_boot *b, const struct agxw_g17_boot_ops *ops,
                            const struct agxw_g17_boot_config *config);
int agxw_g14_v27_2_boot_poll(struct agxw_g17_boot *b);
int agxw_g14_v27_2_boot_reports_pending(struct agxw_g17_boot *b);
int agxw_g14_v27_2_boot_reports_need_wake(struct agxw_g17_boot *b);
int agxw_g14_v27_2_boot_send_control(struct agxw_g17_boot *b, uint32_t role, uint64_t payload);
int agxw_g14_v27_2_boot_publish_context(struct agxw_g17_boot *b, uint32_t ctx, uint64_t ttb0,
                                        uint64_t ttb1);
int agxw_g14_v27_2_boot_replace_context(struct agxw_g17_boot *b, uint32_t ctx, uint64_t ttb0,
                                        uint64_t ttb1);
int agxw_g14_v27_2_boot_redirect_context(struct agxw_g17_boot *b, uint32_t ctx, uint64_t ttb0,
                                         uint64_t ttb1);
void agxw_g14_v27_2_boot_fault(struct agxw_g17_boot *b, int status, uint64_t detail);
int agxw_g14_v27_2_boot_stop_retained(struct agxw_g17_boot *b);
int agxw_g14_v27_2_boot_gpu_off(struct agxw_g17_boot *b, struct agxw_g17_gpu_off_result *out);
int agxw_g14_v27_2_boot_set_effort(struct agxw_g17_boot *b, uint32_t effort);
int agxw_g14_v27_2_boot_read_perf(const struct agxw_g17_boot *b,
                                  struct agxw_g17_perf_snapshot *out);
void agxw_g14_v27_2_boot_read_stopped(struct agxw_g17_boot *b,
                                      struct agxw_g17_stopped_regs *out);
void agxw_g14_v27_2_boot_read_live(struct agxw_g17_boot *b, struct agxw_g17_stopped_regs *out);
void agxw_g14_v27_2_boot_copy_xray(const struct agxw_g17_boot *b, uint8_t *dst, size_t dst_cap);

/* ---- Job & recovery helpers (used by agxw_g14_v27_2_job.c and UnifiedRender) ------- */

int agxw_g14_v27_2_boot_alloc_fw(struct agxw_g17_boot *b, uint32_t arena, uint32_t bytes,
                                 uint32_t prot_class, struct agxw_g14v27_fw_obj *out);
int agxw_g14_v27_2_boot_mirror_l2(struct agxw_g17_boot *b);
uint64_t agxw_g14_v27_2_boot_stamp_va(const struct agxw_g14v27_boot_state *s, uint32_t slot);
uint64_t agxw_g14_v27_2_boot_fw_stamp_va(const struct agxw_g14v27_boot_state *s, uint32_t slot);
uint32_t agxw_g14_v27_2_boot_read_stamp(const struct agxw_g17_boot *b, uint32_t slot);
uint32_t agxw_g14_v27_2_boot_read_fw_stamp(const struct agxw_g17_boot *b, uint32_t slot);
void agxw_g14_v27_2_boot_set_grow_cb(struct agxw_g17_boot *b, agxw_g14v27_grow_fn fn, void *ctx);

/* Queue publication & progress (dm: 0=TA, 1=FS, 2=CP). */
int agxw_g14_v27_2_boot_stage_and_publish(struct agxw_g17_boot *b, uint32_t dm,
                                          const uint64_t *cmd_vas, uint32_t count,
                                          uint32_t *out_target);
int agxw_g14_v27_2_boot_kick_dm(struct agxw_g17_boot *b, uint32_t dm);
int agxw_g14_v27_2_boot_dm_retired(const struct agxw_g17_boot *b, uint32_t dm, uint32_t target);
void agxw_g14_v27_2_boot_dm_cursors(const struct agxw_g17_boot *b, uint32_t dm, uint32_t *retired,
                                    uint32_t *fetched, uint32_t *head);

/* 48-slot command pool helpers. */
void agxw_g14_v27_2_pool_acknowledge(struct agxw_g17_boot *b);
int agxw_g14_v27_2_pool_alloc_slots(struct agxw_g17_boot *b, uint32_t count, uint32_t out_slots[2]);
void agxw_g14_v27_2_pool_slot_views(struct agxw_g17_boot *b, uint32_t slot, uint8_t **cmd_cpu,
                                    uint64_t *cmd_va, uint8_t **stream_cpu, uint64_t *stream_va,
                                    uint64_t *tracking_va, uint64_t *ts_va);
void agxw_g14_v27_2_pool_flush_slot(struct agxw_g17_boot *b, uint32_t slot);
void agxw_g14_v27_2_pool_mark_published(struct agxw_g17_boot *b, uint32_t slot);
void agxw_g14_v27_2_pool_retire_slot(struct agxw_g17_boot *b, uint32_t slot);
void agxw_g14_v27_2_pool_read_ts(const struct agxw_g17_boot *b, uint32_t slot, uint64_t *start_out,
                                 uint64_t *end_out);

/* Recovery & diagnostics (parity with agxw_g15_boot.h). */
int agxw_g14_v27_2_boot_halted(struct agxw_g17_boot *b);
uint32_t agxw_g14_v27_2_boot_phase(const struct agxw_g17_boot *b);
int agxw_g14_v27_2_boot_has_fault_snapshot(const struct agxw_g17_boot *b);
uint64_t agxw_g14_v27_2_boot_fault_va(const struct agxw_g17_boot *b);
void agxw_g14_v27_2_boot_clear_fault_capture(struct agxw_g17_boot *b);
void agxw_g14_v27_2_boot_capture_fault_snapshot(struct agxw_g17_boot *b);
int agxw_g14_v27_2_boot_drain_recovery_rings(struct agxw_g17_boot *b);
int agxw_g14_v27_2_boot_recover(struct agxw_g17_boot *b, int has_inflight,
                                void (*on_phase1)(void *ctx, int stopped_tiler), void *ctx);
struct agxw_g15_recover_diag *agxw_g14_v27_2_boot_recover_diag(struct agxw_g17_boot *b);

/* Compute encoder shared between BootJob and runtime compute submission. */
struct agxw_g14v27_compute_desc {
    uint64_t cmd_va;
    uint64_t stream_va;
    uint64_t tracking_va;
    uint64_t timestamps_va;
    uint64_t queue_va;
    uint32_t slot;
    uint64_t stamp_va;
    uint64_t fw_stamp_va;
    uint64_t compute_state_va;
    uint32_t stamp_value;
    uint32_t context;
    uint64_t sequence;
    uint64_t cdm_base;
    uint64_t cdm_end;
    uint64_t usc_base;
    uint64_t preempt_va;
    uint64_t user_timestamps[2];
    uint32_t helper_binary;
    uint64_t helper_data;
    uint32_t helper_config;
    uint64_t sampler_heap;
    uint32_t sampler_count;
    uint32_t preempt1_size; /* 0 -> G14V27_COMPUTE_PREEMPT1_SIZE */
    uint32_t is_g14x;       /* 0 = COMPUTE_G14G, 1 = COMPUTE_G14X */
};

int agxw_g14_v27_2_encode_compute(uint8_t *cmd, size_t cmd_len, uint8_t *stream, size_t stream_len,
                                  const struct agxw_g14v27_compute_desc *c);

#if defined(__cplusplus)
}
#endif
#endif /* AGXW_G14_V27_2_BOOT_H */
