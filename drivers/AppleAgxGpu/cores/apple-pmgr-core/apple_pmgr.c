/* SPDX-License-Identifier: MIT */
#include "apple_pmgr.h"

uint8_t apple_pmgr_ps_target(uint32_t reg)
{
    return (uint8_t)((reg & APPLE_PMGR_PS_TARGET_MASK) >> APPLE_PMGR_PS_TARGET_SHIFT);
}

uint8_t apple_pmgr_ps_actual(uint32_t reg)
{
    return (uint8_t)((reg & APPLE_PMGR_PS_ACTUAL_MASK) >> APPLE_PMGR_PS_ACTUAL_SHIFT);
}

uint8_t apple_pmgr_ps_min(uint32_t reg)
{
    return (uint8_t)((reg & APPLE_PMGR_PS_MIN_MASK) >>
                     APPLE_PMGR_PS_MIN_SHIFT);
}

uint32_t apple_pmgr_set_mode_value(uint32_t old, uint8_t target_mode)
{
    uint32_t set = ((uint32_t)target_mode << APPLE_PMGR_PS_TARGET_SHIFT) &
                   APPLE_PMGR_PS_TARGET_MASK;
    return (old & ~APPLE_PMGR_PS_TARGET_MASK) | set;
}

uint32_t apple_pmgr_linux_set_mode_value(uint32_t old, uint8_t target_mode)
{
    uint32_t clear = APPLE_PMGR_DEV_DISABLE | APPLE_PMGR_PS_RESET |
                     APPLE_PMGR_AUTO_ENABLE | APPLE_PMGR_WAS_CLKGATED |
                     APPLE_PMGR_WAS_PWRGATED | APPLE_PMGR_PS_TARGET_MASK;
    uint32_t set = ((uint32_t)target_mode << APPLE_PMGR_PS_TARGET_SHIFT) &
                   APPLE_PMGR_PS_TARGET_MASK;
    return (old & ~clear) | set;
}

uint32_t apple_pmgr_linux_auto_enable_value(uint32_t programmed)
{
    return programmed | APPLE_PMGR_AUTO_ENABLE;
}

uint32_t apple_pmgr_linux_set_min_value(uint32_t old, uint8_t minimum_mode)
{
    uint32_t clear = APPLE_PMGR_WAS_CLKGATED |
                     APPLE_PMGR_WAS_PWRGATED | APPLE_PMGR_PS_MIN_MASK;
    uint32_t set = ((uint32_t)minimum_mode << APPLE_PMGR_PS_MIN_SHIFT) &
                   APPLE_PMGR_PS_MIN_MASK;
    return (old & ~clear) | set;
}

bool apple_pmgr_mode_reached(uint32_t reg, uint8_t target_mode)
{
    return apple_pmgr_ps_actual(reg) == (uint8_t)(target_mode & 0xfu);
}

bool apple_pmgr_was_clkgated(uint32_t reg)
{
    return (reg & APPLE_PMGR_WAS_CLKGATED) != 0u;
}

bool apple_pmgr_was_pwrgated(uint32_t reg)
{
    return (reg & APPLE_PMGR_WAS_PWRGATED) != 0u;
}

bool apple_pmgr_dev_disabled(uint32_t reg)
{
    return (reg & APPLE_PMGR_DEV_DISABLE) != 0u;
}

bool apple_pmgr_parent_off(uint32_t reg)
{
    return (reg & APPLE_PMGR_PARENT_OFF) != 0u;
}

static bool apple_pmgr_mode_valid(uint8_t mode)
{
    return mode == APPLE_PMGR_PS_ACTIVE ||
           mode == APPLE_PMGR_PS_CLKGATE ||
           mode == APPLE_PMGR_PS_PWRGATE;
}

static void apple_pmgr_transition_clear(
    struct apple_pmgr_transition *transition)
{
    transition->phase = APPLE_PMGR_TRANSITION_EMPTY;
    transition->target_mode = 0;
    transition->original_mode = 0;
    transition->reserved = 0;
    transition->original_snapshot = 0;
    transition->write_value = 0;
    transition->observations = 0;
}

int apple_pmgr_transition_prepare(struct apple_pmgr_transition *transition,
                                  uint8_t target_mode)
{
    if (transition == NULL || !apple_pmgr_mode_valid(target_mode) ||
        transition->phase != APPLE_PMGR_TRANSITION_EMPTY)
        return APPLE_PMGR_TRANSITION_INVALID;

    apple_pmgr_transition_clear(transition);
    transition->target_mode = target_mode;
    transition->phase = APPLE_PMGR_TRANSITION_PREPARED;
    return APPLE_PMGR_TRANSITION_OK;
}

