/* SPDX-License-Identifier: MIT */
/*
 * AppleMesaBioJ804Xart.c — Portable J804 xART gigalocker store, multi-OS
 * write guard, and xARM (EP 0x13) service dispatcher.
 */

#include "AppleMesaBioJ804Xart.h"
#include "AppleMesaBioCore.h"

#include <string.h>

/* Gigalocker slot header field offsets */
#define XART_OFF_KIND       0x01U
#define XART_OFF_UUID       0x02U
#define XART_OFF_LENGTH     0x12U
#define XART_OFF_CRC        0x16U
#define XART_OFF_REVISION   0x1AU
#define XART_OFF_PAYLOAD    0x22U

static const uint8_t g_axgo_magic[4] = { 'A', 'X', 'G', 'O' };

static int uuid_is_zero(const uint8_t u[16])
{
    uint8_t acc = 0U;
    size_t i;

    for (i = 0; i < 16U; i++)
        acc |= u[i];
    return acc == 0U;
}

int mesa_xart_key_valid(const mesa_xart_key_t *key)
{
    if (key == NULL)
        return 0;
    if (key->kind < 1U || key->kind > 4U)
        return 0;
    if (key->kind <= 2U && !uuid_is_zero(key->uuid))
        return 0;
    return 1;
}

int mesa_xart_key_equal(const mesa_xart_key_t *a, const mesa_xart_key_t *b)
{
    if (a == NULL || b == NULL)
        return 0;
    return (a->kind == b->kind) && (memcmp(a->uuid, b->uuid, 16U) == 0);
}

mesa_xart_guard_verdict_t mesa_xart_guard_decide(uint8_t level,
                                                 const mesa_xart_key_t *key,
                                                 int existed, int owned)
{
    if (key == NULL || !mesa_xart_key_valid(key))
        return MESA_XART_VERDICT_REFUSE;

    if (level == 0U)
        return MESA_XART_VERDICT_ALLOW;

    if (key->kind <= 2U)
        return (level >= 2U) ? MESA_XART_VERDICT_REFUSE : MESA_XART_VERDICT_ALLOW;

    if (owned)
        return MESA_XART_VERDICT_ALLOW;
    if (existed)
        return MESA_XART_VERDICT_REFUSE;
    return MESA_XART_VERDICT_ADOPT;
}

void mesa_xart_guard_encode_entry(const mesa_xart_key_t *key,
                                  uint8_t out[MESA_XART_GUARD_ENTRY_SIZE])
{
    uint32_t crc;

    memset(out, 0, MESA_XART_GUARD_ENTRY_SIZE);
    memcpy(out, g_axgo_magic, 4U);
    out[4] = key->kind;
    memcpy(out + 8U, key->uuid, 16U);
    crc = mesa_crc32_ieee(out, 24U);
    mesa_le32_write(out + 24U, crc);
}

int mesa_xart_guard_decode_entry(const uint8_t entry[MESA_XART_GUARD_ENTRY_SIZE],
                                 mesa_xart_key_t *out)
{
    uint32_t crc;

    if (entry == NULL || out == NULL)
        return MESA_BIO_EINVAL;
    if (memcmp(entry, g_axgo_magic, 4U) != 0)
        return MESA_BIO_EINVAL;
    if (entry[5] != 0U || entry[6] != 0U || entry[7] != 0U)
        return MESA_BIO_EINVAL;
    if (entry[4] < 3U || entry[4] > 4U)
        return MESA_BIO_EINVAL;
    crc = mesa_le32_read(entry + 24U);
    if (crc != mesa_crc32_ieee(entry, 24U))
        return MESA_BIO_EINVAL;

    out->kind = entry[4];
    memcpy(out->uuid, entry + 8U, 16U);
    return MESA_BIO_OK;
}

/* ------------------------------------------------------------------ */
/* Internal slot & guard helpers                                       */
/* ------------------------------------------------------------------ */

static int xart_read_slot_blocks(mesa_xart_store_t *store, size_t slot_idx,
                                 uint32_t first_block, uint32_t block_count)
{
    uint32_t base_block = (uint32_t)(slot_idx * MESA_XART_SLOT_BLOCKS);
    uint32_t b;

    if (store->io.read_block == NULL)
        return MESA_BIO_EIO;
    if (first_block >= MESA_XART_SLOT_BLOCKS ||
        block_count > MESA_XART_SLOT_BLOCKS - first_block)
        return MESA_BIO_EINVAL;

    for (b = first_block; b < first_block + block_count; b++) {
        int rc = store->io.read_block(store->io.ctx, base_block + b,
                                      store->slot_buf + (size_t)b * MESA_XART_BLOCK_SIZE);
        if (rc != MESA_BIO_OK)
            return rc;
    }
    return MESA_BIO_OK;
}

