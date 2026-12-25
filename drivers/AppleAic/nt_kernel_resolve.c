/* SPDX-License-Identifier: MIT */
/*
 * Dynamic ntoskrnl symbol resolution. See nt_kernel_resolve.h for the API and
 * docs/native-aic-kernel-resolution.md for the per-symbol anchors and the
 * measurements that justify each one.
 */

#include "nt_kernel_resolve.h"

#define NTASI_MZ 0x5a4du
#define NTASI_PE 0x00004550u
#define NTASI_MACHINE_ARM64 0xaa64u
#define NTASI_PE32PLUS 0x020bu

#define NTASI_SCN_MEM_EXECUTE 0x20000000u
#define NTASI_SCN_MEM_WRITE 0x80000000u

/* How far into a function the registration gate load may appear. */
#define NTASI_GATE_WINDOW_INSNS 12u
/* How far after an adrp the paired add may appear when the pair is adjacent. */
#define NTASI_PAIR_GAP 1u
/* Prologue signature length used to tell the two gate functions apart. */
#define NTASI_PROLOGUE_BYTES 16u

static uint16_t ntasi_rd16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | (uint16_t)((uint16_t)p[1] << 8));
}

static uint32_t ntasi_rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static uint64_t ntasi_rd64(const uint8_t *p)
{
    return (uint64_t)ntasi_rd32(p) | ((uint64_t)ntasi_rd32(p + 4) << 32);
}

int ntasi_nt_is_adrp(uint32_t insn)
{
    return (insn & 0x9f000000u) == 0x90000000u;
}

/* 64-bit ADD (immediate), shift field zero. */
int ntasi_nt_is_add_imm64(uint32_t insn)
{
    return (insn & 0xffc00000u) == 0x91000000u;
}

int ntasi_nt_is_bl(uint32_t insn)
{
    return (insn & 0xfc000000u) == 0x94000000u;
}

/* LDRB (immediate, unsigned offset). */
static int ntasi_nt_is_ldrb_imm(uint32_t insn)
{
    return (insn & 0xffc00000u) == 0x39400000u;
}

uint32_t ntasi_nt_reg_rd(uint32_t insn)
{
    return insn & 0x1fu;
}

uint32_t ntasi_nt_reg_rn(uint32_t insn)
{
    return (insn >> 5) & 0x1fu;
}

uint32_t ntasi_nt_add_imm12(uint32_t insn)
{
    return (insn >> 10) & 0xfffu;
}

uint32_t ntasi_nt_adrp_target(uint32_t rva, uint32_t insn)
{
    uint32_t immlo = (insn >> 29) & 3u;
    uint32_t immhi = (insn >> 5) & 0x7ffffu;
    uint32_t imm = (immhi << 2) | immlo;
    int32_t signed_imm;

    if ((imm & 0x100000u) != 0u) {
        signed_imm = (int32_t)(imm | 0xffe00000u);
    } else {
        signed_imm = (int32_t)imm;
    }
    return (uint32_t)((rva & ~0xfffu) + ((uint32_t)signed_imm << 12));
}

uint32_t ntasi_nt_bl_target(uint32_t rva, uint32_t insn)
{
    uint32_t imm = insn & 0x03ffffffu;
    int32_t signed_imm;

    if ((imm & 0x02000000u) != 0u) {
        signed_imm = (int32_t)(imm | 0xfc000000u);
    } else {
        signed_imm = (int32_t)imm;
    }
    return (uint32_t)(rva + ((uint32_t)signed_imm * 4u));
}

static int ntasi_name_has_page_prefix(const char *name)
{
    return name[0] == 'P' && name[1] == 'A' && name[2] == 'G' &&
           name[3] == 'E';
}

static int ntasi_name_is_pagelk(const char *name)
{
    return name[0] == 'P' && name[1] == 'A' && name[2] == 'G' &&
           name[3] == 'E' && name[4] == 'L' && name[5] == 'K' &&
           name[6] == '\0';
}

/* Sections that may be scanned without risking a fault at HAL-ext init. */
static int ntasi_section_is_scannable_code(const struct ntasi_nt_section *s)
{
    return s->executable != 0u && s->pageable == 0u && s->size != 0u;
}

static int ntasi_section_is_scannable_data(const struct ntasi_nt_section *s)
{
    return s->executable == 0u && s->writable != 0u && s->pageable == 0u &&
           s->size != 0u;
}

static int ntasi_image_readable(const struct ntasi_nt_image *image,
                                uint32_t rva, uint32_t bytes)
{
    return rva <= image->size && bytes <= image->size - rva;
}

static uint32_t ntasi_image_u32(const struct ntasi_nt_image *image,
                                uint32_t rva)
{
    return ntasi_rd32(image->base + rva);
}

