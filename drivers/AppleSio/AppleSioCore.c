/* SPDX-License-Identifier: MIT */
#include "AppleSioCore.h"

/*
 * Compile-time pins on the constants sio.c defines, so a future edit that
 * silently changes one is a build failure, not a runtime surprise.
 */
_Static_assert(NTASI_SIO_PARAM_UNK_000B == 0x000bu, "sio.c:76 PARAM_UNK_000b");
_Static_assert(NTASI_SIO_PARAM_PANIC_BUFFER == 0x000fu, "sio.c:77 PARAM_PANIC_BUFFER");
_Static_assert(NTASI_SIO_PARAM_MAP_RANGE == 0x001au, "sio.c:78 PARAM_MAP_RANGE");
_Static_assert(NTASI_SIO_PARAM_DEVICE_TYPE == 0x001cu, "sio.c:79 PARAM_DEVICE_TYPE");
_Static_assert(NTASI_SIO_PARAM_TUNABLES == 0x001eu, "sio.c:80 PARAM_TUNABLES");
_Static_assert(NTASI_SIO_PARAM_DMASHIM_DATA == 0x0022u, "sio.c:81 PARAM_DMASHIM_DATA");
_Static_assert(NTASI_SIO_PARAM_UNK_030D == 0x030du, "sio.c:82 PARAM_UNK_030d");
_Static_assert(NTASI_SIO_MAX_FWDATA == 6u, "sio.h:19 MAX_FWDATA");
_Static_assert(NTASI_SIO_MAX_FWPARAMS == 16u, "sio.h:20 MAX_FWPARAMS");
_Static_assert(NTASI_SIO_IOVA_BASE_DEFAULT == 0x30000ull, "sio.c:155 iova_base");
_Static_assert(NTASI_SIO_FWPARAM_PAGE_SHIFT == 12u, "sio.c:66 iova >> 12");
_Static_assert(NTASI_SIO_ALIGN_4K == 0x1000u, "types.h SZ_4K");
_Static_assert(NTASI_SIO_ALIGN_16K == 0x4000u, "types.h SZ_16K");
_Static_assert(NTASI_SIO_KEY_SPACER == 0xFFFFFFFFu, "sio.c:92 SPACER \\xff\\xff\\xff\\xff packed big-endian");
_Static_assert(sizeof(struct ntasi_sio_fwparam) >= 8, "sio.h:14-17 struct sio_fwparam is two u32s");

static uint64_t align_up64(uint64_t x, uint64_t a)
{
    /* sio.c's ALIGN_UP (utils.h:23): (((x) + ((a) - 1)) & ~((a) - 1)); `a` is
     * always a power of two (4 KiB or 16 KiB) here. */
    return (x + (a - 1)) & ~(a - 1);
}

/*
 * Key catalogs for the three keyed copy_rules[] entries, sio.c:113-133.
 * Values are ntasi_sio_key_encode() of the ASCII literals in sio.c, spelled
 * out as constants so this table is a plain compile-time initializer.
 */
static const uint32_t ntasi_sio_keys_map_range[4] = {
    NTASI_SIO_KEY_SPACER,
    NTASI_SIO_KEY_SPACER,
    NTASI_SIO_KEY_SPACER,
    0x4D495343u, /* "MISC" */
};

static const uint32_t ntasi_sio_keys_dmashim[5] = {
    0x53535049u, /* "SSPI" */
    0x53554152u, /* "SUAR" */
    0x53415544u, /* "SAUD" */
    0x41444D41u, /* "ADMA" */
    0x41415544u, /* "AAUD" */
};

static const uint32_t ntasi_sio_keys_device_type[8] = {
    0x64535049u, /* "dSPI" */
    0x64554152u, /* "dUAR" */
    0x644D4341u, /* "dMCA" */
    0x64445041u, /* "dDPA" */
    0x6450444Du, /* "dPDM" */
    0x64414C45u, /* "dALE" */
    0x64414D43u, /* "dAMC" */
    0x64415044u, /* "dAPD" */
};

