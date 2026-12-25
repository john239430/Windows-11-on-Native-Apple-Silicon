/* SPDX-License-Identifier: MIT */
/*
 * Corpus gate for the dynamic ntoskrnl resolver.
 *
 * Maps a real ntoskrnl.exe from disk into the RVA layout the loader would
 * produce, runs ntasi_nt_resolve_* over it, and prints what it found.
 *
 *   nt_resolve_check <ntoskrnl.exe> [name=0xRVA ...]
 *
 * Builds whose PE identity appears in kKnownBuilds are asserted field by
 * field against the RVAs the HAL extension pins for them, so a hand-verified
 * kernel acts as an oracle for the resolver rather than the other way round.
 * Any other build is resolved and printed: resolution must still succeed and
 * be unambiguous, but there is nothing to compare it to. That is the check to
 * run against a kernel Windows Update just installed.
 *
 * Expectations passed on the command line override the table, for probing a
 * build before its RVAs are added here.
 *
 * This is a host tool: no WDK, no MMIO, no hardware.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nt_kernel_resolve.h"

/* The frame setups that tell the two gate-referencing functions apart. */
static const uint8_t kControllerPrologue[16] = {
    0x7f, 0x23, 0x03, 0xd5, 0xfd, 0x7b, 0xbc, 0xa9,
    0xf3, 0x53, 0x01, 0xa9, 0xf5, 0x5b, 0x02, 0xa9,
};
static const uint8_t kLinePrologue[16] = {
    0x7f, 0x23, 0x03, 0xd5, 0xf3, 0x53, 0xbd, 0xa9,
    0xf5, 0x5b, 0x01, 0xa9, 0xf7, 0x63, 0x02, 0xa9,
};

/*
 * Hand-verified builds. These are the same RVAs gKernelIdentities[] pins in
 * drivers/AicHal, kept here so the resolver is checked against the numbers the
 * driver would otherwise have to be told.
 */
struct known_build {
    const char *label;
    uint32_t timestamp;
    uint32_t checksum;
    uint32_t register_controller;
    uint32_t register_line;
    uint32_t registration_allowed;
    uint32_t mm_get_physical_address;
    uint32_t sweep_icache_range;
    uint32_t psci_start_processor;
    uint32_t psci_start_hook;
    uint32_t gic_local_target;
    uint32_t gic_local_hook;
    uint32_t gic_line_target;
    uint32_t gic_line_hook;
};

static const struct known_build kKnownBuilds[] = {
    {
        "26200.8037 (Win11_25H2_English_Arm64_v2)",
        0x84268839u, 0x00afdee6u,
        0x00498fb0u, 0x004993a0u, 0x00c03c30u,
        0x0039cdc0u, 0x0025bb40u,
        0x0047f8c8u, 0x00a8c2bcu,
        0x004ac190u, 0x004acb84u,
        0x004ad0d0u, 0x004acbd8u,
    },
    {
        "26200.9168 (Windows Update)",
        0x00587f24u, 0x00b0c4deu,
        0x004a0490u, 0x004a0880u, 0x00c03c30u,
        0x003a4a80u, 0x0025c330u,
        0x00486d98u, 0x00a982bcu,
        0x004b3500u, 0x004b3ef4u,
        0x004b4440u, 0x004b3f48u,
    },
    {
        "26100.10248 (Windows Update, J514s)",
        0x36ebf1cfu, 0x00b29c26u,
        0x0049daa0u, 0x0049de90u, 0x00c03c54u,
        0x0039e6d0u, 0x00259710u,
        0x00482978u, 0x00ab12bcu,
        0x004b18a0u, 0x004b2294u,
        0x004b27e0u, 0x004b22e8u,
    },
};

static int gFailures;

static uint16_t rd16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | (uint16_t)((uint16_t)p[1] << 8));
}

static uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static const char *status_name(enum ntasi_nt_resolve_status status)
{
    switch (status) {
    case NTASI_NT_RESOLVE_OK:
        return "OK";
    case NTASI_NT_RESOLVE_BAD_ARGUMENT:
        return "BAD_ARGUMENT";
    case NTASI_NT_RESOLVE_NOT_PE:
        return "NOT_PE";
    case NTASI_NT_RESOLVE_TRUNCATED:
        return "TRUNCATED";
    case NTASI_NT_RESOLVE_TOO_MANY_SECTIONS:
        return "TOO_MANY_SECTIONS";
    case NTASI_NT_RESOLVE_NO_EXPORT:
        return "NO_EXPORT";
    case NTASI_NT_RESOLVE_NOT_FOUND:
        return "NOT_FOUND";
    case NTASI_NT_RESOLVE_AMBIGUOUS:
        return "AMBIGUOUS";
    }
    return "?";
}