static uint32_t xart_blocks_for_payload(uint32_t len)
{
    uint32_t total = (uint32_t)XART_OFF_PAYLOAD + len;
    uint32_t blocks = (total + MESA_XART_BLOCK_SIZE - 1U) / MESA_XART_BLOCK_SIZE;
    return (blocks > MESA_XART_SLOT_BLOCKS) ? MESA_XART_SLOT_BLOCKS : blocks;
}

static int xart_ensure_armed(mesa_xart_store_t *store)
{
    if (!store->writes_enabled)
        return MESA_BIO_EIO;
    if (store->writes_armed)
        return MESA_BIO_OK;
    if (store->io.arm_writes == NULL || store->io.write_block == NULL)
        return MESA_BIO_EIO;

    if (store->io.arm_writes(store->io.ctx) != MESA_BIO_OK)
        return MESA_BIO_EIO;

    store->writes_armed = 1;
    return MESA_BIO_OK;
}

static int xart_write_slot_raw(mesa_xart_store_t *store, size_t slot_idx)
{
    uint32_t base_block = (uint32_t)(slot_idx * MESA_XART_SLOT_BLOCKS);
    uint32_t b;
    int rc;

    rc = xart_ensure_armed(store);
    if (rc != MESA_BIO_OK)
        return rc;

    for (b = 0U; b < MESA_XART_SLOT_BLOCKS; b++) {
        rc = store->io.write_block(store->io.ctx, base_block + b,
                                   store->slot_buf + (size_t)b * MESA_XART_BLOCK_SIZE);
        if (rc != MESA_BIO_OK)
            return rc;
    }
    return MESA_BIO_OK;
}

static int xart_zero_slot_header(mesa_xart_store_t *store, size_t slot_idx)
{
    uint32_t base_block = (uint32_t)(slot_idx * MESA_XART_SLOT_BLOCKS);
    int rc;

    rc = xart_ensure_armed(store);
    if (rc != MESA_BIO_OK)
        return rc;

    memset(store->slot_buf, 0, MESA_XART_BLOCK_SIZE);
    return store->io.write_block(store->io.ctx, base_block, store->slot_buf);
}

static int xart_find_slot(const mesa_xart_store_t *store, const mesa_xart_key_t *key,
                          size_t *idx_out)
{
    int found = 0;
    size_t best = 0U;
    size_t i;

    for (i = 0; i < MESA_XART_SLOT_COUNT; i++) {
        if (!store->slots[i].used || !mesa_xart_key_equal(&store->slots[i].key, key))
            continue;
        if (!found || store->slots[i].revision >= store->slots[best].revision) {
            best = i;
            found = 1;
        }
    }
    if (found && idx_out != NULL)
        *idx_out = best;
    return found;
}

static int xart_find_free_slot(const mesa_xart_store_t *store, size_t skip,
                               size_t *idx_out)
{
    size_t seen = 0U;
    size_t i;

    for (i = 0; i < MESA_XART_SLOT_COUNT; i++) {
        if (store->slots[i].used)
            continue;
        if (seen == skip) {
            *idx_out = i;
            return 1;
        }
        seen++;
    }
    return 0;
}

static int guard_contains(const mesa_xart_key_t *arr, size_t count,
                          const mesa_xart_key_t *key)
{
    size_t i;

    for (i = 0; i < count; i++) {
        if (mesa_xart_key_equal(&arr[i], key))
            return 1;
    }
    return 0;
}

static void guard_note_read(mesa_xart_store_t *store, const mesa_xart_key_t *key)
{
    mesa_xart_guard_t *g = &store->guard;

    if (guard_contains(g->existed, g->existed_count, key) &&
        !guard_contains(g->read_keys, g->read_count, key) &&
        g->read_count < MESA_XART_SLOT_COUNT)
        g->read_keys[g->read_count++] = *key;
}

/*
 * Lets one rewrite of an existing kind-4 record through an open window, as
 * Aurora Linux's take_allowance_for(): POLICY_CHANGE and KEYBAG_CREATE allow
 * one, KEYBAG_SETUP only records the enclave read this boot; all of them at
 * most MESA_XART_MAX_SETUP_REWRITES. The previous value is saved first.
 */
