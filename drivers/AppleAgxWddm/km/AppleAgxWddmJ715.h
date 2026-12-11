/* SPDX-License-Identifier: MIT */
/*
 * J715 (MacBook Air 15" M4, T8132, G16G, firmware 25G83): the seam between the
 * WDDM side (AppleAgxWddmJ715.c) and the agx16 side (AppleAgxWddmJ715Gpu.c).
 * Neither WDDM nor agx16 types cross it.
 */
#ifndef APPLE_AGX_WDDM_J715_H
#define APPLE_AGX_WDDM_J715_H
#include <stdint.h>

struct agxw_g17_boot_trace;

#define AGXW_J715_PROBE_MAGIC UINT32_C(0x3531374a) /* 'J715' */
#define AGXW_J715_PROBE_VERSION 1u

/* What the boot probe saw, persisted as AgxwJ715Probe (REG_BINARY). */
struct agxw_j715_probe {
    uint32_t magic, version, size;
    int32_t boot_status;   /* agxw_g17_boot_run, AGXW_G17_BOOT_* */
    int32_t agx16_rc;      /* the failing agx16 call's code, 0 when none failed */
    uint32_t stage;        /* agx16 steps done: 1 prepared, 2 published, 3 READY,
                              4 context registered, 5 a compute job retired */
    uint32_t render;       /* 1: the render objects were allocated too */
    uint32_t context_word; /* the registration's context word */
    uint32_t compute_ticks;
    uint32_t events, fwlog_lines, ring_service;
    uint32_t power_before, power_after; /* PMGR GFX power state */
    uint32_t id_version, asc_control, asc_status;
    uint32_t rtkit_version, rtkit_endpoints[2];
    uint64_t root_va, crash_buffer, gmmu_fault_info, gmmu_fault_addr;
    uint64_t elapsed_us;
    char why[96];          /* the agx16 session's own failure text */
};

/* Boot the GPU firmware once through AppleAgxWddm's agx3 boot API with the
 * agx16 session, then run one no-launch compute job (the timestamp carrier).
 * Returns the agxw_g17_boot_run status (0: the firmware runs) and fills both
 * records. PASSIVE_LEVEL. The session and its memory are kept until reboot
 * whatever happens: the firmware may hold any of it. */
int AgxwJ715Probe(struct agxw_j715_probe *out, struct agxw_g17_boot_trace *trace);

/* The render start (AGXW_START_MODE_G17_RENDER on the J715 profile): the same
 * firmware boot into the caller's boot record and config (the adapter's
 * agxw_g17_platform keeps both until reboot) and the same no-launch compute
 * job (it also takes the first job's 50 ms settle) on agx16's own client
 * context 5, which stays agx16's; the KMD's shared context is 6. *data_view:
 * the firmware's DATA region (the KMD's render state requires a view; the G16
 * job backend never reads it). Returns the agxw_g17_boot_run status, or
 * AGXW_G17_BOOT_ERR_PROTOCOL when the job failed (`out` says why).
 * PASSIVE_LEVEL, once per boot, exclusive with AgxwJ715Probe. */
struct agxw_g17_boot;
struct agxw_g17_boot_config;
int AgxwJ715BootRender(struct agxw_g17_boot *boot, struct agxw_g17_boot_config *config,
                       struct agxw_j715_probe *out, const uint8_t **data_view);

#endif