/* sio.c:94-134, verbatim (see apple_sio.h for the field mapping). */
const struct ntasi_sio_copy_rule ntasi_sio_copy_rules[NTASI_SIO_NUM_COPY_RULES] = {
    {
        .prop = "asio-ascwrap-tunables",
        .fw_param = NTASI_SIO_PARAM_TUNABLES,
        .keyed = false,
        .blobsize = 0,
        .nkeys = 0,
        .keys = NULL,
    },
    {
        .prop = NULL,
        .fw_param = NTASI_SIO_PARAM_UNK_000B,
        .keyed = false,
        .blobsize = 0x1b80u,
        .nkeys = 0,
        .keys = NULL,
    },
    {
        .prop = NULL,
        .fw_param = NTASI_SIO_PARAM_PANIC_BUFFER,
        .keyed = false,
        .blobsize = 0x1e000u,
        .nkeys = 0,
        .keys = NULL,
    },
    {
        .prop = NULL,
        .fw_param = NTASI_SIO_PARAM_UNK_030D,
        .keyed = false,
        .blobsize = 0x4000u,
        .nkeys = 0,
        .keys = NULL,
    },
    {
        .prop = "map-range",
        .fw_param = NTASI_SIO_PARAM_MAP_RANGE,
        .keyed = true,
        .blobsize = 16u,
        .nkeys = 4u,
        .keys = ntasi_sio_keys_map_range,
    },
    {
        .prop = "dmashim",
        .fw_param = NTASI_SIO_PARAM_DMASHIM_DATA,
        .keyed = true,
        .blobsize = 32u,
        .nkeys = 5u,
        .keys = ntasi_sio_keys_dmashim,
    },
    {
        .prop = "device-type",
        .fw_param = NTASI_SIO_PARAM_DEVICE_TYPE,
        .keyed = true,
        .blobsize = 8u,
        .nkeys = 8u,
        .keys = ntasi_sio_keys_device_type,
    },
};

uint32_t ntasi_sio_key_encode(const char key[4])
{
    /* sio.c:14 `_SIO_KEY(s)`: ((s)[0]<<24)|(s)[1]<<16)|(s)[2]<<8)|(s)[3].
     * Cast through unsigned char (not the plain `char` sio.c uses) to avoid
     * sign-extending a byte like 0xff before the shift; the resulting u32
     * is identical either way (verified against sio.c's own SPACER key,
     * "\xff\xff\xff\xff" -> 0xFFFFFFFF), but this avoids relying on
     * implementation-defined signed-shift behavior. */
    return ((uint32_t)(unsigned char)key[0] << 24) | ((uint32_t)(unsigned char)key[1] << 16) |
           ((uint32_t)(unsigned char)key[2] << 8) | (uint32_t)(unsigned char)key[3];
}

void ntasi_sio_key_decode(uint32_t key, char out[4])
{
    if (out == NULL)
        return;
    out[0] = (char)(unsigned char)((key >> 24) & 0xFFu);
    out[1] = (char)(unsigned char)((key >> 16) & 0xFFu);
    out[2] = (char)(unsigned char)((key >> 8) & 0xFFu);
    out[3] = (char)(unsigned char)(key & 0xFFu);
}

bool ntasi_sio_key_lookup(const uint32_t *keys, uint32_t nkeys, uint32_t needle, uint32_t *out_index)
{
    if (keys == NULL)
        return false;

    /* sio.c:136-146 find_key_index(): linear scan, first match wins. */
    for (uint32_t i = 0; i < nkeys; i++) {
        if (keys[i] == needle) {
            if (out_index != NULL)
                *out_index = i;
            return true;
        }
    }
    return false;
}

bool ntasi_sio_keyed_len_valid(uint32_t adt_len, uint32_t blobsize)
{
    if (blobsize > UINT32_MAX - 4u)
        return false;
    return (adt_len % (blobsize + 4u)) == 0u;
}

uint32_t ntasi_sio_keyed_record_count(uint32_t adt_len, uint32_t blobsize)
{
    if (!ntasi_sio_keyed_len_valid(adt_len, blobsize))
        return 0u;
    return adt_len / (blobsize + 4u);
}

int ntasi_sio_keyed_slot(const struct ntasi_sio_copy_rule *rule, uint32_t key, uint32_t *out_slot)
{
    uint32_t idx;

    if (rule == NULL || !rule->keyed || rule->keys == NULL)
        return NTASI_SIO_ERR_ARGUMENT;

    /* sio.c:202-208: unknown key is a hard error, not silently dropped. */
    if (!ntasi_sio_key_lookup(rule->keys, rule->nkeys, key, &idx))
        return NTASI_SIO_ERR_UNKNOWN_KEY;

    if (out_slot != NULL)
        *out_slot = idx;
    return NTASI_SIO_OK;
}

