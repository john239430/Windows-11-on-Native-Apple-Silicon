/* SPDX-License-Identifier: MIT */
#ifndef NTASI_APPLE_AOP_BOOT_CORE_H
#define NTASI_APPLE_AOP_BOOT_CORE_H

/*
 * AOP coprocessor boot contract, host-testable seam.
 *
 * Clean-room C reimplementation of the boot behaviour documented by
 * drivers/soc/apple/aop.rs (patch_bootargs / start_cpu, :778-808) at Asahi
 * linux-asahi 030248d39b401c94695c9f7df2fed630d35120cd and by the
 * MIT-licensed m1n1 proxyclient module m1n1/fw/aop/base.py (AOPBootargs,
 * AOPBase._bootargs_span).  See LICENSES.md.
 *
 * ==========================================================================
 * WHAT "BOOTING THE AOP" ACTUALLY MEANS -- and what it does not
 * ==========================================================================
 * Neither reference implementation loads AOP firmware and neither constructs a
 * bootargs blob.  The image and its bootargs are already in AOP SRAM when the
 * OS gets there; this is visible in the ADT as
 * /arm-io/aop/iop-aop-nub `pre-loaded = 1`, `firmware-name = mac14jaop`,
 * `region-base = 0x2a6c00000`, `region-size = 0x250000`, and four
 * `segment-ranges` entries whose __TEXT/__DATA segments are inside that SRAM.
 *
 * All the OS does is:
 *   1. read a u32 at SRAM + 0x22c -- the *offset* of the bootargs blob;
 *   2. read a u32 at SRAM + 0x230 -- its *length*;
 *   3. walk the blob's {u32 key, u32 length, length bytes} records and
 *      overwrite the values of four keys in place;
 *   4. set CPU_RUN (bit 4) in ASC + 0x44.
 *
 * The keys are FourCCs compared as little-endian u32 reads of the stored
 * bytes, so "EC0p" appears in memory as the ASCII bytes 'p','0','C','E'.
 * m1n1's experiment scripts spell them that way ('p0CE', 'laCn', 'gila',
 * 'tPOA'); this module takes the FourCC and does the byte order itself.
 *
 * ==========================================================================
 * OPEN QUESTION: is the AOP already running when Windows starts?
 * ==========================================================================
 * NOT ANSWERABLE OFFLINE, and this module is built so that one boot answers
 * it without risking anything.  What is known:
 *
 *  - VERIFIED: the firmware image is pre-placed.  `pre-loaded = 1` is on the
 *    AOP nub -- but it is also on ans, smc, sio, dcp0, isp0, mtp, pmp and the
 *    acio nubs, several of which this project demonstrably has to start
 *    itself.  So `pre-loaded` says "the image is staged", not "the core runs".
 *    Treating it as evidence of a running core would be a mistake.
 *  - VERIFIED: aop.rs does NOT detect a running core.  It patches bootargs
 *    unconditionally, then read-modify-writes CPU_RUN and *discards the
 *    result* (`let _ = data.start_cpu(...)`).  Setting an already-set bit is
 *    harmless; patching the bootargs of an already-running core is not.
 *  - VERIFIED: the AOP has no power domain.  Its ADT node's `clock-gates` and
 *    `power-gates` are both empty and there is no ps_aop in the T602x PMGR, so
 *    there is no "is the block even powered" question to answer first.
 *
 * THE ONE-SHOT MEASUREMENT that settles it, in the exact order to perform it,
 * all reads and no writes:
 *
 *    r1 = read32(ASC_BASE + 0x44)            ; CPU_CONTROL
 *    r2 = read32(ASC_BASE + 0x114)           ; I2A (IOP->AP) mailbox control
 *    r3 = read32(ASC_BASE + 0x110)           ; A2I (AP->IOP) mailbox control
 *    r4 = read32(SRAM_BASE + 0x22c)          ; bootargs offset
 *    r5 = read32(SRAM_BASE + 0x230)          ; bootargs length
 *
 *  Expected values and what each one proves:
 *    r1 & 0x10 == 0x10  -> the core was released by the boot chain: ATTACH.
 *    r1 & 0x10 == 0     -> the core is held in reset: COLD_BOOT is correct and
 *                          is exactly what Linux does.
 *    r2 bit 17 (EMPTY) clear -> the IOP has already queued messages nobody
 *                          read; a previous owner left the mailbox dirty and
 *                          it must be drained before HELLO.
 *    r4 in (0, 0x250000) and r5 in (0, 0x250000 - r4] -> the SRAM window is
 *                          mapped where we think it is.  If r4/r5 are 0 or
 *                          0xffffffff the mapping is wrong and NOTHING should
 *                          be written.
 *
 *  The driver performs exactly these reads in PrepareHardware, publishes all
 *  five in its telemetry IOCTL, and picks its path from them.  Both paths are
 *  implemented.  UNTESTED-ON-HARDWARE: both of them -- this driver has never
 *  run on the machine.  Between them, ATTACH is the *safer* one because it
 *  writes nothing; COLD_BOOT is the *better attested* one because it is
 *  byte-for-byte what Linux does on this SoC.
 *
 * No MMIO, no WDK dependency, no allocation.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "AppleAopAudioCore.h"

/* -- bootargs blob ------------------------------------------------------- */

#define NTASI_AOP_BOOTARG_RECORD_HEADER 8u
#define NTASI_AOP_BOOTARGS_MAX_RECORDS  128u

struct ntasi_aop_bootarg {
    uint32_t key;    /* FourCC, big-endian packed (ntasi_aop_fourcc order) */
    uint32_t offset; /* byte offset of the value inside the blob            */
    uint32_t size;   /* value length in bytes                               */
};

