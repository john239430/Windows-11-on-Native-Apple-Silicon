/* SPDX-License-Identifier: MIT */

#include "agxw_kernel_uat.h"

#define AGXW_KERNEL_UAT_BATCH_ACTIVE       0x01u
#define AGXW_KERNEL_UAT_BATCH_TLBI_PENDING 0x02u

_Static_assert(sizeof(struct agxw_kernel_uat_table) == 32u,
               "agxw_kernel_uat_table must stay 32 bytes (adapter layout)");
_Static_assert(AGXW_KERNEL_UAT_TABLE_LOOKUP_SLOTS == AGXW_KERNEL_UAT_MAX_TABLES,
               "table lookup slots must match max tables");

static void agxw_kernel_uat_zero(void *value, size_t size)
{
    unsigned char *bytes = (unsigned char *)value;
    size_t index;

    for (index = 0; index < size; index++) {
        bytes[index] = 0;
    }
}

static int agxw_kernel_uat_page_valid(
    const struct agxw_kernel_uat_page *page)
{
    return page != NULL && page->physical_address != 0u &&
           (page->physical_address &
            (NTASI_AGX_UAT_PAGE_SIZE - 1u)) == 0u &&
           (page->physical_address >> 48) == 0u && page->cpu_cookie != 0u;
}

/* Supported UAT geometries: legacy G14 (39/0), AGX3+ (42/42),
 * T8103/T8112 single-die G13G/G14G (39/40), and T6000-T6022 G13X/G14X (39/42). */
static int agxw_kernel_uat_geometry_valid(const struct ntasi_agx_uat_params *p) {
    return p != NULL &&
           ((p->l0_bit == 39u && p->oas == 0u) ||
            (p->l0_bit == 42u && p->oas == 42u) ||
            (p->l0_bit == 39u && p->oas == 40u) ||
            (p->l0_bit == 39u && p->oas == 42u));
}
static int agxw_kernel_uat_strict(const struct agxw_kernel_uat_mapper *mapper) {
    return mapper != NULL &&
           (mapper->geometry_id == 1u || mapper->geometry_id == 2u ||
            mapper->geometry_id == 3u);
}
static struct ntasi_agx_uat_params agxw_kernel_uat_params_for(
    const struct agxw_kernel_uat_mapper *mapper) {
    struct ntasi_agx_uat_params p = {0u, 0u};
    if (mapper == NULL)
        return p;
    if (mapper->geometry_id == 0u) {
        p.l0_bit = 39u;
        p.oas = 0u;
    } else if (mapper->geometry_id == 1u) {
        p.l0_bit = 42u;
        p.oas = 42u;
    } else if (mapper->geometry_id == 2u) {
        p.l0_bit = 39u;
        p.oas = 40u;
    } else if (mapper->geometry_id == 3u) {
        p.l0_bit = 39u;
        p.oas = 42u;
    }
    return p;
}
static int agxw_kernel_uat_physical_valid(const struct agxw_kernel_uat_mapper *mapper,
                                          uint64_t address, uint64_t size) {
    unsigned bits;
    if (mapper->geometry_id == 0u)
        bits = 48u;
    else if (mapper->geometry_id == 1u || mapper->geometry_id == 3u)
        bits = 42u;
    else if (mapper->geometry_id == 2u)
        bits = 40u;
    else
        return 0;
    uint64_t limit = UINT64_C(1) << bits;
    return address < limit && size <= limit - address;
}
static int agxw_kernel_uat_canonical(const struct agxw_kernel_uat_mapper *mapper,
                                     uint64_t address, uint64_t size) {
    uint64_t limit;
    if (mapper->geometry_id == 0u)
        return 1;
    if (mapper->geometry_id == 1u)
        limit = UINT64_C(1) << 42;
    else if (mapper->geometry_id == 2u || mapper->geometry_id == 3u)
        limit = UINT64_C(1) << 39;
    else
        return 0;
    return size != 0u && size - 1u <= UINT64_MAX - address &&
           ((address < limit && size <= limit - address) || address >= ~(limit - 1u));
}

static int agxw_kernel_uat_ops_complete(
    const struct agxw_kernel_uat_ops *ops)
{
    return ops != NULL && ops->context != NULL &&
           ops->allocate_page != NULL && ops->free_page != NULL &&
           ops->read64 != NULL && ops->write64 != NULL &&
           ops->sync_tlbi != NULL;
}

static uint32_t agxw_kernel_uat_table_lookup_slot(uint64_t physical_address)
{
    uint64_t page = physical_address / NTASI_AGX_UAT_PAGE_SIZE;

    /* Fold independent page-number bytes so tables separated by the 4-MiB
     * direct-index period do not systematically collide. The slot count is a
     * power of two and the target physical address is at most 48 bits. */
    page ^= page >> 8u;
    page ^= page >> 16u;
    return (uint32_t)page & (AGXW_KERNEL_UAT_TABLE_LOOKUP_SLOTS - 1u);
}

static int agxw_kernel_uat_table_contains(
    const struct agxw_kernel_uat_table *table, uint64_t physical_address)
{
    return table != NULL && table->in_use != 0u &&
           physical_address >= table->page.physical_address &&
           physical_address - table->page.physical_address <
               NTASI_AGX_UAT_PAGE_SIZE;
}

void agxw_kernel_uat_init(struct agxw_kernel_uat_mapper *mapper,
                          const struct agxw_kernel_uat_ops *ops)
{
    if (mapper == NULL) {
        return;
    }
    agxw_kernel_uat_zero(mapper, sizeof(*mapper));
    if (ops != NULL) {
        mapper->ops = *ops;
    }
}

static void agxw_kernel_uat_cache_table_slot(
    struct agxw_kernel_uat_mapper *mapper,
    const struct agxw_kernel_uat_table *table)
{
    uint32_t slot;
    uint32_t index;

    if (mapper == NULL || table == NULL || table->in_use == 0u) {
        return;
    }
    index = (uint32_t)(table - &mapper->tables[0]);
    if (index >= AGXW_KERNEL_UAT_MAX_TABLES) {
        return;
    }
    slot = agxw_kernel_uat_table_lookup_slot(table->page.physical_address);
    mapper->tables[slot].lookup_hint = (uint8_t)index;
    mapper->tables[slot].lookup_valid = 1u;
}

static struct agxw_kernel_uat_table *agxw_kernel_uat_find_table(
    struct agxw_kernel_uat_mapper *mapper, uint64_t physical_address)
{
    uint32_t slot;
    uint32_t index;
    uint32_t seen = 0u;

    if (mapper == NULL) {
        return NULL;
    }
    slot = agxw_kernel_uat_table_lookup_slot(physical_address);
    if (mapper->tables[slot].lookup_valid != 0u) {
        struct agxw_kernel_uat_table *hint =
            &mapper->tables[mapper->tables[slot].lookup_hint];
        if (agxw_kernel_uat_table_contains(hint, physical_address)) {
            return hint;
        }
    }
    for (index = 0;
         index < AGXW_KERNEL_UAT_MAX_TABLES && seen < mapper->table_count;
         index++) {
        struct agxw_kernel_uat_table *table = &mapper->tables[index];

        if (table->in_use == 0u)
            continue;
        seen++;
        if (agxw_kernel_uat_table_contains(table, physical_address)) {
            mapper->tables[slot].lookup_hint = (uint8_t)index;
            mapper->tables[slot].lookup_valid = 1u;
            return table;
        }
    }
    return NULL;
}

static struct agxw_kernel_uat_table *agxw_kernel_uat_free_table_slot(
    struct agxw_kernel_uat_mapper *mapper)
{
    uint32_t index;

