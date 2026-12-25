/* SPDX-License-Identifier: MIT */
/*
 * Apple signed-firmware boot: NVRAM preparation and the rTLV trailer.
 *
 * Ported from AsahiLinux/linux branch `asahi` commit e8efe09, read-only at
 * the Asahi brcmfmac reference tree. All "pcie.c:NNNN" and
 * "firmware.c:NNNN" citations are into
 * drivers/net/wireless/broadcom/brcm80211/brcmfmac/ of that tree.
 *
 * See AppleBcmWifiSignedBoot.h for why this file exists and for the complete
 * list of deliberate deviations from upstream.
 *
 * Pure C: no kernel headers, no allocation, no I/O. Everything here is
 * exercised byte-for-byte by drivers/AppleBcmWifi/tests/
 * AppleBcmWifiSignedBootTests.c against the real staged 2 270 871-byte image,
 * the real 204-byte tokara.sig and the real 22 780-byte NVRAM file.
 */

#include "AppleBcmWifiSignedBoot.h"
#include "AppleBcmWifiCore.h"

#include <string.h>

/* ==========================================================================
 * Small helpers
 * ========================================================================== */

static uint32_t
Align4(uint32_t Value)
{
    return (Value + 3u) & ~UINT32_C(3);
}

static void
PutLe32(uint8_t *Destination, uint32_t Value)
{
    Destination[0] = (uint8_t)(Value & 0xffu);
    Destination[1] = (uint8_t)((Value >> 8) & 0xffu);
    Destination[2] = (uint8_t)((Value >> 16) & 0xffu);
    Destination[3] = (uint8_t)((Value >> 24) & 0xffu);
}

/* ==========================================================================
 * NVRAM preparation
 *
 * brcmf_fw_nvram_strip() (firmware.c:395-448) and the five-state parser it
 * drives (firmware.c:47-201).
 * ========================================================================== */

enum nvram_state {
    NVRAM_STATE_IDLE = 0,
    NVRAM_STATE_KEY,
    NVRAM_STATE_VALUE,
    NVRAM_STATE_COMMENT,
    NVRAM_STATE_END,
};

struct nvram_parser {
    const uint8_t *data;
    uint32_t data_length;
    uint8_t *out;
    size_t out_capacity;
    uint32_t out_length;
    uint32_t pos;
    uint32_t entry;
    int multi_dev_v1;
    int multi_dev_v2;
    int boardrev_found;
    int truncated;
    int overflowed;
};

/*
 * is_nvram_char() / is_whitespace() (firmware.c:64-82), verbatim: every
 * printable ASCII character except '#', which opens a comment.
 */
static int
IsNvramChar(uint8_t Character)
{
    if (Character == '#')
        return 0;
    return Character >= 0x20u && Character < 0x7fu;
}

static int
IsNvramWhitespace(uint8_t Character)
{
    return Character == ' ' || Character == '\r' || Character == '\n' ||
           Character == '\t';
}

/*
 * Bounded stand-in for upstream's strncmp(&nvp->data[nvp->entry], lit, n).
 * Upstream may read past the end of the firmware buffer here and gets away
 * with it because request_firmware() NUL-terminates; nothing guarantees that
 * for a file this driver read itself, so the compare is clipped to the input.
 */
static int
NvramEntryStartsWith(const struct nvram_parser *Parser, const char *Literal,
                     uint32_t Length)
{
    uint32_t index;

    if (Parser->entry > Parser->data_length ||
        Parser->data_length - Parser->entry < Length)
        return 0;
    for (index = 0; index < Length; index++) {
        if (Parser->data[Parser->entry + index] != (uint8_t)Literal[index])
            return 0;
    }
    return 1;
}