/*
 * Build the loaded-image view: header page plus every section placed at its
 * RVA, which is exactly what the resolver sees on a live system.
 */
static uint8_t *map_image(const char *path, uint32_t *size_out)
{
    FILE *file = fopen(path, "rb");
    long file_size;
    uint8_t *raw;
    uint8_t *flat;
    uint32_t pe_offset;
    uint32_t opt;
    uint32_t opt_size;
    uint32_t sections;
    uint32_t headers;
    uint32_t image_size;
    uint32_t index;
    size_t got;

    if (file == NULL) {
        return NULL;
    }
    if (fseek(file, 0, SEEK_END) != 0) {
        fclose(file);
        return NULL;
    }
    file_size = ftell(file);
    if (file_size <= 0x1000) {
        fclose(file);
        return NULL;
    }
    rewind(file);
    raw = (uint8_t *)malloc((size_t)file_size);
    if (raw == NULL) {
        fclose(file);
        return NULL;
    }
    got = fread(raw, 1, (size_t)file_size, file);
    fclose(file);
    if (got != (size_t)file_size) {
        free(raw);
        return NULL;
    }

    if (rd16(raw) != 0x5a4du) {
        free(raw);
        return NULL;
    }
    pe_offset = rd32(raw + 0x3c);
    opt = pe_offset + 24u;
    opt_size = rd16(raw + pe_offset + 20);
    sections = rd16(raw + pe_offset + 6);
    headers = rd32(raw + opt + 60);
    image_size = rd32(raw + opt + 56);
    flat = (uint8_t *)calloc(1, image_size);
    if (flat == NULL) {
        free(raw);
        return NULL;
    }
    if (headers > (uint32_t)file_size || headers > image_size) {
        free(raw);
        free(flat);
        return NULL;
    }
    memcpy(flat, raw, headers);
    for (index = 0; index < sections; ++index) {
        const uint8_t *entry = raw + opt + opt_size + index * 40u;
        uint32_t rva = rd32(entry + 12);
        uint32_t raw_size = rd32(entry + 16);
        uint32_t raw_ptr = rd32(entry + 20);

        if (rva >= image_size || raw_size == 0u) {
            continue;
        }
        if (raw_ptr > (uint32_t)file_size ||
            raw_size > (uint32_t)file_size - raw_ptr) {
            continue;
        }
        if (raw_size > image_size - rva) {
            raw_size = image_size - rva;
        }
        memcpy(flat + rva, raw + raw_ptr, raw_size);
    }
    free(raw);
    *size_out = image_size;
    return flat;
}

static void expect(const char *label, uint32_t got, uint32_t want, int checked)
{
    if (!checked) {
        printf("  %-26s %#010x\n", label, got);
        return;
    }
    if (got == want) {
        printf("  %-26s %#010x  OK\n", label, got);
        return;
    }
    printf("  %-26s %#010x  MISMATCH (expected %#010x)\n", label, got, want);
    ++gFailures;
}

struct expectation {
    const char *name;
    uint32_t value;
    int present;
};

static uint32_t lookup(struct expectation *table, size_t count,
                       const char *name, int *present)
{
    size_t index;

    for (index = 0; index < count; ++index) {
        if (table[index].present && strcmp(table[index].name, name) == 0) {
            *present = 1;
            return table[index].value;
        }
    }
    *present = 0;
    return 0;
}

