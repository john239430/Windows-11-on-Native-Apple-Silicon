/* SPDX-License-Identifier: MIT */
#include "apple_pmgr.h"

#include <stdio.h>
#include <stdlib.h>

static void check(int cond, const char *what)
{
    if (!cond) {
        printf("apple-pmgr: FAIL: %s\n", what);
        exit(1);
    }
}

static void test_fields(void)
{
    check(APPLE_PMGR_PS_TARGET_MASK == 0x0000000fu, "PS_TARGET mask");
    check(APPLE_PMGR_PS_ACTUAL_MASK == 0x000000f0u, "PS_ACTUAL mask");
    check(APPLE_PMGR_WAS_PWRGATED == 0x00000100u, "WAS_PWRGATED");
    check(APPLE_PMGR_WAS_CLKGATED == 0x00000200u, "WAS_CLKGATED");
    check(APPLE_PMGR_AUTO_ENABLE == 0x10000000u, "AUTO_ENABLE");
    check(APPLE_PMGR_PS_MIN_MASK == 0x000f0000u, "PS_MIN mask");
    check(APPLE_PMGR_PS_RESET == 0x00001000u, "PS_RESET");
    check(APPLE_PMGR_BUSY == 0x00000800u, "BUSY");
    check(APPLE_PMGR_RESET == 0x80000000u, "RESET");
    check(APPLE_PMGR_PS_ACTIVE == 0xf && APPLE_PMGR_PS_CLKGATE == 0x4 &&
              APPLE_PMGR_PS_PWRGATE == 0x0,
          "PS mode constants");
}

static void test_extract(void)
{
    check(apple_pmgr_ps_target(0x000000ff) == 0xf, "target ff");
    check(apple_pmgr_ps_actual(0x000000ff) == 0xf, "actual ff");
    check(apple_pmgr_ps_target(0x00000045) == 0x5, "target 45");
    check(apple_pmgr_ps_actual(0x00000045) == 0x4, "actual 45");
    check(apple_pmgr_ps_target(0x000000f0) == 0x0, "target f0");
    check(apple_pmgr_ps_actual(0x000000f0) == 0xf, "actual f0");
    check(apple_pmgr_ps_min(0x00040000) == APPLE_PMGR_PS_CLKGATE,
          "minimum state 4");
}

static void test_set_mode_value(void)
{
    /* Active device -> request power gate: target field goes to 0, actual is
     * left for the hardware to update. */
    check(apple_pmgr_set_mode_value(0x000000ff, APPLE_PMGR_PS_PWRGATE) == 0x000000f0,
          "active -> pwrgate write value");
    /* Gated device -> request active. */
    check(apple_pmgr_set_mode_value(0x00000000, APPLE_PMGR_PS_ACTIVE) == 0x0000000f,
          "pwrgate -> active write value");
    /* Unrelated high bits (e.g. RESET) and the actual field are preserved; the
     * old target nibble is replaced. */
    check(apple_pmgr_set_mode_value(0x80000045, APPLE_PMGR_PS_ACTIVE) == 0x8000004f,
          "preserve reset + actual, replace target");
    /* m1n1 changes only TARGET and preserves every other bit. */
    check(apple_pmgr_set_mode_value(0x100003ff, APPLE_PMGR_PS_PWRGATE) ==
              0x100003f0,
          "m1n1 target-only write preserves auto/flags");

    /* Downstream Linux clears disable/reset/auto/flags/target, preserving
     * RESET, PS_MIN and ACTUAL; ACTIVE gets AUTO in a second write. */
    check(apple_pmgr_linux_set_mode_value(
              0x900417ff, APPLE_PMGR_PS_ACTIVE) == 0x800400ff,
          "Linux first write clears exact control bits");
    check(apple_pmgr_linux_auto_enable_value(0x800400ff) == 0x900400ff,
          "Linux ACTIVE second write enables auto");
    check(apple_pmgr_linux_set_min_value(
              0x900073ff, APPLE_PMGR_PS_CLKGATE) == 0x900470ff,
          "Linux probe clears WAS flags and programs PS_MIN four");
}

static void test_mode_reached(void)
{
    check(apple_pmgr_mode_reached(0x000000ff, APPLE_PMGR_PS_ACTIVE), "active settled");
    check(!apple_pmgr_mode_reached(0x000000f0, APPLE_PMGR_PS_PWRGATE),
          "still settling to pwrgate");
    check(apple_pmgr_mode_reached(0x00000000, APPLE_PMGR_PS_PWRGATE), "pwrgate settled");
    check(apple_pmgr_mode_reached(0x0000004f, APPLE_PMGR_PS_CLKGATE), "clkgate settled");
}

static void test_status(void)
{
    check(apple_pmgr_was_clkgated(APPLE_PMGR_WAS_CLKGATED), "was_clkgated set");
    check(apple_pmgr_was_pwrgated(APPLE_PMGR_WAS_PWRGATED), "was_pwrgated set");
    check(apple_pmgr_dev_disabled(APPLE_PMGR_DEV_DISABLE), "dev_disable set");
    check(apple_pmgr_parent_off(APPLE_PMGR_PARENT_OFF), "parent_off set");
    check(!apple_pmgr_was_clkgated(0) && !apple_pmgr_was_pwrgated(0) &&
              !apple_pmgr_dev_disabled(0) && !apple_pmgr_parent_off(0),
          "status bits clear");
}

static void check_transition_empty(const struct apple_pmgr_transition *transition,
                                   const char *what)
{
    check(transition->phase == APPLE_PMGR_TRANSITION_EMPTY, what);
    check(transition->target_mode == 0 && transition->original_mode == 0,
          "empty transition modes cleared");
    check(transition->original_snapshot == 0 && transition->write_value == 0 &&
              transition->observations == 0,
          "empty transition payload cleared");
}

