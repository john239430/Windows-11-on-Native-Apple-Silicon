/* SPDX-License-Identifier: MIT */
/*
 * Host tests for the dynamic ntoskrnl resolver.
 *
 * Builds synthetic ARM64 PE images so every matcher can be exercised in
 * isolation, including the cases that must FAIL. The resolver's whole safety
 * argument is that it refuses an ambiguous or unrecognised kernel rather than
 * guessing, so the negative tests carry as much weight as the positive ones.
 *
 * The companion nt_resolve_check tool runs the same code against real
 * ntoskrnl.exe images; see docs/native-aic-kernel-resolution.md.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../nt_kernel_resolve.h"

static int gFailures;

#define CHECK(cond)                                                          \
    do {                                                                     \
        if (!(cond)) {                                                       \
            printf("  FAIL %s:%d: %s\n", __func__, __LINE__, #cond);         \
            ++gFailures;                                                     \
        }                                                                    \
    } while (0)

#define CHECK_EQ(got, want)                                                  \
    do {                                                                     \
        unsigned long long g_ = (unsigned long long)(got);                   \
        unsigned long long w_ = (unsigned long long)(want);                  \
        if (g_ != w_) {                                                      \
            printf("  FAIL %s:%d: %s = %#llx, expected %#llx\n", __func__,   \
                   __LINE__, #got, g_, w_);                                  \
            ++gFailures;                                                     \
        }                                                                    \
    } while (0)

static const uint8_t kControllerPrologue[16] = {
    0x7f, 0x23, 0x03, 0xd5, 0xfd, 0x7b, 0xbc, 0xa9,
    0xf3, 0x53, 0x01, 0xa9, 0xf5, 0x5b, 0x02, 0xa9,
};
static const uint8_t kLinePrologue[16] = {
    0x7f, 0x23, 0x03, 0xd5, 0xf3, 0x53, 0xbd, 0xa9,
    0xf5, 0x5b, 0x01, 0xa9, 0xf7, 0x63, 0x02, 0xa9,
};

/* ---------------------------------------------------------------- fixture */

#define IMAGE_SIZE 0x9000u
#define TEXT_RVA 0x1000u
#define TEXT_SIZE 0x2000u
#define DATA_RVA 0x3000u
#define DATA_SIZE 0x1000u
#define PDATA_RVA 0x4000u
#define PDATA_SIZE 0x1000u
#define EDATA_RVA 0x5000u
#define EDATA_SIZE 0x1000u
#define PAGE_RVA 0x6000u
#define PAGE_SIZE 0x1000u

#define FN_CONTROLLER 0x1000u
#define FN_LINE 0x1100u
#define FN_PSCI 0x1200u
#define FN_PSCI_CALLER 0x1300u
#define FN_PSCI_DECOY 0x1400u
#define GIC_LOCAL_TARGET 0x1500u
#define GIC_LINE_TARGET 0x1580u
#define FN_GIC_LOCAL_HOOK 0x1600u
#define FN_GIC_LINE_HOOK 0x1700u
#define FN_SPARE 0x1800u
#define GATE_BYTE 0x3040u

struct fixture {
    uint8_t image[IMAGE_SIZE];
    uint32_t pdata_count;
};

static void put32(struct fixture *f, uint32_t rva, uint32_t value)
{
    f->image[rva] = (uint8_t)(value & 0xffu);
    f->image[rva + 1] = (uint8_t)((value >> 8) & 0xffu);
    f->image[rva + 2] = (uint8_t)((value >> 16) & 0xffu);
    f->image[rva + 3] = (uint8_t)((value >> 24) & 0xffu);
}

static void put16(struct fixture *f, uint32_t rva, uint16_t value)
{
    f->image[rva] = (uint8_t)(value & 0xffu);
    f->image[rva + 1] = (uint8_t)((value >> 8) & 0xffu);
}

/* ------------------------------------------------------------- encoders */

static uint32_t enc_adrp(uint32_t site, uint32_t target_page, uint32_t rd)
{
    int32_t delta = (int32_t)(((target_page & ~0xfffu) >> 12)) -
                    (int32_t)((site & ~0xfffu) >> 12);
    uint32_t imm = (uint32_t)delta & 0x1fffffu;

    return 0x90000000u | ((imm & 3u) << 29) | (((imm >> 2) & 0x7ffffu) << 5) |
           (rd & 0x1fu);
}

static uint32_t enc_add(uint32_t rd, uint32_t rn, uint32_t imm12)
{
    return 0x91000000u | ((imm12 & 0xfffu) << 10) | ((rn & 0x1fu) << 5) |
           (rd & 0x1fu);
}

