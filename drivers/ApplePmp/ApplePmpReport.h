/* SPDX-License-Identifier: MIT */
#ifndef APPLE_PMP_REPORT_H_
#define APPLE_PMP_REPORT_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ApplePmpHandoff.h"
#include "ApplePmpProtocol.h"

#define APPLE_PMP_FLOOR_VALID (UINT64_C(1) << 61)
#define APPLE_PMP_MAX_CPU_CLIENTS 4u
#define APPLE_PMP_MAX_DISPEXT 4u
#define APPLE_PMP_MAX_DVFS_DOMAINS 32u

struct apple_pmp_ptd_ops {
    void *ctx;
    uint32_t (*read32)(void *ctx, uint32_t offset);
    uint64_t (*read64)(void *ctx, uint32_t offset);
    void (*write64)(void *ctx, uint32_t offset, uint64_t value);
    void (*delay_us)(void *ctx, uint32_t us);
};

struct apple_pmp_cpu_client {
    char     name[9];
    uint32_t soc_dev_index;  /* 0-based index in soc-device (PS-REQ/ACK bit) */
    uint32_t dvfs_entry;     /* Absolute PTD entry index in SOC-DEV-DVFS */
};

struct apple_pmp_dispext_dev {
    uint32_t bit;
    bool     has_dvfs;
    uint32_t dvfs_entry;
    uint32_t def_domain;
    uint8_t  def_max;
    uint64_t dvfs_word;
};

struct apple_pmp_report {
    struct apple_pmp_ptd_ops ops;
    const struct apple_pmp_soc_profile *profile;
    uint32_t ptd_size;
    uint32_t ptd_update_off;
    bool     has_ptd;
    bool     crashed;

    /* Dynamically discovered from iop-pmp*-nub/ptd-range */
    bool     has_status;
    uint32_t status_entry;
    bool     has_dvfs_state;
    uint32_t dvfs_state_base;
    uint32_t dvfs_state_count;
    bool     has_ps_req;
    uint32_t ps_req_base;
    bool     has_ps_ack;
    uint32_t ps_ack_base;
    bool     has_soc_dvfs;
    uint32_t soc_dvfs_base;
    uint32_t soc_dvfs_count;
    bool     has_fast_die;
    uint32_t fast_die_base;
    uint32_t fast_die_count;
    bool     has_pmp_to_gfx;
    uint32_t pmp_to_gfx_entry;
    bool     has_soc_bwr;
    uint32_t soc_bwr_base;
    uint32_t soc_bwr_count;
    bool     has_mc_drv_to_ctrl;
    uint32_t mc_drv_base;
    uint32_t mc_drv_count;
    bool     has_mc_ctrl_to_drv;
    uint32_t mc_ctrl_base;
    uint32_t mc_ctrl_count;

    /* Dynamically discovered MCC/SLC memory-cache dynamic quota state */
    uint32_t mc_quota_req_count;
    uint32_t mc_quota_rsp_count;
    uint32_t mc_cmd_count;
    uint32_t mc_cmd_ack_count;
    uint32_t mc_dynamic_group_mask;
    bool     mc_supported;
    bool     mc_initialized;
    uint32_t mc_init_attempts;
    uint32_t mc_cmd_seq;
    uint64_t last_mc_cmd_ack;
    uint64_t last_mc_granted[8];

    /* Dynamically discovered from soc-device & soc-device-ps-group */
    bool     agx_found;
    uint32_t agx_bit; /* 0-based soc-device record index */
    uint32_t agx_id;  /* 1-based soc-device id (for RTKit commands) */
    bool     agx_enabled;
    bool     agx_has_dvfs;
    uint32_t agx_dvfs_entry;  /* Absolute PTD entry in SOC-DEV-DVFS (e.g. 0x213 on T6031) */
    uint32_t agx_c21_domain;  /* Domain ID driven by class 0x21 on AGX (e.g. 3 = AFR) */
    uint32_t agx_c22_domain;  /* Domain ID driven by class 0x22 on AGX (e.g. 2 = FAB) */
    uint32_t afr_domain_id;   /* Dynamically discovered from dvfs-domain ("AFR") */
    uint8_t  afr_max_state;   /* states - 1 for AFR domain (e.g. 5 on T6031) */
    uint8_t  dvfs_domain_states[APPLE_PMP_MAX_DVFS_DOMAINS]; /* dom_id -> nstates */
    bool     agx_dvfs_raised;
    uint64_t agx_dvfs_word;
    bool     disp_found;
    uint32_t disp_bit;
    bool     disp_has_dvfs;
    uint32_t disp_dvfs_entry; /* Absolute PTD entry in SOC-DEV-DVFS (e.g. 0x216 on T6031) */
    uint32_t disp_def_domain; /* Default DVFS domain ID from soc-device[0x18] */
    uint8_t  disp_def_max;    /* states - 1 for disp_def_domain (e.g. 2 on T6031) */
    uint64_t disp_dvfs_word;
    struct apple_pmp_dispext_dev dispext[APPLE_PMP_MAX_DISPEXT];
    uint32_t dispext_count;
    bool     ans_found;
    uint32_t ans_bit;
    bool     boot_devs_preseeded;
    bool     boot_devs_claimed;
    uint64_t ps_group_mask;

