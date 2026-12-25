/* SPDX-License-Identifier: MIT */
/* Original ownership/serialization adapter. Initialization constants come from
 * public Linux's dual-licensed m5/initdata.rs, using the MIT option. */
#include "agxw_agx3_graph.h"
#include "agxw_agx3_generated.h"
#include "agxw_agx3_generated_26b123.h"
#include "agxw_agx3_generated_boards.h"
#include <string.h>
#define PAGE UINT64_C(0x4000)
#define PHYSICAL_END (UINT64_C(1) << 42)
#define COUNT(a) (sizeof(a) / sizeof((a)[0]))
_Static_assert(COUNT(g17_objects) == AGXW_G17_OBJECT_COUNT, "object count");
_Static_assert(COUNT(g17_mappings) == AGXW_G17_MAPPING_COUNT, "map count");
_Static_assert(COUNT(g17c_objects) == AGXW_G17_OBJECT_COUNT_26B123, "common26 objects");
_Static_assert(COUNT(g17c_mappings) == AGXW_G17_MAPPING_COUNT_26B123, "common26 maps");
_Static_assert(AGXW_G17_OBJECT_COUNT_26B123 <= AGXW_G17_OBJECT_COUNT_MAX, "max objects");
struct g17_plan
{
    uint32_t profile, object_count, mapping_count;
    size_t word_count;
    const struct agxw_g17_object_info *objects;
    const struct g17_word_run *words;
    const struct g17_mapping *mappings;
};
static const struct g17_plan g17_plans[] = {
    {AGXW_G17_PROFILE_25G76, COUNT(g17_objects), COUNT(g17_mappings), COUNT(g17_words),
     g17_objects, g17_words, g17_mappings},
    {AGXW_G17_PROFILE_26B123, COUNT(g17c_objects), COUNT(g17c_mappings), COUNT(g17c_words),
     g17c_objects, g17c_words, g17c_mappings},
    {AGXW_G17_PROFILE_J700_26B123, COUNT(g17_j700_objects), COUNT(g17_j700_mappings),
     COUNT(g17_j700_words), g17_j700_objects, g17_j700_words, g17_j700_mappings},
    {AGXW_G17_PROFILE_J704_26B123, COUNT(g17_j704_objects), COUNT(g17_j704_mappings),
     COUNT(g17_j704_words), g17_j704_objects, g17_j704_words, g17_j704_mappings},
    {AGXW_G17_PROFILE_J714_26B123, COUNT(g17_j714_objects), COUNT(g17_j714_mappings),
     COUNT(g17_j714_words), g17_j714_objects, g17_j714_words, g17_j714_mappings},
    {AGXW_G17_PROFILE_J716C_26B123, COUNT(g17_j716c_objects), COUNT(g17_j716c_mappings),
     COUNT(g17_j716c_words), g17_j716c_objects, g17_j716c_words, g17_j716c_mappings},
    {AGXW_G17_PROFILE_J775D_26B123, COUNT(g17_j775d_objects), COUNT(g17_j775d_mappings),
     COUNT(g17_j775d_words), g17_j775d_objects, g17_j775d_words, g17_j775d_mappings},
    {AGXW_G17_PROFILE_26C62, COUNT(g17c_objects), COUNT(g17c_mappings), COUNT(g17c_words),
     g17c_objects, g17c_words, g17c_mappings},
    {AGXW_G17_PROFILE_J700_26C62, COUNT(g17_j700_objects), COUNT(g17_j700_mappings),
     COUNT(g17_j700_words), g17_j700_objects, g17_j700_words, g17_j700_mappings},
    {AGXW_G17_PROFILE_J704_26C62, COUNT(g17_j704_objects), COUNT(g17_j704_mappings),
     COUNT(g17_j704_words), g17_j704_objects, g17_j704_words, g17_j704_mappings},
    {AGXW_G17_PROFILE_J714_26C62, COUNT(g17_j714_objects), COUNT(g17_j714_mappings),
     COUNT(g17_j714_words), g17_j714_objects, g17_j714_words, g17_j714_mappings},
    {AGXW_G17_PROFILE_J716C_26C62, COUNT(g17_j716c_objects), COUNT(g17_j716c_mappings),
     COUNT(g17_j716c_words), g17_j716c_objects, g17_j716c_words, g17_j716c_mappings},
    {AGXW_G17_PROFILE_J775D_26C62, COUNT(g17_j775d_objects), COUNT(g17_j775d_mappings),
     COUNT(g17_j775d_words), g17_j775d_objects, g17_j775d_words, g17_j775d_mappings},
};
static const struct g17_plan *plan_for(uint32_t profile)
{
    for (size_t i = 0; i < COUNT(g17_plans); i++)
        if (g17_plans[i].profile == profile)
            return &g17_plans[i];
    return NULL;
}
static int overlap(uint64_t a, uint64_t an, uint64_t b, uint64_t bn)
{
    return a < b + bn && b < a + an;
}
static int plan_valid(const struct g17_plan *plan)
{
    if (!plan || plan->object_count > AGXW_G17_OBJECT_COUNT_MAX)
        return 0;
    for (size_t i = 0; i < plan->mapping_count; i++)
    {
        const struct g17_mapping *m = &plan->mappings[i];
        uint64_t bytes = (uint64_t)m->pages * PAGE;
        if (!m->pages || m->pages > AGXW_G17_MAX_OBJECT_PAGES || (m->va & (PAGE - 1)) ||
            bytes > UINT64_MAX - m->va || m->protection > 6)
            return 0;
        if (m->object == UINT32_MAX)
        {
            if ((m->physical & (PAGE - 1)) || m->physical >= PHYSICAL_END ||
                bytes > PHYSICAL_END - m->physical)
                return 0;
        }
        else if (m->object >= plan->object_count ||
                 bytes != plan->objects[m->object].bytes)
            return 0;
        for (size_t j = 0; j < i; j++)
            if (overlap(m->va, bytes, plan->mappings[j].va,
                        (uint64_t)plan->mappings[j].pages * PAGE))
                return 0;
    }
    for (size_t i = 0; i < plan->word_count; i++)
    {
        const struct g17_word_run *w = &plan->words[i];
        if (w->object >= plan->object_count ||
            w->offset > plan->objects[w->object].bytes ||
            (uint64_t)w->count * 4 > plan->objects[w->object].bytes - w->offset)
            return 0;
    }
    return 1;
}
const struct agxw_g17_object_info *agxw_g17_object(uint32_t object)
{
    return object < AGXW_G17_OBJECT_COUNT ? &g17_objects[object] : NULL;
}
const struct agxw_g17_object_info *agxw_g17_profile_object(uint32_t profile,
                                                           uint32_t object)
{
    const struct g17_plan *plan = plan_for(profile);
    return plan && object < plan->object_count ? &plan->objects[object] : NULL;
}
uint32_t agxw_g17_profile_object_count(uint32_t profile)
{
    const struct g17_plan *plan = plan_for(profile);
    return plan ? plan->object_count : 0;
}
void agxw_g17_graph_init(struct agxw_g17_graph *g)
{
    if (g)
        memset(g, 0, sizeof(*g));
}
static int buffer_valid(const struct agxw_g17_graph *g, uint32_t id)
{
    const struct agxw_g17_buffer *b = &g->buffers[id];
    const struct g17_plan *plan = plan_for(g->profile);
    const struct agxw_g17_object_info *objs = plan ? plan->objects : NULL;
    if (!plan || id >= plan->object_count)
        return 0;
    if (objs[id].bytes == 0u)
        return !b->cpu && !b->pages && !b->cookie && b->page_count == 0u;
    if (!b->cpu || !b->pages || !b->cookie ||
        b->page_count != objs[id].bytes / PAGE ||
        objs[id].bytes > UINTPTR_MAX - (uintptr_t)b->cpu)
        return 0;
    for (uint32_t j = 0; j < id; j++)
    {
        const struct agxw_g17_buffer *p = &g->buffers[j];
        if (objs[j].bytes == 0u)
            continue;
        if (b->cookie == p->cookie || overlap((uintptr_t)b->cpu, objs[id].bytes,
                                              (uintptr_t)p->cpu, objs[j].bytes))
            return 0;
    }
    for (uint32_t n = 0; n < b->page_count; n++)
    {
        if (!b->pages[n] || (b->pages[n] & (PAGE - 1)) || b->pages[n] >= PHYSICAL_END)
            return 0;
        for (uint32_t j = 0; j <= id; j++)
        {
            if (objs[j].bytes == 0u)
                continue;
            for (uint32_t k = 0; k < (j == id ? n : g->buffers[j].page_count); k++)
                if (b->pages[n] == g->buffers[j].pages[k])
                    return 0;
        }
    }
    return 1;
}
static void put32(void *buffer, size_t offset, uint32_t value)
{
    unsigned char *p = (unsigned char *)buffer + offset;
    for (unsigned i = 0; i < 4; i++)
        p[i] = (unsigned char)(value >> (8 * i));
}
int agxw_g17_graph_build(struct agxw_g17_graph *g, const struct agxw_g17_ops *ops,
                         uint32_t profile, uint64_t timestamp)
{
    if (!g || !ops || !ops->context || !ops->allocate || !ops->release || !ops->sync ||
        g->state != AGXW_G17_EMPTY || g->owned_count || !plan_valid(plan_for(profile)))
        return AGXW_G17_ARGUMENT;
    const struct g17_plan *plan = plan_for(profile);
    const struct agxw_g17_object_info *objs = plan->objects;
    g->ops = *ops;
    g->profile = profile;
    g->object_count = plan->object_count;
    g->state = AGXW_G17_PREPARED;
    for (uint32_t i = 0; i < plan->object_count; i++)
    {
        struct agxw_g17_buffer *b = &g->buffers[i];
        if (objs[i].bytes == 0u)
        {
            memset(b, 0, sizeof(*b));
            g->owned_count = i + 1;
            continue;
        }
        int status =
            ops->allocate(ops->context, i, (uint32_t)(objs[i].bytes / PAGE), b);
        if (status)
        {
            g->platform_error = status;
            if (b->cpu || b->pages || b->cookie || b->page_count)
            {
                g->owned_count = i + 1;
                g->state = AGXW_G17_RETAINED;
                return AGXW_G17_OWNERSHIP;
            }
            if (agxw_g17_graph_release(g, NULL, 0))
                return AGXW_G17_CLEANUP;
            return AGXW_G17_ALLOCATION;
        }
        g->owned_count = i + 1;
        /* Malformed ownership metadata is not a safe release contract. */
        if (!buffer_valid(g, i))
        {
            g->state = AGXW_G17_RETAINED;
            return AGXW_G17_OWNERSHIP;
        }
        memset(b->cpu, 0, objs[i].bytes);
    }
    const int is_26c62 = agxw_g17_profile_is_26c62(profile);
    const int is_m5g = agxw_g17_profile_is_m5_graph(profile);
    const uint32_t hw_shift_lo = is_m5g ? 0x2720u : 0x2718u;
    const uint32_t root_ver_delta = is_m5g ? UINT32_C(0x00060000) : UINT32_C(0x00040000);
    for (size_t i = 0; i < plan->word_count; i++)
    {
        const struct g17_word_run *w = &plan->words[i];
        size_t off = w->offset;
        uint32_t val = w->value;
        if (is_26c62)
        {
            if (w->object <= 1u && off == 0u)
                val += root_ver_delta;
            else if (w->object == 3u && off >= hw_shift_lo && off < 0x2880u)
                off += 4u;
        }
        for (uint32_t n = 0; n < w->count; n++)
            put32(g->buffers[w->object].cpu, off + (size_t)n * 4, val);
    }
    /* Public M5PolicyBindings.boot_timestamp, not a captured boot's value.
     * common26 encodes boot_timestamp 0, as the Linux m5 encoder does. */
    if (profile == AGXW_G17_PROFILE_25G76)
    {
        put32(g->buffers[3].cpu, 0xb75c, (uint32_t)timestamp);
        put32(g->buffers[3].cpu, 0xb760, (uint32_t)(timestamp >> 32));
    }
    return AGXW_G17_OK;
}
/* Linux pgtable.rs pte_bits(): leaves in the borrowed kernel root (the
 * firmware-published `pagetables` root, upper half) are GLOBAL; leaves in the
 * driver-owned lower root (the low aliases) are non-global. */