static uint32_t enc_ldrb(uint32_t rt, uint32_t rn, uint32_t imm12)
{
    return 0x39400000u | ((imm12 & 0xfffu) << 10) | ((rn & 0x1fu) << 5) |
           (rt & 0x1fu);
}

static uint32_t enc_bl(uint32_t site, uint32_t target)
{
    int32_t delta = ((int32_t)target - (int32_t)site) / 4;

    return 0x94000000u | ((uint32_t)delta & 0x03ffffffu);
}

/* Write `adrp rd_page, page(target)` + `add rd, rd_page, #lo12(target)`. */
static void emit_adrp_add(struct fixture *f, uint32_t site, uint32_t target,
                          uint32_t rd_page, uint32_t rd)
{
    put32(f, site, enc_adrp(site, target, rd_page));
    put32(f, site + 4u, enc_add(rd, rd_page, target & 0xfffu));
}

static void emit_adrp_ldrb(struct fixture *f, uint32_t site, uint32_t target,
                           uint32_t rd)
{
    put32(f, site, enc_adrp(site, target, rd));
    put32(f, site + 4u, enc_ldrb(rd, rd, target & 0xfffu));
}

static void emit_psci_shape(struct fixture *f, uint32_t rva)
{
    put32(f, rva, 0xd503237fu);              /* pacibsp                   */
    put32(f, rva + 4u, 0xa9bf7bfdu);         /* stp x29,x30,[sp,#-0x10]!  */
    put32(f, rva + 8u, 0x910003fdu);         /* mov x29,sp                */
    put32(f, rva + 12u, enc_adrp(rva + 12u, DATA_RVA, 8u));
    put32(f, rva + 16u, 0xb9400108u);        /* ldr w8,[x8]               */
    put32(f, rva + 20u, 0x37000008u);        /* tbnz w8,#0,+0             */
}

static void add_pdata(struct fixture *f, uint32_t function_rva)
{
    put32(f, PDATA_RVA + f->pdata_count * 8u, function_rva);
    put32(f, PDATA_RVA + f->pdata_count * 8u + 4u, 0);
    ++f->pdata_count;
}

/* Minimal export directory exposing the two names the resolver needs. */
static void build_exports(struct fixture *f, uint32_t mm_rva,
                          uint32_t sweep_rva)
{
    uint32_t functions = EDATA_RVA + 0x40u;
    uint32_t names = EDATA_RVA + 0x60u;
    uint32_t ordinals = EDATA_RVA + 0x80u;
    uint32_t strings = EDATA_RVA + 0x100u;
    const char *a = "KeSweepIcacheRange";
    const char *b = "MmGetPhysicalAddress";
    uint32_t a_rva = strings;
    uint32_t b_rva = strings + 0x40u;

    put32(f, EDATA_RVA + 20u, 2u);   /* NumberOfFunctions */
    put32(f, EDATA_RVA + 24u, 2u);   /* NumberOfNames     */
    put32(f, EDATA_RVA + 28u, functions);
    put32(f, EDATA_RVA + 32u, names);
    put32(f, EDATA_RVA + 36u, ordinals);

    /* Name array must be sorted; K sorts before M. */
    put32(f, names, a_rva);
    put32(f, names + 4u, b_rva);
    put16(f, ordinals, 0);
    put16(f, ordinals + 2u, 1u);
    put32(f, functions, sweep_rva);
    put32(f, functions + 4u, mm_rva);
    memcpy(&f->image[a_rva], a, strlen(a) + 1u);
    memcpy(&f->image[b_rva], b, strlen(b) + 1u);
}

