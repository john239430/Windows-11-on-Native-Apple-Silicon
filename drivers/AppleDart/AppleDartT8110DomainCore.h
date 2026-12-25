/* SPDX-License-Identifier: MIT */
#ifndef NTASI_APPLE_DART_T8110_DOMAIN_CORE_H
#define NTASI_APPLE_DART_T8110_DOMAIN_CORE_H

#include <stdint.h>

#define NTASI_DART_T8110_PARAMS1_OFFSET 0x0000u
#define NTASI_DART_T8110_PARAMS2_OFFSET 0x0004u
#define NTASI_DART_T8110_PARAMS3_OFFSET 0x0008u
#define NTASI_DART_T8110_PARAMS4_OFFSET 0x000cu

#define NTASI_DART_T8110_PARAMS1_LOG2_PAGE_SIZE_MASK 0x0f000000u
#define NTASI_DART_T8110_PARAMS1_LOG2_PAGE_SIZE_SHIFT 24u
#define NTASI_DART_T8110_PARAMS3_PA_WIDTH_MASK 0x3f000000u
#define NTASI_DART_T8110_PARAMS3_PA_WIDTH_SHIFT 24u
#define NTASI_DART_T8110_PARAMS4_SID_COUNT_MASK 0x000001ffu

#define NTASI_DART_T8110_PROTECT_OFFSET 0x0200u
#define NTASI_DART_T8110_PROTECT_TCR_TTBR 0x00000001u

/*
 * Treat these as write-only set/clear aliases. The primary m1n1 and Linux
 * implementations only write them and do not establish a readable-state
 * contract for either offset.
 */
#define NTASI_DART_T8110_STREAM_ENABLE_OFFSET 0x0c00u
#define NTASI_DART_T8110_STREAM_DISABLE_OFFSET 0x0c20u
#define NTASI_DART_T8110_STREAM_SID1_MASK 0x00000002u

#define NTASI_DART_T8110_TCR_BASE_OFFSET 0x1000u
#define NTASI_DART_T8110_TCR_STRIDE 0x0004u
#define NTASI_DART_T8110_TCR_SID1_OFFSET 0x1004u
#define NTASI_DART_T8110_TCR_TRANSLATE_ENABLE 0x00000001u

#define NTASI_DART_T8110_TTBR_BASE_OFFSET 0x1400u
#define NTASI_DART_T8110_TTBR_STRIDE 0x0004u
#define NTASI_DART_T8110_TTBR_SID1_OFFSET 0x1404u
#define NTASI_DART_T8110_TTBR_ADDRESS_MASK 0x3ffffffcu
#define NTASI_DART_T8110_TTBR_VALID 0x00000001u

#define NTASI_DART_T8110_TLB_COMMAND_OFFSET 0x0080u
#define NTASI_DART_T8110_TLB_COMMAND_BUSY 0x80000000u
#define NTASI_DART_T8110_TLB_COMMAND_FLUSH_SID1 0x00000101u

/* T8020 DART register offsets & bitfields (for resume restore dispatch). */
#define NTASI_DART_T8020_STREAM_COMMAND_OFFSET 0x0020u
#define NTASI_DART_T8020_STREAM_COMMAND_BUSY (1u << 2)
#define NTASI_DART_T8020_STREAM_COMMAND_INVALIDATE (1u << 20)
#define NTASI_DART_T8020_STREAM_SELECT_OFFSET 0x0034u
#define NTASI_DART_T8020_TCR_BASE_OFFSET 0x0100u
#define NTASI_DART_T8020_TCR_TRANSLATE_ENABLE 0x00000080u
#define NTASI_DART_T8020_TTBR_BASE_OFFSET 0x0200u
#define NTASI_DART_T8020_TTBR_VALID 0x80000000u

enum ntasi_dart_variant {
    NTASI_DART_VARIANT_T8110 = 0,
    NTASI_DART_VARIANT_T8020 = 1,
};

