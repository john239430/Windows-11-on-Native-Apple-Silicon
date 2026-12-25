/* SPDX-License-Identifier: MIT */
#ifndef APPLE_BCM_WIFI_SIGNED_BOOT_H
#define APPLE_BCM_WIFI_SIGNED_BOOT_H

#include <stddef.h>
#include <stdint.h>

/*
 * ============================================================================
 * Apple signed-firmware boot: NVRAM preparation and the rTLV trailer.
 * ============================================================================
 *
 * PROVENANCE. Everything in this file is a port of AsahiLinux/linux branch
 * `asahi`, commit e8efe09, cloned read-only on this machine at
 *
 *     the Asahi brcmfmac reference tree
 *
 * Line citations of the form "pcie.c:NNNN" and "firmware.c:NNNN" refer to
 * drivers/net/wireless/broadcom/brcm80211/brcmfmac/ inside that tree, at that
 * commit. Unlike the rest of this driver -- whose header explains at length
 * that mainline brcmfmac does not know BCM4388 -- the Asahi tree DOES: it has
 * the 4388 chip id, its 0x200000 RAM base (chip.c:715-716), its OTP window
 * (pcie.c:2429-2433), and the signed-boot path below. So none of these
 * constants are derived, guessed, or inherited from a neighbouring part.
 *
 * WHY THIS EXISTS. The 2026-08-01 live boot reached
 * APPLE_BCM_WIFI_STAGE_FIRMWARE_DOWNLOADED and failed with
 * STATUS_IO_DEVICE_ERROR: the image was copied, the CA7 was released, and the
 * firmware never published a shared-info address. Three of the ten steps in
 * drivers/AppleBcmWifi/README.md's "Signed boot" section were simply
 * not implemented (the random-seed rTLV, the signature/verification/memmap
 * rTLVs, and the signed-footer CA7 release), and a fourth was only half
 * implemented: the NVRAM was pushed as raw newline-separated TEXT with a
 * length token computed from the unstripped length. brcmfmac never does that;
 * brcmf_fw_nvram_strip() (firmware.c:395-448) converts the file to
 * NUL-separated key=value records, pads to a 4-byte boundary and appends the
 * complement-length token, and it is that padded length the token encodes.
 *
 * WHAT IS DELIBERATELY DIFFERENT FROM UPSTREAM, and why:
 *
 *   1. Upstream writes each rTLV straight into the TCM aperture with
 *      memcpy_toio() as it walks. This port computes the whole trailer as a
 *      plain byte image in host memory first, then the caller pushes it with
 *      one bounded TCM copy. Same bytes at the same addresses; the difference
 *      is that the layout becomes a pure function that host tests can check
 *      byte-for-byte, which is the only way this project has ever caught an
 *      offset mistake before spending a boot on it.
 *   2. Upstream's NVRAM comment handler uses strchr() on the firmware buffer,
 *      which is safe there only because request_firmware() NUL-terminates.
 *      This port scans bounded by DataLength instead.
 *   3. Upstream silently ignores a multi-device NVRAM it cannot reduce here;
 *      this port refuses it with a named detail code rather than pushing an
 *      NVRAM image whose devpath selection never ran.
 */

/* ---- rTLV trailer constants. pcie.c:1906-1915, verbatim. ---------------- */
#define APPLE_BCM_WIFI_BL_HEAP_START_GAP UINT32_C(0x1000)
#define APPLE_BCM_WIFI_BL_HEAP_SIZE UINT32_C(0x10000)
#define APPLE_BCM_WIFI_RANDOM_SEED_MAGIC UINT32_C(0xfeedc0de)
#define APPLE_BCM_WIFI_RANDOM_SEED_LENGTH UINT32_C(0x100)
#define APPLE_BCM_WIFI_FW_SIG_MAGIC UINT32_C(0xfeedfe51)
#define APPLE_BCM_WIFI_NVRAM_SIG_MAGIC UINT32_C(0xfeedfe52)
#define APPLE_BCM_WIFI_MEMMAP_MAGIC UINT32_C(0xfeedfe53)
#define APPLE_BCM_WIFI_VSTATUS_MAGIC UINT32_C(0xfeedfe54)
#define APPLE_BCM_WIFI_VSTATUS_SIZE UINT32_C(0x28)
#define APPLE_BCM_WIFI_END_MAGIC UINT32_C(0xfeed0e2d)

