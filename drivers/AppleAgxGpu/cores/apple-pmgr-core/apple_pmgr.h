/* SPDX-License-Identifier: MIT */
#ifndef NTASI_APPLE_PMGR_H
#define NTASI_APPLE_PMGR_H

/*
 * Apple PMGR (power manager) device power-state contract, host-testable seam.
 *
 * Ported from the MIT-licensed m1n1 driver (repos/m1n1/src/pmgr.c + pmgr.h).
 * Each managed device has a 32-bit power-state register (PS reg); this seam
 * models the field layout, the exact register value m1n1 writes to request a
 * mode, and the "has the device settled?" predicate. No MMIO/UEFI/WDK deps.
 *
 * Windows use (driver #3, the driver roadmap): a platform/ACPI power
 * path can compute the same write value and poll condition; the ADT supplies
 * the per-device PS-register addresses and parent topology.
 *
 * m1n1 pmgr_set_mode():
 *   mask32(addr, AUTO_ENABLE | WAS_CLKGATED | WAS_PWRGATED | PS_TARGET,
 *          FIELD_PREP(PS_TARGET, target));         // (old & ~clear) | set
 *   poll32(addr, PS_ACTUAL, FIELD_PREP(PS_ACTUAL, target), timeout);
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* PS register bitfields (m1n1 pmgr.c). */
#define APPLE_PMGR_RESET        (1u << 31)
#define APPLE_PMGR_AUTO_ENABLE  (1u << 28)
#define APPLE_PMGR_PS_AUTO_MASK (0xfu << 24)
#define APPLE_PMGR_PS_MIN_SHIFT 16u
#define APPLE_PMGR_PS_MIN_MASK  (0xfu << 16)
#define APPLE_PMGR_PS_RESET     (1u << 12)
#define APPLE_PMGR_BUSY         (1u << 11)
/* Legacy name retained for ABI compatibility; downstream Linux identifies
 * bit 11 as BUSY, not a parent-off indication. Do not use it for gating. */
#define APPLE_PMGR_PARENT_OFF   APPLE_PMGR_BUSY
#define APPLE_PMGR_DEV_DISABLE  (1u << 10)
#define APPLE_PMGR_WAS_CLKGATED (1u << 9)
#define APPLE_PMGR_WAS_PWRGATED (1u << 8)
#define APPLE_PMGR_PS_ACTUAL_SHIFT 4u
#define APPLE_PMGR_PS_ACTUAL_MASK  (0xfu << 4)
#define APPLE_PMGR_PS_TARGET_SHIFT 0u
#define APPLE_PMGR_PS_TARGET_MASK  (0xfu << 0)

/* PS mode values (m1n1 pmgr.h). */
#define APPLE_PMGR_PS_ACTIVE  0xfu
#define APPLE_PMGR_PS_CLKGATE 0x4u
#define APPLE_PMGR_PS_PWRGATE 0x0u

/* m1n1 pmgr.c poll timeout (loop iterations). */
#define APPLE_PMGR_POLL_TIMEOUT 10000u
/* linux-asahi pmgr-pwrstate.c atomic poll interval/timeout, in usec. */
#define APPLE_PMGR_LINUX_POLL_INTERVAL_US 1u
#define APPLE_PMGR_LINUX_POLL_TIMEOUT_US 100u

/* Extract the target/actual 4-bit power-state fields from a PS-reg snapshot. */
uint8_t apple_pmgr_ps_target(uint32_t reg);
uint8_t apple_pmgr_ps_actual(uint32_t reg);
uint8_t apple_pmgr_ps_min(uint32_t reg);

/*
 * The value m1n1 writes to request `target_mode`, given the current register
 * `old`: clears AUTO_ENABLE, the two WAS_* status bits, and the target field,
 * then sets the target field to the low 4 bits of target_mode. Everything else
 * in the register is preserved.
 */
uint32_t apple_pmgr_set_mode_value(uint32_t old, uint8_t target_mode);

/*
 * Exact downstream Linux-Asahi power-domain programming values. Unlike
 * m1n1's target-only helper above, pmgr-pwrstate.c clears DEV_DISABLE,
 * PS_RESET, AUTO_ENABLE, WAS_* and TARGET before the first write, then sets
 * AUTO_ENABLE in a distinct final write when requested.
 */
uint32_t apple_pmgr_linux_set_mode_value(uint32_t old, uint8_t target_mode);
uint32_t apple_pmgr_linux_auto_enable_value(uint32_t programmed);
/* Exact regmap_update_bits(FLAGS | PS_MIN, FIELD_PREP(PS_MIN, min)). */
uint32_t apple_pmgr_linux_set_min_value(uint32_t old, uint8_t minimum_mode);

