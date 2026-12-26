/* SPDX-License-Identifier: MIT */
/*
 * AppleMesaBioJ804Proto.c — Portable J804 (T8152 / Apple M6) SEP, SBIO, SKS,
 * SCRD, and Mesa V3 sensor wire codecs.
 */

#include "AppleMesaBioJ804Proto.h"
#include "AppleMesaBioCore.h"

#include <string.h>

/* ------------------------------------------------------------------ */
/* Compile-time layout assertions                                      */
/* ------------------------------------------------------------------ */

#if defined(_MSC_VER)
#define MESA_STATIC_ASSERT(cond, msg) static_assert((cond), msg)
#else
#define MESA_STATIC_ASSERT(cond, msg) _Static_assert((cond), msg)
#endif

MESA_STATIC_ASSERT(sizeof(mesa_j804_handoff_t) == 152U,
                   "mesa_j804_handoff_t size must match EL2 struct");
MESA_STATIC_ASSERT(MESA_J804_ARENA_USED_END <= MESA_J804_MIN_ARENA_SIZE,
                   "DMA arena layout must fit within 4 MiB");
MESA_STATIC_ASSERT(MESA_GT_MAX_TRANSACTION < 0x01010101U,
                   "GT max transaction must not collide with poison fill");

/* ------------------------------------------------------------------ */
/* Little-endian & secure-wipe helpers                                 */
/* ------------------------------------------------------------------ */

uint16_t mesa_le16_read(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

uint32_t mesa_le32_read(const uint8_t *p)
{
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

uint64_t mesa_le64_read(const uint8_t *p)
{
    return (uint64_t)mesa_le32_read(p) |
           ((uint64_t)mesa_le32_read(p + 4) << 32);
}

void mesa_le16_write(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xFFU);
    p[1] = (uint8_t)((v >> 8) & 0xFFU);
}

void mesa_le32_write(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFU);
    p[1] = (uint8_t)((v >> 8) & 0xFFU);
    p[2] = (uint8_t)((v >> 16) & 0xFFU);
    p[3] = (uint8_t)((v >> 24) & 0xFFU);
}

void mesa_le64_write(uint8_t *p, uint64_t v)
{
    mesa_le32_write(p, (uint32_t)(v & 0xFFFFFFFFULL));
    mesa_le32_write(p + 4, (uint32_t)(v >> 32));
}

void mesa_secure_zero(void *ptr, size_t len)
{
    volatile uint8_t *p = (volatile uint8_t *)ptr;
    size_t i;

    if (ptr == NULL)
        return;
    for (i = 0; i < len; i++)
        p[i] = 0U;
}

/* ------------------------------------------------------------------ */
/* Checksums & SHA-256 (FIPS 180-4)                                    */
/* ------------------------------------------------------------------ */

uint16_t mesa_crc16_ccitt_false(const uint8_t *data, size_t len)
{
    uint16_t crc = 0xFFFFU;
    size_t i;

    for (i = 0; i < len; i++) {
        int bit;
        crc ^= (uint16_t)((uint16_t)data[i] << 8);
        for (bit = 0; bit < 8; bit++) {
            if ((crc & 0x8000U) != 0U)
                crc = (uint16_t)((((unsigned)crc) << 1) ^ 0x1021U);
            else
                crc = (uint16_t)(((unsigned)crc) << 1);
        }
    }
    return crc;
}

uint16_t mesa_crc16_ansi(const uint8_t *data, size_t len)
{
    uint16_t crc = 0U;
    size_t i;

    for (i = 0; i < len; i++) {
        int bit;
        crc ^= (uint16_t)data[i];
        for (bit = 0; bit < 8; bit++) {
            if ((crc & 1U) != 0U)
                crc = (uint16_t)((((unsigned)crc) >> 1) ^ 0xA001U);
            else
                crc = (uint16_t)(((unsigned)crc) >> 1);
        }
    }
    return crc;
}

uint32_t mesa_crc32_ieee(const uint8_t *data, size_t len)
{
    uint32_t crc = 0xFFFFFFFFU;
    size_t i;

    for (i = 0; i < len; i++) {
        int bit;
        crc ^= (uint32_t)data[i];
        for (bit = 0; bit < 8; bit++) {
            if ((crc & 1U) != 0U)
                crc = (crc >> 1) ^ 0xEDB88320U;
            else
                crc >>= 1;
        }
    }
    return crc ^ 0xFFFFFFFFU;
}

static uint32_t sha256_rotr(uint32_t x, unsigned n)
{
    return (x >> n) | (x << (32U - n));
}

static const uint32_t g_sha256_k[64] = {
    0x428A2F98U, 0x71374491U, 0xB5C0FBCFU, 0xE9B5DBA5U,
    0x3956C25BU, 0x59F111F1U, 0x923F82A4U, 0xAB1C5ED5U,
    0xD807AA98U, 0x12835B01U, 0x243185BEU, 0x550C7DC3U,
    0x72BE5D74U, 0x80DEB1FEU, 0x9BDC06A7U, 0xC19BF174U,
    0xE49B69C1U, 0xEFBE4786U, 0x0FC19DC6U, 0x240CA1CCU,
    0x2DE92C6FU, 0x4A7484AAU, 0x5CB0A9DCU, 0x76F988DAU,
    0x983E5152U, 0xA831C66DU, 0xB00327C8U, 0xBF597FC7U,
    0xC6E00BF3U, 0xD5A79147U, 0x06CA6351U, 0x14292967U,
    0x27B70A85U, 0x2E1B2138U, 0x4D2C6DFCU, 0x53380D13U,
    0x650A7354U, 0x766A0ABBU, 0x81C2C92EU, 0x92722C85U,
    0xA2BFE8A1U, 0xA81A664BU, 0xC24B8B70U, 0xC76C51A3U,
    0xD192E819U, 0xD6990624U, 0xF40E3585U, 0x106AA070U,
    0x19A4C116U, 0x1E376C08U, 0x2748774CU, 0x34B0BCB5U,
    0x391C0CB3U, 0x4ED8AA4AU, 0x5B9CCA4FU, 0x682E6FF3U,
    0x748F82EEU, 0x78A5636FU, 0x84C87814U, 0x8CC70208U,
    0x90BEFFFAU, 0xA4506CEBU, 0xBEF9A3F7U, 0xC67178F2U
};

typedef struct mesa_sha256_ctx {
    uint32_t state[8];
    uint64_t total_len;
    uint8_t  block[64];
    size_t   block_len;
} mesa_sha256_ctx_t;

static void sha256_compress(mesa_sha256_ctx_t *ctx, const uint8_t block[64])
{
    uint32_t w[64];
    uint32_t a, b, c, d, e, f, g, h;
    size_t i;

    for (i = 0; i < 16U; i++) {
        w[i] = ((uint32_t)block[i * 4U] << 24) |
               ((uint32_t)block[i * 4U + 1U] << 16) |
               ((uint32_t)block[i * 4U + 2U] << 8) |
               (uint32_t)block[i * 4U + 3U];
    }
    for (i = 16U; i < 64U; i++) {
        uint32_t s0 = sha256_rotr(w[i - 15U], 7U) ^ sha256_rotr(w[i - 15U], 18U) ^
                      (w[i - 15U] >> 3);
        uint32_t s1 = sha256_rotr(w[i - 2U], 17U) ^ sha256_rotr(w[i - 2U], 19U) ^
                      (w[i - 2U] >> 10);
        w[i] = w[i - 16U] + s0 + w[i - 7U] + s1;
    }

    a = ctx->state[0];
    b = ctx->state[1];
    c = ctx->state[2];
    d = ctx->state[3];
    e = ctx->state[4];
    f = ctx->state[5];
    g = ctx->state[6];
    h = ctx->state[7];

    for (i = 0; i < 64U; i++) {
        uint32_t s1 = sha256_rotr(e, 6U) ^ sha256_rotr(e, 11U) ^ sha256_rotr(e, 25U);
        uint32_t ch = (e & f) ^ ((~e) & g);
        uint32_t temp1 = h + s1 + ch + g_sha256_k[i] + w[i];
        uint32_t s0 = sha256_rotr(a, 2U) ^ sha256_rotr(a, 13U) ^ sha256_rotr(a, 22U);
        uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        uint32_t temp2 = s0 + maj;

        h = g;
        g = f;
        f = e;
        e = d + temp1;
        d = c;
        c = b;
        b = a;
        a = temp1 + temp2;
    }

    ctx->state[0] += a;
    ctx->state[1] += b;
    ctx->state[2] += c;
    ctx->state[3] += d;
    ctx->state[4] += e;
    ctx->state[5] += f;
    ctx->state[6] += g;
    ctx->state[7] += h;
}

static void sha256_init(mesa_sha256_ctx_t *ctx)
{
    ctx->state[0] = 0x6A09E667U;
    ctx->state[1] = 0xBB67AE85U;
    ctx->state[2] = 0x3C6EF372U;
    ctx->state[3] = 0xA54FF53AU;
    ctx->state[4] = 0x510E527FU;
    ctx->state[5] = 0x9B05688CU;
    ctx->state[6] = 0x1F83D9ABU;
    ctx->state[7] = 0x5BE0CD19U;
    ctx->total_len = 0ULL;
    ctx->block_len = 0U;
}