enum ntasi_nt_resolve_status
ntasi_nt_probe_image_header(const uint8_t *candidate, uint32_t available,
                            uint32_t *image_size_out)
{
    uint32_t pe_offset;
    uint32_t size_of_image;

    if (candidate == NULL || image_size_out == NULL) {
        return NTASI_NT_RESOLVE_BAD_ARGUMENT;
    }
    if (available < 0x40u) {
        return NTASI_NT_RESOLVE_TRUNCATED;
    }
    if (ntasi_rd16(candidate) != NTASI_MZ) {
        return NTASI_NT_RESOLVE_NOT_PE;
    }
    pe_offset = ntasi_rd32(candidate + 0x3c);
    if (pe_offset < 0x40u || pe_offset > 0x1000u) {
        return NTASI_NT_RESOLVE_NOT_PE;
    }
    if (available < pe_offset + 0x78u) {
        return NTASI_NT_RESOLVE_TRUNCATED;
    }
    if (ntasi_rd32(candidate + pe_offset) != NTASI_PE) {
        return NTASI_NT_RESOLVE_NOT_PE;
    }
    if (ntasi_rd16(candidate + pe_offset + 4) != NTASI_MACHINE_ARM64) {
        return NTASI_NT_RESOLVE_NOT_PE;
    }
    if (ntasi_rd16(candidate + pe_offset + 24) != NTASI_PE32PLUS) {
        return NTASI_NT_RESOLVE_NOT_PE;
    }
    size_of_image = ntasi_rd32(candidate + pe_offset + 24 + 56);
    if (size_of_image < 0x1000u) {
        return NTASI_NT_RESOLVE_NOT_PE;
    }
    *image_size_out = size_of_image;
    return NTASI_NT_RESOLVE_OK;
}

enum ntasi_nt_resolve_status
ntasi_nt_image_parse(const uint8_t *base, uint32_t size, uint64_t base_va,
                     struct ntasi_nt_image *out)
{
    enum ntasi_nt_resolve_status status;
    uint32_t pe_offset;
    uint32_t opt;
    uint32_t opt_size;
    uint32_t section_count;
    uint32_t table;
    uint32_t index;
    uint32_t image_size;

    if (base == NULL || out == NULL) {
        return NTASI_NT_RESOLVE_BAD_ARGUMENT;
    }
    status = ntasi_nt_probe_image_header(base, size, &image_size);
    if (status != NTASI_NT_RESOLVE_OK) {
        return status;
    }

    for (index = 0; index < sizeof(*out); ++index) {
        ((uint8_t *)out)[index] = 0;
    }
    out->base = base;
    out->size = size;
    out->base_va = base_va;
    out->image_size = image_size;

    pe_offset = ntasi_rd32(base + 0x3c);
    opt = pe_offset + 24u;
    opt_size = ntasi_rd16(base + pe_offset + 20);
    section_count = ntasi_rd16(base + pe_offset + 6);
    out->timestamp = ntasi_rd32(base + pe_offset + 8);
    out->checksum = ntasi_rd32(base + opt + 64);

    /* Data directory 0 is exports, 3 is the exception (.pdata) table. */
    if (opt_size < 0x70u + 8u * 4u) {
        return NTASI_NT_RESOLVE_TRUNCATED;
    }
    out->export_rva = ntasi_rd32(base + opt + 112);
    out->export_size = ntasi_rd32(base + opt + 116);
    out->pdata_rva = ntasi_rd32(base + opt + 112 + 3 * 8);
    out->pdata_size = ntasi_rd32(base + opt + 112 + 3 * 8 + 4);

    if (section_count > NTASI_NT_MAX_SECTIONS) {
        return NTASI_NT_RESOLVE_TOO_MANY_SECTIONS;
    }
    table = opt + opt_size;
    if (size < table || (size - table) / 40u < section_count) {
        return NTASI_NT_RESOLVE_TRUNCATED;
    }
    for (index = 0; index < section_count; ++index) {
        const uint8_t *entry = base + table + index * 40u;
        struct ntasi_nt_section *s = &out->sections[index];
        uint32_t virtual_size = ntasi_rd32(entry + 8);
        uint32_t raw_size = ntasi_rd32(entry + 16);
        uint32_t characteristics = ntasi_rd32(entry + 36);
        uint32_t n;

        for (n = 0; n < 8u; ++n) {
            s->name[n] = (char)entry[n];
        }
        s->name[8] = '\0';
        s->rva = ntasi_rd32(entry + 12);
        /*
         * Scan the bytes the file actually supplies. VirtualSize can exceed
         * SizeOfRawData for bss-style tails that hold no instructions, and in
         * a host view those bytes are zero-filled rather than present.
         */
        s->size = raw_size < virtual_size ? raw_size : virtual_size;
        s->virtual_size = virtual_size;
        if (s->size != 0u && !ntasi_image_readable(out, s->rva, s->size)) {
            return NTASI_NT_RESOLVE_TRUNCATED;
        }
        s->executable = (characteristics & NTASI_SCN_MEM_EXECUTE) != 0u;
        s->writable = (characteristics & NTASI_SCN_MEM_WRITE) != 0u;
        s->pageable = ntasi_name_has_page_prefix(s->name) &&
                      !ntasi_name_is_pagelk(s->name);
    }
    out->section_count = section_count;
    return NTASI_NT_RESOLVE_OK;
}

