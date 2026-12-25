/* SPDX-License-Identifier: MIT */
#ifndef NTASI_APPLE_SMC_SESSION_CORE_H
#define NTASI_APPLE_SMC_SESSION_CORE_H

/*
 * SMC-over-RTKit session state machine, host-testable seam.
 *
 * This is the SMC-flavoured RTKit lifecycle: the same HELLO/EPMAP/power
 * handshake `AppleRtkitRuntimeCore` implements for DRAM-backed coprocessors
 * (ANS), but with the SRAM shared-buffer policy the SMC requires, plus the
 * endpoint-0x20 command engine from m1n1's smc.c. It composes the two
 * host-tested libraries in ../AppleRtkit (AppleAscCore mailbox transport,
 * AppleRtkitCore management codec) and the AppleSmcCore message codec; it
 * deliberately does not modify either shared library.
 *
 * Every protocol behavior is pinned to one of three references:
 *
 *  - m1n1 src/rtkit.c + src/smc.c (MIT): the boot sequence shape
 *    (rtkit_boot_internal), the SRAM buffer-request branch
 *    (rtkit_handle_buffer_request: `} else if (rtk->sram) { if (!addr)
 *    fail; accept without reply; }`, rtkit.c:371-379), and the SMC command
 *    engine (smc_cmd/smc_work/smc_handle_msg, smc.c:44-113): the first
 *    endpoint-0x20 message after SMC_INITIALIZE *is* the shared-memory
 *    address (smc.c:46-47).
 *  - Linux drivers/mfd/macsmc.c at linux-asahi commit
 *    030248d39b401c94695c9f7df2fed630d35120cd: every SMC RTKit buffer must
 *    be IOP-provided and inside the SRAM window (apple_smc_rtkit_shmem_setup,
 *    macsmc.c:307-332 -- `if (!bfr->iova) return -EIO`), the INITIALIZE
 *    reply is validated against the same window with an assumed usable size
 *    of SMC_SHMEM_SIZE = 0x1000 (macsmc.c:27, :346-348), commands time out
 *    rather than block forever (:86-89), the result id must match (:91-95),
 *    and small reads return inline in the result VALUE while larger ones
 *    come from shared memory (:157-168).
 *  - proxyclient/m1n1/fw/smc.py: the read-side message field layouts (see
 *    AppleSmcCore.h).
 *
 * Fail-closed rules (never weakened):
 *  - a buffer request with a zero address, or any address not entirely
 *    inside the configured SRAM aperture, aborts with ERR_BUFFER;
 *  - a session whose EPMAP does not advertise endpoint 0x20 cannot boot;
 *  - an INITIALIZE reply outside the SRAM aperture leaves the session
 *    unusable (no command API works without validated shared memory);
 *  - a crashlog re-grant marks the session crashed and every subsequent
 *    operation fails with ERR_CRASHED;
 *  - the session never stops or sleeps the SMC coprocessor: it is the
 *    system PMU and must keep running after the driver detaches.
 */

#include "../AppleRtkit/AppleAscCore.h"
#include "../AppleRtkit/AppleRtkitCore.h"
#include "AppleSmcCore.h"

#include <stddef.h>

/* Linux macsmc.c:27-28. The usable shared-memory window is assumed to be
 * 0x1000 bytes; single transfers are capped at 255 bytes. */
#define NTASI_SMC_SHMEM_SIZE 0x1000u
#define NTASI_SMC_MAX_XFER 255u

#define NTASI_SMC_SYSTEM_ENDPOINT_LIMIT 0x20u

enum ntasi_smc_session_result {
    NTASI_SMC_SESSION_OK = 0,
    NTASI_SMC_SESSION_NO_MESSAGE = 1,
    NTASI_SMC_SESSION_NOTIFICATION = 2,
    NTASI_SMC_SESSION_ERR_ARGUMENT = -40,
    NTASI_SMC_SESSION_ERR_TRANSPORT = -41,
    NTASI_SMC_SESSION_ERR_TIMEOUT = -42,
    NTASI_SMC_SESSION_ERR_PROTOCOL = -43,
    NTASI_SMC_SESSION_ERR_VERSION = -44,
    NTASI_SMC_SESSION_ERR_BUFFER = -45,
    NTASI_SMC_SESSION_ERR_CRASHED = -46,
    NTASI_SMC_SESSION_ERR_NOT_BOOTED = -47,
    /* SMC accepted the message but returned a nonzero result code; the
     * code is preserved in session->last_result_code. */
    NTASI_SMC_SESSION_ERR_COMMAND = -48,
};

/*
 * Byte access into SMC shared memory. `address` is the coprocessor-provided
 * physical address, already validated by the session to lie inside the
 * configured SRAM aperture; `offset` is relative to it. The runtime backs
 * this with its mapping of the SRAM MMIO window; host tests back it with a
 * plain byte array.
 */
