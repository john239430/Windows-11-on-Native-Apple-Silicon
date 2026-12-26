/* SPDX-License-Identifier: MIT */
/* Replay of the J813 read-only DCP probe against a scripted register file
 * and synthetic T8110 page tables. Cases follow DIRECT-PROBE-FAILURE-MODEL.md. */
#include "../AppleDisplayDirectCore.h"
#include "../../AppleDart/AppleDartCore.h"
#include "../../AppleDart/AppleDartT8110HandoffMmioCore.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(expr)                                                         \
    do {                                                                    \
        if (!(expr)) {                                                      \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, \
                    #expr);                                                 \
            exit(1);                                                        \
        }                                                                   \
    } while (0)

#define ENTRIES 2048u
#define PAGE UINT64_C(0x4000)
#define MAX_TABLES 16u
#define FB_PA UINT64_C(0x103e1e40000)
#define FB_PAGES 1040u /* 2560 x 1664 x 4 bytes = 0x1040000 */
#define RAM_START UINT64_C(0x10003084000)
#define RAM_END UINT64_C(0x103dc600000)
#define TABLE_PA_BASE UINT64_C(0x800000000)

struct reg {
    enum asi_direct_role role;
    uint32_t offset;
    uint32_t value;
};

struct fake {
    const struct asi_dcp_board_config *board;
    struct reg regs[32];
    size_t reg_count;
    uint64_t tables[MAX_TABLES][ENTRIES];
    uint64_t table_pa[MAX_TABLES];
    size_t table_count;
    uint64_t fail_map_pa;
    enum asi_direct_role fail_role;
    uint32_t fail_offset;
    int fail_read;
    unsigned int reads, foreign_reads, maps, unmaps;
    uint64_t ram_error_pa;
    unsigned int ram_maps; /* tables mapped although they are OS RAM */
};

static struct fake *g;

static void set_reg(struct fake *f, enum asi_direct_role role, uint32_t offset,
                    uint32_t value)
{
    for (size_t i = 0; i < f->reg_count; ++i) {
        if (f->regs[i].role == role && f->regs[i].offset == offset) {
            f->regs[i].value = value;
            return;
        }
    }
    CHECK(f->reg_count < sizeof(f->regs) / sizeof(f->regs[0]));
    f->regs[f->reg_count++] = (struct reg){role, offset, value};
}

static int fake_read32(void *ctx, enum asi_direct_role role, uint32_t offset,
                       uint32_t *value)
{
    struct fake *f = ctx;
    f->reads++;
    if (!asi_direct_probe_offset_allowed_ex(f->board, role, offset))
        f->foreign_reads++;
    if (f->fail_read && role == f->fail_role && offset == f->fail_offset)
        return -1;
    for (size_t i = 0; i < f->reg_count; ++i) {
        if (f->regs[i].role == role && f->regs[i].offset == offset) {
            *value = f->regs[i].value;
            return 0;
        }
    }
    *value = 0;
    return 0;
}

static int fake_ram(void *ctx, uint64_t pa, uint64_t length);

static int fake_map(void *ctx, uint64_t pa, const uint64_t **cpu)
{
    struct fake *f = ctx;
    if (fake_ram(ctx, pa, PAGE) > 0)
        f->ram_maps++;
    if (pa == f->fail_map_pa)
        return -1;
    for (size_t i = 0; i < f->table_count; ++i) {
        if (f->table_pa[i] == pa) {
            f->maps++;
            *cpu = f->tables[i];
            return 0;
        }
    }
    return -1;
}

static void fake_unmap(void *ctx, const uint64_t *cpu, uint64_t pa)
{
    struct fake *f = ctx;
    (void)cpu;
    (void)pa;
    f->unmaps++;
}

static int fake_ram(void *ctx, uint64_t pa, uint64_t length)
{
    struct fake *f = ctx;
    if (pa == f->ram_error_pa)
        return -1; /* the OS could not answer */
    return pa < RAM_END && pa + length > RAM_START;
}

static uint64_t *new_table(struct fake *f, uint64_t *pa)
{
    CHECK(f->table_count < MAX_TABLES);
    f->table_pa[f->table_count] = TABLE_PA_BASE + f->table_count * PAGE;
    *pa = f->table_pa[f->table_count];
    memset(f->tables[f->table_count], 0, sizeof(f->tables[0]));
    return f->tables[f->table_count++];
}

static uint64_t pte(uint64_t pa)
{
    uint64_t value = 0;
    CHECK(ntasi_dart_pte_encode(&ntasi_dart_params_t8110, pa, 0, &value) ==
          NTASI_DART_OK);
    return value;
}

static uint32_t ttbr(uint64_t root_pa)
{
    return (uint32_t)((root_pa >> 14) << 2) |
           NTASI_DART_T8110_HANDOFF_TTBR_VALID;
}

static uint32_t tcr_offset(uint32_t sid)
{
    return NTASI_DART_T8110_HANDOFF_TCR_BASE_OFFSET + 4u * sid;
}

static uint32_t ttbr_offset(uint32_t sid)
{
    return NTASI_DART_T8110_HANDOFF_TTBR_BASE_OFFSET + 4u * sid;
}

static void dart_params(struct fake *f, enum asi_direct_role role,
                        uint32_t pa_width)
{
    set_reg(f, role, NTASI_DART_T8110_HANDOFF_PARAMS1_OFFSET, 14u << 24);
    set_reg(f, role, NTASI_DART_T8110_HANDOFF_PARAMS3_OFFSET,
            pa_width << 24);
    set_reg(f, role, NTASI_DART_T8110_HANDOFF_PARAMS4_OFFSET, 64u);
}

/* The J813 as Linux describes it: DCP running, the boot framebuffer mapped
 * at the same IOVA for DCP (23) and scanout (0), a PIODMA run, DCP-private
 * runs, and one DCP run inside OS RAM. */