enum ntasi_nt_resolve_status
ntasi_nt_resolve_export(const struct ntasi_nt_image *image, const char *name,
                        uint32_t *rva_out)
{
    uint32_t name_count;
    uint32_t functions;
    uint32_t names;
    uint32_t ordinals;
    uint32_t index;

    if (image == NULL || name == NULL || rva_out == NULL) {
        return NTASI_NT_RESOLVE_BAD_ARGUMENT;
    }
    if (image->export_rva == 0u ||
        !ntasi_image_readable(image, image->export_rva, 40u)) {
        return NTASI_NT_RESOLVE_NO_EXPORT;
    }
    name_count = ntasi_image_u32(image, image->export_rva + 24u);
    functions = ntasi_image_u32(image, image->export_rva + 28u);
    names = ntasi_image_u32(image, image->export_rva + 32u);
    ordinals = ntasi_image_u32(image, image->export_rva + 36u);
    if (name_count == 0u || name_count > 0x100000u) {
        return NTASI_NT_RESOLVE_NO_EXPORT;
    }
    if (!ntasi_image_readable(image, names, name_count * 4u) ||
        !ntasi_image_readable(image, ordinals, name_count * 2u)) {
        return NTASI_NT_RESOLVE_NO_EXPORT;
    }

    for (index = 0; index < name_count; ++index) {
        uint32_t name_rva = ntasi_image_u32(image, names + index * 4u);
        uint32_t cursor = 0;
        uint32_t ordinal;
        uint32_t function_rva;

        if (!ntasi_image_readable(image, name_rva, 1u)) {
            continue;
        }
        while (name[cursor] != '\0') {
            if (!ntasi_image_readable(image, name_rva + cursor, 1u) ||
                image->base[name_rva + cursor] != (uint8_t)name[cursor]) {
                break;
            }
            ++cursor;
        }
        if (name[cursor] != '\0' ||
            !ntasi_image_readable(image, name_rva + cursor, 1u) ||
            image->base[name_rva + cursor] != 0u) {
            continue;
        }
        ordinal = (uint32_t)ntasi_rd16(image->base + ordinals + index * 2u);
        if (!ntasi_image_readable(image, functions + ordinal * 4u, 4u)) {
            return NTASI_NT_RESOLVE_NO_EXPORT;
        }
        function_rva = ntasi_image_u32(image, functions + ordinal * 4u);
        if (function_rva == 0u) {
            return NTASI_NT_RESOLVE_NO_EXPORT;
        }
        /*
         * A forwarder points inside the export directory rather than at code.
         * Nothing this resolver wants is ever forwarded, so refuse instead of
         * handing back a string address.
         */
        if (function_rva >= image->export_rva &&
            function_rva < image->export_rva + image->export_size) {
            return NTASI_NT_RESOLVE_NO_EXPORT;
        }
        *rva_out = function_rva;
        return NTASI_NT_RESOLVE_OK;
    }
    return NTASI_NT_RESOLVE_NOT_FOUND;
}

/*
 * Record a match, collapsing duplicates of the same answer and flagging any
 * genuine second candidate. Returns non-zero once the result is ambiguous.
 */
struct ntasi_unique {
    uint32_t value;
    uint32_t count;
};

static void ntasi_unique_add(struct ntasi_unique *u, uint32_t value)
{
    if (u->count != 0u && u->value == value) {
        return;
    }
    u->value = value;
    ++u->count;
}

static enum ntasi_nt_resolve_status
ntasi_unique_take(const struct ntasi_unique *u, uint32_t *out)
{
    if (u->count == 0u) {
        return NTASI_NT_RESOLVE_NOT_FOUND;
    }
    if (u->count > 1u) {
        return NTASI_NT_RESOLVE_AMBIGUOUS;
    }
    *out = u->value;
    return NTASI_NT_RESOLVE_OK;
}

enum ntasi_nt_resolve_status
ntasi_nt_resolve_adrp_add_site(const struct ntasi_nt_image *image,
                               uint32_t target_rva, uint32_t required_rd,
                               struct ntasi_nt_hook_site *out)
{
    struct ntasi_unique found = {0, 0};
    uint32_t section;

    if (image == NULL || out == NULL) {
        return NTASI_NT_RESOLVE_BAD_ARGUMENT;
    }
    for (section = 0; section < image->section_count; ++section) {
        const struct ntasi_nt_section *s = &image->sections[section];
        uint32_t rva;
        uint32_t end;

        if (!ntasi_section_is_scannable_code(s)) {
            continue;
        }
        if (s->size < 8u) {
            continue;
        }
        end = s->rva + s->size - 8u;
        for (rva = s->rva; rva <= end; rva += 4u) {
            uint32_t adrp = ntasi_image_u32(image, rva);
            uint32_t add;
            uint32_t page;

            if (!ntasi_nt_is_adrp(adrp)) {
                continue;
            }
            add = ntasi_image_u32(image, rva + 4u * NTASI_PAIR_GAP);
            if (!ntasi_nt_is_add_imm64(add)) {
                continue;
            }
            if (ntasi_nt_reg_rn(add) != ntasi_nt_reg_rd(adrp)) {
                continue;
            }
            if (ntasi_nt_reg_rd(add) != required_rd) {
                continue;
            }
            page = ntasi_nt_adrp_target(rva, adrp);
            if (page + ntasi_nt_add_imm12(add) != target_rva) {
                continue;
            }
            ntasi_unique_add(&found, rva);
        }
    }
    {
        uint32_t rva = 0;
        enum ntasi_nt_resolve_status status = ntasi_unique_take(&found, &rva);

        if (status != NTASI_NT_RESOLVE_OK) {
            return status;
        }
        out->rva = rva;
        out->insn0 = ntasi_image_u32(image, rva);
        out->insn1 = ntasi_image_u32(image, rva + 4u);
    }
    return NTASI_NT_RESOLVE_OK;
}