int apple_pmgr_transition_bind_snapshot(
    struct apple_pmgr_transition *transition, uint32_t snapshot)
{
    if (transition == NULL ||
        transition->phase != APPLE_PMGR_TRANSITION_PREPARED)
        return APPLE_PMGR_TRANSITION_INVALID;
    if (apple_pmgr_dev_disabled(snapshot) ||
        !apple_pmgr_mode_valid(apple_pmgr_ps_target(snapshot)))
        return APPLE_PMGR_TRANSITION_BLOCKED;

    transition->original_snapshot = snapshot;
    transition->original_mode = apple_pmgr_ps_target(snapshot);
    transition->write_value =
        apple_pmgr_set_mode_value(snapshot, transition->target_mode);
    transition->phase = APPLE_PMGR_TRANSITION_WRITE_READY;
    return APPLE_PMGR_TRANSITION_OK;
}

int apple_pmgr_transition_mark_written(
    struct apple_pmgr_transition *transition)
{
    if (transition == NULL ||
        transition->phase != APPLE_PMGR_TRANSITION_WRITE_READY)
        return APPLE_PMGR_TRANSITION_INVALID;

    transition->phase = APPLE_PMGR_TRANSITION_POLLING;
    transition->observations = 0;
    return APPLE_PMGR_TRANSITION_OK;
}

int apple_pmgr_transition_observe(struct apple_pmgr_transition *transition,
                                  uint32_t snapshot)
{
    if (transition == NULL ||
        transition->phase != APPLE_PMGR_TRANSITION_POLLING)
        return APPLE_PMGR_TRANSITION_INVALID;

    transition->observations++;
    if (apple_pmgr_mode_reached(snapshot, transition->target_mode)) {
        transition->phase = APPLE_PMGR_TRANSITION_SETTLED;
        return APPLE_PMGR_TRANSITION_OK;
    }
    if (transition->observations >= APPLE_PMGR_POLL_TIMEOUT) {
        transition->phase = APPLE_PMGR_TRANSITION_FAILED;
        return APPLE_PMGR_TRANSITION_TIMEOUT;
    }
    return APPLE_PMGR_TRANSITION_PENDING;
}

bool apple_pmgr_transition_is_reversible(
    const struct apple_pmgr_transition *transition)
{
    return transition != NULL &&
           (transition->phase == APPLE_PMGR_TRANSITION_EMPTY ||
            transition->phase == APPLE_PMGR_TRANSITION_PREPARED ||
            transition->phase == APPLE_PMGR_TRANSITION_WRITE_READY);
}

int apple_pmgr_transition_cancel(struct apple_pmgr_transition *transition)
{
    if (transition == NULL)
        return APPLE_PMGR_TRANSITION_INVALID;
    if (!apple_pmgr_transition_is_reversible(transition))
        return APPLE_PMGR_TRANSITION_NOT_REVERSIBLE;

    apple_pmgr_transition_clear(transition);
    return APPLE_PMGR_TRANSITION_OK;
}

struct apple_pmgr_domain_change {
    enum apple_pmgr_gpu_domain domain;
    uint32_t original_snapshot;
    uint8_t original_mode;
    bool written;
};

/*
 * Forensic-only helpers. Nothing in this core reads back what they store; a
 * NULL trace must behave exactly like the untraced original.
 */
static void apple_pmgr_trace_step(struct apple_pmgr_gpu_trace *trace,
                                  enum apple_pmgr_gpu_up_step step,
                                  uint32_t observed)
{
    if (trace == NULL)
        return;
    trace->step = (uint32_t)step;
    trace->observed = observed;
}

static int apple_pmgr_trace_rc(struct apple_pmgr_gpu_trace *trace, int rc)
{
    if (trace != NULL)
        trace->rc = (int32_t)rc;
    return rc;
}

static int apple_pmgr_gpu_change(
    const struct apple_pmgr_gpu_io *io,
    enum apple_pmgr_gpu_domain domain,
    uint8_t target_mode,
    bool auto_enable,
    struct apple_pmgr_domain_change *change,
    struct apple_pmgr_gpu_trace *trace,
    enum apple_pmgr_gpu_up_step step)
{
    uint32_t snapshot;
    uint32_t write_value;
    uint32_t observations;
    if (io->read(io->opaque, domain, &snapshot) != 0) {
        apple_pmgr_trace_step(trace, step, 0);
        return APPLE_PMGR_TRANSITION_IO;
    }
    /* Journal the first snapshot unconditionally, including on the refusal
     * paths below: the caller publishes it as forensic evidence, and a
     * refusal is exactly when that evidence matters. */
    change->domain = domain;
    change->original_snapshot = snapshot;
    change->original_mode = apple_pmgr_ps_target(snapshot);
    change->written = false;
    apple_pmgr_trace_step(trace, step, snapshot);
    if (!apple_pmgr_mode_valid(apple_pmgr_ps_target(snapshot)) ||
        (domain == APPLE_PMGR_GPU_AFR &&
         (io->flags & APPLE_PMGR_GPU_IO_AFR_SHARED) == 0u &&
         apple_pmgr_ps_min(snapshot) != APPLE_PMGR_PS_CLKGATE))
        return APPLE_PMGR_TRANSITION_BLOCKED;
    if (apple_pmgr_mode_reached(snapshot, target_mode) &&
        ((snapshot & APPLE_PMGR_AUTO_ENABLE) != 0u) == auto_enable)
        return APPLE_PMGR_TRANSITION_OK;