/* True once the device has settled into `target_mode` (PS_ACTUAL == target). */
bool apple_pmgr_mode_reached(uint32_t reg, uint8_t target_mode);

/* Status-bit decoders. */
bool apple_pmgr_was_clkgated(uint32_t reg);
bool apple_pmgr_was_pwrgated(uint32_t reg);
bool apple_pmgr_dev_disabled(uint32_t reg);
bool apple_pmgr_parent_off(uint32_t reg);

/*
 * Reversible PMGR transition planner.
 *
 * The planner separates the source-pinned register calculation from the
 * platform mutation that performs the MMIO write.  PREPARED and WRITE_READY
 * are deliberately mutation-free and can be cancelled exactly.  A platform
 * binding must call apple_pmgr_transition_mark_written() only after its live
 * write succeeds, then feed bounded readbacks to transition_observe().
 *
 * No function in this API reads or writes MMIO, sleeps, or invokes firmware.
 */
enum apple_pmgr_transition_phase {
    APPLE_PMGR_TRANSITION_EMPTY = 0,
    APPLE_PMGR_TRANSITION_PREPARED,
    APPLE_PMGR_TRANSITION_WRITE_READY,
    APPLE_PMGR_TRANSITION_POLLING,
    APPLE_PMGR_TRANSITION_SETTLED,
    APPLE_PMGR_TRANSITION_FAILED,
};

enum apple_pmgr_transition_result {
    APPLE_PMGR_TRANSITION_OK = 0,
    APPLE_PMGR_TRANSITION_PENDING = 1,
    APPLE_PMGR_TRANSITION_INVALID = -1,
    APPLE_PMGR_TRANSITION_BLOCKED = -2,
    APPLE_PMGR_TRANSITION_TIMEOUT = -3,
    APPLE_PMGR_TRANSITION_NOT_REVERSIBLE = -4,
    APPLE_PMGR_TRANSITION_IO = -5,
    APPLE_PMGR_TRANSITION_RECOVERY_REQUIRED = -6,
};

struct apple_pmgr_transition {
    enum apple_pmgr_transition_phase phase;
    uint8_t target_mode;
    uint8_t original_mode;
    uint16_t reserved;
    uint32_t original_snapshot;
    uint32_t write_value;
    uint32_t observations;
};

/* Prepare a typed ACTIVE/CLKGATE/PWRGATE request without a register read. */
int apple_pmgr_transition_prepare(struct apple_pmgr_transition *transition,
                                  uint8_t target_mode);

/* Bind the first live snapshot and calculate the exact m1n1 write value. */
int apple_pmgr_transition_bind_snapshot(
    struct apple_pmgr_transition *transition, uint32_t snapshot);

/* Record a platform-confirmed successful write; this API does not write it. */
int apple_pmgr_transition_mark_written(
    struct apple_pmgr_transition *transition);

/* Observe one poll sample, enforcing APPLE_PMGR_POLL_TIMEOUT exactly. */
int apple_pmgr_transition_observe(struct apple_pmgr_transition *transition,
                                  uint32_t snapshot);

/* Cancel only a mutation-free transition and restore the exact empty state. */
int apple_pmgr_transition_cancel(struct apple_pmgr_transition *transition);

/* True only while exact cancellation is still possible without hardware I/O. */
bool apple_pmgr_transition_is_reversible(
    const struct apple_pmgr_transition *transition);

/* T6020 GPU PMGR dependency roles from downstream t6020-j414s.dts. */
enum apple_pmgr_gpu_domain {
    APPLE_PMGR_GPU_GPX = 0, /* always-on, minimum state CLKGATE */
    APPLE_PMGR_GPU_AFR,
    APPLE_PMGR_GPU_GFX,
    APPLE_PMGR_GPU_DOMAIN_COUNT,
};

#define APPLE_PMGR_GPU_IO_NO_GPX     (1u << 0)
#define APPLE_PMGR_GPU_IO_AFR_SHARED (1u << 1)

struct apple_pmgr_gpu_io {
    void *opaque;
    int (*read)(void *opaque, enum apple_pmgr_gpu_domain domain,
                uint32_t *value);
    int (*write)(void *opaque, enum apple_pmgr_gpu_domain domain,
                 uint32_t value);
    void (*stall_us)(void *opaque, uint32_t usec);
    uint32_t flags;
};

