/* SPDX-License-Identifier: MIT */
/*
 * AOP coprocessor boot contract.  See AppleAopBootCore.h for provenance, for
 * what "booting the AOP" actually means, and for the exact one-shot
 * measurement that answers "is it already running?".
 */

#include <string.h>

#include "AppleAopBootCore.h"

/* Mailbox control bits, matching ../AppleRtkit/AppleAscCore.h. */
#define AOP_MBOX_CONTROL_EMPTY (1u << 17)

static uint32_t get32(const uint8_t *p, size_t off)
{
    return (uint32_t)p[off] | ((uint32_t)p[off + 1] << 8) | ((uint32_t)p[off + 2] << 16) |
           ((uint32_t)p[off + 3] << 24);
}

/* -- bootargs blob ------------------------------------------------------- */

int ntasi_aop_bootargs_index(const uint8_t *blob, size_t length,
                             struct ntasi_aop_bootarg *out, size_t capacity,
                             size_t *out_count)
{
    size_t offset = 0;
    size_t count = 0;

    if (blob == NULL || out_count == NULL)
        return NTASI_AOP_ERR_ARGUMENT;
    /*
     * The AOP bootargs blob is NOT 4-aligned in general: a record value may be
     * an odd width (a one-byte flag), so the tiled total is frequently odd.
     * m1n1's own reference parser (proxyclient/m1n1/fw/aop/base.py) imposes no
     * %4 constraint and reads sizes like 0x2ae straight from SRAM+0x230; the
     * real t6020 blob measured on J414s is 0x281.  Requiring 4-alignment here
     * rejected every genuine blob and left the coprocessor parked.  The record
     * bounds checks below keep every read inside `length`, so an unaligned
     * length is safe.
     */
    if (length == 0)
        return NTASI_AOP_ERR_MALFORMED;

    while (offset < length) {
        uint32_t key;
        uint32_t size;

        if (length - offset < NTASI_AOP_BOOTARG_RECORD_HEADER)
            return NTASI_AOP_ERR_MALFORMED;

        /*
         * The stored key is a little-endian u32 read, which by construction
         * equals the *big-endian* FourCC pack: aop.rs:789 compares
         * u32::from_le_bytes(bytes) directly against from_fourcc(b"EC0p").
         * That is why "EC0p" appears in memory as the bytes 'p','0','C','E'
         * and why m1n1's scripts spell the key 'p0CE'.  No swap is needed
         * here; callers deal in ntasi_aop_fourcc() values throughout.
         */
        key = get32(blob, offset);
        size = get32(blob, offset + 4u);
        offset += NTASI_AOP_BOOTARG_RECORD_HEADER;

        if (size > length - offset)
            return NTASI_AOP_ERR_MALFORMED;

        if (count >= NTASI_AOP_BOOTARGS_MAX_RECORDS)
            return NTASI_AOP_ERR_CAPACITY;

        if (out != NULL) {
            if (count >= capacity)
                return NTASI_AOP_ERR_CAPACITY;
            out[count].key = key;
            out[count].offset = (uint32_t)offset;
            out[count].size = size;
        }
        count++;
        offset += size;
    }

    /* m1n1 raises "blob overran during parsing" for anything but exact tiling. */
    if (offset != length)
        return NTASI_AOP_ERR_MALFORMED;

    *out_count = count;
    return NTASI_AOP_OK;
}

int ntasi_aop_bootargs_find(const uint8_t *blob, size_t length, uint32_t key,
                            uint32_t *out_offset, uint32_t *out_size)
{
    struct ntasi_aop_bootarg records[NTASI_AOP_BOOTARGS_MAX_RECORDS];
    size_t count = 0;
    size_t i;
    int rc;

    if (out_offset == NULL || out_size == NULL)
        return NTASI_AOP_ERR_ARGUMENT;

    rc = ntasi_aop_bootargs_index(blob, length, records, NTASI_AOP_BOOTARGS_MAX_RECORDS,
                                  &count);
    if (rc != NTASI_AOP_OK)
        return rc;

    for (i = 0; i < count; i++) {
        if (records[i].key != key)
            continue;
        *out_offset = records[i].offset;
        *out_size = records[i].size;
        return NTASI_AOP_OK;
    }
    return NTASI_AOP_ERR_MISMATCH;
}

