/* SPDX-License-Identifier: MIT */
/*
 * AppleMesaBioJ804Tests.c — Host unit tests for the J804 (T8152 / Apple M6)
 * Touch ID portable protocol core, xART gigalocker store, and multi-OS guard.
 */

#include "../AppleMesaBioCore.h"
#include "../AppleMesaBioJ804Proto.h"
#include "../AppleMesaBioJ804Xart.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_failures = 0;

#define CHECK(cond) do {                                                        \
    if (!(cond)) {                                                              \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);         \
        g_failures++;                                                           \
    }                                                                           \
} while (0)

/* ------------------------------------------------------------------ */
/* In-memory 6 MiB gigalocker mock for xART / xARM tests               */
/* ------------------------------------------------------------------ */

typedef struct mock_xart_disk {
    uint8_t *image; /* 6 MiB */
    uint32_t read_calls;
    uint32_t write_calls;
    uint32_t arm_calls;
    int      writes_armed;
    uint8_t  owned_file[MESA_XART_GUARD_MAX_OWNED * MESA_XART_GUARD_ENTRY_SIZE];
    size_t   owned_len;
    int      fail_owned_append;
} mock_xart_disk_t;

static int mock_read_block(void *ctx, uint32_t block_index,
                           uint8_t out_4k[MESA_XART_BLOCK_SIZE])
{
    mock_xart_disk_t *d = (mock_xart_disk_t *)ctx;
    if (block_index >= MESA_XART_STORE_BLOCKS)
        return MESA_BIO_EINVAL;
    memcpy(out_4k, d->image + (size_t)block_index * MESA_XART_BLOCK_SIZE,
           MESA_XART_BLOCK_SIZE);
    d->read_calls++;
    return MESA_BIO_OK;
}

static int mock_arm_writes(void *ctx)
{
    mock_xart_disk_t *d = (mock_xart_disk_t *)ctx;
    d->arm_calls++;
    d->writes_armed = 1;
    return MESA_BIO_OK;
}

static int mock_write_block(void *ctx, uint32_t block_index,
                            const uint8_t in_4k[MESA_XART_BLOCK_SIZE])
{
    mock_xart_disk_t *d = (mock_xart_disk_t *)ctx;
    if (!d->writes_armed || block_index >= MESA_XART_STORE_BLOCKS)
        return MESA_BIO_EIO;
    memcpy(d->image + (size_t)block_index * MESA_XART_BLOCK_SIZE, in_4k,
           MESA_XART_BLOCK_SIZE);
    d->write_calls++;
    return MESA_BIO_OK;
}

static int mock_load_owned(void *ctx, uint8_t *buf, size_t cap, size_t *out_len)
{
    mock_xart_disk_t *d = (mock_xart_disk_t *)ctx;
    if (d->owned_len > cap)
        return MESA_BIO_ENOSPC;
    if (d->owned_len > 0U)
        memcpy(buf, d->owned_file, d->owned_len);
    *out_len = d->owned_len;
    return MESA_BIO_OK;
}

static int mock_append_owned(void *ctx, const uint8_t entry[MESA_XART_GUARD_ENTRY_SIZE])
{
    mock_xart_disk_t *d = (mock_xart_disk_t *)ctx;
    if (d->fail_owned_append)
        return MESA_BIO_EIO;
    if (d->owned_len + MESA_XART_GUARD_ENTRY_SIZE > sizeof(d->owned_file))
        return MESA_BIO_ENOSPC;
    memcpy(d->owned_file + d->owned_len, entry, MESA_XART_GUARD_ENTRY_SIZE);
    d->owned_len += MESA_XART_GUARD_ENTRY_SIZE;
    return MESA_BIO_OK;
}

static void seed_raw_slot(mock_xart_disk_t *d, size_t slot_idx,
                          uint8_t kind, const uint8_t uuid[16],
                          uint64_t rev, const uint8_t *val, size_t vlen)
{
    uint8_t *slot = d->image + slot_idx * MESA_XART_SLOT_SIZE;
    memset(slot, 0, MESA_XART_SLOT_SIZE);
    slot[0x01] = kind;
    if (uuid != NULL)
        memcpy(slot + 0x02, uuid, 16U);
    mesa_le32_write(slot + 0x12, (uint32_t)vlen);
    mesa_le32_write(slot + 0x16, mesa_crc32_ieee(val, vlen));
    mesa_le64_write(slot + 0x1A, rev);
    memcpy(slot + 0x22, val, vlen);
}

/* ------------------------------------------------------------------ */
/* Tests                                                               */
/* ------------------------------------------------------------------ */

static void test_handoff_and_shmem(void)
{
    mesa_j804_handoff_t h;
    uint8_t shmem[MESA_J804_ARENA_SHMEM_SIZE];
    uint8_t lpol[128];
    uint8_t ibot[256];
    mesa_j804_msg_t msg;
    mesa_j804_msg_fields_t f;

    memset(&h, 0, sizeof(h));
    h.magic          = MESA_J804_HANDOFF_MAGIC;
    h.version        = MESA_J804_HANDOFF_VERSION;
    h.flags          = MESA_J804_FLAG_LPOL_VALID |
                       MESA_J804_FLAG_IBOT_VALID |
                       MESA_J804_FLAG_OS_UUID_VALID |
                       MESA_J804_FLAG_DART_MAPPED |
                       MESA_J804_FLAG_XART_FOUND;
    h.arena_ipa      = 0xF81000000ULL;
    h.arena_dva      = 0x10000004000ULL;
    h.arena_size     = 0x400000ULL;
    h.lpol_offset    = 0x100U;
    h.lpol_size      = sizeof(lpol);
    h.ibot_offset    = 0x200U;
    h.ibot_size      = sizeof(ibot);
    h.xart_gl_blocks = 1536U;
    h.spi_clk_hz     = 24000000U;
    memset(h.win_os_uuid, 0x3C, sizeof(h.win_os_uuid));

    CHECK(mesa_j804_validate_handoff(&h, 0x10000U) == MESA_BIO_OK);

    /* Reject corrupt magic / zero UUID / out-of-bounds ibot */
    h.magic ^= 1ULL;
    CHECK(mesa_j804_validate_handoff(&h, 0x10000U) != MESA_BIO_OK);
    h.magic = MESA_J804_HANDOFF_MAGIC;

    memset(h.win_os_uuid, 0, sizeof(h.win_os_uuid));
    CHECK(mesa_j804_validate_handoff(&h, 0x10000U) != MESA_BIO_OK);
    memset(h.win_os_uuid, 0x3C, sizeof(h.win_os_uuid));

    h.ibot_offset = 0xFF80U;
    CHECK(mesa_j804_validate_handoff(&h, 0x10000U) != MESA_BIO_OK);
    h.ibot_offset = 0x200U;

    /* Warm-attach shmem table layout */
    memset(lpol, 0xA1, sizeof(lpol));
    memset(ibot, 0xB2, sizeof(ibot));
    CHECK(mesa_j804_build_shmem(shmem, sizeof(shmem), lpol, sizeof(lpol),
                                ibot, sizeof(ibot)) == MESA_BIO_OK);
    CHECK(memcmp(shmem + 0U, "CINP", 4U) == 0);
    CHECK(mesa_le32_read(shmem + 4U) == 0x8000U);
    CHECK(mesa_le64_read(shmem + 8U) == 0x4000ULL);
    CHECK(memcmp(shmem + 16U, "OPLA", 4U) == 0);
    CHECK(mesa_le32_read(shmem + 20U) == 0x4000U);
    CHECK(mesa_le64_read(shmem + 24U) == 0xC000ULL);
    CHECK(memcmp(shmem + 32U, "IPIS", 4U) == 0);
    CHECK(mesa_le32_read(shmem + 36U) == 0x4000U);
    CHECK(mesa_le64_read(shmem + 40U) == 0x10000ULL);
    CHECK(memcmp(shmem + 48U, "llun", 4U) == 0);
    CHECK(mesa_le32_read(shmem + 0x4000U) == 1U);
    CHECK(mesa_le32_read(shmem + 0xC000U) == sizeof(lpol));
    CHECK(memcmp(shmem + 0xC004U, lpol, sizeof(lpol)) == 0);
    CHECK(mesa_le32_read(shmem + 0x10000U) == sizeof(ibot));
    CHECK(memcmp(shmem + 0x10004U, ibot, sizeof(ibot)) == 0);

    /* Canonical shmem registration & BIT(40) DVA preservation */
    CHECK(mesa_j804_encode_shmem_reg(0xBEE00000ULL, 0x40000U, &msg) == MESA_BIO_OK);
    CHECK(msg.msg0 == 0x000BEE00004000FEULL);
    CHECK(msg.msg1 == 0ULL);

    CHECK(mesa_j804_encode_shmem_reg(0x10000004000ULL, 0x40000U, &msg) == MESA_BIO_OK);
    f = mesa_j804_msg_decode(msg);
    CHECK(f.ep == MESA_SEP_EP_SHMEM);
    CHECK(f.ty == 0x40U);
    CHECK(f.data_lo == 0x10000004U); /* BIT(40) preserved! */

    /* OOL address preserves BIT(40) */
    CHECK(mesa_j804_encode_ool_in_addr(0x05U, MESA_SEP_EP_SBIO,
                                       0x10000004000ULL + MESA_J804_ARENA_SBIO_IN_OFF,
                                       &msg) == MESA_BIO_OK);
    f = mesa_j804_msg_decode(msg);
    CHECK(f.ep == MESA_SEP_EP_CONTROL);
    CHECK(f.tag == 0x05U);
    CHECK(f.ty == MESA_SEP_CTRL_OP_OOL_IN_ADDR);
    CHECK(f.param == MESA_SEP_EP_SBIO);
    CHECK(f.data_lo == 0x10000054U);
}

