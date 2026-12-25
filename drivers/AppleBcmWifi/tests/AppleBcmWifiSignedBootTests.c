/* SPDX-License-Identifier: MIT */
/*
 * Host tests for the Apple signed-firmware boot construction:
 * AppleBcmWifiNvramStrip() and AppleBcmWifiBuildFirmwareFooters().
 *
 * WHY THESE ARE BYTE-EXACT RATHER THAN STRUCTURAL. The failure this code
 * exists to fix -- 2026-08-01, stage 10, STATUS_IO_DEVICE_ERROR -- was
 * invisible from outside the chip: the image was copied, the CA7 was
 * released, and nothing ever published a shared-info address. There is no
 * observable difference between "the trailer is one word out of place" and
 * "the firmware is the wrong image", so a test that only checks that the code
 * runs would have caught nothing. Every address, every footer word and every
 * byte of the memory map is therefore pinned against values derived
 * INDEPENDENTLY from AsahiLinux/linux `asahi` e8efe09 pcie.c:1866-2043 and
 * firmware.c:395-448, using the real staged artefact sizes:
 *
 *     tokara.trx                        2 270 871 bytes
 *     tokara.sig                              204 bytes
 *     P-tokara-X3_M-WLMT_V-u__m-4.7.txt    22 780 bytes -> 22 788 stripped
 *     RAM window                    0x200000 + 0x2e0000 (m1n1 4388 map)
 *
 * The builder never reads the firmware bytes -- only its LENGTH -- so the
 * 2.2 MB image does not have to be present for these to be exact.
 */

#include "AppleBcmWifiSignedBoot.h"
#include "AppleBcmWifiCore.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures;

#define CHECK(condition, message)                                             \
    do {                                                                      \
        if (!(condition)) {                                                   \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, (message));        \
            failures++;                                                       \
        }                                                                     \
    } while (0)

/* The real J414s BCM4388 RAM window: m1n1 WLANBackplane4388.SRAM_BASE /
 * SRAM_SIZE (trace_wlan.py:458-460), confirmed against the live sys_mem bank
 * walk (ram_size_derived 0x2e0000 in the 2026-08-01 telemetry). */
#define RAM_BASE 0x200000u
#define RAM_SIZE 0x2e0000u
#define RAM_TOP (RAM_BASE + RAM_SIZE)
/* Real staged sizes. */
#define FW_LENGTH 2270871u
#define SIG_LENGTH 204u
#define NVRAM_STRIPPED 22788u

static uint32_t
Le32(const uint8_t *Bytes)
{
    return (uint32_t)Bytes[0] | ((uint32_t)Bytes[1] << 8) |
           ((uint32_t)Bytes[2] << 16) | ((uint32_t)Bytes[3] << 24);
}

/* ======================================================================
 * NVRAM preparation
 * ====================================================================== */

/*
 * THE BUG THIS PINS. Before 2026-08-01 the driver pushed the staged NVRAM
 * file VERBATIM -- 22 780 bytes of newline-separated text -- and then wrote a
 * token computed from that raw length. brcmf_fw_nvram_strip()
 * (firmware.c:395-448) does none of those things: it drops comments and blank
 * lines, turns each record into a NUL-terminated string, pads to a 4-byte
 * boundary and appends the complement-length token, and it is the PADDED
 * length that the token encodes.
 *
 * Expected output derived by hand from firmware.c, not from this
 * implementation:
 *
 *   "# comment line"    -> dropped ('#' opens a comment, firmware.c:71-72)
 *   "NVRAMRev=$Rev: 1 $"-> kept; spaces inside a VALUE are ordinary chars
 *   ""                  -> dropped (IDLE sees '\n', firmware.c:88-89)
 *   "boardrev=0x1100\r" -> kept without the CR, and sets boardrev_found
 *   "key with space=1"  -> dropped (' ' in a KEY, firmware.c:134-138)
 *   "RAW1=abc"          -> dropped (firmware.c:112-114)
 *   "foo=bar"           -> kept
 *
 * 19 + 16 + 8 = 43 bytes of records; roundup(43+1,4) = 44; token = 44/4 = 11,
 * encoded (~11 << 16) | 11 = 0xfff4000b; total 48.
 */
static void
TestNvramStripProducesTheReferenceBytes(void)
{
    static const char source[] = "# comment line\n"
                                 "NVRAMRev=$Rev: 1 $\n"
                                 "\n"
                                 "boardrev=0x1100\r\n"
                                 "key with space=1\n"
                                 "RAW1=abc\n"
                                 "foo=bar\n";
    static const uint8_t expected[] = {
        'N',  'V',  'R',  'A',  'M',  'R',  'e', 'v', '=',  '$',  'R',  'e',
        'v',  ':',  ' ',  '1',  ' ',  '$',  0,   'b', 'o',  'a',  'r',  'd',
        'r',  'e',  'v',  '=',  '0',  'x',  '1', '1', '0',  '0',  0,    'f',
        'o',  'o',  '=',  'b',  'a',  'r',  0,   0,   0x0b, 0x00, 0xf4, 0xff,
    };
    uint8_t out[512];
    uint32_t length = 0;
    uint32_t detail = 0xffffffffu;

    memset(out, 0xcc, sizeof(out));
    CHECK(AppleBcmWifiNvramStrip((const uint8_t *)source,
                                 (uint32_t)(sizeof(source) - 1u), out,
                                 sizeof(out), &length, &detail),
          "a well-formed NVRAM file must strip");
    CHECK(detail == (uint32_t)APPLE_BCM_WIFI_NVRAM_OK, "detail OK");
    CHECK(length == sizeof(expected), "48 bytes: 43 records, padded to 44, +4");
    CHECK(memcmp(out, expected, sizeof(expected)) == 0,
          "the stripped image must match firmware.c byte for byte");
    CHECK(Le32(&out[44]) == 0xfff4000bu,
          "the token is (~(len/4) << 16) | (len/4) over the PADDED length");
    /* The token must land on the last word, because that word is the one the
     * firmware overwrites with its shared-info address. */
    CHECK(Le32(&out[length - 4u]) == 0xfff4000bu, "the token is last");
}

/* brcmf_fw_add_defaults() (firmware.c:369-380) appends boardrev=0xff when the
 * file carries none. 8 bytes of records + 14 = 22; roundup(23,4) = 24;
 * token = 6 -> 0xfff90006; total 28. */
static void
TestNvramStripAddsTheDefaultBoardrev(void)
{
    static const char source[] = "a=1\nb=2\n";
    uint8_t out[256];
    uint32_t length = 0;
    uint32_t detail = 0;

    CHECK(AppleBcmWifiNvramStrip((const uint8_t *)source,
                                 (uint32_t)(sizeof(source) - 1u), out,
                                 sizeof(out), &length, &detail),
          "strip succeeds");
    CHECK(length == 28u, "24 padded bytes plus the 4-byte token");
    CHECK(memcmp(out, "a=1\0b=2\0boardrev=0xff\0", 22) == 0,
          "the default boardrev record is appended verbatim");
    CHECK(Le32(&out[24]) == 0xfff90006u, "token over the padded length");
}

/*
 * Multi-device NVRAM. brcmf_fw_strip_multi_v1/v2 (firmware.c:230-388) reduce
 * these to one device; that reduction is deliberately not ported, so the only
 * correct answer is a named refusal -- never an image whose devpath selection
 * never ran.
 */
