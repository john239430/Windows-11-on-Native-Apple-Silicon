/* SPDX-License-Identifier: MIT */
/* Host tests for AppleAopBootCore: bootargs patching and the boot decision. */

#include <stdio.h>
#include <string.h>

#include "../AppleAopBootCore.h"

static int failures;

#define check(cond)                                                                      \
    do {                                                                                 \
        if (!(cond)) {                                                                   \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                       \
            failures++;                                                                  \
        }                                                                                \
    } while (0)

#define AOP_MBOX_EMPTY (1u << 17)

static size_t emit_record(uint8_t *blob, size_t offset, const char *fourcc, uint32_t size,
                          uint64_t value)
{
    uint32_t b;

    /*
     * The key is stored so that a little-endian u32 read equals the
     * big-endian FourCC pack, i.e. the ASCII bytes appear reversed.
     */
    blob[offset + 0] = (uint8_t)fourcc[3];
    blob[offset + 1] = (uint8_t)fourcc[2];
    blob[offset + 2] = (uint8_t)fourcc[1];
    blob[offset + 3] = (uint8_t)fourcc[0];
    blob[offset + 4] = (uint8_t)(size & 0xffu);
    blob[offset + 5] = (uint8_t)((size >> 8) & 0xffu);
    blob[offset + 6] = (uint8_t)((size >> 16) & 0xffu);
    blob[offset + 7] = (uint8_t)((size >> 24) & 0xffu);
    offset += 8;
    for (b = 0; b < size; b++)
        blob[offset + b] = (uint8_t)((value >> (8u * b)) & 0xffu);
    return offset + size;
}

static uint64_t read_value(const uint8_t *blob, uint32_t offset, uint32_t size)
{
    uint64_t v = 0;
    uint32_t i;

    for (i = 0; i < size; i++)
        v |= (uint64_t)blob[offset + i] << (8u * i);
    return v;
}

static size_t build_blob(uint8_t *blob, size_t capacity)
{
    size_t offset = 0;

    memset(blob, 0, capacity);
    offset = emit_record(blob, offset, "STKG", 8, 0x73eed2a3ull);
    offset = emit_record(blob, offset, "EC0p", 8, 0x20000ull);
    offset = emit_record(blob, offset, "nCal", 4, 0x1234ull);
    offset = emit_record(blob, offset, "alig", 4, 128ull);
    offset = emit_record(blob, offset, "AOPt", 4, 1ull);
    return offset;
}

static void test_bootargs_index(void)
{
    uint8_t blob[256];
    struct ntasi_aop_bootarg records[16];
    size_t length = build_blob(blob, sizeof(blob));
    size_t count = 0;
    uint32_t offset = 0;
    uint32_t size = 0;

    check(ntasi_aop_bootargs_index(blob, length, records, 16, &count) == NTASI_AOP_OK);
    check(count == 5);
    check(records[0].key == ntasi_aop_fourcc("STKG"));
    check(records[1].key == ntasi_aop_fourcc("EC0p"));
    check(records[1].size == 8);
    check(records[4].key == ntasi_aop_fourcc("AOPt"));

    check(ntasi_aop_bootargs_find(blob, length, ntasi_aop_fourcc("alig"), &offset,
                                  &size) == NTASI_AOP_OK);
    check(size == 4);
    check(read_value(blob, offset, size) == 128);

    check(ntasi_aop_bootargs_find(blob, length, ntasi_aop_fourcc("zzzz"), &offset,
                                  &size) == NTASI_AOP_ERR_MISMATCH);

    /* A blob whose records do not tile it exactly is not patchable. */
    check(ntasi_aop_bootargs_index(blob, length - 4u, records, 16, &count) ==
          NTASI_AOP_ERR_MALFORMED);
    /* A truncated record header. */
    check(ntasi_aop_bootargs_index(blob, 4, records, 16, &count) == NTASI_AOP_ERR_MALFORMED);
    /* A length that is not a whole number of words. */
    check(ntasi_aop_bootargs_index(blob, 5, records, 16, &count) == NTASI_AOP_ERR_MALFORMED);
    /* A declared size that overruns. */
    blob[4] = 0xff;
    blob[5] = 0xff;
    check(ntasi_aop_bootargs_index(blob, length, records, 16, &count) ==
          NTASI_AOP_ERR_MALFORMED);
}