static void test_checksums_and_sha256(void)
{
    static const uint8_t kDigits[9] = { '1','2','3','4','5','6','7','8','9' };
    static const uint8_t kShaEmpty[32] = {
        0xe3,0xb0,0xc4,0x42,0x98,0xfc,0x1c,0x14,0x9a,0xfb,0xf4,0xc8,0x99,0x6f,0xb9,0x24,
        0x27,0xae,0x41,0xe4,0x64,0x9b,0x93,0x4c,0xa4,0x95,0x99,0x1b,0x78,0x52,0xb8,0x55
    };
    static const uint8_t kShaAbc[32] = {
        0xba,0x78,0x16,0xbf,0x8f,0x01,0xcf,0xea,0x41,0x41,0x40,0xde,0x5d,0xae,0x22,0x23,
        0xb0,0x03,0x61,0xa3,0x96,0x17,0x7a,0x9c,0xb4,0x10,0xff,0x61,0xf2,0x00,0x15,0xad
    };
    uint8_t digest[32];

    CHECK(mesa_crc16_ccitt_false(kDigits, sizeof(kDigits)) == 0x29B1U);
    CHECK(mesa_crc32_ieee(kDigits, sizeof(kDigits)) == 0xCBF43926U);

    mesa_sha256_two(NULL, 0U, NULL, 0U, digest);
    CHECK(memcmp(digest, kShaEmpty, 32U) == 0);

    mesa_sha256_two((const uint8_t *)"a", 1U, (const uint8_t *)"bc", 2U, digest);
    CHECK(memcmp(digest, kShaAbc, 32U) == 0);
}