bool ntasi_sio_copy_rule_dest_size(const struct ntasi_sio_copy_rule *rule, uint32_t *out_size)
{
    if (rule == NULL || out_size == NULL)
        return false;

    if (rule->prop == NULL) {
        /* Fixed-size blob, no ADT source (sio.c:99-111). */
        *out_size = rule->blobsize;
        return true;
    }

    if (rule->keyed) {
        /* Destination size is the key-catalog size, a compile-time table
         * fact -- independent of the actual ADT property length (sio.c
         * only *validates* the ADT length against it; see
         * ntasi_sio_keyed_len_valid()). */
        *out_size = rule->nkeys * rule->blobsize;
        return true;
    }

    /* rule->prop set, !keyed: only "asio-ascwrap-tunables". Its size *is*
     * the ADT property's length (sio.c:174, `adt_getprop(..., &len)`), a
     * hardware fact this host-side seam does not have. */
    return false;
}

int ntasi_sio_fwparam_encode(uint32_t fw_param, uint64_t iova, uint64_t size,
                             struct ntasi_sio_fwparam out[2])
{
    uint64_t page;

    if (out == NULL)
        return NTASI_SIO_ERR_ARGUMENT;
    if (fw_param == 0xFFFFFFFFu) /* fw_param + 1 (sio.c:68) would overflow */
        return NTASI_SIO_ERR_RANGE;

    /* sio.c:66 `param->value = iova >> 12;` and sio.c:69 `param->value =
     * size;` both implicitly truncate a wider value into `u32 value`
     * (sio.h:15-16) without checking. Reject instead of truncating. */
    page = iova >> NTASI_SIO_FWPARAM_PAGE_SHIFT;
    if (page > 0xFFFFFFFFull)
        return NTASI_SIO_ERR_RANGE;
    if (size > 0xFFFFFFFFull)
        return NTASI_SIO_ERR_RANGE;

    out[0].key = fw_param;
    out[0].value = (uint32_t)page;
    out[1].key = fw_param + 1u;
    out[1].value = (uint32_t)size;
    return NTASI_SIO_OK;
}

int ntasi_sio_fwparam_decode(const struct ntasi_sio_fwparam pair[2], uint32_t *fw_param, uint64_t *iova,
                             uint64_t *size)
{
    if (pair == NULL || fw_param == NULL || iova == NULL || size == NULL)
        return NTASI_SIO_ERR_ARGUMENT;
    if (pair[1].key != pair[0].key + 1u)
        return NTASI_SIO_ERR_ARGUMENT;

    *fw_param = pair[0].key;
    *iova = (uint64_t)pair[0].value << NTASI_SIO_FWPARAM_PAGE_SHIFT;
    *size = pair[1].value;
    return NTASI_SIO_OK;
}

bool ntasi_sio_fwparams_has_room(int num_fwparams)
{
    if (num_fwparams < 0)
        return false;

    /* sio.c:55 add_fwdata(): `if (siodata->num_fwparams + 1 >= MAX_FWPARAMS)
     * return NULL;` i.e. proceed iff num_fwparams + 1 < MAX_FWPARAMS, i.e.
     * (in integer arithmetic) num_fwparams + 2 <= MAX_FWPARAMS. */
    return (uint32_t)num_fwparams + 2u <= NTASI_SIO_MAX_FWPARAMS;
}