static void sha256_update(mesa_sha256_ctx_t *ctx, const uint8_t *data, size_t len)
{
    size_t pos = 0U;

    if (data == NULL || len == 0U)
        return;

    ctx->total_len += (uint64_t)len;

    if (ctx->block_len > 0U) {
        size_t take = 64U - ctx->block_len;
        if (take > len)
            take = len;
        memcpy(ctx->block + ctx->block_len, data, take);
        ctx->block_len += take;
        pos += take;
        if (ctx->block_len == 64U) {
            sha256_compress(ctx, ctx->block);
            ctx->block_len = 0U;
        }
    }

    while (pos + 64U <= len) {
        sha256_compress(ctx, data + pos);
        pos += 64U;
    }

    if (pos < len) {
        size_t rem = len - pos;
        memcpy(ctx->block, data + pos, rem);
        ctx->block_len = rem;
    }
}

static void sha256_final(mesa_sha256_ctx_t *ctx, uint8_t out[32])
{
    uint64_t bit_len = ctx->total_len * 8ULL;
    size_t i;

    ctx->block[ctx->block_len++] = 0x80U;
    if (ctx->block_len > 56U) {
        memset(ctx->block + ctx->block_len, 0, 64U - ctx->block_len);
        sha256_compress(ctx, ctx->block);
        ctx->block_len = 0U;
    }
    memset(ctx->block + ctx->block_len, 0, 56U - ctx->block_len);
    for (i = 0; i < 8U; i++)
        ctx->block[56U + i] = (uint8_t)((bit_len >> (56U - i * 8U)) & 0xFFULL);
    sha256_compress(ctx, ctx->block);

    for (i = 0; i < 8U; i++) {
        out[i * 4U]      = (uint8_t)((ctx->state[i] >> 24) & 0xFFU);
        out[i * 4U + 1U] = (uint8_t)((ctx->state[i] >> 16) & 0xFFU);
        out[i * 4U + 2U] = (uint8_t)((ctx->state[i] >> 8) & 0xFFU);
        out[i * 4U + 3U] = (uint8_t)(ctx->state[i] & 0xFFU);
    }
    mesa_secure_zero(ctx, sizeof(*ctx));
}

void mesa_sha256_two(const uint8_t *a, size_t alen,
                     const uint8_t *b, size_t blen,
                     uint8_t out[32])
{
    mesa_sha256_ctx_t ctx;

    sha256_init(&ctx);
    sha256_update(&ctx, a, alen);
    sha256_update(&ctx, b, blen);
    sha256_final(&ctx, out);
}

/* ------------------------------------------------------------------ */
/* Handoff validation & warm-attach shmem builder                      */
/* ------------------------------------------------------------------ */

static int is_all_zero_16(const uint8_t b[16])
{
    uint8_t acc = 0U;
    size_t i;

    for (i = 0; i < 16U; i++)
        acc |= b[i];
    return acc == 0U;
}

int mesa_j804_validate_xart_window(const mesa_j804_xart_window_t *w, uint32_t gl_blocks)
{
    if (w == NULL || w->magic != MESA_J804_XART_WINDOW_MAGIC ||
        w->version != MESA_J804_XART_WINDOW_VERSION ||
        w->block_size != 4096U ||
        w->blocks != MESA_J804_EXPECTED_XART_BLOCKS || w->blocks != gl_blocks ||
        is_all_zero_16(w->disk_guid) || is_all_zero_16(w->part_guid))
        return MESA_BIO_EINVAL;
    /*
     * LBA 0 is the protective MBR and LBA 1 the GPT header. On this 4 KiB-sector SSD the
     * partition array ends at LBA 5 and the iSC starts at LBA 6, so the 512-byte-sector "34" is
     * no bound here.
     */
    if (w->part_first_lba < 2ULL || w->part_last_lba < w->part_first_lba ||
        w->part_last_lba >= w->disk_blocks ||
        w->first_lba < w->part_first_lba ||
        w->first_lba > w->part_last_lba ||
        w->part_last_lba - w->first_lba < (uint64_t)(w->blocks - 1U))
        return MESA_BIO_EINVAL;
    return MESA_BIO_OK;
}

int mesa_j804_validate_handoff(const mesa_j804_handoff_t *h, size_t region_size)
{
    uint32_t required_flags;
    uint64_t lpol_end;
    uint64_t ibot_end;

    if (h == NULL || region_size < sizeof(*h))
        return MESA_BIO_EINVAL;
    if (h->magic != MESA_J804_HANDOFF_MAGIC)
        return MESA_BIO_EINVAL;
    if (h->version != MESA_J804_HANDOFF_VERSION)
        return MESA_BIO_EINVAL;

    required_flags = MESA_J804_FLAG_LPOL_VALID |
                     MESA_J804_FLAG_IBOT_VALID |
                     MESA_J804_FLAG_OS_UUID_VALID |
                     MESA_J804_FLAG_DART_MAPPED;
    if ((h->flags & required_flags) != required_flags)
        return MESA_BIO_EINVAL;

    if (is_all_zero_16(h->win_os_uuid))
        return MESA_BIO_EINVAL;

    if (h->arena_size < MESA_J804_MIN_ARENA_SIZE)
        return MESA_BIO_EINVAL;
    if ((h->arena_dva & ((1ULL << MESA_SEP_IOVA_SHIFT) - 1ULL)) != 0ULL)
        return MESA_BIO_EINVAL;
    if ((h->arena_dva >> MESA_SEP_IOVA_SHIFT) > 0xFFFFFFFFULL)
        return MESA_BIO_EINVAL;
    if (((h->arena_dva + h->arena_size - 1ULL) >> MESA_SEP_IOVA_SHIFT) > 0xFFFFFFFFULL)
        return MESA_BIO_EINVAL;

    if (h->lpol_size == 0U || h->ibot_size == 0U)
        return MESA_BIO_EINVAL;
    if (h->lpol_offset < sizeof(*h) || h->ibot_offset < sizeof(*h))
        return MESA_BIO_EINVAL;

    lpol_end = (uint64_t)h->lpol_offset + (uint64_t)h->lpol_size;
    ibot_end = (uint64_t)h->ibot_offset + (uint64_t)h->ibot_size;
    if (lpol_end > (uint64_t)region_size || ibot_end > (uint64_t)region_size)
        return MESA_BIO_EINVAL;

    return MESA_BIO_OK;
}

int mesa_j804_handoff_spi_mode2(uint32_t flags)
{
    int is_r3 = (flags & MESA_J804_FLAG_SENSOR_R3) != 0U;
    int force_mode2 = (flags & MESA_J804_FLAG_SPI_MODE2) != 0U;

    return (!is_r3 || force_mode2) ? 1 : 0;
}

int mesa_j804_handoff_shmem_cnip(uint32_t flags)
{
    return ((flags & MESA_J804_FLAG_COLD_BOOT) != 0U) ? 1 : 0;
}

size_t mesa_j804_handoff_shmem_size(uint32_t flags)
{
    return ((flags & MESA_J804_FLAG_COLD_BOOT) != 0U)
               ? (size_t)MESA_J804_ARENA_SHMEM_SIZE_SEPOS13
               : (size_t)MESA_J804_ARENA_SHMEM_SIZE;
}

uint32_t mesa_j804_handoff_default_xart_guard(uint32_t flags)
{
    return ((flags & MESA_J804_FLAG_COLD_BOOT) != 0U) ? 0U : 1U;
}

void mesa_j804_format_board_tag(uint32_t board_tag, char out_name[5])
{
    size_t i;

    out_name[0] = 'j';
    out_name[1] = '8';
    out_name[2] = '0';
    out_name[3] = '4';
    out_name[4] = '\0';
    if (board_tag == 0U)
        return;
    for (i = 0U; i < 4U; i++) {
        unsigned char c = (unsigned char)((board_tag >> (8U * i)) & 0xFFU);
        if (!((c >= (unsigned char)'a' && c <= (unsigned char)'z') ||
              (c >= (unsigned char)'0' && c <= (unsigned char)'9')))
            return;
    }
    for (i = 0U; i < 4U; i++)
        out_name[i] = (char)((board_tag >> (8U * i)) & 0xFFU);
}

int mesa_j804_format_fw_filename(uint32_t board_tag, const char *kind,
                                 char *out, size_t out_cap)
{
    char board[5];
    size_t klen;
    size_t need;

    if (kind == NULL || out == NULL || kind[0] == '\0')
        return MESA_BIO_EINVAL;

    klen = strlen(kind);
    /* "<kind>-<4-char-board>.bin\0" */
    if (klen > 64U)
        return MESA_BIO_EINVAL;
    need = klen + 1U + 4U + 4U + 1U;
    if (out_cap < need)
        return MESA_BIO_ENOSPC;

    mesa_j804_format_board_tag(board_tag, board);
    memcpy(out, kind, klen);
    out[klen] = '-';
    memcpy(out + klen + 1U, board, 4U);
    memcpy(out + klen + 5U, ".bin", 5U);
    return MESA_BIO_OK;
}