static void test_xart_stage1_readonly_and_stage2_guard(void)
{
    mock_xart_disk_t disk;
    mesa_xart_io_ops_t io;
    mesa_xart_store_t *store;
    uint8_t root1_val[32];
    uint8_t root2_val[32];
    uint8_t macos_uuid[16];
    uint8_t macos_val[64];
    uint8_t linux_uuid[16];
    uint8_t linux_val[48];
    uint8_t win_os_uuid[16];
    uint8_t win_sess_uuid[16];
    uint8_t win_sess_val[40];
    uint8_t win_sess_val2[40];
    uint8_t inbound[1024];
    uint8_t outbound[1024];
    mesa_j804_xarm_req_t req;
    mesa_xarm_serviced_t res;

    memset(&disk, 0, sizeof(disk));
    disk.image = (uint8_t *)calloc(1U, MESA_XART_STORE_SIZE);
    store      = (mesa_xart_store_t *)calloc(1U, sizeof(*store));
    CHECK(disk.image != NULL && store != NULL);
    if (disk.image == NULL || store == NULL) {
        free(disk.image);
        free(store);
        return;
    }

    memset(root1_val, 0x11, sizeof(root1_val));
    memset(root2_val, 0x22, sizeof(root2_val));
    memset(macos_uuid, 0xAA, sizeof(macos_uuid));
    memset(macos_val,  0x51, sizeof(macos_val));
    memset(linux_uuid, 0xBB, sizeof(linux_uuid));
    memset(linux_val,  0x62, sizeof(linux_val));
    memset(win_os_uuid, 0x77, sizeof(win_os_uuid));
    memset(win_sess_uuid, 0xCC, sizeof(win_sess_uuid));
    memset(win_sess_val,  0x88, sizeof(win_sess_val));
    memset(win_sess_val2, 0x99, sizeof(win_sess_val2));

    seed_raw_slot(&disk, 0U, 1U, NULL, 10ULL, root1_val, sizeof(root1_val));
    seed_raw_slot(&disk, 1U, 2U, NULL, 11ULL, root2_val, sizeof(root2_val));
    seed_raw_slot(&disk, 2U, 4U, macos_uuid, 12ULL, macos_val, sizeof(macos_val));
    seed_raw_slot(&disk, 3U, 3U, linux_uuid, 13ULL, linux_val, sizeof(linux_val));

    memset(&io, 0, sizeof(io));
    io.ctx                = &disk;
    io.read_block         = mock_read_block;
    io.write_block        = mock_write_block;
    io.arm_writes         = mock_arm_writes;
    io.load_owned_list    = mock_load_owned;
    io.append_owned_entry = mock_append_owned;

    /* ---- Stage 1: Default Read-Only (writes_requested = 0) ---- */
    CHECK(mesa_xart_store_open(store, &io, MESA_XART_STORE_BLOCKS, 0, 1U,
                               win_os_uuid) == MESA_BIO_OK);
    CHECK(store->writes_enabled == 0);
    CHECK(disk.arm_calls == 0U && disk.write_calls == 0U);

    /* Root read returns 17 zero prefix + payload */
    memset(&req, 0, sizeof(req));
    req.tag = 1U;
    req.opcode = MESA_XARM_OP_ROOT_READ;
    req.args[0] = 0U; /* root 1 */
    res = mesa_xarm_service(store, &req, outbound, 0U, inbound, sizeof(inbound));
    CHECK(res.reply.status == MESA_XARM_STATUS_OK);
    CHECK(res.reply.length == MESA_XARM_ROOT_READ_PREFIX + sizeof(root1_val));
    CHECK(memcmp(inbound + MESA_XARM_ROOT_READ_PREFIX, root1_val, sizeof(root1_val)) == 0);

    /* Session read returns macOS record */
    memset(&req, 0, sizeof(req));
    req.tag = 2U;
    req.opcode = MESA_XARM_OP_SESSION_READ;
    req.length = 16U;
    req.args[0] = 1U; /* kind 4 */
    memcpy(outbound, macos_uuid, 16U);
    res = mesa_xarm_service(store, &req, outbound, 16U, inbound, sizeof(inbound));
    CHECK(res.reply.status == MESA_XARM_STATUS_OK);
    CHECK(res.reply.length == sizeof(macos_val));
    CHECK(memcmp(inbound, macos_val, sizeof(macos_val)) == 0);

    /* QUERY_PROTECTED & GET_OS_UUID */
    memset(&req, 0, sizeof(req));
    req.tag = 3U;
    req.opcode = MESA_XARM_OP_QUERY_PROTECTED;
    res = mesa_xarm_service(store, &req, outbound, 0U, inbound, sizeof(inbound));
    CHECK(res.reply.status == MESA_XARM_STATUS_OK && res.reply.args[0] == 1U);

    memset(&req, 0, sizeof(req));
    req.tag = 4U;
    req.opcode = MESA_XARM_OP_GET_OS_UUID;
    req.length = 0x1234U; /* Must be echoed unchanged */
    res = mesa_xarm_service(store, &req, outbound, 0U, inbound, sizeof(inbound));
    CHECK(res.reply.status == MESA_XARM_STATUS_OK);
    CHECK(res.reply.length == 0x1234U);
    CHECK(res.reply_bytes == 16U);
    CHECK(memcmp(inbound, win_os_uuid, 16U) == 0);

    /* Stage 1 MUST refuse ALL writes & deletes with ZERO arm_writes / write_block calls */
    memcpy(outbound, win_sess_uuid, 16U);
    memcpy(outbound + 16U, win_sess_val, sizeof(win_sess_val));
    {
        size_t wlen = 16U + sizeof(win_sess_val);
        uint16_t crc = mesa_crc16_ccitt_false(outbound, wlen);
        memset(&req, 0, sizeof(req));
        req.tag = 5U;
        req.opcode = MESA_XARM_OP_SESSION_WRITE;
        req.length = (uint16_t)wlen;
        req.args[0] = 1U;
        req.args[1] = (uint8_t)(crc & 0xFFU);
        req.args[2] = (uint8_t)(crc >> 8);
        res = mesa_xarm_service(store, &req, outbound, wlen, inbound, sizeof(inbound));
        CHECK(res.reply.status == MESA_XARM_STATUS_FAILED);
    }
    CHECK(disk.arm_calls == 0U && disk.write_calls == 0U);

    /* ---- Stage 2: Guarded Writes (writes_requested = 1, guard_level = 1) ---- */
    CHECK(mesa_xart_store_open(store, &io, MESA_XART_STORE_BLOCKS, 1, 1U,
                               win_os_uuid) == MESA_BIO_OK);
    CHECK(store->writes_enabled == 1);
    CHECK(store->writes_armed == 0);
    CHECK(disk.arm_calls == 0U && disk.write_calls == 0U);

    /* Attempting to overwrite macOS's pre-existing slot is REFUSED without arming! */
    memcpy(outbound, macos_uuid, 16U);
    memcpy(outbound + 16U, win_sess_val, sizeof(win_sess_val));
    {
        size_t wlen = 16U + sizeof(win_sess_val);
        uint16_t crc = mesa_crc16_ccitt_false(outbound, wlen);
        memset(&req, 0, sizeof(req));
        req.tag = 6U;
        req.opcode = MESA_XARM_OP_SESSION_WRITE;
        req.length = (uint16_t)wlen;
        req.args[0] = 1U;
        req.args[1] = (uint8_t)(crc & 0xFFU);
        req.args[2] = (uint8_t)(crc >> 8);
        res = mesa_xarm_service(store, &req, outbound, wlen, inbound, sizeof(inbound));
        CHECK(res.reply.status == MESA_XARM_STATUS_FAILED);
    }
    /* Attempting to delete Linux's pre-existing slot is REFUSED without arming! */
    memcpy(outbound, linux_uuid, 16U);
    memset(&req, 0, sizeof(req));
    req.tag = 7U;
    req.opcode = MESA_XARM_OP_SESSION_DELETE;
    req.length = 16U;
    req.args[0] = 0U; /* kind 3 */
    res = mesa_xarm_service(store, &req, outbound, 16U, inbound, sizeof(inbound));
    CHECK(res.reply.status == MESA_XARM_STATUS_FAILED);
    CHECK(disk.arm_calls == 0U && disk.write_calls == 0U);
    CHECK(store->guard.refusals == 2U);

    /* Failed owned-list persist fails closed BEFORE arming writes */
    disk.fail_owned_append = 1;
    memcpy(outbound, win_sess_uuid, 16U);
    memcpy(outbound + 16U, win_sess_val, sizeof(win_sess_val));
    {
        size_t wlen = 16U + sizeof(win_sess_val);
        uint16_t crc = mesa_crc16_ccitt_false(outbound, wlen);
        memset(&req, 0, sizeof(req));
        req.tag = 8U;
        req.opcode = MESA_XARM_OP_SESSION_WRITE;
        req.length = (uint16_t)wlen;
        req.args[0] = 1U;
        req.args[1] = (uint8_t)(crc & 0xFFU);
        req.args[2] = (uint8_t)(crc >> 8);
        res = mesa_xarm_service(store, &req, outbound, wlen, inbound, sizeof(inbound));
        CHECK(res.reply.status == MESA_XARM_STATUS_FAILED);
    }
    CHECK(disk.arm_calls == 0U && disk.write_calls == 0U);
    disk.fail_owned_append = 0;

    /* Valid Windows new session write: adopts -> persists AXGO -> arms once -> writes COW */
    {
        size_t wlen = 16U + sizeof(win_sess_val);
        uint16_t crc = mesa_crc16_ccitt_false(outbound, wlen);
        memset(&req, 0, sizeof(req));
        req.tag = 9U;
        req.opcode = MESA_XARM_OP_SESSION_WRITE;
        req.length = (uint16_t)wlen;
        req.args[0] = 1U;
        req.args[1] = (uint8_t)(crc & 0xFFU);
        req.args[2] = (uint8_t)(crc >> 8);
        res = mesa_xarm_service(store, &req, outbound, wlen, inbound, sizeof(inbound));
        CHECK(res.reply.status == MESA_XARM_STATUS_OK);
    }
    CHECK(disk.arm_calls == 1U);
    CHECK(disk.write_calls == MESA_XART_SLOT_BLOCKS);
    CHECK(disk.owned_len == MESA_XART_GUARD_ENTRY_SIZE);

    /* Simulated reboot: re-open store and verify Windows slot is writable, macOS/Linux immutable */
    disk.writes_armed = 0;
    disk.arm_calls    = 0U;
    disk.write_calls  = 0U;
    CHECK(mesa_xart_store_open(store, &io, MESA_XART_STORE_BLOCKS, 1, 1U,
                               win_os_uuid) == MESA_BIO_OK);
    CHECK(store->guard.owned_count == 1U);

    /* Rewrite Windows' own adopted session slot -> succeeds via COW */
    memcpy(outbound, win_sess_uuid, 16U);
    memcpy(outbound + 16U, win_sess_val2, sizeof(win_sess_val2));
    {
        size_t wlen = 16U + sizeof(win_sess_val2);
        uint16_t crc = mesa_crc16_ccitt_false(outbound, wlen);
        memset(&req, 0, sizeof(req));
        req.tag = 10U;
        req.opcode = MESA_XARM_OP_SESSION_WRITE;
        req.length = (uint16_t)wlen;
        req.args[0] = 1U;
        req.args[1] = (uint8_t)(crc & 0xFFU);
        req.args[2] = (uint8_t)(crc >> 8);
        res = mesa_xarm_service(store, &req, outbound, wlen, inbound, sizeof(inbound));
        CHECK(res.reply.status == MESA_XARM_STATUS_OK);
    }
    CHECK(disk.arm_calls == 1U);
    /* Verify macOS and Linux slots are still bit-for-bit intact */
    {
        mesa_xart_key_t mk = { 4U, { 0 } };
        mesa_xart_key_t lk = { 3U, { 0 } };
        mesa_xart_key_t wk = { 4U, { 0 } };
        int found = 0;
        size_t vlen = 0U;

        memcpy(mk.uuid, macos_uuid, 16U);
        memcpy(lk.uuid, linux_uuid, 16U);
        memcpy(wk.uuid, win_sess_uuid, 16U);
        CHECK(mesa_xart_store_read(store, &mk, inbound, sizeof(inbound), &found, &vlen) == MESA_BIO_OK);
        CHECK(found == 1 && vlen == sizeof(macos_val) && memcmp(inbound, macos_val, vlen) == 0);
        CHECK(mesa_xart_store_read(store, &lk, inbound, sizeof(inbound), &found, &vlen) == MESA_BIO_OK);
        CHECK(found == 1 && vlen == sizeof(linux_val) && memcmp(inbound, linux_val, vlen) == 0);
        CHECK(mesa_xart_store_read(store, &wk, inbound, sizeof(inbound), &found, &vlen) == MESA_BIO_OK);
        CHECK(found == 1 && vlen == sizeof(win_sess_val2) && memcmp(inbound, win_sess_val2, vlen) == 0);
    }

    /* Guard level 2 also blocks shared root writes */
    disk.writes_armed = 0;
    disk.arm_calls    = 0U;
    disk.write_calls  = 0U;
    CHECK(mesa_xart_store_open(store, &io, MESA_XART_STORE_BLOCKS, 1, 2U,
                               win_os_uuid) == MESA_BIO_OK);
    {
        mesa_xart_key_t rk = { 1U, { 0 } };
        CHECK(mesa_xart_store_write(store, &rk, root1_val, sizeof(root1_val)) != MESA_BIO_OK);
        CHECK(disk.arm_calls == 0U && disk.write_calls == 0U);
    }

    /* Guard level 0 (M1 cold-boot SEP): read-only still refuses, writable allows pre-existing */
    disk.writes_armed = 0;
    disk.arm_calls    = 0U;
    disk.write_calls  = 0U;
    CHECK(mesa_xart_store_open(store, &io, MESA_XART_STORE_BLOCKS, 0, 0U,
                               win_os_uuid) == MESA_BIO_OK);
    {
        mesa_xart_key_t mk = { 4U, { 0 } };
        memcpy(mk.uuid, macos_uuid, 16U);
        CHECK(mesa_xart_store_write(store, &mk, win_sess_val, sizeof(win_sess_val)) != MESA_BIO_OK);
        CHECK(disk.arm_calls == 0U && disk.write_calls == 0U);
    }
    CHECK(mesa_xart_store_open(store, &io, MESA_XART_STORE_BLOCKS, 1, 0U,
                               win_os_uuid) == MESA_BIO_OK);
    CHECK(store->guard.level == 0U);
    {
        mesa_xart_key_t mk = { 4U, { 0 } };
        memcpy(mk.uuid, macos_uuid, 16U);
        CHECK(mesa_xart_store_write(store, &mk, win_sess_val, sizeof(win_sess_val)) == MESA_BIO_OK);
        CHECK(disk.arm_calls == 1U && disk.write_calls == MESA_XART_SLOT_BLOCKS + 1U);
    }

    free(disk.image);
    free(store);
}