static void test_reversible_transition(void)
{
    struct apple_pmgr_transition transition = {0};

    check(apple_pmgr_transition_is_reversible(&transition),
          "empty transition is reversible");
    check(apple_pmgr_transition_prepare(&transition, APPLE_PMGR_PS_ACTIVE) ==
              APPLE_PMGR_TRANSITION_OK,
          "prepare active transition");
    check(transition.phase == APPLE_PMGR_TRANSITION_PREPARED &&
              transition.target_mode == APPLE_PMGR_PS_ACTIVE,
          "prepared transition state");
    check(apple_pmgr_transition_prepare(&transition, APPLE_PMGR_PS_ACTIVE) ==
              APPLE_PMGR_TRANSITION_INVALID,
          "cannot overwrite prepared transition");
    check(apple_pmgr_transition_cancel(&transition) ==
              APPLE_PMGR_TRANSITION_OK,
          "cancel prepared transition");
    check_transition_empty(&transition, "prepared cancel restores empty");

    check(apple_pmgr_transition_prepare(&transition, APPLE_PMGR_PS_ACTIVE) ==
              APPLE_PMGR_TRANSITION_OK,
          "prepare active transition again");
    check(apple_pmgr_transition_bind_snapshot(&transition, 0x80000040u) ==
              APPLE_PMGR_TRANSITION_OK,
          "bind mutation-free snapshot");
    check(transition.phase == APPLE_PMGR_TRANSITION_WRITE_READY &&
              transition.original_snapshot == 0x80000040u &&
              transition.original_mode == APPLE_PMGR_PS_PWRGATE &&
              transition.write_value == 0x8000004fu,
          "write-ready plan preserves source snapshot");
    check(apple_pmgr_transition_cancel(&transition) ==
              APPLE_PMGR_TRANSITION_OK,
          "cancel write-ready transition");
    check_transition_empty(&transition, "write-ready cancel restores empty");
}

static void test_transition_validation(void)
{
    struct apple_pmgr_transition transition = {0};

    check(apple_pmgr_transition_prepare(NULL, APPLE_PMGR_PS_ACTIVE) ==
              APPLE_PMGR_TRANSITION_INVALID,
          "null prepare rejected");
    check(apple_pmgr_transition_prepare(&transition, 1) ==
              APPLE_PMGR_TRANSITION_INVALID,
          "unknown PMGR target rejected");
    check_transition_empty(&transition, "rejected prepare leaves empty");

    check(apple_pmgr_transition_prepare(&transition, APPLE_PMGR_PS_ACTIVE) ==
              APPLE_PMGR_TRANSITION_OK,
          "prepare validation transition");
    check(apple_pmgr_transition_bind_snapshot(
              &transition, APPLE_PMGR_DEV_DISABLE) ==
              APPLE_PMGR_TRANSITION_BLOCKED,
          "disabled device blocks snapshot");
    check(transition.phase == APPLE_PMGR_TRANSITION_PREPARED,
          "blocked snapshot is non-mutating");
    check(apple_pmgr_transition_cancel(&transition) ==
              APPLE_PMGR_TRANSITION_OK,
          "blocked plan remains cancellable");
}

struct fake_gpu_io {
    uint32_t regs[APPLE_PMGR_GPU_DOMAIN_COUNT];
    uint32_t reads[APPLE_PMGR_GPU_DOMAIN_COUNT];
    enum apple_pmgr_gpu_domain write_domains[64];
    uint32_t write_values[64];
    uint32_t write_count;
    uint32_t stalls;
    int fail_read_domain;
    uint32_t fail_read_number;
    uint32_t fail_write_number;
    int no_settle_domain;
};

static uint32_t fake_gpu_default_gpx(void)
{
    return (APPLE_PMGR_PS_CLKGATE << APPLE_PMGR_PS_MIN_SHIFT) |
           (APPLE_PMGR_PS_CLKGATE << APPLE_PMGR_PS_ACTUAL_SHIFT) |
           APPLE_PMGR_PS_CLKGATE;
}

static void fake_gpu_init(struct fake_gpu_io *fake)
{
    *fake = (struct fake_gpu_io){0};
    fake->regs[APPLE_PMGR_GPU_GPX] = fake_gpu_default_gpx();
    fake->regs[APPLE_PMGR_GPU_AFR] =
        APPLE_PMGR_PS_CLKGATE << APPLE_PMGR_PS_MIN_SHIFT;
    fake->fail_read_domain = -1;
    fake->no_settle_domain = -1;
}

static int fake_gpu_read(void *opaque, enum apple_pmgr_gpu_domain domain,
                         uint32_t *value)
{
    struct fake_gpu_io *fake = opaque;

    fake->reads[domain]++;
    if ((int)domain == fake->fail_read_domain &&
        fake->reads[domain] == fake->fail_read_number)
        return -1;
    *value = fake->regs[domain];
    return 0;
}

static int fake_gpu_write(void *opaque, enum apple_pmgr_gpu_domain domain,
                          uint32_t value)
{
    struct fake_gpu_io *fake = opaque;
    uint32_t target;

    fake->write_count++;
    if (fake->write_count == fake->fail_write_number)
        return -1;
    check(fake->write_count <= 64, "fake write log capacity");
    fake->write_domains[fake->write_count - 1] = domain;
    fake->write_values[fake->write_count - 1] = value;
    target = value & APPLE_PMGR_PS_TARGET_MASK;
    if ((int)domain == fake->no_settle_domain)
        fake->regs[domain] =
            (value & ~APPLE_PMGR_PS_ACTUAL_MASK) |
            (fake->regs[domain] & APPLE_PMGR_PS_ACTUAL_MASK);
    else
        fake->regs[domain] =
            (value & ~APPLE_PMGR_PS_ACTUAL_MASK) |
            (target << APPLE_PMGR_PS_ACTUAL_SHIFT);
    return 0;
}

static void fake_gpu_stall(void *opaque, uint32_t usec)
{
    struct fake_gpu_io *fake = opaque;

    check(usec == APPLE_PMGR_LINUX_POLL_INTERVAL_US,
          "Linux poll uses exact 1us interval");
    fake->stalls += usec;
}