int ntasi_aop_bootargs_patch(uint8_t *blob, size_t length,
                             const struct ntasi_aop_bootarg_patch *patches, size_t count,
                             size_t *out_applied)
{
    struct ntasi_aop_bootarg records[NTASI_AOP_BOOTARGS_MAX_RECORDS];
    size_t record_count = 0;
    size_t applied = 0;
    size_t i;
    size_t j;
    int rc;

    if (blob == NULL || out_applied == NULL)
        return NTASI_AOP_ERR_ARGUMENT;
    if (patches == NULL && count != 0)
        return NTASI_AOP_ERR_ARGUMENT;

    rc = ntasi_aop_bootargs_index(blob, length, records, NTASI_AOP_BOOTARGS_MAX_RECORDS,
                                  &record_count);
    if (rc != NTASI_AOP_OK)
        return rc;

    for (i = 0; i < count; i++) {
        for (j = 0; j < record_count; j++) {
            uint32_t size;
            uint32_t offset;
            uint32_t b;

            if (records[j].key != patches[i].key)
                continue;

            size = records[j].size;
            offset = records[j].offset;
            if (size == 0 || size > sizeof(uint64_t))
                return NTASI_AOP_ERR_UNSUPPORTED;
            /*
             * Refuse rather than truncate.  aop.rs truncates silently, which
             * would turn EC0p = 0x010000000000 into 0 on a 4-byte field and
             * leave no trace of having done so.
             */
            if (size < sizeof(uint64_t)) {
                uint64_t limit = (uint64_t)1 << (size * 8u);

                if (patches[i].value >= limit)
                    return NTASI_AOP_ERR_CAPACITY;
            }

            for (b = 0; b < size; b++)
                blob[offset + b] = (uint8_t)((patches[i].value >> (8u * b)) & 0xffu);
            applied++;
            break;
        }
    }

    *out_applied = applied;
    return NTASI_AOP_OK;
}

static int ntasi_aop_bootargs_soc_patches(struct ntasi_aop_bootarg_patch *out,
                                         size_t capacity, uint64_t ec0p)
{
    if (out == NULL)
        return NTASI_AOP_ERR_ARGUMENT;
    if (capacity < NTASI_AOP_BOOTARG_PATCH_COUNT)
        return NTASI_AOP_ERR_CAPACITY;

    out[0].key = ntasi_aop_fourcc("EC0p");
    out[0].value = ec0p;
    out[1].key = ntasi_aop_fourcc("nCal");
    out[1].value = NTASI_AOP_BOOTARG_NCAL_T6020;
    out[2].key = ntasi_aop_fourcc("alig");
    out[2].value = NTASI_AOP_BOOTARG_ALIG_T6020;
    out[3].key = ntasi_aop_fourcc("AOPt");
    out[3].value = NTASI_AOP_BOOTARG_AOPT_T6020;
    return NTASI_AOP_OK;
}

int ntasi_aop_bootargs_t6020_patches(struct ntasi_aop_bootarg_patch *out, size_t capacity)
{
    return ntasi_aop_bootargs_soc_patches(out, capacity, NTASI_AOP_BOOTARG_EC0P_T6020);
}

int ntasi_aop_bootargs_t6000_patches(struct ntasi_aop_bootarg_patch *out, size_t capacity)
{
    return ntasi_aop_bootargs_soc_patches(out, capacity, NTASI_AOP_BOOTARG_EC0P_T6000);
}

/* -- boot decision ------------------------------------------------------- */

bool ntasi_aop_cpu_running(uint32_t cpu_control)
{
    return (cpu_control & NTASI_AOP_CPU_RUN) != 0;
}

uint32_t ntasi_aop_cpu_run_value(uint32_t cpu_control)
{
    /* Read-modify-write: every other bit of CPU_CONTROL belongs to someone. */
    return cpu_control | NTASI_AOP_CPU_RUN;
}

