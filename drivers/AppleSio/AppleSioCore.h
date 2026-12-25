/* SPDX-License-Identifier: MIT */
#ifndef NTASI_APPLE_SIO_H
#define NTASI_APPLE_SIO_H

/*
 * Apple SIO (peripheral DMA coprocessor) firmware-parameter contract,
 * host-testable seam.
 *
 * Ported from the MIT-licensed m1n1 driver (repos/m1n1/src/sio.c, sio.h).
 * SIO is an RTKit endpoint (see ../apple-rtkit-core), but sio.c itself never
 * builds or parses a single RTKit mailbox message -- it is a bootloader-side
 * ADT->firmware-blob staging step: it walks a fixed table of "copy rules",
 * copies/reorders firmware configuration bytes out of Apple Device Tree (ADT)
 * properties into a small set of page-granular DMA mappings, and emits a
 * flat (key,value) parameter list. m1n1 hands both the mappings and the
 * parameter list to Linux/the OS driver via FDT properties
 * ("sio-firmware-data@...", "apple,sio-firmware-params") -- see
 * repos/m1n1/src/kboot.c:2123-2187 (dt_set_sio_fwdata). The actual RTKit
 * handshake and DMA-descriptor programming that consumes this data live in
 * the OS-side SIO driver (Linux drivers/soc/apple/apple-sio.c), not in
 * sio.c, and are out of scope here -- see README.md.
 *
 * This seam models what sio.c *does* define, verbatim:
 *   - the fw_param ID constants (sio.c:75-81);
 *   - the copy_rules[] table driving which ADT property maps to which
 *     fw_param, at what per-key blob size, with which key catalog
 *     (sio.c:83-134);
 *   - the big-endian 4-character key packing used by the (unused)
 *     SIO_KEY() macro and, reimplemented inline, by find_key_index()
 *     (sio.c:13-14, 136-146);
 *   - the keyed-blob length/record validation and key->slot lookup
 *     (sio.c:188-211);
 *   - the (key,value) firmware-parameter pair encoding add_fwdata() builds
 *     for every blob it places (sio.c:64-70);
 *   - the page-granular bump-allocator/merge placement math
 *     alloc_mapped_data() and mapping_fixup() use to pack firmware blobs
 *     into at most MAX_FWDATA DMA mappings (sio.c:16-51).
 *
 * No MMIO/UEFI/WDK deps; no RTKit transport; no real memory allocation
 * (top_of_memory_alloc/memcpy8/memset64 in sio.c are runtime concerns).
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* -- fw_param IDs, sio.c:75-81, verbatim --------------------------------- */

#define NTASI_SIO_PARAM_UNK_000B     0x000bu
#define NTASI_SIO_PARAM_PANIC_BUFFER 0x000fu
#define NTASI_SIO_PARAM_MAP_RANGE    0x001au
#define NTASI_SIO_PARAM_DEVICE_TYPE  0x001cu
#define NTASI_SIO_PARAM_TUNABLES     0x001eu
#define NTASI_SIO_PARAM_DMASHIM_DATA 0x0022u
#define NTASI_SIO_PARAM_UNK_030D     0x030du

/* -- capacity / placement constants, sio.h:19-20 and sio.c:155 ----------- */

#define NTASI_SIO_MAX_FWDATA          6u  /* sio.h:19 MAX_FWDATA */
#define NTASI_SIO_MAX_FWPARAMS        16u /* sio.h:20 MAX_FWPARAMS */
#define NTASI_SIO_IOVA_BASE_DEFAULT   0x30000ull /* sio.c:155 siodata->iova_base */
#define NTASI_SIO_FWPARAM_PAGE_SHIFT  12u /* sio.c:66 iova >> 12 */
#define NTASI_SIO_ALIGN_4K            0x1000u  /* types.h SZ_4K, used by sio.c ALIGN_UP */
#define NTASI_SIO_ALIGN_16K           0x4000u  /* types.h SZ_16K, used by sio.c ALIGN_UP */