static void build_headers(struct fixture *f)
{
    const uint32_t pe = 0x80u;
    const uint32_t opt = pe + 24u;
    const uint32_t opt_size = 240u;
    const uint32_t table = opt + opt_size;
    struct {
        const char *name;
        uint32_t rva;
        uint32_t size;
        uint32_t characteristics;
    } sections[] = {
        {".text", TEXT_RVA, TEXT_SIZE, 0x60000020u},   /* exec + read      */
        {".data", DATA_RVA, DATA_SIZE, 0xc0000040u},   /* read + write     */
        {".pdata", PDATA_RVA, PDATA_SIZE, 0x40000040u},
        {".edata", EDATA_RVA, EDATA_SIZE, 0x40000040u},
        {"PAGE", PAGE_RVA, PAGE_SIZE, 0x60000020u},    /* exec, pageable   */
    };
    uint32_t index;

    put16(f, 0, 0x5a4du);
    put32(f, 0x3cu, pe);
    put32(f, pe, 0x00004550u);
    put16(f, pe + 4u, 0xaa64u);
    put16(f, pe + 6u, (uint16_t)(sizeof(sections) / sizeof(sections[0])));
    put32(f, pe + 8u, 0x11223344u);      /* TimeDateStamp */
    put16(f, pe + 20u, (uint16_t)opt_size);
    put16(f, opt, 0x020bu);              /* PE32+ */
    put32(f, opt + 56u, IMAGE_SIZE);     /* SizeOfImage */
    put32(f, opt + 60u, 0x400u);         /* SizeOfHeaders */
    put32(f, opt + 64u, 0x55667788u);    /* CheckSum */
    put32(f, opt + 112u, EDATA_RVA);     /* export dir */
    put32(f, opt + 116u, EDATA_SIZE);
    put32(f, opt + 112u + 24u, PDATA_RVA);  /* exception dir */
    put32(f, opt + 112u + 28u, PDATA_SIZE);

    for (index = 0; index < sizeof(sections) / sizeof(sections[0]); ++index) {
        uint32_t entry = table + index * 40u;

        memcpy(&f->image[entry], sections[index].name,
               strlen(sections[index].name));
        put32(f, entry + 8u, sections[index].size);
        put32(f, entry + 12u, sections[index].rva);
        put32(f, entry + 16u, sections[index].size);
        put32(f, entry + 20u, sections[index].rva);
        put32(f, entry + 36u, sections[index].characteristics);
    }
}

/*
 * A complete, resolvable image: both gate functions, a PSCI pair where only
 * one is called, and one hook site per GIC target.
 */
static void build_fixture(struct fixture *f)
{
    memset(f, 0, sizeof(*f));
    build_headers(f);
    build_exports(f, 0x1900u, 0x1980u);

    memcpy(&f->image[FN_CONTROLLER], kControllerPrologue, 16);
    emit_adrp_ldrb(f, FN_CONTROLLER + 16u, GATE_BYTE, 8u);
    memcpy(&f->image[FN_LINE], kLinePrologue, 16);
    emit_adrp_ldrb(f, FN_LINE + 16u, GATE_BYTE, 8u);

    emit_psci_shape(f, FN_PSCI);
    emit_psci_shape(f, FN_PSCI_DECOY);
    put32(f, FN_PSCI_CALLER, enc_bl(FN_PSCI_CALLER, FN_PSCI));

    emit_adrp_add(f, FN_GIC_LOCAL_HOOK, GIC_LOCAL_TARGET, 9u, 10u);
    emit_adrp_add(f, FN_GIC_LINE_HOOK, GIC_LINE_TARGET, 9u, 9u);

    add_pdata(f, FN_CONTROLLER);
    add_pdata(f, FN_LINE);
    add_pdata(f, FN_PSCI);
    add_pdata(f, FN_PSCI_CALLER);
    add_pdata(f, FN_PSCI_DECOY);
    add_pdata(f, FN_GIC_LOCAL_HOOK);
    add_pdata(f, FN_GIC_LINE_HOOK);
    add_pdata(f, FN_SPARE);
}

static enum ntasi_nt_resolve_status
resolve(struct fixture *f, struct ntasi_nt_static_symbols *out)
{
    struct ntasi_nt_image image;
    enum ntasi_nt_resolve_status status =
        ntasi_nt_image_parse(f->image, IMAGE_SIZE, 0, &image);

    if (status != NTASI_NT_RESOLVE_OK) {
        return status;
    }
    return ntasi_nt_resolve_static(&image, kControllerPrologue,
                                   kLinePrologue, out);
}

/* ------------------------------------------------------------------ tests */