static void build_direct(struct fake *f)
{
    uint64_t root0_pa, root16_pa, root23_pa, a_pa, b_pa, c_pa, d_pa;
    uint64_t *root0, *root16, *root23, *a, *b, *c, *d;

    memset(f, 0, sizeof(*f));
    f->fail_map_pa = UINT64_MAX;
    f->ram_error_pa = UINT64_MAX;
    set_reg(f, ASI_DIRECT_DISP_3, ASI_J813_ASC_CPU_CONTROL, 0x10);
    set_reg(f, ASI_DIRECT_DISP_3, ASI_J813_ASC_CPU_STATUS, 0x1);
    set_reg(f, ASI_DIRECT_DISP_3, ASI_J813_MBOX_A2I_CONTROL, 1u << 17);
    set_reg(f, ASI_DIRECT_DISP_3, ASI_J813_MBOX_I2A_CONTROL, 1u << 17);
    dart_params(f, ASI_DIRECT_DISP0_DART, 42);
    dart_params(f, ASI_DIRECT_DCP_DART, 42);

    root0 = new_table(f, &root0_pa);
    a = new_table(f, &a_pa);
    root0[0] = pte(a_pa);
    for (uint32_t i = 0; i < FB_PAGES; ++i)
        a[i] = pte(FB_PA + i * PAGE);

    root16 = new_table(f, &root16_pa);
    b = new_table(f, &b_pa);
    root16[1] = pte(b_pa);
    for (uint32_t i = 5; i < 9; ++i)
        b[i] = pte(UINT64_C(0x10800000000) + (i - 5) * PAGE);

    root23 = new_table(f, &root23_pa);
    c = new_table(f, &c_pa);
    d = new_table(f, &d_pa);
    root23[0] = pte(c_pa);
    root23[3] = pte(d_pa);
    for (uint32_t i = 0; i < FB_PAGES; ++i)
        c[i] = pte(FB_PA + i * PAGE);
    /* Contiguous across a run boundary in IOVA but not in PA: two runs. */
    c[2000] = pte(UINT64_C(0x10900000000));
    c[2001] = pte(UINT64_C(0x10900004000));
    c[2002] = pte(UINT64_C(0x10900100000));
    d[7] = pte(UINT64_C(0x10010000000)); /* inside OS RAM */
    d[8] = pte(UINT64_C(0x10010004000));

    set_reg(f, ASI_DIRECT_DISP0_DART, tcr_offset(0), 1);
    set_reg(f, ASI_DIRECT_DISP0_DART, ttbr_offset(0), ttbr(root0_pa));
    set_reg(f, ASI_DIRECT_DISP0_DART, tcr_offset(16), 1);
    set_reg(f, ASI_DIRECT_DISP0_DART, ttbr_offset(16), ttbr(root16_pa));
    /* DCP bypasses DAPF while translating: measured on J414s, adoptable. */
    set_reg(f, ASI_DIRECT_DCP_DART, tcr_offset(23),
            NTASI_DART_T8110_HANDOFF_TCR_TRANSLATE_ENABLE |
                NTASI_DART_T8110_HANDOFF_TCR_BYPASS_DAPF);
    set_reg(f, ASI_DIRECT_DCP_DART, ttbr_offset(23), ttbr(root23_pa));
}

static struct asi_direct_probe_io io_for(struct fake *f)
{
    struct asi_direct_probe_io io = {f, fake_read32, fake_map, fake_unmap,
                                   fake_ram};
    return io;
}

static struct asi_direct_probe_result result;

static void test_normal(void)
{
    struct asi_direct_probe_io io;
    uint8_t record[ASI_DIRECT_PROBE_RECORD_MAX];
    size_t n;

    build_direct(g);
    io = io_for(g);
    CHECK(asi_direct_probe_collect(&io, &result) == ASI_DIRECT_OK);
    CHECK(g->foreign_reads == 0 && g->ram_maps == 0);
    CHECK(g->maps == g->unmaps);
    CHECK(result.armed && result.registers_read && !result.runs_truncated);
    CHECK(result.asc_cpu_control & ASI_J813_ASC_CPU_CONTROL_RUN);
    CHECK(result.dart_params[1][1] == 42u << 24);
    for (size_t i = 0; i < ASI_DIRECT_PROBE_STREAMS; ++i) {
        CHECK(result.streams[i].attach_status == 0);
        CHECK(result.streams[i].walked == 1);
        CHECK(result.streams[i].pa_width == 42);
    }
    CHECK(result.streams[0].run_count == 1);
    CHECK(result.streams[0].mapped_bytes == FB_PAGES * PAGE);
    CHECK(result.streams[1].run_count == 1);
    CHECK(result.streams[2].run_count == 4);
    CHECK(result.streams[2].os_ram_pages == 2);
    CHECK(result.streams[0].os_ram_pages == 0);
    CHECK(result.run_count == 6);
    CHECK(result.runs[1].iova ==
          ASI_J813_DVA_BASE + 1 * UINT64_C(2048) * PAGE + 5 * PAGE);
    CHECK(result.runs[1].length == 4 * PAGE);
    CHECK(result.runs[5].os_ram == 1 && result.runs[5].length == 2 * PAGE);
    CHECK(result.fb_status == ASI_DIRECT_OK);
    CHECK(result.fb_iova == ASI_J813_DVA_BASE);
    CHECK(result.fb_physical_address == FB_PA);
    CHECK(result.fb_length == FB_PAGES * PAGE);

    n = asi_direct_probe_serialize(&result, record, sizeof(record));
    CHECK(n == ASI_DIRECT_PROBE_HEADER_SIZE + 6 * ASI_DIRECT_PROBE_RUN_SIZE);
    CHECK(record[0] == 'J' && record[1] == '8' && record[2] == 'D' &&
          record[3] == 'P');
    CHECK(record[0x10] == 3);            /* armed | registers_read */
    CHECK(record[0x14] == 0x10);         /* CPU_CONTROL.RUN */
    CHECK(record[0x58 + 0x30 * 2 + 1] == 23);
    CHECK(record[0x58 + 0x30 * 2 + 0x28] == 2); /* os_ram_pages */
    CHECK(record[0xe8] == 6);
    CHECK(asi_direct_probe_serialize(&result, record, n - 1) == 0);

    /* Leave the record for the host decoder check. */
    {
        const char *path = getenv("J813_PROBE_RECORD_OUT");
        if (path) {
            FILE *file = fopen(path, "wb");
            CHECK(file != NULL);
            CHECK(fwrite(record, 1, n, file) == n);
            fclose(file);
        }
    }
}