static void
TestNvramStripRefusesMultiDevice(void)
{
    uint8_t out[256];
    uint32_t length = 0xffffffffu;
    uint32_t detail = 0;
    static const char v1[] = "devpath0=pcie/1/4/\n0:boardrev=0x1100\n";
    static const char v2[] = "pcie/1/4/boardrev=0x1100\n";

    CHECK(!AppleBcmWifiNvramStrip((const uint8_t *)v1,
                                  (uint32_t)(sizeof(v1) - 1u), out,
                                  sizeof(out), &length, &detail),
          "a devpath NVRAM must be refused");
    CHECK(detail == (uint32_t)APPLE_BCM_WIFI_NVRAM_MULTI_DEVICE_V1,
          "and must say WHICH multi-device form it was");
    CHECK(length == 0, "a refusal reports no length");

    CHECK(!AppleBcmWifiNvramStrip((const uint8_t *)v2,
                                  (uint32_t)(sizeof(v2) - 1u), out,
                                  sizeof(out), &length, &detail),
          "a pcie/ NVRAM must be refused");
    CHECK(detail == (uint32_t)APPLE_BCM_WIFI_NVRAM_MULTI_DEVICE_V2,
          "v2 detail");
}

static void
TestNvramStripFailsClosedOnJunk(void)
{
    uint8_t out[256];
    uint32_t length = 0;
    uint32_t detail = 0;
    static const char comments[] = "# only comments\n# and more\n";

    CHECK(!AppleBcmWifiNvramStrip((const uint8_t *)comments,
                                  (uint32_t)(sizeof(comments) - 1u), out,
                                  sizeof(out), &length, &detail),
          "a file with no records is empty, not a zero-length image");
    CHECK(detail == (uint32_t)APPLE_BCM_WIFI_NVRAM_EMPTY, "EMPTY");

    CHECK(!AppleBcmWifiNvramStrip((const uint8_t *)comments,
                                  (uint32_t)(sizeof(comments) - 1u), out, 4u,
                                  &length, &detail),
          "an output buffer smaller than the documented capacity is refused");
    CHECK(detail == (uint32_t)APPLE_BCM_WIFI_NVRAM_CAPACITY, "CAPACITY");

    CHECK(!AppleBcmWifiNvramStrip(NULL, 10u, out, sizeof(out), &length,
                                  &detail),
          "a NULL input is refused");
}

/*
 * The capacity macro must be large enough for the worst case it claims:
 * every byte of the input surviving as a record, plus the default boardrev,
 * plus padding and token. A file of single-character keys is the densest
 * possible expansion (each "a=b\n" of 4 becomes "a=b\0" of 4), so equality of
 * lengths is the bound to beat.
 */
static void
TestNvramStripCapacityMacroIsSufficient(void)
{
    enum { RECORDS = 200 };
    uint8_t source[RECORDS * 4];
    uint8_t out[APPLE_BCM_WIFI_NVRAM_STRIP_CAPACITY(sizeof(source))];
    uint32_t length = 0;
    uint32_t detail = 0;
    size_t index;

    for (index = 0; index < RECORDS; index++) {
        source[index * 4u] = (uint8_t)('a' + (index % 26u));
        source[index * 4u + 1u] = '=';
        source[index * 4u + 2u] = (uint8_t)('0' + (index % 10u));
        source[index * 4u + 3u] = '\n';
    }
    CHECK(AppleBcmWifiNvramStrip(source, (uint32_t)sizeof(source), out,
                                 sizeof(out), &length, &detail),
          "the documented capacity must always be enough");
    CHECK(detail == (uint32_t)APPLE_BCM_WIFI_NVRAM_OK, "OK");
    CHECK(length <= sizeof(out), "and the result must fit inside it");
}

/* ======================================================================
 * The rTLV trailer
 * ====================================================================== */

static void
FillNvram(uint8_t *Buffer, uint32_t Length)
{
    uint32_t index;

    for (index = 0; index < Length; index++)
        Buffer[index] = (uint8_t)(index & 0xffu);
}

/*
 * THE LAYOUT, PINNED AGAINST THE REAL ARTEFACTS.
 *
 * Independently derived from pcie.c:1917-2017 with the staged sizes:
 *
 *   top        = 0x200000 + 0x2e0000                  = 0x4e0000
 *   heap_start = ALIGN(0x200000 + 2270871 + 0x1000,4) = 0x42b698
 *   heap_end   = heap_start + 0x10000                 = 0x43b698
 *   nvram      = top - 22788                          = 0x4da6fc
 *   seed       = nvram - (0x100 + 8)                  = 0x4da5f4
 *   signature  = seed  - (204 + 8)                    = 0x4da520
 *   vstatus    = sig   - (0x28 + 8)                   = 0x4da4f0
 *   memmap     = vstat - (88 + 8)                     = 0x4da490
 *   terminator = memmap - 8                           = 0x4da488
 */
static void
TestSignedLayoutMatchesTheReferenceAddresses(void)
{
    static uint8_t nvram[NVRAM_STRIPPED];
    static uint8_t signature[SIG_LENGTH];
    static uint8_t seed[APPLE_BCM_WIFI_RANDOM_SEED_LENGTH];
    static uint8_t image[64 * 1024];
    struct apple_bcm_wifi_footer_layout layout;
    size_t index;

    FillNvram(nvram, sizeof(nvram));
    for (index = 0; index < sizeof(signature); index++)
        signature[index] = (uint8_t)(0xa0u + (index & 0x0fu));
    memset(seed, 0x5a, sizeof(seed));

    CHECK(AppleBcmWifiBuildFirmwareFooters(
              RAM_BASE, RAM_SIZE, FW_LENGTH, nvram, (uint32_t)sizeof(nvram),
              seed, (uint32_t)sizeof(seed), signature,
              (uint32_t)sizeof(signature), image, sizeof(image), &layout),
          "the real staged sizes must lay out");

    CHECK(layout.boot_path == (uint32_t)APPLE_BCM_WIFI_BOOT_PATH_SIGNED,
          "a signature present means the SIGNED path");
    CHECK(layout.skip_reset_vector == 1,
          "the signed path must set skip_reset_vector (pcie.c:2015)");
    CHECK(layout.heap_start == 0x42b698u, "heap start");
    CHECK(layout.heap_end == 0x43b698u, "heap end");
    CHECK(layout.nvram_address == 0x4da6fcu, "NVRAM at top - its length");
    CHECK(layout.seed_address == 0x4da5f4u, "seed payload");
    CHECK(layout.signature_address == 0x4da520u, "signature payload");
    CHECK(layout.vstatus_address == 0x4da4f0u, "verification area");
    CHECK(layout.memmap_address == 0x4da490u, "memory map");
    CHECK(layout.end_address == 0x4da488u, "terminator footer");
    CHECK(layout.address == 0x4da488u, "the trailer bottom is the terminator");
    CHECK(layout.image_length == RAM_TOP - 0x4da488u, "23416 bytes");
    CHECK(layout.image_length == 23416u, "and that number is 23416");
    CHECK(layout.clear_address == RAM_BASE + FW_LENGTH, "clear starts at fw end");
    CHECK(layout.clear_length == 0x4da488u - (RAM_BASE + FW_LENGTH),
          "and runs up to the trailer (pcie.c:2098-2099)");
    CHECK(layout.failed_step == (uint32_t)APPLE_BCM_WIFI_SIGNED_STEP_COMPLETE,
          "a success reports COMPLETE, not NONE");
}