static void test_decode_helpers(void)
{
    /* Cases lifted from the real 26200.8037 hook sites. */
    CHECK(ntasi_nt_is_adrp(0x90000009u));
    CHECK(ntasi_nt_is_adrp(0xb0000009u));
    CHECK(ntasi_nt_is_add_imm64(0x9106412au));
    CHECK(ntasi_nt_is_add_imm64(0x91034129u));
    CHECK(ntasi_nt_is_bl(0x97e7cd83u));
    /* An unconditional B shares the low 26 bits but is not a call. */
    CHECK(!ntasi_nt_is_bl(0x14000000u));
    CHECK(!ntasi_nt_is_adrp(0x91000000u));

    CHECK_EQ(ntasi_nt_adrp_target(0x4acb84u, 0x90000009u) +
                 ntasi_nt_add_imm12(0x9106412au),
             0x4ac190u);
    CHECK_EQ(ntasi_nt_adrp_target(0x4acbd8u, 0xb0000009u) +
                 ntasi_nt_add_imm12(0x91034129u),
             0x4ad0d0u);
    /* Backwards branch: the PSCI hook site. */
    CHECK_EQ(ntasi_nt_bl_target(0xa8c2bcu, 0x97e7cd83u), 0x47f8c8u);
    CHECK_EQ(ntasi_nt_reg_rd(0x9106412au), 10u);
    CHECK_EQ(ntasi_nt_reg_rn(0x9106412au), 9u);
    CHECK_EQ(ntasi_nt_reg_rd(0x91034129u), 9u);
}

static void test_resolves_complete_image(void)
{
    struct fixture f;
    struct ntasi_nt_static_symbols s;

    build_fixture(&f);
    CHECK_EQ(resolve(&f, &s), NTASI_NT_RESOLVE_OK);
    CHECK_EQ(s.register_controller_rva, FN_CONTROLLER);
    CHECK_EQ(s.register_line_rva, FN_LINE);
    CHECK_EQ(s.registration_allowed_rva, GATE_BYTE);
    CHECK_EQ(s.mm_get_physical_address_rva, 0x1900u);
    CHECK_EQ(s.sweep_icache_range_rva, 0x1980u);
    /* The decoy shares the PSCI shape but has no caller. */
    CHECK_EQ(s.psci_start_processor_rva, FN_PSCI);
    CHECK_EQ(s.psci_start_hook_rva, FN_PSCI_CALLER);
    CHECK_EQ(s.psci_start_bl, enc_bl(FN_PSCI_CALLER, FN_PSCI));
}

static void test_hook_sites_and_original_instructions(void)
{
    struct fixture f;
    struct ntasi_nt_image image;
    struct ntasi_nt_hook_site site;

    build_fixture(&f);
    CHECK_EQ(ntasi_nt_image_parse(f.image, IMAGE_SIZE, 0, &image),
             NTASI_NT_RESOLVE_OK);

    CHECK_EQ(ntasi_nt_resolve_adrp_add_site(&image, GIC_LOCAL_TARGET, 10u,
                                            &site),
             NTASI_NT_RESOLVE_OK);
    CHECK_EQ(site.rva, FN_GIC_LOCAL_HOOK);
    /* The saved originals must be the bytes present, not a constant. */
    CHECK_EQ(site.insn0, enc_adrp(FN_GIC_LOCAL_HOOK, GIC_LOCAL_TARGET, 9u));
    CHECK_EQ(site.insn1, enc_add(10u, 9u, GIC_LOCAL_TARGET & 0xfffu));

    CHECK_EQ(ntasi_nt_resolve_adrp_add_site(&image, GIC_LINE_TARGET, 9u,
                                            &site),
             NTASI_NT_RESOLVE_OK);
    CHECK_EQ(site.rva, FN_GIC_LINE_HOOK);

    /* The destination register is part of the identity, not decoration. */
    CHECK_EQ(ntasi_nt_resolve_adrp_add_site(&image, GIC_LOCAL_TARGET, 9u,
                                            &site),
             NTASI_NT_RESOLVE_NOT_FOUND);
}

static void test_rejects_duplicate_hook_site(void)
{
    struct fixture f;
    struct ntasi_nt_image image;
    struct ntasi_nt_hook_site site;

    build_fixture(&f);
    /* A second pair materialising the same target must not be guessed at. */
    emit_adrp_add(&f, FN_SPARE, GIC_LOCAL_TARGET, 9u, 10u);
    CHECK_EQ(ntasi_nt_image_parse(f.image, IMAGE_SIZE, 0, &image),
             NTASI_NT_RESOLVE_OK);
    CHECK_EQ(ntasi_nt_resolve_adrp_add_site(&image, GIC_LOCAL_TARGET, 10u,
                                            &site),
             NTASI_NT_RESOLVE_AMBIGUOUS);
}

static void test_rejects_missing_hook_site(void)
{
    struct fixture f;
    struct ntasi_nt_image image;
    struct ntasi_nt_hook_site site;

    build_fixture(&f);
    put32(&f, FN_GIC_LOCAL_HOOK, 0xd503201fu);       /* nop out the adrp */
    put32(&f, FN_GIC_LOCAL_HOOK + 4u, 0xd503201fu);
    CHECK_EQ(ntasi_nt_image_parse(f.image, IMAGE_SIZE, 0, &image),
             NTASI_NT_RESOLVE_OK);
    CHECK_EQ(ntasi_nt_resolve_adrp_add_site(&image, GIC_LOCAL_TARGET, 10u,
                                            &site),
             NTASI_NT_RESOLVE_NOT_FOUND);
}