static void test_unsupported_streams(void)
{
    struct asi_direct_probe_io io;

    build_direct(g);
    set_reg(g, ASI_DIRECT_DISP0_DART, tcr_offset(16),
            NTASI_DART_T8110_HANDOFF_TCR_TRANSLATE_ENABLE |
                NTASI_DART_T8110_HANDOFF_TCR_FOUR_LEVELS);
    set_reg(g, ASI_DIRECT_DCP_DART, ttbr_offset(23), 0);
    io = io_for(g);
    CHECK(asi_direct_probe_collect(&io, &result) == ASI_DIRECT_OK);
    CHECK(result.streams[1].attach_status ==
          NTASI_DART_T8110_HANDOFF_MMIO_ERR_TCR);
    CHECK(result.streams[1].tcr ==
          (NTASI_DART_T8110_HANDOFF_TCR_TRANSLATE_ENABLE |
           NTASI_DART_T8110_HANDOFF_TCR_FOUR_LEVELS));
    CHECK(result.streams[1].walk_status == ASI_DIRECT_ERR_UNSUPPORTED);
    CHECK(result.streams[2].attach_status ==
          NTASI_DART_T8110_HANDOFF_MMIO_ERR_TTBR);
    CHECK(result.streams[0].walked == 1);
    CHECK(result.fb_status == ASI_DIRECT_ERR_INCOMPLETE);
    CHECK(g->foreign_reads == 0 && g->maps == g->unmaps);
}

static void test_bad_tables(void)
{
    struct asi_direct_probe_io io;

    /* PA beyond the DART's PA width: a corrupt or foreign table. */
    build_direct(g);
    dart_params(g, ASI_DIRECT_DISP0_DART, 36);
    io = io_for(g);
    CHECK(asi_direct_probe_collect(&io, &result) == ASI_DIRECT_OK);
    CHECK(result.streams[0].walk_status == ASI_DIRECT_ERR_WIRE);
    CHECK(result.streams[0].walked == 0);
    CHECK(result.streams[2].walked == 1);
    CHECK(result.fb_status == ASI_DIRECT_ERR_INCOMPLETE);
    CHECK(g->maps == g->unmaps);

    /* A table Windows cannot map. */
    build_direct(g);
    g->fail_map_pa = TABLE_PA_BASE + 6 * PAGE; /* DCP stream's second leaf */
    io = io_for(g);
    CHECK(asi_direct_probe_collect(&io, &result) == ASI_DIRECT_OK);
    CHECK(result.streams[2].walk_status == ASI_DIRECT_ERR_MAP);
    CHECK(result.streams[0].walked == 1 && result.streams[1].walked == 1);
    CHECK(g->maps == g->unmaps);
}

static void test_truncation(void)
{
    struct asi_direct_probe_io io;
    uint64_t *leaf = NULL;

    build_direct(g);
    /* 300 single-page DCP runs, every one inside OS RAM. */
    for (size_t i = 0; i < g->table_count; ++i)
        if (g->table_pa[i] == TABLE_PA_BASE + 6 * PAGE)
            leaf = g->tables[i];
    CHECK(leaf != NULL);
    for (uint32_t i = 100; i < 700; i += 2)
        leaf[i] = pte(UINT64_C(0x10020000000) + i * PAGE);
    io = io_for(g);
    CHECK(asi_direct_probe_collect(&io, &result) == ASI_DIRECT_OK);
    CHECK(result.runs_truncated);
    CHECK(result.run_count == ASI_DIRECT_PROBE_MAX_RUNS);
    CHECK(result.streams[2].run_count == 4 + 300);
    CHECK(result.streams[2].os_ram_pages == 2 + 300);
    /* The framebuffer was recorded before truncation but cannot be proven
     * unique. */
    CHECK(result.fb_status == ASI_DIRECT_ERR_INCOMPLETE);
    CHECK(result.fb_iova == ASI_J813_DVA_BASE);
}

static void test_ram_query_error(void)
{
    struct asi_direct_probe_io io;

    build_direct(g);
    g->ram_error_pa = UINT64_C(0x10900100000); /* DCP-private, not in RAM */
    io = io_for(g);
    CHECK(asi_direct_probe_collect(&io, &result) == ASI_DIRECT_OK);
    CHECK(result.streams[2].os_ram_pages == 3);
    CHECK(result.runs[4].os_ram == 1);
}

static void test_table_in_os_ram(void)
{
    struct asi_direct_probe_io io;
    unsigned int maps_before;

    /* Move the DCP stream's second leaf table into OS RAM. */
    build_direct(g);
    for (size_t i = 0; i < g->table_count; ++i)
        if (g->table_pa[i] == TABLE_PA_BASE + 6 * PAGE)
            g->table_pa[i] = UINT64_C(0x10030000000);
    g->tables[4][3] = pte(UINT64_C(0x10030000000)); /* root23[3] */
    io = io_for(g);
    maps_before = g->maps;
    CHECK(asi_direct_probe_collect(&io, &result) == ASI_DIRECT_OK);
    CHECK(result.streams[2].walk_status == ASI_DIRECT_ERR_TABLE_IN_OS_RAM);
    CHECK(g->maps > maps_before && g->maps == g->unmaps);
    CHECK(g->ram_maps == 0); /* the RAM table itself was never mapped */
}

static void test_register_error(void)
{
    struct asi_direct_probe_io io;

    build_direct(g);
    g->fail_read = 1;
    g->fail_role = ASI_DIRECT_DISP_3;
    g->fail_offset = ASI_J813_MBOX_I2A_CONTROL;
    io = io_for(g);
    CHECK(asi_direct_probe_collect(&io, &result) == ASI_DIRECT_ERR_IO);
    CHECK(result.status == ASI_DIRECT_ERR_IO && !result.registers_read);
    CHECK(g->reads == 4 && g->maps == 0);

    build_direct(g);
    g->fail_read = 1;
    g->fail_role = ASI_DIRECT_DCP_DART;
    g->fail_offset = ttbr_offset(23);
    io = io_for(g);
    CHECK(asi_direct_probe_collect(&io, &result) == ASI_DIRECT_ERR_IO);
    CHECK(g->maps == g->unmaps);
}