static int guard_take_window(mesa_xart_store_t *store, const mesa_xart_key_t *key)
{
    mesa_xart_guard_t *g = &store->guard;
    size_t idx = 0U;
    uint32_t len;
    int rc;

    switch (g->window) {
    case MESA_XART_WINDOW_POLICY_CHANGE:
    case MESA_XART_WINDOW_KEYBAG_CREATE:
        if (g->window_used || g->setup_rewrites >= MESA_XART_MAX_SETUP_REWRITES)
            return MESA_BIO_EIO;
        break;
    case MESA_XART_WINDOW_KEYBAG_SETUP:
        if (g->setup_rewrites >= MESA_XART_MAX_SETUP_REWRITES ||
            !guard_contains(g->read_keys, g->read_count, key))
            return MESA_BIO_EIO;
        break;
    default:
        return MESA_BIO_EIO;
    }

    if (store->io.save_previous == NULL || !xart_find_slot(store, key, &idx))
        return MESA_BIO_EIO;
    rc = xart_read_slot_blocks(store, idx, 0U, 1U);
    len = mesa_le32_read(store->slot_buf + XART_OFF_LENGTH);
    if (rc == MESA_BIO_OK && (len != store->slots[idx].len || len > MESA_XART_MAX_VALUE))
        rc = MESA_BIO_EIO;
    if (rc == MESA_BIO_OK) {
        uint32_t need_blocks = xart_blocks_for_payload(len);
        if (need_blocks > 1U)
            rc = xart_read_slot_blocks(store, idx, 1U, need_blocks - 1U);
    }
    if (rc == MESA_BIO_OK &&
        mesa_crc32_ieee(store->slot_buf + XART_OFF_PAYLOAD, (size_t)len) != store->slots[idx].crc)
        rc = MESA_BIO_EIO;
    if (rc == MESA_BIO_OK)
        rc = store->io.save_previous(store->io.ctx, key, store->slot_buf + XART_OFF_PAYLOAD,
                                     (size_t)len, g->window);
    mesa_secure_zero(store->slot_buf, sizeof(store->slot_buf));
    if (rc != MESA_BIO_OK)
        return MESA_BIO_EIO;

    g->window_used = 1U;
    g->setup_rewrites++;
    return MESA_BIO_OK;
}

int mesa_xart_guard_window_open(mesa_xart_store_t *store, uint8_t why)
{
    if (store == NULL || store->guard.window_started)
        return 0;
    store->guard.window_started = 1U;
    store->guard.window = why;
    return 1;
}

void mesa_xart_guard_window_set(mesa_xart_store_t *store, uint8_t why)
{
    if (store != NULL)
        store->guard.window = why;
}

void mesa_xart_guard_window_close(mesa_xart_store_t *store)
{
    if (store != NULL)
        store->guard.window = MESA_XART_WINDOW_NONE;
}

static int guard_check_and_adopt(mesa_xart_store_t *store,
                                 const mesa_xart_key_t *key,
                                 int is_write)
{
    mesa_xart_guard_t *g = &store->guard;
    int existed;
    int owned;
    mesa_xart_guard_verdict_t verdict;

    /* Level 0 (guard off, e.g. M1 cold-boot SEP): allow all valid writes/deletes. */
    if (g->level == 0U)
        return MESA_BIO_OK;

    existed = guard_contains(g->existed, g->existed_count, key);
    owned   = guard_contains(g->owned, g->owned_count, key);
    verdict = mesa_xart_guard_decide(g->level, key, existed, owned);

    if (verdict == MESA_XART_VERDICT_ALLOW)
        return MESA_BIO_OK;

    if (verdict == MESA_XART_VERDICT_ADOPT) {
        uint8_t entry[MESA_XART_GUARD_ENTRY_SIZE];

        if (!is_write)
            return MESA_BIO_OK;

        if (!g->list_loaded || g->owned_count >= MESA_XART_GUARD_MAX_OWNED) {
            g->refusals++;
            return MESA_BIO_EIO;
        }

        mesa_xart_guard_encode_entry(key, entry);
        if (store->io.append_owned_entry != NULL) {
            if (store->io.append_owned_entry(store->io.ctx, entry) != MESA_BIO_OK) {
                g->refusals++;
                return MESA_BIO_EIO;
            }
        }

        g->owned[g->owned_count++] = *key;
        g->adoptions++;
        return MESA_BIO_OK;
    }

    if (is_write && key->kind == MESA_XART_POLICY_KIND && existed && !owned &&
        guard_take_window(store, key) == MESA_BIO_OK)
        return MESA_BIO_OK;

    g->refusals++;
    return MESA_BIO_EIO;
}