static struct ntasi_agx_uat_prot protection(uint32_t id, uint64_t va)
{
    struct ntasi_agx_uat_prot p = {1, 1, 0, 0, 2, 0, va < PHYSICAL_END ? 1 : 0};
    if (id == 1 || id == 2 || id == 3 || id == 5)
        p.uxn = 1;
    if (id == 2)
        p.attridx = 0;
    if (id == 3)
        p.ap = 2;
    if (id == 4 || id == 5)
        p.attridx = 1;
    /* GPU-and-firmware shared RW (Linux PROT_GPU_FW_SHARED_RW). */
    if (id == 6)
    {
        p.ap = 0;
        p.uxn = 1;
        p.pxn = 1;
    }
    return p;
}
static const uint64_t *mapping_pages(const struct agxw_g17_graph *g,
                                     const struct g17_mapping *m,
                                     uint64_t scratch[AGXW_G17_MAX_OBJECT_PAGES])
{
    if (m->object != UINT32_MAX)
        return g->buffers[m->object].pages;
    for (uint32_t i = 0; i < m->pages; i++)
        scratch[i] = m->physical + (uint64_t)i * PAGE;
    return scratch;
}
static int unbind(struct agxw_g17_graph *g, struct ntasi_agx_uat_path_snapshot *journal,
                  size_t count)
{
    while (g->mapped_count)
    {
        const struct g17_mapping *m = &plan_for(g->profile)->mappings[g->mapped_count - 1];
        int status =
            agxw_kernel_uat_unmap_pages(g->mapper, m->va, m->pages, journal, count);
        if (status)
        {
            g->platform_error = status;
            g->state = AGXW_G17_RETAINED;
            return AGXW_G17_CLEANUP;
        }
        g->mapped_count--;
    }
    g->mapper = NULL;
    g->state = AGXW_G17_PREPARED;
    return 0;
}
int agxw_g17_graph_bind(struct agxw_g17_graph *g, struct agxw_kernel_uat_mapper *mapper,
                        struct ntasi_agx_uat_path_snapshot *journal, size_t count)
{
    uint64_t scratch[AGXW_G17_MAX_OBJECT_PAGES];
    struct ntasi_agx_uat_params geometry = {42, 42};
    const struct g17_plan *plan = g ? plan_for(g->profile) : NULL;
    if (!g || !plan || g->state != AGXW_G17_PREPARED ||
        g->owned_count != plan->object_count || !mapper || !mapper->configured ||
        mapper->geometry_id != 1 || mapper->recovery_required || !journal ||
        count < AGXW_G17_MAX_OBJECT_PAGES || g->mapped_count)
        return AGXW_G17_ARGUMENT;
    /* A missing mapping is the required public pre-handoff state. Transport
     * or corrupt-table errors are not evidence that the sentinel is absent. */
    uint64_t sentinel_pa = 0, sentinel_pte = 0;
    if (agxw_kernel_uat_translate(mapper, UINT64_C(0xfffffc20c07e0000), &sentinel_pa,
                                  &sentinel_pte) != NTASI_AGX_UAT_ERR_UNMAPPED)
        return AGXW_G17_MAPPING;
    /* The generic mapper supports idempotent maps, but that does not transfer
     * ownership of firmware-adopted PTEs. This owner creates only absent leaves. */
    for (uint32_t i = 0; i < plan->mapping_count; i++)
    {
        const struct g17_mapping *m = &plan->mappings[i];
        for (uint32_t n = 0; n < m->pages; n++)
        {
            uint64_t existing_pa = 0, existing_pte = 0;
            if (agxw_kernel_uat_translate(mapper, m->va + (uint64_t)n * PAGE,
                                          &existing_pa,
                                          &existing_pte) != NTASI_AGX_UAT_ERR_UNMAPPED)
                return AGXW_G17_MAPPING;
        }
    }
    for (uint32_t i = 0; i < plan->object_count; i++)
    {
        if (!buffer_valid(g, i))
        {
            g->state = AGXW_G17_RETAINED;
            return AGXW_G17_OWNERSHIP;
        }
        if (plan->objects[i].bytes == 0u)
            continue;
        int status = g->ops.sync(g->ops.context, &g->buffers[i]);
        if (status)
        {
            g->platform_error = status;
            return AGXW_G17_MAPPING;
        }
    }
    g->mapper = mapper;
    for (uint32_t i = 0; i < plan->mapping_count; i++)
    {
        const struct g17_mapping *m = &plan->mappings[i];
        const uint64_t *pages = mapping_pages(g, m, scratch);
        struct ntasi_agx_uat_prot p = protection(m->protection, m->va);
        int status = agxw_kernel_uat_map_pages(mapper, m->va, pages, m->pages, &p,
                                               journal, count);
        if (status)
        {
            g->platform_error = status;
            if (mapper->recovery_required)
            {
                g->state = AGXW_G17_RETAINED;
                return AGXW_G17_OWNERSHIP;
            }
            if (unbind(g, journal, count))
                return AGXW_G17_CLEANUP;
            return AGXW_G17_MAPPING;
        }
        g->mapped_count++;
    }
    /* Verify every materialized page and each alias against the owned backing,
     * including protection. This uses the actual UAT walker, not metadata. */
    for (uint32_t i = 0; i < plan->mapping_count; i++)
    {
        const struct g17_mapping *m = &plan->mappings[i];
        const uint64_t *pages = mapping_pages(g, m, scratch);
        struct ntasi_agx_uat_prot p = protection(m->protection, m->va);
        for (uint32_t n = 0; n < m->pages; n++)
        {
            uint64_t actual = 0, pte = 0, expected = 0;
            if (agxw_kernel_uat_translate(mapper, m->va + (uint64_t)n * PAGE, &actual,
                                          &pte) ||
                ntasi_agx_uat_pte_encode(&geometry, pages[n], &p, &expected) ||
                actual != pages[n] || pte != expected)
            {
                if (unbind(g, journal, count))
                    return AGXW_G17_CLEANUP;
                return AGXW_G17_MAPPING;
            }
        }
    }
    g->state = AGXW_G17_BOUND;
    return 0;
}
int agxw_g17_graph_release(struct agxw_g17_graph *g,
                           struct ntasi_agx_uat_path_snapshot *journal, size_t count)
{
    if (!g)
        return AGXW_G17_ARGUMENT;
    if (g->state == AGXW_G17_PUBLISHED || g->state == AGXW_G17_RETAINED)
        return AGXW_G17_OWNERSHIP;
    if (g->mapped_count && (!journal || count < AGXW_G17_MAX_OBJECT_PAGES))
        return AGXW_G17_ARGUMENT;
    if (g->mapped_count && unbind(g, journal, count))
        return AGXW_G17_CLEANUP;
    while (g->owned_count)
    {
        struct agxw_g17_buffer *b = &g->buffers[g->owned_count - 1];
        if (b->cookie != 0u || b->cpu != NULL)
        {
            int status = g->ops.release(g->ops.context, b);
            if (status)
            {
                g->platform_error = status;
                return AGXW_G17_CLEANUP;
            }
        }
        memset(b, 0, sizeof(*b));
        g->owned_count--;
    }
    agxw_g17_graph_init(g);
    return 0;
}
int agxw_g17_graph_retain(struct agxw_g17_graph *g, int published)
{
    if (!g || !g->owned_count || (published && g->state != AGXW_G17_BOUND))
        return AGXW_G17_ARGUMENT;
    g->state = published ? AGXW_G17_PUBLISHED : AGXW_G17_RETAINED;
    return 0;
}