static void test_bootargs_patch(void)
{
    uint8_t blob[256];
    struct ntasi_aop_bootarg_patch patches[NTASI_AOP_BOOTARG_PATCH_COUNT];
    size_t length = build_blob(blob, sizeof(blob));
    size_t applied = 0;
    uint32_t offset = 0;
    uint32_t size = 0;

    check(ntasi_aop_bootargs_t6020_patches(patches, NTASI_AOP_BOOTARG_PATCH_COUNT) ==
          NTASI_AOP_OK);
    check(patches[0].key == ntasi_aop_fourcc("EC0p"));
    check(patches[0].value == NTASI_AOP_BOOTARG_EC0P_T6020);
    check(patches[2].value == 64);

    check(ntasi_aop_bootargs_patch(blob, length, patches, NTASI_AOP_BOOTARG_PATCH_COUNT,
                                   &applied) == NTASI_AOP_OK);
    check(applied == NTASI_AOP_BOOTARG_PATCH_COUNT);

    check(ntasi_aop_bootargs_find(blob, length, ntasi_aop_fourcc("EC0p"), &offset, &size) ==
          NTASI_AOP_OK);
    check(read_value(blob, offset, size) == NTASI_AOP_BOOTARG_EC0P_T6020);
    check(ntasi_aop_bootargs_find(blob, length, ntasi_aop_fourcc("alig"), &offset, &size) ==
          NTASI_AOP_OK);
    check(read_value(blob, offset, size) == 64);
    check(ntasi_aop_bootargs_find(blob, length, ntasi_aop_fourcc("AOPt"), &offset, &size) ==
          NTASI_AOP_OK);
    check(read_value(blob, offset, size) == 0);
    /* The unrelated key is untouched. */
    check(ntasi_aop_bootargs_find(blob, length, ntasi_aop_fourcc("STKG"), &offset, &size) ==
          NTASI_AOP_OK);
    check(read_value(blob, offset, size) == 0x73eed2a3ull);

    /* An absent key is skipped and reported through the applied count. */
    length = build_blob(blob, sizeof(blob));
    patches[0].key = ntasi_aop_fourcc("zzzz");
    check(ntasi_aop_bootargs_patch(blob, length, patches, NTASI_AOP_BOOTARG_PATCH_COUNT,
                                   &applied) == NTASI_AOP_OK);
    check(applied == NTASI_AOP_BOOTARG_PATCH_COUNT - 1u);

    /*
     * A value too wide for its field is refused, not truncated.  aop.rs
     * truncates, which would turn EC0p into 0 on a 4-byte field with no trace.
     */
    length = 0;
    memset(blob, 0, sizeof(blob));
    length = emit_record(blob, 0, "EC0p", 4, 0);
    patches[0].key = ntasi_aop_fourcc("EC0p");
    patches[0].value = NTASI_AOP_BOOTARG_EC0P_T6020;
    check(ntasi_aop_bootargs_patch(blob, length, patches, 1, &applied) ==
          NTASI_AOP_ERR_CAPACITY);
}

static void test_cpu_control(void)
{
    check(!ntasi_aop_cpu_running(0));
    check(ntasi_aop_cpu_running(NTASI_AOP_CPU_RUN));
    check(ntasi_aop_cpu_running(0xffffffffu));
    /* Read-modify-write: unrelated bits survive. */
    check(ntasi_aop_cpu_run_value(0x1234u) == (0x1234u | NTASI_AOP_CPU_RUN));
    check(ntasi_aop_cpu_run_value(NTASI_AOP_CPU_RUN) == NTASI_AOP_CPU_RUN);
}