static struct apple_pmgr_gpu_io fake_gpu_ops(struct fake_gpu_io *fake)
{
    return (struct apple_pmgr_gpu_io){
        fake, fake_gpu_read, fake_gpu_write, fake_gpu_stall, 0u};
}

static void check_gpu_active(const struct fake_gpu_io *fake, const char *what)
{
    check(apple_pmgr_ps_actual(fake->regs[APPLE_PMGR_GPU_AFR]) ==
              APPLE_PMGR_PS_ACTIVE &&
              (fake->regs[APPLE_PMGR_GPU_AFR] &
               APPLE_PMGR_AUTO_ENABLE) != 0 &&
              apple_pmgr_ps_actual(fake->regs[APPLE_PMGR_GPU_GFX]) ==
              APPLE_PMGR_PS_ACTIVE &&
              (fake->regs[APPLE_PMGR_GPU_GFX] &
               APPLE_PMGR_AUTO_ENABLE) != 0,
          what);
}

static void check_gpu_forced_active(const struct fake_gpu_io *fake,
                                    const char *what)
{
    check(apple_pmgr_ps_actual(fake->regs[APPLE_PMGR_GPU_AFR]) ==
              APPLE_PMGR_PS_ACTIVE &&
              (fake->regs[APPLE_PMGR_GPU_AFR] &
               APPLE_PMGR_AUTO_ENABLE) == 0 &&
              apple_pmgr_ps_actual(fake->regs[APPLE_PMGR_GPU_GFX]) ==
              APPLE_PMGR_PS_ACTIVE &&
              (fake->regs[APPLE_PMGR_GPU_GFX] &
               APPLE_PMGR_AUTO_ENABLE) == 0 &&
              (fake->regs[APPLE_PMGR_GPU_GFX] &
               (APPLE_PMGR_RESET | APPLE_PMGR_DEV_DISABLE)) == 0,
          what);
}

static void test_gpu_power_sequence(void)
{
    struct fake_gpu_io fake;
    struct apple_pmgr_gpu_io io;
    struct apple_pmgr_gpu_power power = {0};

    fake_gpu_init(&fake);
    fake.regs[APPLE_PMGR_GPU_AFR] &= ~APPLE_PMGR_PS_MIN_MASK;
    io = fake_gpu_ops(&fake);
    check(apple_pmgr_gpu_power_up(&io, &power) ==
              APPLE_PMGR_TRANSITION_OK,
          "GPU parent-order power-up succeeds");
    check(power.active && !power.committed && !power.recovery_required &&
              !power.auto_enabled,
          "GPU acquisition recorded before commit");
    check(fake.write_count == 3 &&
              fake.write_domains[0] == APPLE_PMGR_GPU_AFR &&
              fake.write_domains[1] == APPLE_PMGR_GPU_AFR &&
              fake.write_domains[2] == APPLE_PMGR_GPU_GFX,
          "AFR PS_MIN then forced-active parent and child domains");
    check_gpu_forced_active(&fake,
                            "bootstrap keeps AFR/GFX forced active");
    check(apple_pmgr_ps_actual(fake.regs[APPLE_PMGR_GPU_GPX]) ==
              APPLE_PMGR_PS_CLKGATE,
          "GPX remains at inherited minimum");
    for (uint32_t i = 0; i < fake.write_count; i++) {
        check(fake.write_domains[i] != APPLE_PMGR_GPU_GPX,
              "GPX is never written");
        check((fake.write_values[i] &
               (APPLE_PMGR_RESET | APPLE_PMGR_DEV_DISABLE)) == 0,
              "GPU bootstrap preserves the firmware handoff without reset");
    }

    check(apple_pmgr_gpu_power_commit(&power) ==
              APPLE_PMGR_TRANSITION_INVALID,
          "ownership cannot commit before ASC release enables auto-PM");
    check(apple_pmgr_gpu_enable_auto(&io, &power) ==
              APPLE_PMGR_TRANSITION_OK && power.auto_enabled,
          "ASC release enables child-then-parent auto-PM");
    check(fake.write_count == 5 &&
              fake.write_domains[3] == APPLE_PMGR_GPU_GFX &&
              fake.write_domains[4] == APPLE_PMGR_GPU_AFR,
          "auto-PM is enabled child before parent");
    check_gpu_active(&fake, "AFR and GFX active with AUTO enabled");
    check(apple_pmgr_gpu_power_commit(&power) ==
              APPLE_PMGR_TRANSITION_OK && power.committed,
          "successful D0 acquisition commits ownership");
    check(apple_pmgr_gpu_power_commit(&power) ==
              APPLE_PMGR_TRANSITION_INVALID,
          "ownership cannot be committed twice");
    fake.write_count = 0;
    check(apple_pmgr_gpu_power_down(&io, &power) ==
              APPLE_PMGR_TRANSITION_OK,
          "GPU reverse-order power-down succeeds");
    check(!power.active && !power.recovery_required,
          "GPU ownership released");
    check(fake.write_count == 2 &&
              fake.write_domains[0] == APPLE_PMGR_GPU_GFX &&
              fake.write_domains[1] == APPLE_PMGR_GPU_AFR,
          "GFX then AFR power-down order");
    check(apple_pmgr_ps_target(fake.regs[APPLE_PMGR_GPU_AFR]) == 0 &&
              apple_pmgr_ps_min(fake.regs[APPLE_PMGR_GPU_AFR]) ==
              APPLE_PMGR_PS_CLKGATE,
          "committed down requests zero and retains programmed minimum four");
}

