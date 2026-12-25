/* SPDX-License-Identifier: MIT */
#include "../AppleMcaSgv2Core.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static void hex_encode(const uint8_t in[32], char out[65])
{
    static const char hex[] = "0123456789abcdef";
    for (size_t i = 0; i < 32u; i++) {
        out[i * 2u] = hex[(in[i] >> 4) & 0xFu];
        out[i * 2u + 1u] = hex[in[i] & 0xFu];
    }
    out[64] = '\0';
}

static void test_exclusive_owner_and_close_revokes(void)
{
    struct ntasi_sgv2_interlock st;
    const uintptr_t owner_a = 0x1001u;
    const uintptr_t owner_b = 0x2002u;
    const uint32_t crc = 0xCAFEBABEu;
    uint64_t now = 1000000ull;

    ntasi_sgv2_init(&st);
    ntasi_sgv2_set_provisioned(&st, crc, true);
    ntasi_sgv2_set_audible_opt_in(&st, true);

    /* Unowned renew/crossover/release must fail. */
    assert(ntasi_sgv2_renew(&st, owner_a, now, 30u, true, crc, -2000) ==
           NTASI_SGV2_ERR_NOT_OWNER);
    assert(ntasi_sgv2_set_crossover(&st, owner_a, true) == NTASI_SGV2_ERR_NOT_OWNER);
    assert(ntasi_sgv2_release(&st, owner_a) == NTASI_SGV2_ERR_NOT_OWNER);
    assert(!ntasi_sgv2_audible_permitted(&st, now));

    /* Exclusive acquire and second-owner refusal. */
    assert(ntasi_sgv2_acquire(&st, owner_a) == NTASI_SGV2_OK);
    assert(ntasi_sgv2_acquire(&st, owner_a) == NTASI_SGV2_OK);
    assert(ntasi_sgv2_acquire(&st, owner_b) == NTASI_SGV2_ERR_BUSY);

    /* Crossover can be declared before grant, refused while granted. */
    assert(ntasi_sgv2_set_crossover(&st, owner_a, true) == NTASI_SGV2_OK);
    assert(st.crossover_declared);

    assert(ntasi_sgv2_renew(&st, owner_a, now, 30u, true, crc, -2000) == NTASI_SGV2_OK);
    assert(ntasi_sgv2_render_lease_valid(&st, now));
    assert(ntasi_sgv2_audible_permitted(&st, now));
    assert(ntasi_sgv2_set_crossover(&st, owner_a, false) == NTASI_SGV2_ERR_BUSY);

    /* Non-owner close does nothing; owner close revokes immediately. */
    assert(!ntasi_sgv2_on_owner_close(&st, owner_b));
    assert(ntasi_sgv2_audible_permitted(&st, now));
    assert(ntasi_sgv2_on_owner_close(&st, owner_a));
    assert(!st.lease_active);
    assert(!st.lease_audible);
    assert(!st.crossover_declared);
    assert(st.owner_token == 0u);
    assert(!ntasi_sgv2_audible_permitted(&st, now));

    /* Now owner_b can acquire cleanly. */
    assert(ntasi_sgv2_acquire(&st, owner_b) == NTASI_SGV2_OK);
}

