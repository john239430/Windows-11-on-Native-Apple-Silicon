/* SPDX-License-Identifier: MIT */
#include "AppleMcaSgv2Core.h"

#include <string.h>

void ntasi_sgv2_init(struct ntasi_sgv2_interlock *st)
{
    if (st == NULL)
        return;
    memset(st, 0, sizeof(*st));
}

int ntasi_sgv2_acquire(struct ntasi_sgv2_interlock *st, uintptr_t owner_token)
{
    if (st == NULL || owner_token == 0u)
        return NTASI_SGV2_ERR_ARGUMENT;
    if (st->owner_token != 0u && st->owner_token != owner_token)
        return NTASI_SGV2_ERR_BUSY;
    st->owner_token = owner_token;
    return NTASI_SGV2_OK;
}

bool ntasi_sgv2_is_owner(const struct ntasi_sgv2_interlock *st, uintptr_t owner_token)
{
    if (st == NULL || owner_token == 0u)
        return false;
    return st->owner_token == owner_token;
}

bool ntasi_sgv2_on_owner_close(struct ntasi_sgv2_interlock *st, uintptr_t owner_token)
{
    bool was_active;

    if (st == NULL || owner_token == 0u || st->owner_token != owner_token)
        return false;

    was_active = st->lease_active || st->lease_audible;
    st->owner_token = 0u;
    st->lease_active = false;
    st->lease_audible = false;
    st->lease_lapsed = false;
    st->crossover_declared = false;
    st->lease_expires_100ns = 0u;
    if (was_active)
        st->release_count++;
    return was_active;
}

int ntasi_sgv2_set_crossover(struct ntasi_sgv2_interlock *st, uintptr_t owner_token,
                             bool declared)
{
    if (st == NULL || owner_token == 0u)
        return NTASI_SGV2_ERR_ARGUMENT;
    if (st->owner_token != owner_token)
        return NTASI_SGV2_ERR_NOT_OWNER;
    if (st->lease_active)
        return NTASI_SGV2_ERR_BUSY;
    st->crossover_declared = declared;
    return NTASI_SGV2_OK;
}

void ntasi_sgv2_set_provisioned(struct ntasi_sgv2_interlock *st, uint32_t params_crc,
                                bool provisioned)
{
    if (st == NULL)
        return;
    if (provisioned && params_crc != 0u) {
        st->atsp_provisioned = true;
        st->provisioned_crc = params_crc;
    } else {
        st->atsp_provisioned = false;
        st->provisioned_crc = 0u;
        st->lease_active = false;
        st->lease_audible = false;
        st->lease_expires_100ns = 0u;
    }
}

void ntasi_sgv2_set_audible_opt_in(struct ntasi_sgv2_interlock *st, bool opt_in)
{
    if (st == NULL)
        return;
    st->speaker_audible_opt_in = opt_in;
    if (!opt_in)
        st->lease_audible = false;
}

int ntasi_sgv2_renew(struct ntasi_sgv2_interlock *st, uintptr_t owner_token,
                     uint64_t now_100ns, uint32_t lease_ms, bool want_audible,
                     uint32_t params_crc, int32_t ceiling_cdb)
{
    uint64_t duration_100ns;

    if (st == NULL || owner_token == 0u)
        return NTASI_SGV2_ERR_ARGUMENT;
    if (st->owner_token != owner_token)
        return NTASI_SGV2_ERR_NOT_OWNER;
    if (lease_ms < NTASI_SGV2_LEASE_MIN_MS || lease_ms > NTASI_SGV2_LEASE_MAX_MS)
        return NTASI_SGV2_ERR_ARGUMENT;
    if (ceiling_cdb > 0 || ceiling_cdb < -10000)
        return NTASI_SGV2_ERR_ARGUMENT;

    /* Catch expiry inline before deciding whether this renewal lapsed. */
    if (st->lease_active && now_100ns >= st->lease_expires_100ns) {
        st->lease_active = false;
        st->lease_audible = false;
        st->lease_lapsed = true;
        st->lease_expires_100ns = 0u;
        st->lapse_count++;
    }

    if (st->hard_fault) {
        st->lease_active = false;
        st->lease_audible = false;
        st->lease_expires_100ns = 0u;
        return NTASI_SGV2_ERR_FAULT;
    }

    if (st->lease_lapsed) {
        /* Exact macaudio contract: first renew after lapse/resume fails and
         * grants nothing; clearing the latch allows the next clean tick to
         * start fresh. */
        st->lease_lapsed = false;
        st->lease_active = false;
        st->lease_audible = false;
        st->lease_expires_100ns = 0u;
        return NTASI_SGV2_ERR_LAPSED;
    }

    if (!st->atsp_provisioned || st->provisioned_crc == 0u ||
        params_crc == 0u || params_crc != st->provisioned_crc) {
        st->lease_active = false;
        st->lease_audible = false;
        st->lease_expires_100ns = 0u;
        return NTASI_SGV2_ERR_NOT_PROVISIONED;
    }

    duration_100ns = (uint64_t)lease_ms * NTASI_SGV2_TICKS_PER_MS;
    if (UINT64_MAX - now_100ns < duration_100ns)
        return NTASI_SGV2_ERR_ARGUMENT;

    st->lease_active = true;
    st->lease_audible = (want_audible && st->speaker_audible_opt_in);
    st->granted_ceiling_cdb = ceiling_cdb;
    st->lease_expires_100ns = now_100ns + duration_100ns;
    st->renew_count++;
    return NTASI_SGV2_OK;
}