static void test_gpu_power_acquisition_abort(void)
{
    struct fake_gpu_io fake;
    struct apple_pmgr_gpu_io io;
    struct apple_pmgr_gpu_power power = {0};
    uint32_t inherited_afr;
    uint32_t inherited_gfx;

    fake_gpu_init(&fake);
    fake.regs[APPLE_PMGR_GPU_AFR] &= ~APPLE_PMGR_PS_MIN_MASK;
    fake.regs[APPLE_PMGR_GPU_AFR] |=
        APPLE_PMGR_RESET | APPLE_PMGR_PS_RESET |
        APPLE_PMGR_WAS_CLKGATED | APPLE_PMGR_WAS_PWRGATED;
    fake.regs[APPLE_PMGR_GPU_GFX] |= APPLE_PMGR_RESET;
    inherited_afr = fake.regs[APPLE_PMGR_GPU_AFR];
    inherited_gfx = fake.regs[APPLE_PMGR_GPU_GFX];
    io = fake_gpu_ops(&fake);

    check(apple_pmgr_gpu_power_up(&io, &power) ==
              APPLE_PMGR_TRANSITION_OK,
          "prepare acquisition for abort");
    check(power.inherited_afr == inherited_afr &&
              power.inherited_gfx == inherited_gfx &&
              power.afr_written && power.gfx_written,
          "acquisition retains full inherited snapshots");
    check(apple_pmgr_gpu_power_abort(&io, &power) ==
              APPLE_PMGR_TRANSITION_OK,
          "uncommitted acquisition abort succeeds");
    check(fake.regs[APPLE_PMGR_GPU_AFR] == inherited_afr &&
              fake.regs[APPLE_PMGR_GPU_GFX] == inherited_gfx,
          "abort restores full AFR/GFX snapshots exactly");
    check(!power.active && !power.committed && !power.recovery_required,
          "abort clears acquisition state");
}

static void test_gpu_power_preflight(void)
{
    struct fake_gpu_io fake;
    struct apple_pmgr_gpu_power power = {0};
    struct apple_pmgr_gpu_io io;

    /*
     * A ZERO GPX PS_MIN IS NORMAL AND MUST NOT BLOCK THE START.
     *
     * apple,min-state=<4> is a Linux DT policy that the Linux pmgr-pwrstate
     * driver PROGRAMS at probe; m1n1's pmgr_set_mode() never touches PS_MIN,
     * so on this boot chain GPX arrives with PS_MIN == 0. This core never
     * owns, writes, or gates GPX, so its floor cannot affect any transaction
     * performed here. Refusing on it turned an ordinary inherited register
     * into a hard, every-boot STATUS_DEVICE_NOT_READY at stage 10.
     */
    fake_gpu_init(&fake);
    fake.regs[APPLE_PMGR_GPU_GPX] &= ~APPLE_PMGR_PS_MIN_MASK;
    io = fake_gpu_ops(&fake);
    check(apple_pmgr_gpu_power_up(&io, &power) ==
              APPLE_PMGR_TRANSITION_OK,
          "inherited GPX minimum of zero does not block acquisition");
    check(fake.regs[APPLE_PMGR_GPU_GPX] ==
              (fake_gpu_default_gpx() & ~APPLE_PMGR_PS_MIN_MASK),
          "GPX is still never written");
    check(apple_pmgr_gpu_power_abort(&io, &power) ==
              APPLE_PMGR_TRANSITION_OK,
          "zero-GPX-min acquisition remains reversible");

    /*
     * All-ones is the one GPX value the retired PS_MIN gate caught by
     * accident: a dead or mis-mapped aperture decodes as a plausible ACTIVE
     * domain (target 0xf, actual 0xf), so it is now refused by value.
     */
    fake_gpu_init(&fake);
    fake.regs[APPLE_PMGR_GPU_GPX] = 0xffffffffu;
    io = fake_gpu_ops(&fake);
    check(apple_pmgr_gpu_power_up(&io, &power) ==
              APPLE_PMGR_TRANSITION_BLOCKED && fake.write_count == 0,
          "all-ones GPX (dead aperture) fails before writes");

    /* DEV_DISABLE and an invalid PS_TARGET still fail closed, unwritten. */
    fake_gpu_init(&fake);
    fake.regs[APPLE_PMGR_GPU_GPX] |= APPLE_PMGR_DEV_DISABLE;
    io = fake_gpu_ops(&fake);
    check(apple_pmgr_gpu_power_up(&io, &power) ==
              APPLE_PMGR_TRANSITION_BLOCKED && fake.write_count == 0,
          "device-disabled GPX fails before writes");

    fake_gpu_init(&fake);
    fake.regs[APPLE_PMGR_GPU_GPX] =
        (fake.regs[APPLE_PMGR_GPU_GPX] & ~APPLE_PMGR_PS_TARGET_MASK) | 0x7u;
    io = fake_gpu_ops(&fake);
    check(apple_pmgr_gpu_power_up(&io, &power) ==
              APPLE_PMGR_TRANSITION_BLOCKED && fake.write_count == 0,
          "invalid GPX target mode fails before writes");

    /* The parent really being down is still refused: that IS a readiness
     * fact, unlike PS_MIN. */
    fake_gpu_init(&fake);
    fake.regs[APPLE_PMGR_GPU_GPX] &= ~APPLE_PMGR_PS_ACTUAL_MASK;
    io = fake_gpu_ops(&fake);
    check(apple_pmgr_gpu_power_up(&io, &power) ==
              APPLE_PMGR_TRANSITION_BLOCKED && fake.write_count == 0,
          "power-gated GPX parent fails before writes");

    fake_gpu_init(&fake);
    fake.regs[APPLE_PMGR_GPU_AFR] &= ~APPLE_PMGR_PS_MIN_MASK;
    io = fake_gpu_ops(&fake);
    check(apple_pmgr_gpu_power_up(&io, &power) ==
              APPLE_PMGR_TRANSITION_OK &&
              apple_pmgr_ps_min(fake.regs[APPLE_PMGR_GPU_AFR]) ==
              APPLE_PMGR_PS_CLKGATE,
          "fresh inherited AFR minimum zero is programmed to four");
    check(apple_pmgr_gpu_power_abort(&io, &power) ==
              APPLE_PMGR_TRANSITION_OK &&
              apple_pmgr_ps_min(fake.regs[APPLE_PMGR_GPU_AFR]) == 0,
          "fresh-min acquisition abort restores inherited zero");

    fake_gpu_init(&fake);
    fake.regs[APPLE_PMGR_GPU_GPX] |= APPLE_PMGR_BUSY;
    io = fake_gpu_ops(&fake);
    check(apple_pmgr_gpu_power_up(&io, &power) ==
              APPLE_PMGR_TRANSITION_OK,
          "BUSY bit is not misclassified as parent-off");
    check(apple_pmgr_gpu_power_abort(&io, &power) ==
              APPLE_PMGR_TRANSITION_OK,
          "BUSY preflight acquisition remains reversible");
}