    write_value = apple_pmgr_linux_set_mode_value(snapshot, target_mode);
    if (io->write(io->opaque, domain, write_value) != 0)
        return APPLE_PMGR_TRANSITION_IO;
    change->written = true;
    for (observations = 0;
         observations < APPLE_PMGR_LINUX_POLL_TIMEOUT_US;
         observations += APPLE_PMGR_LINUX_POLL_INTERVAL_US) {
        if (io->read(io->opaque, domain, &snapshot) != 0) {
            if (trace != NULL)
                trace->poll_us = observations;
            apple_pmgr_trace_step(trace, step, 0);
            return APPLE_PMGR_TRANSITION_IO;
        }
        if (trace != NULL)
            trace->poll_us = observations;
        apple_pmgr_trace_step(trace, step, snapshot);
        if (apple_pmgr_mode_reached(snapshot, target_mode)) {
            if (auto_enable &&
                io->write(io->opaque, domain,
                    apple_pmgr_linux_auto_enable_value(write_value)) != 0)
                return APPLE_PMGR_TRANSITION_IO;
            return APPLE_PMGR_TRANSITION_OK;
        }
        io->stall_us(io->opaque, APPLE_PMGR_LINUX_POLL_INTERVAL_US);
    }
    if (trace != NULL)
        trace->poll_us = APPLE_PMGR_LINUX_POLL_TIMEOUT_US;
    return APPLE_PMGR_TRANSITION_TIMEOUT;
}

static int apple_pmgr_gpu_restore(
    const struct apple_pmgr_gpu_io *io,
    const struct apple_pmgr_domain_change *change)
{
    uint32_t snapshot;
    uint32_t observations;

    if (!change->written)
        return APPLE_PMGR_TRANSITION_OK;
    if (io->write(io->opaque, change->domain,
                  change->original_snapshot) != 0)
        return APPLE_PMGR_TRANSITION_IO;
    for (observations = 0;
         observations < APPLE_PMGR_LINUX_POLL_TIMEOUT_US;
         observations += APPLE_PMGR_LINUX_POLL_INTERVAL_US) {
        if (io->read(io->opaque, change->domain, &snapshot) != 0)
            return APPLE_PMGR_TRANSITION_IO;
        if (apple_pmgr_mode_reached(snapshot, change->original_mode))
            return APPLE_PMGR_TRANSITION_OK;
        io->stall_us(io->opaque, APPLE_PMGR_LINUX_POLL_INTERVAL_US);
    }
    return APPLE_PMGR_TRANSITION_TIMEOUT;
}

static int apple_pmgr_gpu_rollback(
    const struct apple_pmgr_gpu_io *io,
    const struct apple_pmgr_domain_change *changes,
    size_t count)
{
    while (count != 0) {
        count--;
        if (apple_pmgr_gpu_restore(io, &changes[count]) !=
            APPLE_PMGR_TRANSITION_OK)
            return APPLE_PMGR_TRANSITION_RECOVERY_REQUIRED;
    }
    return APPLE_PMGR_TRANSITION_OK;
}

static bool apple_pmgr_gpu_io_valid(const struct apple_pmgr_gpu_io *io)
{
    return io != NULL && io->read != NULL && io->write != NULL &&
           io->stall_us != NULL;
}

static void apple_pmgr_gpu_power_clear(struct apple_pmgr_gpu_power *power)
{
    *power = (struct apple_pmgr_gpu_power){0};
}

static void apple_pmgr_gpu_power_capture(
    struct apple_pmgr_gpu_power *power,
    const struct apple_pmgr_domain_change changes[2])
{
    power->active = true;
    power->committed = false;
    power->afr_written = changes[0].written;
    power->gfx_written = changes[1].written;
    power->inherited_afr = changes[0].original_snapshot;
    power->inherited_gfx = changes[1].original_snapshot;
}

int apple_pmgr_gpu_power_up(const struct apple_pmgr_gpu_io *io,
                            struct apple_pmgr_gpu_power *power)
{
    return apple_pmgr_gpu_power_up_traced(io, power, NULL);
}