static void test_rejects_second_gate_candidate(void)
{
    struct fixture f;
    struct ntasi_nt_static_symbols s;

    build_fixture(&f);
    /*
     * A second controller/line pair over a different data byte leaves two
     * equally good answers. Guessing here would patch the wrong kernel byte.
     */
    memcpy(&f.image[FN_SPARE], kControllerPrologue, 16);
    emit_adrp_ldrb(&f, FN_SPARE + 16u, GATE_BYTE + 0x10u, 8u);
    memcpy(&f.image[FN_SPARE + 0x80u], kLinePrologue, 16);
    emit_adrp_ldrb(&f, FN_SPARE + 0x90u, GATE_BYTE + 0x10u, 8u);
    add_pdata(&f, FN_SPARE + 0x80u);
    CHECK_EQ(resolve(&f, &s), NTASI_NT_RESOLVE_AMBIGUOUS);
}

static void test_rejects_extra_function_on_same_gate(void)
{
    struct fixture f;
    struct ntasi_nt_static_symbols s;

    build_fixture(&f);
    /*
     * Two controller-shaped functions loading the same byte means the pair is
     * no longer identified; "exactly one of each" is the whole constraint.
     */
    memcpy(&f.image[FN_SPARE], kControllerPrologue, 16);
    emit_adrp_ldrb(&f, FN_SPARE + 16u, GATE_BYTE, 8u);
    CHECK_EQ(resolve(&f, &s), NTASI_NT_RESOLVE_NOT_FOUND);
}

static void test_rejects_uncalled_psci(void)
{
    struct fixture f;
    struct ntasi_nt_static_symbols s;

    build_fixture(&f);
    put32(&f, FN_PSCI_CALLER, 0xd503201fu); /* drop the only call site */
    CHECK_EQ(resolve(&f, &s), NTASI_NT_RESOLVE_NOT_FOUND);
}

static void test_rejects_two_called_psci(void)
{
    struct fixture f;
    struct ntasi_nt_static_symbols s;

    build_fixture(&f);
    put32(&f, FN_SPARE, enc_bl(FN_SPARE, FN_PSCI_DECOY));
    CHECK_EQ(resolve(&f, &s), NTASI_NT_RESOLVE_AMBIGUOUS);
}

static void test_rejects_missing_export(void)
{
    struct fixture f;
    struct ntasi_nt_static_symbols s;

    build_fixture(&f);
    f.image[EDATA_RVA + 0x100u] = 'X';  /* corrupt "KeSweepIcacheRange" */
    CHECK_EQ(resolve(&f, &s), NTASI_NT_RESOLVE_NOT_FOUND);
}

static void test_rejects_non_arm64_image(void)
{
    struct fixture f;
    struct ntasi_nt_image image;

    build_fixture(&f);
    put16(&f, 0x80u + 4u, 0x8664u); /* x64 */
    CHECK_EQ(ntasi_nt_image_parse(f.image, IMAGE_SIZE, 0, &image),
             NTASI_NT_RESOLVE_NOT_PE);
}

static void test_probe_header_rejects_garbage(void)
{
    uint8_t junk[0x200];
    uint32_t size = 0;

    memset(junk, 0xcc, sizeof(junk));
    CHECK_EQ(ntasi_nt_probe_image_header(junk, sizeof(junk), &size),
             NTASI_NT_RESOLVE_NOT_PE);
    CHECK_EQ(ntasi_nt_probe_image_header(junk, 4u, &size),
             NTASI_NT_RESOLVE_TRUNCATED);
}

static void test_skips_pageable_sections(void)
{
    struct fixture f;
    struct ntasi_nt_image image;
    struct ntasi_nt_hook_site site;

    build_fixture(&f);
    /*
     * A match inside a pageable section must be invisible: touching it at
     * HAL-extension init could fault. PAGELK is the one exception and is
     * covered by the real-image gate.
     */
    emit_adrp_add(&f, PAGE_RVA + 0x40u, GIC_LOCAL_TARGET, 9u, 10u);
    CHECK_EQ(ntasi_nt_image_parse(f.image, IMAGE_SIZE, 0, &image),
             NTASI_NT_RESOLVE_OK);
    CHECK_EQ(ntasi_nt_resolve_adrp_add_site(&image, GIC_LOCAL_TARGET, 10u,
                                            &site),
             NTASI_NT_RESOLVE_OK);
    CHECK_EQ(site.rva, FN_GIC_LOCAL_HOOK);
}