    for (index = 0; index < AGXW_KERNEL_UAT_MAX_TABLES; index++) {
        if (mapper->tables[index].in_use == 0u) {
            return &mapper->tables[index];
        }
    }
    return NULL;
}

static struct agxw_kernel_uat_table *agxw_kernel_uat_import_table(
    struct agxw_kernel_uat_mapper *mapper, uint64_t physical_address)
{
    struct agxw_kernel_uat_table *table;
    struct agxw_kernel_uat_page page;
    uint64_t base;
    int32_t status;

    if (mapper == NULL || mapper->ops.resolve_page == NULL ||
        !agxw_kernel_uat_physical_valid(mapper, physical_address, sizeof(uint64_t))) {
        return NULL;
    }
    base = physical_address &
           ~(uint64_t)(NTASI_AGX_UAT_PAGE_SIZE - 1u);
    table = agxw_kernel_uat_free_table_slot(mapper);
    if (table == NULL) {
        return NULL;
    }
    agxw_kernel_uat_zero(&page, sizeof(page));
    status = mapper->ops.resolve_page(
        mapper->ops.context, base, &page);
    if (status != 0) {
        mapper->platform_status = status;
        return NULL;
    }
    if (!agxw_kernel_uat_page_valid(&page) ||
        !agxw_kernel_uat_physical_valid(mapper, page.physical_address,
                                        NTASI_AGX_UAT_PAGE_SIZE) ||
        page.physical_address != base ||
        agxw_kernel_uat_find_table(mapper, base) != NULL) {
        return NULL;
    }
    table->page = page;
    table->in_use = 1u;
    table->owned = 0u;
    mapper->table_count++;
    agxw_kernel_uat_cache_table_slot(mapper, table);
    return table;
}

static void agxw_kernel_uat_release_table(
    struct agxw_kernel_uat_mapper *mapper,
    struct agxw_kernel_uat_table *table)
{
    uint8_t saved_hint = table->lookup_hint;
    uint8_t saved_valid = table->lookup_valid;
    uint8_t saved_batch = table->batch_flags;

    if (table->owned != 0u) {
        mapper->ops.free_page(mapper->ops.context, &table->page);
    }
    agxw_kernel_uat_zero(table, sizeof(*table));
    table->lookup_hint = saved_hint;
    table->lookup_valid = saved_valid;
    table->batch_flags = saved_batch;
    if (mapper->table_count != 0u) {
        mapper->table_count--;
    }
}

static int agxw_kernel_uat_add_root(
    struct agxw_kernel_uat_mapper *mapper,
    const struct agxw_kernel_uat_page *page)
{
    struct agxw_kernel_uat_table *table;

    if (!agxw_kernel_uat_page_valid(page) ||
        agxw_kernel_uat_find_table(mapper, page->physical_address) != NULL) {
        return AGXW_KERNEL_UAT_ERR_ARGUMENT;
    }
    table = agxw_kernel_uat_free_table_slot(mapper);
    if (table == NULL) {
        return AGXW_KERNEL_UAT_ERR_NO_SPACE;
    }
    table->page = *page;
    table->level = 1;
    table->in_use = 1;
    mapper->table_count++;
    agxw_kernel_uat_cache_table_slot(mapper, table);
    return AGXW_KERNEL_UAT_OK;
}

int agxw_kernel_uat_configure_geometry(struct agxw_kernel_uat_mapper *mapper,
                                       const struct agxw_kernel_uat_page *ttbr0_root,
                                       const struct agxw_kernel_uat_page *ttbr1_root,
                                       uint64_t allowed_start, uint64_t allowed_limit,
                                       const struct ntasi_agx_uat_params *geometry) {
    int result;

    if (!agxw_kernel_uat_geometry_valid(geometry) || mapper == NULL ||
        ttbr0_root == NULL || ttbr1_root == NULL || allowed_start >= allowed_limit ||
        (allowed_start & (NTASI_AGX_UAT_PAGE_SIZE - 1u)) != 0u ||
        (allowed_limit & (NTASI_AGX_UAT_PAGE_SIZE - 1u)) != 0u) {
        return AGXW_KERNEL_UAT_ERR_ARGUMENT;
    }
    if (!agxw_kernel_uat_ops_complete(&mapper->ops)) {
        return AGXW_KERNEL_UAT_ERR_PLATFORM_UNAVAILABLE;
    }
    if (mapper->configured != 0u || mapper->table_count != 0u ||
        mapper->mapping_count != 0u || mapper->transaction_active != 0u ||
        mapper->recovery_required != 0u) {
        return AGXW_KERNEL_UAT_ERR_STATE;
    }
    if (!agxw_kernel_uat_page_valid(ttbr0_root) ||
        !agxw_kernel_uat_page_valid(ttbr1_root) ||
        (geometry->oas && ((ttbr0_root->physical_address >> geometry->oas) ||
                           (ttbr1_root->physical_address >> geometry->oas))))
        return AGXW_KERNEL_UAT_ERR_ARGUMENT;
    if (geometry->l0_bit == 42u)
        mapper->geometry_id = 1u;
    else if (geometry->oas == 40u)
        mapper->geometry_id = 2u;
    else if (geometry->oas == 42u)
        mapper->geometry_id = 3u;
    else
        mapper->geometry_id = 0u;
    result = agxw_kernel_uat_add_root(mapper, ttbr0_root);
    if (result != AGXW_KERNEL_UAT_OK) {
        return result;
    }
    result = agxw_kernel_uat_add_root(mapper, ttbr1_root);
    if (result != AGXW_KERNEL_UAT_OK) {
        agxw_kernel_uat_zero(&mapper->tables[0],
                             sizeof(mapper->tables[0]));
        mapper->table_count = 0;
        return result;
    }
    mapper->ttbr[NTASI_AGX_UAT_TTBR0] = ntasi_agx_uat_ttbr_encode(
        ttbr0_root->physical_address, 0);
    mapper->ttbr[NTASI_AGX_UAT_TTBR1] = ntasi_agx_uat_ttbr_encode(
        ttbr1_root->physical_address, 0);
    mapper->allowed_start = allowed_start;
    mapper->allowed_limit = allowed_limit;
    mapper->configured = 1;
    return AGXW_KERNEL_UAT_OK;
}

static int agxw_kernel_uat_resolve_cpu_span_indexed(
    const struct agxw_kernel_uat_mapper *mapper, uint64_t physical_address,
    size_t size, uint64_t *cpu_cookie, uint16_t *table_index)
{
    const struct agxw_kernel_uat_table *table = NULL;
    uint32_t index;
    uint32_t seen = 0u;
    uint64_t offset;

    if (cpu_cookie != NULL)
        *cpu_cookie = 0u;
    if (table_index != NULL)
        *table_index = UINT16_MAX;
    if (mapper == NULL || cpu_cookie == NULL || size == 0u ||
        (uint64_t)size > UINT64_MAX - physical_address)
        return AGXW_KERNEL_UAT_ERR_ARGUMENT;
    {
        uint32_t slot = agxw_kernel_uat_table_lookup_slot(physical_address);
        if (mapper->tables[slot].lookup_valid != 0u) {
            uint32_t hint_idx = mapper->tables[slot].lookup_hint;
            if (agxw_kernel_uat_table_contains(
                    &mapper->tables[hint_idx], physical_address)) {
                table = &mapper->tables[hint_idx];
                index = hint_idx;
            }
        }
    }
    if (table == NULL) {
        for (index = 0u;
             index < AGXW_KERNEL_UAT_MAX_TABLES && seen < mapper->table_count;
             index++) {
            if (mapper->tables[index].in_use == 0u)
                continue;
            seen++;
            if (agxw_kernel_uat_table_contains(
                    &mapper->tables[index], physical_address)) {
                table = &mapper->tables[index];
                break;
            }
        }
    }
    if (table == NULL || table->page.cpu_cookie == 0u)
        return AGXW_KERNEL_UAT_ERR_NOT_FOUND;
    offset = physical_address - table->page.physical_address;
    if ((uint64_t)size > NTASI_AGX_UAT_PAGE_SIZE - offset)
        return AGXW_KERNEL_UAT_ERR_NOT_FOUND;
    *cpu_cookie = table->page.cpu_cookie + offset;
    if (table_index != NULL)
        *table_index = (uint16_t)index;
    return AGXW_KERNEL_UAT_OK;
}