static void test_sbio_sks_scrd_and_sensor(void)
{
    /* SBIO mailbox encoding & torn header poison */
    {
        mesa_j804_msg_t m = mesa_j804_encode_sbio(MESA_SBIO_OP_INIT_COMM,
                                                  MESA_GT_MARKER_FIRST, 0U);
        uint8_t hdr[MESA_GT_HEADER_LEN];
        mesa_j804_gt_packet_t pkt = { MESA_GT_VERSION, 8U, 0U, 0x5A5A5A5AU, 0U, 0x48U, 8U };

        CHECK(m.msg0 == 0x00000073FC08ULL);
        memset(hdr, MESA_SBIO_POISON_OUT, sizeof(hdr));
        CHECK(!mesa_j804_gt_header_landed(hdr, MESA_GT_MARKER_FIRST, MESA_SBIO_POISON_OUT));
        mesa_j804_gt_encode(&pkt, hdr);
        /* Flags may hold poison and still be considered landed. */
        CHECK(mesa_j804_gt_header_landed(hdr, MESA_GT_MARKER_FIRST, MESA_SBIO_POISON_OUT));
        /* Error marker checks only word 4. */
        memset(hdr, MESA_SBIO_POISON_OUT, sizeof(hdr));
        mesa_le32_write(hdr + 16U, 0x16U);
        CHECK(mesa_j804_gt_header_landed(hdr, MESA_GT_MARKER_ERROR, MESA_SBIO_POISON_OUT));
    }

    /* SBIO image init with/without ACM handle */
    {
        uint8_t buf[MESA_SBIO_IMAGE_INIT_ACM_LEN];
        uint8_t handle[16];
        size_t len;

        memset(handle, 0xA5, sizeof(handle));
        len = mesa_j804_sbio_build_image_init(buf, sizeof(buf), 0, 1, 1, 7U, 1000,
                                              1000000ULL, handle);
        CHECK(len == MESA_SBIO_IMAGE_INIT_ACM_LEN);
        CHECK(mesa_le32_read(buf + 0x00U) == MESA_SBIO_MATCH_MODE_ACM);
        CHECK(buf[0x07U] == 1U && buf[0x09U] == 1U && buf[0x12U] == 1U);
        CHECK(mesa_le64_read(buf + 0x40U) == 24000ULL);
        CHECK(mesa_le32_read(buf + 0x67U) == 1000U);
        CHECK(mesa_le32_read(buf + 0x93U) == 16U);
        CHECK(memcmp(buf + 0x97U, handle, 16U) == 0);

        len = mesa_j804_sbio_build_image_init(buf, sizeof(buf), 1, 1, 0, 1U, 1000,
                                              0ULL, NULL);
        CHECK(len == MESA_SBIO_IMAGE_INIT_BASE_LEN);
        CHECK(buf[0x13U] == 1U && buf[0x08U] == 0U);
    }

    /* SBIO assessment, match, enrol, identities */
    {
        uint8_t assess_raw[MESA_SBIO_ASSESS_MIN_LEN];
        mesa_j804_assess_info_t ai;

        memset(assess_raw, 0, sizeof(assess_raw));
        assess_raw[0x06U] = 1U;
        mesa_le32_write(assess_raw + 14U, 205U);
        CHECK(mesa_j804_sbio_parse_assessment(assess_raw, sizeof(assess_raw), &ai) == MESA_BIO_OK);
        CHECK(ai.usable_for_match == 1 && ai.usable_for_enrol == 0);
        CHECK(ai.wbdi_reject_detail == MESA_BIO_REJECT_TOO_FAST);

        uint8_t id_reply[3U * MESA_SBIO_IDENTITY_REC_LEN];
        mesa_j804_identity_v1_t ids[5];
        size_t cnt = 0U;
        memset(id_reply, 0, sizeof(id_reply));
        mesa_le32_write(id_reply + 0U, 1000U);
        memset(id_reply + 4U, 0x11, 16U);
        mesa_le32_write(id_reply + 20U, 1U);
        mesa_le32_write(id_reply + 40U, 501U);
        memset(id_reply + 44U, 0x22, 16U);
        mesa_le32_write(id_reply + 60U, 1U);
        mesa_le32_write(id_reply + 80U, 1000U);
        memset(id_reply + 84U, 0x33, 16U);
        mesa_le32_write(id_reply + 100U, 2U); /* non-builtin ignored */
        CHECK(mesa_j804_sbio_parse_identities(id_reply, sizeof(id_reply), 1000,
                                              ids, 5U, &cnt) == MESA_BIO_OK);
        CHECK(cnt == 1U && ids[0].uuid[0] == 0x11U);
    }

    /* SKS IPC image & SCRD wire checks */
    {
        uint8_t body[32];
        size_t bpos = 0U;
        uint8_t img[160];
        size_t ilen = 0U;
        const uint8_t *parsed_body = NULL;
        size_t parsed_len = 0U;
        const uint8_t *blob = NULL;
        size_t blen = 0U, next = 0U;

        CHECK(mesa_j804_sks_body_put_u32(body, sizeof(body), &bpos, 1U) == MESA_BIO_OK);
        CHECK(mesa_j804_sks_body_put_blob(body, sizeof(body), &bpos,
                                          (const uint8_t *)"hi!", 3U) == MESA_BIO_OK);
        CHECK(mesa_j804_sks_build_request(1U, 123456ULL, body, bpos,
                                          img, sizeof(img), &ilen) == MESA_BIO_OK);
        CHECK(ilen == MESA_SKS_HEADER_WIRE + bpos);
        CHECK(mesa_j804_sks_parse_response(img, ilen, &parsed_body, &parsed_len) == MESA_BIO_OK);
        CHECK(parsed_len == bpos);
        CHECK(mesa_j804_sks_read_blob(parsed_body, parsed_len, 4U,
                                      &blob, &blen, &next) == MESA_BIO_OK);
        CHECK(blen == 3U && memcmp(blob, "hi!", 3U) == 0 && next == 12U);
    }

    {
        uint8_t cmd[MESA_SCRD_MAX_CMD_LEN];
        uint8_t handle[MESA_SCRD_ACM_HANDLE_LEN];
        uint8_t ans[20];
        mesa_j804_scrd_policy_answer_t pa;

        memset(handle, 0x5A, sizeof(handle));
        CHECK(mesa_j804_scrd_build_verify_unlock(cmd, handle, 1000, 1) == 0x55U);
        CHECK(memcmp(cmd, "DRCS", 4U) == 0 && cmd[4] == 3U && cmd[64] == 1U);
        CHECK(mesa_j804_scrd_build_verify_enrollment(cmd, handle) == 0x33U);

        memset(ans, 0, sizeof(ans));
        mesa_le32_write(ans + 4U, MESA_SCRD_REQ_BIOMETRY_MATCHED);
        mesa_le32_write(ans + 8U, 1U);
        CHECK(mesa_j804_scrd_parse_policy_answer(ans, sizeof(ans), &pa) == MESA_BIO_OK);
        CHECK(pa.satisfied == 0 && pa.has_requirement == 1 && pa.req_type == 3U);
    }

    /* Mesa V3 SPI sensor status, encrypted frame, catacomb, SPI timing, SMBIOS */
    {
        uint8_t rx[MESA_SENSOR_STATUS_XFER_LEN];
        mesa_j804_sensor_status_t st;
        uint16_t ident = 0U;
        uint8_t enc[MESA_SENSOR_ENC_MAX_TRANSFER];
        uint8_t payload[16];
        uint8_t cat_file[64];
        size_t cat_len = 0U;
        const uint8_t *cat_out = NULL;
        size_t cat_out_len = 0U;

        memset(rx, 0, sizeof(rx));
        rx[MESA_SENSOR_STATUS_OFFSET + 7U] = MESA_SENSOR_STATE_IDLE;
        rx[MESA_SENSOR_STATUS_OFFSET + 8U] = MESA_SENSOR_PATCH_ACCEPTED;
        rx[MESA_SENSOR_STATUS_OFFSET + 11U] = 0x0EU;
        mesa_le16_write(rx + MESA_SENSOR_STATUS_OFFSET + 12U, MESA_J804_SENSOR_ID_V3);
        mesa_j804_sensor_parse_status(rx, &st);
        CHECK(!mesa_j804_sensor_status_is_silent(&st));
        CHECK(mesa_j804_sensor_status_finger_present(&st));
        CHECK(mesa_j804_sensor_status_patch_ack(&st) == 0x29U);
        CHECK(mesa_j804_sensor_status_get_ident(&st, &ident) && ident == 0x3356U);

        memset(payload, 0x42, sizeof(payload));
        CHECK(mesa_j804_sensor_build_encrypted(payload, sizeof(payload),
                                               MESA_SENSOR_GEOM_TRANSP_DEC,
                                               MESA_SENSOR_GEOM_TRANSP_XFER,
                                               enc, sizeof(enc)) == MESA_BIO_OK);
        CHECK(enc[0] == 0x80U && enc[1] == 0x55U);
        CHECK(mesa_le16_read(enc + 3U) == MESA_SENSOR_GEOM_TRANSP_DEC);
        CHECK(mesa_j804_sensor_verify_frame_crc(enc, MESA_SENSOR_GEOM_TRANSP_DEC));
        enc[10] ^= 1U;
        CHECK(!mesa_j804_sensor_verify_frame_crc(enc, MESA_SENSOR_GEOM_TRANSP_DEC));

        CHECK(mesa_j804_catacomb_wrap(payload, sizeof(payload),
                                      cat_file, sizeof(cat_file), &cat_len) == MESA_BIO_OK);
        CHECK(mesa_j804_catacomb_unwrap(cat_file, cat_len, &cat_out, &cat_out_len) == MESA_BIO_OK);
        CHECK(cat_out_len == sizeof(payload) && memcmp(cat_out, payload, sizeof(payload)) == 0);
        cat_file[cat_len - 1U] ^= 0xFFU;
        CHECK(mesa_j804_catacomb_unwrap(cat_file, cat_len, &cat_out, &cat_out_len) != MESA_BIO_OK);

        CHECK(mesa_j804_spi_calc_clkdiv(24000000U, 8000000U) == 3U);
        CHECK(mesa_j804_spi_calc_cs_cycles(24000000U, 20U) == 1U);
    }

    /* SMBIOS Type 1 Serial extraction */
    {
        uint8_t smbios[64];
        uint8_t serial[12];
        size_t pos = 0U;

        memset(smbios, 0, sizeof(smbios));
        /* RawSMBIOSData header: 8 bytes */
        pos = 8U;
        /* Type 1 structure: header + 8 bytes min (serial idx at +7 = string #2) */
        smbios[pos + 0U] = 1U;  /* Type 1 */
        smbios[pos + 1U] = 12U; /* Length */
        smbios[pos + 7U] = 2U;  /* SerialNumber string index = 2 */
        pos += 12U;
        memcpy(smbios + pos, "Apple", 6U);
        pos += 6U;
        memcpy(smbios + pos, "C02TEST123", 11U);
        pos += 11U;
        smbios[pos++] = 0U; /* double NUL terminator */
        mesa_le32_write(smbios + 4U, (uint32_t)(pos - 8U));

        CHECK(mesa_j804_parse_smbios_serial(smbios, pos, serial) == MESA_BIO_OK);
        CHECK(memcmp(serial, "C02TEST123\0\0", 12U) == 0);
    }
}