/*
 * THE FOOTER ENCODING. pcie.c:1934-1945. The seed carries a BARE length; every
 * other record carries length | ((length ^ 0xffff) << 16). Getting this
 * backwards writes a structurally valid trailer that the bootloader rejects,
 * with no other symptom -- which is the exact failure mode this whole file
 * exists to make impossible.
 */
static void
TestFooterWordsMatchTheReferenceEncoding(void)
{
    static uint8_t nvram[NVRAM_STRIPPED];
    static uint8_t signature[SIG_LENGTH];
    static uint8_t seed[APPLE_BCM_WIFI_RANDOM_SEED_LENGTH];
    static uint8_t image[64 * 1024];
    struct apple_bcm_wifi_footer_layout layout;
    const uint8_t *footer;

    FillNvram(nvram, sizeof(nvram));
    memset(signature, 0xa5, sizeof(signature));
    memset(seed, 0x5a, sizeof(seed));
    CHECK(AppleBcmWifiBuildFirmwareFooters(
              RAM_BASE, RAM_SIZE, FW_LENGTH, nvram, (uint32_t)sizeof(nvram),
              seed, (uint32_t)sizeof(seed), signature,
              (uint32_t)sizeof(signature), image, sizeof(image), &layout),
          "layout");

#define FOOTER_AT(payload, aligned)                                           \
    (&image[(payload) - layout.image_address + (aligned)])

    footer = FOOTER_AT(layout.seed_address, 0x100u);
    CHECK(Le32(&footer[0]) == 0x00000100u,
          "the SEED length field is BARE -- no complement (pcie.c:1938-1939)");
    CHECK(Le32(&footer[4]) == APPLE_BCM_WIFI_RANDOM_SEED_MAGIC,
          "seed magic 0xfeedc0de");

    footer = FOOTER_AT(layout.signature_address, SIG_LENGTH);
    CHECK(Le32(&footer[0]) == 0xff3300ccu,
          "204 | ((204 ^ 0xffff) << 16) == 0xff3300cc");
    CHECK(Le32(&footer[4]) == APPLE_BCM_WIFI_FW_SIG_MAGIC,
          "signature magic 0xfeedfe51");

    footer = FOOTER_AT(layout.vstatus_address, APPLE_BCM_WIFI_VSTATUS_SIZE);
    CHECK(Le32(&footer[0]) == 0xffd70028u, "0x28 complement-encoded");
    CHECK(Le32(&footer[4]) == APPLE_BCM_WIFI_VSTATUS_MAGIC,
          "vstatus magic 0xfeedfe54");

    footer = FOOTER_AT(layout.memmap_address, APPLE_BCM_WIFI_MEMMAP_SIZE);
    CHECK(Le32(&footer[0]) == 0xffa70058u, "88 complement-encoded");
    CHECK(Le32(&footer[4]) == APPLE_BCM_WIFI_MEMMAP_MAGIC,
          "memmap magic 0xfeedfe53");

    footer = FOOTER_AT(layout.end_address, 0u);
    CHECK(Le32(&footer[0]) == 0xffff0000u,
          "a zero-length record still carries the complement of zero");
    CHECK(Le32(&footer[4]) == APPLE_BCM_WIFI_END_MAGIC,
          "terminator magic 0xfeed0e2d");
#undef FOOTER_AT
}

/*
 * THE MEMORY MAP. pcie.c:1892-1904 declares eleven {start,end} regions in a
 * fixed order, memset to zero at pcie.c:1980, and brcmf_pcie_add_signature()
 * fills exactly four of them. The .end of sig and vstatus is captured BEFORE
 * their allocation and the .start AFTER, so each region spans its payload AND
 * its footer -- an ordering that is easy to "tidy up" into something the
 * bootloader will not accept.
 */
static void
TestMemoryMapContents(void)
{
    static uint8_t nvram[NVRAM_STRIPPED];
    static uint8_t signature[SIG_LENGTH];
    static uint8_t seed[APPLE_BCM_WIFI_RANDOM_SEED_LENGTH];
    static uint8_t image[64 * 1024];
    struct apple_bcm_wifi_footer_layout layout;
    const uint8_t *map;
    uint32_t region[APPLE_BCM_WIFI_MEMMAP_REGION_COUNT * 2u];
    size_t index;

    FillNvram(nvram, sizeof(nvram));
    memset(signature, 0xa5, sizeof(signature));
    memset(seed, 0x5a, sizeof(seed));
    CHECK(AppleBcmWifiBuildFirmwareFooters(
              RAM_BASE, RAM_SIZE, FW_LENGTH, nvram, (uint32_t)sizeof(nvram),
              seed, (uint32_t)sizeof(seed), signature,
              (uint32_t)sizeof(signature), image, sizeof(image), &layout),
          "layout");

    map = &image[layout.memmap_address - layout.image_address];
    for (index = 0; index < APPLE_BCM_WIFI_MEMMAP_REGION_COUNT * 2u; index++)
        region[index] = Le32(&map[index * 4u]);

    /* reset_vec, int_vec, rom, mmap: never assigned, so still zero. */
    CHECK(region[0] == 0 && region[1] == 0, "reset_vec stays zero");
    CHECK(region[2] == 0 && region[3] == 0, "int_vec stays zero");
    CHECK(region[4] == 0 && region[5] == 0, "rom stays zero");
    CHECK(region[6] == 0 && region[7] == 0, "mmap stays zero");
    /* vstatus (index 4): [start, end) spans the 0x28 payload AND its footer,
     * so end - start == 0x28 + 8. */
    CHECK(region[8] == layout.vstatus_address, "vstatus.start");
    CHECK(region[9] == layout.signature_address, "vstatus.end == sig.start");
    CHECK(region[9] - region[8] == APPLE_BCM_WIFI_VSTATUS_SIZE +
                                       APPLE_BCM_WIFI_RTLV_FOOTER_SIZE,
          "vstatus spans payload + footer, not payload alone");
    /* fw (index 5). */
    CHECK(region[10] == RAM_BASE, "fw.start is rambase");
    CHECK(region[11] == RAM_BASE + FW_LENGTH, "fw.end is rambase + fw_size");
    /* sig (index 6). */
    CHECK(region[12] == layout.signature_address, "sig.start");
    CHECK(region[13] == layout.seed_address, "sig.end is where the seed began");
    CHECK(region[13] - region[12] ==
              SIG_LENGTH + APPLE_BCM_WIFI_RTLV_FOOTER_SIZE,
          "sig spans payload + footer");
    /* heap (index 7). */
    CHECK(region[14] == 0x42b698u, "heap.start");
    CHECK(region[15] == 0x43b698u, "heap.end");
    CHECK(region[15] - region[14] == APPLE_BCM_WIFI_BL_HEAP_SIZE, "heap size");
    /* stack, prng, nvram: never assigned. */
    CHECK(region[16] == 0 && region[17] == 0, "stack stays zero");
    CHECK(region[18] == 0 && region[19] == 0, "prng stays zero");
    CHECK(region[20] == 0 && region[21] == 0, "nvram region stays zero");
}

/* The payloads themselves must be where the layout says, and the verification
 * area must be ZEROED by the host (pcie.c:2008) -- the bootloader writes its
 * verdict there, and a non-zero starting value would be indistinguishable
 * from one. */