int agxw_kernel_uat_resolve_cpu_span(
    const struct agxw_kernel_uat_mapper *mapper, uint64_t physical_address,
    size_t size, uint64_t *cpu_cookie)
{
    return agxw_kernel_uat_resolve_cpu_span_indexed(
        mapper, physical_address, size, cpu_cookie, NULL);
}

int agxw_kernel_uat_resolve_cpu_span_cached(
    const struct agxw_kernel_uat_mapper *mapper,
    struct agxw_kernel_uat_table_lookup *lookup,
    uint64_t physical_address, size_t size, uint64_t *cpu_cookie)
{
    const struct agxw_kernel_uat_table *table;
    uint32_t slot;
    uint16_t encoded;
    uint16_t index;
    int result;

    if (cpu_cookie != NULL)
        *cpu_cookie = 0u;
    if (mapper == NULL || lookup == NULL || cpu_cookie == NULL || size == 0u ||
        (uint64_t)size > UINT64_MAX - physical_address)
        return AGXW_KERNEL_UAT_ERR_ARGUMENT;

    slot = agxw_kernel_uat_table_lookup_slot(physical_address);
    encoded = lookup->entries[slot];
    if (encoded != 0u && encoded <= AGXW_KERNEL_UAT_MAX_TABLES) {
        uint64_t offset;

        table = &mapper->tables[(uint32_t)encoded - 1u];
        if (agxw_kernel_uat_table_contains(table, physical_address) &&
            table->page.cpu_cookie != 0u) {
            offset = physical_address - table->page.physical_address;
            if ((uint64_t)size <= NTASI_AGX_UAT_PAGE_SIZE - offset) {
                *cpu_cookie = table->page.cpu_cookie + offset;
                return AGXW_KERNEL_UAT_OK;
            }
        }
        lookup->entries[slot] = 0u;
    }

    result = agxw_kernel_uat_resolve_cpu_span_indexed(
        mapper, physical_address, size, cpu_cookie, &index);
    if (result == AGXW_KERNEL_UAT_OK)
        lookup->entries[slot] = (uint16_t)(index + 1u);
    return result;
}

static int agxw_kernel_uat_mark_reachable_tables(
    struct agxw_kernel_uat_mapper *mapper,
    uint8_t reachable[AGXW_KERNEL_UAT_MAX_TABLES])
{
    uint32_t index;
    unsigned select;
    uint8_t depth;

    agxw_kernel_uat_zero(
        reachable, sizeof(uint8_t) * AGXW_KERNEL_UAT_MAX_TABLES);
    for (select = 0u; select < 2u; select++) {
        uint64_t root_physical;
        uint16_t asid;
        int found = 0;

        if (ntasi_agx_uat_ttbr_decode(
                mapper->ttbr[select], &root_physical, &asid) !=
            NTASI_AGX_UAT_OK) {
            return AGXW_KERNEL_UAT_ERR_STATE;
        }
        for (index = 0u; index < AGXW_KERNEL_UAT_MAX_TABLES; index++) {
            if (mapper->tables[index].in_use != 0u &&
                mapper->tables[index].page.physical_address ==
                    root_physical) {
                reachable[index] = 1u;
                found = 1;
                break;
            }
        }
        if (found == 0) {
            return AGXW_KERNEL_UAT_ERR_STATE;
        }
    }

    for (depth = 1u; depth < 3u; depth++) {
        for (index = 0u; index < AGXW_KERNEL_UAT_MAX_TABLES; index++) {
            struct agxw_kernel_uat_table *table = &mapper->tables[index];
            uint32_t entry;

            if (table->in_use == 0u || reachable[index] != depth) {
                continue;
            }
            for (entry = 0u;
                 entry < NTASI_AGX_UAT_PAGE_SIZE / sizeof(uint64_t);
                 entry++) {
                uint64_t descriptor;
                uint64_t child_physical;
                int32_t status = mapper->ops.read64(
                    mapper->ops.context, &table->page,
                    entry * (uint32_t)sizeof(uint64_t), &descriptor);
                uint32_t child_index;

                if (status != 0) {
                    mapper->platform_status = status;
                    return AGXW_KERNEL_UAT_ERR_PLATFORM;
                }
                if ((descriptor & (NTASI_AGX_UAT_PTE_VALID |
                                   NTASI_AGX_UAT_PTE_TYPE)) !=
                    (NTASI_AGX_UAT_PTE_VALID |
                     NTASI_AGX_UAT_PTE_TYPE)) {
                    continue;
                }
                child_physical =
                    descriptor & NTASI_AGX_UAT_OFFSET_MASK;
                for (child_index = 0u;
                     child_index < AGXW_KERNEL_UAT_MAX_TABLES;
                     child_index++) {
                    if (mapper->tables[child_index].in_use != 0u &&
                        mapper->tables[child_index].page.physical_address ==
                            child_physical) {
                        if (reachable[child_index] == 0u) {
                            reachable[child_index] =
                                (uint8_t)(depth + 1u);
                        }
                        break;
                    }
                }
            }
        }
    }
    return AGXW_KERNEL_UAT_OK;
}

static int agxw_kernel_uat_reclaim_orphaned_owned_tables(
    struct agxw_kernel_uat_mapper *mapper)
{
    uint8_t reachable[AGXW_KERNEL_UAT_MAX_TABLES];
    uint32_t index;
    uint8_t level;
    int result;
    int orphaned = 0;

    result = agxw_kernel_uat_mark_reachable_tables(mapper, reachable);
    if (result != AGXW_KERNEL_UAT_OK) {
        return result;
    }
    for (index = 0u; index < AGXW_KERNEL_UAT_MAX_TABLES; index++) {
        if (mapper->tables[index].in_use != 0u &&
            mapper->tables[index].owned != 0u &&
            reachable[index] == 0u) {
            orphaned = 1;
            break;
        }
    }
    if (orphaned == 0) {
        return AGXW_KERNEL_UAT_OK;
    }

    /* VidMm may replace a parent descriptor after this mapper installed its
     * KMD-only descendant. Once every tracked leaf mapping is gone, such a
     * descendant is unreachable from both live roots but can still contain
     * stale descriptors. One ASID TLBI makes prior walk-cache state harmless;
     * reclaim children before parents without touching any borrowed page. */
    mapper->tables[0].batch_flags &=
        (uint8_t)~AGXW_KERNEL_UAT_BATCH_TLBI_PENDING;
    mapper->ops.sync_tlbi(mapper->ops.context);
    for (level = 3u; level >= 2u; level--) {
        for (index = 0u; index < AGXW_KERNEL_UAT_MAX_TABLES; index++) {
            struct agxw_kernel_uat_table *table = &mapper->tables[index];

            if (table->in_use != 0u && table->owned != 0u &&
                table->level == level && reachable[index] == 0u) {
                agxw_kernel_uat_release_table(mapper, table);
            }
        }
    }
    return AGXW_KERNEL_UAT_OK;
}