static void test_gpu_power_up_rollback(void)
{
    struct fake_gpu_io fake;
    struct apple_pmgr_gpu_power power = {0};
    struct apple_pmgr_gpu_io io;

    fake_gpu_init(&fake);
    fake.fail_read_domain = APPLE_PMGR_GPU_AFR;
    fake.fail_read_number = 3; /* preflight, source, post-write poll */
    io = fake_gpu_ops(&fake);
    check(apple_pmgr_gpu_power_up(&io, &power) ==
              APPLE_PMGR_TRANSITION_IO,
          "AFR post-write read failure reported");
    check(!power.active && !power.recovery_required &&
              apple_pmgr_ps_actual(fake.regs[APPLE_PMGR_GPU_AFR]) == 0,
          "failed AFR write is restored");

    fake_gpu_init(&fake);
    fake.fail_read_domain = APPLE_PMGR_GPU_GFX;
    fake.fail_read_number = 2; /* source, post-write poll */
    io = fake_gpu_ops(&fake);
    check(apple_pmgr_gpu_power_up(&io, &power) ==
              APPLE_PMGR_TRANSITION_IO,
          "GFX post-write read failure reported");
    check(!power.active && !power.recovery_required &&
              apple_pmgr_ps_actual(fake.regs[APPLE_PMGR_GPU_AFR]) == 0 &&
              apple_pmgr_ps_actual(fake.regs[APPLE_PMGR_GPU_GFX]) == 0,
          "failed GFX then prior AFR restore in reverse order");
}

static void test_gpu_power_down_rollback(void)
{
    struct fake_gpu_io fake;
    struct apple_pmgr_gpu_power power = {0};
    struct apple_pmgr_gpu_io io;

    fake_gpu_init(&fake);
    io = fake_gpu_ops(&fake);
    check(apple_pmgr_gpu_power_up(&io, &power) == 0,
          "setup active GPU for down rollback");
    check(apple_pmgr_gpu_enable_auto(&io, &power) == 0,
          "enable auto-PM for down rollback");
    check(apple_pmgr_gpu_power_commit(&power) == 0,
          "commit setup GPU for down rollback");
    fake.write_count = 0;
    for (uint32_t i = 0; i < APPLE_PMGR_GPU_DOMAIN_COUNT; i++)
        fake.reads[i] = 0;
    fake.fail_read_domain = APPLE_PMGR_GPU_GFX;
    fake.fail_read_number = 2;
    check(apple_pmgr_gpu_power_down(&io, &power) ==
              APPLE_PMGR_TRANSITION_IO,
          "GFX down post-write failure reported");
    check(power.active && !power.recovery_required,
          "failed GFX down retains active ownership");
    check_gpu_active(&fake, "failed GFX down restores active state");

    fake.fail_read_domain = -1;
    check(apple_pmgr_gpu_power_down(&io, &power) == 0,
          "down succeeds after reversible failure");
    check(apple_pmgr_gpu_power_up(&io, &power) == 0,
          "setup active GPU for AFR down rollback");
    check(apple_pmgr_gpu_enable_auto(&io, &power) == 0,
          "enable auto-PM for AFR down rollback");
    check(apple_pmgr_gpu_power_commit(&power) == 0,
          "commit setup GPU for AFR down rollback");
    fake.write_count = 0;
    for (uint32_t i = 0; i < APPLE_PMGR_GPU_DOMAIN_COUNT; i++)
        fake.reads[i] = 0;
    fake.fail_read_domain = APPLE_PMGR_GPU_AFR;
    fake.fail_read_number = 2;
    check(apple_pmgr_gpu_power_down(&io, &power) ==
              APPLE_PMGR_TRANSITION_IO,
          "AFR down post-write failure reported");
    check(power.active && !power.recovery_required,
          "failed AFR down retains active ownership");
    check_gpu_active(&fake,
          "failed AFR then prior GFX restore in reverse order");
}

static void test_gpu_power_recovery_latch(void)
{
    struct fake_gpu_io fake;
    struct apple_pmgr_gpu_power power = {0};
    struct apple_pmgr_gpu_io io;

    fake_gpu_init(&fake);
    fake.fail_read_domain = APPLE_PMGR_GPU_GFX;
    fake.fail_read_number = 2; /* fail after the GFX write */
    fake.fail_write_number = 4; /* then fail restoring GFX snapshot */
    io = fake_gpu_ops(&fake);
    check(apple_pmgr_gpu_power_up(&io, &power) ==
              APPLE_PMGR_TRANSITION_RECOVERY_REQUIRED,
          "failed snapshot restore requires recovery");
    check(power.active && !power.committed && power.recovery_required,
          "recovery latch prevents blind retry");
    check(apple_pmgr_gpu_power_up(&io, &power) ==
              APPLE_PMGR_TRANSITION_INVALID,
          "recovery-latched acquisition cannot retry");
}