    /* CPU memory floor clients */
    struct apple_pmp_cpu_client cpu_clients[APPLE_PMP_MAX_CPU_CLIENTS];
    uint32_t cpu_client_count;
    int32_t  pacc0_client_idx;

    /* Floor governor state */
    bool     floor_supported;
    bool     floor_admitted;
    bool     floor_raised;
    bool     floor_faulted;
    uint32_t floor_override; /* APPLE_PMP_FLOOR_OVERRIDE_* */
    uint8_t  floor_c21;
    uint8_t  floor_c22;
    uint8_t  floor_c23;
    uint8_t  floor_c24;
    uint8_t  floor_c25;
    uint64_t floor_on_word;
    uint64_t floor_desired_word;
    uint32_t floor_confirm_count;
    bool     floor_confirm_pending;
    uint32_t floor_confirm_ticks;
    uint32_t demand_streak;
    uint32_t hold_ticks;
    uint32_t cooldown_ticks;
    bool     gpu_busy;
    bool     ps_claimed;

    /* Cached live telemetry */
    uint64_t last_status_word;
    uint64_t last_dvfs_state0;
    uint64_t last_dvfs_state[4];
    uint64_t last_ps_req;
    uint64_t last_ps_ack;
    uint64_t last_fast_die[3];
    uint64_t last_pmp_to_gfx;
    uint64_t last_soc_bwr[4];
    int32_t  last_error;
};

void apple_pmp_report_init(struct apple_pmp_report *rep,
                           const struct apple_pmp_ptd_ops *ops,
                           const struct apple_pmp_soc_profile *profile,
                           const AURA_PMP_HANDOFF_HEADER *handoff,
                           const void *handoff_blob);

bool apple_pmp_report_is_ready(struct apple_pmp_report *rep);
void apple_pmp_report_mark_crashed(struct apple_pmp_report *rep);
void apple_pmp_report_sample_telemetry(struct apple_pmp_report *rep);
void apple_pmp_report_pre_seed_boot_devices(struct apple_pmp_report *rep);
void apple_pmp_report_claim_boot_devices(struct apple_pmp_report *rep);
int  apple_pmp_report_init_mcache(struct apple_pmp_report *rep);

/* Execute universal SoC-appropriate AGX handshake (enable=true/false). */
int apple_pmp_report_agx_handshake(struct apple_pmp_report *rep,
                                   struct apple_pmp_protocol *proto,
                                   bool enable);

/* Feed GPU busy/idle edge from AppleAgxWddm. */
void apple_pmp_report_set_gpu_busy(struct apple_pmp_report *rep, bool busy);

/* Optional E2E override (auto / force raise / force drop; extra_classes packs c22/c23/c24). */
void apple_pmp_report_set_floor_override(struct apple_pmp_report *rep,
                                         uint32_t mode,
                                         uint8_t c21,
                                         uint8_t c25,
                                         uint32_t extra_classes);

/* Periodic 30 ms governor tick (admits, raises/drops, confirms DVFS-STATE[0]). */
void apple_pmp_report_tick_30ms(struct apple_pmp_report *rep);

/* Release active GPU/AGX/memory floor votes during display-off or warm D3 without retiring PMP. */
void apple_pmp_report_quiesce_floors(struct apple_pmp_report *rep);

/* Force safe release of floor + AGX vote on suspend/shutdown/unload. */
void apple_pmp_report_shutdown(struct apple_pmp_report *rep,
                               struct apple_pmp_protocol *proto);

#endif /* APPLE_PMP_REPORT_H_ */