int agxw_kernel_uat_unconfigure(struct agxw_kernel_uat_mapper *mapper)
{
    uint32_t index;
    int result;

    if (mapper == NULL) {
        return AGXW_KERNEL_UAT_ERR_ARGUMENT;
    }
    if (mapper->configured == 0u) {
        return AGXW_KERNEL_UAT_OK;
    }
    if (mapper->mapping_count != 0u || mapper->transaction_active != 0u ||
        mapper->recovery_required != 0u || mapper->table_count < 2u ||
        (mapper->tables[0].batch_flags & AGXW_KERNEL_UAT_BATCH_ACTIVE) != 0u) {
        return mapper->recovery_required != 0u
                   ? AGXW_KERNEL_UAT_ERR_RECOVERY_REQUIRED
                   : AGXW_KERNEL_UAT_ERR_STATE;
    }
    result = agxw_kernel_uat_reclaim_orphaned_owned_tables(mapper);
    if (result != AGXW_KERNEL_UAT_OK) {
        return result;
    }
    for (index = 0; index < AGXW_KERNEL_UAT_MAX_TABLES; index++) {
        if (mapper->tables[index].in_use != 0u &&
            mapper->tables[index].owned != 0u) {
            return AGXW_KERNEL_UAT_ERR_STATE;
        }
    }
    agxw_kernel_uat_zero(mapper->tables, sizeof(mapper->tables));
    agxw_kernel_uat_zero(mapper->ttbr, sizeof(mapper->ttbr));
    mapper->allowed_start = 0;
    mapper->allowed_limit = 0;
    mapper->table_count = 0;
    mapper->configured = 0;
    mapper->platform_status = 0;
    return AGXW_KERNEL_UAT_OK;
}

static int agxw_kernel_uat_read64(void *context, uint64_t physical_address,
                                   uint64_t *out_value)
{
    struct agxw_kernel_uat_mapper *mapper =
        (struct agxw_kernel_uat_mapper *)context;
    struct agxw_kernel_uat_table *table;
    uint64_t offset;
    int32_t status;

    if (mapper == NULL || out_value == NULL ||
        (agxw_kernel_uat_strict(mapper) && mapper->recovery_required) ||
        (physical_address & 7u) != 0u ||
        !agxw_kernel_uat_physical_valid(mapper, physical_address, sizeof(uint64_t))) {
        return -1;
    }
    table = agxw_kernel_uat_find_table(mapper, physical_address);
    if (table == NULL) {
        table = agxw_kernel_uat_import_table(mapper, physical_address);
    }
    if (table == NULL) {
        return -1;
    }
    offset = physical_address - table->page.physical_address;
    if (offset > UINT32_MAX ||
        offset > NTASI_AGX_UAT_PAGE_SIZE - sizeof(uint64_t)) {
        return -1;
    }
    status = mapper->ops.read64(mapper->ops.context, &table->page,
                                (uint32_t)offset, out_value);
    if (status != 0) {
        mapper->platform_status = status;
        return -1;
    }
    return 0;
}

static int agxw_kernel_uat_write64(void *context, uint64_t physical_address,
                                    uint64_t value)
{
    struct agxw_kernel_uat_mapper *mapper =
        (struct agxw_kernel_uat_mapper *)context;
    struct agxw_kernel_uat_table *table;
    uint64_t offset;
    int32_t status;

    if (mapper == NULL || (agxw_kernel_uat_strict(mapper) && mapper->recovery_required) ||
        (physical_address & 7u) != 0u ||
        !agxw_kernel_uat_physical_valid(mapper, physical_address, sizeof(uint64_t))) {
        return -1;
    }
    table = agxw_kernel_uat_find_table(mapper, physical_address);
    if (table == NULL) {
        table = agxw_kernel_uat_import_table(mapper, physical_address);
    }
    if (table == NULL) {
        return -1;
    }
    offset = physical_address - table->page.physical_address;
    if (offset > UINT32_MAX ||
        offset > NTASI_AGX_UAT_PAGE_SIZE - sizeof(uint64_t)) {
        return -1;
    }
    status = mapper->ops.write64(mapper->ops.context, &table->page,
                                 (uint32_t)offset, value);
    if (status != 0) {
        mapper->platform_status = status;
        return -1;
    }
    return 0;
}

/* Preserve evidence of an allocator contract violation. The ambiguous page
 * is deliberately not releasable; recovery blocks every further transaction. */
static void agxw_kernel_uat_quarantine_page(struct agxw_kernel_uat_mapper *mapper,
                                            struct agxw_kernel_uat_table *table,
                                            const struct agxw_kernel_uat_page *page,
                                            unsigned level) {
    table->page = *page;
    table->level = (uint8_t)level;
    table->in_use = 1;
    table->owned = 0;
    mapper->table_count++;
    mapper->recovery_required = 1;
}

static int agxw_kernel_uat_alloc_page(void *context, unsigned level,
                                      uint64_t *out_physical_address)
{
    struct agxw_kernel_uat_mapper *mapper =
        (struct agxw_kernel_uat_mapper *)context;
    struct agxw_kernel_uat_table *table;
    struct agxw_kernel_uat_page page;
    int32_t status;

    if (mapper == NULL || out_physical_address == NULL || level < 2u ||
        level > 3u) {
        return -1;
    }
    table = agxw_kernel_uat_free_table_slot(mapper);
    if (table == NULL) {
        return -1;
    }
    agxw_kernel_uat_zero(&page, sizeof(page));
    status = mapper->ops.allocate_page(mapper->ops.context, level, &page);
    if (status != 0) {
        mapper->platform_status = status;
        if (agxw_kernel_uat_strict(mapper) &&
            (page.physical_address || page.cpu_cookie || page.platform_cookie))
            agxw_kernel_uat_quarantine_page(mapper, table, &page, level);
        return -1;
    }
    if (!agxw_kernel_uat_page_valid(&page) ||
        !agxw_kernel_uat_physical_valid(mapper, page.physical_address,
                                        NTASI_AGX_UAT_PAGE_SIZE) ||
        agxw_kernel_uat_find_table(mapper, page.physical_address) != NULL) {
        if (agxw_kernel_uat_strict(mapper))
            agxw_kernel_uat_quarantine_page(mapper, table, &page, level);
        else
            mapper->ops.free_page(mapper->ops.context, &page);
        return -1;
    }
    table->page = page;
    table->level = (uint8_t)level;
    table->in_use = 1;
    table->owned = 1;
    mapper->table_count++;
    agxw_kernel_uat_cache_table_slot(mapper, table);
    *out_physical_address = page.physical_address;
    return 0;
}

static void agxw_kernel_uat_free_page(void *context,
                                      uint64_t physical_address)
{
    struct agxw_kernel_uat_mapper *mapper =
        (struct agxw_kernel_uat_mapper *)context;
    struct agxw_kernel_uat_table *table;

    if (mapper == NULL) {
        return;
    }
    table = agxw_kernel_uat_find_table(mapper, physical_address);
    if (table == NULL || table->page.physical_address != physical_address ||
        table->owned == 0u || table->level < 2u) {
        return;
    }
    if (mapper->transaction_active != 0u) {
        table->transaction_deferred_free = 1;
        return;
    }
    agxw_kernel_uat_release_table(mapper, table);
}

static bool agxw_kernel_uat_owns_page(void *context,
                                      uint64_t physical_address)
{
    struct agxw_kernel_uat_mapper *mapper =
        (struct agxw_kernel_uat_mapper *)context;
    struct agxw_kernel_uat_table *table;

    if (mapper == NULL) {
        return false;
    }
    table = agxw_kernel_uat_find_table(mapper, physical_address);
    return table != NULL &&
           table->page.physical_address == physical_address &&
           table->owned != 0u;
}