int ntasi_sio_place_fwdata(struct ntasi_sio_mapping *mappings, int *num_mappings, uint64_t iova_base,
                           uint64_t size, struct ntasi_sio_place_result *out)
{
    int n;
    bool merged = false;
    uint64_t blob_iova = 0;

    if (mappings == NULL || num_mappings == NULL || out == NULL)
        return NTASI_SIO_ERR_ARGUMENT;
    if (*num_mappings < 0)
        return NTASI_SIO_ERR_ARGUMENT;

    /* sio.c:18-19: this capacity check runs before the merge decision, so a
     * call that would only have merged into the last existing mapping (and
     * so never touches fwdata[num_fwdata]) is still rejected once the count
     * hits MAX_FWDATA. Ported as-is. */
    if ((uint32_t)*num_mappings >= NTASI_SIO_MAX_FWDATA)
        return NTASI_SIO_ERR_CAPACITY;

    n = *num_mappings;

    if (n > 0) {
        struct ntasi_sio_mapping *prev = &mappings[n - 1];

        /* sio.c:24-25 (MERGE_SIO_FWDATA): does 16-KiB-aligning the previous
         * mapping's current size still leave room for `size` more bytes? */
        if (align_up64(prev->size, NTASI_SIO_ALIGN_16K) >= prev->size + size) {
            blob_iova = prev->iova + prev->size; /* sio.c:27 */
            prev->size = align_up64(prev->size + size, NTASI_SIO_ALIGN_4K); /* sio.c:28 */
            merged = true;
        }
    }

    if (!merged) {
        struct ntasi_sio_mapping *m = &mappings[n];

        /* sio.c:33-36. */
        if (n == 0)
            m->iova = iova_base;
        else
            m->iova = align_up64(mappings[n - 1].iova + mappings[n - 1].size, NTASI_SIO_ALIGN_16K);
        m->size = align_up64(size, NTASI_SIO_ALIGN_4K); /* sio.c:37 */
        blob_iova = m->iova;
        n++;
    }

    *num_mappings = n;
    out->blob_iova = blob_iova;
    out->merged = merged;
    return NTASI_SIO_OK;
}

void ntasi_sio_mapping_fixup(struct ntasi_sio_mapping *mappings, int num_mappings)
{
    int i;

    if (mappings == NULL)
        return;

    /* sio.c:45-51 mapping_fixup(). */
    for (i = 0; i < num_mappings; i++)
        mappings[i].size = align_up64(mappings[i].size, NTASI_SIO_ALIGN_16K);
}

/* -- Protocol 10 table staging (matching aura/src/sio.c) ----------------- */

#include <string.h>

static const uint32_t ntasi_sio_keys_dmashim_v10[6] = {
    0x53535049u, /* "SSPI" */
    0x53554152u, /* "SUAR" */
    0x53415544u, /* "SAUD" */
    0x41444D41u, /* "ADMA" */
    0x41415544u, /* "AAUD" */
    NTASI_SIO_KEY_SPACER,
};

static const uint32_t ntasi_sio_keys_device_type_v10[9] = {
    0x64535049u, /* "dSPI" */
    0x64554152u, /* "dUAR" */
    0x644D4341u, /* "dMCA" */
    0x64445041u, /* "dDPA" */
    0x6450444Du, /* "dPDM" */
    0x64414C45u, /* "dALE" */
    0x64414D43u, /* "dAMC" */
    0x64415044u, /* "dAPD" */
    NTASI_SIO_KEY_SPACER,
};

struct ntasi_sio_rule_ext {
    uint32_t blob_id; /* 0=fixed, 1=tunables, 2=map_range, 3=dmashim, 4=device_type */
    uint32_t fw_param;
    bool keyed;
    uint32_t blobsize;
    bool irq;
    bool irq_present;
    uint32_t nkeys;
    const uint32_t *keys;
};

static const struct ntasi_sio_rule_ext k_rules_v9[7] = {
    { 1u, NTASI_SIO_PARAM_TUNABLES,     false, 0u,       false, false, 0u, NULL },
    { 0u, NTASI_SIO_PARAM_UNK_000B,     false, 0x1b80u,  false, false, 0u, NULL },
    { 0u, NTASI_SIO_PARAM_PANIC_BUFFER, false, 0x1e000u, false, false, 0u, NULL },
    { 0u, NTASI_SIO_PARAM_UNK_030D,     false, 0x4000u,  false, false, 0u, NULL },
    { 2u, NTASI_SIO_PARAM_MAP_RANGE,    true,  16u,      false, false, 4u, ntasi_sio_keys_map_range },
    { 3u, NTASI_SIO_PARAM_DMASHIM_DATA, true,  32u,      false, false, 5u, ntasi_sio_keys_dmashim },
    { 4u, NTASI_SIO_PARAM_DEVICE_TYPE,  true,  8u,       false, false, 8u, ntasi_sio_keys_device_type },
};

