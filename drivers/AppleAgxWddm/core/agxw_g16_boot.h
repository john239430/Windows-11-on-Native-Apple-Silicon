/* SPDX-License-Identifier: MIT */
#ifndef AGXW_G16_BOOT_H
#define AGXW_G16_BOOT_H
/*
 * J715 (MacBook Air 15" M4, T8132, G16G, firmware 25G83): the single-ASC GPU
 * firmware startup behind the agx3 boot API, polled and WDK-free.
 *
 * The firmware bring-up itself is the agx16 core's hardware-validated session
 * (windows-boot-air agx16/: InitData, PPL handoff, RTKit, InitData READY,
 * scheduling-context registration; aurora-silicon/linux g16, GPL-2.0-only OR
 * MIT, used under MIT). It needs physically contiguous, CPU-visible memory,
 * which only the KMD can allocate, so the KMD supplies it as a backend
 * (struct agxw_g16_backend) and this file keeps the agx3 contract: stages,
 * the trace, context publication under the handoff lock, fault and stop.
 *
 * Selected by config.g16 != NULL, checked before config.is_g15c.
 */
#include <stdint.h>

#if defined(__cplusplus)
extern "C" {
#endif

struct agxw_g17_boot;
struct agxw_g17_boot_ops;
struct agxw_g17_boot_config;
struct agxw_g17_stopped_regs;
struct agx16_session;

/* KMD-supplied G16G firmware session. Every call runs at PASSIVE level. */
struct agxw_g16_backend {
    /* Power, identity and the agx16 session to InitData READY plus the
     * scheduling-context registration. Fills b->trace (power, identity) and
     * returns 0 or an AGXW_G17_BOOT_ERR_* code; on failure after the ASC
     * started it has stopped the ASC and kept every allocation. */
    int (*run)(struct agxw_g17_boot *b);
    /* Service the mailbox and drain the firmware rings once. */
    int (*poll)(struct agxw_g17_boot *b);
    /* Stop the ASC (ASC_CPU_CONTROL RUN clear), keeping all memory. */
    void (*stop)(struct agxw_g17_boot *b);
    /* ASC CPU_CONTROL / CPU_STATUS and the GPU power state, for the stop
     * readback (no write). */
    void (*read_asc)(struct agxw_g17_boot *b, uint32_t *control, uint32_t *status,
                     uint32_t *power);
    /* The running agx16 session the job backend (core/agxw_g16_job.c) drives,
     * or NULL. Every agx16 call is serialized by the KMD (Adapter->DeviceLock). */
    struct agx16_session *(*session)(struct agxw_g17_boot *b);
    /* The firmware's session ends without a clean stop: a boot fault, the
     * GPU-off, a failed run after RUN, a retained stop. Called before the ASC
     * stops: publish the boot performance state (S1) in the session's GLOBALS
     * selectors and read no GPU register through the session again. Host memory
     * only, so it is safe after any failure (upstream aurora writes S1 back
     * after a fail-stop; agx16 does the same for the failures it finds itself).
     * May be NULL. */
    void (*lost)(struct agxw_g17_boot *b);
};

int agxw_g16_boot_run(struct agxw_g17_boot *b, const struct agxw_g17_boot_ops *ops,
                      const struct agxw_g17_boot_config *config);
int agxw_g16_boot_poll(struct agxw_g17_boot *b);
/* TTBAT[ctx] under the PPL handoff lock (Peterson: AP +0x10, FW +0x11, turn
 * +0x14, the G13..G16 layout), then the GPU TLB for that ASID. ttb0 must be
 * valid and name ctx in bits 48..63; ttb1 may be 0 (the agx16 client
 * contexts run with ttb1 = 0) or valid for the same ctx. replace and
 * redirect overwrite; publish requires the slot empty. */
int agxw_g16_boot_publish_context(struct agxw_g17_boot *b, uint32_t ctx, uint64_t ttb0,
                                  uint64_t ttb1);
int agxw_g16_boot_replace_context(struct agxw_g17_boot *b, uint32_t ctx, uint64_t ttb0,
                                  uint64_t ttb1);
int agxw_g16_boot_redirect_context(struct agxw_g17_boot *b, uint32_t ctx, uint64_t ttb0,
                                   uint64_t ttb1);
void agxw_g16_boot_fault(struct agxw_g17_boot *b, int status, uint64_t detail);
struct agxw_g17_gpu_off_result;
/* The ASC stopped and confirmed (no GFX power gating yet); 0, or the unconfirmed step. */
int agxw_g16_boot_gpu_off(struct agxw_g17_boot *b, struct agxw_g17_gpu_off_result *out);
int agxw_g16_boot_stop_retained(struct agxw_g17_boot *b);
void agxw_g16_boot_read_stopped(struct agxw_g17_boot *b, struct agxw_g17_stopped_regs *out);

#if defined(__cplusplus)
}
#endif
#endif