int apple_pmgr_gpu_power_up_traced(const struct apple_pmgr_gpu_io *io,
                                   struct apple_pmgr_gpu_power *power,
                                   struct apple_pmgr_gpu_trace *trace)
{
    struct apple_pmgr_domain_change changes[2] = {{0}, {0}};
    struct apple_pmgr_domain_change afr_mode = {0};
    uint32_t gpx;
    uint32_t afr;
    uint8_t gpx_actual;
    int rc;

    if (trace != NULL) {
        struct apple_pmgr_gpu_trace empty = {0};
        *trace = empty;
    }
    if (!apple_pmgr_gpu_io_valid(io) || power == NULL || power->active ||
        power->recovery_required) {
        apple_pmgr_trace_step(trace, APPLE_PMGR_GPU_UP_STEP_ARGUMENT, 0);
        return apple_pmgr_trace_rc(trace, APPLE_PMGR_TRANSITION_INVALID);
    }
    if ((io->flags & APPLE_PMGR_GPU_IO_NO_GPX) != 0u)
        goto afr;
    if (io->read(io->opaque, APPLE_PMGR_GPU_GPX, &gpx) != 0) {
        apple_pmgr_trace_step(trace, APPLE_PMGR_GPU_UP_STEP_GPX_READ, 0);
        return apple_pmgr_trace_rc(trace, APPLE_PMGR_TRANSITION_IO);
    }
    if (trace != NULL)
        trace->gpx = gpx;
    gpx_actual = apple_pmgr_ps_actual(gpx);
    /*
     * GPX IS VALIDATED, NEVER WRITTEN, AND ITS PS_MIN IS NOT A PRECONDITION.
     *
     * Until 2026-08-01 this gate also demanded `ps_min(gpx) == PS_CLKGATE`,
     * and refused the whole start with BLOCKED when it was not. That was
     * wrong on two counts, and it is the most economical explanation of the
     * shipped 0.5.0.0 driver's terminal STATUS_DEVICE_NOT_READY at
     * APPLE_AGX_GPU_STAGE_POWER_UP:
     *
     *  1. NOTHING PROGRAMS IT ON THIS BOOT CHAIN. t602x-pmgr.dtsi carries
     *     apple,min-state=<4> for ps_gpx exactly as it does for ps_afr
     *     (arch/arm64/boot/dts/apple/t602x-pmgr.dtsi, &pmgr_gfx:
     *     power-controller@0 and @100), and Linux's pmgr-pwrstate driver
     *     PROGRAMS that value into the register at probe. m1n1 never touches
     *     PS_MIN at all -- src/pmgr.c pmgr_set_mode() masks only
     *     AUTO_ENABLE|WAS_CLKGATED|WAS_PWRGATED|PS_TARGET. The comment 30
     *     lines below already states this for AFR ("fresh iBoot/m1n1 leaves
     *     PS_MIN at zero") and then handles it; GPX got the assumption
     *     without the handling.
     *
     *  2. PS_MIN IS A FLOOR, NOT A READINESS BIT. It clamps how far a domain
     *     may be dropped by whoever OWNS it. This core deliberately never
     *     owns, writes, or gates GPX (README/NEEDS-HARDWARE SS9: "validates
     *     but never writes the always-on GPX parent"), so GPX's floor cannot
     *     affect any transaction performed here. What actually matters --
     *     that the parent is alive so the GFX leaf can reach ACTIVE -- is the
     *     PS_ACTUAL check, which is kept.
     *
     * The one real thing the old check caught by accident was an all-ones
     * read from a dead or mis-mapped aperture (PS_MIN would be 0xf), because
     * 0xffffffff otherwise decodes as a perfectly plausible ACTIVE domain.
     * That is now refused explicitly and by value, so the fail-closed
     * property is preserved rather than relied upon as a side effect.
     */
    if (gpx == UINT32_C(0xffffffff)) {
        apple_pmgr_trace_step(trace, APPLE_PMGR_GPU_UP_STEP_GPX_DEAD, gpx);
        return apple_pmgr_trace_rc(trace, APPLE_PMGR_TRANSITION_BLOCKED);
    }
    if (apple_pmgr_dev_disabled(gpx)) {
        apple_pmgr_trace_step(
            trace, APPLE_PMGR_GPU_UP_STEP_GPX_DEV_DISABLED, gpx);
        return apple_pmgr_trace_rc(trace, APPLE_PMGR_TRANSITION_BLOCKED);
    }
    if (!apple_pmgr_mode_valid(apple_pmgr_ps_target(gpx))) {
        apple_pmgr_trace_step(
            trace, APPLE_PMGR_GPU_UP_STEP_GPX_TARGET_INVALID, gpx);
        return apple_pmgr_trace_rc(trace, APPLE_PMGR_TRANSITION_BLOCKED);
    }
    if (gpx_actual != APPLE_PMGR_PS_CLKGATE &&
        gpx_actual != APPLE_PMGR_PS_ACTIVE) {
        apple_pmgr_trace_step(trace, APPLE_PMGR_GPU_UP_STEP_GPX_ACTUAL, gpx);
        return apple_pmgr_trace_rc(trace, APPLE_PMGR_TRANSITION_BLOCKED);
    }
afr:
    if (io->read(io->opaque, APPLE_PMGR_GPU_AFR, &afr) != 0) {
        apple_pmgr_trace_step(trace, APPLE_PMGR_GPU_UP_STEP_AFR_READ, 0);
        return apple_pmgr_trace_rc(trace, APPLE_PMGR_TRANSITION_IO);
    }
    if (trace != NULL)
        trace->afr = afr;
    if (!apple_pmgr_mode_valid(apple_pmgr_ps_target(afr))) {
        apple_pmgr_trace_step(
            trace, APPLE_PMGR_GPU_UP_STEP_AFR_TARGET_INVALID, afr);
        return apple_pmgr_trace_rc(trace, APPLE_PMGR_TRANSITION_BLOCKED);
    }