static enum nvram_state
NvramHandleIdle(struct nvram_parser *Parser)
{
    uint8_t character = Parser->data[Parser->pos];

    if (character == '\n')
        return NVRAM_STATE_COMMENT;
    if (!IsNvramWhitespace(character) && character != '\0') {
        if (character == '#')
            return NVRAM_STATE_COMMENT;
        if (IsNvramChar(character)) {
            Parser->entry = Parser->pos;
            return NVRAM_STATE_KEY;
        }
        /* Upstream logs "ignoring invalid character" and falls through to
         * `proceed` (firmware.c:100-102); there is nothing to log to here. */
    }
    Parser->pos++;
    return NVRAM_STATE_IDLE;
}

static enum nvram_state
NvramHandleKey(struct nvram_parser *Parser)
{
    enum nvram_state state = NVRAM_STATE_KEY;
    uint8_t character = Parser->data[Parser->pos];

    if (character == '=') {
        /* "ignore RAW1 by treating as comment" (firmware.c:112-114). */
        if (NvramEntryStartsWith(Parser, "RAW1", 4))
            state = NVRAM_STATE_COMMENT;
        else
            state = NVRAM_STATE_VALUE;
        if (NvramEntryStartsWith(Parser, "devpath", 7))
            Parser->multi_dev_v1 = 1;
        if (NvramEntryStartsWith(Parser, "pcie/", 5))
            Parser->multi_dev_v2 = 1;
        if (NvramEntryStartsWith(Parser, "boardrev", 8))
            Parser->boardrev_found = 1;
        /* The strip_mac branch (firmware.c:130-133) is not ported; see the
         * contract in AppleBcmWifiSignedBoot.h. */
    } else if (!IsNvramChar(character) || character == ' ') {
        /* "'=' expected, skip invalid key entry" -- and note upstream does
         * NOT advance pos here (firmware.c:134-138). */
        return NVRAM_STATE_COMMENT;
    }

    Parser->pos++;
    return state;
}

static enum nvram_state
NvramHandleValue(struct nvram_parser *Parser)
{
    uint8_t character = Parser->data[Parser->pos];
    uint32_t copy_length;

    if (IsNvramChar(character)) {
        Parser->pos++;
        return NVRAM_STATE_VALUE;
    }

    /* key,value pair complete (firmware.c:150-166). pos is deliberately NOT
     * advanced: the terminating character is re-examined by IDLE. */
    copy_length = Parser->pos - Parser->entry;
    if (Parser->out_length + copy_length + 1u >=
        APPLE_BCM_WIFI_NVRAM_MAX_SIZE) {
        /* Upstream returns END here and silently emits a TRUNCATED NVRAM
         * image (firmware.c:156-157). On a part that verifies a signature
         * over what the host placed in RAM, a silently short NVRAM is a
         * failure that would present as "firmware never came up", so this
         * port records it and the caller refuses. */
        Parser->truncated = 1;
        return NVRAM_STATE_END;
    }
    if ((size_t)Parser->out_length + copy_length + 1u > Parser->out_capacity) {
        Parser->overflowed = 1;
        return NVRAM_STATE_END;
    }
    if (copy_length != 0)
        memcpy(&Parser->out[Parser->out_length],
               &Parser->data[Parser->entry], copy_length);
    Parser->out_length += copy_length;
    Parser->out[Parser->out_length] = '\0';
    Parser->out_length++;
    return NVRAM_STATE_IDLE;
}

static enum nvram_state
NvramHandleComment(struct nvram_parser *Parser)
{
    uint32_t index;

    /*
     * "eat all moving to next line" (firmware.c:171-187). Upstream uses
     * strchr() over the NUL-terminated firmware buffer; this scan is bounded
     * by the input length instead, which is identical for any input without
     * an embedded NUL and safe for one that has them.
     */
    for (index = Parser->pos; index < Parser->data_length; index++) {
        if (Parser->data[index] == '\n') {
            Parser->pos = index + 1u;
            return NVRAM_STATE_IDLE;
        }
    }
    Parser->pos = Parser->data_length;
    return NVRAM_STATE_IDLE;
}