static int is_valid_lower_board_name(const char *name, size_t *len_out)
{
    size_t i;

    if (name == NULL || name[0] == '\0')
        return 0;
    for (i = 0U; name[i] != '\0'; i++) {
        unsigned char c = (unsigned char)name[i];
        if (i >= MESA_J804_BOARD_NAME_MAX)
            return 0;
        if (!((c >= (unsigned char)'a' && c <= (unsigned char)'z') ||
              (c >= (unsigned char)'0' && c <= (unsigned char)'9')))
            return 0;
    }
    *len_out = i;
    return 1;
}

int mesa_j804_format_fw_filename_for_board(const char *board_override,
                                           uint32_t board_tag,
                                           const char *kind,
                                           char *out, size_t out_cap)
{
    size_t klen, blen, need;

    if (kind == NULL || out == NULL || kind[0] == '\0')
        return MESA_BIO_EINVAL;

    if (board_override == NULL || board_override[0] == '\0')
        return mesa_j804_format_fw_filename(board_tag, kind, out, out_cap);

    klen = strlen(kind);
    if (klen > 64U || !is_valid_lower_board_name(board_override, &blen))
        return MESA_BIO_EINVAL;

    need = klen + 1U + blen + 4U + 1U;
    if (out_cap < need)
        return MESA_BIO_ENOSPC;

    memcpy(out, kind, klen);
    out[klen] = '-';
    memcpy(out + klen + 1U, board_override, blen);
    memcpy(out + klen + 1U + blen, ".bin", 5U);
    return MESA_BIO_OK;
}

/*
 * Parse ACPI _DSD output buffer arguments (ACPI_METHOD_ARGUMENT wire format:
 * uint16 Type, uint16 DataLength, uint8 Data[max(4, DataLength)]) for the
 * standard Device Properties UUID (daffd814-6eba-4d8c-8a91-bc9bbf4aa301) and
 * string property "ntasp,board". Returns lowercase ASCII [a-z0-9]{1..16}.
 */
typedef struct mesa_acpi_arg_view {
    uint16_t       type;
    const uint8_t *data;
    size_t         data_len;
    size_t         total_len;
} mesa_acpi_arg_view_t;

#define MESA_ACPI_ARG_STRING   1U
#define MESA_ACPI_ARG_BUFFER   2U
#define MESA_ACPI_ARG_PACKAGE  3U

static int mesa_acpi_next_arg(const uint8_t *buf, size_t len, mesa_acpi_arg_view_t *out)
{
    size_t payload;
    size_t total;

    if (buf == NULL || out == NULL || len < 8U)
        return 0;
    out->type = mesa_le16_read(buf);
    out->data_len = (size_t)mesa_le16_read(buf + 2U);
    payload = (out->data_len < 4U) ? 4U : out->data_len;
    if (payload > (size_t)-1 - 4U)
        return 0;
    total = 4U + payload;
    if (total > len)
        return 0;
    out->data = buf + 4U;
    out->total_len = total;
    return 1;
}

int mesa_j804_parse_dsd_board(const uint8_t *args, size_t args_len,
                              uint32_t arg_count,
                              char *out, size_t out_cap)
{
    static const uint8_t kDsdUuid[16] = {
        0x14U, 0xD8U, 0xFFU, 0xDAU, 0xBAU, 0x6EU, 0x8CU, 0x4DU,
        0x8AU, 0x91U, 0xBCU, 0x9BU, 0xBFU, 0x4AU, 0xA3U, 0x01U
    };
    static const char kBoardKey[] = "ntasp,board";
    size_t off = 0U;
    uint32_t idx;
    int found = 0;

    if (args == NULL || out == NULL || out_cap < 2U)
        return MESA_BIO_EINVAL;
    out[0] = '\0';
    if (arg_count < 2U || (arg_count & 1U) != 0U)
        return MESA_BIO_EINVAL;

    for (idx = 0U; idx < arg_count; idx += 2U) {
        mesa_acpi_arg_view_t uuid_arg;
        mesa_acpi_arg_view_t pkg_arg;

        if (!mesa_acpi_next_arg(args + off, args_len - off, &uuid_arg))
            return MESA_BIO_EINVAL;
        off += uuid_arg.total_len;
        if (!mesa_acpi_next_arg(args + off, args_len - off, &pkg_arg))
            return MESA_BIO_EINVAL;
        off += pkg_arg.total_len;

        if (uuid_arg.type != MESA_ACPI_ARG_BUFFER ||
            uuid_arg.data_len != sizeof(kDsdUuid) ||
            memcmp(uuid_arg.data, kDsdUuid, sizeof(kDsdUuid)) != 0)
            continue;

        if (pkg_arg.type != MESA_ACPI_ARG_PACKAGE)
            return MESA_BIO_EINVAL;

        {
            size_t poff = 0U;
            while (poff < pkg_arg.data_len) {
                mesa_acpi_arg_view_t entry, key, val;

                if (!mesa_acpi_next_arg(pkg_arg.data + poff, pkg_arg.data_len - poff, &entry) ||
                    entry.type != MESA_ACPI_ARG_PACKAGE)
                    return MESA_BIO_EINVAL;
                poff += entry.total_len;

                if (!mesa_acpi_next_arg(entry.data, entry.data_len, &key))
                    return MESA_BIO_EINVAL;
                if (!mesa_acpi_next_arg(entry.data + key.total_len,
                                        entry.data_len - key.total_len, &val))
                    return MESA_BIO_EINVAL;
                if (key.total_len + val.total_len != entry.data_len)
                    return MESA_BIO_EINVAL;

                if (key.type != MESA_ACPI_ARG_STRING ||
                    key.data_len != sizeof(kBoardKey) ||
                    memcmp(key.data, kBoardKey, sizeof(kBoardKey)) != 0)
                    continue;

                if (found)
                    return MESA_BIO_EINVAL;
                if (val.type != MESA_ACPI_ARG_STRING || val.data_len < 2U ||
                    val.data[val.data_len - 1U] != 0U)
                    return MESA_BIO_EINVAL;

                {
                    size_t slen = val.data_len - 1U;
                    size_t i;

                    if (slen == 0U || slen > MESA_J804_BOARD_NAME_MAX || slen + 1U > out_cap)
                        return MESA_BIO_EINVAL;
                    for (i = 0U; i < slen; i++) {
                        unsigned char c = val.data[i];
                        if (c >= (unsigned char)'A' && c <= (unsigned char)'Z')
                            c = (unsigned char)(c - (unsigned char)'A' + (unsigned char)'a');
                        if (!((c >= (unsigned char)'a' && c <= (unsigned char)'z') ||
                              (c >= (unsigned char)'0' && c <= (unsigned char)'9')))
                            return MESA_BIO_EINVAL;
                        out[i] = (char)c;
                    }
                    out[slen] = '\0';
                    found = 1;
                }
            }
        }
    }

    if (off != args_len)
        return MESA_BIO_EINVAL;

    return found ? MESA_BIO_OK : MESA_BIO_ENOENT;
}

static size_t align_up_sz(size_t v, size_t align)
{
    return (v + align - 1U) & ~(align - 1U);
}

static void write_shmem_entry(uint8_t *buf, size_t idx, const char fourcc[4],
                              size_t alloc_size, size_t offset)
{
    uint8_t *e = buf + idx * 16U;

    memcpy(e, fourcc, 4U);
    mesa_le32_write(e + 4U, (uint32_t)alloc_size);
    mesa_le64_write(e + 8U, (uint64_t)offset);
}

int mesa_j804_build_shmem_ex(uint8_t *buf, size_t capacity,
                             const uint8_t *lpol, size_t lpol_len,
                             const uint8_t *ibot, size_t ibot_len,
                             int use_cnip)
{
    static const size_t kPayloadBase = 0x4000U;
    static const size_t kPayloadAlign = 0x4000U;
    static const size_t kCinpMinSize = 0x8000U;
    const char *first_fourcc = use_cnip ? "CNIP" : "CINP";
    size_t cinp_off, cinp_size;
    size_t opla_off, opla_size;
    size_t ipis_off, ipis_size;
    size_t total_end;

    if (buf == NULL || lpol == NULL || ibot == NULL)
        return MESA_BIO_EINVAL;
    if (lpol_len == 0U || ibot_len == 0U || capacity < kPayloadBase)
        return MESA_BIO_EINVAL;
    if (lpol_len > capacity || ibot_len > capacity)
        return MESA_BIO_ENOSPC;

    cinp_off = kPayloadBase;
    cinp_size = align_up_sz(1U + 4U, kPayloadAlign);
    if (cinp_size < kCinpMinSize)
        cinp_size = kCinpMinSize;

    opla_off = cinp_off + cinp_size;
    opla_size = align_up_sz(lpol_len + 4U, kPayloadAlign);
    if (opla_size < lpol_len + 4U)
        return MESA_BIO_ENOSPC;

    ipis_off = opla_off + opla_size;
    if (ipis_off < opla_off)
        return MESA_BIO_ENOSPC;
    ipis_size = align_up_sz(ibot_len + 4U, kPayloadAlign);
    if (ipis_size < ibot_len + 4U)
        return MESA_BIO_ENOSPC;

    total_end = ipis_off + ipis_size;
    if (total_end < ipis_off || total_end > capacity)
        return MESA_BIO_ENOSPC;

    memset(buf, 0, capacity);

    /* Write payloads before directory entries so partial failure never leaves a valid header. */
    mesa_le32_write(buf + cinp_off, 1U);
    buf[cinp_off + 4U] = 0U;

    mesa_le32_write(buf + opla_off, (uint32_t)lpol_len);
    memcpy(buf + opla_off + 4U, lpol, lpol_len);

    mesa_le32_write(buf + ipis_off, (uint32_t)ibot_len);
    memcpy(buf + ipis_off + 4U, ibot, ibot_len);

    write_shmem_entry(buf, 0U, first_fourcc, cinp_size, cinp_off);
    write_shmem_entry(buf, 1U, "OPLA", opla_size, opla_off);
    write_shmem_entry(buf, 2U, "IPIS", ipis_size, ipis_off);
    write_shmem_entry(buf, 3U, "llun", 0U, 0U);

    return MESA_BIO_OK;
}