int ntasi_sgv2_release(struct ntasi_sgv2_interlock *st, uintptr_t owner_token)
{
    if (st == NULL || owner_token == 0u)
        return NTASI_SGV2_ERR_ARGUMENT;
    if (st->owner_token != owner_token)
        return NTASI_SGV2_ERR_NOT_OWNER;

    if (st->lease_active || st->lease_audible)
        st->release_count++;
    st->lease_active = false;
    st->lease_audible = false;
    st->lease_expires_100ns = 0u;
    return NTASI_SGV2_OK;
}

bool ntasi_sgv2_tick(struct ntasi_sgv2_interlock *st, uint64_t now_100ns)
{
    if (st == NULL || !st->lease_active)
        return false;
    if (now_100ns >= st->lease_expires_100ns) {
        st->lease_active = false;
        st->lease_audible = false;
        st->lease_lapsed = true;
        st->lease_expires_100ns = 0u;
        st->lapse_count++;
        return true;
    }
    return false;
}

void ntasi_sgv2_on_resume(struct ntasi_sgv2_interlock *st)
{
    if (st == NULL)
        return;
    st->lease_active = false;
    st->lease_audible = false;
    st->lease_expires_100ns = 0u;
    if (st->owner_token != 0u)
        st->lease_lapsed = true;
}

void ntasi_sgv2_on_hard_fault(struct ntasi_sgv2_interlock *st)
{
    if (st == NULL)
        return;
    st->hard_fault = true;
    st->lease_active = false;
    st->lease_audible = false;
    st->lease_expires_100ns = 0u;
}

bool ntasi_sgv2_render_lease_valid(const struct ntasi_sgv2_interlock *st,
                                   uint64_t now_100ns)
{
    if (st == NULL || st->hard_fault || !st->lease_active ||
        !st->atsp_provisioned || st->provisioned_crc == 0u) {
        return false;
    }
    return now_100ns < st->lease_expires_100ns;
}

bool ntasi_sgv2_audible_permitted(const struct ntasi_sgv2_interlock *st,
                                  uint64_t now_100ns)
{
    if (!ntasi_sgv2_render_lease_valid(st, now_100ns))
        return false;
    return st->lease_audible && st->speaker_audible_opt_in;
}

uint32_t ntasi_sgv2_remaining_ms(const struct ntasi_sgv2_interlock *st,
                                 uint64_t now_100ns)
{
    uint64_t rem;

    if (st == NULL || !st->lease_active || now_100ns >= st->lease_expires_100ns)
        return 0u;
    rem = (st->lease_expires_100ns - now_100ns) / NTASI_SGV2_TICKS_PER_MS;
    return (rem > UINT32_MAX) ? UINT32_MAX : (uint32_t)rem;
}

/* ---- Minimal FIPS 180-4 SHA-256 (zero external/WDK deps) --------------- */

static const uint32_t sgv2_sha256_k[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u,
    0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
    0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u,
    0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
    0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu,
    0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u,
    0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
    0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u,
    0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
    0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u,
    0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u,
    0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
    0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u,
};

static uint32_t sgv2_rotr32(uint32_t x, unsigned int n)
{
    return (x >> n) | (x << (32u - n));
}