static void test_ambiguous_framebuffer(void)
{
    struct asi_direct_probe_io io;
    uint64_t *scanout_leaf = NULL, *dcp_leaf = NULL;

    build_direct(g);
    for (size_t i = 0; i < g->table_count; ++i) {
        if (g->table_pa[i] == TABLE_PA_BASE + 1 * PAGE)
            scanout_leaf = g->tables[i];
        if (g->table_pa[i] == TABLE_PA_BASE + 5 * PAGE)
            dcp_leaf = g->tables[i];
    }
    /* A second shared 8 MiB surface at the same IOVA in both streams. */
    for (uint32_t i = 1100; i < 1100 + 512; ++i) {
        scanout_leaf[i] = pte(UINT64_C(0x10500000000) + i * PAGE);
        dcp_leaf[i] = pte(UINT64_C(0x10500000000) + i * PAGE);
    }
    io = io_for(g);
    CHECK(asi_direct_probe_collect(&io, &result) == ASI_DIRECT_OK);
    CHECK(result.fb_status == ASI_DIRECT_ERR_AMBIGUOUS);
    CHECK(result.fb_iova == 0 && result.fb_length == 0);
}

static void test_resources(void)
{
    struct asi_direct_range in[ASI_DIRECT_RESOURCE_COUNT + 1] = {
        {ASI_J813_DISP_4_BASE, ASI_J813_DISP_4_LENGTH},
        {ASI_J813_DISP_0_BASE, ASI_J813_DISP_0_LENGTH},
        {ASI_J813_DCP_DART_BASE, ASI_J813_DCP_DART_LENGTH},
        {ASI_J813_DISP_1_BASE, ASI_J813_DISP_1_LENGTH},
        {ASI_J813_DISP0_DART_BASE, ASI_J813_DISP0_DART_LENGTH},
        {ASI_J813_DISP_3_BASE, ASI_J813_DISP_3_LENGTH},
        {ASI_J813_DISP_2_BASE, ASI_J813_DISP_2_LENGTH},
        {0, 0},
    };
    struct asi_direct_range out[ASI_DIRECT_RESOURCE_COUNT];

    CHECK(asi_direct_resources_validate(in, 7, 0, out) == ASI_DIRECT_OK);
    CHECK(out[ASI_DIRECT_DISP_3].start == ASI_J813_DISP_3_BASE);
    CHECK(out[ASI_DIRECT_DCP_DART].length == ASI_J813_DCP_DART_LENGTH);
    CHECK(asi_direct_resources_validate(in, 7, 1, out) ==
          ASI_DIRECT_ERR_INTERRUPT);
    CHECK(asi_direct_resources_validate(in, 6, 0, out) == ASI_DIRECT_ERR_COUNT);
    in[7] = in[0];
    CHECK(asi_direct_resources_validate(in, 8, 0, out) == ASI_DIRECT_ERR_COUNT);
    in[6] = in[0]; /* duplicate replaces disp-2 */
    CHECK(asi_direct_resources_validate(in, 7, 0, out) == ASI_DIRECT_ERR_MEMORY);
    in[6] = (struct asi_direct_range){ASI_J813_DISP_2_BASE, 0x8000};
    CHECK(asi_direct_resources_validate(in, 7, 0, out) == ASI_DIRECT_ERR_MEMORY);
    /* The J414s set is never mistaken for J813. */
    {
        const struct asi_direct_range j414s[6] = {
            {0x388000000, 0x61c000}, {0x38930c000, 0x4000},
            {0x389304000, 0x4000},   {0x389320000, 0x4000},
            {0x389344000, 0x4000},   {0x389800000, 0x800000}};
        CHECK(asi_direct_resources_validate(j414s, 6, 0, out) ==
              ASI_DIRECT_ERR_COUNT);
    }
    CHECK(asi_direct_resources_validate(NULL, 7, 0, out) ==
          ASI_DIRECT_ERR_ARGUMENT);
}

static void test_allow_list(void)
{
    CHECK(asi_direct_probe_offset_allowed(ASI_DIRECT_DISP_3,
                                        ASI_J813_ASC_CPU_CONTROL));
    CHECK(!asi_direct_probe_offset_allowed(ASI_DIRECT_DISP_3,
                                         ASI_J813_MAILBOX_OFFSET + 0x800));
    CHECK(!asi_direct_probe_offset_allowed(ASI_DIRECT_DISP_3,
                                         ASI_J813_MAILBOX_OFFSET + 0x830));
    CHECK(!asi_direct_probe_offset_allowed(ASI_DIRECT_DISP_3, 0));
    CHECK(asi_direct_probe_offset_allowed(ASI_DIRECT_DCP_DART, ttbr_offset(23)));
    CHECK(!asi_direct_probe_offset_allowed(ASI_DIRECT_DCP_DART, ttbr_offset(5)));
    CHECK(!asi_direct_probe_offset_allowed(ASI_DIRECT_DISP0_DART, 0x34));
    CHECK(!asi_direct_probe_offset_allowed(ASI_DIRECT_DISP_0, 0));
    CHECK(!asi_direct_probe_offset_allowed(ASI_DIRECT_DISP_4, 0x20000));
}

/* Every iBoot run the armed probe found on boot windows-n1-56
 * (display-j813-probe-01/hardware-result.json): IOVA, length. */
static const struct {
    uint64_t iova, length;
} boot56_runs[] = {
    {UINT64_C(0x10001e70000), 0x4000},     {UINT64_C(0x10001f34000), 0x3f70000},
    {UINT64_C(0x10001e74000), 0xc0000},    {UINT64_C(0x10001248000), 0xc00000},
    {UINT64_C(0x10005ea4000), 0x7dc000},   {UINT64_C(0x10006680000), 0xa44000},
    {UINT64_C(0x100070c4000), 0x20000},    {UINT64_C(0x100070e4000), 0x8000},
};