typedef int (*ntasi_dart_write_permitted_fn)(uint32_t offset, uint32_t value);

/*
 * Fault status.  On a translation miss the DART latches the offending stream
 * and fault code in ERROR (bit31 = a fault is present) and the faulting DVA in
 * ERROR_ADDR_LO/HI.  These are read-only diagnostics; the fault code low bits
 * mirror the L-level that missed (bit0 NO_TTBR, bit1 NO_PGD/L1, bit2 NO_PMD/L2,
 * bit3 NO_PTE, bit4 WRITE_PROT, bit5 READ_PROT).
 */
#define NTASI_DART_T8110_ERROR_OFFSET         0x0100u
#define NTASI_DART_T8110_ERROR_FLAG           0x80000000u
#define NTASI_DART_T8110_ERROR_ADDR_LO_OFFSET 0x0170u
#define NTASI_DART_T8110_ERROR_ADDR_HI_OFFSET 0x0174u

#define NTASI_DART_T8110_PAGE_SHIFT 14u
#define NTASI_DART_T8110_PAGE_SIZE (UINT64_C(1) << NTASI_DART_T8110_PAGE_SHIFT)
#define NTASI_DART_T8110_SID 1u
#define NTASI_DART_T8110_WIFI_RID 0x0100u
#define NTASI_DART_T8110_BLUETOOTH_RID 0x0101u
#define NTASI_DART_T8110_MAX_POLL_ATTEMPTS 4096u

enum ntasi_dart_t8110_domain_status {
    NTASI_DART_T8110_DOMAIN_OK = 0,
    NTASI_DART_T8110_DOMAIN_ERR_ARGUMENT = -60,
    NTASI_DART_T8110_DOMAIN_ERR_IO = -61,
    NTASI_DART_T8110_DOMAIN_ERR_PARAMS = -62,
    NTASI_DART_T8110_DOMAIN_ERR_PROTECTED = -63,
    NTASI_DART_T8110_DOMAIN_ERR_ALIGN = -64,
    NTASI_DART_T8110_DOMAIN_ERR_RANGE = -65,
    NTASI_DART_T8110_DOMAIN_ERR_BUSY = -66,
    NTASI_DART_T8110_DOMAIN_ERR_READBACK = -67,
    NTASI_DART_T8110_DOMAIN_ERR_TIMEOUT = -68,
    NTASI_DART_T8110_DOMAIN_ERR_ROLLBACK = -69,
    NTASI_DART_T8110_DOMAIN_ERR_BUS_MASTER_ACTIVE = -70,
};

typedef int (*ntasi_dart_t8110_read32_fn)(void *context, uint32_t offset,
                                          uint32_t *value);
typedef int (*ntasi_dart_t8110_write32_fn)(void *context, uint32_t offset,
                                           uint32_t value);
typedef int (*ntasi_dart_t8110_barrier_fn)(void *context);

struct ntasi_dart_t8110_io {
    void *context;
    ntasi_dart_t8110_read32_fn read32;
    ntasi_dart_t8110_write32_fn write32;
    ntasi_dart_t8110_barrier_fn barrier;
};

/*
 * RID 0x100 (Wi-Fi) and RID 0x101 (Bluetooth) share SID 1. Integer fields are
 * intentional: callers must supply exact boolean values, and the core rejects
 * values outside {0, 1} instead of silently coercing them.
 */
struct ntasi_dart_t8110_bus_master_gate {
    int wifi_bus_master_clear;
    int bluetooth_bus_master_clear;
};

/*
 * Raw pre-install state retained only for diagnostics. The core never decodes
 * or adopts the firmware TTBR as an owned page table.
 */
struct ntasi_dart_t8110_domain_snapshot {
    uint32_t params1;
    uint32_t params2;
    uint32_t params3;
    uint32_t params4;
    uint32_t protect;
    uint32_t tcr_sid1;
    uint32_t ttbr_sid1;
    uint32_t tlb_command;
    int valid;
};

