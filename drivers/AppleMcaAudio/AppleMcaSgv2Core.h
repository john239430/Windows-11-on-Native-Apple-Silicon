/* SPDX-License-Identifier: MIT */
#ifndef NTASI_APPLE_MCA_SGV2_CORE_H
#define NTASI_APPLE_MCA_SGV2_CORE_H

/*
 * speakerguardd v2 Windows kernel interlock state machine and ADT identity
 * hashing, host-testable pure C11 seam (no MMIO, no WDK, no floating point).
 *
 * Implements the Windows equivalent of Linux macaudio's "Speaker Protection"
 * contract (speakerguardd crates/sgv2-supervisor/src/kernel.rs):
 *   - Exclusive single-owner file handle; closing the handle withdraws the
 *     lease immediately and returns amplifiers to DVC_LOCKED / MUTE.
 *   - Bounded monotonic lease (10..500 ms); expiry sets `lease_lapsed`,
 *     withdraws protection, and makes the next renew fail with
 *     NTASI_SGV2_ERR_LAPSED without granting (matching ETIMEDOUT on Linux).
 *   - Resume from D3/sleep behaves like a lapse: the first renew fails with
 *     NTASI_SGV2_ERR_LAPSED and grants nothing.
 *   - Hard amplifier fault (OT/OC/group-off) latches permanently until D3/reset.
 *   - Audible hardware output requires EVERY gate simultaneously:
 *       lease_active && lease_audible && speaker_audible_opt_in &&
 *       atsp_provisioned && !hard_fault && (provisioned_crc != 0).
 *   - Unit identity hashes the live ADT root `serial-number` with domain tag
 *     "aurora-speaker-unit-v1\0" via SHA-256 so the raw serial number never
 *     leaves the kernel.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define NTASI_SGV2_LEASE_MIN_MS        10u
#define NTASI_SGV2_LEASE_MAX_MS        500u
#define NTASI_SGV2_TICKS_PER_MS        10000ull /* 100 ns units */

#define NTASI_SGV2_BOARD_MAX           8u
#define NTASI_SGV2_UNIT_ID_BYTES       32u

enum ntasi_sgv2_status {
    NTASI_SGV2_OK = 0,
    NTASI_SGV2_ERR_ARGUMENT = -1,
    NTASI_SGV2_ERR_BUSY = -2,
    NTASI_SGV2_ERR_NOT_OWNER = -3,
    NTASI_SGV2_ERR_LAPSED = -4,
    NTASI_SGV2_ERR_FAULT = -5,
    NTASI_SGV2_ERR_NOT_PROVISIONED = -6,
};

struct ntasi_sgv2_interlock {
    uintptr_t owner_token;          /* 0 when unowned; WDFFILEOBJECT handle in KM */
    bool      lease_active;
    bool      lease_audible;
    bool      lease_lapsed;         /* first renew after lapse/resume fails */
    bool      crossover_declared;
    bool      atsp_provisioned;
    bool      speaker_audible_opt_in;
    bool      hard_fault;
    uint32_t  provisioned_crc;      /* SGV2PRM engine/payload CRC */
    int32_t   granted_ceiling_cdb;  /* requested/applied ceiling (cdB, <= 0) */
    uint64_t  lease_expires_100ns;
    uint64_t  renew_count;
    uint64_t  release_count;
    uint64_t  lapse_count;
};

void ntasi_sgv2_init(struct ntasi_sgv2_interlock *st);

int  ntasi_sgv2_acquire(struct ntasi_sgv2_interlock *st, uintptr_t owner_token);
bool ntasi_sgv2_is_owner(const struct ntasi_sgv2_interlock *st, uintptr_t owner_token);

/*
 * Withdraw ownership on handle close/cleanup.  Returns true if an active lease
 * or audible state was revoked (caller must mute amplifiers immediately).
 */
bool ntasi_sgv2_on_owner_close(struct ntasi_sgv2_interlock *st, uintptr_t owner_token);

int  ntasi_sgv2_set_crossover(struct ntasi_sgv2_interlock *st, uintptr_t owner_token,
                              bool declared);

void ntasi_sgv2_set_provisioned(struct ntasi_sgv2_interlock *st, uint32_t params_crc,
                                bool provisioned);
void ntasi_sgv2_set_audible_opt_in(struct ntasi_sgv2_interlock *st, bool opt_in);

int  ntasi_sgv2_renew(struct ntasi_sgv2_interlock *st, uintptr_t owner_token,
                      uint64_t now_100ns, uint32_t lease_ms, bool want_audible,
                      uint32_t params_crc, int32_t ceiling_cdb);

/*
 * Explicit release by owner.  Returns NTASI_SGV2_ERR_NOT_OWNER if another
 * handle calls it.
 */
int  ntasi_sgv2_release(struct ntasi_sgv2_interlock *st, uintptr_t owner_token);

/*
 * Watchdog check called every timer tick.  Returns true if an active lease
 * just expired (caller must mute amplifiers immediately).
 */
bool ntasi_sgv2_tick(struct ntasi_sgv2_interlock *st, uint64_t now_100ns);

/*
 * System resume / D0 entry after power loss.  Marks any subsequent first renew
 * as lapsed (matching Linux macaudio's resume semantics).
 */
void ntasi_sgv2_on_resume(struct ntasi_sgv2_interlock *st);

/* Latches a hard hardware fault; blocks all future grants until re-init. */
void ntasi_sgv2_on_hard_fault(struct ntasi_sgv2_interlock *st);

/* Whether hardware output (port connect + amp ACTIVE) is permitted right now. */
bool ntasi_sgv2_audible_permitted(const struct ntasi_sgv2_interlock *st,
                                  uint64_t now_100ns);

/* Whether dry-run / active render refills are permitted under the lease. */
bool ntasi_sgv2_render_lease_valid(const struct ntasi_sgv2_interlock *st,
                                   uint64_t now_100ns);

uint32_t ntasi_sgv2_remaining_ms(const struct ntasi_sgv2_interlock *st,
                                 uint64_t now_100ns);

/*
 * Compute canonical speakerguardd unit_id = SHA-256("aurora-speaker-unit-v1\0" || serial)
 * matching crates/aurora-speaker-tuning/src/machine.rs::unit_id().
 * Trailing NULs are stripped; rejects empty, >64 bytes, or bytes outside 0x21..0x7E.
 */
bool ntasi_sgv2_compute_unit_id(const uint8_t *raw_serial, size_t raw_len,
                                uint8_t out_sha256[NTASI_SGV2_UNIT_ID_BYTES]);

/*
 * Canonical board name from ADT root `target-type` ("J313" or "J313AP" -> "j313"),
 * NUL-padded into `out_board[8]`, matching aurora-speaker-tuning's
 * board_from_target_type().
 */
bool ntasi_sgv2_board_from_target_type(const uint8_t *raw_target, size_t raw_len,
                                       char out_board[NTASI_SGV2_BOARD_MAX]);

#endif /* NTASI_APPLE_MCA_SGV2_CORE_H */