static void test_ttl_bounds_lapse_and_resume(void)
{
    struct ntasi_sgv2_interlock st;
    const uintptr_t owner = 0x3003u;
    const uint32_t crc = 0x12345678u;
    uint64_t now = 5000000ull;

    ntasi_sgv2_init(&st);
    ntasi_sgv2_set_provisioned(&st, crc, true);
    ntasi_sgv2_set_audible_opt_in(&st, true);
    assert(ntasi_sgv2_acquire(&st, owner) == NTASI_SGV2_OK);

    /* Out-of-bounds TTLs and bad ceilings rejected. */
    assert(ntasi_sgv2_renew(&st, owner, now, 0u, false, crc, -2000) ==
           NTASI_SGV2_ERR_ARGUMENT);
    assert(ntasi_sgv2_renew(&st, owner, now, 9u, false, crc, -2000) ==
           NTASI_SGV2_ERR_ARGUMENT);
    assert(ntasi_sgv2_renew(&st, owner, now, 501u, false, crc, -2000) ==
           NTASI_SGV2_ERR_ARGUMENT);
    assert(ntasi_sgv2_renew(&st, owner, now, 30u, false, crc, 1) ==
           NTASI_SGV2_ERR_ARGUMENT);
    assert(ntasi_sgv2_renew(&st, owner, UINT64_MAX - 10u, 30u, false, crc, -2000) ==
           NTASI_SGV2_ERR_ARGUMENT);

    /* Wrong CRC rejected. */
    assert(ntasi_sgv2_renew(&st, owner, now, 30u, true, 0u, -2000) ==
           NTASI_SGV2_ERR_NOT_PROVISIONED);
    assert(ntasi_sgv2_renew(&st, owner, now, 30u, true, 0xDEADBEEFu, -2000) ==
           NTASI_SGV2_ERR_NOT_PROVISIONED);

    /* Valid 30 ms lease; expires at +30 ms. */
    assert(ntasi_sgv2_renew(&st, owner, now, 30u, true, crc, -2000) == NTASI_SGV2_OK);
    assert(!ntasi_sgv2_tick(&st, now + 29u * NTASI_SGV2_TICKS_PER_MS));
    assert(ntasi_sgv2_remaining_ms(&st, now + 20u * NTASI_SGV2_TICKS_PER_MS) == 10u);
    assert(ntasi_sgv2_tick(&st, now + 30u * NTASI_SGV2_TICKS_PER_MS));
    assert(!st.lease_active);
    assert(st.lease_lapsed);
    assert(st.lapse_count == 1u);

    /* First renew after lapse MUST fail with LAPSED and grant nothing. */
    assert(ntasi_sgv2_renew(&st, owner, now + 31u * NTASI_SGV2_TICKS_PER_MS, 30u, true,
                            crc, -2000) == NTASI_SGV2_ERR_LAPSED);
    assert(!st.lease_active);
    /* Second renew succeeds. */
    assert(ntasi_sgv2_renew(&st, owner, now + 41u * NTASI_SGV2_TICKS_PER_MS, 30u, true,
                            crc, -2000) == NTASI_SGV2_OK);
    assert(st.lease_active);

    /* Resume from D3/sleep behaves identically to a lapse. */
    ntasi_sgv2_on_resume(&st);
    assert(!st.lease_active);
    assert(ntasi_sgv2_renew(&st, owner, now + 50u * NTASI_SGV2_TICKS_PER_MS, 30u, true,
                            crc, -2000) == NTASI_SGV2_ERR_LAPSED);
    assert(!st.lease_active);
    assert(ntasi_sgv2_renew(&st, owner, now + 60u * NTASI_SGV2_TICKS_PER_MS, 30u, true,
                            crc, -2000) == NTASI_SGV2_OK);
}

static void test_audible_gates_and_hard_fault(void)
{
    struct ntasi_sgv2_interlock st;
    const uintptr_t owner = 0x4004u;
    const uint32_t crc = 0xABCDEF01u;
    uint64_t now = 100000ull;

    ntasi_sgv2_init(&st);
    ntasi_sgv2_set_provisioned(&st, crc, true);
    assert(ntasi_sgv2_acquire(&st, owner) == NTASI_SGV2_OK);

    /* Muted opt-in (SpeakerAudible = 0) holds hardware silent even if want_audible=true. */
    ntasi_sgv2_set_audible_opt_in(&st, false);
    assert(ntasi_sgv2_renew(&st, owner, now, 50u, true, crc, -2000) == NTASI_SGV2_OK);
    assert(ntasi_sgv2_render_lease_valid(&st, now));
    assert(!ntasi_sgv2_audible_permitted(&st, now));

    /* Opt-in enabled, but supervisor in --muted mode (want_audible=false) stays silent. */
    ntasi_sgv2_set_audible_opt_in(&st, true);
    assert(ntasi_sgv2_renew(&st, owner, now, 50u, false, crc, -2000) == NTASI_SGV2_OK);
    assert(ntasi_sgv2_render_lease_valid(&st, now));
    assert(!ntasi_sgv2_audible_permitted(&st, now));

    /* Both true -> audible permitted. */
    assert(ntasi_sgv2_renew(&st, owner, now, 50u, true, crc, -2000) == NTASI_SGV2_OK);
    assert(ntasi_sgv2_audible_permitted(&st, now));

    /* Hard fault latches permanently. */
    ntasi_sgv2_on_hard_fault(&st);
    assert(!ntasi_sgv2_render_lease_valid(&st, now));
    assert(!ntasi_sgv2_audible_permitted(&st, now));
    assert(ntasi_sgv2_renew(&st, owner, now, 50u, true, crc, -2000) ==
           NTASI_SGV2_ERR_FAULT);
}