struct ntasi_dart_t8110_domain {
    struct ntasi_dart_t8110_domain_snapshot initial;
    uint64_t l1_physical;
    uint32_t encoded_ttbr;
    uint32_t poll_reads;
    int failure_status;
    int rollback_status;
    int rollback_attempted;
    int rollback_succeeded;
    int installed;
};

/* Encode one 16-KiB-aligned L1 physical address without truncation. */
int ntasi_dart_t8110_domain_encode_ttbr(uint64_t l1_physical,
                                        uint32_t *encoded_ttbr);

/*
 * Read-only validation for a domain installed by an earlier firmware owner.
 * Requires the exact T8110 parameters, an idle command register, TCR=translate,
 * and TTBR equal to the supplied L1 physical address. No callback other than
 * read32 is used and no hardware state is changed.
 */
int ntasi_dart_t8110_domain_validate_inherited(
    struct ntasi_dart_t8110_domain_snapshot *snapshot,
    const struct ntasi_dart_t8110_io *io,
    uint64_t l1_physical);

/*
 * Install an empty caller-owned SID-1 domain.
 *
 * The caller must initialize and publish the L1 table before this call. The
 * barrier callback makes those table writes visible before TTBR/TCR enable and
 * again before the TLB command. poll_attempts is iteration-bounded and must be
 * in [1, NTASI_DART_T8110_MAX_POLL_ATTEMPTS].
 *
 * Both bus-master gate fields must be exactly 1. A zero field means that
 * endpoint may still DMA through shared SID 1; any other value is malformed.
 * Gate rejection occurs before the snapshot and performs no hardware access.
 * The caller must hold the provider's exclusive ownership lock while deriving
 * both values and through this entire call, and must keep both endpoint bus-
 * master bits clear until the installed domain is ready for client mappings.
 *
 * Every callback returns zero on success. Once the first active write is
 * attempted, every error triggers a best-effort stream-disable, TCR-disable,
 * TTBR-clear rollback. Stream state is not snapshotted or restored because the
 * available primary implementations treat the set/clear aliases as write-only.
 * Preflight failures make no writes; post-write failures always leave the owned
 * stream disabled. A rollback failure returns ERR_ROLLBACK while preserving the
 * originating error in failure_status.
 */
int ntasi_dart_t8110_domain_install(
    struct ntasi_dart_t8110_domain *domain,
    const struct ntasi_dart_t8110_io *io,
    const struct ntasi_dart_t8110_bus_master_gate *bus_master_gate,
    uint64_t l1_physical,
    uint32_t poll_attempts);

/*
 * D0Entry resume restore for both T8110 and T8020 DART variants.
 *
 * - Warm S0ix: checks the variant-specific TRANSLATE_ENABLE bit
 *   (T8110: BIT(0) == 0x1; T8020: BIT(7) == 0x80). When already set, performs
 *   zero writes, sets *out_restored = 0, and returns OK.
 * - Cold S4 (power lost, TRANSLATE_ENABLE == 0):
 *   * T8110: checks PROTECT (never writes PROTECT, returns ERR_PROTECTED if
 *     locked), encodes TTBR with 0x3ffffffcu | 1u, enables stream, programs
 *     TTBR and TCR=0x1, issues TLB flush (0x100 | sid; 0x101 for SID 1), and
 *     polls BUSY clear. Every write is gated by write_permitted if provided.
 *   * T8020: encodes TTBR with (l1 >> 12) | 0x80000000u, programs TCR=0x80,
 *     selects stream bit (1u << sid), issues INVALIDATE (BIT(20)), and polls
 *     BUSY (BIT(2)) clear.
 */
int ntasi_dart_resume_restore(
    enum ntasi_dart_variant variant,
    const struct ntasi_dart_t8110_io *io,
    uint32_t sid,
    uint64_t l1_physical,
    uint32_t poll_attempts,
    ntasi_dart_write_permitted_fn write_permitted,
    int *out_restored);

#endif