static const struct ntasi_agx_uat_pt_ops agxw_kernel_uat_pt_ops = {
    .read64 = agxw_kernel_uat_read64,
    .write64 = agxw_kernel_uat_write64,
    .alloc_page = agxw_kernel_uat_alloc_page,
    .free_page = agxw_kernel_uat_free_page,
    .owns_page = agxw_kernel_uat_owns_page,
};

static void agxw_kernel_uat_transaction_begin(
    struct agxw_kernel_uat_mapper *mapper)
{
    uint32_t index;

    mapper->transaction_active = 1;
    mapper->platform_status = 0;
    for (index = 0; index < AGXW_KERNEL_UAT_MAX_TABLES; index++) {
        struct agxw_kernel_uat_table *table = &mapper->tables[index];

        if (table->in_use != 0u) {
            table->transaction_existing = 1;
            table->transaction_deferred_free = 0;
        }
    }
}

static void agxw_kernel_uat_transaction_commit(
    struct agxw_kernel_uat_mapper *mapper)
{
    uint32_t index;
    int has_deferred_free = 0;

    for (index = 0; index < AGXW_KERNEL_UAT_MAX_TABLES; index++) {
        if (mapper->tables[index].in_use != 0u &&
            mapper->tables[index].transaction_deferred_free != 0u) {
            has_deferred_free = 1;
            break;
        }
    }
    if ((mapper->tables[0].batch_flags & AGXW_KERNEL_UAT_BATCH_ACTIVE) != 0u &&
        has_deferred_free == 0) {
        mapper->tables[0].batch_flags |= AGXW_KERNEL_UAT_BATCH_TLBI_PENDING;
    } else {
        mapper->tables[0].batch_flags &=
            (uint8_t)~AGXW_KERNEL_UAT_BATCH_TLBI_PENDING;
        mapper->ops.sync_tlbi(mapper->ops.context);
    }
    for (index = 0; index < AGXW_KERNEL_UAT_MAX_TABLES; index++) {
        struct agxw_kernel_uat_table *table = &mapper->tables[index];

        if (table->in_use == 0u) {
            continue;
        }
        if (table->transaction_deferred_free != 0u) {
            agxw_kernel_uat_release_table(mapper, table);
        } else {
            table->transaction_existing = 0;
        }
    }
    mapper->transaction_active = 0;
}

static int agxw_kernel_uat_transaction_rollback(
    struct agxw_kernel_uat_mapper *mapper,
    struct ntasi_agx_uat_path_snapshot *journal, size_t journal_used)
{
    uint32_t index;
    int restore_failed = 0;

    if (agxw_kernel_uat_strict(mapper) && mapper->recovery_required) {
        if ((mapper->tables[0].batch_flags &
             AGXW_KERNEL_UAT_BATCH_TLBI_PENDING) != 0u) {
            mapper->tables[0].batch_flags &=
                (uint8_t)~AGXW_KERNEL_UAT_BATCH_TLBI_PENDING;
            mapper->ops.sync_tlbi(mapper->ops.context);
        }
        mapper->transaction_active = 0;
        return AGXW_KERNEL_UAT_ERR_ROLLBACK;
    }
    while (journal_used != 0u) {
        journal_used--;
        if (ntasi_agx_uat_restore_path(
                &agxw_kernel_uat_pt_ops, mapper,
                &journal[journal_used]) != NTASI_AGX_UAT_OK) {
            restore_failed = 1;
        }
    }
    mapper->tables[0].batch_flags &=
        (uint8_t)~AGXW_KERNEL_UAT_BATCH_TLBI_PENDING;
    mapper->ops.sync_tlbi(mapper->ops.context);
    if (restore_failed != 0) {
        mapper->transaction_active = 0;
        mapper->recovery_required = 1;
        return AGXW_KERNEL_UAT_ERR_ROLLBACK;
    }

    for (index = 0; index < AGXW_KERNEL_UAT_MAX_TABLES; index++) {
        struct agxw_kernel_uat_table *table = &mapper->tables[index];

        if (table->in_use == 0u) {
            continue;
        }
        if (table->transaction_existing == 0u) {
            agxw_kernel_uat_release_table(mapper, table);
        } else {
            table->transaction_existing = 0;
            table->transaction_deferred_free = 0;
        }
    }
    mapper->transaction_active = 0;
    return AGXW_KERNEL_UAT_OK;
}

#define AGXW_KERNEL_UAT_MAPPING_VPN_MASK    ((UINT64_C(1) << 35) - UINT64_C(1))
#define AGXW_KERNEL_UAT_MAPPING_SIGN_BIT    (UINT64_C(1) << 34)
#define AGXW_KERNEL_UAT_MAPPING_PAGES_SHIFT 35u
#define AGXW_KERNEL_UAT_MAPPING_PAGES_MASK  ((UINT64_C(1) << 28) - UINT64_C(1))
#define AGXW_KERNEL_UAT_MAPPING_IN_USE      (UINT64_C(1) << 63)

_Static_assert(sizeof(struct agxw_kernel_uat_mapping) *
                   AGXW_KERNEL_UAT_MAX_MAPPINGS == 4096u,
               "agxw_kernel_uat_mapper mapping table must stay 4096 bytes");

static int agxw_kernel_uat_mapping_in_use(
    const struct agxw_kernel_uat_mapping *mapping)
{
    return (mapping->packed & AGXW_KERNEL_UAT_MAPPING_IN_USE) != 0u;
}

static uint64_t agxw_kernel_uat_mapping_va(
    const struct agxw_kernel_uat_mapping *mapping)
{
    uint64_t vpn = mapping->packed & AGXW_KERNEL_UAT_MAPPING_VPN_MASK;

    if ((vpn & AGXW_KERNEL_UAT_MAPPING_SIGN_BIT) != 0u) {
        vpn |= ~AGXW_KERNEL_UAT_MAPPING_VPN_MASK;
    }
    return vpn << 14;
}

static uint32_t agxw_kernel_uat_mapping_pages(
    const struct agxw_kernel_uat_mapping *mapping)
{
    return (uint32_t)((mapping->packed >> AGXW_KERNEL_UAT_MAPPING_PAGES_SHIFT) &
                      AGXW_KERNEL_UAT_MAPPING_PAGES_MASK);
}

static void agxw_kernel_uat_mapping_set(
    struct agxw_kernel_uat_mapping *mapping, uint64_t device_address,
    uint32_t page_count)
{
    uint64_t vpn = (device_address >> 14) & AGXW_KERNEL_UAT_MAPPING_VPN_MASK;

    mapping->packed = AGXW_KERNEL_UAT_MAPPING_IN_USE |
                      ((uint64_t)(page_count &
                                  AGXW_KERNEL_UAT_MAPPING_PAGES_MASK) <<
                       AGXW_KERNEL_UAT_MAPPING_PAGES_SHIFT) |
                      vpn;
}

static int agxw_kernel_uat_range_valid(
    const struct agxw_kernel_uat_mapper *mapper, uint64_t device_address,
    uint32_t page_count)
{
    uint64_t length =
        (uint64_t)page_count * NTASI_AGX_UAT_PAGE_SIZE;
    uint64_t high16 = device_address >> 48;

    return page_count != 0u &&
           page_count <= AGXW_KERNEL_UAT_MAPPING_PAGES_MASK &&
           (high16 == 0u || high16 == UINT64_C(0xffff)) &&
           agxw_kernel_uat_canonical(mapper, device_address, length) &&
           (device_address & (NTASI_AGX_UAT_PAGE_SIZE - 1u)) == 0u &&
           device_address >= mapper->allowed_start &&
           device_address < mapper->allowed_limit &&
           length <= mapper->allowed_limit - device_address;
}