int
AppleBcmWifiNvramStrip(const uint8_t *Data, uint32_t DataLength, uint8_t *Out,
                       size_t OutCapacity, uint32_t *OutLength,
                       uint32_t *Detail)
{
    struct nvram_parser parser;
    enum nvram_state state = NVRAM_STATE_IDLE;
    uint32_t padded;
    uint32_t token;
    uint32_t pad;
    size_t boardrev_length;

    if (Detail != NULL)
        *Detail = (uint32_t)APPLE_BCM_WIFI_NVRAM_INVALID;
    if (Data == NULL || Out == NULL || OutLength == NULL || Detail == NULL)
        return 0;
    *OutLength = 0;
    if (DataLength == 0) {
        *Detail = (uint32_t)APPLE_BCM_WIFI_NVRAM_EMPTY;
        return 0;
    }
    if (OutCapacity < APPLE_BCM_WIFI_NVRAM_STRIP_CAPACITY(DataLength)) {
        *Detail = (uint32_t)APPLE_BCM_WIFI_NVRAM_CAPACITY;
        return 0;
    }

    memset(&parser, 0, sizeof(parser));
    parser.data = Data;
    parser.data_length = DataLength;
    parser.out = Out;
    parser.out_capacity = OutCapacity;

    /* firmware.c:411-415: run the state machine over the whole input. */
    while (parser.pos < DataLength) {
        switch (state) {
        case NVRAM_STATE_IDLE:
            state = NvramHandleIdle(&parser);
            break;
        case NVRAM_STATE_KEY:
            state = NvramHandleKey(&parser);
            break;
        case NVRAM_STATE_VALUE:
            state = NvramHandleValue(&parser);
            break;
        case NVRAM_STATE_COMMENT:
            state = NvramHandleComment(&parser);
            break;
        case NVRAM_STATE_END:
        default:
            state = NVRAM_STATE_END;
            break;
        }
        if (state == NVRAM_STATE_END)
            break;
    }
    /*
     * A record still open when the input runs out is DROPPED, exactly as
     * upstream drops it -- the loop's `pos < data_len` guard exits before
     * NvramHandleValue() ever sees a terminator. Every NVRAM file this
     * project stages ends with a newline, so this costs nothing; it is
     * replicated rather than "fixed" because the firmware was built against
     * upstream's behaviour, not against a better one.
     */

    if (parser.overflowed) {
        *Detail = (uint32_t)APPLE_BCM_WIFI_NVRAM_CAPACITY;
        return 0;
    }
    if (parser.truncated) {
        *Detail = (uint32_t)APPLE_BCM_WIFI_NVRAM_TRUNCATED;
        return 0;
    }
    if (parser.multi_dev_v1) {
        /* brcmf_fw_strip_multi_v1() (firmware.c:230-318) reduces a
         * multi-device NVRAM to one devpath. It is not ported: this platform
         * has exactly one Wi-Fi function and no staged NVRAM has ever carried
         * a devpath key, so porting it would mean shipping a selection
         * algorithm no test on this project can exercise. Refusing names the
         * situation instead of pushing an image whose selection never ran. */
        *Detail = (uint32_t)APPLE_BCM_WIFI_NVRAM_MULTI_DEVICE_V1;
        return 0;
    }
    if (parser.multi_dev_v2) {
        *Detail = (uint32_t)APPLE_BCM_WIFI_NVRAM_MULTI_DEVICE_V2;
        return 0;
    }
    if (parser.out_length == 0) {
        *Detail = (uint32_t)APPLE_BCM_WIFI_NVRAM_EMPTY;
        return 0;
    }

    /* brcmf_fw_add_defaults() (firmware.c:369-380). */
    if (!parser.boardrev_found) {
        boardrev_length = sizeof(APPLE_BCM_WIFI_NVRAM_DEFAULT_BOARDREV) - 1u;
        if ((size_t)parser.out_length + boardrev_length + 1u >
            parser.out_capacity) {
            *Detail = (uint32_t)APPLE_BCM_WIFI_NVRAM_CAPACITY;
            return 0;
        }
        memcpy(&Out[parser.out_length], APPLE_BCM_WIFI_NVRAM_DEFAULT_BOARDREV,
               boardrev_length);
        parser.out_length += (uint32_t)boardrev_length;
        Out[parser.out_length] = '\0';
        parser.out_length++;
    }

    /* firmware.c:434-446: pad with NULs to a 4-byte boundary, then append the
     * little-endian complement-length token. */
    padded = Align4(parser.out_length + 1u);
    if ((size_t)padded + 4u > parser.out_capacity) {
        *Detail = (uint32_t)APPLE_BCM_WIFI_NVRAM_CAPACITY;
        return 0;
    }
    for (pad = parser.out_length; pad != padded; pad++)
        Out[pad] = 0;

    token = padded / 4u;
    token = (~token << 16) | (token & 0x0000ffffu);
    PutLe32(&Out[padded], token);

    *OutLength = padded + 4u;
    *Detail = (uint32_t)APPLE_BCM_WIFI_NVRAM_OK;
    return 1;
}