int mesa_j804_build_shmem(uint8_t *buf, size_t capacity,
                          const uint8_t *lpol, size_t lpol_len,
                          const uint8_t *ibot, size_t ibot_len)
{
    return mesa_j804_build_shmem_ex(buf, capacity, lpol, lpol_len,
                                    ibot, ibot_len, 0);
}

/* ------------------------------------------------------------------ */
/* Mailbox & Control codecs                                            */
/* ------------------------------------------------------------------ */

mesa_j804_msg_fields_t mesa_j804_msg_decode(mesa_j804_msg_t msg)
{
    mesa_j804_msg_fields_t f;

    f.ep      = (uint8_t)(msg.msg0 & 0xFFULL);
    f.tag     = (uint8_t)((msg.msg0 >> 8) & 0xFFULL);
    f.ty      = (uint8_t)((msg.msg0 >> 16) & 0xFFULL);
    f.param   = (uint8_t)((msg.msg0 >> 24) & 0xFFULL);
    f.data_lo = (uint32_t)(msg.msg0 >> 32);
    return f;
}

int mesa_j804_encode_shmem_reg(uint64_t dva, size_t size, mesa_j804_msg_t *out)
{
    const uint64_t unit = 1ULL << MESA_SEP_IOVA_SHIFT;
    uint64_t size_pages;
    uint64_t iova_pages;

    if (out == NULL)
        return MESA_BIO_EINVAL;
    if (size == 0U || (((uint64_t)size) & (unit - 1ULL)) != 0ULL)
        return MESA_BIO_EINVAL;
    if ((dva & (unit - 1ULL)) != 0ULL)
        return MESA_BIO_EINVAL;

    size_pages = ((uint64_t)size) >> MESA_SEP_IOVA_SHIFT;
    if (size_pages > 0xFFULL)
        return MESA_BIO_EINVAL;

    /* Preserve BIT(40) alias: 0x10000004000 >> 12 == 0x10000004 (fits in u32). */
    iova_pages = dva >> MESA_SEP_IOVA_SHIFT;
    if (iova_pages > 0xFFFFFFFFULL)
        return MESA_BIO_EINVAL;

    out->msg0 = (uint64_t)MESA_SEP_EP_SHMEM |
                (size_pages << 16) |
                (iova_pages << 32);
    out->msg1 = 0ULL;
    return MESA_BIO_OK;
}

mesa_j804_msg_t mesa_j804_encode_boot_tz0(void)
{
    mesa_j804_msg_t m;

    m.msg0 = (uint64_t)MESA_SEP_EP_BOOT |
             ((uint64_t)MESA_SEP_BOOT_MSG_TZ0 << 16);
    m.msg1 = 0ULL;
    return m;
}

int mesa_j804_encode_boot_img4(uint64_t sepfw_dva, mesa_j804_msg_t *out)
{
    const uint64_t unit = 1ULL << MESA_SEP_IOVA_SHIFT;
    uint64_t iova_pages;

    if (out == NULL || (sepfw_dva & (unit - 1ULL)) != 0ULL)
        return MESA_BIO_EINVAL;
    iova_pages = sepfw_dva >> MESA_SEP_IOVA_SHIFT;
    if (iova_pages == 0ULL || iova_pages > 0xFFFFFFFFULL)
        return MESA_BIO_EINVAL;

    out->msg0 = (uint64_t)MESA_SEP_EP_BOOT |
                ((uint64_t)MESA_SEP_BOOT_MSG_IMG4 << 16) |
                (iova_pages << 32);
    out->msg1 = 0ULL;
    return MESA_BIO_OK;
}

int mesa_j804_encode_boot_set_shmem(uint64_t shmem_dva, mesa_j804_msg_t *out)
{
    const uint64_t unit = 1ULL << MESA_SEP_IOVA_SHIFT;
    uint64_t iova_pages;

    if (out == NULL || (shmem_dva & (unit - 1ULL)) != 0ULL)
        return MESA_BIO_EINVAL;
    iova_pages = shmem_dva >> MESA_SEP_IOVA_SHIFT;
    if (iova_pages == 0ULL || iova_pages > 0xFFFFFFFFULL)
        return MESA_BIO_EINVAL;

    out->msg0 = (uint64_t)MESA_SEP_EP_SHMEM |
                ((uint64_t)MESA_SEP_SHMEM_MSG_SET << 16) |
                (iova_pages << 32);
    out->msg1 = 0ULL;
    return MESA_BIO_OK;
}

mesa_j804_msg_t mesa_j804_encode_control(uint8_t tag, uint8_t ty,
                                         uint8_t param, uint32_t data)
{
    mesa_j804_msg_t m;

    m.msg0 = (uint64_t)MESA_SEP_EP_CONTROL |
             ((uint64_t)tag << 8) |
             ((uint64_t)ty << 16) |
             ((uint64_t)param << 24) |
             ((uint64_t)data << 32);
    m.msg1 = 0ULL;
    return m;
}

int mesa_j804_encode_ool_in_size(uint8_t tag, uint8_t ep, uint32_t len,
                                 mesa_j804_msg_t *out)
{
    if (out == NULL || len == 0U)
        return MESA_BIO_EINVAL;
    *out = mesa_j804_encode_control(tag, MESA_SEP_CTRL_OP_OOL_IN_SIZE, ep, len);
    return MESA_BIO_OK;
}

int mesa_j804_encode_ool_in_addr(uint8_t tag, uint8_t ep, uint64_t dva,
                                 mesa_j804_msg_t *out)
{
    uint64_t pages;

    if (out == NULL || (dva & ((1ULL << MESA_SEP_IOVA_SHIFT) - 1ULL)) != 0ULL)
        return MESA_BIO_EINVAL;
    pages = dva >> MESA_SEP_IOVA_SHIFT;
    if (pages > 0xFFFFFFFFULL)
        return MESA_BIO_EINVAL;
    *out = mesa_j804_encode_control(tag, MESA_SEP_CTRL_OP_OOL_IN_ADDR, ep,
                                    (uint32_t)pages);
    return MESA_BIO_OK;
}

int mesa_j804_encode_ool_out_size(uint8_t tag, uint8_t ep, uint32_t len,
                                  mesa_j804_msg_t *out)
{
    if (out == NULL || len == 0U)
        return MESA_BIO_EINVAL;
    *out = mesa_j804_encode_control(tag, MESA_SEP_CTRL_OP_OOL_OUT_SIZE, ep, len);
    return MESA_BIO_OK;
}

int mesa_j804_encode_ool_out_addr(uint8_t tag, uint8_t ep, uint64_t dva,
                                  mesa_j804_msg_t *out)
{
    uint64_t pages;

    if (out == NULL || (dva & ((1ULL << MESA_SEP_IOVA_SHIFT) - 1ULL)) != 0ULL)
        return MESA_BIO_EINVAL;
    pages = dva >> MESA_SEP_IOVA_SHIFT;
    if (pages > 0xFFFFFFFFULL)
        return MESA_BIO_EINVAL;
    *out = mesa_j804_encode_control(tag, MESA_SEP_CTRL_OP_OOL_OUT_ADDR, ep,
                                    (uint32_t)pages);
    return MESA_BIO_OK;
}

/* ------------------------------------------------------------------ */
/* xARM codecs                                                         */
/* ------------------------------------------------------------------ */

mesa_j804_xarm_req_t mesa_j804_decode_xarm(mesa_j804_msg_t msg)
{
    uint8_t b[8];
    mesa_j804_xarm_req_t r;

    mesa_le64_write(b, msg.msg0);
    r.tag     = b[1];
    r.opcode  = b[2];
    r.length  = mesa_le16_read(b + 3U);
    r.args[0] = b[5];
    r.args[1] = b[6];
    r.args[2] = b[7];
    return r;
}

mesa_j804_msg_t mesa_j804_encode_xarm_reply(const mesa_j804_xarm_reply_t *r)
{
    uint8_t b[8];
    mesa_j804_msg_t m;

    b[0] = MESA_SEP_EP_XARM;
    b[1] = r->tag;
    b[2] = r->status;
    mesa_le16_write(b + 3U, r->length);
    b[5] = r->args[0];
    b[6] = r->args[1];
    b[7] = r->args[2];
    m.msg0 = mesa_le64_read(b);
    m.msg1 = 0ULL;
    return m;
}