static const struct ntasi_sio_rule_ext k_rules_v10[7] = {
    { 1u, NTASI_SIO_PARAM_TUNABLES,     false, 0u,       false, false, 0u, NULL },
    { 0u, NTASI_SIO_PARAM_UNK_000B,     false, 0x1b80u,  false, false, 0u, NULL },
    { 0u, NTASI_SIO_PARAM_PANIC_BUFFER, false, 0x1e000u, false, false, 0u, NULL },
    { 0u, NTASI_SIO_PARAM_UNK_030D,     false, 0x4000u,  false, false, 0u, NULL },
    { 2u, NTASI_SIO_PARAM_MAP_RANGE,    true,  16u,      false, false, 4u, ntasi_sio_keys_map_range },
    { 3u, NTASI_SIO_PARAM_DMASHIM_DATA, true,  32u,      true,  false, 6u, ntasi_sio_keys_dmashim_v10 },
    { 4u, NTASI_SIO_PARAM_DEVICE_TYPE,  true,  8u,       false, false, 9u, ntasi_sio_keys_device_type_v10 },
};

static const struct ntasi_sio_rule_ext k_rules_t6041[6] = {
    { 1u, NTASI_SIO_PARAM_TUNABLES,     false, 0u,       false, false, 0u, NULL },
    { 0u, NTASI_SIO_PARAM_PANIC_BUFFER, false, 0x1e000u, false, false, 0u, NULL },
    { 0u, NTASI_SIO_PARAM_UNK_030D,     false, 0x4000u,  false, false, 0u, NULL },
    { 2u, NTASI_SIO_PARAM_MAP_RANGE,    true,  16u,      false, false, 4u, ntasi_sio_keys_map_range },
    { 3u, NTASI_SIO_PARAM_DMASHIM_DATA, true,  32u,      true,  true,  6u, ntasi_sio_keys_dmashim_v10 },
    { 4u, NTASI_SIO_PARAM_DEVICE_TYPE,  true,  8u,       false, false, 9u, ntasi_sio_keys_device_type_v10 },
};