static void test_data_pointer_slot(void)
{
    struct fixture f;
    struct ntasi_nt_image image;
    uint32_t rva = 0;
    uint32_t index;

    build_fixture(&f);
    for (index = 0; index < 8u; ++index) {
        f.image[DATA_RVA + 0x100u + index] = (uint8_t)(0x11u * (index + 1u));
    }
    CHECK_EQ(ntasi_nt_image_parse(f.image, IMAGE_SIZE, 0, &image),
             NTASI_NT_RESOLVE_OK);
    CHECK_EQ(ntasi_nt_resolve_data_pointer_slot(&image, 0x8877665544332211ull,
                                                DATA_RVA + 0x300u, &rva),
             NTASI_NT_RESOLVE_OK);
    CHECK_EQ(rva, DATA_RVA + 0x100u);

    /* The live shape: the only controller on the list is also what both links
     * of the list head point at. */
    for (index = 0; index < 16u; ++index) {
        f.image[DATA_RVA + 0x300u + index] =
            (uint8_t)(0x11u * (index % 8u + 1u));
    }
    rva = 0;
    CHECK_EQ(ntasi_nt_resolve_data_pointer_slot(&image, 0x8877665544332211ull,
                                                DATA_RVA + 0x300u, &rva),
             NTASI_NT_RESOLVE_OK);
    CHECK_EQ(rva, DATA_RVA + 0x100u);

    /* Zero-initialised globals sit past the file-backed part of .data. */
    for (index = 0; index + 40u < 0x1000u; ++index) {
        if (memcmp(f.image + index, ".data\0\0\0", 8u) == 0) {
            put32(&f, index + 16u, 0x80u); /* SizeOfRawData */
            break;
        }
    }
    CHECK_EQ(ntasi_nt_image_parse(f.image, IMAGE_SIZE, 0, &image),
             NTASI_NT_RESOLVE_OK);
    rva = 0;
    CHECK_EQ(ntasi_nt_resolve_data_pointer_slot(&image, 0x8877665544332211ull,
                                                DATA_RVA + 0x300u, &rva),
             NTASI_NT_RESOLVE_OK);
    CHECK_EQ(rva, DATA_RVA + 0x100u);

    /* Two slots holding the same pointer cannot be told apart. */
    for (index = 0; index < 8u; ++index) {
        f.image[DATA_RVA + 0x200u + index] = (uint8_t)(0x11u * (index + 1u));
    }
    CHECK_EQ(ntasi_nt_resolve_data_pointer_slot(&image, 0x8877665544332211ull,
                                                DATA_RVA + 0x300u, &rva),
             NTASI_NT_RESOLVE_AMBIGUOUS);

    /* A value that is not present at all is not "close enough". */
    CHECK_EQ(ntasi_nt_resolve_data_pointer_slot(&image, 0xdeadbeefull,
                                                DATA_RVA + 0x300u, &rva),
             NTASI_NT_RESOLVE_NOT_FOUND);
    /* Zero would match every untouched slot in the image. */
    CHECK_EQ(ntasi_nt_resolve_data_pointer_slot(&image, 0, DATA_RVA + 0x300u,
                                                &rva),
             NTASI_NT_RESOLVE_BAD_ARGUMENT);
}

static void test_moved_target_changes_instruction_words(void)
{
    struct fixture f;
    struct ntasi_nt_image image;
    struct ntasi_nt_hook_site site;
    const uint32_t moved_target = GIC_LOCAL_TARGET + 0x2cu;
    const uint32_t old_add = enc_add(10u, 9u, GIC_LOCAL_TARGET & 0xfffu);

    build_fixture(&f);
    /*
     * This is the 26200 -> 26200-update delta in miniature: the target moved
     * inside its page, so the add immediate changed (0x9106412a -> 0x9114012a
     * on the real builds) while the opcode and both registers stayed
     * identical. A matcher pinned to the old instruction word rejects the new
     * kernel; matching on the decoded target survives it, and the originals
     * handed back for unhooking are the new words.
     */
    emit_adrp_add(&f, FN_GIC_LOCAL_HOOK, moved_target, 9u, 10u);
    CHECK_EQ(ntasi_nt_image_parse(f.image, IMAGE_SIZE, 0, &image),
             NTASI_NT_RESOLVE_OK);
    CHECK_EQ(ntasi_nt_resolve_adrp_add_site(&image, moved_target, 10u, &site),
             NTASI_NT_RESOLVE_OK);
    CHECK_EQ(site.rva, FN_GIC_LOCAL_HOOK);
    CHECK_EQ(site.insn1, enc_add(10u, 9u, moved_target & 0xfffu));
    CHECK(site.insn1 != old_add);
    /* The address it used to point at is genuinely gone, not still matching. */
    CHECK_EQ(ntasi_nt_resolve_adrp_add_site(&image, GIC_LOCAL_TARGET, 10u,
                                            &site),
             NTASI_NT_RESOLVE_NOT_FOUND);
}