static int agxw_kernel_uat_ranges_overlap(
    uint64_t first, uint32_t first_pages,
    uint64_t second, uint32_t second_pages)
{
    uint64_t first_end = first +
        (uint64_t)first_pages * NTASI_AGX_UAT_PAGE_SIZE;
    uint64_t second_end = second +
        (uint64_t)second_pages * NTASI_AGX_UAT_PAGE_SIZE;

    return first < second_end && second < first_end;
}

static struct agxw_kernel_uat_mapping *agxw_kernel_uat_mapping_for_unmap(
    struct agxw_kernel_uat_mapper *mapper, uint64_t device_address,
    uint32_t page_count)
{
    uint32_t index;

    for (index = 0; index < AGXW_KERNEL_UAT_MAX_MAPPINGS; index++) {
        struct agxw_kernel_uat_mapping *mapping = &mapper->mappings[index];

        if (agxw_kernel_uat_mapping_in_use(mapping) &&
            agxw_kernel_uat_mapping_va(mapping) == device_address &&
            agxw_kernel_uat_mapping_pages(mapping) == page_count) {
            return mapping;
        }
    }
    return NULL;
}

static struct agxw_kernel_uat_mapping *agxw_kernel_uat_mapping_for_map(
    struct agxw_kernel_uat_mapper *mapper, uint64_t device_address,
    uint32_t page_count, int *out_conflict)
{
    struct agxw_kernel_uat_mapping *free_mapping = NULL;
    uint32_t index;

    *out_conflict = 0;
    for (index = 0; index < AGXW_KERNEL_UAT_MAX_MAPPINGS; index++) {
        struct agxw_kernel_uat_mapping *mapping = &mapper->mappings[index];

        if (!agxw_kernel_uat_mapping_in_use(mapping)) {
            if (free_mapping == NULL) {
                free_mapping = mapping;
            }
        } else if (agxw_kernel_uat_ranges_overlap(
                       agxw_kernel_uat_mapping_va(mapping),
                       agxw_kernel_uat_mapping_pages(mapping),
                       device_address, page_count)) {
            *out_conflict = 1;
            return NULL;
        }
    }
    return free_mapping;
}

static int agxw_kernel_uat_mutate(
    struct agxw_kernel_uat_mapper *mapper, uint64_t device_address,
    const uint64_t *physical_pages, uint32_t page_count,
    const struct ntasi_agx_uat_prot *protection,
    struct ntasi_agx_uat_path_snapshot *journal, size_t journal_count,
    int map)
{
    struct agxw_kernel_uat_mapping *mapping;
    size_t journal_used = 0;
    uint32_t index;
    int core_status = NTASI_AGX_UAT_OK;
    int mapping_conflict = 0;
    struct ntasi_agx_uat_params geometry = agxw_kernel_uat_params_for(mapper);

    if (mapper == NULL || journal == NULL ||
        journal_count < (size_t)page_count ||
        (map != 0 && (physical_pages == NULL || protection == NULL))) {
        return AGXW_KERNEL_UAT_ERR_ARGUMENT;
    }
    if (mapper->configured == 0u || !agxw_kernel_uat_geometry_valid(&geometry)) {
        return AGXW_KERNEL_UAT_ERR_NOT_CONFIGURED;
    }
    if (!agxw_kernel_uat_range_valid(
            mapper, device_address, page_count)) {
        return AGXW_KERNEL_UAT_ERR_ARGUMENT;
    }
    if (mapper->transaction_active != 0u ||
        mapper->recovery_required != 0u) {
        return mapper->recovery_required != 0u
                   ? AGXW_KERNEL_UAT_ERR_RECOVERY_REQUIRED
                   : AGXW_KERNEL_UAT_ERR_STATE;
    }
    if (map != 0) {
        for (index = 0; index < page_count; index++) {
            if ((physical_pages[index] & (NTASI_AGX_UAT_PAGE_SIZE - 1u)) != 0u ||
                !agxw_kernel_uat_physical_valid(mapper, physical_pages[index],
                                                NTASI_AGX_UAT_PAGE_SIZE)) {
                return AGXW_KERNEL_UAT_ERR_ARGUMENT;
            }
        }
        mapping = agxw_kernel_uat_mapping_for_map(
            mapper, device_address, page_count, &mapping_conflict);
        if (mapping == NULL) {
            return mapping_conflict != 0
                       ? AGXW_KERNEL_UAT_ERR_CONFLICT
                       : AGXW_KERNEL_UAT_ERR_NO_SPACE;
        }
    } else {
        mapping = agxw_kernel_uat_mapping_for_unmap(
            mapper, device_address, page_count);
        if (mapping == NULL) {
            return AGXW_KERNEL_UAT_ERR_NOT_FOUND;
        }
    }

    agxw_kernel_uat_transaction_begin(mapper);
    for (index = 0; index < page_count; index++) {
        uint64_t virtual_address = device_address +
            (uint64_t)index * NTASI_AGX_UAT_PAGE_SIZE;

        core_status = ntasi_agx_uat_snapshot_path(&geometry, &agxw_kernel_uat_pt_ops,
                                                  mapper, mapper->ttbr, virtual_address,
                                                  &journal[journal_used]);
        journal_used++;
        if (core_status != NTASI_AGX_UAT_OK) {
            break;
        }
        if (map != 0) {
            core_status = ntasi_agx_uat_map_page(&geometry, &agxw_kernel_uat_pt_ops,
                                                 mapper, mapper->ttbr, virtual_address,
                                                 physical_pages[index], protection);
        } else {
            core_status =
                ntasi_agx_uat_unmap_page(&geometry, &agxw_kernel_uat_pt_ops, mapper,
                                         mapper->ttbr, virtual_address);
        }
        if (core_status != NTASI_AGX_UAT_OK) {
            break;
        }
    }

    if (core_status != NTASI_AGX_UAT_OK) {
        int rollback_status = agxw_kernel_uat_transaction_rollback(
            mapper, journal, journal_used);

        if (rollback_status != AGXW_KERNEL_UAT_OK) {
            return rollback_status;
        }
        return mapper->platform_status != 0
                   ? AGXW_KERNEL_UAT_ERR_PLATFORM
                   : AGXW_KERNEL_UAT_ERR_CORE;
    }

    agxw_kernel_uat_transaction_commit(mapper);
    if (map != 0) {
        agxw_kernel_uat_mapping_set(mapping, device_address, page_count);
        mapper->mapping_count++;
    } else {
        agxw_kernel_uat_zero(mapping, sizeof(*mapping));
        mapper->mapping_count--;
    }
    return AGXW_KERNEL_UAT_OK;
}

int agxw_kernel_uat_map_pages(
    struct agxw_kernel_uat_mapper *mapper, uint64_t device_address,
    const uint64_t *physical_pages, uint32_t page_count,
    const struct ntasi_agx_uat_prot *protection,
    struct ntasi_agx_uat_path_snapshot *journal, size_t journal_count)
{
    return agxw_kernel_uat_mutate(
        mapper, device_address, physical_pages, page_count, protection,
        journal, journal_count, 1);
}

int agxw_kernel_uat_reconcile_pages(
    struct agxw_kernel_uat_mapper *mapper, uint64_t device_address,
    const uint64_t *physical_pages, uint32_t page_count,
    const struct ntasi_agx_uat_prot *protection,
    struct ntasi_agx_uat_path_snapshot *journal, size_t journal_count)
{
    struct agxw_kernel_uat_mapping *mapping;
    size_t journal_used = 0;
    uint32_t index;
    int core_status = NTASI_AGX_UAT_OK;
    int result;
    struct ntasi_agx_uat_params geometry = agxw_kernel_uat_params_for(mapper);