static void test_arena(void)
{
    static uint64_t root[ASI_DIRECT_ROOT_ENTRIES];
    uint32_t busy = 0;
    uint32_t first = asi_direct_root_slot(ASI_J813_ARENA_BASE);
    uint32_t last = asi_direct_root_slot(ASI_J813_ARENA_BASE +
                                       ASI_J813_ARENA_LENGTH - 1);

    /* Same slot arithmetic as AppleDartHandoffCore's slot_for_iova. */
    CHECK(first == (uint32_t)((ASI_J813_ARENA_BASE >> 25) & 0x7ffu));
    CHECK(first == 4 && last == 11);
    CHECK(asi_direct_root_slot(ASI_J813_DVA_BASE - 1) == UINT32_MAX);
    CHECK(asi_direct_root_slot(ASI_J813_DVA_BASE + UINT64_C(64) * 1024 * 1024 *
                                                     1024) == UINT32_MAX);
    /* No run iBoot left in streams 0, 16 or 23 reaches the arena. */
    for (size_t i = 0; i < sizeof(boot56_runs) / sizeof(boot56_runs[0]); ++i) {
        uint64_t end = boot56_runs[i].iova + boot56_runs[i].length;
        CHECK(end <= ASI_J813_ARENA_BASE ||
              boot56_runs[i].iova >= ASI_J813_ARENA_BASE + ASI_J813_ARENA_LENGTH);
        CHECK(asi_direct_root_slot(end - 1) < first);
        root[asi_direct_root_slot(boot56_runs[i].iova)] = pte(TABLE_PA_BASE);
    }
    CHECK(asi_direct_arena_check(root, &busy) == ASI_DIRECT_OK);
    root[7] = pte(TABLE_PA_BASE + PAGE);
    CHECK(asi_direct_arena_check(root, &busy) == ASI_DIRECT_ERR_AMBIGUOUS &&
          busy == 7);
    root[7] = 0;
    root[11] = 1;
    CHECK(asi_direct_arena_check(root, &busy) == ASI_DIRECT_ERR_AMBIGUOUS &&
          busy == 11);
    root[11] = 0;
    root[12] = 1; /* just past the arena */
    CHECK(asi_direct_arena_check(root, &busy) == ASI_DIRECT_OK);
    CHECK(asi_direct_arena_check(NULL, &busy) == ASI_DIRECT_ERR_ARGUMENT);
}