/*
 * SPACER key, sio.c:92 `#define SPACER "\xff\xff\xff\xff"`: a reserved,
 * unmatchable key catalog slot (map-range's key list uses three of these
 * ahead of "MISC" -- sio.c:117 -- so those output slots stay zero-filled
 * unless real hardware ever defines them).
 */
#define NTASI_SIO_KEY_SPACER 0xFFFFFFFFu

enum ntasi_sio_status {
    NTASI_SIO_OK = 0,
    NTASI_SIO_ERR_ARGUMENT = -1,     /* NULL pointer or malformed input */
    NTASI_SIO_ERR_CAPACITY = -2,     /* MAX_FWDATA / MAX_FWPARAMS exceeded */
    NTASI_SIO_ERR_RANGE = -3,        /* value does not fit the u32 field sio.c stores it in */
    NTASI_SIO_ERR_UNKNOWN_KEY = -4,  /* key not present in the rule's key catalog */
    NTASI_SIO_ERR_LENGTH = -5,       /* ADT property length not a multiple of (blobsize + 4) */
};

/* -- (key, value) firmware parameter pair, sio.h:14-17 (struct sio_fwparam) */

struct ntasi_sio_fwparam {
    uint32_t key;
    uint32_t value;
};

/* -- one DMA-mapped firmware-data region, sio.h:8-12 (struct sio_mapping).
 * `phys` is dropped: it is a bootloader physical-allocator handle
 * (top_of_memory_alloc()), not part of the placement contract modeled here. */

struct ntasi_sio_mapping {
    uint64_t iova;
    uint64_t size;
};

/* -- one copy_rules[] entry, sio.c:83-90/94-134 -------------------------- */

struct ntasi_sio_copy_rule {
    const char *prop;      /* ADT property name, or NULL for a fixed-size blob with no ADT source */
    uint32_t fw_param;     /* one of NTASI_SIO_PARAM_* above */
    bool keyed;            /* true: ADT blob is a sequence of (4-byte key, blobsize bytes) records */
    uint32_t blobsize;     /* per-key size (keyed) or the whole blob's fixed size (!prop && !keyed) */
    uint32_t nkeys;        /* number of entries in `keys`; 0 when !keyed */
    const uint32_t *keys;  /* nkeys pre-encoded keys (ntasi_sio_key_encode order); NULL when !keyed */
};

#define NTASI_SIO_NUM_COPY_RULES 7u

/* The copy_rules[] table, sio.c:94-134, verbatim (rule order matches
 * sio.c's array order: tunables, unk_000b, panic_buffer, unk_030d,
 * map-range, dmashim, device-type). */
extern const struct ntasi_sio_copy_rule ntasi_sio_copy_rules[NTASI_SIO_NUM_COPY_RULES];

/* -- 4-character key codec, sio.c:13-14 (SIO_KEY, unused in sio.c itself)
 * and sio.c:141 (the identical packing find_key_index() computes inline for
 * its keylist entries) ------------------------------------------------- */

/*
 * u32 <-> 4-char ASCII key, big-endian: key[0] is the most significant byte
 * (bits[31:24]). `key` need not be NUL-terminated (only 4 bytes are read);
 * `out` receives exactly 4 bytes (no NUL is written). ntasi_sio_key_decode()
 * is the mechanical inverse for tests/debugging; sio.c itself only ever
 * builds keys, never decodes one back to ASCII.
 */
uint32_t ntasi_sio_key_encode(const char key[4]);
void ntasi_sio_key_decode(uint32_t key, char out[4]);

/*
 * Find `needle` in `keys[0..nkeys)`, mirroring find_key_index()'s loop
 * (sio.c:136-146): true and *out_index set on a match, false if absent.
 * sio.c's own caller treats "not found" (there, `key_idx >= nkeys`) as a
 * hard error -- see NTASI_SIO_ERR_UNKNOWN_KEY below.
 */
bool ntasi_sio_key_lookup(const uint32_t *keys, uint32_t nkeys, uint32_t needle, uint32_t *out_index);

/* -- keyed-blob validation, sio.c:188-211 --------------------------------- */