enum ntasi_nt_resolve_status
ntasi_nt_resolve_bl_site(const struct ntasi_nt_image *image,
                         uint32_t target_rva, uint32_t *rva_out,
                         uint32_t *insn_out)
{
    struct ntasi_unique found = {0, 0};
    uint32_t section;
    enum ntasi_nt_resolve_status status;
    uint32_t rva = 0;

    if (image == NULL || rva_out == NULL || insn_out == NULL) {
        return NTASI_NT_RESOLVE_BAD_ARGUMENT;
    }
    for (section = 0; section < image->section_count; ++section) {
        const struct ntasi_nt_section *s = &image->sections[section];
        uint32_t cursor;
        uint32_t end;

        if (!ntasi_section_is_scannable_code(s) || s->size < 4u) {
            continue;
        }
        end = s->rva + s->size - 4u;
        for (cursor = s->rva; cursor <= end; cursor += 4u) {
            uint32_t insn = ntasi_image_u32(image, cursor);

            if (!ntasi_nt_is_bl(insn)) {
                continue;
            }
            if (ntasi_nt_bl_target(cursor, insn) != target_rva) {
                continue;
            }
            ntasi_unique_add(&found, cursor);
        }
    }
    status = ntasi_unique_take(&found, &rva);
    if (status != NTASI_NT_RESOLVE_OK) {
        return status;
    }
    *rva_out = rva;
    *insn_out = ntasi_image_u32(image, rva);
    return NTASI_NT_RESOLVE_OK;
}

enum ntasi_nt_resolve_status
ntasi_nt_resolve_data_pointer_slot(const struct ntasi_nt_image *image,
                                   uint64_t value, uint32_t list_head_rva,
                                   uint32_t *rva_out)
{
    struct ntasi_unique found = {0, 0};
    uint32_t section;

    if (image == NULL || rva_out == NULL) {
        return NTASI_NT_RESOLVE_BAD_ARGUMENT;
    }
    if (value == 0u) {
        /* A zero slot is never identifying: the image is full of them. */
        return NTASI_NT_RESOLVE_BAD_ARGUMENT;
    }
    for (section = 0; section < image->section_count; ++section) {
        const struct ntasi_nt_section *s = &image->sections[section];
        uint32_t rva;
        uint32_t end;

        if (!ntasi_section_is_scannable_data(s) || s->virtual_size < 8u) {
            continue;
        }
        /*
         * The whole mapped section, not just its file-backed part: both
         * wanted globals are zero-initialised and live in the tail (MEASURED
         * on 26100.10248: .data has 0x10200 bytes on disk, the controller
         * slot is at +0x10638).
         */
        if (!ntasi_image_readable(image, s->rva, s->virtual_size)) {
            return NTASI_NT_RESOLVE_TRUNCATED;
        }
        rva = (s->rva + 7u) & ~7u;
        end = s->rva + s->virtual_size - 8u;
        for (; rva <= end; rva += 8u) {
            if (rva == list_head_rva || rva == list_head_rva + 8u) {
                continue;
            }
            if (ntasi_rd64(image->base + rva) == value) {
                ntasi_unique_add(&found, rva);
            }
        }
    }
    return ntasi_unique_take(&found, rva_out);
}

/*
 * Does `rva` start a function that begins with `prologue`? The caller has
 * already established that rva is a .pdata function start.
 */
static int ntasi_prologue_matches(const struct ntasi_nt_image *image,
                                  uint32_t rva, const uint8_t *prologue)
{
    uint32_t index;

    if (!ntasi_image_readable(image, rva, NTASI_PROLOGUE_BYTES)) {
        return 0;
    }
    for (index = 0; index < NTASI_PROLOGUE_BYTES; ++index) {
        if (image->base[rva + index] != prologue[index]) {
            return 0;
        }
    }
    return 1;
}

/*
 * The single writable-data byte this function loads with adrp+ldrb inside its
 * first NTASI_GATE_WINDOW_INSNS instructions, or 0 if it loads none or more
 * than one.
 */
static uint32_t ntasi_early_gate_byte(const struct ntasi_nt_image *image,
                                      uint32_t function_rva)
{
    struct ntasi_unique found = {0, 0};
    uint32_t offset;
    uint32_t value = 0;

    for (offset = 0; offset < NTASI_GATE_WINDOW_INSNS * 4u; offset += 4u) {
        uint32_t rva = function_rva + offset;
        uint32_t adrp;
        uint32_t page;
        uint32_t gap;

        if (!ntasi_image_readable(image, rva, 4u)) {
            break;
        }
        adrp = ntasi_image_u32(image, rva);
        if (!ntasi_nt_is_adrp(adrp)) {
            continue;
        }
        page = ntasi_nt_adrp_target(rva, adrp);
        for (gap = 1u; gap <= 3u; ++gap) {
            uint32_t next_rva = rva + gap * 4u;
            uint32_t ldrb;
            uint32_t target;
            uint32_t section;

            if (!ntasi_image_readable(image, next_rva, 4u)) {
                break;
            }
            ldrb = ntasi_image_u32(image, next_rva);
            if (!ntasi_nt_is_ldrb_imm(ldrb) ||
                ntasi_nt_reg_rn(ldrb) != ntasi_nt_reg_rd(adrp)) {
                continue;
            }
            target = page + ntasi_nt_add_imm12(ldrb);
            for (section = 0; section < image->section_count; ++section) {
                const struct ntasi_nt_section *s = &image->sections[section];

                if (!ntasi_section_is_scannable_data(s)) {
                    continue;
                }
                if (target >= s->rva && target < s->rva + s->size) {
                    ntasi_unique_add(&found, target);
                    break;
                }
            }
            break;
        }
    }
    if (ntasi_unique_take(&found, &value) != NTASI_NT_RESOLVE_OK) {
        return 0;
    }
    return value;
}