/* struct brcmf_rtlv_footer { __le32 length; __le32 magic; } (pcie.c:1866). */
#define APPLE_BCM_WIFI_RTLV_FOOTER_SIZE 8u
/* struct brcmf_fw_memmap: eleven struct brcmf_fw_memmap_region {u32 start;
 * u32 end;} (pcie.c:1873-1905). sizeof() is what upstream passes to
 * brcmf_alloc_rtlv, so the count is load-bearing, not decorative. */
#define APPLE_BCM_WIFI_MEMMAP_REGION_COUNT 11u
#define APPLE_BCM_WIFI_MEMMAP_SIZE (APPLE_BCM_WIFI_MEMMAP_REGION_COUNT * 8u)
/* The largest length brcmf_alloc_rtlv() will accept (pcie.c:1931): the
 * complement-length encoding only has 16 bits for it. */
#define APPLE_BCM_WIFI_RTLV_MAX_LENGTH 0xffffu

/*
 * Which boot path a download actually took. Recorded in telemetry so that
 * "did the signed path run?" is answerable from one offline read instead of
 * from re-deriving it out of the source that shipped.
 */
enum apple_bcm_wifi_boot_path {
    APPLE_BCM_WIFI_BOOT_PATH_UNKNOWN = 0,
    /* No NVRAM: upstream skips brcmf_pcie_populate_footers() entirely
     * (pcie.c:2078-2090, the footers live inside the `if (nvram)` arm). */
    APPLE_BCM_WIFI_BOOT_PATH_NO_NVRAM = 1,
    /* Seed rTLV only -- what a non-Apple part with fwseed would get. */
    APPLE_BCM_WIFI_BOOT_PATH_SEED_ONLY = 2,
    /* Seed + signature + vstatus + memmap + terminator; CA7 released by the
     * signed footer, reset vector NOT forced. */
    APPLE_BCM_WIFI_BOOT_PATH_SIGNED = 3,
};

/*
 * Which substep of the signed-boot construction failed. The 2026-08-01 record
 * said "stage 10, 0xC0000185" and nothing else, and that single missing fact
 * is what made the diagnosis expensive. Every refusal below names itself.
 */