static void
TestPayloadsLandWhereTheLayoutSays(void)
{
    static uint8_t nvram[NVRAM_STRIPPED];
    static uint8_t signature[SIG_LENGTH];
    static uint8_t seed[APPLE_BCM_WIFI_RANDOM_SEED_LENGTH];
    static uint8_t image[64 * 1024];
    struct apple_bcm_wifi_footer_layout layout;
    size_t index;
    int vstatusIsZero = 1;

    FillNvram(nvram, sizeof(nvram));
    for (index = 0; index < sizeof(signature); index++)
        signature[index] = (uint8_t)(index ^ 0x3cu);
    for (index = 0; index < sizeof(seed); index++)
        seed[index] = (uint8_t)(index ^ 0x77u);
    memset(image, 0xee, sizeof(image));

    CHECK(AppleBcmWifiBuildFirmwareFooters(
              RAM_BASE, RAM_SIZE, FW_LENGTH, nvram, (uint32_t)sizeof(nvram),
              seed, (uint32_t)sizeof(seed), signature,
              (uint32_t)sizeof(signature), image, sizeof(image), &layout),
          "layout");

    CHECK(memcmp(&image[layout.nvram_address - layout.image_address], nvram,
                 sizeof(nvram)) == 0,
          "the NVRAM image is copied verbatim to top-of-RAM");
    CHECK(memcmp(&image[layout.seed_address - layout.image_address], seed,
                 sizeof(seed)) == 0,
          "the seed bytes are the caller's, not re-derived");
    CHECK(memcmp(&image[layout.signature_address - layout.image_address],
                 signature, sizeof(signature)) == 0,
          "the signature is copied verbatim");
    for (index = 0; index < APPLE_BCM_WIFI_VSTATUS_SIZE; index++) {
        if (image[layout.vstatus_address - layout.image_address + index] != 0)
            vstatusIsZero = 0;
    }
    CHECK(vstatusIsZero, "the verification area must be handed over ZEROED");

    /* The last four bytes of the emitted image are the last four bytes of the
     * NVRAM -- i.e. its complement-length token, sitting on the ramsize-4
     * word the firmware overwrites with its shared-info address. */
    CHECK(memcmp(&image[layout.image_length - 4u], &nvram[sizeof(nvram) - 4u],
                 4u) == 0,
          "the NVRAM token owns the top-of-RAM word");
}

/*
 * The unsigned path. Upstream reaches it when linux-firmware has no .sig
 * (pcie.c:2036-2040): seed only, no signature/vstatus/memmap/terminator, and
 * -- critically -- skip_reset_vector stays FALSE, so the reset vector IS
 * written. The builder must model that faithfully even though this driver
 * refuses to take it on 4387/4388, because the difference between the two
 * paths is exactly what the telemetry now reports.
 */
static void
TestUnsignedPathIsSeedOnlyAndKeepsTheResetVector(void)
{
    static uint8_t nvram[NVRAM_STRIPPED];
    static uint8_t seed[APPLE_BCM_WIFI_RANDOM_SEED_LENGTH];
    static uint8_t image[64 * 1024];
    struct apple_bcm_wifi_footer_layout layout;

    FillNvram(nvram, sizeof(nvram));
    memset(seed, 0x11, sizeof(seed));

    CHECK(AppleBcmWifiBuildFirmwareFooters(
              RAM_BASE, RAM_SIZE, FW_LENGTH, nvram, (uint32_t)sizeof(nvram),
              seed, (uint32_t)sizeof(seed), NULL, 0u, image, sizeof(image),
              &layout),
          "no signature is still a valid layout");
    CHECK(layout.boot_path == (uint32_t)APPLE_BCM_WIFI_BOOT_PATH_SEED_ONLY,
          "and it is the SEED_ONLY path");
    CHECK(layout.skip_reset_vector == 0,
          "the unsigned path MUST still force the reset vector");
    CHECK(layout.signature_address == 0 && layout.vstatus_address == 0 &&
              layout.memmap_address == 0 && layout.end_address == 0,
          "no signature means no signature/vstatus/memmap/terminator records");
    CHECK(layout.seed_address == 0x4da5f4u, "the seed still lands at 0x4da5f4");
    CHECK(layout.address == 0x4da5f4u,
          "and the trailer bottom is the seed payload");
}

/*
 * THE BOUND THAT IS NOT THE APERTURE. brcmf_alloc_rtlv() refuses any record
 * that would start below the bootloader heap (pcie.c:1931-1935), and
 * brcmf_pcie_add_signature() separately refuses a memory map that the heap
 * would reach (pcie.c:2004-2005). Both are checks against a firmware-image
 * size, not against BAR2, so a large image is what triggers them.
 */
static void
TestTrailerRefusesToOverlapTheBootloaderHeap(void)
{
    static uint8_t nvram[NVRAM_STRIPPED];
    static uint8_t signature[SIG_LENGTH];
    static uint8_t seed[APPLE_BCM_WIFI_RANDOM_SEED_LENGTH];
    static uint8_t image[64 * 1024];
    struct apple_bcm_wifi_footer_layout layout;
    /* Leave far too little room between the image and the top of RAM. */
    const uint32_t hugeFirmware = RAM_SIZE - 0x2000u;

    FillNvram(nvram, sizeof(nvram));
    memset(signature, 0xa5, sizeof(signature));
    memset(seed, 0x5a, sizeof(seed));

    CHECK(!AppleBcmWifiBuildFirmwareFooters(
              RAM_BASE, RAM_SIZE, hugeFirmware, nvram, (uint32_t)sizeof(nvram),
              seed, (uint32_t)sizeof(seed), signature,
              (uint32_t)sizeof(signature), image, sizeof(image), &layout),
          "a trailer that would sit on the bootloader heap must be refused");
    CHECK(layout.failed_step != (uint32_t)APPLE_BCM_WIFI_SIGNED_STEP_NONE &&
              layout.failed_step !=
                  (uint32_t)APPLE_BCM_WIFI_SIGNED_STEP_COMPLETE,
          "and the refusal must name a substep");
    CHECK(layout.heap_start != 0 && layout.heap_end > layout.heap_start,
          "the heap window is reported even on a refusal, so the record says "
          "what the trailer collided with");
}