static void sgv2_sha256_block(uint32_t h[8], const uint8_t block[64])
{
    uint32_t w[64];
    uint32_t a, b, c, d, e, f, g, hh;
    unsigned int i;

    for (i = 0u; i < 16u; i++) {
        w[i] = ((uint32_t)block[i * 4u] << 24) |
               ((uint32_t)block[i * 4u + 1u] << 16) |
               ((uint32_t)block[i * 4u + 2u] << 8) |
               (uint32_t)block[i * 4u + 3u];
    }
    for (i = 16u; i < 64u; i++) {
        uint32_t s0 = sgv2_rotr32(w[i - 15u], 7u) ^ sgv2_rotr32(w[i - 15u], 18u) ^
                      (w[i - 15u] >> 3);
        uint32_t s1 = sgv2_rotr32(w[i - 2u], 17u) ^ sgv2_rotr32(w[i - 2u], 19u) ^
                      (w[i - 2u] >> 10);
        w[i] = w[i - 16u] + s0 + w[i - 7u] + s1;
    }

    a = h[0];
    b = h[1];
    c = h[2];
    d = h[3];
    e = h[4];
    f = h[5];
    g = h[6];
    hh = h[7];

    for (i = 0u; i < 64u; i++) {
        uint32_t S1 = sgv2_rotr32(e, 6u) ^ sgv2_rotr32(e, 11u) ^ sgv2_rotr32(e, 25u);
        uint32_t ch = (e & f) ^ ((~e) & g);
        uint32_t t1 = hh + S1 + ch + sgv2_sha256_k[i] + w[i];
        uint32_t S0 = sgv2_rotr32(a, 2u) ^ sgv2_rotr32(a, 13u) ^ sgv2_rotr32(a, 22u);
        uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        uint32_t t2 = S0 + maj;

        hh = g;
        g = f;
        f = e;
        e = d + t1;
        d = c;
        c = b;
        b = a;
        a = t1 + t2;
    }

    h[0] += a;
    h[1] += b;
    h[2] += c;
    h[3] += d;
    h[4] += e;
    h[5] += f;
    h[6] += g;
    h[7] += hh;
}

static void sgv2_sha256(const uint8_t *data, size_t len, uint8_t out[32])
{
    uint32_t h[8] = {
        0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
        0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u,
    };
    uint8_t tail[128];
    size_t pos = 0u;
    size_t rem;
    size_t total_blocks;
    uint64_t bit_len = (uint64_t)len * 8ull;
    unsigned int i;

    while (len - pos >= 64u) {
        sgv2_sha256_block(h, data + pos);
        pos += 64u;
    }

    rem = len - pos;
    memset(tail, 0, sizeof(tail));
    if (rem > 0u)
        memcpy(tail, data + pos, rem);
    tail[rem] = 0x80u;
    total_blocks = (rem + 9u <= 64u) ? 64u : 128u;
    for (i = 0u; i < 8u; i++) {
        tail[total_blocks - 8u + i] = (uint8_t)((bit_len >> (56u - i * 8u)) & 0xFFu);
    }
    sgv2_sha256_block(h, tail);
    if (total_blocks == 128u)
        sgv2_sha256_block(h, tail + 64u);

    for (i = 0u; i < 8u; i++) {
        out[i * 4u + 0u] = (uint8_t)((h[i] >> 24) & 0xFFu);
        out[i * 4u + 1u] = (uint8_t)((h[i] >> 16) & 0xFFu);
        out[i * 4u + 2u] = (uint8_t)((h[i] >> 8) & 0xFFu);
        out[i * 4u + 3u] = (uint8_t)(h[i] & 0xFFu);
    }
}

bool ntasi_sgv2_compute_unit_id(const uint8_t *raw_serial, size_t raw_len,
                                uint8_t out_sha256[NTASI_SGV2_UNIT_ID_BYTES])
{
    static const char domain[] = "aurora-speaker-unit-v1";
    const size_t domain_len = sizeof(domain); /* includes trailing NUL (23 bytes) */
    uint8_t msg[23u + 64u];
    size_t end;
    size_t i;

    if (out_sha256 == NULL)
        return false;
    memset(out_sha256, 0, NTASI_SGV2_UNIT_ID_BYTES);
    if (raw_serial == NULL || raw_len == 0u)
        return false;

    end = raw_len;
    while (end > 0u && raw_serial[end - 1u] == 0u)
        end--;

    if (end == 0u || end > 64u)
        return false;

    for (i = 0u; i < end; i++) {
        if (raw_serial[i] < 0x21u || raw_serial[i] > 0x7Eu)
            return false;
    }

    memcpy(msg, domain, domain_len);
    memcpy(msg + domain_len, raw_serial, end);
    sgv2_sha256(msg, domain_len + end, out_sha256);
    memset(msg, 0, sizeof(msg));
    return true;
}

bool ntasi_sgv2_board_from_target_type(const uint8_t *raw_target, size_t raw_len,
                                       char out_board[NTASI_SGV2_BOARD_MAX])
{
    size_t end;
    size_t i;

    if (out_board == NULL)
        return false;
    memset(out_board, 0, NTASI_SGV2_BOARD_MAX);
    if (raw_target == NULL || raw_len == 0u)
        return false;

    end = raw_len;
    while (end > 0u && raw_target[end - 1u] == 0u)
        end--;

    if (end >= 2u && raw_target[end - 2u] == 'A' && raw_target[end - 1u] == 'P')
        end -= 2u;

    if (end == 0u || end > NTASI_SGV2_BOARD_MAX)
        return false;

    for (i = 0u; i < end; i++) {
        uint8_t ch = raw_target[i];
        if (ch >= 'A' && ch <= 'Z')
            ch = (uint8_t)(ch - 'A' + 'a');
        if (!((ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9')))
            return false;
        out_board[i] = (char)ch;
    }
    return true;
}