    /* t602x-pmgr.dtsi supplies apple,min-state=<4> for AFR, but fresh
     * iBoot/m1n1 leaves PS_MIN at zero. Linux programs FLAGS|PS_MIN via
     * regmap_update_bits during probe before the domain can be acquired.
     * Journal the full pre-probe snapshot so an acquisition abort restores
     * even PS_MIN and the two WAS_* flags byte-for-byte. */
    changes[0].domain = APPLE_PMGR_GPU_AFR;
    changes[0].original_snapshot = afr;
    changes[0].original_mode = apple_pmgr_ps_target(afr);
    if ((io->flags & APPLE_PMGR_GPU_IO_AFR_SHARED) == 0u &&
        apple_pmgr_ps_min(afr) != APPLE_PMGR_PS_CLKGATE) {
        if (io->write(io->opaque, APPLE_PMGR_GPU_AFR,
                      apple_pmgr_linux_set_min_value(
                          afr, APPLE_PMGR_PS_CLKGATE)) != 0) {
            apple_pmgr_trace_step(
                trace, APPLE_PMGR_GPU_UP_STEP_AFR_MIN_WRITE, afr);
            return apple_pmgr_trace_rc(trace, APPLE_PMGR_TRANSITION_IO);
        }
        changes[0].written = true;
        if (io->read(io->opaque, APPLE_PMGR_GPU_AFR, &afr) != 0) {
            apple_pmgr_trace_step(
                trace, APPLE_PMGR_GPU_UP_STEP_AFR_MIN_READBACK, 0);
            if (apple_pmgr_gpu_rollback(io, changes, 1) !=
                APPLE_PMGR_TRANSITION_OK) {
                apple_pmgr_gpu_power_capture(power, changes);
                power->recovery_required = true;
                apple_pmgr_trace_step(
                    trace, APPLE_PMGR_GPU_UP_STEP_ROLLBACK, 0);
                return apple_pmgr_trace_rc(
                    trace, APPLE_PMGR_TRANSITION_RECOVERY_REQUIRED);
            }
            return apple_pmgr_trace_rc(trace, APPLE_PMGR_TRANSITION_IO);
        }
        if (trace != NULL)
            trace->afr_after_min = afr;
        if (apple_pmgr_ps_min(afr) != APPLE_PMGR_PS_CLKGATE) {
            apple_pmgr_trace_step(
                trace, APPLE_PMGR_GPU_UP_STEP_AFR_MIN_NOT_STICKY, afr);
            if (apple_pmgr_gpu_rollback(io, changes, 1) !=
                APPLE_PMGR_TRANSITION_OK) {
                apple_pmgr_gpu_power_capture(power, changes);
                power->recovery_required = true;
                apple_pmgr_trace_step(
                    trace, APPLE_PMGR_GPU_UP_STEP_ROLLBACK, afr);
                return apple_pmgr_trace_rc(
                    trace, APPLE_PMGR_TRANSITION_RECOVERY_REQUIRED);
            }
            return apple_pmgr_trace_rc(trace, APPLE_PMGR_TRANSITION_BLOCKED);
        }
    }