    if (!agxw_kernel_uat_geometry_valid(&geometry) || mapper == NULL ||
        physical_pages == NULL || protection == NULL || journal == NULL ||
        journal_count < (size_t)page_count || mapper->configured == 0u ||
        !agxw_kernel_uat_range_valid(mapper, device_address, page_count) ||
        mapper->transaction_active != 0u || mapper->recovery_required != 0u) {
        return mapper != NULL && mapper->recovery_required != 0u
                   ? AGXW_KERNEL_UAT_ERR_RECOVERY_REQUIRED
                   : AGXW_KERNEL_UAT_ERR_ARGUMENT;
    }
    mapping = agxw_kernel_uat_mapping_for_unmap(
        mapper, device_address, page_count);
    if (mapping == NULL)
        return AGXW_KERNEL_UAT_ERR_NOT_FOUND;
    for (index = 0u; index < page_count; index++) {
        if (physical_pages[index] == 0u ||
            (physical_pages[index] & (NTASI_AGX_UAT_PAGE_SIZE - 1u)) != 0u ||
            !agxw_kernel_uat_physical_valid(mapper, physical_pages[index],
                                            NTASI_AGX_UAT_PAGE_SIZE))
            return AGXW_KERNEL_UAT_ERR_ARGUMENT;
    }

    /* A VidMm parent replacement makes the old mapper-owned descendants
     * unreachable without changing the ownership record above. Reclaim those
     * unreachable pages first, then rebuild the exact declared leaves through
     * the current borrowed hierarchy. */
    result = agxw_kernel_uat_reclaim_orphaned_owned_tables(mapper);
    if (result != AGXW_KERNEL_UAT_OK)
        return result;

    agxw_kernel_uat_transaction_begin(mapper);
    for (index = 0u; index < page_count; index++) {
        uint64_t virtual_address = device_address +
            (uint64_t)index * NTASI_AGX_UAT_PAGE_SIZE;

        core_status = ntasi_agx_uat_snapshot_path(&geometry, &agxw_kernel_uat_pt_ops,
                                                  mapper, mapper->ttbr, virtual_address,
                                                  &journal[journal_used]);
        journal_used++;
        if (core_status != NTASI_AGX_UAT_OK)
            break;
        core_status = ntasi_agx_uat_map_page(&geometry, &agxw_kernel_uat_pt_ops, mapper,
                                             mapper->ttbr, virtual_address,
                                             physical_pages[index], protection);
        if (core_status != NTASI_AGX_UAT_OK)
            break;
    }
    if (core_status != NTASI_AGX_UAT_OK) {
        int rollback_status = agxw_kernel_uat_transaction_rollback(
            mapper, journal, journal_used);

        if (rollback_status != AGXW_KERNEL_UAT_OK)
            return rollback_status;
        if (core_status == NTASI_AGX_UAT_ERR_MAPPED)
            return AGXW_KERNEL_UAT_ERR_CONFLICT;
        return mapper->platform_status != 0
                   ? AGXW_KERNEL_UAT_ERR_PLATFORM
                   : AGXW_KERNEL_UAT_ERR_CORE;
    }
    agxw_kernel_uat_transaction_commit(mapper);
    return AGXW_KERNEL_UAT_OK;
}

int agxw_kernel_uat_adopt_mapping(
    struct agxw_kernel_uat_mapper *mapper, uint64_t device_address,
    uint32_t page_count)
{
    struct agxw_kernel_uat_mapping *mapping;
    int mapping_conflict = 0;
    struct ntasi_agx_uat_params geometry = agxw_kernel_uat_params_for(mapper);

    if (mapper == NULL) {
        return AGXW_KERNEL_UAT_ERR_ARGUMENT;
    }
    if (mapper->configured == 0u || !agxw_kernel_uat_geometry_valid(&geometry)) {
        return AGXW_KERNEL_UAT_ERR_NOT_CONFIGURED;
    }
    if (!agxw_kernel_uat_range_valid(mapper, device_address, page_count)) {
        return AGXW_KERNEL_UAT_ERR_ARGUMENT;
    }
    if (mapper->transaction_active != 0u || mapper->recovery_required != 0u) {
        return mapper->recovery_required != 0u
                   ? AGXW_KERNEL_UAT_ERR_RECOVERY_REQUIRED
                   : AGXW_KERNEL_UAT_ERR_STATE;
    }
    if (agxw_kernel_uat_mapping_for_unmap(mapper, device_address, page_count) != NULL) {
        return AGXW_KERNEL_UAT_OK;
    }
    mapping = agxw_kernel_uat_mapping_for_map(mapper, device_address, page_count,
                                              &mapping_conflict);
    if (mapping == NULL) {
        return mapping_conflict != 0 ? AGXW_KERNEL_UAT_ERR_CONFLICT
                                     : AGXW_KERNEL_UAT_ERR_NO_SPACE;
    }
    agxw_kernel_uat_mapping_set(mapping, device_address, page_count);
    mapper->mapping_count++;
    return AGXW_KERNEL_UAT_OK;
}

int agxw_kernel_uat_unmap_pages(
    struct agxw_kernel_uat_mapper *mapper, uint64_t device_address,
    uint32_t page_count, struct ntasi_agx_uat_path_snapshot *journal,
    size_t journal_count)
{
    return agxw_kernel_uat_mutate(
        mapper, device_address, NULL, page_count, NULL, journal,
        journal_count, 0);
}

void agxw_kernel_uat_batch_begin(struct agxw_kernel_uat_mapper *mapper)
{
    if (mapper == NULL || mapper->configured == 0u) {
        return;
    }
    mapper->tables[0].batch_flags |= AGXW_KERNEL_UAT_BATCH_ACTIVE;
}

void agxw_kernel_uat_batch_end(struct agxw_kernel_uat_mapper *mapper)
{
    uint8_t flags;

    if (mapper == NULL) {
        return;
    }
    flags = mapper->tables[0].batch_flags;
    mapper->tables[0].batch_flags = 0u;
    if ((flags & AGXW_KERNEL_UAT_BATCH_TLBI_PENDING) != 0u &&
        mapper->ops.sync_tlbi != NULL) {
        mapper->ops.sync_tlbi(mapper->ops.context);
    }
}

/* Link the L2/L3 tables that cover one lower device page without publishing a
 * leaf. G17 common26 firmware samples the top-level entries of the kernel lower
 * root only when its CPUs start, so these tables must exist before the start
 * even though their pages are mapped later. No ownership record is created;
 * agxw_kernel_uat_unlink_tables() reclaims the tables again. */
static int agxw_kernel_uat_link_one(struct agxw_kernel_uat_mapper *mapper,
                                    const struct ntasi_agx_uat_params *geometry,
                                    uint64_t va, int link,
                                    struct ntasi_agx_uat_path_snapshot *journal)
{
    static const struct ntasi_agx_uat_prot scratch_prot = {1, 1, 1, 1, 2, 0, 1};
    uint64_t root = 0;
    uint64_t entry = 0;
    uint64_t table;
    unsigned level;
    int core;