static void xart_guard_init(mesa_xart_store_t *store, uint8_t guard_level)
{
    mesa_xart_guard_t *g = &store->guard;
    size_t i;

    memset(g, 0, sizeof(*g));
    g->level = (guard_level > 2U) ? 2U : guard_level;

    /* Snapshot every live record present at open time (macOS/Linux/prior Windows). */
    for (i = 0; i < MESA_XART_SLOT_COUNT; i++) {
        if (!store->slots[i].used)
            continue;
        if (!guard_contains(g->existed, g->existed_count, &store->slots[i].key) &&
            g->existed_count < MESA_XART_SLOT_COUNT) {
            g->existed[g->existed_count++] = store->slots[i].key;
        }
    }

    /* Load persisted Windows AXGO owned-session list if callback is provided. */
    if (store->io.load_owned_list != NULL) {
        size_t bytes = 0U;
        /* Reuse slot_buf (36 KiB) as temporary read buffer during open. */
        if (store->io.load_owned_list(store->io.ctx, store->slot_buf,
                                      sizeof(store->slot_buf), &bytes) == MESA_BIO_OK) {
            size_t whole = bytes / MESA_XART_GUARD_ENTRY_SIZE;
            for (i = 0; i < whole; i++) {
                mesa_xart_key_t k;
                if (mesa_xart_guard_decode_entry(
                        store->slot_buf + i * MESA_XART_GUARD_ENTRY_SIZE, &k) == MESA_BIO_OK) {
                    if (!guard_contains(g->owned, g->owned_count, &k) &&
                        g->owned_count < MESA_XART_GUARD_MAX_OWNED) {
                        g->owned[g->owned_count++] = k;
                    }
                }
            }
            g->list_loaded = 1;
        }
        mesa_secure_zero(store->slot_buf, sizeof(store->slot_buf));
    } else if (!store->writes_enabled) {
        /* Read-only mode never adopts or writes. */
        g->list_loaded = 0;
    } else {
        /* In-memory owned list (e.g. unit test without persistence callback). */
        g->list_loaded = 1;
    }
}

static void xart_recount_valid(mesa_xart_store_t *store)
{
    uint32_t count = 0U;
    size_t i;

    for (i = 0; i < MESA_XART_SLOT_COUNT; i++) {
        if (store->slots[i].used)
            count++;
    }
    store->valid_records = count;
}

/* ------------------------------------------------------------------ */
/* Public store API                                                    */
/* ------------------------------------------------------------------ */