    rc = apple_pmgr_gpu_change(
        io, APPLE_PMGR_GPU_AFR, APPLE_PMGR_PS_ACTIVE, false, &afr_mode,
        trace, APPLE_PMGR_GPU_UP_STEP_AFR_ACTIVATE);
    changes[0].written = changes[0].written || afr_mode.written;
    if (rc != APPLE_PMGR_TRANSITION_OK) {
        if (apple_pmgr_gpu_rollback(io, changes, 1) !=
            APPLE_PMGR_TRANSITION_OK) {
            apple_pmgr_gpu_power_capture(power, changes);
            power->recovery_required = true;
            apple_pmgr_trace_step(trace, APPLE_PMGR_GPU_UP_STEP_ROLLBACK, 0);
            return apple_pmgr_trace_rc(
                trace, APPLE_PMGR_TRANSITION_RECOVERY_REQUIRED);
        }
        return apple_pmgr_trace_rc(trace, rc);
    }
    rc = apple_pmgr_gpu_change(
        io, APPLE_PMGR_GPU_GFX, APPLE_PMGR_PS_ACTIVE, false, &changes[1],
        trace, APPLE_PMGR_GPU_UP_STEP_GFX_ACTIVATE);
    if (trace != NULL)
        trace->gfx = changes[1].original_snapshot;
    if (rc != APPLE_PMGR_TRANSITION_OK) {
        if (apple_pmgr_gpu_rollback(io, changes, 2) !=
            APPLE_PMGR_TRANSITION_OK) {
            apple_pmgr_gpu_power_capture(power, changes);
            power->recovery_required = true;
            apple_pmgr_trace_step(trace, APPLE_PMGR_GPU_UP_STEP_ROLLBACK, 0);
            return apple_pmgr_trace_rc(
                trace, APPLE_PMGR_TRANSITION_RECOVERY_REQUIRED);
        }
        return apple_pmgr_trace_rc(trace, rc);
    }

    apple_pmgr_gpu_power_capture(power, changes);
    apple_pmgr_trace_step(trace, APPLE_PMGR_GPU_UP_STEP_COMPLETE, 0);
    return apple_pmgr_trace_rc(trace, APPLE_PMGR_TRANSITION_OK);
}

static int apple_pmgr_gpu_enable_auto_one(
    const struct apple_pmgr_gpu_io *io,
    enum apple_pmgr_gpu_domain domain,
    struct apple_pmgr_domain_change *change)
{
    uint32_t snapshot;
    uint32_t value;

    if (io->read(io->opaque, domain, &snapshot) != 0)
        return APPLE_PMGR_TRANSITION_IO;
    change->domain = domain;
    change->original_snapshot = snapshot;
    change->original_mode = apple_pmgr_ps_target(snapshot);
    change->written = false;
    if ((snapshot & (APPLE_PMGR_RESET | APPLE_PMGR_DEV_DISABLE)) != 0u ||
        apple_pmgr_ps_target(snapshot) != APPLE_PMGR_PS_ACTIVE ||
        !apple_pmgr_mode_reached(snapshot, APPLE_PMGR_PS_ACTIVE))
        return APPLE_PMGR_TRANSITION_BLOCKED;
    if ((snapshot & APPLE_PMGR_AUTO_ENABLE) != 0u)
        return APPLE_PMGR_TRANSITION_OK;

    value = apple_pmgr_linux_auto_enable_value(
        snapshot & ~(APPLE_PMGR_WAS_CLKGATED | APPLE_PMGR_WAS_PWRGATED));
    if (io->write(io->opaque, domain, value) != 0)
        return APPLE_PMGR_TRANSITION_IO;
    change->written = true;
    if (io->read(io->opaque, domain, &snapshot) != 0)
        return APPLE_PMGR_TRANSITION_IO;
    if ((snapshot & APPLE_PMGR_AUTO_ENABLE) == 0u ||
        apple_pmgr_ps_target(snapshot) != APPLE_PMGR_PS_ACTIVE)
        return APPLE_PMGR_TRANSITION_BLOCKED;
    return APPLE_PMGR_TRANSITION_OK;
}

int apple_pmgr_gpu_enable_auto(const struct apple_pmgr_gpu_io *io,
                               struct apple_pmgr_gpu_power *power)
{
    struct apple_pmgr_domain_change changes[2] = {{0}, {0}};
    int rc;

    if (!apple_pmgr_gpu_io_valid(io) || power == NULL || !power->active ||
        power->committed || power->recovery_required ||
        power->auto_enabled)
        return APPLE_PMGR_TRANSITION_INVALID;

    /* Child before parent: once GFX can keep itself awake, AFR may also
     * return to the hardware-managed policy used by Linux. */
    rc = apple_pmgr_gpu_enable_auto_one(
        io, APPLE_PMGR_GPU_GFX, &changes[0]);
    if (rc == APPLE_PMGR_TRANSITION_OK &&
        (io->flags & APPLE_PMGR_GPU_IO_AFR_SHARED) == 0u)
        rc = apple_pmgr_gpu_enable_auto_one(
            io, APPLE_PMGR_GPU_AFR, &changes[1]);
    if (rc != APPLE_PMGR_TRANSITION_OK) {
        if (apple_pmgr_gpu_rollback(io, changes, 2) !=
            APPLE_PMGR_TRANSITION_OK) {
            power->recovery_required = true;
            return APPLE_PMGR_TRANSITION_RECOVERY_REQUIRED;
        }
        return rc;
    }
    power->auto_enabled = true;
    return APPLE_PMGR_TRANSITION_OK;
}