static void
TestTrailerRefusesBadInputs(void)
{
    static uint8_t nvram[NVRAM_STRIPPED];
    static uint8_t seed[APPLE_BCM_WIFI_RANDOM_SEED_LENGTH];
    static uint8_t image[64 * 1024];
    struct apple_bcm_wifi_footer_layout layout;
    static uint8_t oversized[APPLE_BCM_WIFI_RTLV_MAX_LENGTH + 8u];

    FillNvram(nvram, sizeof(nvram));
    memset(seed, 0x5a, sizeof(seed));
    memset(oversized, 0x5a, sizeof(oversized));

    /* A seed of the wrong length is a programming error, not something to
     * silently pad: upstream's record is exactly BRCMF_RANDOM_SEED_LENGTH. */
    CHECK(!AppleBcmWifiBuildFirmwareFooters(
              RAM_BASE, RAM_SIZE, FW_LENGTH, nvram, (uint32_t)sizeof(nvram),
              seed, 64u, NULL, 0u, image, sizeof(image), &layout),
          "a short seed is refused");
    CHECK(layout.failed_step == (uint32_t)APPLE_BCM_WIFI_SIGNED_STEP_SEED_RNG,
          "SEED_RNG");

    CHECK(!AppleBcmWifiBuildFirmwareFooters(
              RAM_BASE, RAM_SIZE, FW_LENGTH, nvram, (uint32_t)sizeof(nvram),
              NULL, 0u, NULL, 0u, image, sizeof(image), &layout),
          "no seed at all is refused -- the seed is not optional here");

    /* An rTLV longer than 0xffff cannot be encoded at all (pcie.c:1931). */
    CHECK(!AppleBcmWifiBuildFirmwareFooters(
              RAM_BASE, RAM_SIZE, FW_LENGTH, nvram, (uint32_t)sizeof(nvram),
              seed, (uint32_t)sizeof(seed), oversized,
              (uint32_t)sizeof(oversized), image, sizeof(image), &layout),
          "a signature over 0xffff bytes cannot be encoded");
    CHECK(layout.failed_step ==
              (uint32_t)APPLE_BCM_WIFI_SIGNED_STEP_SIGNATURE_RTLV,
          "SIGNATURE_RTLV");

    /* Too small an output buffer must be refused, not written past. */
    CHECK(!AppleBcmWifiBuildFirmwareFooters(
              RAM_BASE, RAM_SIZE, FW_LENGTH, nvram, (uint32_t)sizeof(nvram),
              seed, (uint32_t)sizeof(seed), NULL, 0u, image, 16u, &layout),
          "an undersized image buffer is refused");
    CHECK(layout.failed_step ==
              (uint32_t)APPLE_BCM_WIFI_SIGNED_STEP_IMAGE_CAPACITY,
          "IMAGE_CAPACITY");

    /* No NVRAM: upstream skips the whole footer construction. */
    CHECK(AppleBcmWifiBuildFirmwareFooters(RAM_BASE, RAM_SIZE, FW_LENGTH, NULL,
                                           0u, seed, (uint32_t)sizeof(seed),
                                           NULL, 0u, image, sizeof(image),
                                           &layout),
          "no NVRAM is a valid (if useless) layout");
    CHECK(layout.boot_path == (uint32_t)APPLE_BCM_WIFI_BOOT_PATH_NO_NVRAM,
          "and it is reported as NO_NVRAM, never as a signed boot");
    CHECK(layout.skip_reset_vector == 0, "so the reset vector is still forced");
    CHECK(layout.image_length == 0, "and there is no trailer to push");
}

/*
 * The whole trailer must be contiguous: every byte between the terminator and
 * the top of RAM belongs to exactly one record or footer. A gap would mean an
 * address was computed twice and the two disagreed.
 */
static void
TestTrailerIsContiguous(void)
{
    static uint8_t nvram[NVRAM_STRIPPED];
    static uint8_t signature[SIG_LENGTH];
    static uint8_t seed[APPLE_BCM_WIFI_RANDOM_SEED_LENGTH];
    static uint8_t image[64 * 1024];
    struct apple_bcm_wifi_footer_layout layout;
    uint32_t total;

    FillNvram(nvram, sizeof(nvram));
    memset(signature, 0xa5, sizeof(signature));
    memset(seed, 0x5a, sizeof(seed));
    CHECK(AppleBcmWifiBuildFirmwareFooters(
              RAM_BASE, RAM_SIZE, FW_LENGTH, nvram, (uint32_t)sizeof(nvram),
              seed, (uint32_t)sizeof(seed), signature,
              (uint32_t)sizeof(signature), image, sizeof(image), &layout),
          "layout");

    total = NVRAM_STRIPPED + (APPLE_BCM_WIFI_RANDOM_SEED_LENGTH + 8u) +
            (SIG_LENGTH + 8u) + (APPLE_BCM_WIFI_VSTATUS_SIZE + 8u) +
            (APPLE_BCM_WIFI_MEMMAP_SIZE + 8u) + 8u;
    CHECK(layout.image_length == total,
          "the trailer is exactly the sum of its records and footers");
    CHECK(layout.end_address + 8u == layout.memmap_address, "end abuts memmap");
    CHECK(layout.memmap_address + APPLE_BCM_WIFI_MEMMAP_SIZE + 8u ==
              layout.vstatus_address,
          "memmap abuts vstatus");
    CHECK(layout.vstatus_address + APPLE_BCM_WIFI_VSTATUS_SIZE + 8u ==
              layout.signature_address,
          "vstatus abuts signature");
    CHECK(layout.signature_address + SIG_LENGTH + 8u == layout.seed_address,
          "signature abuts seed");
    CHECK(layout.seed_address + APPLE_BCM_WIFI_RANDOM_SEED_LENGTH + 8u ==
              layout.nvram_address,
          "seed abuts NVRAM");
    CHECK(layout.nvram_address + NVRAM_STRIPPED == RAM_TOP,
          "and the NVRAM reaches the top of RAM");
}

/* Every rTLV payload is 4-byte aligned, because ALIGN(length,4) is applied
 * before the subtraction (pcie.c:1929). An unaligned signature length must
 * therefore round UP and consume the padding. */
static void
TestUnalignedSignatureLengthRoundsUp(void)
{
    static uint8_t nvram[NVRAM_STRIPPED];
    static uint8_t signature[201];
    static uint8_t seed[APPLE_BCM_WIFI_RANDOM_SEED_LENGTH];
    static uint8_t image[64 * 1024];
    struct apple_bcm_wifi_footer_layout layout;
    const uint8_t *footer;

    FillNvram(nvram, sizeof(nvram));
    memset(signature, 0xa5, sizeof(signature));
    memset(seed, 0x5a, sizeof(seed));
    CHECK(AppleBcmWifiBuildFirmwareFooters(
              RAM_BASE, RAM_SIZE, FW_LENGTH, nvram, (uint32_t)sizeof(nvram),
              seed, (uint32_t)sizeof(seed), signature,
              (uint32_t)sizeof(signature), image, sizeof(image), &layout),
          "layout");
    /* 201 -> 204, so the signature record occupies the same space as the real
     * 204-byte one and every address below it is unchanged. */
    CHECK(layout.signature_address == 0x4da520u, "201 rounds up to 204");
    CHECK((layout.signature_address & 3u) == 0, "payloads are 4-byte aligned");
    footer = &image[layout.signature_address - layout.image_address + 204u];
    CHECK(Le32(&footer[0]) == 0xff3300ccu,
          "and the footer encodes the ALIGNED length, not the raw one");
}

/*
 * The signature requirement. This is the deliberate deviation from upstream
 * (which marks .sig optional for every part), so it is stated as a test
 * rather than left as a comment.
 */
static void
TestSignedFirmwareRequirementByChip(void)
{
    CHECK(AppleBcmWifiChipRequiresSignedFirmware(0x10044388u),
          "BCM4388 (full chipid word) requires signed firmware");
    CHECK(AppleBcmWifiChipRequiresSignedFirmware(0x00004388u), "4388");
    CHECK(!AppleBcmWifiChipRequiresSignedFirmware(0x00074387u),
          "4387 C2 boots unsigned; macOS ships no .sig for it");
    CHECK(!AppleBcmWifiChipRequiresSignedFirmware(0x00004378u),
          "4378 is not required to be signed here");
    CHECK(!AppleBcmWifiChipRequiresSignedFirmware(0x00004355u), "4355");
}

/* ======================================================================
 * Natural alignment -- the 0.12.0.0 bugcheck, as tests
 * ====================================================================== */

/*
 * THE BUGCHECK, RE-ENACTED.
 *
 * 0.12.0.0 took the machine down at device start with
 * SYSTEM_THREAD_EXCEPTION_NOT_HANDLED (0x7E) / STATUS_DATATYPE_MISALIGNMENT:
 * a 32-bit store to BAR2 + 0x42a697 from TcmZero(), clearing the region
 * between the firmware image and the signed-boot trailer.
 *
 * The arithmetic that produced it is the layout builder's own output, so it
 * is checkable here without hardware: clear_address is RamBase +
 * FirmwareLength, and tokara.trx is 2 270 871 bytes -- not a multiple of
 * four. This asserts the number really is odd, so nobody "fixes" the symptom
 * by pretending the region starts aligned.
 */