/*
 * Build a GICv3-style registration template at `rva`: block at sp+0x18, both
 * function pointers materialised and stored into it, KnownType written, then
 * the call to HalpInterruptRegisterController.
 */
#define GIC_TEMPLATE 0x1a00u
#define GIC_DECOY_TEMPLATE 0x1c00u
#define GIC_INIT_LOCAL_FN 0x1e00u
#define GIC_SET_LINE_FN 0x1e80u
#define GIC_BLOCK 0x18u

static uint32_t enc_str_sp(uint32_t rt, uint32_t offset)
{
    return 0xf9000000u | ((offset / 8u) << 10) | (31u << 5) | (rt & 0x1fu);
}

static uint32_t enc_strw_sp(uint32_t rt, uint32_t offset)
{
    return 0xb9000000u | ((offset / 4u) << 10) | (31u << 5) | (rt & 0x1fu);
}

static uint32_t enc_movz_w(uint32_t rd, uint32_t imm)
{
    return 0x52800000u | ((imm & 0xffffu) << 5) | (rd & 0x1fu);
}

static uint32_t enc_add_x0_sp(uint32_t offset)
{
    return 0x91000000u | ((offset & 0xfffu) << 10) | (31u << 5);
}

static void emit_gic_template(struct fixture *f, uint32_t rva,
                              uint32_t known_type, uint32_t init_local,
                              uint32_t set_line)
{
    uint32_t at = rva;

    /* InitializeLocalUnit -> x10, stored at block+0x08 */
    emit_adrp_add(f, at, init_local, 9u, 10u);
    put32(f, at + 8u, enc_str_sp(10u, GIC_BLOCK + 0x08u));
    at += 12u;
    /* SetLineState -> x9, stored at block+0x58 */
    emit_adrp_add(f, at, set_line, 8u, 9u);
    put32(f, at + 8u, enc_str_sp(9u, GIC_BLOCK + 0x58u));
    at += 12u;
    /* A decoy pointer into a slot nobody hooks, to prove slots discriminate. */
    emit_adrp_add(f, at, init_local, 9u, 11u);
    put32(f, at + 8u, enc_str_sp(11u, GIC_BLOCK + 0x18u));
    at += 12u;
    /* KnownType and Capabilities */
    put32(f, at, enc_movz_w(8u, known_type));
    put32(f, at + 4u, enc_strw_sp(8u, GIC_BLOCK + 0xe4u));
    put32(f, at + 8u, enc_movz_w(8u, 0x82bu));
    put32(f, at + 12u, enc_strw_sp(8u, GIC_BLOCK + 0xecu));
    at += 16u;
    /* add x0, sp, #block ; bl HalpInterruptRegisterController */
    put32(f, at, enc_add_x0_sp(GIC_BLOCK));
    put32(f, at + 4u, enc_bl(at + 4u, FN_CONTROLLER));
}

static void test_gic_registration_template(void)
{
    struct fixture f;
    struct ntasi_nt_image image;
    struct ntasi_nt_gic_sites gic;

    build_fixture(&f);
    emit_gic_template(&f, GIC_TEMPLATE, 5u, GIC_INIT_LOCAL_FN,
                      GIC_SET_LINE_FN);
    add_pdata(&f, GIC_TEMPLATE);
    CHECK_EQ(ntasi_nt_image_parse(f.image, IMAGE_SIZE, 0, &image),
             NTASI_NT_RESOLVE_OK);
    CHECK_EQ(ntasi_nt_resolve_gic_registration(&image, FN_CONTROLLER, &gic),
             NTASI_NT_RESOLVE_OK);
    CHECK_EQ(gic.registration_function_rva, GIC_TEMPLATE);
    CHECK_EQ(gic.known_type, 5u);
    CHECK_EQ(gic.capabilities, 0x82bu);
    CHECK_EQ(gic.initialize_local_rva, GIC_INIT_LOCAL_FN);
    CHECK_EQ(gic.set_line_state_rva, GIC_SET_LINE_FN);
    CHECK_EQ(gic.local.rva, GIC_TEMPLATE);
    CHECK_EQ(gic.line.rva, GIC_TEMPLATE + 12u);
}