int apple_pmgr_gpu_power_commit(struct apple_pmgr_gpu_power *power)
{
    if (power == NULL || !power->active || power->committed ||
        power->recovery_required || !power->auto_enabled)
        return APPLE_PMGR_TRANSITION_INVALID;
    power->committed = true;
    return APPLE_PMGR_TRANSITION_OK;
}

int apple_pmgr_gpu_power_abort(const struct apple_pmgr_gpu_io *io,
                               struct apple_pmgr_gpu_power *power)
{
    struct apple_pmgr_domain_change changes[2] = {{0}, {0}};

    if (!apple_pmgr_gpu_io_valid(io) || power == NULL || !power->active ||
        power->committed || power->recovery_required)
        return APPLE_PMGR_TRANSITION_INVALID;
    changes[0].domain = APPLE_PMGR_GPU_AFR;
    changes[0].original_snapshot = power->inherited_afr;
    changes[0].original_mode = apple_pmgr_ps_target(power->inherited_afr);
    changes[0].written = power->afr_written;
    changes[1].domain = APPLE_PMGR_GPU_GFX;
    changes[1].original_snapshot = power->inherited_gfx;
    changes[1].original_mode = apple_pmgr_ps_target(power->inherited_gfx);
    changes[1].written = power->gfx_written;
    if (apple_pmgr_gpu_rollback(io, changes, 2) !=
        APPLE_PMGR_TRANSITION_OK) {
        power->recovery_required = true;
        return APPLE_PMGR_TRANSITION_RECOVERY_REQUIRED;
    }
    apple_pmgr_gpu_power_clear(power);
    return APPLE_PMGR_TRANSITION_OK;
}

/* ACTUAL can still describe the previous state after TARGET changes.
 * A bounded drive hands the caller stable, manual ownership of the domain.
 * Do not gate on PS_RESET or BUSY: Apple Silicon PMGR hardware can assert
 * PS_RESET/BUSY while power-gated (matching Linux apple-pmgr-pwrstate and
 * m1n1 pmgr_set_mode), and requiring them clear caused 100% Stage-24
 * STATUS_IO_TIMEOUT on T6000 full TDR restarts in 0.1.928.0. */
static bool apple_pmgr_manual_mode_settled(uint32_t reg, uint8_t target)
{
    uint32_t forbidden = APPLE_PMGR_AUTO_ENABLE | APPLE_PMGR_RESET;

    if (target != APPLE_PMGR_PS_PWRGATE)
        forbidden |= APPLE_PMGR_DEV_DISABLE;
    return apple_pmgr_ps_target(reg) == target &&
           apple_pmgr_mode_reached(reg, target) &&
           (reg & forbidden) == 0u;
}

int apple_pmgr_gpu_drive_bounded(const struct apple_pmgr_gpu_io *io,
                                 enum apple_pmgr_gpu_domain domain,
                                 uint8_t target_mode,
                                 uint32_t timeout_us,
                                 uint32_t interval_us,
                                 uint32_t *observed)
{
    uint32_t snapshot;
    uint32_t elapsed;

    if (observed != NULL)
        *observed = 0u;
    if (!apple_pmgr_gpu_io_valid(io) || interval_us == 0u ||
        !apple_pmgr_mode_valid(target_mode))
        return APPLE_PMGR_TRANSITION_INVALID;
    if (io->read(io->opaque, domain, &snapshot) != 0)
        return APPLE_PMGR_TRANSITION_IO;
    if (observed != NULL)
        *observed = snapshot;
    if (snapshot == UINT32_MAX)
        return APPLE_PMGR_TRANSITION_IO;
    if (!apple_pmgr_mode_valid(apple_pmgr_ps_target(snapshot)))
        return APPLE_PMGR_TRANSITION_BLOCKED;
    if (apple_pmgr_manual_mode_settled(snapshot, target_mode))
        return APPLE_PMGR_TRANSITION_OK;
    if ((snapshot & APPLE_PMGR_RESET) != 0u)
        return APPLE_PMGR_TRANSITION_BLOCKED;
    if ((apple_pmgr_ps_target(snapshot) != target_mode ||
         (snapshot & (APPLE_PMGR_AUTO_ENABLE | APPLE_PMGR_DEV_DISABLE |
                      APPLE_PMGR_PS_RESET)) != 0u) &&
        io->write(io->opaque, domain,
                  apple_pmgr_linux_set_mode_value(snapshot, target_mode)) != 0)
        return APPLE_PMGR_TRANSITION_IO;
    for (elapsed = 0u; elapsed < timeout_us; elapsed += interval_us) {
        if (io->read(io->opaque, domain, &snapshot) != 0)
            return APPLE_PMGR_TRANSITION_IO;
        if (observed != NULL)
            *observed = snapshot;
        if (snapshot == UINT32_MAX)
            return APPLE_PMGR_TRANSITION_IO;
        if (apple_pmgr_manual_mode_settled(snapshot, target_mode))
            return APPLE_PMGR_TRANSITION_OK;
        io->stall_us(io->opaque, interval_us);
    }
    return APPLE_PMGR_TRANSITION_TIMEOUT;
}