int mesa_xart_store_open(mesa_xart_store_t *store,
                         const mesa_xart_io_ops_t *io,
                         uint32_t block_count,
                         int writes_requested,
                         uint8_t guard_level,
                         const uint8_t *os_uuid_16)
{
    mesa_xart_key_t root1;
    mesa_xart_key_t root2;
    size_t idx;

    if (store == NULL || io == NULL || io->read_block == NULL)
        return MESA_BIO_EINVAL;
    if (block_count < MESA_XART_STORE_BLOCKS)
        return MESA_BIO_EINVAL;

    memset(store, 0, sizeof(*store));
    store->io = *io;
    store->block_count = block_count;
    store->writes_enabled = 0;
    store->writes_armed = 0;
    store->protected_data = 1;

    if (os_uuid_16 != NULL && !uuid_is_zero(os_uuid_16)) {
        memcpy(store->os_uuid, os_uuid_16, 16U);
        store->has_os_uuid = 1;
    }

    /* Full read-only scan of all 170 slots before deciding anything about writes.
     * Read block 0 first so empty slots (kind == 0) skip blocks 1..8 and live
     * slots only fetch the blocks covering XART_OFF_PAYLOAD + len. */
    for (idx = 0U; idx < MESA_XART_SLOT_COUNT; idx++) {
        uint8_t kind;
        mesa_xart_key_t key;
        uint32_t len;
        uint32_t crc;
        uint64_t rev;
        uint32_t need_blocks;
        int rc;

        rc = xart_read_slot_blocks(store, idx, 0U, 1U);
        if (rc != MESA_BIO_OK) {
            mesa_secure_zero(store->slot_buf, sizeof(store->slot_buf));
            return rc;
        }

        kind = store->slot_buf[XART_OFF_KIND];
        if (kind == 0U)
            continue;

        key.kind = kind;
        memcpy(key.uuid, store->slot_buf + XART_OFF_UUID, 16U);
        len = mesa_le32_read(store->slot_buf + XART_OFF_LENGTH);
        crc = mesa_le32_read(store->slot_buf + XART_OFF_CRC);
        rev = mesa_le64_read(store->slot_buf + XART_OFF_REVISION);

        if (!mesa_xart_key_valid(&key) ||
            len == 0U || len > MESA_XART_MAX_VALUE) {
            store->malformed_records++;
            continue;
        }

        need_blocks = xart_blocks_for_payload(len);
        if (need_blocks > 1U) {
            rc = xart_read_slot_blocks(store, idx, 1U, need_blocks - 1U);
            if (rc != MESA_BIO_OK) {
                mesa_secure_zero(store->slot_buf, sizeof(store->slot_buf));
                return rc;
            }
        }

        if (mesa_crc32_ieee(store->slot_buf + XART_OFF_PAYLOAD, (size_t)len) != crc) {
            store->malformed_records++;
            continue;
        }

        if (rev > store->max_revision)
            store->max_revision = rev;

        {
            size_t old_idx = 0U;
            mesa_xart_slot_t cand;
            cand.used     = 1U;
            cand.key      = key;
            cand.len      = len;
            cand.crc      = crc;
            cand.revision = rev;

            if (xart_find_slot(store, &key, &old_idx)) {
                store->duplicate_records++;
                if (rev >= store->slots[old_idx].revision) {
                    memset(&store->slots[old_idx], 0, sizeof(store->slots[old_idx]));
                    store->slots[idx] = cand;
                }
            } else {
                store->slots[idx] = cand;
            }
        }
    }

    mesa_secure_zero(store->slot_buf, sizeof(store->slot_buf));
    xart_recount_valid(store);

    /* Never serve a blank or unrelated mapping: both root families must exist. */
    memset(&root1, 0, sizeof(root1));
    root1.kind = 1U;
    memset(&root2, 0, sizeof(root2));
    root2.kind = 2U;
    if (!xart_find_slot(store, &root1, NULL) || !xart_find_slot(store, &root2, NULL))
        return MESA_BIO_ENOENT;

    /*
     * Stage 1 default (writes_requested == 0): strictly read-only.
     * Stage 2 (writes_requested != 0): enable guarded writes only if store is
     * clean (zero malformed/duplicate slots) and write_block/arm_writes exist.
     * Note: arm_writes() is NOT called here — it is called lazily only after
     * xart_guard approves an actual write!
     */
    if (writes_requested &&
        store->malformed_records == 0U &&
        store->duplicate_records == 0U &&
        store->io.write_block != NULL &&
        store->io.arm_writes != NULL) {
        store->writes_enabled = 1;
    }

    xart_guard_init(store, guard_level);
    return MESA_BIO_OK;
}