/*
 * Walk the blob.  Fails on any record that runs past the end and on a blob
 * whose records do not tile it exactly -- m1n1's parser raises for the same
 * condition ("blob overran during parsing"), and a partially-parsed bootargs
 * blob is not something to patch.
 */
int ntasi_aop_bootargs_index(const uint8_t *blob, size_t length,
                             struct ntasi_aop_bootarg *out, size_t capacity,
                             size_t *out_count);

int ntasi_aop_bootargs_find(const uint8_t *blob, size_t length, uint32_t key,
                            uint32_t *out_offset, uint32_t *out_size);

struct ntasi_aop_bootarg_patch {
    uint32_t key;
    uint64_t value;
};

/*
 * Apply patches in place.  A key that is absent is skipped (aop.rs does the
 * same), but `out_applied` reports how many landed so the caller can refuse to
 * boot a firmware whose bootargs do not carry the keys it expects.  A value
 * too wide for its field is an error rather than a silent truncation --
 * aop.rs truncates, which would quietly halve EC0p on a 4-byte field.
 */
int ntasi_aop_bootargs_patch(uint8_t *blob, size_t length,
                             const struct ntasi_aop_bootarg_patch *patches, size_t count,
                             size_t *out_applied);

/* SoC values from aop.rs HW_CFG_T6000 / HW_CFG_T6020. */
#define NTASI_AOP_BOOTARG_EC0P_T6000 0x020000ull
#define NTASI_AOP_BOOTARG_EC0P_T6020 0x010000000000ull
#define NTASI_AOP_BOOTARG_NCAL_T6020 0x0ull
#define NTASI_AOP_BOOTARG_ALIG_T6020 64ull
#define NTASI_AOP_BOOTARG_AOPT_T6020 0ull

#define NTASI_AOP_BOOTARG_PATCH_COUNT 4u

/* Fill `out` (4 entries) with the T6020 patch set. */
int ntasi_aop_bootargs_t6020_patches(struct ntasi_aop_bootarg_patch *out, size_t capacity);
int ntasi_aop_bootargs_t6000_patches(struct ntasi_aop_bootarg_patch *out, size_t capacity);

/* -- boot decision ------------------------------------------------------- */

enum ntasi_aop_boot_mode {
    NTASI_AOP_BOOT_ATTACH = 0,    /* core already running: touch nothing */
    NTASI_AOP_BOOT_COLD = 1,      /* held in reset: patch bootargs, set CPU_RUN */
    NTASI_AOP_BOOT_REFUSE = 2,    /* evidence is inconsistent: do not write */
};

enum ntasi_aop_boot_reason {
    NTASI_AOP_BOOT_REASON_CPU_RUN_SET = 0,
    NTASI_AOP_BOOT_REASON_CPU_RUN_CLEAR = 1,
    NTASI_AOP_BOOT_REASON_BOOTARGS_IMPLAUSIBLE = 2,
    NTASI_AOP_BOOT_REASON_MAILBOX_DIRTY = 3,
    NTASI_AOP_BOOT_REASON_POLICY_FORCED = 4,
    NTASI_AOP_BOOT_REASON_SRAM_TOO_SMALL = 5,
};

enum ntasi_aop_boot_policy {
    NTASI_AOP_BOOT_POLICY_AUTO = 0,
    NTASI_AOP_BOOT_POLICY_FORCE_ATTACH = 1,
    NTASI_AOP_BOOT_POLICY_FORCE_COLD = 2,
    NTASI_AOP_BOOT_POLICY_PROBE_ONLY = 3, /* measure and report, never write */
};

struct ntasi_aop_boot_probe {
    uint32_t cpu_control;     /* ASC + 0x44                       */
    uint32_t i2a_control;     /* ASC + 0x114                      */
    uint32_t a2i_control;     /* ASC + 0x110                      */
    uint32_t bootargs_offset; /* SRAM + 0x22c                     */
    uint32_t bootargs_size;   /* SRAM + 0x230                     */
    uint32_t sram_length;     /* length of the mapped SRAM window */
};

struct ntasi_aop_boot_plan {
    enum ntasi_aop_boot_mode   mode;
    enum ntasi_aop_boot_reason reason;
    bool                       cpu_running;
    bool                       mailbox_dirty; /* IOP has unread messages queued */
    bool                       bootargs_plausible;
};

/* True when CPU_RUN is set in a CPU_CONTROL read-back. */
bool ntasi_aop_cpu_running(uint32_t cpu_control);

/* The value to write back to CPU_CONTROL to release the core. */
uint32_t ntasi_aop_cpu_run_value(uint32_t cpu_control);

/* What a D0 entry finds. D3 does not stop the AOP; hibernation does. */
enum ntasi_aop_resume_action {
    NTASI_AOP_RESUME_LIVE = 0,    /* still running, the old session is valid  */
    NTASI_AOP_RESUME_RESTART = 1, /* halted by hibernation: boot it again     */
    NTASI_AOP_RESUME_LOST = 2,    /* halted for no known reason: stay stopped */
};

/*
 * hibernated: the matching D0 exit was part of entering hibernation. An aborted
 * hibernation also sets it, and then the AOP is still running. Without it a
 * halted AOP was stopped by something else, and nothing staged its firmware
 * and bootargs afresh, so it must not be released.
 */
enum ntasi_aop_resume_action ntasi_aop_resume_plan(uint32_t cpu_control, bool hibernated);

int ntasi_aop_boot_plan(const struct ntasi_aop_boot_probe *probe,
                        enum ntasi_aop_boot_policy policy,
                        struct ntasi_aop_boot_plan *out);

#endif /* NTASI_APPLE_AOP_BOOT_CORE_H */