int main(int argc, char **argv)
{
    uint8_t *flat;
    uint32_t size = 0;
    struct ntasi_nt_image image;
    struct ntasi_nt_static_symbols symbols;
    enum ntasi_nt_resolve_status status;
    struct expectation expectations[16];
    size_t expectation_count = 0;
    const struct known_build *known = NULL;
    size_t index;
    int argi;
    int present;
    uint32_t want;

    if (argc < 2) {
        fprintf(stderr, "usage: %s <ntoskrnl.exe> [name=0xRVA ...]\n",
                argv[0]);
        return 2;
    }
    memset(expectations, 0, sizeof(expectations));
    for (argi = 2; argi < argc; ++argi) {
        char *equals = strchr(argv[argi], '=');

        if (equals == NULL ||
            expectation_count >=
                sizeof(expectations) / sizeof(expectations[0])) {
            fprintf(stderr, "bad expectation: %s\n", argv[argi]);
            return 2;
        }
        *equals = '\0';
        expectations[expectation_count].name = argv[argi];
        expectations[expectation_count].value =
            (uint32_t)strtoul(equals + 1, NULL, 0);
        expectations[expectation_count].present = 1;
        ++expectation_count;
    }

    flat = map_image(argv[1], &size);
    if (flat == NULL) {
        fprintf(stderr, "cannot map %s as an ARM64 PE image\n", argv[1]);
        return 2;
    }

    status = ntasi_nt_image_parse(flat, size, 0, &image);
    if (status != NTASI_NT_RESOLVE_OK) {
        fprintf(stderr, "image parse failed: %s\n", status_name(status));
        free(flat);
        return 1;
    }
    printf("%s\n", argv[1]);
    printf("  timestamp %#010x checksum %#010x size %#010x sections %u\n",
           image.timestamp, image.checksum, image.image_size,
           image.section_count);

    status = ntasi_nt_resolve_static(&image, kControllerPrologue,
                                     kLinePrologue, &symbols);
    if (status != NTASI_NT_RESOLVE_OK) {
        printf("  static resolution FAILED: %s\n", status_name(status));
        free(flat);
        return 1;
    }

    /*
     * Identify the build so a hand-verified kernel asserts rather than merely
     * reports. Anything unrecognised still has to resolve cleanly.
     */
    for (index = 0; index < sizeof(kKnownBuilds) / sizeof(kKnownBuilds[0]);
         ++index) {
        if (kKnownBuilds[index].timestamp == image.timestamp &&
            kKnownBuilds[index].checksum == image.checksum) {
            known = &kKnownBuilds[index];
            break;
        }
    }
    if (known != NULL) {
        printf("  known build: %s\n", known->label);
    } else {
        printf("  UNKNOWN build: resolving only, nothing to compare against\n");
    }

#define FIELD(name, got)                                                     \
    do {                                                                     \
        want = lookup(expectations, expectation_count, #name, &present);     \
        if (!present && known != NULL) {                                     \
            want = known->name;                                              \
            present = 1;                                                     \
        }                                                                    \
        expect(#name, (got), want, present);                                 \
    } while (0)

    FIELD(register_controller, symbols.register_controller_rva);
    FIELD(register_line, symbols.register_line_rva);
    FIELD(registration_allowed, symbols.registration_allowed_rva);
    FIELD(mm_get_physical_address, symbols.mm_get_physical_address_rva);
    FIELD(sweep_icache_range, symbols.sweep_icache_range_rva);
    FIELD(psci_start_processor, symbols.psci_start_processor_rva);
    FIELD(psci_start_hook, symbols.psci_start_hook_rva);
    printf("  %-26s %#010x\n", "psci_start_bl(original)",
           symbols.psci_start_bl);

    /*
     * The GICv3 registration template, and with it both hook sites and the
     * function pointers they materialise, comes from image bytes alone -- the
     * hooks are installed before any controller has registered.
     */
    {
        struct ntasi_nt_gic_sites gic;

        status = ntasi_nt_resolve_gic_registration(
            &image, symbols.register_controller_rva, &gic);
        if (status != NTASI_NT_RESOLVE_OK) {
            printf("  gic registration FAILED: %s\n", status_name(status));
            ++gFailures;
        } else {
            printf("  gic template at %#010x KnownType %u Capabilities "
                   "%#x\n",
                   gic.registration_function_rva, gic.known_type,
                   gic.capabilities);
            FIELD(gic_local_target, gic.initialize_local_rva);
            FIELD(gic_local_hook, gic.local.rva);
            printf("      original insns %#010x %#010x\n", gic.local.insn0,
                   gic.local.insn1);
            FIELD(gic_line_target, gic.set_line_state_rva);
            FIELD(gic_line_hook, gic.line.rva);
            printf("      original insns %#010x %#010x\n", gic.line.insn0,
                   gic.line.insn1);
        }
    }
#undef FIELD

    free(flat);
    if (gFailures != 0) {
        printf("nt_resolve_check: %d MISMATCH(es)\n", gFailures);
        return 1;
    }
    printf("nt_resolve_check: OK\n");
    return 0;
}
