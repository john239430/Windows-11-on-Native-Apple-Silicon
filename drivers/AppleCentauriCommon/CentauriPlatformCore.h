/* SPDX-License-Identifier: MIT */
#ifndef CEN_PLATFORM_CORE_H
#define CEN_PLATFORM_CORE_H

#include <stddef.h>
#include <stdint.h>

#define CEN_CORE_PAGE 0x4000u
#define CEN_CORE_APERTURE 0x10000000u
#define CEN_CORE_SLOTS 96u
#define CEN_CORE_TABLE_BYTES (9u * CEN_CORE_PAGE)
#define CEN_CORE_PROFILE 0x32354776u
/* Sentinel offset in CEN_DART write32() for T8152 Gen3 DART TLB invalidation
 * (data = SID). Outside the 0x20000 DART MMIO window; never used on T8142. */
#define CEN_DART_GEN3_TLBI_REG 0x20000u

enum cen_result {
    CEN_OK = 0, CEN_ARGUMENT = -1, CEN_STATE = -2, CEN_IDENTITY = -3,
    CEN_IO = -4, CEN_TIMEOUT = -5, CEN_MEMORY = -6, CEN_FIRMWARE = -7,
    CEN_PROTOCOL = -8, CEN_QUARANTINED = -9, CEN_CAPACITY = -10
};
enum cen_space { CEN_BAR, CEN_PCI, CEN_DART };
enum cen_phase { CEN_NEW, CEN_DOMAIN, CEN_BOOTING, CEN_READY, CEN_FAILED, CEN_STOPPED };

struct cen_memory { void *va; uint64_t pa; size_t size; void *token; };
struct cen_dma { void *va; uint64_t iova; size_t size; uint64_t token; };
struct cen_config {
    uint32_t chip, board, profile; /* J813: 0x8142/0x24; J804: 0x8152/0x22 */
    uint16_t rid[3]; /* verified 0x100, 0x101, 0x102 */
    uint16_t sid;    /* verified shared SID 0 */
    uint64_t iova_base;
    /* The loaded image's own "Rev a.b.c" string as a << 16 | b << 8 | c; 0 = none found. */
    uint32_t fw_rev;
};

/* Callbacks return zero on success. The caller serializes EVERY core call.
 * allocate supplies contiguous, coherent/noncached, zeroable physical memory
 * with both VA and PA aligned to 16 KiB and exactly the requested byte count;
 * it supplies no IOVA and retains no allocation on error.
 * read/write access owned translated resources.
 * quiet(-1) drains ALL three functions; quiet(1/2) drains only that radio.
 * Success means DMA can no longer complete, not merely that BME was cleared.
 * prepare verifies PCI identity, programs the supplied MSI mailbox and enables
 * that function. cycle performs the measured root-port transition while all
 * provider allocations stay pinned. authenticate must check the full image
 * against the exact permitted firmware identity, not just an FTAB signature.
 * The input firmware must remain immutable throughout cen_core_boot.
 */
struct cen_host {
    void *context;
    int (*allocate)(void *, size_t, struct cen_memory *);
    void (*release)(void *, struct cen_memory *);
    int (*read32)(void *, enum cen_space, unsigned, uint32_t, uint32_t *);
    int (*write32)(void *, enum cen_space, unsigned, uint32_t, uint32_t);
    int (*barrier)(void *);
    void (*delay_ms)(void *, unsigned);
    int (*quiet)(void *, int);
    int (*prepare)(void *, unsigned, uint64_t);
    int (*cycle)(void *);
    int (*authenticate)(void *, const void *, size_t);
};
struct cen_slot {
    struct cen_memory memory;
    uint64_t token;
    uint32_t page, pages;
    unsigned owner;
};
struct cen_core {
    struct cen_host host;
    struct cen_config config;
    enum cen_phase phase;
    int error, installed;
    uint32_t tlb_command;
    /* Initial v2 fault state, retained even when admission fails. Bitmap words
     * cover the hardware stream count; only SID0 is owned by this provider. */
    uint32_t dart_version, dart_streams, exception_bitmap[8];
    uint32_t exception_status, block_error, diagnostic_lock;
    uint32_t inherited_sid, inherited_tcr, inherited_ttbr;
    uint64_t exception_address;
    uint64_t serial;
    unsigned acquired, used, quiet;
    struct cen_memory tables;
    struct cen_memory rejected;
    /* Secondary FTAB buffer handed to the firmware, and its "cras" region:
     * where the firmware writes its crash record (diagnostics only). */
    struct cen_dma secondary;
    uint32_t crash_offset, crash_length; /* Invalid allocator result: never free an uncertain alias. */
    struct cen_slot slots[CEN_CORE_SLOTS];
    uint8_t pages[CEN_CORE_APERTURE / CEN_CORE_PAGE / 8u];
};

/* Zero-initialize a new object. It is single-epoch and cannot be reinitialized. */
int cen_core_init(struct cen_core *, const struct cen_host *, const struct cen_config *);
int cen_core_boot(struct cen_core *, const void *firmware, size_t size);
int cen_core_acquire(struct cen_core *, unsigned function);
int cen_core_allocate(struct cen_core *, unsigned function, size_t size, struct cen_dma *);
int cen_core_quiesce(struct cen_core *, unsigned function);
int cen_core_free(struct cen_core *, unsigned function, uint64_t token);
int cen_core_release(struct cen_core *, unsigned function);
int cen_core_shutdown(struct cen_core *);
/* Owner stop after every consumer device was removed: drop leases whose
 * consumers could not release them (failed quiescence keeps DMA quarantined).
 * Only valid immediately before cen_core_shutdown, whose whole-device quiet
 * stops that DMA before any page is released; returns the leases dropped. */
unsigned cen_core_abandon_leases(struct cen_core *);
/* The firmware crash region while the secondary buffer is live: CEN_OK with
 * a pointer and length, CEN_STATE otherwise (no region, not booted, stopped). */
int cen_core_crash(struct cen_core *, const uint8_t **, size_t *);

#endif