static void test_gpu_power_timeout_and_auto_failure(void)
{
    struct fake_gpu_io fake;
    struct apple_pmgr_gpu_power power = {0};
    struct apple_pmgr_gpu_io io;

    fake_gpu_init(&fake);
    fake.no_settle_domain = APPLE_PMGR_GPU_AFR;
    io = fake_gpu_ops(&fake);
    check(apple_pmgr_gpu_power_up(&io, &power) ==
              APPLE_PMGR_TRANSITION_TIMEOUT,
          "AFR timeout reported after bounded poll");
    check(fake.stalls == APPLE_PMGR_LINUX_POLL_TIMEOUT_US &&
              !power.active && !power.recovery_required,
          "AFR timeout uses exact 100us bound and restores");

    fake_gpu_init(&fake);
    fake.no_settle_domain = APPLE_PMGR_GPU_GFX;
    io = fake_gpu_ops(&fake);
    check(apple_pmgr_gpu_power_up(&io, &power) ==
              APPLE_PMGR_TRANSITION_TIMEOUT,
          "GFX timeout reported after bounded poll");
    check(fake.stalls == APPLE_PMGR_LINUX_POLL_TIMEOUT_US &&
              !power.active && !power.recovery_required,
          "GFX timeout restores failed GFX then AFR");

    fake_gpu_init(&fake);
    io = fake_gpu_ops(&fake);
    check(apple_pmgr_gpu_power_up(&io, &power) ==
              APPLE_PMGR_TRANSITION_OK,
          "forced-active bootstrap succeeds before AUTO failure");
    fake.fail_write_number = fake.write_count + 2; /* AFR AUTO after GFX */
    check(apple_pmgr_gpu_enable_auto(&io, &power) ==
              APPLE_PMGR_TRANSITION_IO,
          "AUTO_ENABLE write failure reported");
    check(power.active && !power.auto_enabled && !power.recovery_required,
          "AUTO_ENABLE failure retains uncommitted power ownership");
    check_gpu_forced_active(&fake,
                            "AUTO_ENABLE failure restores forced-active state");
}

static void test_gpu_power_min_write_failure(void)
{
    struct fake_gpu_io fake;
    struct apple_pmgr_gpu_power power = {0};
    struct apple_pmgr_gpu_io io;
    uint32_t inherited_afr;

    fake_gpu_init(&fake);
    fake.regs[APPLE_PMGR_GPU_AFR] &= ~APPLE_PMGR_PS_MIN_MASK;
    inherited_afr = fake.regs[APPLE_PMGR_GPU_AFR];
    fake.fail_write_number = 1;
    io = fake_gpu_ops(&fake);
    check(apple_pmgr_gpu_power_up(&io, &power) ==
              APPLE_PMGR_TRANSITION_IO,
          "AFR PS_MIN write failure is reported");
    check(fake.regs[APPLE_PMGR_GPU_AFR] == inherited_afr &&
              !power.active && !power.recovery_required,
          "failed AFR PS_MIN write leaves inherited state unchanged");

    fake_gpu_init(&fake);
    fake.regs[APPLE_PMGR_GPU_AFR] &= ~APPLE_PMGR_PS_MIN_MASK;
    inherited_afr = fake.regs[APPLE_PMGR_GPU_AFR];
    fake.fail_read_domain = APPLE_PMGR_GPU_AFR;
    fake.fail_read_number = 2; /* post-PS_MIN verification read */
    io = fake_gpu_ops(&fake);
    check(apple_pmgr_gpu_power_up(&io, &power) ==
              APPLE_PMGR_TRANSITION_IO,
          "AFR PS_MIN verification read failure is reported");
    check(fake.regs[APPLE_PMGR_GPU_AFR] == inherited_afr &&
              !power.active && !power.recovery_required,
          "post-min read failure restores full inherited AFR snapshot");
}

static void test_transition_polling(void)
{
    struct apple_pmgr_transition transition = {0};

    check(apple_pmgr_transition_prepare(&transition, APPLE_PMGR_PS_ACTIVE) ==
              APPLE_PMGR_TRANSITION_OK,
          "prepare polling transition");
    check(apple_pmgr_transition_bind_snapshot(&transition, 0) ==
              APPLE_PMGR_TRANSITION_OK,
          "bind polling transition");
    check(apple_pmgr_transition_mark_written(&transition) ==
              APPLE_PMGR_TRANSITION_OK,
          "record external write");
    check(!apple_pmgr_transition_is_reversible(&transition),
          "written transition is not locally reversible");
    check(apple_pmgr_transition_cancel(&transition) ==
              APPLE_PMGR_TRANSITION_NOT_REVERSIBLE,
          "cannot pretend to cancel after write");
    check(apple_pmgr_transition_observe(&transition, 0x0fu) ==
              APPLE_PMGR_TRANSITION_PENDING,
          "target field alone does not settle");
    check(transition.observations == 1,
          "pending observation counted");
    check(apple_pmgr_transition_observe(&transition, 0xffu) ==
              APPLE_PMGR_TRANSITION_OK,
          "active actual mode settles");
    check(transition.phase == APPLE_PMGR_TRANSITION_SETTLED &&
              transition.observations == 2,
          "settled phase retains bounded poll evidence");
    check(apple_pmgr_transition_observe(&transition, 0xffu) ==
              APPLE_PMGR_TRANSITION_INVALID,
          "settled transition cannot be observed twice");
}

static void test_transition_timeout(void)
{
    struct apple_pmgr_transition transition = {0};

    check(apple_pmgr_transition_prepare(&transition, APPLE_PMGR_PS_CLKGATE) ==
              APPLE_PMGR_TRANSITION_OK,
          "prepare timeout transition");
    check(apple_pmgr_transition_bind_snapshot(&transition, 0) ==
              APPLE_PMGR_TRANSITION_OK,
          "bind timeout transition");
    check(apple_pmgr_transition_mark_written(&transition) ==
              APPLE_PMGR_TRANSITION_OK,
          "mark timeout write");
    for (uint32_t i = 1; i < APPLE_PMGR_POLL_TIMEOUT; i++)
        check(apple_pmgr_transition_observe(&transition, 0) ==
                  APPLE_PMGR_TRANSITION_PENDING,
              "pre-timeout sample stays pending");
    check(apple_pmgr_transition_observe(&transition, 0) ==
              APPLE_PMGR_TRANSITION_TIMEOUT,
          "timeout occurs at exact m1n1 bound");
    check(transition.phase == APPLE_PMGR_TRANSITION_FAILED &&
              transition.observations == APPLE_PMGR_POLL_TIMEOUT,
          "timeout evidence retained");
    check(apple_pmgr_transition_cancel(&transition) ==
              APPLE_PMGR_TRANSITION_NOT_REVERSIBLE,
          "timed-out external write requires platform recovery");
}