/* ==========================================================================
 * rTLV trailer
 * ========================================================================== */

/*
 * brcmf_alloc_rtlv() (pcie.c:1917-1949), split into its arithmetic half.
 *
 *     length     = ALIGN(length, 4);
 *     start_addr = *address - length - sizeof(footer);
 *     if (length > 0xffff || start_addr > *address || start_addr < ram_end)
 *             return -ENOMEM;
 *
 * The `start_addr > *address` test is upstream's unsigned-underflow guard and
 * is reproduced exactly, wrap and all. The only addition is the pre-align
 * bound: upstream aligns first and then tests > 0xffff, which would let a
 * length within 3 of 2^32 wrap to 0 and pass. No caller can reach that here,
 * but a length that becomes a zero-length record is precisely the kind of
 * silent thing this driver refuses.
 */
static int
RtlvAllocate(uint32_t *Address, uint32_t Length, uint32_t RamEnd,
             uint32_t *PayloadAddress, uint32_t *AlignedLength)
{
    uint32_t aligned;
    uint32_t start;

    if (Length > APPLE_BCM_WIFI_RTLV_MAX_LENGTH)
        return 0;
    aligned = Align4(Length);
    if (aligned > APPLE_BCM_WIFI_RTLV_MAX_LENGTH)
        return 0;

    start = *Address - aligned - APPLE_BCM_WIFI_RTLV_FOOTER_SIZE;
    if (start > *Address || start < RamEnd)
        return 0;

    *PayloadAddress = start;
    *AlignedLength = aligned;
    *Address = start;
    return 1;
}

/*
 * The footer itself (pcie.c:1934-1945). It is written at the OLD address
 * minus its own size, i.e. immediately above the payload:
 *
 *     memcpy_toio(devinfo->tcm + *address - sizeof(footer), &footer, ...)
 *
 * and the length field is encoded differently for the seed:
 *
 *     if (type == BRCMF_RANDOM_SEED_MAGIC) footer.length = length;
 *     else footer.length = length | ((length ^ 0xffff) << 16);
 *
 * Getting that backwards is silent -- the seed would carry a complement the
 * firmware does not expect, or the signature would carry none -- so it is
 * pinned by a host test.
 */
static void
RtlvEmit(uint8_t *Image, uint32_t ImageAddress, uint32_t PayloadAddress,
         uint32_t AlignedLength, uint32_t Magic)
{
    uint8_t *footer = &Image[PayloadAddress - ImageAddress + AlignedLength];
    uint32_t length_field;

    if (Magic == APPLE_BCM_WIFI_RANDOM_SEED_MAGIC)
        length_field = AlignedLength;
    else
        length_field =
            AlignedLength | ((AlignedLength ^ 0xffffu) << 16);

    PutLe32(&footer[0], length_field);
    PutLe32(&footer[4], Magic);
}