enum apple_bcm_wifi_signed_boot_step {
    APPLE_BCM_WIFI_SIGNED_STEP_NONE = 0,
    APPLE_BCM_WIFI_SIGNED_STEP_NVRAM_STRIP = 1,
    APPLE_BCM_WIFI_SIGNED_STEP_NVRAM_FIT = 2,
    APPLE_BCM_WIFI_SIGNED_STEP_SEED_RTLV = 3,
    APPLE_BCM_WIFI_SIGNED_STEP_SEED_RNG = 4,
    APPLE_BCM_WIFI_SIGNED_STEP_SIGNATURE_RTLV = 5,
    APPLE_BCM_WIFI_SIGNED_STEP_VSTATUS_RTLV = 6,
    APPLE_BCM_WIFI_SIGNED_STEP_MEMMAP_RTLV = 7,
    APPLE_BCM_WIFI_SIGNED_STEP_HEAP_OVERLAP = 8,
    APPLE_BCM_WIFI_SIGNED_STEP_END_RTLV = 9,
    APPLE_BCM_WIFI_SIGNED_STEP_IMAGE_CAPACITY = 10,
    APPLE_BCM_WIFI_SIGNED_STEP_SIGNATURE_REQUIRED = 11,
    APPLE_BCM_WIFI_SIGNED_STEP_TCM_TRAILER_COPY = 12,
    APPLE_BCM_WIFI_SIGNED_STEP_TCM_CLEAR = 13,
    APPLE_BCM_WIFI_SIGNED_STEP_RESET_VECTOR = 14,
    APPLE_BCM_WIFI_SIGNED_STEP_ARM_RELEASE = 15,
    APPLE_BCM_WIFI_SIGNED_STEP_FIRMWARE_NOT_UP = 16,
    APPLE_BCM_WIFI_SIGNED_STEP_SHARED_ADDRESS_RANGE = 17,
    APPLE_BCM_WIFI_SIGNED_STEP_COMPLETE = 18,
    /*
     * The endpoint left the PCIe bus after the signed CA7 release and did not
     * come back inside the timeout. Added 2026-08-01 after 0.13.0.0: this had
     * been indistinguishable from FIRMWARE_NOT_UP, and the two call for
     * opposite investigations -- one says the firmware ran and published
     * nothing, this one says the chip reset underneath the driver.
     */
    APPLE_BCM_WIFI_SIGNED_STEP_DEVICE_OFF_BUS = 19,
    /*
     * The endpoint stayed on the bus and target-aborted reads inside its own
     * BAR2. Added 2026-08-01 after 0.14.0.0 mislabelled exactly this as
     * DEVICE_OFF_BUS: config space showed the function alive, decoding,
     * bus-mastering, BAR intact, with Signaled Target Abort latched. "Device
     * alive, TCM unbacked" and "device gone" call for opposite fixes.
     */
    APPLE_BCM_WIFI_SIGNED_STEP_TCM_UNBACKED = 20,
    /*
     * The part never raised a mailbox indication after the release, so TCM
     * was deliberately never read. Distinct from FIRMWARE_NOT_UP, which means
     * TCM WAS read and the word had not changed.
     */
    APPLE_BCM_WIFI_SIGNED_STEP_NO_COMPLETION_SIGNAL = 21,
    /*
     * The Wi-Fi function's BAR2_WINDOW (config 0x84) reads zero, so the TCM
     * aperture decodes nothing and the download would be swallowed by posted
     * writes. MEASURED 2026-08-01: fn0's 0x84 is 0 while Bluetooth's fn1
     * reads 0x19000000. Nothing on this platform programs fn0's.
     */
    APPLE_BCM_WIFI_SIGNED_STEP_BAR2_WINDOW_UNSET = 22,
    /*
     * The image was copied and did not read back. This is the check that
     * would have caught the dead aperture on the first boot instead of the
     * ninth: a posted write into an undecoded aperture reports success.
     */
    APPLE_BCM_WIFI_SIGNED_STEP_IMAGE_NOT_RESIDENT = 23,
    /*
     * The BAR2 window is set to something, but the aperture does not cover
     * [RamBase, RamBase + RamSize): two posted probe writes made the endpoint
     * latch an abort in PCI Status. Detected WITHOUT reading TCM, which is
     * what makes it safe -- a read of an unbacked address is an external
     * abort, a write is merely swallowed.
     */
    APPLE_BCM_WIFI_SIGNED_STEP_TCM_APERTURE_DEAD = 24,
    /*
     * NOTHING HAS PROVEN THE APERTURE DECODES, so the download was refused
     * without a single BAR2 transaction. This is the shipped default and it
     * is a SUCCESS: the driver reached the aperture decision, recorded every
     * value needed to settle it (the v14 tcm_* block), and stopped.
     *
     * It replaces a genuinely fatal path. Up to 0.23.0.0, a disabled probe
     * plus a NON-ZERO config 0x84 meant "proceed on that heuristic alone,
     * with NO evidence the aperture reaches the RAM window" -- and the very
     * next thing the download does after 2.2 MB of posted writes is READ two
     * words back out of TCM. On this part the only known non-zero 0x84
     * (0x19000000) is precisely the value that makes BAR2 stop decoding at
     * 0x200000 == RamBase, so that read is an external abort and a bugcheck.
     * The heuristic branch selected the fatal case.
     */
    APPLE_BCM_WIFI_SIGNED_STEP_TCM_DECODE_UNPROVEN = 25,
};

/* Why an NVRAM preparation was refused. */
enum apple_bcm_wifi_nvram_detail {
    APPLE_BCM_WIFI_NVRAM_OK = 0,
    APPLE_BCM_WIFI_NVRAM_EMPTY = 1,
    /* "devpath..." keys: firmware.c:230-268, brcmf_fw_strip_multi_v1(). */
    APPLE_BCM_WIFI_NVRAM_MULTI_DEVICE_V1 = 2,
    /* "pcie/..." keys: firmware.c:320-388, brcmf_fw_strip_multi_v2(). */
    APPLE_BCM_WIFI_NVRAM_MULTI_DEVICE_V2 = 3,
    APPLE_BCM_WIFI_NVRAM_CAPACITY = 4,
    /* Input longer than BRCMF_FW_MAX_NVRAM_SIZE, or the parser hit that cap
     * mid-file (firmware.c:20 and :156-158). */
    APPLE_BCM_WIFI_NVRAM_TRUNCATED = 5,
    APPLE_BCM_WIFI_NVRAM_INVALID = 6,
};