/*
 * PSCI start shape, immediates masked out:
 *   pacibsp ; stp x29,x30,[sp,#-0x10]! ; mov x29,sp ;
 *   adrp x8,P ; ldr w8,[x8,#imm] ; tbnz w8,#0,label
 */
static int ntasi_psci_shape_matches(const struct ntasi_nt_image *image,
                                    uint32_t rva)
{
    uint32_t adrp;
    uint32_t ldr;
    uint32_t tbnz;

    if (!ntasi_image_readable(image, rva, 24u)) {
        return 0;
    }
    if (ntasi_image_u32(image, rva) != 0xd503237fu) {
        return 0;
    }
    if (ntasi_image_u32(image, rva + 4u) != 0xa9bf7bfdu) {
        return 0;
    }
    if (ntasi_image_u32(image, rva + 8u) != 0x910003fdu) {
        return 0;
    }
    adrp = ntasi_image_u32(image, rva + 12u);
    if (!ntasi_nt_is_adrp(adrp) || ntasi_nt_reg_rd(adrp) != 8u) {
        return 0;
    }
    ldr = ntasi_image_u32(image, rva + 16u);
    if ((ldr & 0xffc00000u) != 0xb9400000u || ntasi_nt_reg_rn(ldr) != 8u ||
        ntasi_nt_reg_rd(ldr) != 8u) {
        return 0;
    }
    tbnz = ntasi_image_u32(image, rva + 20u);
    if ((tbnz & 0xfff8001fu) != 0x37000008u) {
        return 0;
    }
    return 1;
}

/*
 * Walk every .pdata function start once, applying the caller's visitor. The
 * exception table is the only build-independent list of function boundaries.
 */
typedef void (*ntasi_function_visitor)(const struct ntasi_nt_image *image,
                                       uint32_t function_rva,
                                       uint32_t function_end, void *context);

static enum ntasi_nt_resolve_status
ntasi_for_each_function(const struct ntasi_nt_image *image,
                        ntasi_function_visitor visit, void *context)
{
    uint32_t entries;
    uint32_t index;

    if (image->pdata_rva == 0u || image->pdata_size < 8u ||
        !ntasi_image_readable(image, image->pdata_rva, image->pdata_size)) {
        return NTASI_NT_RESOLVE_NOT_FOUND;
    }
    entries = image->pdata_size / 8u;
    for (index = 0; index < entries; ++index) {
        uint32_t begin =
            ntasi_image_u32(image, image->pdata_rva + index * 8u);
        uint32_t end = 0;
        uint32_t section;

        if (begin == 0u) {
            continue;
        }
        for (section = 0; section < image->section_count; ++section) {
            const struct ntasi_nt_section *s = &image->sections[section];

            if (!ntasi_section_is_scannable_code(s)) {
                continue;
            }
            if (begin >= s->rva && begin < s->rva + s->size) {
                end = s->rva + s->size;
                break;
            }
        }
        if (end == 0u) {
            continue;
        }
        /*
         * The exception table is sorted by address, so the next distinct
         * entry bounds this function. Without that bound a scan for a call
         * would find calls belonging to every later function too.
         */
        {
            uint32_t next = index + 1u;

            while (next < entries) {
                uint32_t candidate =
                    ntasi_image_u32(image, image->pdata_rva + next * 8u);

                if (candidate > begin) {
                    if (candidate < end) {
                        end = candidate;
                    }
                    break;
                }
                ++next;
            }
        }
        visit(image, begin, end, context);
    }
    return NTASI_NT_RESOLVE_OK;
}

struct ntasi_gate_collect {
    const uint8_t *controller_prologue;
    const uint8_t *line_prologue;
    /*
     * Each distinct gate byte seen, with how many controller-shaped and
     * line-shaped functions load it. A build only ever produces a handful.
     */
#define NTASI_GATE_MAX_CANDIDATES 32u
    uint32_t gate[NTASI_GATE_MAX_CANDIDATES];
    uint32_t controller_hits[NTASI_GATE_MAX_CANDIDATES];
    uint32_t line_hits[NTASI_GATE_MAX_CANDIDATES];
    uint32_t controller_rva[NTASI_GATE_MAX_CANDIDATES];
    uint32_t line_rva[NTASI_GATE_MAX_CANDIDATES];
    uint32_t count;
    int overflow;
};