    if (ntasi_agx_uat_ttbr_decode(mapper->ttbr[ntasi_agx_uat_ttbr_sel(geometry, va)],
                                  &root, &(uint16_t){0}) != NTASI_AGX_UAT_OK ||
        !agxw_kernel_uat_physical_valid(mapper, root, NTASI_AGX_UAT_PAGE_SIZE))
        return AGXW_KERNEL_UAT_ERR_ARGUMENT;
    core = ntasi_agx_uat_snapshot_path(geometry, &agxw_kernel_uat_pt_ops, mapper,
                                       mapper->ttbr, va, journal);
    if (core != NTASI_AGX_UAT_OK)
        return core;
    if (!link)
        return ntasi_agx_uat_unmap_page(geometry, &agxw_kernel_uat_pt_ops, mapper,
                                        mapper->ttbr, va);
    /* A live leaf means the page is already mapped and its tables exist. */
    table = root;
    for (level = 1; level <= 3; level++) {
        uint64_t entry_pa = table + (uint64_t)ntasi_agx_uat_index(geometry, va, level) * 8u;

        if (agxw_kernel_uat_read64(mapper, entry_pa, &entry) != 0)
            return NTASI_AGX_UAT_ERR_READ;
        if (level == 3 || (entry & (NTASI_AGX_UAT_PTE_VALID | NTASI_AGX_UAT_PTE_TYPE)) !=
                              (NTASI_AGX_UAT_PTE_VALID | NTASI_AGX_UAT_PTE_TYPE))
            break;
        table = entry & NTASI_AGX_UAT_OFFSET_MASK;
    }
    if (level == 3 && entry != 0)
        return NTASI_AGX_UAT_OK;
    /* Allocate the path with a scratch leaf (the root page, never published:
     * the leaf is cleared again before the commit's TLBI), then clear it. */
    core = ntasi_agx_uat_map_page(geometry, &agxw_kernel_uat_pt_ops, mapper, mapper->ttbr,
                                  va, root, &scratch_prot);
    if (core != NTASI_AGX_UAT_OK)
        return core;
    table = root;
    for (level = 1; level <= 3; level++) {
        uint64_t entry_pa = table + (uint64_t)ntasi_agx_uat_index(geometry, va, level) * 8u;

        if (agxw_kernel_uat_read64(mapper, entry_pa, &entry) != 0)
            return NTASI_AGX_UAT_ERR_READ;
        if (level == 3)
            return agxw_kernel_uat_write64(mapper, entry_pa, 0) != 0
                       ? NTASI_AGX_UAT_ERR_WRITE : NTASI_AGX_UAT_OK;
        if ((entry & (NTASI_AGX_UAT_PTE_VALID | NTASI_AGX_UAT_PTE_TYPE)) !=
            (NTASI_AGX_UAT_PTE_VALID | NTASI_AGX_UAT_PTE_TYPE))
            return NTASI_AGX_UAT_ERR_UNMAPPED;
        table = entry & NTASI_AGX_UAT_OFFSET_MASK;
    }
    return NTASI_AGX_UAT_ERR_UNMAPPED;
}

static int agxw_kernel_uat_link_many(struct agxw_kernel_uat_mapper *mapper,
                                     const uint64_t *device_addresses, uint32_t count,
                                     struct ntasi_agx_uat_path_snapshot *journal,
                                     size_t journal_count, int link)
{
    struct ntasi_agx_uat_params geometry = agxw_kernel_uat_params_for(mapper);
    size_t used = 0;
    uint32_t index;
    int core = NTASI_AGX_UAT_OK;

    if (mapper == NULL || device_addresses == NULL || journal == NULL || count == 0u ||
        journal_count < (size_t)count)
        return AGXW_KERNEL_UAT_ERR_ARGUMENT;
    if (mapper->configured == 0u || !agxw_kernel_uat_geometry_valid(&geometry))
        return AGXW_KERNEL_UAT_ERR_NOT_CONFIGURED;
    if (mapper->transaction_active != 0u || mapper->recovery_required != 0u)
        return mapper->recovery_required != 0u ? AGXW_KERNEL_UAT_ERR_RECOVERY_REQUIRED
                                               : AGXW_KERNEL_UAT_ERR_STATE;
    for (index = 0; index < count; index++) {
        if (!agxw_kernel_uat_range_valid(mapper, device_addresses[index], 1u))
            return AGXW_KERNEL_UAT_ERR_ARGUMENT;
    }
    agxw_kernel_uat_transaction_begin(mapper);
    for (index = 0; index < count; index++) {
        /* Unlinking skips a page that still has an ownership record: its own
         * unmap reclaims the tables later. */
        if (!link) {
            int conflict = 0;

            (void)agxw_kernel_uat_mapping_for_map(mapper, device_addresses[index], 1u,
                                                  &conflict);
            if (conflict)
                continue;
        }
        core = agxw_kernel_uat_link_one(mapper, &geometry, device_addresses[index], link,
                                        &journal[used]);
        used++;
        if (core != NTASI_AGX_UAT_OK)
            break;
    }
    if (core != NTASI_AGX_UAT_OK) {
        int rollback = agxw_kernel_uat_transaction_rollback(mapper, journal, used);

        if (rollback != AGXW_KERNEL_UAT_OK)
            return rollback;
        return mapper->platform_status != 0 ? AGXW_KERNEL_UAT_ERR_PLATFORM
                                            : AGXW_KERNEL_UAT_ERR_CORE;
    }
    agxw_kernel_uat_transaction_commit(mapper);
    return AGXW_KERNEL_UAT_OK;
}

int agxw_kernel_uat_link_tables(struct agxw_kernel_uat_mapper *mapper,
                                const uint64_t *device_addresses, uint32_t count,
                                struct ntasi_agx_uat_path_snapshot *journal,
                                size_t journal_count)
{
    return agxw_kernel_uat_link_many(mapper, device_addresses, count, journal,
                                     journal_count, 1);
}

int agxw_kernel_uat_unlink_tables(struct agxw_kernel_uat_mapper *mapper,
                                  const uint64_t *device_addresses, uint32_t count,
                                  struct ntasi_agx_uat_path_snapshot *journal,
                                  size_t journal_count)
{
    return agxw_kernel_uat_link_many(mapper, device_addresses, count, journal,
                                     journal_count, 0);
}

int agxw_kernel_uat_configure(struct agxw_kernel_uat_mapper *mapper,
                              const struct agxw_kernel_uat_page *root0,
                              const struct agxw_kernel_uat_page *root1, uint64_t start,
                              uint64_t limit) {
    return agxw_kernel_uat_configure_geometry(mapper, root0, root1, start, limit,
                                              &ntasi_agx_uat_params_g13g14);
}
int agxw_kernel_uat_translate(struct agxw_kernel_uat_mapper *mapper, uint64_t va,
                              uint64_t *physical, uint64_t *pte) {
    struct ntasi_agx_uat_params p = agxw_kernel_uat_params_for(mapper);
    uint64_t root;
    uint16_t asid;
    if (physical)
        *physical = 0;
    if (pte)
        *pte = 0;
    if (!mapper || !physical || !pte || !mapper->configured ||
        !agxw_kernel_uat_geometry_valid(&p) ||
        !agxw_kernel_uat_canonical(mapper, va, 1) || mapper->transaction_active ||
        mapper->recovery_required)
        return AGXW_KERNEL_UAT_ERR_ARGUMENT;
    if (ntasi_agx_uat_ttbr_decode(mapper->ttbr[ntasi_agx_uat_ttbr_sel(&p, va)], &root,
                                  &asid) ||
        !agxw_kernel_uat_physical_valid(mapper, root, NTASI_AGX_UAT_PAGE_SIZE))
        return AGXW_KERNEL_UAT_ERR_ARGUMENT;
    int result = ntasi_agx_uat_walk_root(&p, agxw_kernel_uat_read64, mapper, root, va,
                                         physical, pte);
    if (result != NTASI_AGX_UAT_OK ||
        !agxw_kernel_uat_physical_valid(mapper, *physical, 1)) {
        *physical = 0;
        *pte = 0;
        return result != NTASI_AGX_UAT_OK ? result : AGXW_KERNEL_UAT_ERR_ARGUMENT;
    }
    return AGXW_KERNEL_UAT_OK;
}
