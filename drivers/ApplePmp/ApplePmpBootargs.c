/* SPDX-License-Identifier: MIT */
#include "ApplePmpBootargs.h"

#include <string.h>

#define PMP_FOURCC(a, b, c, d) \
    (((uint32_t)(uint8_t)(a) << 24) | ((uint32_t)(uint8_t)(b) << 16) | \
     ((uint32_t)(uint8_t)(c) << 8)  |  (uint32_t)(uint8_t)(d))

static int hex_nibble(char c)
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F')
        return 10 + (c - 'A');
    return -1;
}

static bool parse_uuid_ascii(const char *s, uint32_t len, uint8_t out[16])
{
    uint32_t oi = 0;
    uint32_t i = 0;
    int hi = -1;

    while (i < len && s[i] != '\0' && oi < 16u) {
        if (s[i] == '-') {
            i++;
            continue;
        }
        int nib = hex_nibble(s[i++]);
        if (nib < 0)
            return false;
        if (hi < 0) {
            hi = nib;
        } else {
            out[oi++] = (uint8_t)((hi << 4) | nib);
            hi = -1;
        }
    }
    return oi == 16u && hi < 0;
}

static uint32_t load_le32(const uint8_t *p)
{
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

struct pmp_patch_kv {
    uint32_t key;
    uint32_t value;
};

static bool find_patch(const struct pmp_patch_kv *kvs, uint32_t count,
                       uint32_t key, uint32_t *val_out)
{
    uint32_t i;

    for (i = 0; i < count; i++) {
        if (kvs[i].key == key) {
            *val_out = kvs[i].value;
            return true;
        }
    }
    return false;
}

int apple_pmp_patch_bootargs(const struct apple_pmp_sram_io *io,
                             uint32_t sram_size,
                             const AURA_PMP_HANDOFF_HEADER *handoff,
                             const void *handoff_blob,
                             bool require_uuid_match,
                             struct apple_pmp_bootargs_scratch *scratch,
                             struct apple_pmp_bootargs_result *out)
{
    struct pmp_patch_kv patches[9];
    uint32_t patch_count = 0;
    uint32_t off;
    uint32_t sz;
    uint32_t pos;
    uint32_t tlv_count = 0;
    uint32_t patched = 0;
    uint8_t *buf;

    if (out != NULL)
        memset(out, 0, sizeof(*out));
    if (scratch == NULL)
        return APPLE_PMP_BOOTARGS_ERR_NOMEM;
    buf = scratch->bytes;
    if (io == NULL || io->read32 == NULL || io->read_bytes == NULL ||
        io->write_bytes == NULL || handoff == NULL || sram_size < 0x1000u)
        return APPLE_PMP_BOOTARGS_ERR_ARGUMENT;

    if ((handoff->Flags & AURA_PMP_FLAG_HAS_BOARD_ID) == 0u ||
        (handoff->Flags & AURA_PMP_FLAG_HAS_DRAM_VENDOR_ID) == 0u)
        return APPLE_PMP_BOOTARGS_ERR_MISSING_ID;

    patches[patch_count++] = (struct pmp_patch_kv){
        PMP_FOURCC('B', 'D', 'I', 'D'), handoff->BoardId
    };
    patches[patch_count++] = (struct pmp_patch_kv){
        PMP_FOURCC('D', 'V', 'I', 'D'), handoff->DramVendorId
    };
    if ((handoff->Flags & AURA_PMP_FLAG_HAS_DRAM_CAPACITY) != 0u) {
        patches[patch_count++] = (struct pmp_patch_kv){
            PMP_FOURCC('D', 'C', 'A', 'P'), handoff->DramCapacity
        };
    }
    if ((handoff->Flags & AURA_PMP_FLAG_HAS_DRAM_CH_DIS) != 0u) {
        patches[patch_count++] = (struct pmp_patch_kv){
            PMP_FOURCC('D', 'C', 'H', 'D'), handoff->DramChannelDisable
        };
    }
    if ((handoff->Flags & AURA_PMP_FLAG_HAS_PMC) != 0u) {
        patches[patch_count++] = (struct pmp_patch_kv){
            PMP_FOURCC('P', 'M', 'C', '_'), handoff->Pmc
        };
    }
    if ((handoff->Flags & AURA_PMP_FLAG_HAS_PMC_MSG_DIS) != 0u) {
        patches[patch_count++] = (struct pmp_patch_kv){
            PMP_FOURCC('P', 'M', 'C', 'X'), handoff->PmcMsgDisabled
        };
    }
    if ((handoff->Flags & AURA_PMP_FLAG_HAS_CHIP_VARIANT) != 0u) {
        patches[patch_count++] = (struct pmp_patch_kv){
            PMP_FOURCC('C', 'V', 'A', 'R'), handoff->SocChipVariant
        };
    }
    if ((handoff->Flags & AURA_PMP_FLAG_HAS_PMC_PMGR) != 0u) {
        patches[patch_count++] = (struct pmp_patch_kv){
            PMP_FOURCC('P', 'M', 'C', 'V'), handoff->PmcPmgr & 1u
        };
        patches[patch_count++] = (struct pmp_patch_kv){
            PMP_FOURCC('P', 'M', 'C', 'B'), (handoff->PmcPmgr >> 3) & 1u
        };
    }

    if (out != NULL) {
        out->sram_version = io->read32(io->ctx, APPLE_PMP_SRAM_VERSION_OFF);
        out->sram_data_start = io->read32(io->ctx, APPLE_PMP_SRAM_DATA_START_OFF);
    }

    /* Check image UUID when available (required on T6041/T8152, diagnostic elsewhere). */
    if (handoff_blob != NULL) {
        uint32_t uuid_prop_len = 0;
        const uint8_t *uuid_prop = AuraPmpFindProp(handoff_blob, "uuid", &uuid_prop_len);
        if (uuid_prop != NULL && uuid_prop_len >= 16u) {
            uint8_t expected[16];
            uint8_t sram_uuid[16];
            uint8_t magic[4];
            bool parsed = false;

            if (uuid_prop_len == 16u) {
                memcpy(expected, uuid_prop, 16u);
                parsed = true;
            } else {
                parsed = parse_uuid_ascii((const char *)uuid_prop, uuid_prop_len, expected);
            }
            if (parsed) {
                io->read_bytes(io->ctx, APPLE_PMP_SRAM_UUID_MAGIC_OFF, magic, 4u);
                io->read_bytes(io->ctx, APPLE_PMP_SRAM_UUID_OFF, sram_uuid, 16u);
                bool magic_ok = (memcmp(magic, "uuid", 4u) == 0);
                bool matched = magic_ok && (memcmp(expected, sram_uuid, 16u) == 0);
                if (out != NULL) {
                    out->uuid_checked = true;
                    out->uuid_matched = matched;
                }
                if (require_uuid_match && !matched)
                    return APPLE_PMP_BOOTARGS_ERR_UUID;
            } else if (require_uuid_match) {
                return APPLE_PMP_BOOTARGS_ERR_UUID;
            }
        } else if (require_uuid_match) {
            return APPLE_PMP_BOOTARGS_ERR_UUID;
        }
    }

    off = io->read32(io->ctx, APPLE_PMP_SRAM_BOOTARGS_OFF);
    sz  = io->read32(io->ctx, APPLE_PMP_SRAM_BOOTARGS_SIZE);
    if (sz == 0u || sz > sizeof(scratch->bytes) ||
        off > sram_size || sz > sram_size - off)
        return APPLE_PMP_BOOTARGS_ERR_BOUNDS;

    io->read_bytes(io->ctx, off, buf, sz);

    /* Pass 1: validate every TLV entry and exact end boundary. */
    pos = 0;
    while (pos < sz) {
        uint32_t key;
        uint32_t len;
        uint32_t val;

        if (sz - pos < 8u)
            return APPLE_PMP_BOOTARGS_ERR_TLV;
        key = load_le32(buf + pos);
        len = load_le32(buf + pos + 4u);
        pos += 8u;
        if (len > sz - pos)
            return APPLE_PMP_BOOTARGS_ERR_TLV;
        if (find_patch(patches, patch_count, key, &val)) {
            if (len == 0u || len > 8u)
                return APPLE_PMP_BOOTARGS_ERR_TLV;
        }
        if (out != NULL && out->tlv_key_count < 16u)
            out->tlv_keys[out->tlv_key_count++] = key;
        pos += len;
        tlv_count++;
    }
    if (pos != sz)
        return APPLE_PMP_BOOTARGS_ERR_TLV;

    /* Pass 2: apply matching patches into local copy, then commit atomically. */
    pos = 0;
    while (pos < sz) {
        uint32_t key = load_le32(buf + pos);
        uint32_t len = load_le32(buf + pos + 4u);
        uint32_t val = 0;
        pos += 8u;
        if (find_patch(patches, patch_count, key, &val)) {
            uint8_t le[8];
            uint32_t b;
            uint64_t v64 = (uint64_t)val;
            for (b = 0; b < 8u; b++)
                le[b] = (uint8_t)((v64 >> (8u * b)) & 0xFFu);
            memcpy(buf + pos, le, len);
            patched++;
        }
        pos += len;
    }

    if (patched > 0u)
        io->write_bytes(io->ctx, off, buf, sz);

    if (out != NULL) {
        out->bootargs_offset = off;
        out->bootargs_size   = sz;
        out->tlv_count       = tlv_count;
        out->patched_count   = patched;
    }
    return APPLE_PMP_BOOTARGS_OK;
}