/* ------------------------------------------------------------------ */
/* SBIO GenericTransfer & payload codecs                               */
/* ------------------------------------------------------------------ */

mesa_j804_msg_t mesa_j804_encode_sbio(uint16_t opcode, uint8_t marker, uint16_t seq)
{
    mesa_j804_msg_t m;

    m.msg0 = (uint64_t)MESA_SEP_EP_SBIO |
             ((uint64_t)marker << 8) |
             ((uint64_t)opcode << 16) |
             ((uint64_t)seq << 48);
    m.msg1 = 0ULL;
    return m;
}

void mesa_j804_gt_encode(const mesa_j804_gt_packet_t *pkt, uint8_t out[MESA_GT_HEADER_LEN])
{
    mesa_le32_write(out + 0U,  pkt->version);
    mesa_le32_write(out + 4U,  pkt->total);
    mesa_le32_write(out + 8U,  pkt->offset);
    mesa_le32_write(out + 12U, pkt->flags);
    mesa_le32_write(out + 16U, pkt->err);
    mesa_le32_write(out + 20U, pkt->opcode);
    mesa_le32_write(out + 24U, pkt->chunk);
}

void mesa_j804_gt_decode(const uint8_t in[MESA_GT_HEADER_LEN], mesa_j804_gt_packet_t *pkt)
{
    pkt->version = mesa_le32_read(in + 0U);
    pkt->total   = mesa_le32_read(in + 4U);
    pkt->offset  = mesa_le32_read(in + 8U);
    pkt->flags   = mesa_le32_read(in + 12U);
    pkt->err     = mesa_le32_read(in + 16U);
    pkt->opcode  = mesa_le32_read(in + 20U);
    pkt->chunk   = mesa_le32_read(in + 24U);
}

int mesa_j804_gt_header_landed(const uint8_t hdr[MESA_GT_HEADER_LEN],
                               uint8_t marker, uint8_t poison)
{
    uint32_t poison_word = (uint32_t)poison |
                           ((uint32_t)poison << 8) |
                           ((uint32_t)poison << 16) |
                           ((uint32_t)poison << 24);

    if (marker == MESA_GT_MARKER_ERROR)
        return mesa_le32_read(hdr + 16U) != poison_word;

    if (marker == MESA_GT_MARKER_FIRST || marker == MESA_GT_MARKER_NEXT) {
        static const size_t kDataWords[6] = { 0U, 1U, 2U, 4U, 5U, 6U };
        size_t i;
        for (i = 0; i < 6U; i++) {
            if (mesa_le32_read(hdr + kDataWords[i] * 4U) == poison_word)
                return 0;
        }
        return 1;
    }

    return 1;
}

size_t mesa_j804_sbio_build_image_init(uint8_t *out, size_t out_cap,
                                       int for_enrolment,
                                       int first_image, int last_image,
                                       uint32_t capture_counter,
                                       int32_t user_id,
                                       uint64_t monotonic_ns,
                                       const uint8_t *acm_handle_16)
{
    size_t len = (acm_handle_16 != NULL) ? MESA_SBIO_IMAGE_INIT_ACM_LEN
                                         : MESA_SBIO_IMAGE_INIT_BASE_LEN;
    uint64_t scaled;

    if (out == NULL || out_cap < len)
        return 0U;

    memset(out, 0, len);

    if (acm_handle_16 != NULL) {
        mesa_le32_write(out + 0x00U, MESA_SBIO_MATCH_MODE_ACM);
        mesa_le32_write(out + 0x93U, MESA_SCRD_ACM_HANDLE_LEN);
        memcpy(out + 0x97U, acm_handle_16, MESA_SCRD_ACM_HANDLE_LEN);
    }

    if (first_image)
        out[0x07U] = 1U;
    if (last_image)
        out[for_enrolment ? 0x08U : 0x09U] = 1U;
    out[for_enrolment ? 0x13U : 0x12U] = 1U;

    /* 24 MHz tick count from ns without u128 overflow */
    scaled = (monotonic_ns / 1000ULL) * 24ULL + ((monotonic_ns % 1000ULL) * 24ULL) / 1000ULL;
    mesa_le64_write(out + 0x40U, scaled);
    mesa_le32_write(out + 0x48U, capture_counter);
    mesa_le32_write(out + 0x4FU, 1U); /* built-in device */
    mesa_le32_write(out + 0x67U, (uint32_t)user_id);

    return len;
}

size_t mesa_j804_sbio_build_begin_enrol(uint8_t *out, size_t out_cap,
                                        int32_t user_id,
                                        uint32_t auth_type,
                                        const uint8_t token[16])
{
    if (out == NULL || token == NULL || out_cap < MESA_SBIO_BEGIN_ENROL_LEN)
        return 0U;

    memset(out, 0, MESA_SBIO_BEGIN_ENROL_LEN);
    mesa_le32_write(out + 0x00U, 0U);
    mesa_le32_write(out + 0x04U, (uint32_t)user_id);
    mesa_le32_write(out + 0x08U, auth_type);
    mesa_le32_write(out + 0x0CU, 16U);
    memcpy(out + 0x10U, token, 16U);
    return MESA_SBIO_BEGIN_ENROL_LEN;
}

void mesa_j804_sbio_build_save_selector(uint8_t out[MESA_SBIO_SAVE_SELECTOR_LEN],
                                        int32_t catacomb_user)
{
    memset(out, 0, MESA_SBIO_SAVE_SELECTOR_LEN);
    mesa_le32_write(out, (uint32_t)catacomb_user);
}

void mesa_j804_sbio_build_identity_v1(uint8_t out[MESA_SBIO_IDENTITY_V1_LEN],
                                      const mesa_j804_identity_v1_t *id)
{
    mesa_le32_write(out, (uint32_t)id->user_id);
    memcpy(out + 4U, id->uuid, 16U);
}

int mesa_j804_sbio_parse_assessment(const uint8_t *buf, size_t len,
                                    mesa_j804_assess_info_t *out)
{
    if (buf == NULL || out == NULL || len < MESA_SBIO_ASSESS_MIN_LEN)
        return MESA_BIO_EINVAL;

    memset(out, 0, sizeof(*out));
    out->usable_for_match = (buf[0x06U] != 0U) ? 1 : 0;
    out->usable_for_enrol = (buf[0x07U] != 0U) ? 1 : 0;
    out->feedback         = mesa_le32_read(buf + 14U);
    out->problem          = mesa_le32_read(buf + 40U);
    out->dirt             = buf[64U];

    if (out->feedback == 205U)
        out->wbdi_reject_detail = MESA_BIO_REJECT_TOO_FAST;
    else
        out->wbdi_reject_detail = MESA_BIO_REJECT_POOR_QUALITY;

    return MESA_BIO_OK;
}

int mesa_j804_sbio_parse_match_result(const uint8_t *buf, size_t len,
                                      mesa_j804_match_result_t *out)
{
    if (buf == NULL || out == NULL || len < MESA_SBIO_MATCH_RESULT_LEN)
        return MESA_BIO_EINVAL;

    out->user_id = (int32_t)mesa_le32_read(buf + 0U);
    memcpy(out->uuid, buf + 4U, 16U);
    return MESA_BIO_OK;
}

int mesa_j804_sbio_parse_enrol_result(const uint8_t *buf, size_t len,
                                      mesa_j804_enrol_result_t *out)
{
    if (buf == NULL || out == NULL || len < MESA_SBIO_ENROL_RESULT_LEN)
        return MESA_BIO_EINVAL;

    out->progress_raw = buf[0x004U];
    out->progress_pct = ((uint32_t)out->progress_raw * 100U + 127U) / 255U;
    out->has_template = (mesa_le32_read(buf + 0x006U) != 0U) ? 1 : 0;
    out->complete     = (mesa_le32_read(buf + 0xBFEU) != 0U) ? 1 : 0;
    return MESA_BIO_OK;
}

int mesa_j804_sbio_parse_op_device_count(const uint8_t *buf, size_t len,
                                         uint32_t *count_out)
{
    uint32_t count;

    if (buf == NULL || count_out == NULL || len < 4U)
        return MESA_BIO_EINVAL;

    count = mesa_le32_read(buf);
    if (count > (0xFFFFFFFFU - 4U) / 24U)
        return MESA_BIO_EINVAL;
    if (len != 4U + (size_t)count * 24U)
        return MESA_BIO_EINVAL;

    *count_out = count;
    return MESA_BIO_OK;
}