static void
TestClearRegionIsGenuinelyUnalignedOnThisPart(void)
{
    static uint8_t nvram[NVRAM_STRIPPED];
    static uint8_t signature[SIG_LENGTH];
    static uint8_t seed[APPLE_BCM_WIFI_RANDOM_SEED_LENGTH];
    static uint8_t image[64 * 1024];
    struct apple_bcm_wifi_footer_layout layout;

    FillNvram(nvram, sizeof(nvram));
    memset(signature, 0xa5, sizeof(signature));
    memset(seed, 0x5a, sizeof(seed));
    CHECK(AppleBcmWifiBuildFirmwareFooters(
              RAM_BASE, RAM_SIZE, FW_LENGTH, nvram, (uint32_t)sizeof(nvram),
              seed, (uint32_t)sizeof(seed), signature,
              (uint32_t)sizeof(signature), image, sizeof(image), &layout),
          "layout");

    CHECK(layout.clear_address == 0x42a697u,
          "the step-7 clear starts at RamBase + 2270871 = 0x42a697");
    CHECK(!AppleBcmWifiAccessIsNaturallyAligned(layout.clear_address, 4u),
          "and that address is NOT 4-aligned -- this is the bugcheck. The "
          "bulk TCM helpers must byte-store until aligned, never begin a "
          "32-bit store loop here");
    CHECK(AppleBcmWifiAccessIsNaturallyAligned(layout.clear_address, 1u),
          "byte accesses are always legal, which is why the prologue works");
}

/*
 * Everything the trailer builder emits is accessed as 32-bit words by
 * TcmCopyIn's body and by the verification-status read-back, so every rTLV
 * address it produces must be 4-aligned. ALIGN(length,4) in brcmf_alloc_rtlv
 * is what guarantees it; this asserts the guarantee rather than trusting it,
 * including for a signature length that is not a multiple of four.
 */
static void
TestEveryTrailerAddressIsWordAligned(void)
{
    static const uint32_t signatureLengths[] = {201u, 202u, 203u, 204u, 256u};
    static uint8_t nvram[NVRAM_STRIPPED];
    static uint8_t signature[256];
    static uint8_t seed[APPLE_BCM_WIFI_RANDOM_SEED_LENGTH];
    static uint8_t image[64 * 1024];
    struct apple_bcm_wifi_footer_layout layout;
    size_t index;

    FillNvram(nvram, sizeof(nvram));
    memset(signature, 0xa5, sizeof(signature));
    memset(seed, 0x5a, sizeof(seed));

    for (index = 0; index < sizeof(signatureLengths) / sizeof(uint32_t);
         index++) {
        CHECK(AppleBcmWifiBuildFirmwareFooters(
                  RAM_BASE, RAM_SIZE, FW_LENGTH, nvram,
                  (uint32_t)sizeof(nvram), seed, (uint32_t)sizeof(seed),
                  signature, signatureLengths[index], image, sizeof(image),
                  &layout),
              "layout");
        CHECK(AppleBcmWifiAccessIsNaturallyAligned(layout.address, 4u),
              "the trailer base is word aligned");
        CHECK(AppleBcmWifiAccessIsNaturallyAligned(layout.nvram_address, 4u),
              "NVRAM address is word aligned");
        CHECK(AppleBcmWifiAccessIsNaturallyAligned(layout.seed_address, 4u),
              "seed address is word aligned");
        CHECK(AppleBcmWifiAccessIsNaturallyAligned(layout.signature_address,
                                                   4u),
              "signature address is word aligned even for a length that is "
              "not a multiple of four");
        CHECK(AppleBcmWifiAccessIsNaturallyAligned(layout.vstatus_address, 4u),
              "the verification area is word aligned -- it is read back as "
              "ten 32-bit words");
        CHECK(AppleBcmWifiAccessIsNaturallyAligned(layout.memmap_address, 4u),
              "memmap address is word aligned");
        CHECK(AppleBcmWifiAccessIsNaturallyAligned(layout.end_address, 4u),
              "terminator address is word aligned");
        CHECK(AppleBcmWifiAccessIsNaturallyAligned(layout.heap_start, 4u),
              "heap start is word aligned (ALIGN(...,4), pcie.c:1921)");
    }
}

/*
 * The OTP plan, at the width it is actually accessed with. Every region in
 * the reference table is swept as 16-bit reads (pcie.c:2115), so every
 * resolved address must be 2-aligned; 4388's 0x115c happens to be 4-aligned
 * too, but 2 is the requirement and 2 is what is asserted.
 */
static void
TestEveryOtpRegionIsHalfwordAligned(void)
{
    static const uint32_t chips[] = {
        APPLE_BCM_WIFI_CHIP_ID_4355, APPLE_BCM_WIFI_CHIP_ID_4364,
        APPLE_BCM_WIFI_CHIP_ID_4377, APPLE_BCM_WIFI_CHIP_ID_4378,
        APPLE_BCM_WIFI_CHIP_ID_4387, APPLE_BCM_WIFI_CHIP_ID_4388,
    };
    size_t index;

    for (index = 0; index < sizeof(chips) / sizeof(uint32_t); index++) {
        struct apple_bcm_wifi_otp_plan plan;

        CHECK(AppleBcmWifiOtpPlanForChip(chips[index], &plan), "plan exists");
        CHECK(AppleBcmWifiAccessIsNaturallyAligned(plan.core_offset, 2u),
              "every OTP core offset must be halfword aligned");
        /* An EROM-enumerated core base is 4 KiB aligned in practice; the sum
         * is what the accessor sees, so check the sum for a representative
         * base too. */
        CHECK(AppleBcmWifiAccessIsNaturallyAligned(
                  0x18010000u + plan.core_offset, 2u),
              "and so must base + offset");
        CHECK((plan.word_count * 2u) % 2u == 0u, "the sweep stays halfword");
    }
}

/* The predicate itself. Width must be a power of two in [1,8]; anything else
 * is refused rather than silently treated as "no constraint". */
static void
TestAlignmentPredicate(void)
{
    CHECK(AppleBcmWifiAccessIsNaturallyAligned(0x1000u, 4u), "0x1000 % 4");
    CHECK(!AppleBcmWifiAccessIsNaturallyAligned(0x42a697u, 4u),
          "0x42a697 is not 4-aligned");
    CHECK(!AppleBcmWifiAccessIsNaturallyAligned(0x42a697u, 2u),
          "nor 2-aligned");
    CHECK(AppleBcmWifiAccessIsNaturallyAligned(0x42a697u, 1u),
          "but any address is byte aligned");
    CHECK(AppleBcmWifiAccessIsNaturallyAligned(0x42a696u, 2u), "even is 2");
    CHECK(!AppleBcmWifiAccessIsNaturallyAligned(0x42a696u, 4u),
          "0x42a696 is 2-aligned but not 4");
    CHECK(AppleBcmWifiAccessIsNaturallyAligned(0u, 8u), "zero is aligned");
    CHECK(!AppleBcmWifiAccessIsNaturallyAligned(0x1000u, 3u),
          "a non-power-of-two width is refused, not ignored");
    CHECK(!AppleBcmWifiAccessIsNaturallyAligned(0x1000u, 0u),
          "a zero width is refused");
    CHECK(!AppleBcmWifiAccessIsNaturallyAligned(0x1000u, 16u),
          "a width beyond 8 is refused");
}

