/* SPDX-License-Identifier: MIT */
/*
 * Dynamic ntoskrnl symbol resolution for the native AIC HAL extension.
 *
 * Portable, host-testable, and free of WDK and MMIO dependencies: every entry
 * point operates on a caller-supplied byte view of a loaded PE image, indexed
 * by RVA, plus optional live pointer values. The Windows adapter in
 * drivers/AicHal passes the live kernel mapping; the host tests pass a buffer
 * built from a real ntoskrnl.exe or from a synthetic fixture.
 *
 * Contract and per-symbol anchors: docs/native-aic-kernel-resolution.md.
 * Every resolver here rejects ambiguity -- zero matches and two-or-more
 * matches are both errors -- because the only safe response to an unrecognised
 * kernel is to leave the carrier interrupt controller in place.
 */
#ifndef NTASI_NT_KERNEL_RESOLVE_H
#define NTASI_NT_KERNEL_RESOLVE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum ntasi_nt_resolve_status {
    NTASI_NT_RESOLVE_OK = 0,
    NTASI_NT_RESOLVE_BAD_ARGUMENT,
    NTASI_NT_RESOLVE_NOT_PE,          /* MZ/PE/ARM64/PE32+ header rejected   */
    NTASI_NT_RESOLVE_TRUNCATED,       /* header or section outside the view  */
    NTASI_NT_RESOLVE_TOO_MANY_SECTIONS,
    NTASI_NT_RESOLVE_NO_EXPORT,       /* export directory or name missing    */
    NTASI_NT_RESOLVE_NOT_FOUND,       /* zero matches                        */
    NTASI_NT_RESOLVE_AMBIGUOUS,       /* two or more matches                 */
};

#define NTASI_NT_MAX_SECTIONS 64u

struct ntasi_nt_section {
    uint32_t rva;
    uint32_t size;            /* bytes backed by the file                */
    uint32_t virtual_size;    /* bytes mapped, zero-initialised tail too */
    char name[9];
    unsigned executable : 1;
    unsigned writable : 1;
    /*
     * Windows decides pageability by the "PAGE" name prefix. PAGELK is locked
     * down and therefore safe to touch at HAL-extension init; everything else
     * under that prefix can be paged out, and faulting there would bugcheck.
     */
    unsigned pageable : 1;
};

struct ntasi_nt_image {
    const uint8_t *base;      /* image[0] is RVA 0 of the loaded image */
    uint32_t size;            /* bytes readable through base           */
    uint64_t base_va;         /* virtual address of image[0]           */
    uint32_t timestamp;
    uint32_t checksum;
    uint32_t image_size;      /* OptionalHeader.SizeOfImage            */
    uint32_t export_rva;
    uint32_t export_size;
    uint32_t pdata_rva;
    uint32_t pdata_size;
    uint32_t section_count;
    struct ntasi_nt_section sections[NTASI_NT_MAX_SECTIONS];
};

/*
 * Symbols recoverable from image bytes alone, with no live kernel state.
 */
struct ntasi_nt_static_symbols {
    uint32_t register_controller_rva;
    uint32_t register_line_rva;
    uint32_t registration_allowed_rva;
    uint32_t mm_get_physical_address_rva;
    uint32_t sweep_icache_range_rva;
    uint32_t psci_start_processor_rva;
    uint32_t psci_start_hook_rva;
    uint32_t psci_start_bl;       /* original instruction at the hook site */
};

/*
 * An adrp/add materialisation site, with the instructions actually present at
 * resolve time rather than a pinned constant. Unhooking restores these.
 */
struct ntasi_nt_hook_site {
    uint32_t rva;
    uint32_t insn0;   /* adrp */
    uint32_t insn1;   /* add  */
};

/*
 * Validate a PE header far enough to accept it as the loaded ntoskrnl image
 * and report SizeOfImage. Reads only the headers, so a caller walking
 * backwards from VBAR_EL1 can probe a candidate page without trusting it.
 * `available` bounds how many bytes may be read from `candidate`.
 */
enum ntasi_nt_resolve_status
ntasi_nt_probe_image_header(const uint8_t *candidate, uint32_t available,
                            uint32_t *image_size_out);