int
AppleBcmWifiChipRequiresSignedFirmware(uint32_t ChipCommonId)
{
    switch (ChipCommonId & 0xffffu) {
    case APPLE_BCM_WIFI_CHIP_ID_4388:
        return 1;
    default:
        return 0;
    }
}

int
AppleBcmWifiBuildFirmwareFooters(
    uint32_t RamBase, uint32_t RamSize, uint32_t FirmwareLength,
    const uint8_t *Nvram, uint32_t NvramLength, const uint8_t *Seed,
    uint32_t SeedLength, const uint8_t *Signature, uint32_t SignatureLength,
    uint8_t *Image, size_t ImageCapacity,
    struct apple_bcm_wifi_footer_layout *Out)
{
    uint32_t top;
    uint32_t address;
    uint32_t ram_end;
    uint32_t aligned;
    uint32_t payload;
    /* struct brcmf_fw_memmap, as eleven {start,end} pairs in declaration
     * order (pcie.c:1892-1904): reset_vec, int_vec, rom, mmap, vstatus, fw,
     * sig, heap, stack, prng, nvram. memset(&memmap, 0, ...) at pcie.c:1980
     * means every region upstream does not assign stays zero, so only
     * vstatus, fw, sig and heap are ever non-zero. */
    uint32_t memmap[APPLE_BCM_WIFI_MEMMAP_REGION_COUNT * 2u];
    enum { MEMMAP_VSTATUS = 4, MEMMAP_FW = 5, MEMMAP_SIG = 6, MEMMAP_HEAP = 7 };
    uint32_t index;

    if (Out == NULL)
        return 0;
    memset(Out, 0, sizeof(*Out));
    memset(memmap, 0, sizeof(memmap));
    Out->ram_base = RamBase;
    Out->ram_size = RamSize;
    Out->firmware_length = FirmwareLength;
    Out->failed_step = (uint32_t)APPLE_BCM_WIFI_SIGNED_STEP_NONE;

    if (Image == NULL || RamSize == 0 || FirmwareLength == 0 ||
        FirmwareLength > RamSize) {
        Out->failed_step = (uint32_t)APPLE_BCM_WIFI_SIGNED_STEP_NVRAM_FIT;
        return 0;
    }
    top = RamBase + RamSize;
    if (top < RamBase) {
        Out->failed_step = (uint32_t)APPLE_BCM_WIFI_SIGNED_STEP_NVRAM_FIT;
        return 0;
    }

    /* pcie.c:1920-1922. Recomputed here rather than passed in, so that the
     * bound every rTLV is checked against and the bound recorded in the
     * memory map can never drift apart. */
    Out->heap_start = Align4(RamBase + FirmwareLength +
                             APPLE_BCM_WIFI_BL_HEAP_START_GAP);
    Out->heap_end = Out->heap_start + APPLE_BCM_WIFI_BL_HEAP_SIZE;
    ram_end = Out->heap_end;

    /* pcie.c:2076: address starts at the very top of RAM. */
    address = top;

    if (Nvram == NULL || NvramLength == 0) {
        /*
         * pcie.c:2078-2091: with no NVRAM upstream logs "No matching NVRAM
         * file found" and never calls brcmf_pcie_populate_footers() -- so no
         * seed, no signature, and the reset vector IS forced. This driver
         * never takes that path (its NVRAM comes from a hash-verified
         * manifest and is mandatory), but the layout builder models it so the
         * host tests can pin that the omission is deliberate.
         */
        Out->boot_path = (uint32_t)APPLE_BCM_WIFI_BOOT_PATH_NO_NVRAM;
        goto finish;
    }

    if (NvramLength > RamSize - FirmwareLength || address - NvramLength < ram_end) {
        /* Not an upstream check -- upstream memcpy_toio()s the NVRAM with no
         * bound at all. Here a trailer that would land on the firmware image
         * or the bootloader heap is a refusal, because the next thing that
         * happens is that the CA7 executes what is underneath it. */
        Out->failed_step = (uint32_t)APPLE_BCM_WIFI_SIGNED_STEP_NVRAM_FIT;
        return 0;
    }
    address -= NvramLength;
    Out->nvram_address = address;
    Out->nvram_length = NvramLength;

