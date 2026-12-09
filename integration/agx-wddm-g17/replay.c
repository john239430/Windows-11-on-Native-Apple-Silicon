/* SPDX-License-Identifier: MIT */
/* End-to-end owned graph -> real kernel mapper -> actual UAT walk -> cleanup. */
#include "agxw_agx3_graph.h"
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
int agxw_kernel_uat_configure_geometry(struct agxw_kernel_uat_mapper *,
                                       const struct agxw_kernel_uat_page *,
                                       const struct agxw_kernel_uat_page *, uint64_t,
                                       uint64_t, const struct ntasi_agx_uat_params *);
int agxw_kernel_uat_translate(struct agxw_kernel_uat_mapper *, uint64_t, uint64_t *,
                              uint64_t *);
#define PAGE 0x4000u
#define NP 256u
static unsigned checks;
static void check(int v, const char *s)
{
    checks++;
    if (!v)
    {
        printf("FAIL %s\n", s);
        exit(1);
    }
    printf("PASS %s\n", s);
}
struct table
{
    uint64_t words[2048];
    int live;
};
static struct fixture
{
    struct table tables[NP];
    struct agxw_kernel_uat_mapper mapper;
    struct agxw_g17_graph graph;
    struct ntasi_agx_uat_path_snapshot journal[AGXW_G17_MAX_OBJECT_PAGES];
    unsigned alloc, freed, live, syncs, reads, writes, table_alloc, table_free;
    unsigned fail_alloc, fail_release, fail_sync, fail_write, fault_reads, fault_writes;
    int persistent_write, table_oas, bad_buffer, partial_failure, corrupt_alias,
        fail_read, table_duplicate, table_partial;
} f;
static uint64_t table_pa(unsigned n)
{
    return 0x200000ull + (uint64_t)n * PAGE;
}
static int32_t ta(void *c, uint32_t level, struct agxw_kernel_uat_page *p)
{
    (void)c;
    (void)level;
    if (f.table_duplicate)
    {
        *p = (struct agxw_kernel_uat_page){table_pa(0), 1, 0};
        return 0;
    }
    for (unsigned i = 2; i < NP; i++)
        if (!f.tables[i].live)
        {
            memset(&f.tables[i], 0, sizeof(f.tables[i]));
            f.tables[i].live = 1;
            f.table_alloc++;
            p->physical_address = f.table_oas ? (1ull << 42) : table_pa(i);
            p->cpu_cookie = i + 1;
            p->platform_cookie = 0;
            if (f.table_partial && f.table_alloc == (unsigned)f.table_partial)
            {
                f.fault_reads = f.reads;
                f.fault_writes = f.writes;
                return -1;
            }
            return 0;
        }
    return -1;
}
static void tf(void *c, const struct agxw_kernel_uat_page *p)
{
    (void)c;
    unsigned i = (unsigned)p->cpu_cookie - 1;
    check(i < NP && f.tables[i].live, "table freed exactly once");
    f.tables[i].live = 0;
    f.table_free++;
}
static int32_t tr(void *c, const struct agxw_kernel_uat_page *p, uint32_t off,
                  uint64_t *v)
{
    (void)c;
    unsigned i = (unsigned)p->cpu_cookie - 1;
    f.reads++;
    if (f.fail_read)
        return -1;
    if (i >= NP || !f.tables[i].live || off > PAGE - 8 ||
        p->physical_address != table_pa(i))
        return -1;
    *v = f.tables[i].words[off / 8];
    return 0;
}
static int32_t tw(void *c, const struct agxw_kernel_uat_page *p, uint32_t off,
                  uint64_t v)
{
    (void)c;
    unsigned i = (unsigned)p->cpu_cookie - 1;
    f.writes++;
    if (f.fail_write && f.writes >= f.fail_write)
    {
        if (!f.persistent_write)
            f.fail_write = 0;
        return -1;
    }
    if (i >= NP || !f.tables[i].live || off > PAGE - 8 ||
        p->physical_address != table_pa(i))
        return -1;
    if (f.corrupt_alias && (v & (1ull << 55)) && ((v >> 6) & 3) == 2)
    {
        v ^= PAGE;
        f.corrupt_alias = 0;
    }
    f.tables[i].words[off / 8] = v;
    return 0;
}
static void ts(void *c)
{
    (void)c;
    f.syncs++;
}
static int ga(void *c, uint32_t id, uint32_t pages, struct agxw_g17_buffer *b)
{
    (void)c;
    f.alloc++;
    if (f.fail_alloc == f.alloc)
        return -1;
    b->cpu = malloc((size_t)pages * PAGE);
    b->pages = malloc((size_t)pages * 8);
    if (!b->cpu || !b->pages)
        abort();
    memset(b->cpu, 0xa5, (size_t)pages * PAGE);
    b->page_count = pages;
    b->cookie = id + 1;
    for (unsigned i = 0; i < pages; i++)
        b->pages[i] = 0x10020000000ull + (uint64_t)id * 0x200000 + (uint64_t)i * PAGE;
    if (f.bad_buffer == 1)
        b->pages[0] = 1ull << 42;
    if (f.bad_buffer == 2 && id == 1)
        b->pages[0] = 0x10020000000ull;
    f.live++;
    return f.partial_failure ? -1 : 0;
}
static int gr(void *c, struct agxw_g17_buffer *b)
{
    (void)c;
    if (f.fail_release)
    {
        f.fail_release = 0;
        return -1;
    }
    free(b->cpu);
    free(b->pages);
    memset(b, 0, sizeof(*b));
    f.live--;
    f.freed++;
    return 0;
}
static int gs(void *c, const struct agxw_g17_buffer *b)
{
    (void)c;
    (void)b;
    return f.fail_sync ? -1 : 0;
}
static struct agxw_g17_ops ops = {&f, ga, gr, gs};
static void setup(void)
{
    memset(&f, 0, sizeof(f));
    f.tables[0].live = f.tables[1].live = 1;
    struct agxw_kernel_uat_ops o = {&f, ta, tf, tr, tw, ts, NULL};
    agxw_kernel_uat_init(&f.mapper, &o);
    agxw_g17_graph_init(&f.graph);
    struct agxw_kernel_uat_page a = {table_pa(0), 1, 0}, b = {table_pa(1), 2, 0};
    struct ntasi_agx_uat_params p = {42, 42};
    check(!agxw_kernel_uat_configure_geometry(&f.mapper, &a, &b, 0,
                                              UINT64_MAX - (PAGE - 1), &p),
          "configure real 42-bit mapper");
}
static int bind(void)
{
    return agxw_g17_graph_bind(&f.graph, &f.mapper, f.journal,
                               AGXW_G17_MAX_OBJECT_PAGES);
}
static int release(void)
{
    return agxw_g17_graph_release(&f.graph, f.journal, AGXW_G17_MAX_OBJECT_PAGES);
}
static void retained_test_cleanup(void)
{ /* Fixture process owns artificial allocations; no target cleanup is implied. */
    for (unsigned i = 0; i < AGXW_G17_OBJECT_COUNT_MAX; i++)
    {
        free(f.graph.buffers[i].cpu);
        free(f.graph.buffers[i].pages);
    }
}
static void dump_mappings(const char *directory)
{
    char name[1024];
    snprintf(name, sizeof(name), "%s/mappings.txt", directory);
    FILE *out = fopen(name, "w");
    if (!out)
        exit(2);
    for (unsigned sel = 0; sel < 2; sel++)
        for (unsigned a = 0; a < 64; a++)
        {
            uint64_t v = f.tables[sel].words[a];
            if (!(v & 1))
                continue;
            unsigned i =
                (unsigned)(((v & NTASI_AGX_UAT_OFFSET_MASK) - table_pa(0)) / PAGE);
            if (i >= NP)
                exit(2);
            for (unsigned b = 0; b < 2048; b++)
            {
                v = f.tables[i].words[b];
                if (!(v & 1))
                    continue;
                unsigned j =
                    (unsigned)(((v & NTASI_AGX_UAT_OFFSET_MASK) - table_pa(0)) / PAGE);
                if (j >= NP)
                    exit(2);
                for (unsigned c = 0; c < 2048; c++)
                    if (f.tables[j].words[c] & 1)
                    {
                        uint64_t va = (sel ? ~((1ull << 42) - 1) : 0) |
                                      ((uint64_t)a << 36) | ((uint64_t)b << 25) |
                                      ((uint64_t)c << 14),
                                 pa, pte;
                        if (agxw_kernel_uat_translate(&f.mapper, va, &pa, &pte))
                            exit(2);
                        fprintf(out, "%016" PRIx64 " %016" PRIx64 " %016" PRIx64 "\n",
                                va, pa, pte);
                    }
            }
        }
    if (fclose(out))
        exit(2);
}
int main(int argc, char **argv)
{
    if (argc != 3)
        return 2;
    uint64_t timestamp = strtoull(argv[2], NULL, 10);
    setup();
    check(!agxw_g17_graph_build(&f.graph, &ops, AGXW_G17_PROFILE_25G76, timestamp),
          "complete owned graph built");
    check(f.live == 15 && f.graph.state == AGXW_G17_PREPARED,
          "all 15 objects owned but unpublished");
    for (unsigned i = 0; i < 15; i++)
    {
        char name[1024];
        snprintf(name, sizeof(name), "%s/object-%02u.bin", argv[1], i);
        FILE *out = fopen(name, "wb");
        if (!out)
            return 2;
        const struct agxw_g17_object_info *d = agxw_g17_object(i);
        check(fwrite(f.graph.buffers[i].cpu, 1, d->bytes, out) == d->bytes,
              "complete object written");
        fclose(out);
    }
    check(!bind() && f.graph.mapped_count == 43,
          "all RAM aliases and MMIO page mappings installed");
    dump_mappings(argv[1]);
    for (unsigned i = 0; i < 15; i++)
    {
        const struct agxw_g17_object_info *d = agxw_g17_object(i);
        for (unsigned n = 0; n < f.graph.buffers[i].page_count; n++)
        {
            uint64_t pa, pte;
            check(!agxw_kernel_uat_translate(&f.mapper, d->va + (uint64_t)n * PAGE, &pa,
                                             &pte) &&
                      pa == f.graph.buffers[i].pages[n],
                  "actual UAT walk resolves owned page");
        }
    }
    uint64_t pa, pte;
    check(agxw_kernel_uat_translate(&f.mapper, 0xfffffc20c07e0000ull, &pa, &pte) != 0,
          "unmapped sentinel stays unmapped");
    check(agxw_kernel_uat_translate(&f.mapper, 1ull << 43, &pa, &pte) != 0,
          "noncanonical address cannot alias valid root");
    check(!release() && !f.live && !f.mapper.mapping_count,
          "reverse cleanup releases only unmapped resources");
    check(!agxw_kernel_uat_unconfigure(&f.mapper) && f.table_alloc == f.table_free,
          "all owned tables released; borrowed roots preserved");
    for (unsigned n = 1; n <= 15; n++)
    {
        setup();
        f.fail_alloc = n;
        check(agxw_g17_graph_build(&f.graph, &ops, AGXW_G17_PROFILE_25G76, timestamp) !=
                      0 &&
                  !f.live,
              "allocation failure unwinds prior objects");
    }
    setup();
    check(agxw_g17_graph_build(&f.graph, &ops, 0, timestamp) != 0 && !f.alloc,
          "wrong firmware rejected before allocation");
    setup();
    f.bad_buffer = 1;
    check(agxw_g17_graph_build(&f.graph, &ops, AGXW_G17_PROFILE_25G76, timestamp) !=
                  0 &&
              f.graph.state == AGXW_G17_RETAINED && !f.freed,
          "malformed OAS allocation retained without unsafe free");
    retained_test_cleanup();
    setup();
    f.bad_buffer = 2;
    check(agxw_g17_graph_build(&f.graph, &ops, AGXW_G17_PROFILE_25G76, timestamp) !=
                  0 &&
              f.graph.state == AGXW_G17_RETAINED && !f.freed,
          "overlapping allocation retained without double free");
    retained_test_cleanup();
    setup();
    check(!agxw_g17_graph_build(&f.graph, &ops, AGXW_G17_PROFILE_25G76, timestamp),
          "cleanup fault graph prepared");
    f.fail_release = 1;
    check(release() != 0 && f.live == 15, "release failure retains owner");
    check(!release() && !f.live, "known unbound cleanup can retry");
    setup();
    check(!agxw_g17_graph_build(&f.graph, &ops, AGXW_G17_PROFILE_25G76, timestamp),
          "sync fault graph prepared");
    f.fail_sync = 1;
    check(bind() != 0 && !f.mapper.mapping_count,
          "sync failure before any page publication");
    check(!release() && !f.live, "unpublished sync failure can release");
    setup();
    check(!agxw_g17_graph_build(&f.graph, &ops, AGXW_G17_PROFILE_25G76, timestamp),
          "map fault graph prepared");
    f.fail_write = 7;
    check(bind() != 0 && !f.graph.mapped_count && !f.mapper.mapping_count,
          "failed map rolls back previous mappings");
    check(!release() && !f.live, "known rolled-back map failure can release");
    setup();
    check(!agxw_g17_graph_build(&f.graph, &ops, AGXW_G17_PROFILE_25G76, timestamp),
          "uncertain map graph prepared");
    f.fail_write = 7;
    f.persistent_write = 1;
    check(bind() != 0 && f.graph.state == AGXW_G17_RETAINED && f.live == 15,
          "failed rollback retains every graph backing");
    check(release() == AGXW_G17_OWNERSHIP && !f.freed,
          "uncertain graph cannot be freed");
    retained_test_cleanup();
    setup();
    check(!agxw_g17_graph_build(&f.graph, &ops, AGXW_G17_PROFILE_25G76, timestamp) &&
              !bind(),
          "publication graph prepared and mapped");
    check(!agxw_g17_graph_retain(&f.graph, 1) && release() == AGXW_G17_OWNERSHIP &&
              !f.freed,
          "published graph has no invented drain proof");
    retained_test_cleanup();
    setup();
    unsigned before = f.reads + f.writes;
    uint64_t bad = 1ull << 42;
    struct ntasi_agx_uat_prot prot = {1, 1, 1, 0, 2, 0, 1};
    check(agxw_kernel_uat_map_pages(&f.mapper, 0xfffffc2000000000ull, &bad, 1, &prot,
                                    f.journal, 94) != 0 &&
              before == f.reads + f.writes,
          "out-of-OAS data rejected before table callback");
    f.table_oas = 1;
    bad = 0x10020000000ull;
    check(agxw_kernel_uat_map_pages(&f.mapper, 0xfffffc2000000000ull, &bad, 1, &prot,
                                    f.journal, 94) != 0 &&
              !f.mapper.mapping_count,
          "out-of-OAS allocated table rejected");

    setup();
    struct agxw_g17_ops incomplete = ops;
    incomplete.sync = NULL;
    check(agxw_g17_graph_build(&f.graph, &incomplete, AGXW_G17_PROFILE_25G76,
                               timestamp) != 0 &&
              !f.alloc,
          "missing visibility operation rejected before allocation");
    setup();
    f.partial_failure = 1;
    check(agxw_g17_graph_build(&f.graph, &ops, AGXW_G17_PROFILE_25G76, timestamp) !=
                  0 &&
              f.graph.state == AGXW_G17_RETAINED && f.live == 1 && !f.freed,
          "partial allocator failure retains returned ownership");
    retained_test_cleanup();
    setup();
    uint64_t existing = 0x10018000000ull;
    check(!agxw_kernel_uat_map_pages(&f.mapper, agxw_g17_object(0)->va, &existing, 1,
                                     &prot, f.journal, 94),
          "unrelated existing mapping installed");
    check(!agxw_g17_graph_build(&f.graph, &ops, AGXW_G17_PROFILE_25G76, timestamp) &&
              bind() != 0 && !f.graph.mapped_count && f.mapper.mapping_count == 1,
          "graph refuses overlapping live mapping");
    check(!agxw_kernel_uat_translate(&f.mapper, agxw_g17_object(0)->va, &pa, &pte) &&
              pa == existing,
          "overlap failure preserves unrelated PTE");
    check(!release(), "overlap releases only graph allocations");
    setup();
    check(!agxw_g17_graph_build(&f.graph, &ops, AGXW_G17_PROFILE_25G76, timestamp) &&
              !bind(),
          "release failure graph bound");
    f.fail_write = f.writes + 1;
    check(release() != 0 && f.graph.state == AGXW_G17_RETAINED && f.live == 15 &&
              !f.freed,
          "failed unmap retains every backing");
    retained_test_cleanup();
    setup();
    uint64_t high = 63ull << 36;
    existing = 0x10018000000ull;
    check(!agxw_kernel_uat_map_pages(&f.mapper, high, &existing, 1, &prot, f.journal,
                                     94) &&
              !agxw_kernel_uat_translate(&f.mapper, high, &pa, &pte) && pa == existing,
          "highest 42-bit low root entry resolves");
    f.tables[0].words[63] = 0;
    check(!agxw_kernel_uat_reconcile_pages(&f.mapper, high, &existing, 1, &prot,
                                           f.journal, 94) &&
              !agxw_kernel_uat_translate(&f.mapper, high, &pa, &pte) && pa == existing,
          "reconcile uses same 42-bit geometry after parent replacement");
    check(!agxw_kernel_uat_unmap_pages(&f.mapper, high, 1, f.journal, 94) &&
              agxw_kernel_uat_translate(&f.mapper, high, &pa, &pte) != 0,
          "42-bit unmap removes highest root mapping");
    setup();
    f.tables[0].words[0] = (1ull << 42) | 3;
    before = f.reads;
    check(agxw_kernel_uat_translate(&f.mapper, 0, &pa, &pte) != 0 &&
              f.reads == before + 1,
          "out-of-OAS table pointer rejected before downstream callback");
    setup();
    check(
        !agxw_kernel_uat_map_pages(&f.mapper, 0, &existing, 1, &prot, f.journal, 94) &&
            !agxw_kernel_uat_translate(&f.mapper, 0, &pa, &pte),
        "leaf corruption setup");
    unsigned found = 0;
    for (unsigned i = 0; i < NP; i++)
        for (unsigned j = 0; j < 2048; j++)
            if (f.tables[i].words[j] == pte)
            {
                f.tables[i].words[j] =
                    (pte & ~NTASI_AGX_UAT_OFFSET_MASK) | (1ull << 42);
                found++;
            }
    check(found == 1, "mutated actual materialized leaf only");
    check(agxw_kernel_uat_translate(&f.mapper, 0, &pa, &pte) != 0 && pa == 0 &&
              pte == 0,
          "out-of-OAS leaf rejected without exported translation");
    setup();
    check(!agxw_g17_graph_build(&f.graph, &ops, AGXW_G17_PROFILE_25G76, timestamp),
          "alias corruption graph prepared");
    f.corrupt_alias = 1;
    check(bind() != 0 && !f.graph.mapped_count && !f.mapper.mapping_count,
          "actual alias PTE mismatch rejects and unmaps graph");
    check(!release() && !f.live,
          "alias verification rollback permits known clean release");
    setup();
    check(!agxw_kernel_uat_unconfigure(&f.mapper),
          "root rejection starts unconfigured");
    struct agxw_kernel_uat_page invalid_root = {1ull << 42, 1, 0};
    struct agxw_kernel_uat_page valid_root = {table_pa(1), 2, 0};
    struct ntasi_agx_uat_params geometry = {42, 42};
    before = f.reads + f.writes;
    check(agxw_kernel_uat_configure_geometry(&f.mapper, &invalid_root, &valid_root, 0,
                                             UINT64_MAX - (PAGE - 1), &geometry) != 0 &&
              before == f.reads + f.writes && !f.mapper.configured,
          "out-of-OAS root rejected before callback");
    setup();
    check(!agxw_kernel_uat_map_pages(&f.mapper, 0xfffffc20c07e0000ull, &existing, 1,
                                     &prot, f.journal, 94),
          "foreign sentinel mapping installed");
    check(!agxw_g17_graph_build(&f.graph, &ops, AGXW_G17_PROFILE_25G76, timestamp),
          "sentinel collision graph prepared");
    before = f.writes;
    check(bind() != 0 && !f.graph.mapped_count && f.mapper.mapping_count == 1 &&
              before == f.writes,
          "pre-existing sentinel rejected without PTE writes");
    check(!release(), "sentinel refusal can release graph");
    setup();
    check(!agxw_g17_graph_build(&f.graph, &ops, AGXW_G17_PROFILE_25G76, timestamp),
          "unreadable sentinel graph prepared");
    f.fail_read = 1;
    before = f.writes;
    check(bind() != 0 && !f.graph.mapped_count && before == f.writes,
          "sentinel read failure is not absence proof");
    check(!release(), "unreadable sentinel refusal can release unpublished graph");
    setup();
    uint64_t foreign_pa = 0x381014000ull;
    struct ntasi_agx_uat_prot foreign_prot = {1, 1, 1, 0, 1, 0, 1};
    check(!agxw_kernel_uat_map_pages(&f.mapper, 0xfffffc2180000000ull, &foreign_pa, 1,
                                     &foreign_prot, f.journal, 94),
          "foreign identical MMIO PTE installed");
    /* Firmware-adopted tables have live PTEs but no mapper mapping ledger. */
    memset(f.mapper.mappings, 0, sizeof(f.mapper.mappings));
    f.mapper.mapping_count = 0;
    check(!agxw_g17_graph_build(&f.graph, &ops, AGXW_G17_PROFILE_25G76, timestamp),
          "foreign MMIO graph prepared");
    before = f.writes;
    check(bind() != 0 && !f.graph.mapped_count && before == f.writes,
          "identical untracked MMIO rejected before first graph PTE write");
    check(!release() &&
              !agxw_kernel_uat_translate(&f.mapper, 0xfffffc2180000000ull, &pa, &pte) &&
              pa == foreign_pa,
          "graph release preserves foreign identical MMIO PTE");
    setup();
    check(!agxw_g17_graph_build(&f.graph, &ops, AGXW_G17_PROFILE_25G76, timestamp),
          "duplicate table allocator graph prepared");
    f.table_duplicate = 1;
    check(bind() != 0 && f.mapper.recovery_required && !f.table_free &&
              f.tables[0].live && f.graph.state == AGXW_G17_RETAINED,
          "duplicate borrowed-root allocation quarantined without free");
    check(release() == AGXW_G17_OWNERSHIP && !f.freed,
          "duplicate table allocation retains all graph prerequisites");
    retained_test_cleanup();
    setup();
    check(!agxw_g17_graph_build(&f.graph, &ops, AGXW_G17_PROFILE_25G76, timestamp),
          "partial table allocation graph prepared");
    f.table_partial = 1;
    check(bind() != 0 && f.mapper.recovery_required && !f.table_free &&
              f.mapper.table_count == 3 && f.graph.state == AGXW_G17_RETAINED,
          "partial table allocation descriptor retained with recovery latch");
    retained_test_cleanup();
    setup();
    check(!agxw_g17_graph_build(&f.graph, &ops, AGXW_G17_PROFILE_25G76, timestamp),
          "deep partial table allocation graph prepared");
    f.table_partial = 2;
    check(bind() != 0 && f.mapper.recovery_required && !f.table_free &&
              f.mapper.table_count == 4 && f.graph.state == AGXW_G17_RETAINED &&
              f.reads == f.fault_reads && f.writes == f.fault_writes,
          "deep partial allocation stops rollback traffic and retains prerequisites");
    retained_test_cleanup();

    /* common26 (GPU firmware 26B123): lower-table prelink, 18 objects, 46 mappings. */
    static const uint64_t links[] = {0x1000080000ull, 0x7201838000ull, 0x7201840000ull,
                                     0x7201848000ull, 0x7201870000ull, 0x7201898000ull,
                                     0x72018c0000ull, 0x8000000000ull};
    setup();
    check(!agxw_kernel_uat_link_tables(&f.mapper, links, 8, f.journal, 94),
          "common26 lower tables linked before start");
    check((f.tables[0].words[1] & 3) == 3 && (f.tables[0].words[7] & 3) == 3 &&
              (f.tables[0].words[8] & 3) == 3 && !f.mapper.mapping_count,
          "lower root entries 1, 7 and 8 link tables without a mapping record");
    for (unsigned i = 0; i < 8; i++)
        check(agxw_kernel_uat_translate(&f.mapper, links[i], &pa, &pte) ==
                  NTASI_AGX_UAT_ERR_UNMAPPED,
              "linked lower page has no leaf");
    check(!agxw_kernel_uat_link_tables(&f.mapper, links, 8, f.journal, 94),
          "linking again is idempotent");
    check(!agxw_g17_graph_build(&f.graph, &ops, AGXW_G17_PROFILE_26B123, 0) &&
              f.live == 18 && f.graph.object_count == 18,
          "common26 graph owns 18 objects");
    for (unsigned i = 0; i < 18; i++)
    {
        char name[1024];
        snprintf(name, sizeof(name), "%s/c26-object-%02u.bin", argv[1], i);
        FILE *out = fopen(name, "wb");
        if (!out)
            return 2;
        const struct agxw_g17_object_info *d =
            agxw_g17_profile_object(AGXW_G17_PROFILE_26B123, i);
        check(d && fwrite(f.graph.buffers[i].cpu, 1, d->bytes, out) == d->bytes,
              "common26 object written");
        fclose(out);
    }
    check(!bind() && f.graph.mapped_count == AGXW_G17_MAPPING_COUNT_26B123,
          "common26 objects, lower aliases and MMIO windows mapped");
    {
        const struct agxw_g17_object_info *kick =
            agxw_g17_profile_object(AGXW_G17_PROFILE_26B123, AGXW_G17_KICK_SHARED);
        struct ntasi_agx_uat_params g = {42, 42};
        struct ntasi_agx_uat_prot shared = {1, 0, 1, 1, 2, 0, 0};
        uint64_t expected = 0;
        check(!agxw_kernel_uat_translate(&f.mapper, kick->va, &pa, &pte) &&
                  !ntasi_agx_uat_pte_encode(&g, pa, &shared, &expected) && pte == expected &&
                  pa == f.graph.buffers[AGXW_G17_KICK_SHARED].pages[0],
              "KICK_SHARED is GPU+firmware shared RW");
    }
    check(!agxw_kernel_uat_translate(&f.mapper, 0x7201838000ull, &pa, &pte) &&
              pa == f.graph.buffers[AGXW_G17_PB_DESCRIPTOR].pages[0],
          "PB lower view aliases its object in the prelinked table");
    check(!agxw_kernel_uat_translate(&f.mapper, 0x72018c0000ull + 7 * PAGE, &pa, &pte) &&
              pa == f.graph.buffers[AGXW_G17_COMPLETION_3].pages[7],
          "last completion ring alias resolves");
    check(agxw_kernel_uat_translate(&f.mapper, 0xfffffc20c07e0000ull, &pa, &pte) != 0,
          "common26 sentinel stays unmapped");
    check(!release() && !f.live && !f.mapper.mapping_count, "common26 graph released");
    check(!agxw_kernel_uat_unlink_tables(&f.mapper, links, 8, f.journal, 94) &&
              !(f.tables[0].words[1] & 1) && !(f.tables[0].words[7] & 1) &&
              !(f.tables[0].words[8] & 1),
          "unlink reclaims the prelinked tables");
    check(!agxw_kernel_uat_unconfigure(&f.mapper) && f.table_alloc == f.table_free,
          "common26: every owned table released");
    setup();
    struct ntasi_agx_uat_prot rw = {1, 1, 1, 0, 2, 0, 1};
    uint64_t one = 0x10030000000ull;
    check(!agxw_kernel_uat_link_tables(&f.mapper, links, 8, f.journal, 94) &&
              !agxw_kernel_uat_map_pages(&f.mapper, links[1], &one, 1, &rw, f.journal, 94) &&
              !agxw_kernel_uat_unlink_tables(&f.mapper, links, 8, f.journal, 94) &&
              !agxw_kernel_uat_translate(&f.mapper, links[1], &pa, &pte) && pa == one,
          "unlink keeps a table that still holds a recorded mapping");
    check(!agxw_kernel_uat_unmap_pages(&f.mapper, links[1], 1, f.journal, 94) &&
              !agxw_kernel_uat_unconfigure(&f.mapper) && f.table_alloc == f.table_free,
          "the mapping's own unmap reclaims the rest");
    printf("RESULT PASS %u\n", checks);
    return 0;
}