struct apple_pmgr_gpu_power {
    bool active;
    bool committed;
    bool recovery_required;
    bool auto_enabled;
    bool afr_written;
    bool gfx_written;
    uint32_t inherited_afr;
    uint32_t inherited_gfx;
};

/*
 * Power-up substep identity.
 *
 * apple_pmgr_gpu_power_up() has FIVE distinct BLOCKED returns and three
 * distinct TIMEOUT/IO returns, and the Windows adapter collapses each result
 * class onto ONE NTSTATUS (power.c AgxkmdPmgrStatus): every BLOCKED becomes
 * STATUS_DEVICE_NOT_READY. On a machine with no kernel debugger that is not
 * enough to name the failure -- it cost a boot on 2026-08-01. The (step, rc)
 * pair below is a complete discriminator, and the raw register snapshots say
 * WHY the step judged what it did.
 *
 * VALUES ARE APPENDED, NEVER INSERTED: they are published verbatim in the
 * AppleAgxGpu start-telemetry record and decoded offline from a hex dump.
 */
enum apple_pmgr_gpu_up_step {
    APPLE_PMGR_GPU_UP_STEP_NONE = 0,
    /* Caller-side precondition: io/power argument refused. */
    APPLE_PMGR_GPU_UP_STEP_ARGUMENT = 1,
    /* The GPX PS register could not be read at all. */
    APPLE_PMGR_GPU_UP_STEP_GPX_READ = 2,
    /*
     * GPX read back all-ones. A mis-mapped or unclocked aperture decodes as
     * a PLAUSIBLE domain (target 0xf = ACTIVE, actual 0xf = ACTIVE), so it
     * must be refused by value, not by field.
     */
    APPLE_PMGR_GPU_UP_STEP_GPX_DEAD = 3,
    APPLE_PMGR_GPU_UP_STEP_GPX_DEV_DISABLED = 4,
    APPLE_PMGR_GPU_UP_STEP_GPX_TARGET_INVALID = 5,
    /* GPX PS_ACTUAL is neither CLKGATE nor ACTIVE: the parent is not up. */
    APPLE_PMGR_GPU_UP_STEP_GPX_ACTUAL = 6,
    APPLE_PMGR_GPU_UP_STEP_AFR_READ = 7,
    APPLE_PMGR_GPU_UP_STEP_AFR_TARGET_INVALID = 8,
    APPLE_PMGR_GPU_UP_STEP_AFR_MIN_WRITE = 9,
    APPLE_PMGR_GPU_UP_STEP_AFR_MIN_READBACK = 10,
    APPLE_PMGR_GPU_UP_STEP_AFR_MIN_NOT_STICKY = 11,
    /* apple_pmgr_gpu_change(AFR -> ACTIVE). rc says blocked/timeout/io. */
    APPLE_PMGR_GPU_UP_STEP_AFR_ACTIVATE = 12,
    /* apple_pmgr_gpu_change(GFX -> ACTIVE). rc says blocked/timeout/io. */
    APPLE_PMGR_GPU_UP_STEP_GFX_ACTIVATE = 13,
    /* A restore failed on an abort path; ownership is RECOVERY_REQUIRED. */
    APPLE_PMGR_GPU_UP_STEP_ROLLBACK = 14,
    APPLE_PMGR_GPU_UP_STEP_COMPLETE = 15,
    /* Retired after hardware proved a GFX reset invalidates the GPU firmware
     * handoff. Published value 16 remains reserved and must not be reused. */
    APPLE_PMGR_GPU_UP_STEP_GFX_RESET = 16,
};

/*
 * Read-only forensic record of one apple_pmgr_gpu_power_up_traced() call.
 * Never consulted by any decision in this core; it exists solely so a start
 * failure can be named from a registry hex dump.
 */
struct apple_pmgr_gpu_trace {
    /* enum apple_pmgr_gpu_up_step: the step that produced `rc`. */
    uint32_t step;
    /* enum apple_pmgr_transition_result, verbatim (negative on failure). */
    int32_t rc;
    /* GPX PS register, exactly as first read. Zero if never read. */
    uint32_t gpx;
    /* AFR PS register, exactly as first read. Zero if never read. */
    uint32_t afr;
    /* AFR PS register re-read after the PS_MIN program. Zero if not needed. */
    uint32_t afr_after_min;
    /* GFX PS register as first read by the GFX step. Zero if never reached. */
    uint32_t gfx;
    /* The exact snapshot the failing step judged. */
    uint32_t observed;
    /* Microseconds polled by the change that produced `rc`. */
    uint32_t poll_us;
};