/* ======================================================================
 * Device liveness -- the 0.13.0.0 external abort, as tests
 * ====================================================================== */

#define BAR2_BASE 0x5c100000u
#define GOOD_VID_DID 0x443414e4u
#define MEM_ON APPLE_BCM_WIFI_PCI_COMMAND_MEMORY_SPACE
#define LINK_UP APPLE_BCM_WIFI_PCIE_LINK_ACTIVE
/* Link Capabilities with DLL Link Active Reporting Capable set -- the only
 * configuration in which Link Status bit 13 is defined at all. */
#define LINK_CAPS_DLLLA APPLE_BCM_WIFI_PCIE_LINK_ACTIVE_REPORTING

/*
 * THE ABORT, RE-ENACTED FROM CONFIG SPACE.
 *
 * 0.13.0.0 read Bar2 + 0x4dfffc after the signed CA7 release and took a
 * synchronous external abort (ESR 0x92000010, DFSC 0x10). Guarded EL2 probes
 * showed BAR0 and BAR2 both dead. The point of the classifier is that every
 * one of those situations is visible in config space FIRST, using cycles the
 * root complex terminates -- so the driver can decline to issue the BAR read
 * instead of taking the machine down with it.
 */
static void
TestLivenessDetectsAFunctionThatLeftTheBus(void)
{
    /* The root complex completes an Unsupported Request as all-ones. This is
     * what a gone function looks like, and it must be decided BEFORE anything
     * is parsed out of the all-ones value. */
    CHECK(AppleBcmWifiClassifyDeviceLiveness(0xffffffffu, 0xffffffffu,
                                             0xffffffffu, BAR2_BASE,
                                             0xffffu, 1, LINK_CAPS_DLLLA) ==
              (uint32_t)APPLE_BCM_WIFI_LIVENESS_FUNCTION_GONE,
          "all-ones config is a function that is gone, not a device with "
          "every capability bit set");
    CHECK(!AppleBcmWifiLivenessPermitsBarAccess(
              (uint32_t)APPLE_BCM_WIFI_LIVENESS_FUNCTION_GONE),
          "and no BAR may be touched");

    /* A vendor ID of 0 is equally not a device. */
    CHECK(AppleBcmWifiClassifyDeviceLiveness(0x00000000u, MEM_ON, BAR2_BASE,
                                             BAR2_BASE, LINK_UP, 1, LINK_CAPS_DLLLA) ==
              (uint32_t)APPLE_BCM_WIFI_LIVENESS_FUNCTION_GONE,
          "vendor 0 is not a device either");
}

static void
TestLivenessDetectsTheResetFamily(void)
{
    /* Link down: the data link layer is not active. */
    CHECK(AppleBcmWifiClassifyDeviceLiveness(GOOD_VID_DID, MEM_ON, BAR2_BASE,
                                             BAR2_BASE, 0x0011u, 1, LINK_CAPS_DLLLA) ==
              (uint32_t)APPLE_BCM_WIFI_LIVENESS_LINK_DOWN,
          "DLL Link Active clear is a down link");

    /* A function-level reset clears Memory Space Enable... */
    CHECK(AppleBcmWifiClassifyDeviceLiveness(GOOD_VID_DID, 0x0006u & ~MEM_ON,
                                             BAR2_BASE, BAR2_BASE,
                                             LINK_UP, 1, LINK_CAPS_DLLLA) ==
              (uint32_t)APPLE_BCM_WIFI_LIVENESS_MEMORY_DISABLED,
          "memory decode off means every BAR access is an abort");

    /* ...and reverts the BARs, which is the case that would otherwise slip
     * through with memory decode still on. */
    CHECK(AppleBcmWifiClassifyDeviceLiveness(GOOD_VID_DID, MEM_ON, 0u,
                                             BAR2_BASE, LINK_UP, 1, LINK_CAPS_DLLLA) ==
              (uint32_t)APPLE_BCM_WIFI_LIVENESS_BAR_LOST,
          "a BAR that no longer holds the assigned base is a reset function");

    CHECK(!AppleBcmWifiLivenessPermitsBarAccess(
              (uint32_t)APPLE_BCM_WIFI_LIVENESS_LINK_DOWN) &&
              !AppleBcmWifiLivenessPermitsBarAccess(
                  (uint32_t)APPLE_BCM_WIFI_LIVENESS_MEMORY_DISABLED) &&
              !AppleBcmWifiLivenessPermitsBarAccess(
                  (uint32_t)APPLE_BCM_WIFI_LIVENESS_BAR_LOST),
          "none of the reset family permits a BAR access");
}

static void
TestLivenessAcceptsAHealthyFunction(void)
{
    CHECK(AppleBcmWifiClassifyDeviceLiveness(GOOD_VID_DID, MEM_ON | 0x4u,
                                             BAR2_BASE, BAR2_BASE,
                                             LINK_UP | 0x1042u, 1, LINK_CAPS_DLLLA) ==
              (uint32_t)APPLE_BCM_WIFI_LIVENESS_OK,
          "present, decoding, BAR intact, link up");
    CHECK(AppleBcmWifiLivenessPermitsBarAccess(
              (uint32_t)APPLE_BCM_WIFI_LIVENESS_OK),
          "OK permits a BAR access");

    /* The low four bits of a BAR are type/prefetch flags, not address. */
    CHECK(AppleBcmWifiClassifyDeviceLiveness(GOOD_VID_DID, MEM_ON,
                                             BAR2_BASE | 0xcu, BAR2_BASE,
                                             LINK_UP, 1, LINK_CAPS_DLLLA) ==
              (uint32_t)APPLE_BCM_WIFI_LIVENESS_OK,
          "BAR type bits must not be mistaken for a moved base");

    /* A missing PCI Express capability must not be read as a down link. */
    CHECK(AppleBcmWifiClassifyDeviceLiveness(GOOD_VID_DID, MEM_ON, BAR2_BASE,
                                             BAR2_BASE, 0u, 0, LINK_CAPS_DLLLA) ==
              (uint32_t)APPLE_BCM_WIFI_LIVENESS_OK,
          "an unreadable link status takes no part in the verdict");

    /*
     * THE 2026-08-03 MEASUREMENT, EXACTLY AS READ FROM THE LIVE RECORD.
     * 0.29.0.0's completion poll -- the first ever to run this ladder with
     * the function healthy -- read Link Status 0x1012 (bit 13 CLEAR) on the
     * same iteration whose config cycles answered vendor/device 0x443414e4,
     * command/status 0x00100406, BAR2 0xc1000004. A config cycle that
     * completes has traversed the link, so bit 13 here is unimplemented, not
     * a down link -- and the old classifier's LINK_DOWN verdict blinded all
     * 100 iterations of a poll whose firmware image was verified resident.
     * Without DLLLA Reporting Capable, the bit must take no part.
     */
    CHECK(AppleBcmWifiClassifyDeviceLiveness(0x443414e4u, 0x00100406u,
                                             0xc1000004u, 0xc1000000u,
                                             0x1012u, 1, 0u) ==
              (uint32_t)APPLE_BCM_WIFI_LIVENESS_OK,
          "DLLLA clear WITHOUT reporting capability must not read as a down "
          "link while config space answers");
    CHECK(AppleBcmWifiClassifyDeviceLiveness(0x443414e4u, 0x00100406u,
                                             0xc1000004u, 0xc1000000u,
                                             0x1012u, 1, LINK_CAPS_DLLLA) ==
              (uint32_t)APPLE_BCM_WIFI_LIVENESS_LINK_DOWN,
          "the SAME words WITH reporting capability are a genuinely down "
          "link");

    /* An expected base of zero means the caller does not know it yet. */
    CHECK(AppleBcmWifiClassifyDeviceLiveness(GOOD_VID_DID, MEM_ON, 0u, 0u,
                                             LINK_UP, 1, LINK_CAPS_DLLLA) ==
              (uint32_t)APPLE_BCM_WIFI_LIVENESS_OK,
          "no expected BAR base means the BAR is not part of the verdict");
}