int mesa_xart_store_read(mesa_xart_store_t *store,
                         const mesa_xart_key_t *key,
                         uint8_t *out, size_t out_cap,
                         int *found_out, size_t *len_out)
{
    size_t idx = 0U;
    mesa_xart_slot_t slot;
    mesa_xart_key_t disk_key;
    uint32_t len;
    int rc;

    if (store == NULL || key == NULL || found_out == NULL || len_out == NULL)
        return MESA_BIO_EINVAL;
    if (!mesa_xart_key_valid(key))
        return MESA_BIO_EINVAL;

    *found_out = 0;
    *len_out = 0U;

    if (!xart_find_slot(store, key, &idx))
        return MESA_BIO_OK;

    slot = store->slots[idx];
    rc = xart_read_slot_blocks(store, idx, 0U, 1U);
    if (rc != MESA_BIO_OK) {
        mesa_secure_zero(store->slot_buf, sizeof(store->slot_buf));
        return rc;
    }

    disk_key.kind = store->slot_buf[XART_OFF_KIND];
    memcpy(disk_key.uuid, store->slot_buf + XART_OFF_UUID, 16U);
    len = mesa_le32_read(store->slot_buf + XART_OFF_LENGTH);

    if (!mesa_xart_key_equal(&disk_key, key) ||
        len != slot.len ||
        mesa_le32_read(store->slot_buf + XART_OFF_CRC) != slot.crc ||
        mesa_le64_read(store->slot_buf + XART_OFF_REVISION) != slot.revision) {
        mesa_secure_zero(store->slot_buf, sizeof(store->slot_buf));
        return MESA_BIO_EIO;
    }

    {
        uint32_t need_blocks = xart_blocks_for_payload(len);
        if (need_blocks > 1U) {
            rc = xart_read_slot_blocks(store, idx, 1U, need_blocks - 1U);
            if (rc != MESA_BIO_OK) {
                mesa_secure_zero(store->slot_buf, sizeof(store->slot_buf));
                return rc;
            }
        }
    }

    if (mesa_crc32_ieee(store->slot_buf + XART_OFF_PAYLOAD, (size_t)len) != slot.crc) {
        mesa_secure_zero(store->slot_buf, sizeof(store->slot_buf));
        return MESA_BIO_EIO;
    }

    if ((size_t)len > out_cap || (len > 0U && out == NULL)) {
        mesa_secure_zero(store->slot_buf, sizeof(store->slot_buf));
        return MESA_BIO_ENOSPC;
    }

    memcpy(out, store->slot_buf + XART_OFF_PAYLOAD, (size_t)len);
    mesa_secure_zero(store->slot_buf, sizeof(store->slot_buf));
    guard_note_read(store, key);
    *found_out = 1;
    *len_out = (size_t)len;
    return MESA_BIO_OK;
}

int mesa_xart_store_write(mesa_xart_store_t *store,
                          const mesa_xart_key_t *key,
                          const uint8_t *value, size_t value_len)
{
    int has_old;
    size_t old_idx = 0U;
    size_t fresh_idx = 0U;
    uint64_t next_rev;
    uint32_t crc;
    int rc;

    if (store == NULL || key == NULL || value == NULL)
        return MESA_BIO_EINVAL;
    if (!store->writes_enabled)
        return MESA_BIO_EIO;
    if (!mesa_xart_key_valid(key) || value_len == 0U || value_len > MESA_XART_MAX_VALUE)
        return MESA_BIO_EINVAL;

    /* Guard check MUST succeed before touching EL2 arm_writes or NVMe. */
    rc = guard_check_and_adopt(store, key, 1);
    if (rc != MESA_BIO_OK)
        return rc;

    has_old = xart_find_slot(store, key, &old_idx);
    if (!xart_find_free_slot(store, has_old ? 0U : 1U, &fresh_idx))
        return MESA_BIO_ENOSPC;

    if (store->max_revision == 0xFFFFFFFFFFFFFFFFULL)
        return MESA_BIO_EINVAL;
    next_rev = store->max_revision + 1ULL;
    crc = mesa_crc32_ieee(value, value_len);

    memset(store->slot_buf, 0, sizeof(store->slot_buf));
    store->slot_buf[XART_OFF_KIND] = key->kind;
    memcpy(store->slot_buf + XART_OFF_UUID, key->uuid, 16U);
    mesa_le32_write(store->slot_buf + XART_OFF_LENGTH, (uint32_t)value_len);
    mesa_le32_write(store->slot_buf + XART_OFF_CRC, crc);
    mesa_le64_write(store->slot_buf + XART_OFF_REVISION, next_rev);
    memcpy(store->slot_buf + XART_OFF_PAYLOAD, value, value_len);

    /* Copy-on-write: commit full fresh slot before invalidating old slot header. */
    rc = xart_write_slot_raw(store, fresh_idx);
    mesa_secure_zero(store->slot_buf, sizeof(store->slot_buf));
    if (rc != MESA_BIO_OK)
        return rc;

    store->slots[fresh_idx].used     = 1U;
    store->slots[fresh_idx].key      = *key;
    store->slots[fresh_idx].len      = (uint32_t)value_len;
    store->slots[fresh_idx].crc      = crc;
    store->slots[fresh_idx].revision = next_rev;
    store->max_revision              = next_rev;

    if (has_old) {
        (void)xart_zero_slot_header(store, old_idx);
        memset(&store->slots[old_idx], 0, sizeof(store->slots[old_idx]));
    }

    xart_recount_valid(store);
    return MESA_BIO_OK;
}