static void test_unit_id_and_board_canonicalization(void)
{
    uint8_t digest[32];
    char hex[65];
    uint8_t padded[32];
    char board[NTASI_SGV2_BOARD_MAX];

    /* Canonical cross-repo test vector shared with aurora-speaker-tuning::machine. */
    static const uint8_t vec[] = "SYNTHETIC0A";
    assert(ntasi_sgv2_compute_unit_id(vec, sizeof(vec), digest));
    hex_encode(digest, hex);
    assert(strcmp(hex,
                  "22fea1b624a25cb3e103ed668fc37e1ef5c0d445e195029caf273827923c793d") ==
           0);

    /* 32-byte NUL-padded macOS ADT property produces identical hash. */
    memset(padded, 0, sizeof(padded));
    memcpy(padded, "SYNTHETIC0A", 11u);
    assert(ntasi_sgv2_compute_unit_id(padded, sizeof(padded), digest));
    hex_encode(digest, hex);
    assert(strcmp(hex,
                  "22fea1b624a25cb3e103ed668fc37e1ef5c0d445e195029caf273827923c793d") ==
           0);

    /* Reject invalid serials (empty, NULs only, space, embedded NUL, non-ASCII, >64). */
    assert(!ntasi_sgv2_compute_unit_id((const uint8_t *)"", 0u, digest));
    assert(!ntasi_sgv2_compute_unit_id((const uint8_t *)"\0\0", 2u, digest));
    assert(!ntasi_sgv2_compute_unit_id((const uint8_t *)"A B", 3u, digest));
    assert(!ntasi_sgv2_compute_unit_id((const uint8_t *)"A\0B", 3u, digest));
    assert(!ntasi_sgv2_compute_unit_id((const uint8_t *)"\xff", 1u, digest));
    {
        uint8_t too_long[65];
        memset(too_long, 'A', sizeof(too_long));
        assert(!ntasi_sgv2_compute_unit_id(too_long, sizeof(too_long), digest));
    }

    /* Board normalization. */
    assert(ntasi_sgv2_board_from_target_type((const uint8_t *)"J313\0", 5u, board));
    assert(memcmp(board, "j313\0\0\0\0", 8u) == 0);
    assert(ntasi_sgv2_board_from_target_type((const uint8_t *)"J313AP\0", 7u, board));
    assert(memcmp(board, "j313\0\0\0\0", 8u) == 0);
    assert(ntasi_sgv2_board_from_target_type((const uint8_t *)"J616sAP", 7u, board));
    assert(memcmp(board, "j616s\0\0\0", 8u) == 0);
    assert(!ntasi_sgv2_board_from_target_type((const uint8_t *)"", 0u, board));
    assert(!ntasi_sgv2_board_from_target_type((const uint8_t *)"J313-BAD", 8u, board));
    assert(!ntasi_sgv2_board_from_target_type((const uint8_t *)"TOOLONG99", 9u, board));
}

int main(void)
{
    test_exclusive_owner_and_close_revokes();
    test_ttl_bounds_lapse_and_resume();
    test_audible_gates_and_hard_fault();
    test_unit_id_and_board_canonicalization();
    printf("apple-mca-sgv2: kernel interlock and unit-id contract passed\n");
    return 0;
}