int mesa_j804_sbio_parse_identities(const uint8_t *buf, size_t len,
                                    int32_t filter_user_id,
                                    mesa_j804_identity_v1_t *out,
                                    size_t max_out, size_t *count_out)
{
    size_t total;
    size_t written = 0U;
    size_t i;

    if (count_out == NULL || (len % MESA_SBIO_IDENTITY_REC_LEN) != 0U)
        return MESA_BIO_EINVAL;
    if (len > 0U && buf == NULL)
        return MESA_BIO_EINVAL;

    total = len / MESA_SBIO_IDENTITY_REC_LEN;
    for (i = 0; i < total; i++) {
        const uint8_t *rec = buf + i * MESA_SBIO_IDENTITY_REC_LEN;
        int32_t uid = (int32_t)mesa_le32_read(rec);
        uint32_t sel = mesa_le32_read(rec + 20U);

        if (sel != 1U) /* built-in sensor only */
            continue;
        if (filter_user_id > 0 && uid != filter_user_id)
            continue;
        if (out != NULL && written < max_out) {
            out[written].user_id = uid;
            memcpy(out[written].uuid, rec + 4U, 16U);
            written++;
        } else if (out == NULL) {
            written++;
        }
    }

    *count_out = written;
    return MESA_BIO_OK;
}

int mesa_j804_sbio_find_component_state(const uint8_t *buf, size_t len,
                                        int32_t component_id,
                                        uint32_t *state_out)
{
    size_t pairs;
    size_t i;

    if (buf == NULL || state_out == NULL || (len % 8U) != 0U)
        return MESA_BIO_EINVAL;

    pairs = len / 8U;
    for (i = 0; i < pairs; i++) {
        int32_t id = (int32_t)mesa_le32_read(buf + i * 8U);
        if (id == component_id) {
            *state_out = mesa_le32_read(buf + i * 8U + 4U);
            return MESA_BIO_OK;
        }
    }
    return MESA_BIO_ENOENT;
}

/* ------------------------------------------------------------------ */
/* SKS wire & IPC image codecs                                         */
/* ------------------------------------------------------------------ */

uint8_t mesa_j804_sks_seq_from_counter(uint8_t counter)
{
    return (uint8_t)(0x60U | (counter & (uint8_t)(~0x60U)));
}

mesa_j804_msg_t mesa_j804_encode_sks(uint8_t selector, uint8_t seq, uint16_t len)
{
    mesa_j804_msg_t m;

    m.msg0 = (uint64_t)MESA_SEP_EP_SKS |
             ((uint64_t)selector << 8) |
             ((uint64_t)seq << 16) |
             ((uint64_t)len << 48);
    m.msg1 = 0ULL;
    return m;
}

mesa_j804_sks_reply_t mesa_j804_decode_sks(mesa_j804_msg_t msg)
{
    uint8_t b[8];
    mesa_j804_sks_reply_t r;

    mesa_le64_write(b, msg.msg0);
    r.selector      = (uint8_t)(b[1] & (uint8_t)(~MESA_SKS_REPLY_BIT));
    r.seq           = b[2];
    r.status        = (int8_t)b[3];
    r.response_size = mesa_le16_read(b + 6U);
    return r;
}

int mesa_j804_sks_build_request(uint32_t version, uint64_t timestamp_us,
                                const uint8_t *body, size_t body_len,
                                uint8_t *out, size_t out_cap, size_t *out_len)
{
    uint8_t digest[32];
    size_t total;
    size_t digest_end;

    if (out == NULL || out_len == NULL)
        return MESA_BIO_EINVAL;
    if (version != 1U && version != 2U)
        return MESA_BIO_EINVAL;
    if (body_len > 0U && body == NULL)
        return MESA_BIO_EINVAL;

    total = MESA_SKS_HEADER_WIRE + body_len;
    if (total < MESA_SKS_HEADER_WIRE || total > out_cap || total > 0xFFFFU)
        return MESA_BIO_ENOSPC;

    memset(out, 0, MESA_SKS_HEADER_WIRE);
    mesa_le32_write(out + 0U, MESA_SKS_HEADER_SIZE);
    /* Header starts at offset 4: +0x10 version, +0x14 timestamp */
    mesa_le32_write(out + 4U + 0x10U, version);
    mesa_le64_write(out + 4U + 0x14U, timestamp_us);
    if (body_len > 0U)
        memcpy(out + MESA_SKS_HEADER_WIRE, body, body_len);

    digest_end = (version == 2U) ? (size_t)MESA_SKS_HEADER_SIZE : 0x48U;
    mesa_sha256_two(out + 4U + 0x10U, digest_end - 0x10U,
                    out + MESA_SKS_HEADER_WIRE, body_len,
                    digest);
    memcpy(out + 4U, digest, 16U);
    mesa_secure_zero(digest, sizeof(digest));

    *out_len = total;
    return MESA_BIO_OK;
}

int mesa_j804_sks_parse_response(const uint8_t *raw, size_t raw_len,
                                 const uint8_t **body_out, size_t *body_len_out)
{
    uint32_t hdr_size;
    size_t body_at;

    if (raw == NULL || body_out == NULL || body_len_out == NULL || raw_len < 4U)
        return MESA_BIO_EINVAL;

    hdr_size = mesa_le32_read(raw);
    if (hdr_size < 0x14U)
        return MESA_BIO_EINVAL;
    body_at = 4U + (size_t)hdr_size;
    if (body_at < 4U || body_at > raw_len)
        return MESA_BIO_EINVAL;

    *body_out = raw + body_at;
    *body_len_out = raw_len - body_at;
    return MESA_BIO_OK;
}

int mesa_j804_sks_read_blob(const uint8_t *body, size_t body_len, size_t off,
                            const uint8_t **blob_out, size_t *blob_len_out,
                            size_t *next_off_out)
{
    uint32_t blen;
    size_t end;
    size_t pad;
    size_t next;
    size_t i;

    if (body == NULL || blob_out == NULL || blob_len_out == NULL || next_off_out == NULL)
        return MESA_BIO_EINVAL;
    if (off > body_len || body_len - off < 4U)
        return MESA_BIO_EINVAL;

    blen = mesa_le32_read(body + off);
    if ((size_t)blen > body_len - (off + 4U))
        return MESA_BIO_EINVAL;

    end = off + 4U + (size_t)blen;
    pad = (4U - ((size_t)blen & 3U)) & 3U;
    if (pad > body_len - end)
        return MESA_BIO_EINVAL;

    next = end + pad;
    for (i = end; i < next; i++) {
        if (body[i] != 0U)
            return MESA_BIO_EINVAL;
    }

    *blob_out     = body + off + 4U;
    *blob_len_out = (size_t)blen;
    *next_off_out = next;
    return MESA_BIO_OK;
}

int mesa_j804_sks_body_put_u32(uint8_t *buf, size_t cap, size_t *pos, uint32_t v)
{
    if (buf == NULL || pos == NULL || *pos > cap || cap - *pos < 4U)
        return MESA_BIO_ENOSPC;
    mesa_le32_write(buf + *pos, v);
    *pos += 4U;
    return MESA_BIO_OK;
}

int mesa_j804_sks_body_put_i32(uint8_t *buf, size_t cap, size_t *pos, int32_t v)
{
    return mesa_j804_sks_body_put_u32(buf, cap, pos, (uint32_t)v);
}

int mesa_j804_sks_body_put_u64(uint8_t *buf, size_t cap, size_t *pos, uint64_t v)
{
    if (buf == NULL || pos == NULL || *pos > cap || cap - *pos < 8U)
        return MESA_BIO_ENOSPC;
    mesa_le64_write(buf + *pos, v);
    *pos += 8U;
    return MESA_BIO_OK;
}

int mesa_j804_sks_body_put_blob(uint8_t *buf, size_t cap, size_t *pos,
                                const uint8_t *blob, size_t blob_len)
{
    size_t pad = (4U - (blob_len & 3U)) & 3U;

    if (buf == NULL || pos == NULL || (blob_len > 0U && blob == NULL))
        return MESA_BIO_EINVAL;
    if (blob_len > 0xFFFFFFFFU)
        return MESA_BIO_EINVAL;
    if (*pos > cap || cap - *pos < 4U + blob_len + pad)
        return MESA_BIO_ENOSPC;

    mesa_le32_write(buf + *pos, (uint32_t)blob_len);
    *pos += 4U;
    if (blob_len > 0U) {
        memcpy(buf + *pos, blob, blob_len);
        *pos += blob_len;
    }
    if (pad > 0U) {
        memset(buf + *pos, 0, pad);
        *pos += pad;
    }
    return MESA_BIO_OK;
}

/* ------------------------------------------------------------------ */
/* SCRD ("DRCS") codecs                                                */
/* ------------------------------------------------------------------ */

mesa_j804_msg_t mesa_j804_encode_scrd(uint8_t request, uint16_t len)
{
    uint8_t b[8];
    mesa_j804_msg_t m;

    memset(b, 0, sizeof(b));
    b[0] = MESA_SEP_EP_SCRD;
    b[1] = request;
    mesa_le16_write(b + 2U, len);
    m.msg0 = mesa_le64_read(b);
    m.msg1 = 0ULL;
    return m;
}

mesa_j804_scrd_reply_t mesa_j804_decode_scrd(mesa_j804_msg_t msg)
{
    uint8_t b[8];
    mesa_j804_scrd_reply_t r;

    mesa_le64_write(b, msg.msg0);
    r.request       = b[1];
    r.response_size = mesa_le16_read(b + 2U);
    r.status        = (int32_t)mesa_le32_read(b + 4U);
    return r;
}