static struct ntasi_aop_boot_probe sane_probe(void)
{
    struct ntasi_aop_boot_probe probe;

    memset(&probe, 0, sizeof(probe));
    probe.cpu_control = 0;
    probe.i2a_control = AOP_MBOX_EMPTY;
    probe.a2i_control = AOP_MBOX_EMPTY;
    probe.bootargs_offset = 0xaffd8;
    /* The real AOP bootargs total is odd: m1n1's reference dump reads 0x2ae
     * from SRAM+0x230, and J414s reads 0x281.  The "sane" probe uses an odd
     * size so the default path exercises the non-4-aligned case. */
    probe.bootargs_size = 0x2ae;
    probe.sram_length = NTASI_AOP_SRAM_WINDOW;
    return probe;
}

static void test_boot_plan(void)
{
    struct ntasi_aop_boot_probe probe;
    struct ntasi_aop_boot_plan plan;

    /* Core held in reset: cold boot, exactly what Linux does. */
    probe = sane_probe();
    check(ntasi_aop_boot_plan(&probe, NTASI_AOP_BOOT_POLICY_AUTO, &plan) == NTASI_AOP_OK);
    check(plan.mode == NTASI_AOP_BOOT_COLD);
    check(plan.reason == NTASI_AOP_BOOT_REASON_CPU_RUN_CLEAR);
    check(!plan.cpu_running);
    check(plan.bootargs_plausible);
    check(!plan.mailbox_dirty);

    /* Core already released: attach, and write nothing. */
    probe = sane_probe();
    probe.cpu_control = NTASI_AOP_CPU_RUN;
    check(ntasi_aop_boot_plan(&probe, NTASI_AOP_BOOT_POLICY_AUTO, &plan) == NTASI_AOP_OK);
    check(plan.mode == NTASI_AOP_BOOT_ATTACH);
    check(plan.reason == NTASI_AOP_BOOT_REASON_CPU_RUN_SET);
    check(plan.cpu_running);

    /* Released and with unread inbound messages: still attach, flagged. */
    probe = sane_probe();
    probe.cpu_control = NTASI_AOP_CPU_RUN;
    probe.i2a_control = 0;
    check(ntasi_aop_boot_plan(&probe, NTASI_AOP_BOOT_POLICY_AUTO, &plan) == NTASI_AOP_OK);
    check(plan.mode == NTASI_AOP_BOOT_ATTACH);
    check(plan.reason == NTASI_AOP_BOOT_REASON_MAILBOX_DIRTY);
    check(plan.mailbox_dirty);

    /* Implausible bootargs pointers must never lead to a write. */
    probe = sane_probe();
    probe.bootargs_offset = 0;
    check(ntasi_aop_boot_plan(&probe, NTASI_AOP_BOOT_POLICY_AUTO, &plan) == NTASI_AOP_OK);
    check(plan.mode == NTASI_AOP_BOOT_REFUSE);
    check(plan.reason == NTASI_AOP_BOOT_REASON_BOOTARGS_IMPLAUSIBLE);

    probe = sane_probe();
    probe.bootargs_offset = 0xffffffffu;
    probe.bootargs_size = 0xffffffffu;
    check(ntasi_aop_boot_plan(&probe, NTASI_AOP_BOOT_POLICY_AUTO, &plan) == NTASI_AOP_OK);
    check(plan.mode == NTASI_AOP_BOOT_REFUSE);
    check(!plan.bootargs_plausible);

    /*
     * A blob length that is not a whole number of words is NORMAL for the AOP
     * (record values may be odd-width), so it must NOT block a cold boot -- it
     * stays plausible, exactly as m1n1's parser treats it.
     */
    probe = sane_probe();
    probe.bootargs_size = 0x2ad;
    check(ntasi_aop_boot_plan(&probe, NTASI_AOP_BOOT_POLICY_AUTO, &plan) == NTASI_AOP_OK);
    check(plan.mode == NTASI_AOP_BOOT_COLD);
    check(plan.bootargs_plausible);

    /* A window that cannot even contain the two pointer words. */
    probe = sane_probe();
    probe.sram_length = 0x100;
    check(ntasi_aop_boot_plan(&probe, NTASI_AOP_BOOT_POLICY_AUTO, &plan) == NTASI_AOP_OK);
    check(plan.mode == NTASI_AOP_BOOT_REFUSE);
    check(plan.reason == NTASI_AOP_BOOT_REASON_SRAM_TOO_SMALL);

    /* Policy overrides. */
    probe = sane_probe();
    check(ntasi_aop_boot_plan(&probe, NTASI_AOP_BOOT_POLICY_FORCE_ATTACH, &plan) ==
          NTASI_AOP_OK);
    check(plan.mode == NTASI_AOP_BOOT_ATTACH);
    check(plan.reason == NTASI_AOP_BOOT_REASON_POLICY_FORCED);

    probe = sane_probe();
    probe.cpu_control = NTASI_AOP_CPU_RUN;
    check(ntasi_aop_boot_plan(&probe, NTASI_AOP_BOOT_POLICY_FORCE_COLD, &plan) ==
          NTASI_AOP_OK);
    check(plan.mode == NTASI_AOP_BOOT_COLD);

    /* FORCE_COLD still refuses if the pointers are nonsense. */
    probe = sane_probe();
    probe.bootargs_size = 0;
    check(ntasi_aop_boot_plan(&probe, NTASI_AOP_BOOT_POLICY_FORCE_COLD, &plan) ==
          NTASI_AOP_OK);
    check(plan.mode == NTASI_AOP_BOOT_REFUSE);

    /* PROBE_ONLY measures and refuses, whatever the evidence says. */
    probe = sane_probe();
    check(ntasi_aop_boot_plan(&probe, NTASI_AOP_BOOT_POLICY_PROBE_ONLY, &plan) ==
          NTASI_AOP_OK);
    check(plan.mode == NTASI_AOP_BOOT_REFUSE);
    check(plan.reason == NTASI_AOP_BOOT_REASON_POLICY_FORCED);
    check(plan.bootargs_plausible);

    check(ntasi_aop_boot_plan(NULL, NTASI_AOP_BOOT_POLICY_AUTO, &plan) ==
          NTASI_AOP_ERR_ARGUMENT);
}