/*
 * Execute the DT-pinned dependency sequence through caller-owned accessors.
 * Power-up validates GPX without writing it, transactionally programs AFR's
 * downstream-DT PS_MIN=4 policy, then forces AFR and GFX ACTIVE with auto-PM
 * disabled. The caller starts the firmware without resetting its iBoot/Mu
 * handoff state, enables child-before-parent auto-PM only after RTKit proves
 * the ASC is executing, then commits ownership.
 * Power-down sends Linux's exact target-zero request to GFX then AFR; AFR's
 * inherited PS_MIN=4 remains programmed and supplies the hardware clamp.
 * GPX is never written. A partial failure restores the full inherited
 * snapshot of only registers actually written; a failed restore is retained
 * as RECOVERY_REQUIRED and may not be retried blindly.
 */

int apple_pmgr_gpu_power_up(const struct apple_pmgr_gpu_io *io,
                            struct apple_pmgr_gpu_power *power);
/* Identical, and additionally fills `trace` (may be NULL). */
int apple_pmgr_gpu_power_up_traced(const struct apple_pmgr_gpu_io *io,
                                   struct apple_pmgr_gpu_power *power,
                                   struct apple_pmgr_gpu_trace *trace);
/* Enable Linux-style hardware auto-PM only after the ASC CPU has been
 * released while both domains are still forced ACTIVE. */
int apple_pmgr_gpu_enable_auto(const struct apple_pmgr_gpu_io *io,
                               struct apple_pmgr_gpu_power *power);
int apple_pmgr_gpu_power_commit(struct apple_pmgr_gpu_power *power);
int apple_pmgr_gpu_power_abort(const struct apple_pmgr_gpu_io *io,
                               struct apple_pmgr_gpu_power *power);
/*
 * Reconcile software state with a domain that is ALREADY powered.
 *
 * After a PnP stop/start the adapter object is new, so `power` reads
 * "inactive" while GFX/AFR are still ACTIVE from the previous instance --
 * and every entry point here refuses that shape: power_up() runs its
 * activate sequence against already-active domains and ends in a rollback it
 * cannot complete (measured trace step 14 ROLLBACK, rc -6
 * RECOVERY_REQUIRED, which the miniport reports as
 * CM_PROB_FAILED_POST_START on every disable/enable), and power_down()
 * refuses outright because !power->active.
 *
 * This adopts the live domains into `power` so the ordinary power_down() ->
 * power_up() cycle becomes legal.  That cycle is what actually restarts the
 * GPU: the AGX firmware boots once per power cycle, so a restart MUST gate
 * GFX and bring it back rather than reuse a firmware that never saw reset.
 * Returns OK whenever the domains were readable, with *adopted telling the
 * caller whether anything was adopted; INVALID/IO on a bad argument or read.
 * The "nothing to adopt" case must NOT be reported through the result code:
 * APPLE_PMGR_TRANSITION_EMPTY belongs to the domain-change phase enum and its
 * value is 0, identical to APPLE_PMGR_TRANSITION_OK, so a caller comparing
 * against OK cannot tell the two apart.
 */
/*
 * Drive one domain to `target_mode` with an explicit poll budget, and publish
 * the last snapshot read.
 *
 * The ordinary path deliberately mirrors Linux's pmgr-pwrstate 100us budget,
 * which is correct for a domain nobody else has touched.  It is NOT enough
 * after the AGX firmware has run: the firmware leaves GFX under auto-PM and
 * clock-gated (measured 0x1f00084f -- target ACTIVE, actual CLKGATE, BUSY and
 * AUTO_ENABLE set), and bringing that back takes longer than 100us, so the
 * activate times out, its rollback also times out, and the restart dies as
 * RECOVERY_REQUIRED.  Escalating to a larger budget is only ever done after
 * the parity path has already failed, so the cold-boot sequence is unchanged.
 *
 * Returns OK, TIMEOUT, BLOCKED (invalid target mode in the register) or IO.
 */
int apple_pmgr_gpu_drive_bounded(const struct apple_pmgr_gpu_io *io,
                                 enum apple_pmgr_gpu_domain domain,
                                 uint8_t target_mode,
                                 uint32_t timeout_us,
                                 uint32_t interval_us,
                                 uint32_t *observed);

int apple_pmgr_gpu_power_adopt_active(const struct apple_pmgr_gpu_io *io,
                                      struct apple_pmgr_gpu_power *power,
                                      bool *adopted);

int apple_pmgr_gpu_power_down(const struct apple_pmgr_gpu_io *io,
                              struct apple_pmgr_gpu_power *power);

#endif