/*
 * A latched abort bit in PCI Status is evidence about a PAST transaction, not
 * a prediction about the next one -- so it is reported but must NOT block, or
 * one stale bit from bring-up would strand the driver forever.
 */
static void
TestLatchedErrorsAreReportedButNotBlocking(void)
{
    uint32_t verdict = AppleBcmWifiClassifyDeviceLiveness(
        GOOD_VID_DID, MEM_ON | (0x2000u << 16), BAR2_BASE, BAR2_BASE, LINK_UP,
        1, LINK_CAPS_DLLLA);

    CHECK(verdict == (uint32_t)APPLE_BCM_WIFI_LIVENESS_ERROR_LATCHED,
          "Received Master Abort is surfaced");
    CHECK(AppleBcmWifiLivenessPermitsBarAccess(verdict),
          "but it does not block the access");
    CHECK(!AppleBcmWifiLivenessPermitsBarAccess(
              (uint32_t)APPLE_BCM_WIFI_LIVENESS_UNKNOWN) &&
              !AppleBcmWifiLivenessPermitsBarAccess(
                  (uint32_t)APPLE_BCM_WIFI_LIVENESS_CONFIG_UNREADABLE),
          "UNKNOWN and CONFIG_UNREADABLE are both fail-closed");
}

/* Severity order: a gone function must win over every softer finding, because
 * each later check only means anything if the earlier ones passed. */
/*
 * THE 2026-08-01 MEASUREMENT, EXACTLY AS READ FROM THE HOLD.
 *
 *   wifi vendor/device = 0x443414e4      (alive)
 *   command/status     = 0x08100406      (mem+bus master; caps + bit 11 STA)
 *   BAR2               = 0xc1000004      (base intact, 64-bit type bits)
 *
 * The verdict must be TCM_UNBACKED -- device alive, address inside its BAR
 * not backed -- and NOT FUNCTION_GONE, which is what 0.14.0.0 would have
 * reported and which calls for the opposite investigation.
 */
static void
TestLivenessRecognisesTheMeasuredTargetAbort(void)
{
    uint32_t verdict = AppleBcmWifiClassifyDeviceLiveness(
        0x443414e4u, 0x08100406u, 0xc1000004u, 0xc1000000u, LINK_UP, 1, LINK_CAPS_DLLLA);

    CHECK(verdict == (uint32_t)APPLE_BCM_WIFI_LIVENESS_TCM_UNBACKED,
          "the measured config words must classify as TCM_UNBACKED");
    CHECK(verdict != (uint32_t)APPLE_BCM_WIFI_LIVENESS_FUNCTION_GONE,
          "and must NOT be mislabelled as a function that left the bus");
    CHECK(!AppleBcmWifiLivenessPermitsBarAccess(verdict),
          "once the endpoint has target-aborted, no further BAR read is safe");

    /* The BAR type bits must not be mistaken for a moved base: 0xc1000004
     * against an assigned base of 0xc1000000 is the SAME base. */
    CHECK(AppleBcmWifiClassifyDeviceLiveness(0x443414e4u, 0x00100406u,
                                             0xc1000004u, 0xc1000000u,
                                             LINK_UP, 1, LINK_CAPS_DLLLA) ==
              (uint32_t)APPLE_BCM_WIFI_LIVENESS_OK,
          "the same words WITHOUT the target-abort bit are a healthy device");

    /* Signaled Target Abort must beat the generic latched-error bucket, or
     * "device alive, TCM unbacked" collapses back into "some error once". */
    CHECK(AppleBcmWifiClassifyDeviceLiveness(
              0x443414e4u, 0x0406u | ((0x0800u | 0x2000u) << 16), 0xc1000000u,
              0xc1000000u, LINK_UP, 1, LINK_CAPS_DLLLA) ==
              (uint32_t)APPLE_BCM_WIFI_LIVENESS_TCM_UNBACKED,
          "target abort wins over master abort");
}

static void
TestLivenessSeverityOrdering(void)
{
    CHECK(AppleBcmWifiClassifyDeviceLiveness(
              0xffffffffu, 0u, 0u, BAR2_BASE, 0u, 1, LINK_CAPS_DLLLA) ==
              (uint32_t)APPLE_BCM_WIFI_LIVENESS_FUNCTION_GONE,
          "gone beats memory-disabled, BAR-lost and link-down");
    CHECK(AppleBcmWifiClassifyDeviceLiveness(GOOD_VID_DID, 0u, 0u, BAR2_BASE,
                                             0u, 1, LINK_CAPS_DLLLA) ==
              (uint32_t)APPLE_BCM_WIFI_LIVENESS_LINK_DOWN,
          "link-down beats memory-disabled and BAR-lost");
    CHECK(AppleBcmWifiClassifyDeviceLiveness(GOOD_VID_DID, 0u, 0u, BAR2_BASE,
                                             LINK_UP, 1, LINK_CAPS_DLLLA) ==
              (uint32_t)APPLE_BCM_WIFI_LIVENESS_MEMORY_DISABLED,
          "memory-disabled beats BAR-lost");
}

int
main(void)
{
    TestNvramStripProducesTheReferenceBytes();
    TestNvramStripAddsTheDefaultBoardrev();
    TestNvramStripRefusesMultiDevice();
    TestNvramStripFailsClosedOnJunk();
    TestNvramStripCapacityMacroIsSufficient();
    TestSignedLayoutMatchesTheReferenceAddresses();
    TestFooterWordsMatchTheReferenceEncoding();
    TestMemoryMapContents();
    TestPayloadsLandWhereTheLayoutSays();
    TestUnsignedPathIsSeedOnlyAndKeepsTheResetVector();
    TestTrailerRefusesToOverlapTheBootloaderHeap();
    TestTrailerRefusesBadInputs();
    TestTrailerIsContiguous();
    TestUnalignedSignatureLengthRoundsUp();
    TestSignedFirmwareRequirementByChip();
    TestAlignmentPredicate();
    TestClearRegionIsGenuinelyUnalignedOnThisPart();
    TestEveryTrailerAddressIsWordAligned();
    TestEveryOtpRegionIsHalfwordAligned();
    TestLivenessDetectsAFunctionThatLeftTheBus();
    TestLivenessDetectsTheResetFamily();
    TestLivenessAcceptsAHealthyFunction();
    TestLatchedErrorsAreReportedButNotBlocking();
    TestLivenessSeverityOrdering();
    TestLivenessRecognisesTheMeasuredTargetAbort();

    if (failures != 0) {
        printf("AppleBcmWifi signed-boot tests: %d failure(s)\n", failures);
        return EXIT_FAILURE;
    }
    printf("AppleBcmWifi signed-boot tests: all checks passed\n");
    return EXIT_SUCCESS;
}