int mesa_xart_store_delete(mesa_xart_store_t *store,
                           const mesa_xart_key_t *key,
                           int *deleted_out)
{
    size_t idx = 0U;
    int rc;

    if (store == NULL || key == NULL)
        return MESA_BIO_EINVAL;
    if (!mesa_xart_key_valid(key))
        return MESA_BIO_EINVAL;
    if (deleted_out != NULL)
        *deleted_out = 0;

    if (!xart_find_slot(store, key, &idx))
        return MESA_BIO_OK;

    if (!store->writes_enabled)
        return MESA_BIO_EIO;

    rc = guard_check_and_adopt(store, key, 0);
    if (rc != MESA_BIO_OK)
        return rc;

    rc = xart_zero_slot_header(store, idx);
    if (rc != MESA_BIO_OK)
        return rc;

    memset(&store->slots[idx], 0, sizeof(store->slots[idx]));
    xart_recount_valid(store);
    if (deleted_out != NULL)
        *deleted_out = 1;
    return MESA_BIO_OK;
}

/* ------------------------------------------------------------------ */
/* xARM (EP 0x13) request dispatcher                                   */
/* ------------------------------------------------------------------ */

int mesa_xarm_is_silent(uint8_t opcode)
{
    return (opcode >= MESA_XARM_OP_NOTIFY_DIS_FIRST &&
            opcode <= MESA_XARM_OP_NOTIFY_DIS_LAST);
}

int mesa_xarm_needs_buffers(uint8_t opcode)
{
    return opcode != MESA_XARM_OP_QUERY_PROTECTED;
}

int mesa_xarm_is_write(uint8_t opcode)
{
    return (opcode == MESA_XARM_OP_ROOT_WRITE ||
            opcode == MESA_XARM_OP_SESSION_WRITE ||
            opcode == MESA_XARM_OP_SESSION_DELETE);
}

static mesa_xarm_serviced_t xarm_make_ok(const mesa_j804_xarm_req_t *req,
                                         uint16_t len, size_t reply_bytes)
{
    mesa_xarm_serviced_t s;

    memset(&s, 0, sizeof(s));
    s.reply.tag    = req->tag;
    s.reply.status = MESA_XARM_STATUS_OK;
    s.reply.length = len;
    s.reply_bytes  = reply_bytes;
    return s;
}

static mesa_xarm_serviced_t xarm_make_fail(const mesa_j804_xarm_req_t *req,
                                           uint8_t status)
{
    mesa_xarm_serviced_t s;

    memset(&s, 0, sizeof(s));
    s.reply.tag    = req->tag;
    s.reply.status = status;
    s.reply.length = 0U;
    s.reply_bytes  = 0U;
    return s;
}

static mesa_xart_key_t xarm_root_key(const uint8_t args[3])
{
    mesa_xart_key_t k;

    memset(&k, 0, sizeof(k));
    k.kind = (uint8_t)(1U + (args[0] & 1U));
    return k;
}

static mesa_xart_key_t xarm_session_key(const uint8_t args[3], const uint8_t uuid[16])
{
    mesa_xart_key_t k;

    k.kind = (uint8_t)(3U + (args[0] & 1U));
    memcpy(k.uuid, uuid, 16U);
    return k;
}

static uint16_t xarm_expected_crc(const uint8_t args[3])
{
    return (uint16_t)((uint16_t)args[1] | ((uint16_t)args[2] << 8));
}