static void ntasi_collect_visit(const struct ntasi_nt_image *image,
                                uint32_t function_rva, uint32_t function_end,
                                void *context)
{
    struct ntasi_gate_collect *collect = (struct ntasi_gate_collect *)context;
    int is_controller = ntasi_prologue_matches(
        image, function_rva, collect->controller_prologue);
    int is_line =
        ntasi_prologue_matches(image, function_rva, collect->line_prologue);
    uint32_t gate;
    uint32_t index;

    (void)function_end;
    if (!is_controller && !is_line) {
        return;
    }
    gate = ntasi_early_gate_byte(image, function_rva);
    if (gate == 0u) {
        return;
    }
    for (index = 0; index < collect->count; ++index) {
        if (collect->gate[index] == gate) {
            break;
        }
    }
    if (index == collect->count) {
        if (collect->count == NTASI_GATE_MAX_CANDIDATES) {
            collect->overflow = 1;
            return;
        }
        collect->gate[index] = gate;
        collect->controller_hits[index] = 0;
        collect->line_hits[index] = 0;
        collect->controller_rva[index] = 0;
        collect->line_rva[index] = 0;
        ++collect->count;
    }
    if (is_controller) {
        ++collect->controller_hits[index];
        collect->controller_rva[index] = function_rva;
    }
    if (is_line) {
        ++collect->line_hits[index];
        collect->line_rva[index] = function_rva;
    }
}

struct ntasi_psci_collect {
    struct ntasi_unique found;
};

static void ntasi_psci_visit(const struct ntasi_nt_image *image,
                             uint32_t function_rva, uint32_t function_end,
                             void *context)
{
    struct ntasi_psci_collect *collect = (struct ntasi_psci_collect *)context;
    uint32_t site = 0;
    uint32_t insn = 0;

    (void)function_end;
    if (!ntasi_psci_shape_matches(image, function_rva)) {
        return;
    }
    /*
     * Two functions share the shape; only the real one is ever called. Using
     * "has exactly one call site" as the second half of the constraint keeps
     * this unambiguous without pinning either address.
     */
    if (ntasi_nt_resolve_bl_site(image, function_rva, &site, &insn) !=
        NTASI_NT_RESOLVE_OK) {
        return;
    }
    ntasi_unique_add(&collect->found, function_rva);
}

/*
 * INTERRUPT_INITIALIZATION_BLOCK offsets, relative to the block the caller
 * passes to HalpInterruptRegisterController. Header +0x00 Version, +0x04
 * TableSize, +0x08 FunctionTable[26]. InitializeLocalUnit is entry 0 and
 * SetLineState entry 10; KnownType and Capabilities follow the table. These
 * are the same private ABI offsets drivers/AicHal already depends on.
 */
#define NTASI_BLOCK_INITIALIZE_LOCAL 0x08u
#define NTASI_BLOCK_SET_LINE_STATE 0x58u
#define NTASI_BLOCK_KNOWN_TYPE 0xe4u
#define NTASI_BLOCK_CAPABILITIES 0xecu
/* KnownType the inbox GICv3 template publishes. */
#define NTASI_GIC3_KNOWN_TYPE 5u
/* How far back from the call the block pointer setup may sit. */
#define NTASI_BLOCK_SETUP_LOOKBACK 16u
/* How far after a materialisation its store may sit. */
#define NTASI_STORE_LOOKAHEAD 10u

/* STP Xt, Xt2, [sp, #imm]: signed 7-bit offset scaled by 8. */
static int ntasi_stp_sp_offset(uint32_t insn, int32_t *offset)
{
    int32_t imm7;

    if ((insn & 0xffc00000u) != 0xa9000000u) {
        return 0;
    }
    if (ntasi_nt_reg_rn(insn) != 31u) {
        return 0;
    }
    imm7 = (int32_t)((insn >> 15) & 0x7fu);
    if ((imm7 & 0x40) != 0) {
        imm7 -= 0x80;
    }
    *offset = imm7 * 8;
    return 1;
}

/* STR Xt, [sp, #imm]: unsigned 12-bit offset scaled by 8. */
static int ntasi_str_sp_offset(uint32_t insn, uint32_t *offset)
{
    if ((insn & 0xffc00000u) != 0xf9000000u) {
        return 0;
    }
    if (ntasi_nt_reg_rn(insn) != 31u) {
        return 0;
    }
    *offset = ((insn >> 10) & 0xfffu) * 8u;
    return 1;
}

/* STR Wt, [sp, #imm]: unsigned 12-bit offset scaled by 4. */
static int ntasi_strw_sp_offset(uint32_t insn, uint32_t *offset)
{
    if ((insn & 0xffc00000u) != 0xb9000000u) {
        return 0;
    }
    if (ntasi_nt_reg_rn(insn) != 31u) {
        return 0;
    }
    *offset = ((insn >> 10) & 0xfffu) * 4u;
    return 1;
}

/* MOVZ Wd, #imm16 with no shift. */
static int ntasi_movz_w(uint32_t insn, uint32_t *value)
{
    if ((insn & 0xffe00000u) != 0x52800000u) {
        return 0;
    }
    *value = (insn >> 5) & 0xffffu;
    return 1;
}

/* Is `rd` stored to sp+`want` by the instruction at `rva`? */
static int ntasi_stores_to(const struct ntasi_nt_image *image, uint32_t rva,
                           uint32_t rd, uint32_t want)
{
    uint32_t insn = ntasi_image_u32(image, rva);
    int32_t signed_offset;
    uint32_t offset;

    if (ntasi_stp_sp_offset(insn, &signed_offset)) {
        if (signed_offset < 0) {
            return 0;
        }
        offset = (uint32_t)signed_offset;
        if (offset == want && ntasi_nt_reg_rd(insn) == rd) {
            return 1;
        }
        /* Second transfer register lands eight bytes higher. */
        if (offset + 8u == want && ((insn >> 10) & 0x1fu) == rd) {
            return 1;
        }
        return 0;
    }
    if (ntasi_str_sp_offset(insn, &offset)) {
        return offset == want && ntasi_nt_reg_rd(insn) == rd;
    }
    return 0;
}