/* BRCMF_FW_MAX_NVRAM_SIZE (firmware.c:20). */
#define APPLE_BCM_WIFI_NVRAM_MAX_SIZE 64000u
/* BRCMF_FW_DEFAULT_BOARDREV (firmware.c:23), added when the file carries no
 * boardrev of its own (firmware.c:brcmf_fw_add_defaults). */
#define APPLE_BCM_WIFI_NVRAM_DEFAULT_BOARDREV "boardrev=0xff"

/*
 * Worst-case output size for AppleBcmWifiNvramStrip(), mirroring
 * brcmf_init_nvram_parser()'s allocation (firmware.c:204-227): the (capped)
 * input, plus the default boardrev record, plus the MAC record upstream may
 * add, plus "extra 0 byte + roundup by 4 + length field".
 *
 * The MAC allowance is carried even though this driver never adds one (see
 * AppleBcmWifiNvramStrip's contract) so that the buffer a caller sizes today
 * still fits if that ever changes.
 */
#define APPLE_BCM_WIFI_NVRAM_MACADDR_LEN 25u /* BRCMF_FW_MACADDR_LEN: 7+6*3 */
#define APPLE_BCM_WIFI_NVRAM_STRIP_CAPACITY(input_length)                     \
    ((size_t)((input_length) > APPLE_BCM_WIFI_NVRAM_MAX_SIZE                  \
                  ? APPLE_BCM_WIFI_NVRAM_MAX_SIZE                             \
                  : (input_length)) +                                         \
     sizeof(APPLE_BCM_WIFI_NVRAM_DEFAULT_BOARDREV) +                          \
     APPLE_BCM_WIFI_NVRAM_MACADDR_LEN + 1u + 1u + 3u + 4u)

/*
 * Port of brcmf_fw_nvram_strip() (firmware.c:395-448) plus the parser state
 * machine it drives (firmware.c:47-201) and brcmf_fw_add_defaults()
 * (firmware.c:369-380).
 *
 * Takes the raw "<var>=<value>\n" file, drops comments/blank lines/carriage
 * returns, writes each surviving record NUL-terminated, pads with NULs to a
 * 4-byte boundary, and appends the little-endian complement-length token
 *
 *     token = length/4; token = (~token << 16) | (token & 0xffff)
 *
 * (firmware.c:441-446). *OutLength is the padded length INCLUDING that token,
 * which is exactly what the caller must place at top-of-RAM: the token then
 * lands on the ramsize-4 word the firmware later overwrites with its
 * shared-info address.
 *
 * NOT ported, deliberately: the platform-MAC override (upstream's
 * eth_platform_get_mac_address()/strip_mac, firmware.c:410-411 and :382-389).
 * There is no Windows equivalent source of a board MAC here, so upstream's
 * own `strip_mac == false` branch is the one this driver is always on, and
 * inventing a MAC record would change the image the signature covers.
 *
 * Returns 1 on success; 0 on refusal, with *Detail set to an
 * apple_bcm_wifi_nvram_detail. *Detail is always written.
 */
int AppleBcmWifiNvramStrip(const uint8_t *Data, uint32_t DataLength,
                           uint8_t *Out, size_t OutCapacity,
                           uint32_t *OutLength, uint32_t *Detail);

/*
 * The addresses the trailer occupies, all as TCM-aperture offsets (the same
 * space brcmfmac's `devinfo->tcm + x` uses, i.e. RamBase-relative only in the
 * sense that RamBase is itself an aperture offset).
 *
 * Zero means "this record was not emitted", except for `address`/`image_*`
 * which are always meaningful after a successful build.
 */
struct apple_bcm_wifi_footer_layout {
    uint32_t ram_base;
    uint32_t ram_size;
    uint32_t firmware_length;

    uint32_t nvram_address;
    uint32_t nvram_length;
    uint32_t seed_address;
    uint32_t seed_length;
    uint32_t signature_address;
    uint32_t signature_length;
    uint32_t vstatus_address;
    uint32_t vstatus_length;
    uint32_t memmap_address;
    uint32_t memmap_length;
    /* Payload address of the terminal (zero-length) rTLV, i.e. where its
     * footer starts, since it has no payload. */
    uint32_t end_address;