    /* --- brcmf_pcie_populate_footers(), pcie.c:2020-2043 ---------------- */

    /* brcmf_pcie_add_random_seed(), pcie.c:1951-1970. Fixed 0x100 bytes. */
    if (Seed == NULL || SeedLength != APPLE_BCM_WIFI_RANDOM_SEED_LENGTH) {
        Out->failed_step = (uint32_t)APPLE_BCM_WIFI_SIGNED_STEP_SEED_RNG;
        return 0;
    }
    if (!RtlvAllocate(&address, APPLE_BCM_WIFI_RANDOM_SEED_LENGTH, ram_end,
                      &payload, &aligned)) {
        Out->failed_step = (uint32_t)APPLE_BCM_WIFI_SIGNED_STEP_SEED_RTLV;
        return 0;
    }
    Out->seed_address = payload;
    Out->seed_length = aligned;
    Out->boot_path = (uint32_t)APPLE_BCM_WIFI_BOOT_PATH_SEED_ONLY;

    if (Signature != NULL && SignatureLength != 0) {
        /* brcmf_pcie_add_signature(), pcie.c:1973-2017.
         *
         * The .end of each region is captured BEFORE its allocation and the
         * .start AFTER, so a region spans its payload AND its footer. That
         * ordering is load-bearing and is asserted by a host test. */
        memmap[MEMMAP_SIG * 2u + 1u] = address;
        if (!RtlvAllocate(&address, SignatureLength, ram_end, &payload,
                          &aligned)) {
            Out->failed_step =
                (uint32_t)APPLE_BCM_WIFI_SIGNED_STEP_SIGNATURE_RTLV;
            return 0;
        }
        memmap[MEMMAP_SIG * 2u] = address;
        Out->signature_address = payload;
        Out->signature_length = SignatureLength;

        memmap[MEMMAP_VSTATUS * 2u + 1u] = address;
        if (!RtlvAllocate(&address, APPLE_BCM_WIFI_VSTATUS_SIZE, ram_end,
                          &payload, &aligned)) {
            Out->failed_step =
                (uint32_t)APPLE_BCM_WIFI_SIGNED_STEP_VSTATUS_RTLV;
            return 0;
        }
        memmap[MEMMAP_VSTATUS * 2u] = address;
        Out->vstatus_address = payload;
        Out->vstatus_length = APPLE_BCM_WIFI_VSTATUS_SIZE;

        if (!RtlvAllocate(&address, APPLE_BCM_WIFI_MEMMAP_SIZE, ram_end,
                          &payload, &aligned)) {
            Out->failed_step =
                (uint32_t)APPLE_BCM_WIFI_SIGNED_STEP_MEMMAP_RTLV;
            return 0;
        }
        Out->memmap_address = payload;
        Out->memmap_length = APPLE_BCM_WIFI_MEMMAP_SIZE;

        /* pcie.c:1999-2002. */
        memmap[MEMMAP_FW * 2u] = RamBase;
        memmap[MEMMAP_FW * 2u + 1u] = RamBase + FirmwareLength;
        memmap[MEMMAP_HEAP * 2u] =
            Align4(memmap[MEMMAP_FW * 2u + 1u] +
                   APPLE_BCM_WIFI_BL_HEAP_START_GAP);
        memmap[MEMMAP_HEAP * 2u + 1u] =
            memmap[MEMMAP_HEAP * 2u] + APPLE_BCM_WIFI_BL_HEAP_SIZE;

        /* pcie.c:2004-2005: the heap must not reach the memory map. */
        if (memmap[MEMMAP_HEAP * 2u + 1u] > address) {
            Out->failed_step =
                (uint32_t)APPLE_BCM_WIFI_SIGNED_STEP_HEAP_OVERLAP;
            return 0;
        }

        /* pcie.c:2011-2013: the terminator closes the chain. */
        if (!RtlvAllocate(&address, 0u, ram_end, &payload, &aligned)) {
            Out->failed_step = (uint32_t)APPLE_BCM_WIFI_SIGNED_STEP_END_RTLV;
            return 0;
        }
        Out->end_address = payload;

        /* pcie.c:2015. The signed bootloader owns the reset vector. */
        Out->skip_reset_vector = 1;
        Out->boot_path = (uint32_t)APPLE_BCM_WIFI_BOOT_PATH_SIGNED;
    }

finish:
    Out->address = address;
    Out->image_address = address;
    Out->image_length = top - address;
    /* pcie.c:2098-2099, memset_io() over everything between the image and the
     * trailer. Upstream computes the length by subtraction with no guard;
     * the rTLV bound makes address >= heap_end > ram_base + fw_size, so this
     * can only underflow if that invariant is broken, and then it is a bug
     * worth naming rather than a 4 GiB memset. */
    Out->clear_address = RamBase + FirmwareLength;
    if (address < Out->clear_address) {
        Out->failed_step = (uint32_t)APPLE_BCM_WIFI_SIGNED_STEP_HEAP_OVERLAP;
        return 0;
    }
    Out->clear_length = address - Out->clear_address;