enum ntasi_aop_resume_action ntasi_aop_resume_plan(uint32_t cpu_control, bool hibernated)
{
    if (ntasi_aop_cpu_running(cpu_control))
        return NTASI_AOP_RESUME_LIVE;
    return hibernated ? NTASI_AOP_RESUME_RESTART : NTASI_AOP_RESUME_LOST;
}

int ntasi_aop_boot_plan(const struct ntasi_aop_boot_probe *probe,
                        enum ntasi_aop_boot_policy policy,
                        struct ntasi_aop_boot_plan *out)
{
    bool plausible;

    if (probe == NULL || out == NULL)
        return NTASI_AOP_ERR_ARGUMENT;

    memset(out, 0, sizeof(*out));
    out->cpu_running = ntasi_aop_cpu_running(probe->cpu_control);
    out->mailbox_dirty = (probe->i2a_control & AOP_MBOX_CONTROL_EMPTY) == 0;

    /*
     * "Plausible" means the pointer/size read from SRAM name a span that lies
     * wholly inside the mapped SRAM window.  It does NOT require 4-alignment:
     * the AOP bootargs total is routinely odd (0x281 on J414s, 0x2ae in m1n1's
     * reference dump), because record values can be odd-width.  A too-strict
     * %4 gate here made AUTO refuse to cold-boot a parked-but-valid AOP.
     */
    plausible = probe->bootargs_offset != 0 && probe->bootargs_size != 0 &&
                probe->sram_length != 0 && probe->bootargs_offset < probe->sram_length &&
                probe->bootargs_size <= probe->sram_length - probe->bootargs_offset;
    out->bootargs_plausible = plausible;

    if (policy == NTASI_AOP_BOOT_POLICY_PROBE_ONLY) {
        out->mode = NTASI_AOP_BOOT_REFUSE;
        out->reason = NTASI_AOP_BOOT_REASON_POLICY_FORCED;
        return NTASI_AOP_OK;
    }

    if (policy == NTASI_AOP_BOOT_POLICY_FORCE_ATTACH) {
        out->mode = NTASI_AOP_BOOT_ATTACH;
        out->reason = NTASI_AOP_BOOT_REASON_POLICY_FORCED;
        return NTASI_AOP_OK;
    }

    if (policy == NTASI_AOP_BOOT_POLICY_FORCE_COLD) {
        if (!plausible) {
            out->mode = NTASI_AOP_BOOT_REFUSE;
            out->reason = NTASI_AOP_BOOT_REASON_BOOTARGS_IMPLAUSIBLE;
            return NTASI_AOP_OK;
        }
        out->mode = NTASI_AOP_BOOT_COLD;
        out->reason = NTASI_AOP_BOOT_REASON_POLICY_FORCED;
        return NTASI_AOP_OK;
    }

    /* AUTO. */
    if (probe->sram_length < NTASI_AOP_BOOTARGS_PTR_SIZE + 4u) {
        out->mode = NTASI_AOP_BOOT_REFUSE;
        out->reason = NTASI_AOP_BOOT_REASON_SRAM_TOO_SMALL;
        return NTASI_AOP_OK;
    }

    if (out->cpu_running) {
        /*
         * Someone released the core before us.  Rewriting bootargs underneath
         * a running core is the one genuinely destructive thing in this whole
         * path, so it is never done in this state; the mailbox handshake is
         * enough to take ownership, and a dirty inbox is drained rather than
         * treated as fatal.
         */
        out->mode = NTASI_AOP_BOOT_ATTACH;
        out->reason = out->mailbox_dirty ? NTASI_AOP_BOOT_REASON_MAILBOX_DIRTY
                                         : NTASI_AOP_BOOT_REASON_CPU_RUN_SET;
        return NTASI_AOP_OK;
    }

    if (!plausible) {
        out->mode = NTASI_AOP_BOOT_REFUSE;
        out->reason = NTASI_AOP_BOOT_REASON_BOOTARGS_IMPLAUSIBLE;
        return NTASI_AOP_OK;
    }

    out->mode = NTASI_AOP_BOOT_COLD;
    out->reason = NTASI_AOP_BOOT_REASON_CPU_RUN_CLEAR;
    return NTASI_AOP_OK;
}