static uint32_t sio_rd32_le(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void sio_wr32_le(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
    p[2] = (uint8_t)((v >> 16) & 0xffu);
    p[3] = (uint8_t)((v >> 24) & 0xffu);
}

int ntasi_sio_build_fwdata(enum ntasi_sio_fw_layout layout,
                           uint64_t iova_base,
                           const struct ntasi_sio_adt_blobs *blobs,
                           uint8_t *stage_buf,
                           size_t stage_cap,
                           struct ntasi_sio_staged_fwdata *out)
{
    const struct ntasi_sio_rule_ext *rules;
    uint32_t nrules;
    struct ntasi_sio_mapping mappings[NTASI_SIO_MAX_FWDATA];
    size_t region_buf_off[NTASI_SIO_MAX_FWDATA];
    int num_mappings = 0;
    uint32_t num_params = 0u;
    size_t next_buf_off = 0u;

    if (blobs == NULL || out == NULL)
        return NTASI_SIO_ERR_ARGUMENT;

    switch (layout) {
    case NTASI_SIO_LAYOUT_V9:
        rules = k_rules_v9;
        nrules = 7u;
        break;
    case NTASI_SIO_LAYOUT_T6030_V10:
        rules = k_rules_v10;
        nrules = 7u;
        break;
    case NTASI_SIO_LAYOUT_T6041_V10:
        rules = k_rules_t6041;
        nrules = 6u;
        break;
    default:
        return NTASI_SIO_ERR_ARGUMENT;
    }

    memset(out, 0, sizeof(*out));
    memset(mappings, 0, sizeof(mappings));
    memset(region_buf_off, 0, sizeof(region_buf_off));

    for (uint32_t r = 0u; r < nrules; ++r) {
        const struct ntasi_sio_rule_ext *rule = &rules[r];
        const uint8_t *adt_data = NULL;
        uint32_t adt_len = 0u;
        uint32_t dest_size = 0u;
        uint32_t stride = 0u;
        struct ntasi_sio_place_result placed;
        int prev_count;
        int rc;
        size_t dest_buf_off;

        if (rule->blob_id == 0u) {
            dest_size = rule->blobsize;
        } else {
            switch (rule->blob_id) {
            case 1u: adt_data = blobs->tunables;    adt_len = blobs->tunables_len;    break;
            case 2u: adt_data = blobs->map_range;   adt_len = blobs->map_range_len;   break;
            case 3u: adt_data = blobs->dmashim;     adt_len = blobs->dmashim_len;     break;
            case 4u: adt_data = blobs->device_type; adt_len = blobs->device_type_len; break;
            default: return NTASI_SIO_ERR_ARGUMENT;
            }
            if (!rule->keyed) {
                if (adt_len == 0u)
                    continue;
                if (adt_data == NULL)
                    return NTASI_SIO_ERR_ARGUMENT;
                dest_size = adt_len;
            } else {
                if (adt_data == NULL || !ntasi_sio_keyed_len_valid(adt_len, rule->blobsize))
                    return NTASI_SIO_ERR_LENGTH;
                stride = rule->blobsize + (rule->irq ? 4u : 0u);
                dest_size = rule->nkeys * stride;
            }
        }

        if (!ntasi_sio_fwparams_has_room((int)num_params))
            return NTASI_SIO_ERR_CAPACITY;

        prev_count = num_mappings;
        rc = ntasi_sio_place_fwdata(mappings, &num_mappings, iova_base, dest_size, &placed);
        if (rc != NTASI_SIO_OK)
            return rc;

        if (num_mappings > prev_count) {
            int idx = num_mappings - 1;
            size_t aligned_sz = (size_t)align_up64(mappings[idx].size, NTASI_SIO_ALIGN_16K);
            region_buf_off[idx] = next_buf_off;
            next_buf_off += aligned_sz;
            if (stage_buf != NULL) {
                if (next_buf_off > stage_cap)
                    return NTASI_SIO_ERR_RANGE;
                memset(stage_buf + region_buf_off[idx], 0, aligned_sz);
            }
            dest_buf_off = region_buf_off[idx];
        } else {
            int idx = num_mappings - 1;
            size_t delta = (size_t)(placed.blob_iova - mappings[idx].iova);
            dest_buf_off = region_buf_off[idx] + delta;
        }

        rc = ntasi_sio_fwparam_encode(rule->fw_param, placed.blob_iova, dest_size,
                                      &out->params[num_params]);
        if (rc != NTASI_SIO_OK)
            return rc;
        num_params += 2u;

        if (stage_buf == NULL) {
            /* Validate keys even in size-probe mode. */
            if (rule->keyed) {
                for (uint32_t off = 0u; off + rule->blobsize + 4u <= adt_len; off += rule->blobsize + 4u) {
                    uint32_t key = sio_rd32_le(adt_data + off);
                    uint32_t slot = 0u;
                    if (!ntasi_sio_key_lookup(rule->keys, rule->nkeys, key, &slot))
                        return NTASI_SIO_ERR_UNKNOWN_KEY;
                }
            }
            continue;
        }

        if (dest_buf_off + dest_size > stage_cap)
            return NTASI_SIO_ERR_RANGE;

        if (rule->blob_id != 0u && !rule->keyed) {
            memcpy(stage_buf + dest_buf_off, adt_data, adt_len);
        } else if (rule->keyed) {
            uint8_t *dst = stage_buf + dest_buf_off;
            if (rule->irq && !rule->irq_present) {
                for (uint32_t k = 0u; k < rule->nkeys; ++k)
                    sio_wr32_le(dst + (size_t)k * stride + rule->blobsize, 0xFFFFFFFFu);
            }
            for (uint32_t off = 0u; off + rule->blobsize + 4u <= adt_len; off += rule->blobsize + 4u) {
                uint32_t key = sio_rd32_le(adt_data + off);
                uint32_t slot = 0u;
                if (!ntasi_sio_key_lookup(rule->keys, rule->nkeys, key, &slot))
                    return NTASI_SIO_ERR_UNKNOWN_KEY;
                memcpy(dst + (size_t)slot * stride, adt_data + off + 4u, rule->blobsize);
                if (rule->irq && rule->irq_present)
                    sio_wr32_le(dst + (size_t)slot * stride + rule->blobsize, 0xFFFFFFFFu);
            }
        }
    }

    ntasi_sio_mapping_fixup(mappings, num_mappings);

    out->num_regions = (uint32_t)num_mappings;
    for (int i = 0; i < num_mappings; ++i) {
        out->regions[i].iova = mappings[i].iova;
        out->regions[i].size = mappings[i].size;
        out->regions[i].buf_offset = region_buf_off[i];
    }
    out->num_params = num_params;
    out->total_buf_bytes = next_buf_off;
    return NTASI_SIO_OK;
}