/*
 * Within [begin,end), find the adrp/add pair whose result is stored at
 * sp+`want`. That store is what makes the pair identifiable: several pairs in
 * the same function materialise other entries of the same table.
 */
static enum ntasi_nt_resolve_status
ntasi_find_block_entry(const struct ntasi_nt_image *image, uint32_t begin,
                       uint32_t end, uint32_t want,
                       struct ntasi_nt_hook_site *site, uint32_t *target_out)
{
    struct ntasi_unique found = {0, 0};
    uint32_t target = 0;
    uint32_t rva;

    if (end < begin + 8u) {
        return NTASI_NT_RESOLVE_NOT_FOUND;
    }
    for (rva = begin; rva + 8u <= end; rva += 4u) {
        uint32_t adrp = ntasi_image_u32(image, rva);
        uint32_t add;
        uint32_t rd;
        uint32_t step;

        if (!ntasi_nt_is_adrp(adrp)) {
            continue;
        }
        add = ntasi_image_u32(image, rva + 4u);
        if (!ntasi_nt_is_add_imm64(add) ||
            ntasi_nt_reg_rn(add) != ntasi_nt_reg_rd(adrp)) {
            continue;
        }
        rd = ntasi_nt_reg_rd(add);
        for (step = 1u; step <= NTASI_STORE_LOOKAHEAD; ++step) {
            uint32_t at = rva + 4u + step * 4u;

            if (at + 4u > end) {
                break;
            }
            if (!ntasi_stores_to(image, at, rd, want)) {
                continue;
            }
            target = ntasi_nt_adrp_target(rva, adrp) + ntasi_nt_add_imm12(add);
            ntasi_unique_add(&found, rva);
            break;
        }
    }
    {
        uint32_t chosen = 0;
        enum ntasi_nt_resolve_status status =
            ntasi_unique_take(&found, &chosen);

        if (status != NTASI_NT_RESOLVE_OK) {
            return status;
        }
        site->rva = chosen;
        site->insn0 = ntasi_image_u32(image, chosen);
        site->insn1 = ntasi_image_u32(image, chosen + 4u);
        *target_out = target;
    }
    return NTASI_NT_RESOLVE_OK;
}

struct ntasi_gic_search {
    uint32_t register_controller_rva;
    struct ntasi_nt_gic_sites best;
    uint32_t matches;
};

static void ntasi_gic_visit(const struct ntasi_nt_image *image,
                            uint32_t function_rva, uint32_t end, void *context)
{
    struct ntasi_gic_search *search = (struct ntasi_gic_search *)context;
    struct ntasi_nt_gic_sites candidate;
    uint32_t call = 0;
    uint32_t block = 0;
    int have_block = 0;
    uint32_t known_type = 0;
    int have_known_type = 0;
    uint32_t rva;
    uint32_t index;

    if (end <= function_rva) {
        return;
    }
    for (rva = function_rva; rva + 4u <= end; rva += 4u) {
        uint32_t insn = ntasi_image_u32(image, rva);

        if (ntasi_nt_is_bl(insn) &&
            ntasi_nt_bl_target(rva, insn) == search->register_controller_rva) {
            call = rva;
            break;
        }
    }
    if (call == 0u) {
        return;
    }
    /* `add x0, sp, #block` immediately before the call names the block. */
    for (index = 1u; index <= NTASI_BLOCK_SETUP_LOOKBACK; ++index) {
        uint32_t at = call - index * 4u;
        uint32_t insn;

        if (at < function_rva) {
            break;
        }
        insn = ntasi_image_u32(image, at);
        if (ntasi_nt_is_add_imm64(insn) && ntasi_nt_reg_rd(insn) == 0u &&
            ntasi_nt_reg_rn(insn) == 31u) {
            block = ntasi_nt_add_imm12(insn);
            have_block = 1;
            break;
        }
    }
    if (!have_block) {
        return;
    }

    for (index = 0; index < sizeof(candidate); ++index) {
        ((uint8_t *)&candidate)[index] = 0;
    }
    /*
     * KnownType distinguishes the GICv3 template from the other registration
     * templates that build a structurally identical block.
     */
    for (rva = function_rva; rva + 4u <= call; rva += 4u) {
        uint32_t insn = ntasi_image_u32(image, rva);
        uint32_t offset;
        uint32_t back;

        if (!ntasi_strw_sp_offset(insn, &offset)) {
            continue;
        }
        for (back = 1u; back <= 8u; ++back) {
            uint32_t at = rva - back * 4u;
            uint32_t value;

            if (at < function_rva) {
                break;
            }
            if (!ntasi_movz_w(ntasi_image_u32(image, at), &value) ||
                ntasi_nt_reg_rd(ntasi_image_u32(image, at)) !=
                    ntasi_nt_reg_rd(insn)) {
                continue;
            }
            if (offset == block + NTASI_BLOCK_KNOWN_TYPE) {
                known_type = value;
                have_known_type = 1;
            } else if (offset == block + NTASI_BLOCK_CAPABILITIES) {
                candidate.capabilities = value;
            }
            break;
        }
    }
    if (!have_known_type || known_type != NTASI_GIC3_KNOWN_TYPE) {
        return;
    }
    if (ntasi_find_block_entry(image, function_rva, call,
                               block + NTASI_BLOCK_INITIALIZE_LOCAL,
                               &candidate.local,
                               &candidate.initialize_local_rva) !=
        NTASI_NT_RESOLVE_OK) {
        return;
    }
    if (ntasi_find_block_entry(image, function_rva, call,
                               block + NTASI_BLOCK_SET_LINE_STATE,
                               &candidate.line,
                               &candidate.set_line_state_rva) !=
        NTASI_NT_RESOLVE_OK) {
        return;
    }
    candidate.known_type = known_type;
    candidate.registration_function_rva = function_rva;
    if (search->matches == 0u) {
        search->best = candidate;
    }
    ++search->matches;
}