mesa_xarm_serviced_t mesa_xarm_service(mesa_xart_store_t *store,
                                       const mesa_j804_xarm_req_t *req,
                                       const uint8_t *outbound, size_t outbound_len,
                                       uint8_t *inbound, size_t inbound_cap)
{
    if (store == NULL || req == NULL) {
        mesa_xarm_serviced_t empty;
        memset(&empty, 0, sizeof(empty));
        empty.reply.status = MESA_XARM_STATUS_FAILED;
        return empty;
    }

    switch (req->opcode) {
    case MESA_XARM_OP_ROOT_READ: {
        mesa_xart_key_t key = xarm_root_key(req->args);
        int found = 0;
        size_t vlen = 0U;
        size_t total;
        int rc;

        if (inbound == NULL || inbound_cap <= MESA_XARM_ROOT_READ_PREFIX)
            return xarm_make_fail(req, MESA_XARM_STATUS_FAILED);

        rc = mesa_xart_store_read(store, &key,
                                  inbound + MESA_XARM_ROOT_READ_PREFIX,
                                  inbound_cap - MESA_XARM_ROOT_READ_PREFIX,
                                  &found, &vlen);
        if (rc != MESA_BIO_OK)
            return xarm_make_fail(req, MESA_XARM_STATUS_FAILED);
        if (!found)
            return xarm_make_ok(req, 0U, 0U);

        memset(inbound, 0, MESA_XARM_ROOT_READ_PREFIX);
        total = MESA_XARM_ROOT_READ_PREFIX + vlen;
        if (total > 0xFFFFU)
            return xarm_make_fail(req, MESA_XARM_STATUS_FAILED);
        return xarm_make_ok(req, (uint16_t)total, total);
    }

    case MESA_XARM_OP_ROOT_WRITE: {
        mesa_xart_key_t key = xarm_root_key(req->args);

        if (outbound == NULL ||
            (size_t)req->length > MESA_XARM_ROOT_WRITE_MAX ||
            outbound_len > MESA_XART_MAX_VALUE ||
            outbound_len != (size_t)req->length)
            return xarm_make_fail(req, MESA_XARM_STATUS_FAILED);

        if (mesa_crc16_ccitt_false(outbound, outbound_len) != xarm_expected_crc(req->args))
            return xarm_make_fail(req, MESA_XARM_STATUS_FAILED);

        if (mesa_xart_store_write(store, &key, outbound, outbound_len) != MESA_BIO_OK)
            return xarm_make_fail(req, MESA_XARM_STATUS_FAILED);

        return xarm_make_ok(req, 0U, 0U);
    }

    case MESA_XARM_OP_SESSION_READ: {
        mesa_xart_key_t key;
        int found = 0;
        size_t vlen = 0U;
        int rc;

        if (outbound == NULL || outbound_len != 16U || inbound == NULL)
            return xarm_make_fail(req, MESA_XARM_STATUS_FAILED);

        key = xarm_session_key(req->args, outbound);
        rc = mesa_xart_store_read(store, &key, inbound, inbound_cap, &found, &vlen);
        if (rc != MESA_BIO_OK)
            return xarm_make_fail(req, MESA_XARM_STATUS_FAILED);
        if (!found)
            return xarm_make_ok(req, 0U, 0U);
        if (vlen > 0xFFFFU)
            return xarm_make_fail(req, MESA_XARM_STATUS_FAILED);
        return xarm_make_ok(req, (uint16_t)vlen, vlen);
    }

    case MESA_XARM_OP_SESSION_WRITE: {
        mesa_xart_key_t key;

        if (outbound == NULL || outbound_len < 16U || outbound_len != (size_t)req->length)
            return xarm_make_fail(req, MESA_XARM_STATUS_FAILED);

        if (mesa_crc16_ccitt_false(outbound, outbound_len) != xarm_expected_crc(req->args))
            return xarm_make_fail(req, MESA_XARM_STATUS_FAILED);

        key = xarm_session_key(req->args, outbound);
        if (mesa_xart_store_write(store, &key, outbound + 16U, outbound_len - 16U) != MESA_BIO_OK)
            return xarm_make_fail(req, MESA_XARM_STATUS_FAILED);

        return xarm_make_ok(req, 0U, 0U);
    }

    case MESA_XARM_OP_SESSION_DELETE: {
        mesa_xart_key_t key;
        int deleted = 0;

        if (outbound == NULL || outbound_len < 16U)
            return xarm_make_fail(req, MESA_XARM_STATUS_FAILED);

        key = xarm_session_key(req->args, outbound);
        if (mesa_xart_store_delete(store, &key, &deleted) != MESA_BIO_OK)
            return xarm_make_fail(req, MESA_XARM_STATUS_FAILED);

        (void)deleted;
        return xarm_make_ok(req, 0U, 0U);
    }

    case MESA_XARM_OP_QUERY_PROTECTED: {
        mesa_xarm_serviced_t s = xarm_make_ok(req, 0U, 0U);
        s.reply.args[0] = store->protected_data ? 1U : 0U;
        return s;
    }

    case MESA_XARM_OP_GET_OS_UUID: {
        if (!store->has_os_uuid)
            return xarm_make_fail(req, MESA_XARM_STATUS_UNAVAILABLE);
        if (inbound == NULL || inbound_cap < 16U)
            return xarm_make_fail(req, MESA_XARM_STATUS_FAILED);

        memcpy(inbound, store->os_uuid, 16U);
        /* Reply length echoes req->length (never 16). */
        return xarm_make_ok(req, req->length, 16U);
    }

    default:
        return xarm_make_fail(req, MESA_XARM_STATUS_FAILED);
    }
}