static void scrd_write_hdr(uint8_t out[MESA_SCRD_MAX_CMD_LEN],
                           uint8_t cmd, uint8_t byte5, uint8_t version)
{
    memset(out, 0, MESA_SCRD_MAX_CMD_LEN);
    out[0] = 'D';
    out[1] = 'R';
    out[2] = 'C';
    out[3] = 'S';
    out[4] = cmd;
    out[5] = byte5;
    out[6] = 0U;
    out[7] = version;
}

size_t mesa_j804_scrd_build_init(uint8_t out[MESA_SCRD_MAX_CMD_LEN])
{
    scrd_write_hdr(out, MESA_SCRD_CMD_INITIALIZE, 0x28U, 0U);
    return 8U;
}

size_t mesa_j804_scrd_build_create_tracked(uint8_t out[MESA_SCRD_MAX_CMD_LEN],
                                           int32_t session_uid)
{
    scrd_write_hdr(out, MESA_SCRD_CMD_CREATE_TRACKED, 0U, 1U);
    mesa_le32_write(out + 8U, (uint32_t)session_uid);
    return 12U;
}

size_t mesa_j804_scrd_build_externalize(uint8_t out[MESA_SCRD_MAX_CMD_LEN],
                                        const uint8_t handle[MESA_SCRD_ACM_HANDLE_LEN])
{
    scrd_write_hdr(out, MESA_SCRD_CMD_EXTERNALIZE, 0U, 1U);
    memcpy(out + 8U, handle, MESA_SCRD_ACM_HANDLE_LEN);
    return 8U + MESA_SCRD_ACM_HANDLE_LEN;
}

size_t mesa_j804_scrd_build_delete(uint8_t out[MESA_SCRD_MAX_CMD_LEN],
                                   const uint8_t handle[MESA_SCRD_ACM_HANDLE_LEN])
{
    scrd_write_hdr(out, MESA_SCRD_CMD_DELETE, 0U, 1U);
    memcpy(out + 8U, handle, MESA_SCRD_ACM_HANDLE_LEN);
    return 8U + MESA_SCRD_ACM_HANDLE_LEN;
}

size_t mesa_j804_scrd_build_verify_enrollment(uint8_t out[MESA_SCRD_MAX_CMD_LEN],
                                              const uint8_t handle[MESA_SCRD_ACM_HANDLE_LEN])
{
    static const char kPolicy[] = "TouchIdEnrollment";
    size_t n = 8U;

    scrd_write_hdr(out, MESA_SCRD_CMD_VERIFY_POLICY, 0U, 1U);
    memcpy(out + n, handle, MESA_SCRD_ACM_HANDLE_LEN);
    n += MESA_SCRD_ACM_HANDLE_LEN;
    memcpy(out + n, kPolicy, sizeof(kPolicy) - 1U);
    n += sizeof(kPolicy) - 1U;
    /* NUL + preflight(0) + u32 flags(0) + u32 param_count(0) */
    n += 1U + 1U + 4U + 4U;
    return n;
}

size_t mesa_j804_scrd_build_verify_unlock(uint8_t out[MESA_SCRD_MAX_CMD_LEN],
                                          const uint8_t handle[MESA_SCRD_ACM_HANDLE_LEN],
                                          int32_t user_id, int preflight)
{
    static const char kPolicy[] = "DeviceOwnerAuthenticationWithBiometrics";
    size_t n = 8U;

    scrd_write_hdr(out, MESA_SCRD_CMD_VERIFY_POLICY, 0U, 1U);
    memcpy(out + n, handle, MESA_SCRD_ACM_HANDLE_LEN);
    n += MESA_SCRD_ACM_HANDLE_LEN;
    memcpy(out + n, kPolicy, sizeof(kPolicy) - 1U);
    n += sizeof(kPolicy); /* includes NUL */
    out[n++] = preflight ? 1U : 0U;
    n += 4U; /* max global credential age = 0 */
    mesa_le32_write(out + n, 1U); /* 1 parameter */
    n += 4U;
    mesa_le32_write(out + n, 4U); /* param type: USER_ID */
    mesa_le32_write(out + n + 4U, 4U); /* value len */
    mesa_le32_write(out + n + 8U, (uint32_t)user_id);
    n += 12U;
    return n;
}

int mesa_j804_scrd_parse_tracked_create(const uint8_t *reply, size_t len,
                                        uint8_t handle_out[MESA_SCRD_ACM_HANDLE_LEN])
{
    if (reply == NULL || handle_out == NULL || len != MESA_SCRD_TRACKED_REPLY_LEN)
        return MESA_BIO_EINVAL;
    if (reply[MESA_SCRD_TRACKED_REPLY_LEN - 1U] > 1U)
        return MESA_BIO_EINVAL;
    memcpy(handle_out, reply, MESA_SCRD_ACM_HANDLE_LEN);
    return MESA_BIO_OK;
}

int mesa_j804_scrd_parse_policy_answer(const uint8_t *reply, size_t len,
                                       mesa_j804_scrd_policy_answer_t *out)
{
    uint32_t sat;
    size_t rest;

    if (reply == NULL || out == NULL || len < 4U)
        return MESA_BIO_EINVAL;

    sat = mesa_le32_read(reply);
    if (sat > 1U)
        return MESA_BIO_EINVAL;

    memset(out, 0, sizeof(*out));
    out->satisfied = (sat == 1U) ? 1 : 0;

    rest = len - 4U;
    if (rest == 0U)
        return MESA_BIO_OK;
    if (rest < 16U || (size_t)mesa_le32_read(reply + 16U) != rest - 16U)
        return MESA_BIO_EINVAL;

    out->has_requirement = 1;
    out->req_type  = mesa_le32_read(reply + 4U);
    out->req_state = mesa_le32_read(reply + 8U);
    out->req_flags = mesa_le32_read(reply + 12U);
    return MESA_BIO_OK;
}

/* ------------------------------------------------------------------ */
/* Mesa V3 SPI sensor framing & status codecs                          */
/* ------------------------------------------------------------------ */

static void sensor_cmd7(uint8_t out[MESA_SENSOR_CMD_LEN], uint8_t op)
{
    out[0] = 0x80U;
    out[1] = op;
    out[2] = 0x00U;
    out[3] = 0x07U;
    out[4] = 0x00U;
    out[5] = 0x00U;
    out[6] = 0x00U;
}

void mesa_j804_sensor_cmd_get_status(uint8_t out[MESA_SENSOR_CMD_LEN])    { sensor_cmd7(out, 0x10U); }
void mesa_j804_sensor_cmd_idle(uint8_t out[MESA_SENSOR_CMD_LEN])          { sensor_cmd7(out, 0x30U); }
void mesa_j804_sensor_cmd_sleep(uint8_t out[MESA_SENSOR_CMD_LEN])         { sensor_cmd7(out, 0x31U); }
void mesa_j804_sensor_cmd_start_capture(uint8_t out[MESA_SENSOR_CMD_LEN]) { sensor_cmd7(out, 0x40U); }
void mesa_j804_sensor_cmd_pause_capture(uint8_t out[MESA_SENSOR_CMD_LEN]) { sensor_cmd7(out, 0x41U); }
void mesa_j804_sensor_cmd_setup_patch(uint8_t out[MESA_SENSOR_CMD_LEN])   { sensor_cmd7(out, 0x60U); }
void mesa_j804_sensor_cmd_get_serial(uint8_t out[MESA_SENSOR_CMD_LEN])    { sensor_cmd7(out, 0x70U); }
void mesa_j804_sensor_cmd_get_nonce(uint8_t out[MESA_SENSOR_CMD_LEN])     { sensor_cmd7(out, 0x35U); }

void mesa_j804_sensor_cmd_read(uint8_t out[MESA_SENSOR_READ_CMD_LEN], uint32_t total)
{
    out[0] = 0x80U;
    out[1] = 0x13U;
    out[2] = 0x00U;
    out[3] = 0x0BU;
    out[4] = 0x00U;
    out[5] = 0x00U;
    out[6] = 0x00U;
    mesa_le32_write(out + 7U, total);
}

void mesa_j804_sensor_parse_status(const uint8_t rx[MESA_SENSOR_STATUS_XFER_LEN],
                                   mesa_j804_sensor_status_t *out)
{
    memcpy(out->raw, rx + MESA_SENSOR_STATUS_OFFSET, MESA_SENSOR_STATUS_LEN);
    out->state    = rx[MESA_SENSOR_STATUS_OFFSET + 7U];
    out->offset12 = mesa_le32_read(rx + MESA_SENSOR_STATUS_OFFSET + 12U);
}

int mesa_j804_sensor_status_is_silent(const mesa_j804_sensor_status_t *st)
{
    uint8_t acc = 0U;
    size_t i;

    for (i = 0; i < MESA_SENSOR_STATUS_LEN; i++)
        acc |= st->raw[i];
    return acc == 0U;
}

int mesa_j804_sensor_status_finger_present(const mesa_j804_sensor_status_t *st)
{
    return (st->raw[MESA_SENSOR_FLAGS_IDX] & MESA_SENSOR_FLAG_FINGER) != 0U;
}