enum ntasi_nt_resolve_status
ntasi_nt_resolve_gic_registration(const struct ntasi_nt_image *image,
                                  uint32_t register_controller_rva,
                                  struct ntasi_nt_gic_sites *out)
{
    struct ntasi_gic_search search;
    enum ntasi_nt_resolve_status status;
    uint32_t index;

    if (image == NULL || out == NULL || register_controller_rva == 0u) {
        return NTASI_NT_RESOLVE_BAD_ARGUMENT;
    }
    for (index = 0; index < sizeof(search); ++index) {
        ((uint8_t *)&search)[index] = 0;
    }
    search.register_controller_rva = register_controller_rva;
    status = ntasi_for_each_function(image, ntasi_gic_visit, &search);
    if (status != NTASI_NT_RESOLVE_OK) {
        return status;
    }
    if (search.matches == 0u) {
        return NTASI_NT_RESOLVE_NOT_FOUND;
    }
    if (search.matches > 1u) {
        return NTASI_NT_RESOLVE_AMBIGUOUS;
    }
    /* The two entries must be distinct functions, not one pointer twice. */
    if (search.best.initialize_local_rva == search.best.set_line_state_rva ||
        search.best.local.rva == search.best.line.rva) {
        return NTASI_NT_RESOLVE_AMBIGUOUS;
    }
    *out = search.best;
    return NTASI_NT_RESOLVE_OK;
}

enum ntasi_nt_resolve_status
ntasi_nt_resolve_static(const struct ntasi_nt_image *image,
                        const uint8_t *controller_prologue,
                        const uint8_t *line_prologue,
                        struct ntasi_nt_static_symbols *out)
{
    enum ntasi_nt_resolve_status status;
    struct ntasi_gate_collect collect;
    struct ntasi_psci_collect psci;
    uint32_t index;
    uint32_t chosen = NTASI_GATE_MAX_CANDIDATES;
    uint32_t matches = 0;

    if (image == NULL || controller_prologue == NULL ||
        line_prologue == NULL || out == NULL) {
        return NTASI_NT_RESOLVE_BAD_ARGUMENT;
    }
    for (index = 0; index < sizeof(*out); ++index) {
        ((uint8_t *)out)[index] = 0;
    }

    status = ntasi_nt_resolve_export(image, "MmGetPhysicalAddress",
                                     &out->mm_get_physical_address_rva);
    if (status != NTASI_NT_RESOLVE_OK) {
        return status;
    }
    status = ntasi_nt_resolve_export(image, "KeSweepIcacheRange",
                                     &out->sweep_icache_range_rva);
    if (status != NTASI_NT_RESOLVE_OK) {
        return status;
    }

    for (index = 0; index < sizeof(collect); ++index) {
        ((uint8_t *)&collect)[index] = 0;
    }
    collect.controller_prologue = controller_prologue;
    collect.line_prologue = line_prologue;
    status = ntasi_for_each_function(image, ntasi_collect_visit, &collect);
    if (status != NTASI_NT_RESOLVE_OK) {
        return status;
    }
    if (collect.overflow) {
        return NTASI_NT_RESOLVE_AMBIGUOUS;
    }
    for (index = 0; index < collect.count; ++index) {
        if (collect.controller_hits[index] == 1u &&
            collect.line_hits[index] == 1u) {
            chosen = index;
            ++matches;
        }
    }
    if (matches == 0u) {
        return NTASI_NT_RESOLVE_NOT_FOUND;
    }
    if (matches > 1u) {
        return NTASI_NT_RESOLVE_AMBIGUOUS;
    }
    if (collect.controller_rva[chosen] == collect.line_rva[chosen]) {
        return NTASI_NT_RESOLVE_AMBIGUOUS;
    }
    out->registration_allowed_rva = collect.gate[chosen];
    out->register_controller_rva = collect.controller_rva[chosen];
    out->register_line_rva = collect.line_rva[chosen];

    for (index = 0; index < sizeof(psci); ++index) {
        ((uint8_t *)&psci)[index] = 0;
    }
    status = ntasi_for_each_function(image, ntasi_psci_visit, &psci);
    if (status != NTASI_NT_RESOLVE_OK) {
        return status;
    }
    status = ntasi_unique_take(&psci.found, &out->psci_start_processor_rva);
    if (status != NTASI_NT_RESOLVE_OK) {
        return status;
    }
    status = ntasi_nt_resolve_bl_site(image, out->psci_start_processor_rva,
                                      &out->psci_start_hook_rva,
                                      &out->psci_start_bl);
    if (status != NTASI_NT_RESOLVE_OK) {
        return status;
    }
    return NTASI_NT_RESOLVE_OK;
}