/*
 * The trace is the ONLY thing that can name a power-up failure on a machine
 * with no kernel debugger: power.c collapses every BLOCKED return onto one
 * NTSTATUS. Pin the (step, rc) discriminator and the raw snapshots for each
 * distinct BLOCKED site, plus the "NULL trace behaves identically" rule.
 */
static void test_gpu_power_up_trace(void)
{
    struct fake_gpu_io fake;
    struct apple_pmgr_gpu_power power = {0};
    struct apple_pmgr_gpu_io io;
    struct apple_pmgr_gpu_trace trace;

    /* Step numbers are published in a REG_BINARY record and decoded from a
     * hex dump; they are appended, never renumbered. */
    check((int)APPLE_PMGR_GPU_UP_STEP_NONE == 0 &&
              (int)APPLE_PMGR_GPU_UP_STEP_ARGUMENT == 1 &&
              (int)APPLE_PMGR_GPU_UP_STEP_GPX_READ == 2 &&
              (int)APPLE_PMGR_GPU_UP_STEP_GPX_DEAD == 3 &&
              (int)APPLE_PMGR_GPU_UP_STEP_GPX_DEV_DISABLED == 4 &&
              (int)APPLE_PMGR_GPU_UP_STEP_GPX_TARGET_INVALID == 5 &&
              (int)APPLE_PMGR_GPU_UP_STEP_GPX_ACTUAL == 6 &&
              (int)APPLE_PMGR_GPU_UP_STEP_AFR_READ == 7 &&
              (int)APPLE_PMGR_GPU_UP_STEP_AFR_TARGET_INVALID == 8 &&
              (int)APPLE_PMGR_GPU_UP_STEP_AFR_MIN_WRITE == 9 &&
              (int)APPLE_PMGR_GPU_UP_STEP_AFR_MIN_READBACK == 10 &&
              (int)APPLE_PMGR_GPU_UP_STEP_AFR_MIN_NOT_STICKY == 11 &&
              (int)APPLE_PMGR_GPU_UP_STEP_AFR_ACTIVATE == 12 &&
              (int)APPLE_PMGR_GPU_UP_STEP_GFX_ACTIVATE == 13 &&
              (int)APPLE_PMGR_GPU_UP_STEP_ROLLBACK == 14 &&
              (int)APPLE_PMGR_GPU_UP_STEP_COMPLETE == 15,
          "power-up step numbering is append-only");

    /* Success carries every snapshot the sequence read. */
    fake_gpu_init(&fake);
    fake.regs[APPLE_PMGR_GPU_AFR] &= ~APPLE_PMGR_PS_MIN_MASK;
    io = fake_gpu_ops(&fake);
    check(apple_pmgr_gpu_power_up_traced(&io, &power, &trace) ==
              APPLE_PMGR_TRANSITION_OK,
          "traced power-up succeeds");
    check(trace.step == (uint32_t)APPLE_PMGR_GPU_UP_STEP_COMPLETE &&
              trace.rc == APPLE_PMGR_TRANSITION_OK,
          "success traces COMPLETE/OK");
    check(trace.gpx == fake_gpu_default_gpx(),
          "success trace carries the inherited GPX snapshot");
    check(apple_pmgr_ps_min(trace.afr) == 0 &&
              apple_pmgr_ps_min(trace.afr_after_min) ==
              APPLE_PMGR_PS_CLKGATE,
          "success trace shows the AFR PS_MIN program taking effect");
    check(apple_pmgr_gpu_power_abort(&io, &power) ==
              APPLE_PMGR_TRANSITION_OK, "traced acquisition is reversible");

    /* Dead aperture. */
    fake_gpu_init(&fake);
    fake.regs[APPLE_PMGR_GPU_GPX] = 0xffffffffu;
    io = fake_gpu_ops(&fake);
    check(apple_pmgr_gpu_power_up_traced(&io, &power, &trace) ==
              APPLE_PMGR_TRANSITION_BLOCKED &&
              trace.step == (uint32_t)APPLE_PMGR_GPU_UP_STEP_GPX_DEAD &&
              trace.rc == APPLE_PMGR_TRANSITION_BLOCKED &&
              trace.observed == 0xffffffffu && trace.gpx == 0xffffffffu,
          "dead GPX aperture traces GPX_DEAD with the raw value");

    /* Parent down. */
    fake_gpu_init(&fake);
    fake.regs[APPLE_PMGR_GPU_GPX] &= ~APPLE_PMGR_PS_ACTUAL_MASK;
    io = fake_gpu_ops(&fake);
    check(apple_pmgr_gpu_power_up_traced(&io, &power, &trace) ==
              APPLE_PMGR_TRANSITION_BLOCKED &&
              trace.step == (uint32_t)APPLE_PMGR_GPU_UP_STEP_GPX_ACTUAL,
          "power-gated GPX traces GPX_ACTUAL");

    /* DEV_DISABLE. */
    fake_gpu_init(&fake);
    fake.regs[APPLE_PMGR_GPU_GPX] |= APPLE_PMGR_DEV_DISABLE;
    io = fake_gpu_ops(&fake);
    check(apple_pmgr_gpu_power_up_traced(&io, &power, &trace) ==
              APPLE_PMGR_TRANSITION_BLOCKED &&
              trace.step ==
                  (uint32_t)APPLE_PMGR_GPU_UP_STEP_GPX_DEV_DISABLED,
          "device-disabled GPX traces GPX_DEV_DISABLED");

    /* AFR target garbage. */
    fake_gpu_init(&fake);
    fake.regs[APPLE_PMGR_GPU_AFR] =
        (fake.regs[APPLE_PMGR_GPU_AFR] & ~APPLE_PMGR_PS_TARGET_MASK) | 0x7u;
    io = fake_gpu_ops(&fake);
    check(apple_pmgr_gpu_power_up_traced(&io, &power, &trace) ==
              APPLE_PMGR_TRANSITION_BLOCKED &&
              trace.step ==
                  (uint32_t)APPLE_PMGR_GPU_UP_STEP_AFR_TARGET_INVALID &&
              trace.afr == fake.regs[APPLE_PMGR_GPU_AFR],
          "invalid AFR target traces AFR_TARGET_INVALID with the snapshot");

    /* GFX never settles: TIMEOUT at the GFX step, with the poll budget. */
    fake_gpu_init(&fake);
    fake.no_settle_domain = APPLE_PMGR_GPU_GFX;
    io = fake_gpu_ops(&fake);
    check(apple_pmgr_gpu_power_up_traced(&io, &power, &trace) ==
              APPLE_PMGR_TRANSITION_TIMEOUT &&
              trace.step == (uint32_t)APPLE_PMGR_GPU_UP_STEP_GFX_ACTIVATE &&
              trace.rc == APPLE_PMGR_TRANSITION_TIMEOUT &&
              trace.poll_us == APPLE_PMGR_LINUX_POLL_TIMEOUT_US,
          "unsettled GFX traces GFX_ACTIVATE/TIMEOUT with the poll budget");

    /* Argument refusal is distinguishable from any register fact. */
    fake_gpu_init(&fake);
    io = fake_gpu_ops(&fake);
    power = (struct apple_pmgr_gpu_power){0};
    power.active = true;
    check(apple_pmgr_gpu_power_up_traced(&io, &power, &trace) ==
              APPLE_PMGR_TRANSITION_INVALID &&
              trace.step == (uint32_t)APPLE_PMGR_GPU_UP_STEP_ARGUMENT &&
              trace.gpx == 0,
          "argument refusal traces ARGUMENT and reads nothing");

    /* A NULL trace must not change a single outcome. */
    fake_gpu_init(&fake);
    power = (struct apple_pmgr_gpu_power){0};
    io = fake_gpu_ops(&fake);
    check(apple_pmgr_gpu_power_up_traced(&io, &power, NULL) ==
              APPLE_PMGR_TRANSITION_OK,
          "NULL trace behaves exactly like the untraced entry point");
    check(apple_pmgr_gpu_power_abort(&io, &power) ==
              APPLE_PMGR_TRANSITION_OK, "NULL-trace acquisition reversible");
}