int main(void)
{
    static struct fake f;
    uint16_t endian = 1;

    CHECK(*(uint8_t *)&endian == 1);
    g = &f;
    test_resources();
    test_allow_list();
    test_arena();
    test_normal();
    test_unsupported_streams();
    test_bad_tables();
    test_truncation();
    test_ram_query_error();
    test_table_in_os_ram();
    test_register_error();
    test_ambiguous_framebuffer();
    {
        const struct asi_dcp_board_config *j815 =
            asi_dcp_board_lookup(ASI_DCP_BOARD_J815);
        CHECK(j815 != NULL);
        CHECK(j815->board_id == ASI_DCP_BOARD_J815);
        CHECK(j815->panel_width == 2880u && j815->panel_height == 1864u &&
              j815->panel_stride == 11520u && j815->panel_width_mm == 326u &&
              j815->panel_height_mm == 211u);
        /* J815 iBoot maps the DCP stream up to 0x10008224000, inside
         * J813's arena slot 4: the J815 arena must start above it. */
        {
            static uint64_t root[ASI_DIRECT_ROOT_ENTRIES];
            uint32_t busy = 0u;
            CHECK(j815->arena_base >= UINT64_C(0x10008224000));
            root[asi_direct_root_slot_ex(j815, UINT64_C(0x1000821c000))] = 1u;
            CHECK(asi_direct_arena_check_ex(&asi_dcp_board_j813, root, &busy) ==
                      ASI_DIRECT_ERR_AMBIGUOUS &&
                  busy == 4u);
            CHECK(asi_direct_arena_check_ex(j815, root, &busy) == ASI_DIRECT_OK);
        }
        CHECK(asi_dcp_board_refine_from_fb_length(&asi_dcp_board_j813,
                                                  UINT64_C(17039360)) ==
              &asi_dcp_board_j813);
        CHECK(asi_dcp_board_refine_from_fb_length(&asi_dcp_board_j813,
                                                  UINT64_C(21479424)) ==
              &asi_dcp_board_j815);
        CHECK(asi_dcp_board_refine_from_fb_length(&asi_dcp_board_j813,
                                                  UINT64_C(0x03f70000)) ==
              &asi_dcp_board_j813);
        CHECK(asi_dcp_board_refine_from_fb_length(&asi_dcp_board_j813,
                                                  UINT64_C(0x04fa8000)) ==
              &asi_dcp_board_j815);
        CHECK(asi_dcp_board_refine_from_fb_length(&asi_dcp_board_j516c,
                                                  UINT64_C(32000000)) ==
              &asi_dcp_board_j516c);
    }
    /* J313 (MacBookAir10,1, T8103, macOS 27.2.1 26B131) + T8020 DART contract */
    {
        const struct asi_dcp_board_config *j313 =
            asi_dcp_board_lookup(ASI_DCP_BOARD_J313);
        const struct asi_direct_range j313_in[ASI_DIRECT_RESOURCE_COUNT] = {
            {ASI_J313_DISP_4_BASE, ASI_J313_DISP_4_LENGTH},
            {ASI_J313_DISP_0_BASE, ASI_J313_DISP_0_LENGTH},
            {ASI_J313_DCP_DART_BASE, ASI_J313_DCP_DART_LENGTH},
            {ASI_J313_DISP_1_BASE, ASI_J313_DISP_1_LENGTH},
            {ASI_J313_DISP0_DART_BASE, ASI_J313_DISP0_DART_LENGTH},
            {ASI_J313_DISP_3_BASE, ASI_J313_DISP_3_LENGTH},
            {ASI_J313_DISP_2_BASE, ASI_J313_DISP_2_LENGTH},
        };
        struct asi_direct_range j313_out[ASI_DIRECT_RESOURCE_COUNT];
        static uint64_t j313_root[ASI_DIRECT_ROOT_ENTRIES];
        uint32_t busy = 0u;

        CHECK(j313 == &asi_dcp_board_j313);
        CHECK(j313->board_id == ASI_DCP_BOARD_J313 &&
              j313->proto == ASI_DCP_PROTO_V27_2 && j313->dart_t8020 == 1u &&
              j313->require_range_inv == 0u);
        CHECK(j313->sid_dcp == 0u && j313->sid_piodma == 4u &&
              j313->sid_scanout == 0u);
        CHECK(j313->dva_base == 0u && j313->arena_base == UINT64_C(0xc0000000) &&
              j313->arena_length == UINT64_C(0x10000000));
        CHECK(j313->d411_reg_count == 7u &&
              j313->d411_regs[0].start == UINT64_C(0x230000000) &&
              j313->d411_regs[0].length == UINT64_C(0x3e8000) &&
              j313->d411_regs[5].start == UINT64_C(0x23b738000) &&
              j313->d411_regs[5].length == UINT64_C(0x1000) &&
              j313->d411_regs[6].start == UINT64_C(0x23bc3c000) &&
              j313->d411_regs[6].length == UINT64_C(0x1000));
        CHECK(j313->bw_scratch_addr == UINT64_C(0x23b738014) &&
              j313->bw_doorbell_addr == 0u);
        CHECK(j313->clock_count == 2u &&
              j313->clocks_hz[0] == UINT64_C(533333328) &&
              j313->clocks_hz[1] == 0u);
        CHECK(j313->primary_slot == 0u && j313->cursor_slot == 1u);
        CHECK(j313->panel_width == 2560u && j313->panel_height == 1600u &&
              j313->panel_stride == 10240u && j313->panel_width_mm == 286u &&
              j313->panel_height_mm == 179u && j313->panel_max_nits == 420u &&
              j313->panel_peak_nits == 420u &&
              j313->preferred_refresh_hz == 60u);
        CHECK(asi_dcp_board_detect_from_windows(j313_in,
                                                ASI_DIRECT_RESOURCE_COUNT) ==
              &asi_dcp_board_j313);
        CHECK(asi_direct_resources_validate_ex(j313, j313_in,
                                               ASI_DIRECT_RESOURCE_COUNT, 0,
                                               j313_out) == ASI_DIRECT_OK);
        CHECK(j313_out[ASI_DIRECT_DISP_3].start == ASI_J313_DISP_3_BASE &&
              j313_out[ASI_DIRECT_DISP0_DART].start ==
                  ASI_J313_DISP0_DART_BASE &&
              j313_out[ASI_DIRECT_DCP_DART].start == ASI_J313_DCP_DART_BASE);
        CHECK(asi_dcp_board_refine_from_fb_length(j313, UINT64_C(16384000)) ==
              j313);

        /* T8020 probe offset allow-list rejects T8110 registers and accepts T8020 */
        CHECK(asi_direct_probe_offset_allowed_ex(j313, ASI_DIRECT_DISP_3,
                                                 0x400044u));
        CHECK(asi_direct_probe_offset_allowed_ex(j313, ASI_DIRECT_DISP_3,
                                                 0x408114u));
        CHECK(!asi_direct_probe_offset_allowed_ex(j313, ASI_DIRECT_DISP_3,
                                                  0x600044u));
        CHECK(asi_direct_probe_offset_allowed_ex(
            j313, ASI_DIRECT_DISP0_DART,
            NTASI_DART_T8020_HANDOFF_PARAMS1_OFFSET));
        CHECK(asi_direct_probe_offset_allowed_ex(
            j313, ASI_DIRECT_DISP0_DART,
            NTASI_DART_T8020_HANDOFF_PARAMS2_OFFSET));
        CHECK(asi_direct_probe_offset_allowed_ex(
            j313, ASI_DIRECT_DISP0_DART,
            NTASI_DART_T8020_HANDOFF_CONFIG_OFFSET));
        CHECK(asi_direct_probe_offset_allowed_ex(
            j313, ASI_DIRECT_DISP0_DART,
            NTASI_DART_T8020_HANDOFF_TCR_BASE_OFFSET + 4u * 4u));
        CHECK(asi_direct_probe_offset_allowed_ex(
            j313, ASI_DIRECT_DISP0_DART,
            NTASI_DART_T8020_HANDOFF_TTBR_BASE_OFFSET + 16u * 4u));
        CHECK(!asi_direct_probe_offset_allowed_ex(
            j313, ASI_DIRECT_DISP0_DART,
            NTASI_DART_T8110_HANDOFF_PARAMS3_OFFSET));
        CHECK(!asi_direct_probe_offset_allowed_ex(
            j313, ASI_DIRECT_DISP0_DART,
            NTASI_DART_T8110_HANDOFF_TCR_BASE_OFFSET));
        CHECK(!asi_direct_probe_offset_allowed_ex(
            j313, ASI_DIRECT_DISP0_DART,
            NTASI_DART_T8020_HANDOFF_TCR_BASE_OFFSET + 4u * 1u));

        /* 32-bit T8020 root slot & arena checks */
        CHECK(asi_direct_root_slot_ex(j313, UINT64_C(0xc0000000)) == 96u);
        CHECK(asi_direct_root_slot_ex(j313, UINT64_C(0xcfffffff)) == 103u);
        CHECK(asi_direct_root_slot_ex(j313, UINT64_C(0x100000000)) ==
              UINT32_MAX);
        memset(j313_root, 0, sizeof(j313_root));
        j313_root[0] = 1u;
        j313_root[15] = 1u;
        CHECK(asi_direct_arena_check_ex(j313, j313_root, &busy) ==
              ASI_DIRECT_OK);
        j313_root[96] = 1u;
        CHECK(asi_direct_arena_check_ex(j313, j313_root, &busy) ==
                  ASI_DIRECT_ERR_AMBIGUOUS &&
              busy == 96u);
        j313_root[96] = 0u;
        j313_root[103] = 1u;
        CHECK(asi_direct_arena_check_ex(j313, j313_root, &busy) ==
                  ASI_DIRECT_ERR_AMBIGUOUS &&
              busy == 103u);

        /* Synthetic T8020 probe replay: sid_dcp==0 and sid_scanout==0 on separate
         * DARTs, T8020 PTE format (PA in bits 39:14, 36-bit PA), garbage past
         * entry 127 ignored. */
        {
            uint64_t r0_pa, r4_pa, rd_pa, l0_pa, l4_pa, ld_pa;
            uint64_t *r0, *r4, *rd, *l0, *l4, *ld;
            uint64_t t8020_pte = 0;
            const uint64_t j313_fb_pa = UINT64_C(0x880000000);
            const uint32_t j313_fb_pages = 1000u; /* 2560x1600x4 = 0xfa0000 */
            struct asi_direct_probe_io io;

            memset(g, 0, sizeof(*g));
            g->board = j313;
            g->fail_map_pa = UINT64_MAX;
            g->ram_error_pa = UINT64_MAX;
            set_reg(g, ASI_DIRECT_DISP_3, j313->asc_offset + 0x44u, 0x10u);
            set_reg(g, ASI_DIRECT_DISP_3, j313->asc_offset + 0x48u, 0x1u);
            set_reg(g, ASI_DIRECT_DISP_3, j313->mailbox_offset + 0x110u,
                    1u << 17);
            set_reg(g, ASI_DIRECT_DISP_3, j313->mailbox_offset + 0x114u,
                    1u << 17);
            set_reg(g, ASI_DIRECT_DISP0_DART,
                    NTASI_DART_T8020_HANDOFF_PARAMS1_OFFSET, 14u << 24);
            set_reg(g, ASI_DIRECT_DISP0_DART,
                    NTASI_DART_T8020_HANDOFF_PARAMS2_OFFSET, 1u);
            set_reg(g, ASI_DIRECT_DISP0_DART,
                    NTASI_DART_T8020_HANDOFF_CONFIG_OFFSET,
                    NTASI_DART_T8020_HANDOFF_CONFIG_LOCK);
            set_reg(g, ASI_DIRECT_DCP_DART,
                    NTASI_DART_T8020_HANDOFF_PARAMS1_OFFSET, 14u << 24);
            set_reg(g, ASI_DIRECT_DCP_DART,
                    NTASI_DART_T8020_HANDOFF_PARAMS2_OFFSET, 1u);
            set_reg(g, ASI_DIRECT_DCP_DART,
                    NTASI_DART_T8020_HANDOFF_CONFIG_OFFSET,
                    NTASI_DART_T8020_HANDOFF_CONFIG_LOCK);

            r0 = new_table(g, &r0_pa);
            l0 = new_table(g, &l0_pa);
            CHECK(ntasi_dart_pte_encode(&ntasi_dart_params_t8020, l0_pa, 0,
                                        &t8020_pte) == NTASI_DART_OK);
            r0[1] = (t8020_pte & ntasi_dart_params_t8020.offset_mask) |
                    NTASI_DART_PTE_VALID;
            /* Non-zero garbage past 4 GiB (entry 128) must be ignored by T8020 walk */
            r0[128] = UINT64_C(0xdeadbeef00000001);
            for (uint32_t i = 0; i < j313_fb_pages; ++i) {
                CHECK(ntasi_dart_pte_encode(&ntasi_dart_params_t8020,
                                            j313_fb_pa + i * PAGE, 0,
                                            &l0[i]) == NTASI_DART_OK);
            }

            r4 = new_table(g, &r4_pa);
            l4 = new_table(g, &l4_pa);
            CHECK(ntasi_dart_pte_encode(&ntasi_dart_params_t8020, l4_pa, 0,
                                        &t8020_pte) == NTASI_DART_OK);
            r4[2] = (t8020_pte & ntasi_dart_params_t8020.offset_mask) |
                    NTASI_DART_PTE_VALID;
            CHECK(ntasi_dart_pte_encode(&ntasi_dart_params_t8020,
                                        UINT64_C(0x890000000), 0, &l4[0]) ==
                  NTASI_DART_OK);

            rd = new_table(g, &rd_pa);
            ld = new_table(g, &ld_pa);
            CHECK(ntasi_dart_pte_encode(&ntasi_dart_params_t8020, ld_pa, 0,
                                        &t8020_pte) == NTASI_DART_OK);
            rd[1] = (t8020_pte & ntasi_dart_params_t8020.offset_mask) |
                    NTASI_DART_PTE_VALID;
            for (uint32_t i = 0; i < j313_fb_pages; ++i) {
                CHECK(ntasi_dart_pte_encode(&ntasi_dart_params_t8020,
                                            j313_fb_pa + i * PAGE, 0,
                                            &ld[i]) == NTASI_DART_OK);
            }

            set_reg(g, ASI_DIRECT_DISP0_DART,
                    NTASI_DART_T8020_HANDOFF_TCR_BASE_OFFSET,
                    NTASI_DART_T8020_HANDOFF_TCR_TRANSLATE_ENABLE);
            set_reg(g, ASI_DIRECT_DISP0_DART,
                    NTASI_DART_T8020_HANDOFF_TTBR_BASE_OFFSET,
                    NTASI_DART_T8020_HANDOFF_TTBR_VALID |
                        (uint32_t)(r0_pa >> 12));
            set_reg(g, ASI_DIRECT_DISP0_DART,
                    NTASI_DART_T8020_HANDOFF_TCR_BASE_OFFSET + 4u * 4u,
                    NTASI_DART_T8020_HANDOFF_TCR_TRANSLATE_ENABLE);
            set_reg(g, ASI_DIRECT_DISP0_DART,
                    NTASI_DART_T8020_HANDOFF_TTBR_BASE_OFFSET + 16u * 4u,
                    NTASI_DART_T8020_HANDOFF_TTBR_VALID |
                        (uint32_t)(r4_pa >> 12));
            set_reg(g, ASI_DIRECT_DCP_DART,
                    NTASI_DART_T8020_HANDOFF_TCR_BASE_OFFSET,
                    NTASI_DART_T8020_HANDOFF_TCR_TRANSLATE_ENABLE |
                        NTASI_DART_T8020_HANDOFF_TCR_BYPASS_DAPF);
            set_reg(g, ASI_DIRECT_DCP_DART,
                    NTASI_DART_T8020_HANDOFF_TTBR_BASE_OFFSET,
                    NTASI_DART_T8020_HANDOFF_TTBR_VALID |
                        (uint32_t)(rd_pa >> 12));

            io = io_for(g);
            CHECK(asi_direct_probe_collect_ex(j313, &io, &result) ==
                  ASI_DIRECT_OK);
            CHECK(g->foreign_reads == 0 && g->maps == g->unmaps);
            CHECK(result.streams[0].dart_role == ASI_DIRECT_DISP0_DART &&
                  result.streams[0].sid == 0u &&
                  result.streams[0].attach_status == 0 &&
                  result.streams[0].walked == 1u &&
                  result.streams[0].pa_width == 36u &&
                  result.streams[0].root_physical == r0_pa);
            CHECK(result.streams[1].dart_role == ASI_DIRECT_DISP0_DART &&
                  result.streams[1].sid == 4u &&
                  result.streams[1].attach_status == 0 &&
                  result.streams[1].walked == 1u &&
                  result.streams[1].root_physical == r4_pa);
            CHECK(result.streams[2].dart_role == ASI_DIRECT_DCP_DART &&
                  result.streams[2].sid == 0u &&
                  result.streams[2].attach_status == 0 &&
                  result.streams[2].walked == 1u &&
                  result.streams[2].root_physical == rd_pa);
            CHECK(result.fb_status == ASI_DIRECT_OK &&
                  result.fb_iova == UINT64_C(0x2000000) &&
                  result.fb_physical_address == j313_fb_pa &&
                  result.fb_length == (uint64_t)j313_fb_pages * PAGE);

            /* T8020 attach negative gates: BYPASS_DART, unaligned TTBR, busy */
            set_reg(g, ASI_DIRECT_DISP0_DART,
                    NTASI_DART_T8020_HANDOFF_TCR_BASE_OFFSET + 4u * 4u,
                    NTASI_DART_T8020_HANDOFF_TCR_TRANSLATE_ENABLE |
                        NTASI_DART_T8020_HANDOFF_TCR_BYPASS_DART);
            set_reg(g, ASI_DIRECT_DCP_DART,
                    NTASI_DART_T8020_HANDOFF_TTBR_BASE_OFFSET,
                    NTASI_DART_T8020_HANDOFF_TTBR_VALID | 0x1u); /* 4 KiB only */
            CHECK(asi_direct_probe_collect_ex(j313, &io, &result) ==
                  ASI_DIRECT_OK);
            CHECK(result.streams[1].attach_status ==
                  NTASI_DART_T8110_HANDOFF_MMIO_ERR_TCR);
            CHECK(result.streams[2].attach_status ==
                  NTASI_DART_T8110_HANDOFF_MMIO_ERR_RANGE);
        }

        /* M4 family (T8132 J713/J715/J604 and T6040/T6041 J614s/J616s/J614c/J616c)
         * resource contract, lookup, detection, and framebuffer refinement. */
        {
            const struct asi_dcp_board_config *j713 =
                asi_dcp_board_lookup(ASI_DCP_BOARD_J713);
            const struct asi_dcp_board_config *j715 =
                asi_dcp_board_lookup(ASI_DCP_BOARD_J715);
            const struct asi_dcp_board_config *j604 =
                asi_dcp_board_lookup(ASI_DCP_BOARD_J604);
            const struct asi_dcp_board_config *j614s =
                asi_dcp_board_lookup(ASI_DCP_BOARD_J614S);
            const struct asi_dcp_board_config *j616s =
                asi_dcp_board_lookup(ASI_DCP_BOARD_J616S);
            const struct asi_dcp_board_config *j614c =
                asi_dcp_board_lookup(ASI_DCP_BOARD_J614C);
            const struct asi_dcp_board_config *j616c =
                asi_dcp_board_lookup(ASI_DCP_BOARD_J616C);
            struct asi_direct_range norm[ASI_DIRECT_RESOURCE_COUNT];

            CHECK(j713 == &asi_dcp_board_j713 && j715 == &asi_dcp_board_j715 &&
                  j604 == &asi_dcp_board_j604 && j614s == &asi_dcp_board_j614s &&
                  j616s == &asi_dcp_board_j616s && j614c == &asi_dcp_board_j614c &&
                  j616c == &asi_dcp_board_j616c);
            CHECK(asi_dcp_board_detect_from_windows(
                      j713->windows, ASI_DIRECT_RESOURCE_COUNT) == j713);
            CHECK(asi_dcp_board_detect_from_windows(
                      j616s->windows, ASI_DIRECT_RESOURCE_COUNT) == j614s);
            CHECK(asi_direct_resources_validate_ex(
                      j713, j713->windows, ASI_DIRECT_RESOURCE_COUNT, 0,
                      norm) == ASI_DIRECT_OK);
            CHECK(asi_direct_resources_validate_ex(
                      j616s, j616s->windows, ASI_DIRECT_RESOURCE_COUNT, 0,
                      norm) == ASI_DIRECT_OK);
            /* T604x _CRS disp-0 is disjoint from disp-1 while D411 keeps full 0x4000000. */
            CHECK(j616s->windows[ASI_DIRECT_DISP_0].start +
                      j616s->windows[ASI_DIRECT_DISP_0].length <=
                  j616s->windows[ASI_DIRECT_DISP_1].start);
            CHECK(j616s->d411_regs[0].length == ASI_T604X_DISP_0_D411_LENGTH);
            CHECK(j616s->bw_scratch_addr == ASI_T604X_BW_SCRATCH_BASE);
            /* FB-length refinement within shared window families. */
            CHECK(asi_dcp_board_refine_from_fb_length(
                      j713, (uint64_t)j713->panel_stride * j713->panel_height) == j713);
            CHECK(asi_dcp_board_refine_from_fb_length(
                      j713, (uint64_t)j715->panel_stride * j715->panel_height) == j715);
            CHECK(asi_dcp_board_refine_from_fb_length(
                      j713, (uint64_t)j604->panel_stride * j604->panel_height) == j604);
            CHECK(asi_dcp_board_refine_from_fb_length(
                      j614s, (uint64_t)j614s->panel_stride * j614s->panel_height) == j614s);
            CHECK(asi_dcp_board_refine_from_fb_length(
                      j614s, (uint64_t)j616s->panel_stride * j616s->panel_height) == j616s);
            CHECK(asi_dcp_board_refine_from_fb_length(
                      j614c, (uint64_t)j616c->panel_stride * j616c->panel_height) == j616c);
        }
    }
    puts("apple-display-j813: resource contract and read-only probe replay "
         "passed");
    return 0;
}