struct ntasi_smc_shmem_ops {
    void (*write)(void *opaque, uint64_t address, uint32_t offset,
                  const uint8_t *data, uint32_t length);
    void (*read)(void *opaque, uint64_t address, uint32_t offset,
                 uint8_t *out, uint32_t length);
};

struct ntasi_smc_session {
    struct ntasi_asc_transport *asc;
    struct ntasi_smc_shmem_ops shmem_ops;
    void *opaque;
    uint32_t poll_limit;

    /* SRAM aperture (physical), from the second _CRS memory window /
     * t602x-die0.dtsi:333 ("sram"). */
    uint64_t sram_base;
    uint64_t sram_size;

    /* RTKit management state. */
    uint32_t iop_power;
    uint32_t ap_power;
    uint32_t system_endpoints;
    bool smc_endpoint_present;
    bool crashlog_granted;
    uint64_t crashlog_address;

    /* SMC endpoint state. */
    uint64_t shmem_address;
    bool shmem_valid;
    uint32_t msgid;
    bool outstanding[NTASI_SMC_NUM_IDS];
    uint64_t completion[NTASI_SMC_NUM_IDS];

    uint32_t notification_count;
    uint32_t last_notification;
    uint8_t last_result_code;

    bool booted;
    bool crashed;
};

int ntasi_smc_session_init(struct ntasi_smc_session *session,
                           struct ntasi_asc_transport *asc,
                           const struct ntasi_smc_shmem_ops *shmem_ops,
                           void *opaque,
                           uint32_t poll_limit,
                           uint64_t sram_base,
                           uint64_t sram_size);

/*
 * Full bring-up: ASC CPU start (idempotent for the already-running SMC),
 * IOP INIT, HELLO negotiation, EPMAP acknowledgement (endpoint 0x20 must be
 * advertised), system endpoint starts, IOP/AP power-on, endpoint 0x20
 * start, SMC_INITIALIZE, and shared-memory capture + validation.
 */
int ntasi_smc_session_boot(struct ntasi_smc_session *session);

/*
 * Handle at most one inbound message. SMC notifications are counted and
 * reported as NTASI_SMC_SESSION_NOTIFICATION; system-endpoint traffic is
 * serviced internally.
 */
int ntasi_smc_session_service(struct ntasi_smc_session *session);

/* smc_write_u32 (smc.c:173-181): value through shared memory, 4-byte size. */
int ntasi_smc_session_write_u32(struct ntasi_smc_session *session,
                                uint32_t key, uint32_t value);

/* smc_write_u64: 8-byte write through shared memory (pKW8 SMC power keys). */
int ntasi_smc_session_write_u64(struct ntasi_smc_session *session,
                                uint32_t key, uint64_t value);

/* smc_rw_u32: write 4 bytes through shared memory and read 4 bytes back inline
 * (used on SMC GPIO keys with CMD_OUTPUT to query the pin's output latch). */
int ntasi_smc_session_rw_u32(struct ntasi_smc_session *session,
                             uint32_t key, uint32_t wvalue, uint32_t *out);

/*
 * WRITE_KEY with the key's own width, 1..4 bytes -- the same shared-memory
 * shape as write_u32 but sized to the firmware's declared key width (fan
 * mode keys are ui8, fan targets flt).  The caller must pass exactly the
 * width GET_KEY_INFO reports for the key; the SMC rejects mis-sized writes,
 * and this seam refuses sizes outside 1..4 so it can never grow into a
 * general bulk-write primitive.
 */
int ntasi_smc_session_write_small(struct ntasi_smc_session *session,
                                  uint32_t key, const uint8_t *data,
                                  uint8_t size);

/* READ_KEY. size 1..NTASI_SMC_MAX_XFER; <= 4 returns inline result VALUE
 * bytes (little-endian, macsmc.c:164-165), larger reads come from shared
 * memory (macsmc.c:166-167). */
int ntasi_smc_session_read(struct ntasi_smc_session *session,
                           uint32_t key, uint8_t size, uint8_t *out);

int ntasi_smc_session_read_u32(struct ntasi_smc_session *session,
                               uint32_t key, uint32_t *out);

/* GET_KEY_BY_INDEX; *key_out receives the big-endian key encoding. */
int ntasi_smc_session_get_key_by_index(struct ntasi_smc_session *session,
                                       uint32_t index, uint32_t *key_out);

/* GET_KEY_INFO; 6 bytes from shared memory (macsmc.c:209-222). */
int ntasi_smc_session_get_key_info(struct ntasi_smc_session *session,
                                   uint32_t key,
                                   struct ntasi_smc_key_info *info);

#endif
