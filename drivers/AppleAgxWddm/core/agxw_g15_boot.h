/* SPDX-License-Identifier: MIT */
#ifndef AGXW_G15_BOOT_H
#define AGXW_G15_BOOT_H
/*
 * J516c (T6031, M3 Max, G15C, macOS 27.2 / 26B123 / RTKit-3514.41.1)
 * single-ASC GPU firmware startup and runtime transport, polled and WDK-free.
 *
 * Uses the exact T6031 G15C 26B123 firmware ABI verified on live J516c
 * hardware and public Linux asahi g15/g16 backends
 * (GPL-2.0-only OR MIT, MIT option used).
 */
#include <stddef.h>
#include <stdint.h>
#include "agxw_agx3_boot.h"

#if defined(__cplusplus)
extern "C" {
#endif

/*
 * Same-boot recovery evidence, persisted as registry REG_BINARY
 * AgxwG15RecoverDiag ('G15R'). One record, rewritten by every
 * agxw_g15_job_recover() attempt; the counters accumulate for the boot.
 * fail_step names the step that ended the newest attempt (0 = it succeeded):
 *   1 precheck (job/boot not running), 2 first phase handshake,
 *   3 mailbox/ring error while draining, 4 further-halt budget spent,
 *   5 a further phase handshake, 6 drain window (500 ms) expired,
 *   7 total recovery budget expired,
 *   0x11 the KMD's TTBAT retract failed after the core succeeded,
 *   0x12 the KMD never called the core (fail_status bits: 0 not running,
 *        1 boot faulted, 2 no job).
 * drained bits: 0..2 channel idle TA/FS/CP, 3..5 qstate READ == head TA/FS/CP,
 *   6..8 stamp at target TA/FS/CP (fw or user), 9 phase != 0.
 */
#define AGXW_G15_RECOVER_DIAG_MAGIC UINT32_C(0x52353147) /* 'G15R' */
#define AGXW_G15_RECOVER_DIAG_VERSION 1u
enum agxw_g15_recover_step {
    AGXW_G15_RECOVER_OK = 0,
    AGXW_G15_RECOVER_PRECHECK = 1,
    AGXW_G15_RECOVER_HANDSHAKE = 2,
    AGXW_G15_RECOVER_RINGS = 3,
    AGXW_G15_RECOVER_HALT_BUDGET = 4,
    AGXW_G15_RECOVER_REHANDSHAKE = 5,
    AGXW_G15_RECOVER_DRAIN_WINDOW = 6,
    AGXW_G15_RECOVER_TOTAL_BUDGET = 7,
    AGXW_G15_RECOVER_KMD_RETRACT = 0x11,
    AGXW_G15_RECOVER_KMD_PRECHECK = 0x12 /* boot not running/faulted or no job */
};
struct agxw_g15_recover_diag {
    uint32_t magic;
    uint32_t version;
    uint32_t size;
    uint32_t attempts;          /* agxw_g15_job_recover calls this boot */
    uint32_t succeeded;
    uint32_t failed;
    uint32_t fail_step;         /* newest attempt: enum agxw_g15_recover_step */
    int32_t fail_status;        /* newest attempt: boot/job status at that step */
    uint32_t phase_at_end;      /* FirmwareData phase when the attempt ended */
    uint32_t further_halts;     /* phase-1 halts answered after the first */
    uint32_t halt_budget;
    uint32_t drain_polls;
    uint32_t entry_order_count; /* WDDM-ordered commands in flight at entry */
    uint32_t entry_render_inflight;
    uint32_t entry_compute_inflight;
    uint32_t drained_bits;      /* see above, sampled when the attempt ended */
    uint32_t qread[3];          /* TA, FS, CP qstate READ */
    uint32_t qhead[3];          /* host heads */
    uint32_t fw_stamp[3];
    uint32_t user_stamp[3];
    uint32_t target_stamp[3];
    uint32_t elapsed_us;        /* whole attempt */
    uint32_t boot_recoveries_ok;     /* agxw_g15_boot_recover handshakes, boot total */
    uint32_t boot_recoveries_failed;
    uint32_t error_events;      /* firmware recovery events (type 0/4/8) this boot */
    uint32_t last_error_word0;
    uint32_t context_fault_reports; /* KMD: faults reported to dxgkrnl without reset */
    uint32_t abandoned_stamp_drains; /* drains accepted idle+consumed with aborted stamps */
};

/*
 * Per-fault ring & non-flag event census, persisted as REG_BINARY AgxwG15FaultLog
 * ('G15F'). Entries [0..3] preserve the first 4 faults of the boot (never overwritten);
 * entries [4..7] roll over the latest 4 faults. event_kind_counts[0..15] counts every
 * firmware event words[0] drained (e.g., 0=FAULT, 1=FLAG, 4=TIMEOUT, 6/7=GROW/ERR, 8=CHERR).
 */
#define AGXW_G15_FAULT_LOG_MAGIC UINT32_C(0x46353147) /* 'G15F' */
#define AGXW_G15_FAULT_LOG_VERSION 1u
#define AGXW_G15_FAULT_LOG_ENTRIES 8u
struct agxw_g15_fault_log_entry {
    uint32_t seq;
    uint32_t pid;
    uint32_t gen;
    int32_t result;
    uint32_t words[4];
    uint32_t elapsed_us;
    uint32_t width_height;
    uint32_t render_flags;
    uint32_t extra_flags;
    uint64_t ta_start;
    uint64_t ta_end;
    uint64_t frag_start;
    uint64_t frag_end;
    uint64_t gmmu_info;
    uint64_t gmmu_addr;
};
struct agxw_g15_fault_log {
    uint32_t magic;
    uint32_t version;
    uint32_t size;
    uint32_t total_faults;
    uint32_t event_kind_counts[16];
    uint32_t last_other_words[8];
    struct agxw_g15_fault_log_entry entries[AGXW_G15_FAULT_LOG_ENTRIES];
};

/*
 * Process-teardown and hang evidence, persisted as registry REG_BINARY
 * AgxwG15HangDiag ('G15H') with the DDI journal (at most once a second while
 * anything changed, at once on an urgent event, and as a heartbeat while a
 * G17 fence or a preemption request is outstanding). Every field is a u32
 * (or i32) so tools/decode-g15-hang-diag.py reads it without a C layout.
 * Times are milliseconds of interrupt time since boot (KeQueryInterruptTime).
 * A write_ms that stops advancing while outstanding/preempt_pending are
 * non-zero means the KMD's completion thread itself is stuck.
 * poison_bits: 0 PagingPoisoned, 1 CompletionPoisoned, 2 MailboxPoisoned,
 *   3 G17GpuOff, 4 Lost, 5 boot faulted, 6 boot not running, 7 Stopping,
 *   8 TimeoutPending.
 * preempt_blockers (why a pending DMA_PREEMPTED is not yet sent): 0 G17 fences
 *   outstanding, 1 admission references, 2 boundary not ready, 3 accepted
 *   submissions, 4 publication in flight, 5 immediate fence queue not empty.
 */
#define AGXW_G15_HANG_DIAG_MAGIC UINT32_C(0x48353147) /* 'G15H' */
#define AGXW_G15_HANG_DIAG_VERSION 1u
struct agxw_g15_hang_diag {
    uint32_t magic;
    uint32_t version;
    uint32_t size;
    uint32_t writes;              /* registry writes of this record this boot */
    uint32_t write_ms;            /* heartbeat: when this copy was written */
    /* DxgkDdiCreateDevice */
    uint32_t create_device_calls;
    uint32_t create_device_failures;
    uint32_t create_device_last_fail_detail; /* AgxwTraceCreateDevice detail (1..8) */
    int32_t create_device_last_fail_status;
    uint32_t create_device_last_fail_ms;
    uint32_t create_device_last_ok_ms;
    /* DxgkDdiDestroyDevice / DestroyContext / DestroyProcess (adapter counters) */
    uint32_t destroy_device_entries;
    uint32_t destroy_device_ok;
    uint32_t destroy_device_failures;
    uint32_t destroy_device_last_detail;
    int32_t destroy_device_last_status;
    uint32_t destroy_device_last_entry_ms;
    uint32_t destroy_device_last_exit_ms;
    uint32_t destroy_busy_at_entry;     /* the device's G17 VM had work in flight or queued */
    uint32_t destroy_predrain_max_ms;   /* unlocked pre-drain, longest */
    uint32_t destroy_predrain_expired;  /* pre-drain budget ran out with work still busy */
    uint32_t destroy_pending_cancelled; /* never-published submits of a departing VM, retired in order */
    uint32_t destroy_locked_wait_max_ms;/* AgxwG17rVmDestroy's locked wait, longest */
    uint32_t destroy_not_idle;          /* VmDestroy still busy after its locked wait */
    uint32_t destroy_ctx_recoveries;    /* ... and a context-only recovery freed it */
    uint32_t destroy_losses;            /* ... and the adapter was lost instead */
    uint32_t context_destroy_entries;
    uint32_t context_destroy_failures;
    uint32_t process_destroy_entries;
    uint32_t process_destroy_failures;
    /* dxgkrnl scheduler */
    uint32_t preempt_commands;
    uint32_t preempt_acks;
    uint32_t preempt_last_fence;
    uint32_t preempt_enqueue_refused;
    uint32_t preempt_pending;           /* DMA_PREEMPTED owed at this write */
    uint32_t preempt_blockers;
    uint32_t query_engine_status_calls;
    uint32_t query_engine_last_responsive;
    uint32_t tdr_resets;                /* DxgkDdiResetFromTimeout into the G17 handler */
    uint32_t tdr_restarts;              /* DxgkDdiRestartFromTimeout into the G17 handler */
    uint32_t tdr_last_reset_ms;
    uint32_t last_completed_fence;      /* adapter LastCompletedFence */
    uint32_t poison_bits;
    /* G17 queue at this write (DeviceLock not taken: a torn read is acceptable) */
    uint32_t outstanding;               /* G17 fences not yet reported */
    uint32_t inflight_slot;
    uint32_t active_slot;
    uint32_t shared_job_owner;
    uint32_t pending_count;
    uint32_t head_fence;                /* A9 probe: oldest unreported G17 fence */
    uint32_t head_slot;
    uint32_t head_age_ms;
    int32_t head_last_result;
    uint32_t head_age_max_ms;           /* oldest any head got this boot */
    uint32_t head_age_max_fence;
    uint32_t head_age_max_slot;
    /* KMD hang hand-off: a head older than hang_handoff_ms with the firmware
     * not halted is reported FAULTED with ADAPTER_RESET_REQUIRED, so dxgkrnl
     * runs its TDR path (ResetFromTimeout -> AgxwG17RenderTimeout). */
    uint32_t hang_handoff_ms;           /* threshold in force (0 = off) */
    uint32_t hang_handoffs;
    uint32_t hang_last_fence;
    uint32_t hang_last_slot;
    uint32_t hang_last_age_ms;
    int32_t hang_last_result;
    uint32_t hang_last_fw_phase;        /* FirmwareData phase at the hand-off */
    uint32_t hang_last_ms;
};
_Static_assert(sizeof(struct agxw_g15_hang_diag) == 252u,
               "AgxwG15HangDiag layout (tools/decode-g15-hang-diag.py)");

/* G15C 26B123 InitData inventory object IDs (31 objects). */
enum agxw_g15_init_id {
    AGXW_G15_ID_ROOT = 0,
    AGXW_G15_ID_BRN = 1,
    AGXW_G15_ID_RUNTIME = 2,
    AGXW_G15_ID_GLOBALS = 3,
    AGXW_G15_ID_CONTROL = 4,
    AGXW_G15_ID_FIRMWARE_DATA = 5,
    AGXW_G15_ID_POWER = 6,
    AGXW_G15_ID_DYNAMIC = 7,
    AGXW_G15_ID_MAIN = 8,
    AGXW_G15_ID_POWER_PERFORMANCE = 9,
    AGXW_G15_ID_TIMER = 10,
    AGXW_G15_ID_ACTIVITY_TILER = 11,
    AGXW_G15_ID_ACTIVITY_FRAGMENT = 12,
    AGXW_G15_ID_ACTIVITY_COMPUTE = 13,
    AGXW_G15_ID_ACTIVITY_RECOVERY = 14,
    AGXW_G15_ID_LOG_STATE = 15,
    AGXW_G15_ID_LOG_ENTRIES = 16,
    AGXW_G15_ID_LOG_DATA = 17,
    AGXW_G15_ID_FWCTL = 18,
    AGXW_G15_ID_DEVCTRL_STATE = 19,
    AGXW_G15_ID_DEVCTRL_RING = 20,
    AGXW_G15_ID_KTRACE_STATE = 21,
    AGXW_G15_ID_KTRACE_DATA = 22,
    AGXW_G15_ID_STATISTICS_STATE = 23,
    AGXW_G15_ID_STATISTICS_DATA = 24,
    AGXW_G15_ID_TEMPERATURE = 25,
    AGXW_G15_ID_EVENT_STATE = 26,
    AGXW_G15_ID_EVENT_DATA = 27,
    AGXW_G15_ID_RETENTION = 28,
    AGXW_G15_ID_UMA = 29,
    AGXW_G15_ID_PARAMETER = 30,
    AGXW_G15_ID_COUNT = 31
};

#define AGXW_G15_SUBMIT_CHANNELS 12u
#define AGXW_G15_CHANNEL_TA 0u
#define AGXW_G15_CHANNEL_FS 1u
#define AGXW_G15_CHANNEL_COMPUTE 2u

#define AGXW_G15_EVENT_TA 0x70u
#define AGXW_G15_EVENT_FS 0x71u
#define AGXW_G15_EVENT_COMPUTE 15u

#define AGXW_G15_RING_SLOTS 256u
#define AGXW_G15_DOORBELL_BASE UINT64_C(0x0083000000000000)
#define AGXW_G15_DEVCTL_INIT_DOORBELL UINT64_C(0x0083000000000011)
#define AGXW_G15_DEVCTL_DOORBELL UINT64_C(0x0084000000000011)
#define AGXW_G15_RECEIVE_DOORBELL UINT64_C(0x0083000000000010)
#define AGXW_G15S_RECEIVE_DOORBELL UINT64_C(0x0087000000000010)

enum agxw_g15_work_abi {
    AGXW_G15_WORK_ABI_T6031 = 0, /* J516c T6031 G15C 4-cluster 26B123 (bit-for-bit preserved) */
    AGXW_G15_WORK_ABI_G15S  = 1, /* T8122 (G15G) / T6030 (G15S) V26B123_G15S */
    AGXW_G15_WORK_ABI_G16G  = 2  /* T8132 (G16G) V26B123 HAL200 */
};

struct agxw_g15_chip_spec {
    uint32_t chip_id;
    uint32_t gpu_generation;       /* 15 or 16 */
    uint32_t gpu_hal_generation;   /* 0 or 200 */
    uint32_t num_clusters;         /* 1, 2, or 4 */
    uint32_t cores_per_cluster;    /* 10 */
    uint32_t id_ver_val;
    uint32_t id_ver_mask;
    uint32_t id_cnt_val;
    uint32_t id_cnt_mask;
    uint32_t pmgr_afr;             /* 0 to skip */
    uint32_t pmgr_gfx;
    uint32_t fault_banks;          /* 1, 2, 8, or 16 */
    uint64_t min_text_size;
    uint64_t min_data_size;
    uint64_t root_magic;
    uint64_t empty_loader_modes;
    uint32_t globals_size;
    uint32_t main_size;
    uint32_t power_perf_size;
    uint32_t globals_soft_fault_off; /* 0x1235, 0xe2d, or 0xe2c */
    uint32_t globals_cmd_sub_off;    /* 0x74 (T6031) or 0x7c */
    uint32_t globals_extra_off;      /* 0 or 0xe31 (T6030) */
    uint32_t power_temp_ptr_off;     /* 0x4bb0 (T6031) or 0x3b98 */
    uint32_t power_state_bound_off;  /* 0 or 0x62b4 (T8122) */
    uint32_t main_core_slots;        /* 0 or 20 (T6030) */
    uint32_t devctl_op_import_globals; /* 0x30 (T6031) or 0x35 */
    uint32_t devctl_op_nop;            /* 0 (T6031) or 0x19 */
    uint32_t dvfs_count;               /* 9 or 10 */
    uint32_t top_state;                /* 8 or 9 */
    uint32_t work_abi;                 /* enum agxw_g15_work_abi */
    uint8_t axi2af;
    uint8_t tx_ring_header;            /* 1 for T6030 RingHeader, 0 for StateBlock */
    uint8_t host_block_ready;          /* 1 for T6031/T8122/T8132, 0 for T6030 */
    uint8_t is_g15g_power_policy;      /* 1 for T8122 (+0x2f34=1, +0x6ac8=1) */
    uint8_t is_g15s_main_policy;       /* 1 for T6031/T6030 (0x275c/0x2786/0x278a=1); 0 -> 0x277e=1 */
    uint8_t is_t6031_legacy;           /* 1 for T6031 exact legacy path */
    uint8_t pad[2];
    uint32_t freq_a[11];
    uint32_t freq_b[11];
    uint32_t core_mv[11];
    uint32_t sram_mv[11];
};

const struct agxw_g15_chip_spec *agxw_g15_chip_lookup(uint32_t chip_id);

/* Firmware-side object handle allocated in host window [0xfffffc2000000000..0xfffffc2ff8000000). */
struct agxw_g15_fw_obj {
    struct agxw_g17_buffer buf;
    uint64_t va;
    uint64_t lower_va;
    uint32_t bytes;
    uint32_t mapped;
};

/* Per-boot G15C runtime state stored in boot->g15 (allocated via graph_ops). */
struct agxw_g15_boot_state {
    struct agxw_g17_buffer self_buf;
    uint64_t fw_next;    /* bump cursor in [0xfffffc2000000000, 0xfffffc2ff8000000) */
    uint64_t lower_next; /* bump cursor in [0x70f1000000, 0x70ff000000) */

    struct agxw_g15_fw_obj init[AGXW_G15_ID_COUNT];
    struct agxw_g15_fw_obj ch_state[AGXW_G15_SUBMIT_CHANNELS];
    struct agxw_g15_fw_obj ch_ring[AGXW_G15_SUBMIT_CHANNELS];
    struct agxw_g15_fw_obj log_buffer;
    struct agxw_g15_fw_obj devctl_gen;

    uint32_t ch_producer[3];     /* TA, FS, Compute submit ring producers */
    uint8_t ch_queue_seen[3];    /* 0 -> new_queue=1 on first submit, then 0 */
    uint8_t pad0;
    uint32_t devctl_producer;    /* DevCtl ring producer (mod 256) */
    uint32_t devctl_tally;       /* total submitted DevCtl records */
    uint32_t pstate_cap;         /* current GLOBALS p-state selector (100..800) */
    uint32_t last_stats_pstate;  /* newest STATS ring tag 0x0b power-state index */
    uint8_t has_stats_pstate;
    uint8_t pad1[3];
    uint32_t event_stage_bits[4];/* cumulative 128-bit stage event mask */
    uint32_t stage_events;
    uint32_t compute_events;
    uint32_t recovery_events;
    uint32_t error_events;
    uint32_t last_error_words[18];
    /* Hardware GMMU fault banks (T6031: SGX +0xd800 bank 0..15 -> +0xd8c0/+0xd8c8 << 6)
     * and hardware engine busy words (+0xc020 TA, +0xc120 FS) captured before SGX power-off. */
    uint64_t fault_status[4];
    uint64_t fault_addr[4];
    uint64_t first_fault_bank;
    uint64_t first_fault_status;
    uint64_t first_fault_addr;
    uint64_t hw_busy[2];
    /* Live SGX RT/SCS registers + cp_descriptor cursors captured when 0 GMMU faults occur. */
    uint64_t scs_regs[8];
    /* Live SGX CDM/DM2 registers + per-core USC CDM PCs (0xa0a8/0xa0b0) captured on fault. */
    uint64_t cdm_regs[16];
    uint64_t usc_cdm[80];
    /* Job-layer diagnostic snapshot populated on timeout/fault before boot_fault() or recovery. */
    uint64_t diag_words[8];
    uint64_t last_recovery_gen;
    uint32_t recoveries_succeeded;
    uint32_t recoveries_failed;
    uint8_t has_fault_snapshot;
    uint8_t halted;
    uint8_t crashlog_echoed;
    uint8_t log_buffer_sent;
    uint8_t boot_ready;
    uint8_t pad_tail[3];
    /* Same-boot recovery evidence (AgxwG15RecoverDiag): which step of the
     * newest agxw_g15_job_recover attempt ended it, and the queue state then. */
    struct agxw_g15_recover_diag recover_diag;
    /* Persistent multi-fault & non-flag event history (AgxwG15FaultLog). */
    struct agxw_g15_fault_log fault_log;
    const struct agxw_g15_chip_spec *chip;
};
int agxw_g15_boot_run(struct agxw_g17_boot *b, const struct agxw_g17_boot_ops *ops,
                      const struct agxw_g17_boot_config *config);
uint32_t agxw_g15_boot_power_lost(struct agxw_g17_boot *b);
int agxw_g15_boot_poll(struct agxw_g17_boot *b);
int agxw_g15_boot_poll_events(struct agxw_g17_boot *b);
int agxw_g15_boot_reports_pending(struct agxw_g17_boot *b);
int agxw_g15_boot_reports_need_wake(struct agxw_g17_boot *b);
int agxw_g15_boot_send_control(struct agxw_g17_boot *b, uint32_t role, uint64_t payload);
int agxw_g15_boot_publish_context(struct agxw_g17_boot *b, uint32_t ctx, uint64_t ttb0,
                                  uint64_t ttb1);
int agxw_g15_boot_replace_context(struct agxw_g17_boot *b, uint32_t ctx, uint64_t ttb0,
                                  uint64_t ttb1);
int agxw_g15_boot_redirect_context(struct agxw_g17_boot *b, uint32_t ctx, uint64_t ttb0,
                                   uint64_t ttb1);
void agxw_g15_boot_fault(struct agxw_g17_boot *b, int status, uint64_t detail);
int agxw_g15_boot_stop_retained(struct agxw_g17_boot *b);
int agxw_g15_boot_gpu_off(struct agxw_g17_boot *b, struct agxw_g17_gpu_off_result *out);
int agxw_g15_boot_set_effort(struct agxw_g17_boot *b, uint32_t effort);
int agxw_g15_boot_read_perf(const struct agxw_g17_boot *b, struct agxw_g17_perf_snapshot *out);
void agxw_g15_boot_read_stopped(struct agxw_g17_boot *b, struct agxw_g17_stopped_regs *out);
void agxw_g15_boot_copy_xray(const struct agxw_g17_boot *b, uint8_t *dst, size_t dst_cap);
void agxw_g15_boot_read_live(struct agxw_g17_boot *b, struct agxw_g17_stopped_regs *out);

/* Helpers for agxw_g15_job.c */
uint64_t agxw_g15_boot_reserve_fw_va(struct agxw_g15_boot_state *s, uint64_t bytes);
uint64_t agxw_g15_boot_reserve_lower_va(struct agxw_g15_boot_state *s, uint64_t bytes);
int agxw_g15_boot_map_fw(struct agxw_g17_boot *b, uint64_t va, uint64_t physical,
                         uint32_t pages, uint32_t prot_class);
int agxw_g15_boot_map_lower(struct agxw_g17_boot *b, uint64_t va, uint64_t physical,
                            uint32_t pages);
int agxw_g15_boot_enqueue_channel(struct agxw_g17_boot *b, uint32_t channel, uint64_t qinfo_va,
                                  uint32_t kind, uint16_t head, uint8_t event);
int agxw_g15_boot_ring_doorbell(struct agxw_g17_boot *b, uint32_t channel);
int agxw_g15_boot_submit_channel(struct agxw_g17_boot *b, uint32_t channel, uint64_t qinfo_va,
                                 uint32_t kind, uint16_t head, uint8_t event);
int agxw_g15_boot_channel_idle(struct agxw_g17_boot *b, uint32_t channel);
uint32_t agxw_g15_boot_channel_producer(const struct agxw_g17_boot *b, uint32_t channel);
int agxw_g15_boot_channel_passed(const struct agxw_g17_boot *b, uint32_t channel, uint32_t start,
                                 uint32_t record);
int agxw_g15_boot_halted(struct agxw_g17_boot *b);
uint32_t agxw_g15_boot_phase(const struct agxw_g17_boot *b);
int agxw_g15_boot_has_fault_snapshot(const struct agxw_g17_boot *b);
void agxw_g15_boot_clear_fault_capture(struct agxw_g17_boot *b);
void agxw_g15_boot_capture_fault_snapshot(struct agxw_g17_boot *b);
int agxw_g15_boot_drain_recovery_rings(struct agxw_g17_boot *b);
int agxw_g15_boot_recover(struct agxw_g17_boot *b, int has_inflight,
                          void (*on_phase1)(void *ctx), void *ctx);
/* NULL unless b is a G15C session; the record lives in the boot state. */
struct agxw_g15_recover_diag *agxw_g15_boot_recover_diag(struct agxw_g17_boot *b);
struct agxw_g15_fault_log *agxw_g15_boot_fault_log(struct agxw_g17_boot *b);

/* Protection classes for agxw_g15_boot_map_fw() */
#define AGXW_G15_PROT_FW 0u            /* 0x00c000000000044b */
#define AGXW_G15_PROT_SHARED 1u        /* 0x00e000000000040b */
#define AGXW_G15_PROT_FW_CACHED 2u     /* 0x00c0000000000443 */
#define AGXW_G15_PROT_SHARED_CACHED 3u /* 0x00e0000000000403 */
#define AGXW_G15_PROT_MMIO_RW 4u       /* 0x00c0000000000447 */
#define AGXW_G15_PROT_MMIO_RO 5u       /* 0x0080000000000447 */

#if defined(__cplusplus)
}
#endif
#endif /* AGXW_G15_BOOT_H */