/* Parse headers and the section table into an image view. */
enum ntasi_nt_resolve_status
ntasi_nt_image_parse(const uint8_t *base, uint32_t size, uint64_t base_va,
                     struct ntasi_nt_image *out);

/* Export directory lookup by exact name. */
enum ntasi_nt_resolve_status
ntasi_nt_resolve_export(const struct ntasi_nt_image *image, const char *name,
                        uint32_t *rva_out);

/*
 * Resolve HalpInterruptRegisterController, HalpInterruptRegisterLine, the
 * registration-allowed gate byte, HalpStartProcessorPsci and its single call
 * site. `controller_prologue` / `line_prologue` are the 16-byte frame setups
 * used only to tell the two gate-referencing functions apart.
 */
enum ntasi_nt_resolve_status
ntasi_nt_resolve_static(const struct ntasi_nt_image *image,
                        const uint8_t *controller_prologue,
                        const uint8_t *line_prologue,
                        struct ntasi_nt_static_symbols *out);

/*
 * The inbox GICv3 registration template, located from image bytes alone.
 *
 * The HAL extension installs its hooks before any controller has registered,
 * so there is no live record to read the two function pointers from: they have
 * to be recovered from the code that is about to store them into the
 * INTERRUPT_INITIALIZATION_BLOCK.
 */
struct ntasi_nt_gic_sites {
    uint32_t registration_function_rva;
    struct ntasi_nt_hook_site local; /* materialises InitializeLocalUnit */
    struct ntasi_nt_hook_site line;  /* materialises SetLineState        */
    uint32_t initialize_local_rva;
    uint32_t set_line_state_rva;
    uint32_t known_type;
    uint32_t capabilities;
};

/*
 * Locate the GICv3 registration template: the unique caller of
 * HalpInterruptRegisterController that builds a block with KnownType 5 and
 * materialises both function pointers into it. Returns the two hook sites and
 * the targets they decode to.
 */
enum ntasi_nt_resolve_status
ntasi_nt_resolve_gic_registration(const struct ntasi_nt_image *image,
                                  uint32_t register_controller_rva,
                                  struct ntasi_nt_gic_sites *out);

/*
 * Find the unique adjacent `adrp Xn, page` / `add Xd, Xn, #lo12` pair whose
 * decoded target is `target_rva` and whose destination register is
 * `required_rd`. This is how a hook site is located from the function address
 * it materialises.
 */
enum ntasi_nt_resolve_status
ntasi_nt_resolve_adrp_add_site(const struct ntasi_nt_image *image,
                               uint32_t target_rva, uint32_t required_rd,
                               struct ntasi_nt_hook_site *out);

/*
 * Find the unique `bl` whose decoded target is `target_rva`.
 */
enum ntasi_nt_resolve_status
ntasi_nt_resolve_bl_site(const struct ntasi_nt_image *image,
                         uint32_t target_rva, uint32_t *rva_out,
                         uint32_t *insn_out);

/*
 * Find the unique naturally-aligned QWORD in a writable data section whose
 * live value is `value`. Used to locate HalpInterruptController and
 * HalpInterruptIpiLines from the carrier records they currently point at.
 *
 * `list_head_rva` names the LIST_ENTRY the records are linked on; its two
 * links are not candidates.  With one controller registered both of them hold
 * the record's address, so without this HalpInterruptController is always
 * ambiguous (MEASURED on 26100.10248).
 */
enum ntasi_nt_resolve_status
ntasi_nt_resolve_data_pointer_slot(const struct ntasi_nt_image *image,
                                   uint64_t value, uint32_t list_head_rva,
                                   uint32_t *rva_out);

/* AArch64 decode helpers, shared with the tests. */
int ntasi_nt_is_adrp(uint32_t insn);
int ntasi_nt_is_add_imm64(uint32_t insn);
int ntasi_nt_is_bl(uint32_t insn);
uint32_t ntasi_nt_adrp_target(uint32_t rva, uint32_t insn);
uint32_t ntasi_nt_bl_target(uint32_t rva, uint32_t insn);
uint32_t ntasi_nt_reg_rd(uint32_t insn);
uint32_t ntasi_nt_reg_rn(uint32_t insn);
uint32_t ntasi_nt_add_imm12(uint32_t insn);

#ifdef __cplusplus
}
#endif

#endif /* NTASI_NT_KERNEL_RESOLVE_H */