    if (ImageCapacity < (size_t)Out->image_length) {
        Out->failed_step = (uint32_t)APPLE_BCM_WIFI_SIGNED_STEP_IMAGE_CAPACITY;
        return 0;
    }

    /* ---- emit ---------------------------------------------------------- */
    if (Out->image_length != 0)
        memset(Image, 0, (size_t)Out->image_length);

    if (Out->nvram_length != 0)
        memcpy(&Image[Out->nvram_address - Out->image_address], Nvram,
               (size_t)Out->nvram_length);

    if (Out->seed_length != 0) {
        memcpy(&Image[Out->seed_address - Out->image_address], Seed,
               (size_t)APPLE_BCM_WIFI_RANDOM_SEED_LENGTH);
        RtlvEmit(Image, Out->image_address, Out->seed_address,
                 Out->seed_length, APPLE_BCM_WIFI_RANDOM_SEED_MAGIC);
    }

    if (Out->boot_path == (uint32_t)APPLE_BCM_WIFI_BOOT_PATH_SIGNED) {
        /* pcie.c:2007-2009: signature bytes, a ZEROED verification area, and
         * the memory map. The vstatus area is already zero from the memset
         * above; it is written explicitly anyway so the intent survives a
         * later change to the emit order. */
        memcpy(&Image[Out->signature_address - Out->image_address], Signature,
               (size_t)Out->signature_length);
        RtlvEmit(Image, Out->image_address, Out->signature_address,
                 Align4(Out->signature_length), APPLE_BCM_WIFI_FW_SIG_MAGIC);

        memset(&Image[Out->vstatus_address - Out->image_address], 0,
               (size_t)APPLE_BCM_WIFI_VSTATUS_SIZE);
        RtlvEmit(Image, Out->image_address, Out->vstatus_address,
                 APPLE_BCM_WIFI_VSTATUS_SIZE, APPLE_BCM_WIFI_VSTATUS_MAGIC);

        for (index = 0; index < APPLE_BCM_WIFI_MEMMAP_REGION_COUNT * 2u;
             index++) {
            PutLe32(&Image[Out->memmap_address - Out->image_address +
                           index * 4u],
                    memmap[index]);
        }
        RtlvEmit(Image, Out->image_address, Out->memmap_address,
                 APPLE_BCM_WIFI_MEMMAP_SIZE, APPLE_BCM_WIFI_MEMMAP_MAGIC);

        RtlvEmit(Image, Out->image_address, Out->end_address, 0u,
                 APPLE_BCM_WIFI_END_MAGIC);
    }

    Out->failed_step = (uint32_t)APPLE_BCM_WIFI_SIGNED_STEP_COMPLETE;
    return 1;
}