    /* The final value of upstream's `address`: the lowest byte the trailer
     * occupies. Everything in [ram_base + firmware_length, address) is the
     * free region step 7 clears. */
    uint32_t address;
    /* The bootloader heap, recomputed exactly as brcmf_alloc_rtlv() and
     * brcmf_pcie_add_signature() do (pcie.c:1920-1922 and :2001-2002). No
     * rTLV may start below heap_end. */
    uint32_t heap_start;
    uint32_t heap_end;
    /* memset_io() arguments from pcie.c:2098-2099. */
    uint32_t clear_address;
    uint32_t clear_length;

    /* Image[0] corresponds to TCM offset image_address == address. */
    uint32_t image_address;
    uint32_t image_length;

    uint32_t boot_path;  /* enum apple_bcm_wifi_boot_path */
    uint32_t failed_step; /* enum apple_bcm_wifi_signed_boot_step */
    /* devinfo->skip_reset_vector (pcie.c:2015). When set, the CA7 release
     * must NOT write the image's first word to TCM offset 0
     * (pcie.c:2252-2259) -- the signed bootloader owns that vector. */
    int skip_reset_vector;
};

/*
 * Build the whole top-of-RAM trailer, byte for byte, as brcmfmac would have
 * written it: NVRAM at the top, then the rTLV chain growing DOWNWARD --
 * random seed, then (if signed) signature, verification status, memory map,
 * terminator.
 *
 * `Nvram` must already be the STRIPPED image from AppleBcmWifiNvramStrip()
 * (its trailing token is what lands on the ramsize-4 word). `Seed` supplies
 * SeedLength bytes of cryptographic randomness; the caller owns the RNG
 * because a pure function must not have one. Pass Signature == NULL /
 * SignatureLength == 0 to build the unsigned (seed-only) trailer.
 *
 * On success `Image[0 .. Out->image_length)` holds the bytes for TCM offsets
 * [Out->address, RamBase + RamSize), and the caller pushes it with a single
 * bounded copy. Returns 1 on success, 0 on refusal with Out->failed_step set.
 * *Out is always fully initialised.
 */
int AppleBcmWifiBuildFirmwareFooters(
    uint32_t RamBase, uint32_t RamSize, uint32_t FirmwareLength,
    const uint8_t *Nvram, uint32_t NvramLength, const uint8_t *Seed,
    uint32_t SeedLength, const uint8_t *Signature, uint32_t SignatureLength,
    uint8_t *Image, size_t ImageCapacity,
    struct apple_bcm_wifi_footer_layout *Out);

/*
 * Does this part boot signed firmware, i.e. is a missing signature a hard
 * error rather than a quieter unsigned boot?
 *
 * DELIBERATE DEVIATION FROM UPSTREAM, and the most important one in this file.
 * brcmfmac marks the .sig request BRCMF_FW_REQF_OPTIONAL (pcie.c:2619-2620)
 * and brcmf_pcie_populate_footers() simply skips brcmf_pcie_add_signature()
 * when it is absent (pcie.c:2036-2040) -- a silent fall-through to an unsigned
 * boot. On a part whose ROM requires a signature that produces EXACTLY the
 * failure this driver spent a boot diagnosing: image copied, CA7 released,
 * nothing ever published, no indication anywhere that the signature step was
 * skipped. Optional there means "linux-firmware may not carry a .sig for the
 * older parts"; it does not mean this part will boot without one.
 *
 * So on 4388 -- the Apple part whose firmware package in this project carries
 * a .sig, and one of the two the `asahi` tree gives signed-boot firmware names
 * to (pcie.c:73-75, :116-118) -- a missing signature is a refusal, and the
 * path actually taken is recorded in telemetry either way so the claim stays
 * falsifiable from one offline read.  BCM4387 C2 ships no .sig in the macOS
 * package and brcmfmac loads only .bin/.clm_blob/.txcap_blob/.txt for it, so
 * it boots unsigned here.
 */
int AppleBcmWifiChipRequiresSignedFirmware(uint32_t ChipCommonId);

#endif /* APPLE_BCM_WIFI_SIGNED_BOOT_H */