int mesa_j804_sensor_status_get_ident(const mesa_j804_sensor_status_t *st,
                                      uint16_t *ident_out)
{
    uint16_t id;

    if (st->state != MESA_SENSOR_STATE_IDLE)
        return 0;
    id = mesa_le16_read(st->raw + MESA_SENSOR_IDENT_IDX);
    if (id == 0U)
        return 0;
    if (ident_out != NULL)
        *ident_out = id;
    return 1;
}

int mesa_j804_sensor_status_get_available(const mesa_j804_sensor_status_t *st,
                                          uint32_t *avail_out)
{
    if (st->state != MESA_SENSOR_STATE_DATA_READY)
        return 0;
    if (avail_out != NULL)
        *avail_out = st->offset12;
    return 1;
}

uint8_t mesa_j804_sensor_status_patch_ack(const mesa_j804_sensor_status_t *st)
{
    return st->raw[MESA_SENSOR_PATCH_ACK_IDX];
}

int mesa_j804_sensor_build_framed(uint8_t frame_type,
                                  const uint8_t *payload, size_t payload_len,
                                  uint8_t *out, size_t out_cap, size_t *out_len)
{
    size_t total = MESA_SENSOR_FRAME_HDR_LEN + payload_len;

    if (payload == NULL || out == NULL || out_len == NULL)
        return MESA_BIO_EINVAL;
    if (payload_len == 0U || payload_len > MESA_SENSOR_CHALLENGE_LEN ||
        total > out_cap || total > 0xFFFFU)
        return MESA_BIO_EINVAL;

    memset(out, 0, total);
    out[0] = 0x80U;
    out[1] = frame_type;
    mesa_le16_write(out + 3U, (uint16_t)total);
    memcpy(out + MESA_SENSOR_FRAME_HDR_LEN, payload, payload_len);
    *out_len = total;
    return MESA_BIO_OK;
}

int mesa_j804_sensor_build_encrypted(const uint8_t *payload, size_t payload_len,
                                     size_t declared_len, size_t transfer_len,
                                     uint8_t *out, size_t out_cap)
{
    size_t crc_at;
    uint16_t crc;

    if (payload == NULL || out == NULL || payload_len == 0U)
        return MESA_BIO_EINVAL;
    if (declared_len <= MESA_SENSOR_ENC_OVERHEAD ||
        transfer_len < declared_len ||
        transfer_len > MESA_SENSOR_ENC_MAX_TRANSFER ||
        transfer_len > out_cap)
        return MESA_BIO_EINVAL;
    if (payload_len > declared_len - MESA_SENSOR_ENC_OVERHEAD)
        return MESA_BIO_EINVAL;

    memset(out, 0, transfer_len);
    out[0] = 0x80U;
    out[1] = MESA_SENSOR_TYPE_ENCRYPTED;
    mesa_le16_write(out + 3U, (uint16_t)declared_len);
    memcpy(out + MESA_SENSOR_FRAME_HDR_LEN, payload, payload_len);

    crc_at = declared_len - MESA_SENSOR_CRC_LEN;
    crc = mesa_crc16_ansi(out, crc_at);
    mesa_le16_write(out + crc_at, crc);
    return MESA_BIO_OK;
}

int mesa_j804_sensor_verify_frame_crc(const uint8_t *frame, size_t frame_len)
{
    size_t split;
    uint16_t expected;
    uint16_t actual;

    if (frame == NULL || frame_len < MESA_SENSOR_CRC_LEN)
        return 0;

    split    = frame_len - MESA_SENSOR_CRC_LEN;
    expected = mesa_le16_read(frame + split);
    actual   = mesa_crc16_ansi(frame, split);
    return expected == actual;
}

/* ------------------------------------------------------------------ */
/* Catacomb blob framing                                               */
/* ------------------------------------------------------------------ */

static const uint8_t g_catacomb_magic[8] = { 'S','E','P','C','T','M','B','1' };

int mesa_j804_catacomb_wrap(const uint8_t *blob, size_t blob_len,
                            uint8_t *out, size_t out_cap, size_t *out_len)
{
    if (out == NULL || out_len == NULL || (blob_len > 0U && blob == NULL))
        return MESA_BIO_EINVAL;
    if (blob_len == 0U || blob_len > MESA_CATACOMB_MAX_LEN)
        return MESA_BIO_EINVAL;
    if (out_cap < MESA_CATACOMB_HEADER_LEN + blob_len)
        return MESA_BIO_ENOSPC;

    memset(out, 0, MESA_CATACOMB_HEADER_LEN);
    memcpy(out, g_catacomb_magic, 8U);
    mesa_le32_write(out + 8U, (uint32_t)blob_len);
    mesa_le16_write(out + 12U, mesa_crc16_ccitt_false(blob, blob_len));
    memcpy(out + MESA_CATACOMB_HEADER_LEN, blob, blob_len);
    *out_len = MESA_CATACOMB_HEADER_LEN + blob_len;
    return MESA_BIO_OK;
}

int mesa_j804_catacomb_unwrap(const uint8_t *file_bytes, size_t file_len,
                              const uint8_t **blob_out, size_t *blob_len_out)
{
    uint32_t len;
    uint16_t crc;

    if (file_bytes == NULL || blob_out == NULL || blob_len_out == NULL)
        return MESA_BIO_EINVAL;
    if (file_len < MESA_CATACOMB_HEADER_LEN)
        return MESA_BIO_EINVAL;
    if (memcmp(file_bytes, g_catacomb_magic, 8U) != 0)
        return MESA_BIO_EINVAL;

    len = mesa_le32_read(file_bytes + 8U);
    crc = mesa_le16_read(file_bytes + 12U);
    if (len == 0U || len > MESA_CATACOMB_MAX_LEN)
        return MESA_BIO_EINVAL;
    if (file_len != MESA_CATACOMB_HEADER_LEN + (size_t)len)
        return MESA_BIO_EINVAL;
    if (mesa_crc16_ccitt_false(file_bytes + MESA_CATACOMB_HEADER_LEN, (size_t)len) != crc)
        return MESA_BIO_EINVAL;

    *blob_out = file_bytes + MESA_CATACOMB_HEADER_LEN;
    *blob_len_out = (size_t)len;
    return MESA_BIO_OK;
}

/* ------------------------------------------------------------------ */
/* SPI clock divider & CS timing helpers                               */
/* ------------------------------------------------------------------ */

uint32_t mesa_j804_spi_calc_clkdiv(uint32_t ref_clk_hz, uint32_t target_hz)
{
    uint32_t div;

    if (target_hz == 0U)
        return 0x7FFU;
    div = (ref_clk_hz + target_hz - 1U) / target_hz;
    if (div == 0U)
        div = 1U;
    if (div > 0x7FFU)
        div = 0x7FFU;
    return div;
}

uint32_t mesa_j804_spi_calc_cs_cycles(uint32_t ref_clk_hz, uint32_t ns)
{
    uint64_t num = (uint64_t)ref_clk_hz * (uint64_t)ns + 999999999ULL;
    uint64_t cyc = num / 1000000000ULL;

    if (cyc > 0xFFFFULL)
        cyc = 0xFFFFULL;
    return (uint32_t)cyc;
}

int mesa_j804_parse_smbios_serial(const uint8_t *raw_smbios, size_t raw_len,
                                  uint8_t out_serial[12])
{
    uint32_t table_len;
    const uint8_t *p;
    const uint8_t *end;

    if (raw_smbios == NULL || out_serial == NULL || raw_len < 8U)
        return MESA_BIO_EINVAL;

    table_len = mesa_le32_read(raw_smbios + 4U);
    if ((size_t)table_len > raw_len - 8U)
        table_len = (uint32_t)(raw_len - 8U);

    p = raw_smbios + 8U;
    end = p + table_len;

    while (p + 4U <= end) {
        uint8_t type = p[0];
        uint8_t slen = p[1];
        const uint8_t *str_start;
        const uint8_t *str_cur;

        if (slen < 4U || p + slen > end)
            break;

        str_start = p + slen;
        str_cur = str_start;

        if (type == 1U && slen >= 8U) {
            uint8_t serial_idx = p[7];
            uint8_t idx = 1U;

            if (serial_idx == 0U)
                return MESA_BIO_ENOENT;

            while (str_cur < end) {
                const uint8_t *s = str_cur;
                size_t n = 0U;

                if (*str_cur == 0U)
                    break;
                while (str_cur < end && *str_cur != 0U) {
                    str_cur++;
                    n++;
                }
                if (str_cur >= end)
                    break;
                if (idx == serial_idx) {
                    if (n == 0U || n > 12U)
                        return MESA_BIO_EINVAL;
                    memset(out_serial, 0, 12U);
                    memcpy(out_serial, s, n);
                    return MESA_BIO_OK;
                }
                idx++;
                str_cur++; /* skip NUL */
            }
            return MESA_BIO_ENOENT;
        }

        if (type == 127U)
            break;

        /* Skip unformatted string section terminated by \0\0. */
        while (str_cur + 1U < end) {
            if (str_cur[0] == 0U && str_cur[1] == 0U) {
                str_cur += 2U;
                break;
            }
            str_cur++;
        }
        if (str_cur <= p + slen)
            break;
        p = str_cur;
    }

    return MESA_BIO_ENOENT;
}