static void test_xart_window_bounds(void)
{
    mesa_j804_xart_window_t w;

    memset(&w, 0, sizeof(w));
    w.magic         = MESA_J804_XART_WINDOW_MAGIC;
    w.version       = MESA_J804_XART_WINDOW_VERSION;
    w.block_size    = 4096U;
    w.blocks        = MESA_J804_EXPECTED_XART_BLOCKS; /* 1536 */
    w.part_first_lba = 6ULL;
    w.first_lba     = 6ULL;
    w.part_last_lba = 6ULL + (uint64_t)(MESA_J804_EXPECTED_XART_BLOCKS - 1U); /* 1541 (exact end) */
    w.disk_blocks   = w.part_last_lba + 1ULL;
    memset(w.disk_guid, 0x11, sizeof(w.disk_guid));
    memset(w.part_guid, 0x22, sizeof(w.part_guid));

    /* Exact fit at end of partition is accepted */
    CHECK(mesa_j804_validate_xart_window(&w, MESA_J804_EXPECTED_XART_BLOCKS) == MESA_BIO_OK);

    /* One block short of exact end is rejected */
    w.part_last_lba = 6ULL + (uint64_t)(MESA_J804_EXPECTED_XART_BLOCKS - 2U);
    CHECK(mesa_j804_validate_xart_window(&w, MESA_J804_EXPECTED_XART_BLOCKS) != MESA_BIO_OK);

    /* Undersized partition (part_last_lba < 1535) must not wrap unsigned subtraction */
    w.part_first_lba = 6ULL;
    w.first_lba      = 6ULL;
    w.part_last_lba  = 100ULL;
    w.disk_blocks    = 1000ULL;
    CHECK(mesa_j804_validate_xart_window(&w, MESA_J804_EXPECTED_XART_BLOCKS) != MESA_BIO_OK);

    /* LBA < 2 (protective MBR / GPT header) is rejected */
    w.part_first_lba = 1ULL;
    w.first_lba      = 1ULL;
    w.part_last_lba  = 2000ULL;
    w.disk_blocks    = 3000ULL;
    CHECK(mesa_j804_validate_xart_window(&w, MESA_J804_EXPECTED_XART_BLOCKS) != MESA_BIO_OK);
    w.part_first_lba = 0ULL;
    w.first_lba      = 0ULL;
    CHECK(mesa_j804_validate_xart_window(&w, MESA_J804_EXPECTED_XART_BLOCKS) != MESA_BIO_OK);

    /* first_lba past part_last_lba and part_last_lba >= disk_blocks are rejected */
    w.part_first_lba = 6ULL;
    w.part_last_lba  = 2000ULL;
    w.first_lba      = 2001ULL;
    w.disk_blocks    = 3000ULL;
    CHECK(mesa_j804_validate_xart_window(&w, MESA_J804_EXPECTED_XART_BLOCKS) != MESA_BIO_OK);

    w.first_lba      = 6ULL;
    w.disk_blocks    = w.part_last_lba;
    CHECK(mesa_j804_validate_xart_window(&w, MESA_J804_EXPECTED_XART_BLOCKS) != MESA_BIO_OK);
}

