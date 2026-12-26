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
struct agxw_g15_recover_diag;
struct agx16_session;

/* One answer to the firmware's recovery handshake (FAILURE-MODES-g16g-25g83.md R1, G4), in the boot's
 * terms: what agx16_session_recover_handshake found and did, as the backend's handshake hook reports
 * it (agxw_g16_job_backend_handshake translates agx16's record). */
struct agxw_g16_halt {
    int32_t status;           /* agx16's: 0 answered, 1 no halt (a phantom), negative a loss */
    uint32_t answered;        /* the host wrote 2 (phase 1 was seen) */
    uint32_t phase_first, phase_last;
    uint64_t generation, generation_end; /* FirmwareData +0x4fa0 at phase 1 and phase 3 */
    uint32_t halt_us, ack_us; /* to phase 1; from the answer 2 to the firmware's 3 */
    uint32_t job_kind, job_n; /* the agx16 job in flight at phase 1: 1 compute, 2 render, 0 none */
    uint32_t banks_read;      /* 8 on T8132, 0 when not scanned */
    uint32_t fault_bank;      /* the first bank with a fault recorded, or 0xffffffff */
    uint32_t bank_mask;       /* banks whose status has bit 0 (fault_bank's always) */
    uint32_t tpc_cleared;     /* bytes of an unfinished TA stage's TPC storage cleared before the answer */
    uint64_t fault_status;    /* that bank's status (SGX +0xd8c0; for the bank selected already, the
                               * read before agx16's scan), else bank 0's */
    uint64_t fault_address;   /* its address register (SGX +0xd8c8, units of 64 bytes) */
    uint32_t snapshot_count;  /* nonzero entries in the firmware's snapshot (FirmwareData +0x40b8) */
    int32_t snapshot_match;   /* the entry naming the job's target stamp, or -1 */
    uint64_t snapshot0;       /* the first nonzero entry */
    uint32_t fault_events;    /* fault reports (event types 0, 4, 8) the session has drained */
    uint32_t last_fault_event0;
};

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
    /* Same-boot recovery (G4). All three NULL: no recovery, a halt stays a loss (as before G4).
     * handshake: one answer to the firmware's halt on the session
     * (agx16_session_recover_handshake_within; agxw_g16_job_backend_handshake is the
     * implementation), waiting at most limit_us (0: agx16's 1 s; less: what is left of the job
     * layer's drain budget, and running out of it is a loss, status -104): fills *out and returns
     * its status.
     * phase: the FirmwareData recovery phase word (0 running, 1 halted, 2 answered, 3 aborted).
     * recover_diag: storage for the AgxwG15RecoverDiag record, kept with the session (NULL: none). */
    int (*handshake)(struct agxw_g17_boot *b, int has_inflight, void (*on_phase1)(void *ctx),
                     void *ctx, uint32_t limit_us, struct agxw_g16_halt *out);
    uint32_t (*phase)(struct agxw_g17_boot *b);
    struct agxw_g15_recover_diag *(*recover_diag)(struct agxw_g17_boot *b);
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

/* ---- Same-boot recovery (G4; modelled on agxw_g15_boot.c's) ------------------------------------
 * The firmware's recovery phase word, 0 without a backend phase hook. */
uint32_t agxw_g16_boot_phase(struct agxw_g17_boot *b);
/* 1 while the firmware is halted for recovery (phase 1 or 3), as agxw_g15_boot_halted. */
int agxw_g16_boot_halted(struct agxw_g17_boot *b);
/* One handshake through the backend (phase 1 -> host 2 -> firmware 3 -> host 0, the generation
 * unchanged, at most 1 s; a phantom: nothing in flight and phase 0 for 50 ms), with on_phase1 called
 * at phase 1 before the answer. Keeps b->recovery and the AgxwG17RecoveryLog event of every halt
 * answered or failed. 0: the firmware runs again (or there was no halt); STATE without a running boot
 * or a handshake hook; TIMEOUT, PROTOCOL or CRASHED: a loss (agx16 published S1; the caller fails
 * stop). */
int agxw_g16_boot_recover(struct agxw_g17_boot *b, int has_inflight, void (*on_phase1)(void *ctx),
                          void *ctx);
/* The same, waiting at most limit_us (0: 1 s): a further halt while the job layer drains, with what
 * is left of its budget. Running out of a shorter limit is a loss: TIMEOUT, b->recovery.last_error
 * -104 (agx16's code for a recovery whose budget ran out). */
int agxw_g16_boot_recover_within(struct agxw_g17_boot *b, int has_inflight,
                                 void (*on_phase1)(void *ctx), void *ctx, uint32_t limit_us);
/* The AgxwG15RecoverDiag record ('G15R') for J715, its boot counters refreshed; NULL without storage. */
struct agxw_g15_recover_diag *agxw_g16_boot_recover_diag(struct agxw_g17_boot *b);
/* The GPU VA the newest halt's fault banks reported (address << 6), 0 if none. */
uint64_t agxw_g16_boot_fault_va(const struct agxw_g17_boot *b);

#if defined(__cplusplus)
}
#endif
#endif