static void test_gic_ignores_other_known_types(void)
{
    struct fixture f;
    struct ntasi_nt_image image;
    struct ntasi_nt_gic_sites gic;

    build_fixture(&f);
    /*
     * A structurally identical template for a different controller family --
     * this is the GICv2-shaped registration that also calls the same routine.
     * Only KnownType tells them apart.
     */
    emit_gic_template(&f, GIC_TEMPLATE, 5u, GIC_INIT_LOCAL_FN,
                      GIC_SET_LINE_FN);
    add_pdata(&f, GIC_TEMPLATE);
    emit_gic_template(&f, GIC_DECOY_TEMPLATE, 3u, GIC_INIT_LOCAL_FN + 0x100u,
                      GIC_SET_LINE_FN + 0x100u);
    add_pdata(&f, GIC_DECOY_TEMPLATE);
    CHECK_EQ(ntasi_nt_image_parse(f.image, IMAGE_SIZE, 0, &image),
             NTASI_NT_RESOLVE_OK);
    CHECK_EQ(ntasi_nt_resolve_gic_registration(&image, FN_CONTROLLER, &gic),
             NTASI_NT_RESOLVE_OK);
    CHECK_EQ(gic.registration_function_rva, GIC_TEMPLATE);

    /* Two templates claiming KnownType 5 is not something to pick between. */
    emit_gic_template(&f, GIC_DECOY_TEMPLATE, 5u, GIC_INIT_LOCAL_FN + 0x100u,
                      GIC_SET_LINE_FN + 0x100u);
    CHECK_EQ(ntasi_nt_resolve_gic_registration(&image, FN_CONTROLLER, &gic),
             NTASI_NT_RESOLVE_AMBIGUOUS);
}

static void test_gic_absent_template_fails(void)
{
    struct fixture f;
    struct ntasi_nt_image image;
    struct ntasi_nt_gic_sites gic;

    build_fixture(&f);
    CHECK_EQ(ntasi_nt_image_parse(f.image, IMAGE_SIZE, 0, &image),
             NTASI_NT_RESOLVE_OK);
    CHECK_EQ(ntasi_nt_resolve_gic_registration(&image, FN_CONTROLLER, &gic),
             NTASI_NT_RESOLVE_NOT_FOUND);
}

int main(void)
{
    struct {
        const char *name;
        void (*fn)(void);
    } tests[] = {
        {"decode_helpers", test_decode_helpers},
        {"resolves_complete_image", test_resolves_complete_image},
        {"hook_sites_and_original_instructions",
         test_hook_sites_and_original_instructions},
        {"rejects_duplicate_hook_site", test_rejects_duplicate_hook_site},
        {"rejects_missing_hook_site", test_rejects_missing_hook_site},
        {"rejects_second_gate_candidate", test_rejects_second_gate_candidate},
        {"rejects_extra_function_on_same_gate",
         test_rejects_extra_function_on_same_gate},
        {"rejects_uncalled_psci", test_rejects_uncalled_psci},
        {"rejects_two_called_psci", test_rejects_two_called_psci},
        {"rejects_missing_export", test_rejects_missing_export},
        {"rejects_non_arm64_image", test_rejects_non_arm64_image},
        {"probe_header_rejects_garbage", test_probe_header_rejects_garbage},
        {"skips_pageable_sections", test_skips_pageable_sections},
        {"data_pointer_slot", test_data_pointer_slot},
        {"moved_target_changes_instruction_words",
         test_moved_target_changes_instruction_words},
        {"gic_registration_template", test_gic_registration_template},
        {"gic_ignores_other_known_types",
         test_gic_ignores_other_known_types},
        {"gic_absent_template_fails", test_gic_absent_template_fails},
    };
    size_t index;

    for (index = 0; index < sizeof(tests) / sizeof(tests[0]); ++index) {
        int before = gFailures;

        tests[index].fn();
        printf("  %-40s %s\n", tests[index].name,
               gFailures == before ? "ok" : "FAILED");
    }
    if (gFailures != 0) {
        printf("nt_kernel_resolve: %d failure(s)\n", gFailures);
        return 1;
    }
    printf("nt_kernel_resolve: all tests passed\n");
    return 0;
}