static void test_universal_m1_m6_flags_and_board_tag(void)
{
    uint8_t shmem_13[MESA_J804_ARENA_SHMEM_SIZE_SEPOS13];
    uint8_t lpol[128];
    uint8_t ibot[256];
    uint8_t big_lpol[0x14000U];
    uint8_t big_ibot[0x14000U];
    mesa_j804_msg_t msg;
    mesa_j804_msg_fields_t f;
    char board[5];
    char fname[64];

    /* 1. FLAG_SPI_MODE2 matrix: V3=Mode2, R3=Mode1, R3+SPI_MODE2=Mode2 */
    CHECK(mesa_j804_handoff_spi_mode2(0U) == 1);
    CHECK(mesa_j804_handoff_spi_mode2(MESA_J804_FLAG_SPI_MODE2) == 1);
    CHECK(mesa_j804_handoff_spi_mode2(MESA_J804_FLAG_SENSOR_R3) == 0);
    CHECK(mesa_j804_handoff_spi_mode2(MESA_J804_FLAG_SENSOR_R3 | MESA_J804_FLAG_SPI_MODE2) == 1);
    CHECK(mesa_j804_handoff_spi_mode2(MESA_J804_FLAG_SENSOR_R3 | MESA_J804_FLAG_COLD_BOOT |
                                      MESA_J804_FLAG_SEPOS13) == 0); /* T8103 J313 */
    CHECK(mesa_j804_handoff_spi_mode2(MESA_J804_FLAG_SENSOR_R3 | MESA_J804_FLAG_SPI_MODE2 |
                                      MESA_J804_FLAG_COLD_BOOT | MESA_J804_FLAG_SEPOS13) == 1); /* T6000/J293 */

    /* 2. FLAG_COLD_BOOT & FLAG_SEPOS13 shmem geometry & xart_guard defaults */
    {
        uint32_t m1_flags = MESA_J804_FLAG_SENSOR_R3 | MESA_J804_FLAG_COLD_BOOT |
                            MESA_J804_FLAG_SEPOS13;
        uint32_t t6020_sepos13_flags = MESA_J804_FLAG_SENSOR_R3 | MESA_J804_FLAG_SPI_MODE2 |
                                       MESA_J804_FLAG_SEPOS13;
        uint32_t v5_flags = MESA_J804_FLAG_SENSOR_R3;

        CHECK(mesa_j804_handoff_shmem_cnip(m1_flags) == 1);
        CHECK(mesa_j804_handoff_shmem_size(m1_flags) == 0x30000U);
        CHECK(mesa_j804_handoff_default_xart_guard(m1_flags) == 0U);

        /* Pre-26.3 M2 Pro/Max warm-attach Sepos13 keeps CINP / 0x40000 / guard 1 (Linux profile.rs) */
        CHECK(mesa_j804_handoff_shmem_cnip(t6020_sepos13_flags) == 0);
        CHECK(mesa_j804_handoff_shmem_size(t6020_sepos13_flags) == 0x40000U);
        CHECK(mesa_j804_handoff_default_xart_guard(t6020_sepos13_flags) == 1U);

        CHECK(mesa_j804_handoff_shmem_cnip(v5_flags) == 0);
        CHECK(mesa_j804_handoff_shmem_size(v5_flags) == 0x40000U);
        CHECK(mesa_j804_handoff_default_xart_guard(v5_flags) == 1U);
    }

    /* 3. Sepos13 CNIP shmem builder & 0x30000 capacity bound */
    memset(lpol, 0xC1, sizeof(lpol));
    memset(ibot, 0xD2, sizeof(ibot));
    CHECK(mesa_j804_build_shmem_ex(shmem_13, sizeof(shmem_13), lpol, sizeof(lpol),
                                   ibot, sizeof(ibot), 1) == MESA_BIO_OK);
    CHECK(memcmp(shmem_13 + 0U, "CNIP", 4U) == 0);
    CHECK(mesa_le32_read(shmem_13 + 4U) == 0x8000U);
    CHECK(mesa_le64_read(shmem_13 + 8U) == 0x4000ULL);
    CHECK(memcmp(shmem_13 + 16U, "OPLA", 4U) == 0);
    CHECK(mesa_le32_read(shmem_13 + 20U) == 0x4000U);
    CHECK(mesa_le64_read(shmem_13 + 24U) == 0xC000ULL);
    CHECK(memcmp(shmem_13 + 32U, "IPIS", 4U) == 0);
    CHECK(mesa_le32_read(shmem_13 + 36U) == 0x4000U);
    CHECK(mesa_le64_read(shmem_13 + 40U) == 0x10000ULL);
    CHECK(memcmp(shmem_13 + 48U, "llun", 4U) == 0);
    CHECK(mesa_le32_read(shmem_13 + 0x4000U) == 1U);
    CHECK(shmem_13[0x4004U] == 0U);
    CHECK(mesa_le32_read(shmem_13 + 0xC000U) == sizeof(lpol));
    CHECK(memcmp(shmem_13 + 0xC004U, lpol, sizeof(lpol)) == 0);
    CHECK(mesa_le32_read(shmem_13 + 0x10000U) == sizeof(ibot));
    CHECK(memcmp(shmem_13 + 0x10004U, ibot, sizeof(ibot)) == 0);

    /* Reject manifests that overflow 0x30000 (0xC000 + 0x18000 + 0x18000 = 0x3C000 > 0x30000) */
    memset(big_lpol, 0x55, sizeof(big_lpol));
    memset(big_ibot, 0x66, sizeof(big_ibot));
    CHECK(mesa_j804_build_shmem_ex(shmem_13, sizeof(shmem_13),
                                   big_lpol, sizeof(big_lpol),
                                   big_ibot, sizeof(big_ibot), 1) == MESA_BIO_ENOSPC);

    /* 4. Cold-boot SEP mailbox messages (Linux proto.rs / sep.rs) */
    msg = mesa_j804_encode_boot_tz0();
    CHECK(msg.msg0 == 0x00000000000500FFULL && msg.msg1 == 0ULL);

    CHECK(mesa_j804_encode_boot_img4(MESA_J804_SEPFW_DVA, &msg) == MESA_BIO_OK);
    CHECK(msg.msg0 == 0x00001000000600FFULL && msg.msg1 == 0ULL);
    CHECK(mesa_j804_encode_boot_img4(0ULL, &msg) != MESA_BIO_OK);
    CHECK(mesa_j804_encode_boot_img4(MESA_J804_SEPFW_DVA + 1ULL, &msg) != MESA_BIO_OK);

    CHECK(mesa_j804_encode_boot_set_shmem(0x10000004000ULL, &msg) == MESA_BIO_OK);
    f = mesa_j804_msg_decode(msg);
    CHECK(f.ep == MESA_SEP_EP_SHMEM && f.ty == MESA_SEP_SHMEM_MSG_SET &&
          f.data_lo == 0x10000004U && msg.msg1 == 0ULL);
    CHECK(mesa_j804_encode_boot_set_shmem(0ULL, &msg) != MESA_BIO_OK);
    CHECK(mesa_j804_encode_boot_set_shmem(0x10000004800ULL, &msg) != MESA_BIO_OK);

    /* 5. SKS IPC header V2 (negotiated via GET_CAPABILITIES on Sepos13) */
    {
        uint8_t body[16];
        size_t bpos = 0U;
        uint8_t img_v1[128], img_v2[128];
        size_t len_v1 = 0U, len_v2 = 0U;
        const uint8_t *parsed = NULL;
        size_t parsed_len = 0U;

        CHECK(mesa_j804_sks_body_put_u32(body, sizeof(body), &bpos, 0U) == MESA_BIO_OK);
        CHECK(mesa_j804_sks_body_put_u64(body, sizeof(body), &bpos, 1ULL) == MESA_BIO_OK);
        CHECK(mesa_j804_sks_body_put_blob(body, sizeof(body), &bpos, NULL, 0U) == MESA_BIO_OK);
        CHECK(mesa_j804_sks_build_request(1U, 42ULL, body, bpos, img_v1, sizeof(img_v1), &len_v1) == MESA_BIO_OK);
        CHECK(mesa_j804_sks_build_request(2U, 42ULL, body, bpos, img_v2, sizeof(img_v2), &len_v2) == MESA_BIO_OK);
        CHECK(len_v1 == len_v2 && len_v2 == MESA_SKS_HEADER_WIRE + bpos);
        CHECK(mesa_le32_read(img_v2 + 4U + 0x10U) == 2U);
        CHECK(memcmp(img_v1 + 4U, img_v2 + 4U, 16U) != 0);
        CHECK(mesa_j804_sks_parse_response(img_v2, len_v2, &parsed, &parsed_len) == MESA_BIO_OK);
        CHECK(parsed_len == bpos && memcmp(parsed, body, bpos) == 0);
    }

    /* 6. xART guard level 0 (M1 cold-boot SEP) allows pre-existing session rewrites when writable */
    {
        mesa_xart_key_t k = { 4U, { 0xAA } };
        CHECK(mesa_xart_guard_decide(0U, &k, 1, 0) == MESA_XART_VERDICT_ALLOW);
        CHECK(mesa_xart_guard_decide(1U, &k, 1, 0) == MESA_XART_VERDICT_REFUSE);
    }

    /* 7. board_tag "j516" (0x3631356A) -> mesacal-j516.bin (+ fallback for 0 / bad tags) */
    mesa_j804_format_board_tag(0x3631356AU, board);
    CHECK(strcmp(board, "j516") == 0);
    CHECK(mesa_j804_format_fw_filename(0x3631356AU, "mesacal", fname, sizeof(fname)) == MESA_BIO_OK);
    CHECK(strcmp(fname, "mesacal-j516.bin") == 0);
    CHECK(mesa_j804_format_fw_filename(0x3631356AU, "msrk", fname, sizeof(fname)) == MESA_BIO_OK);
    CHECK(strcmp(fname, "msrk-j516.bin") == 0);

    CHECK(mesa_j804_format_fw_filename(0U, "mesacal", fname, sizeof(fname)) == MESA_BIO_OK);
    CHECK(strcmp(fname, "mesacal-j804.bin") == 0);
    CHECK(mesa_j804_format_fw_filename(0x2F2E2E2FU, "mesacal", fname, sizeof(fname)) == MESA_BIO_OK);
    CHECK(strcmp(fname, "mesacal-j804.bin") == 0);
    CHECK(mesa_j804_format_fw_filename(0x3631354AU, "mesacal", fname, sizeof(fname)) == MESA_BIO_OK);
    CHECK(strcmp(fname, "mesacal-j804.bin") == 0);

    /* 8. ACPI _DSD "ntasp,board" parsing & 5-char board filename priority (e.g. j516c -> mesacal-j516c.bin) */
    {
        static const uint8_t kDsdUuid[16] = {
            0x14U, 0xD8U, 0xFFU, 0xDAU, 0xBAU, 0x6EU, 0x8CU, 0x4DU,
            0x8AU, 0x91U, 0xBCU, 0x9BU, 0xBFU, 0x4AU, 0xA3U, 0x01U
        };
        uint8_t dsd_buf[512];
        size_t pos = 0U;
        char dsd_board[MESA_J804_BOARD_NAME_MAX + 1U];

        /* Helper lambda via local block: append ACPI_METHOD_ARGUMENT */
        #define APPEND_ARG(buf_, pos_, type_, data_, len_) do {                  \
            size_t dl_ = (size_t)(len_);                                         \
            size_t pl_ = (dl_ < 4U) ? 4U : dl_;                                  \
            mesa_le16_write((buf_) + (pos_), (uint16_t)(type_));                 \
            mesa_le16_write((buf_) + (pos_) + 2U, (uint16_t)dl_);                \
            memset((buf_) + (pos_) + 4U, 0, pl_);                                \
            if (dl_ > 0U) memcpy((buf_) + (pos_) + 4U, (data_), dl_);            \
            (pos_) += 4U + pl_;                                                  \
        } while (0)

        /* Build valid _DSD: { UUID, Package { { "ntasp,soc", "t6031" }, { "ntasp,board", "J516c" } } } */
        {
            uint8_t pair1[64], pair2[64], inner[160];
            size_t p1 = 0U, p2 = 0U, in = 0U;

            APPEND_ARG(pair1, p1, 1U, "ntasp,soc", 10U);
            APPEND_ARG(pair1, p1, 1U, "t6031", 6U);
            APPEND_ARG(pair2, p2, 1U, "ntasp,board", 12U);
            APPEND_ARG(pair2, p2, 1U, "J516c", 6U);
            APPEND_ARG(inner, in, 3U, pair1, p1);
            APPEND_ARG(inner, in, 3U, pair2, p2);
            pos = 0U;
            APPEND_ARG(dsd_buf, pos, 2U, kDsdUuid, 16U);
            APPEND_ARG(dsd_buf, pos, 3U, inner, in);

            CHECK(mesa_j804_parse_dsd_board(dsd_buf, pos, 2U, dsd_board, sizeof(dsd_board)) == MESA_BIO_OK);
            CHECK(strcmp(dsd_board, "j516c") == 0);

            /* Full 5-char board name takes priority over 4-char board_tag "j516" */
            CHECK(mesa_j804_format_fw_filename_for_board(dsd_board, 0x3631356AU, "mesacal",
                                                         fname, sizeof(fname)) == MESA_BIO_OK);
            CHECK(strcmp(fname, "mesacal-j516c.bin") == 0);
            CHECK(mesa_j804_format_fw_filename_for_board(dsd_board, 0x3631356AU, "msrk",
                                                         fname, sizeof(fname)) == MESA_BIO_OK);
            CHECK(strcmp(fname, "msrk-j516c.bin") == 0);

            /* Empty/NULL _DSD override falls back to 4-char board_tag */
            CHECK(mesa_j804_format_fw_filename_for_board(NULL, 0x3631356AU, "mesacal",
                                                         fname, sizeof(fname)) == MESA_BIO_OK);
            CHECK(strcmp(fname, "mesacal-j516.bin") == 0);
            CHECK(mesa_j804_format_fw_filename_for_board("", 0x3631356AU, "mesacal",
                                                         fname, sizeof(fname)) == MESA_BIO_OK);
            CHECK(strcmp(fname, "mesacal-j516.bin") == 0);

            /* Truncated buffer fails closed */
            CHECK(mesa_j804_parse_dsd_board(dsd_buf, pos - 1U, 2U, dsd_board, sizeof(dsd_board)) == MESA_BIO_EINVAL);
        }

        /* Path traversal in _DSD "ntasp,board" is rejected */
        {
            uint8_t pair[64], inner[96];
            size_t p1 = 0U, in = 0U;

            APPEND_ARG(pair, p1, 1U, "ntasp,board", 12U);
            APPEND_ARG(pair, p1, 1U, "../j516c", 9U);
            APPEND_ARG(inner, in, 3U, pair, p1);
            pos = 0U;
            APPEND_ARG(dsd_buf, pos, 2U, kDsdUuid, 16U);
            APPEND_ARG(dsd_buf, pos, 3U, inner, in);
            CHECK(mesa_j804_parse_dsd_board(dsd_buf, pos, 2U, dsd_board, sizeof(dsd_board)) == MESA_BIO_EINVAL);
            CHECK(mesa_j804_format_fw_filename_for_board("../j516c", 0x3631356AU, "mesacal",
                                                         fname, sizeof(fname)) == MESA_BIO_EINVAL);
        }

        /* Missing "ntasp,board" returns ENOENT (so caller falls back to board_tag) */
        {
            uint8_t pair[64], inner[96];
            size_t p1 = 0U, in = 0U;

            APPEND_ARG(pair, p1, 1U, "ntasp,soc", 10U);
            APPEND_ARG(pair, p1, 1U, "t6031", 6U);
            APPEND_ARG(inner, in, 3U, pair, p1);
            pos = 0U;
            APPEND_ARG(dsd_buf, pos, 2U, kDsdUuid, 16U);
            APPEND_ARG(dsd_buf, pos, 3U, inner, in);
            CHECK(mesa_j804_parse_dsd_board(dsd_buf, pos, 2U, dsd_board, sizeof(dsd_board)) == MESA_BIO_ENOENT);
        }

        #undef APPEND_ARG
    }
}

int main(void)
{
    test_handoff_and_shmem();
    test_xart_window_bounds();
    test_universal_m1_m6_flags_and_board_tag();
    test_checksums_and_sha256();
    test_xart_stage1_readonly_and_stage2_guard();
    test_sbio_sks_scrd_and_sensor();

    if (g_failures != 0) {
        fprintf(stderr, "apple-mesa-bio-j804: %d test(s) FAILED\n", g_failures);
        return 1;
    }
    printf("apple-mesa-bio-j804: all J804 protocol, xART, and guard tests passed\n");
    return 0;
}