/*
 * True iff an ADT property of `adt_len` bytes is a well-formed sequence of
 * (blobsize + 4)-byte records for a keyed copy rule, mirroring sio.c:193-197
 * (`if (len % (rule->blobsize + 4) != 0) { ...error... }`).
 */
bool ntasi_sio_keyed_len_valid(uint32_t adt_len, uint32_t blobsize);

/* Number of (key, blobsize-byte) records in an ADT property of `adt_len`
 * bytes -- the sio.c:199 loop trip count. Caller must check
 * ntasi_sio_keyed_len_valid() first; behavior is undefined otherwise. */
uint32_t ntasi_sio_keyed_record_count(uint32_t adt_len, uint32_t blobsize);

/*
 * Resolve one ADT record's raw key to its destination slot index within a
 * copy rule's key catalog. Mirrors sio.c:201-208: looks `key` up in
 * `rule->keys`, and rejects (NTASI_SIO_ERR_UNKNOWN_KEY) rather than
 * silently dropping or clamping a key absent from the catalog.
 */
int ntasi_sio_keyed_slot(const struct ntasi_sio_copy_rule *rule, uint32_t key, uint32_t *out_slot);

/*
 * Destination blob size sio.c's add_fwdata() would request for `rule`, when
 * that size is knowable without ADT data:
 *   - !rule->prop (fixed blob, e.g. panic buffer): rule->blobsize;
 *   - rule->keyed: rule->nkeys * rule->blobsize (the key catalog size is a
 *     compile-time table property, independent of the actual ADT length --
 *     only validated against it via ntasi_sio_keyed_len_valid());
 *   - rule->prop && !rule->keyed (only "asio-ascwrap-tunables"): unknown
 *     here -- the destination size *is* the ADT property's length, a fact
 *     only available on real hardware. Returns false in that case and
 *     leaves *out_size untouched; true otherwise.
 */
bool ntasi_sio_copy_rule_dest_size(const struct ntasi_sio_copy_rule *rule, uint32_t *out_size);

/* -- firmware-parameter pair encode/decode, sio.c:53-73 (add_fwdata) ----- */

/*
 * Build the two-entry (address, size) parameter pair add_fwdata() appends
 * for one placed blob (sio.c:64-70):
 *   out[0] = { .key = fw_param,     .value = (u32)(iova >> 12) };
 *   out[1] = { .key = fw_param + 1, .value = (u32)size };
 *
 * sio.c stores both `iova >> 12` and `size` into plain `u32 value` fields by
 * implicit truncation -- it never checks they fit. This seam rejects
 * (NTASI_SIO_ERR_RANGE) rather than truncating: (iova >> 12) or size that
 * does not fit a u32, or fw_param == UINT32_MAX (which would overflow the
 * companion "+ 1" size-param key).
 */
int ntasi_sio_fwparam_encode(uint32_t fw_param, uint64_t iova, uint64_t size,
                             struct ntasi_sio_fwparam out[2]);

/*
 * Recover (fw_param, iova, size) from a pair built by
 * ntasi_sio_fwparam_encode() (or, equivalently, read back from the
 * "apple,sio-firmware-params" FDT property m1n1 emits): the shape an OS-side
 * SIO driver consuming that FDT property needs, not one sio.c itself
 * performs (sio.c only ever builds this pair, never decodes it). Rejects
 * a pair whose keys are not consecutive (pair[1].key != pair[0].key + 1).
 */
int ntasi_sio_fwparam_decode(const struct ntasi_sio_fwparam pair[2], uint32_t *fw_param,
                             uint64_t *iova, uint64_t *size);

/*
 * True iff `num_fwparams` more parameter-list entries can still hold one
 * more (address, size) pair, mirroring sio.c:55 add_fwdata()'s guard
 * (`if (siodata->num_fwparams + 1 >= MAX_FWPARAMS) return NULL;`).
 */
bool ntasi_sio_fwparams_has_room(int num_fwparams);

/* -- firmware-data placement, sio.c:16-51 (alloc_mapped_data, mapping_fixup) */

struct ntasi_sio_place_result {
    uint64_t blob_iova; /* IOVA where this blob's bytes begin */
    bool merged;        /* true iff packed into the previous mapping's tail padding */
};