int apple_pmgr_gpu_power_adopt_active(const struct apple_pmgr_gpu_io *io,
                                      struct apple_pmgr_gpu_power *power,
                                      bool *adopted)
{
    uint32_t afr;
    uint32_t gfx;

    if (adopted != NULL)
        *adopted = false;
    if (!apple_pmgr_gpu_io_valid(io) || power == NULL || adopted == NULL ||
        power->active || power->recovery_required)
        return APPLE_PMGR_TRANSITION_INVALID;
    if (io->read(io->opaque, APPLE_PMGR_GPU_AFR, &afr) != 0)
        return APPLE_PMGR_TRANSITION_IO;
    if (io->read(io->opaque, APPLE_PMGR_GPU_GFX, &gfx) != 0)
        return APPLE_PMGR_TRANSITION_IO;
    /* All-ones is an unmapped/unclocked aperture decoding as a plausible
     * ACTIVE, exactly as the GPX_DEAD step guards against. Refuse it rather
     * than "adopt" a domain that is not there. */
    if (afr == UINT32_MAX || gfx == UINT32_MAX)
        return APPLE_PMGR_TRANSITION_IO;
    if (apple_pmgr_ps_actual(afr) != APPLE_PMGR_PS_ACTIVE ||
        apple_pmgr_ps_actual(gfx) != APPLE_PMGR_PS_ACTIVE)
        return APPLE_PMGR_TRANSITION_OK;

    /* Adopt exactly what the ordinary up-path would have recorded: both
     * domains live and the transaction committed, so power_down() is legal
     * and will drive GFX then AFR to PWRGATE in the tested order. The
     * inherited values are what we found, so a later rollback restores the
     * state this instance actually inherited rather than a fabricated one. */
    power->inherited_afr = afr;
    power->inherited_gfx = gfx;
    power->afr_written = false;
    power->gfx_written = false;
    power->active = true;
    power->committed = true;
    *adopted = true;
    return APPLE_PMGR_TRANSITION_OK;
}

int apple_pmgr_gpu_power_down(const struct apple_pmgr_gpu_io *io,
                              struct apple_pmgr_gpu_power *power)
{
    struct apple_pmgr_domain_change changes[2] = {{0}, {0}};
    int rc;

    if (!apple_pmgr_gpu_io_valid(io) || power == NULL ||
        !power->active || power->recovery_required)
        return APPLE_PMGR_TRANSITION_INVALID;
    if (!power->committed)
        return apple_pmgr_gpu_power_abort(io, power);

    rc = apple_pmgr_gpu_change(
        io, APPLE_PMGR_GPU_GFX, APPLE_PMGR_PS_PWRGATE, false, &changes[0],
        NULL, APPLE_PMGR_GPU_UP_STEP_NONE);
    if (rc != APPLE_PMGR_TRANSITION_OK) {
        if (apple_pmgr_gpu_rollback(io, changes, 1) !=
            APPLE_PMGR_TRANSITION_OK) {
            power->recovery_required = true;
            return APPLE_PMGR_TRANSITION_RECOVERY_REQUIRED;
        }
        return rc;
    }
    rc = (io->flags & APPLE_PMGR_GPU_IO_AFR_SHARED) != 0u
             ? APPLE_PMGR_TRANSITION_OK
             : apple_pmgr_gpu_change(
                   io, APPLE_PMGR_GPU_AFR, APPLE_PMGR_PS_PWRGATE, false,
                   &changes[1], NULL, APPLE_PMGR_GPU_UP_STEP_NONE);
    if (rc != APPLE_PMGR_TRANSITION_OK) {
        if (apple_pmgr_gpu_rollback(io, changes, 2) !=
            APPLE_PMGR_TRANSITION_OK) {
            power->recovery_required = true;
            return APPLE_PMGR_TRANSITION_RECOVERY_REQUIRED;
        }
        return rc;
    }

    power->active = false;
    apple_pmgr_gpu_power_clear(power);
    return APPLE_PMGR_TRANSITION_OK;
}