static void test_bounded_drive_pending_gate_and_pwrgate_bits(void)
{
    struct fake_gpu_io fake;
    struct apple_pmgr_gpu_io io;
    uint32_t observed = 0;

    fake_gpu_init(&fake);
    io = fake_gpu_ops(&fake);
    fake.regs[APPLE_PMGR_GPU_GFX] = 0xf0u;
    check(apple_pmgr_gpu_drive_bounded(
              &io, APPLE_PMGR_GPU_GFX, APPLE_PMGR_PS_ACTIVE, 10, 1,
              &observed) == APPLE_PMGR_TRANSITION_OK &&
          fake.write_count == 1 && observed == 0xffu,
          "cancel a pending gate even while GFX still reads active");
    fake.regs[APPLE_PMGR_GPU_GFX] = 0x0fu;
    check(apple_pmgr_gpu_drive_bounded(
              &io, APPLE_PMGR_GPU_GFX, APPLE_PMGR_PS_PWRGATE, 10, 1,
              &observed) == APPLE_PMGR_TRANSITION_OK &&
          fake.write_count == 2 && observed == 0u,
          "cancel a pending wake before claiming the power gate");
    fake.regs[APPLE_PMGR_GPU_GFX] = 0x0f001300u;
    check(apple_pmgr_gpu_drive_bounded(
              &io, APPLE_PMGR_GPU_GFX, APPLE_PMGR_PS_PWRGATE, 10, 1,
              &observed) == APPLE_PMGR_TRANSITION_OK &&
          fake.write_count == 2 && observed == 0x0f001300u,
          "PWRGATE accepts hardware-asserted PS_RESET without false timeout");
    fake.regs[APPLE_PMGR_GPU_GFX] = 0x0f000800u;
    check(apple_pmgr_gpu_drive_bounded(
              &io, APPLE_PMGR_GPU_GFX, APPLE_PMGR_PS_PWRGATE, 10, 1,
              &observed) == APPLE_PMGR_TRANSITION_OK &&
          fake.write_count == 2 && observed == 0x0f000800u,
          "PWRGATE accepts BUSY bit without false timeout");
    fake.regs[APPLE_PMGR_GPU_GFX] = 0x1f0003ffu;
    check(apple_pmgr_gpu_drive_bounded(
              &io, APPLE_PMGR_GPU_GFX, APPLE_PMGR_PS_ACTIVE, 10, 1,
              &observed) == APPLE_PMGR_TRANSITION_OK &&
          fake.write_count == 3 && (observed & APPLE_PMGR_AUTO_ENABLE) == 0u,
          "bounded drive clears AUTO_ENABLE to claim manual ACTIVE");
    fake.regs[APPLE_PMGR_GPU_GFX] = 0x0f00084fu;
    fake.no_settle_domain = APPLE_PMGR_GPU_GFX;
    check(apple_pmgr_gpu_drive_bounded(
              &io, APPLE_PMGR_GPU_GFX, APPLE_PMGR_PS_ACTIVE, 10, 1,
              &observed) == APPLE_PMGR_TRANSITION_TIMEOUT &&
          observed == 0x0f00084fu,
          "wedged CLKGATE domain never claims ACTIVE");
}

int main(void)
{
    test_bounded_drive_pending_gate_and_pwrgate_bits();
    test_fields();
    test_extract();
    test_set_mode_value();
    test_mode_reached();
    test_status();
    test_reversible_transition();
    test_transition_validation();
    test_transition_polling();
    test_transition_timeout();
    test_gpu_power_sequence();
    test_gpu_power_acquisition_abort();
    test_gpu_power_preflight();
    test_gpu_power_up_rollback();
    test_gpu_power_down_rollback();
    test_gpu_power_recovery_latch();
    test_gpu_power_timeout_and_auto_failure();
    test_gpu_power_min_write_failure();
    test_gpu_power_up_trace();
    printf("apple-pmgr: power-state register contract passed\n");
    return 0;
}