/*
 * Place one `size`-byte firmware blob, mirroring alloc_mapped_data()
 * (sio.c:16-43) with #define MERGE_SIO_FWDATA active (sio.c:11, the default
 * m1n1 builds with):
 *
 *   - if a previous mapping exists and 16-KiB-aligning its current size still
 *     leaves room for `size` more bytes
 *     (ALIGN_UP(prev.size, 16K) >= prev.size + size), the blob is appended
 *     into that slack: blob_iova = prev.iova + prev.size, and
 *     prev.size = ALIGN_UP(prev.size + size, 4K);
 *   - otherwise a new mapping is opened: iova = iova_base for the very first
 *     mapping, else ALIGN_UP(prev.iova + prev.size, 16K); size =
 *     ALIGN_UP(size, 4K).
 *
 * `mappings` is a caller-owned array of capacity >= NTASI_SIO_MAX_FWDATA;
 * `*num_mappings` is the current mapping count (0 initially) and is updated
 * in place. Faithfully reproduces sio.c:18-19's capacity check, which runs
 * *before* the merge decision and so rejects (NTASI_SIO_ERR_CAPACITY) once
 * *num_mappings == NTASI_SIO_MAX_FWDATA even on a call that would only have
 * merged into the last existing mapping (sio.c never opens a new slot in
 * that case, but still bails out before checking).
 */
int ntasi_sio_place_fwdata(struct ntasi_sio_mapping *mappings, int *num_mappings, uint64_t iova_base,
                           uint64_t size, struct ntasi_sio_place_result *out);

/*
 * 16-KiB-align every mapping's size in place, mirroring mapping_fixup()
 * (sio.c:45-51) -- the final pass that widens each placed mapping's
 * (possibly only 4-KiB-aligned, post-merge) size up to a full page-table
 * granule before m1n1 hands the mapping list to the OS via FDT.
 */
void ntasi_sio_mapping_fixup(struct ntasi_sio_mapping *mappings, int num_mappings);

/* -- Protocol 10 (T6030 / high-window T6041+) table staging -------------- */

enum ntasi_sio_fw_layout {
    NTASI_SIO_LAYOUT_V9 = 0,        /* M1/M2 protocol 9: 5x32B dmashim, 8x8B device-type */
    NTASI_SIO_LAYOUT_T6030_V10 = 1, /* T6030 protocol 10: 6x36B dmashim (all ~0u IRQ), 9x8B device-type */
    NTASI_SIO_LAYOUT_T6041_V10 = 2, /* High-window protocol 10: no 0x000b, irq_present only */
};

struct ntasi_sio_adt_blobs {
    const uint8_t *tunables;
    uint32_t tunables_len;
    const uint8_t *map_range;
    uint32_t map_range_len;
    const uint8_t *dmashim;
    uint32_t dmashim_len;
    const uint8_t *device_type;
    uint32_t device_type_len;
};

struct ntasi_sio_staged_region {
    uint64_t iova;
    uint64_t size;       /* 16-KiB-aligned mapped size */
    size_t   buf_offset; /* byte offset inside caller's staging buffer (16-KiB aligned) */
};

struct ntasi_sio_staged_fwdata {
    uint32_t num_regions;
    struct ntasi_sio_staged_region regions[NTASI_SIO_MAX_FWDATA];
    uint32_t num_params;
    struct ntasi_sio_fwparam params[NTASI_SIO_MAX_FWPARAMS];
    size_t   total_buf_bytes;
};

/*
 * Stage SIO firmware boot tables from raw ADT properties into `stage_buf`
 * (must be zeroed or caller-owned; this function zeroes every allocated region).
 * Pass `stage_buf == NULL` to compute exact `out->total_buf_bytes` and region
 * layout without writing table bytes.
 */
int ntasi_sio_build_fwdata(enum ntasi_sio_fw_layout layout,
                           uint64_t iova_base,
                           const struct ntasi_sio_adt_blobs *blobs,
                           uint8_t *stage_buf,
                           size_t stage_cap,
                           struct ntasi_sio_staged_fwdata *out);

#endif