static void test_resume_plan(void)
{
    /* Modern Standby, and a hibernation that was aborted: the AOP ran on. */
    check(ntasi_aop_resume_plan(NTASI_AOP_CPU_RUN, false) == NTASI_AOP_RESUME_LIVE);
    check(ntasi_aop_resume_plan(NTASI_AOP_CPU_RUN, true) == NTASI_AOP_RESUME_LIVE);
    check(ntasi_aop_resume_plan(0xffffffffu, true) == NTASI_AOP_RESUME_LIVE);

    /* Only hibernation explains a halted AOP that may be started again. */
    check(ntasi_aop_resume_plan(0u, true) == NTASI_AOP_RESUME_RESTART);
    check(ntasi_aop_resume_plan(~NTASI_AOP_CPU_RUN, true) == NTASI_AOP_RESUME_RESTART);
    check(ntasi_aop_resume_plan(0u, false) == NTASI_AOP_RESUME_LOST);
}

int main(void)
{
    test_bootargs_index();
    test_bootargs_patch();
    test_cpu_control();
    test_boot_plan();
    test_resume_plan();

    if (failures != 0) {
        printf("apple-aop-boot-core: %d failure(s)\n", failures);
        return 1;
    }
    printf("apple-aop-boot-core: ok\n");
    return 0;
}
