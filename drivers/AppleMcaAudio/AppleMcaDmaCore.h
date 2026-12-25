/* SPDX-License-Identifier: MIT */
#ifndef NTASI_APPLE_MCA_DMA_CORE_H
#define NTASI_APPLE_MCA_DMA_CORE_H

/*
 * The polled ADMAC cyclic capture ring, and the SIO-DART stream the ring's
 * addresses live in.
 *
 * Clean reimplementation of the cyclic descriptor/report accounting documented
 * in the GPL-2.0 Linux driver drivers/dma/apple-admac.c at Asahi linux-asahi
 * 030248d39b401c94695c9f7df2fed630d35120cd, plus the T8110 DART register layout
 * from drivers/iommu/apple-dart.c at the same commit and m1n1 src/dart.c.  Only
 * register numbers, field positions and computed values are reproduced; see
 * LICENSES.md.  The low-level ADMAC register arithmetic already lives in
 * AppleAdmacCore.h and is used from here rather than duplicated.
 *
 * ==========================================================================
 *                       WHY THIS FILE IS SAFETY CODE
 * ==========================================================================
 * The bytes this ring hands to AppleMcaSafetySubmitSenseBlock() are the input
 * to the voice-coil thermal model.  A ring that mis-reports where a completed
 * period landed feeds the model a window of some other buffer, and a thermal
 * model reading the wrong memory is indistinguishable from no protection.
 * Everything here is therefore bounds-checked twice: once when a descriptor is
 * built, and again when a completed period's offset is handed out.
 *
 * The second reason is bigger.  ADMAC is a bus master.  With the SIO DART left
 * in bypass it can write anywhere in physical memory, and a descriptor built
 * from a wrong address is a silent corruption of unrelated kernel memory.  This
 * driver therefore refuses to start a channel unless it has installed its own
 * translating SID-2 domain, so the worst a wrong descriptor can do is take a
 * DART fault.
 *
 * ==========================================================================
 *                        RX ONLY -- A HARD INVARIANT
 * ==========================================================================
 * ADMAC channel direction is hardwired by parity: even channels are
 * MEM_TO_DEV, odd channels are DEV_TO_MEM.  Every ring this file will build is
 * rejected unless its channel is odd.  Starting an even channel on MCA cluster
 * 0 would drive the six speaker amplifiers, which this driver must never do.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "AppleAdmacCore.h"

/* ======================================================================== */
/*  SIO DART, stream 2 (the audio ADMAC's IOMMU stream)                     */
/* ======================================================================== */

/*
 * VERIFIED: t602x-dieX.dtsi:259-267 declares
 *   sio_dart: iommu@39b008000, "apple,t6020-dart", "apple,t8110-dart",
 *             0x4000 long, AIC 1231, power-domains = <&ps_sio>
 * and t602x-die0.dtsi:897 gives the audio ADMAC `iommus = <&sio_dart 2>`.
 * So the ADMAC's DMA addresses are SIO-DART SID-2 IOVAs.
 */
#define NTASI_MCA_DART_SID_ADMAC 2u

#define NTASI_MCA_DART_PARAMS1_OFFSET 0x0000u
#define NTASI_MCA_DART_PARAMS2_OFFSET 0x0004u
#define NTASI_MCA_DART_PARAMS3_OFFSET 0x0008u
#define NTASI_MCA_DART_PARAMS4_OFFSET 0x000Cu
#define NTASI_MCA_DART_PARAMS1_LOG2_PAGE_SIZE_MASK  0x0F000000u
#define NTASI_MCA_DART_PARAMS1_LOG2_PAGE_SIZE_SHIFT 24u
#define NTASI_MCA_DART_PARAMS4_SID_COUNT_MASK 0x000001FFu

#define NTASI_MCA_DART_TLB_COMMAND_OFFSET 0x0080u
#define NTASI_MCA_DART_TLB_COMMAND_BUSY   0x80000000u
#define NTASI_MCA_DART_TLB_OP_FLUSH_SID   1u
#define NTASI_MCA_DART_TLB_OP_SHIFT       8u

#define NTASI_MCA_DART_PROTECT_OFFSET  0x0200u
#define NTASI_MCA_DART_PROTECT_TCR_TTBR 0x00000001u

#define NTASI_MCA_DART_STREAM_ENABLE_OFFSET  0x0C00u
#define NTASI_MCA_DART_STREAM_DISABLE_OFFSET 0x0C20u

#define NTASI_MCA_DART_TCR_BASE_OFFSET  0x1000u
#define NTASI_MCA_DART_TCR_STRIDE       0x0004u
#define NTASI_MCA_DART_TCR_TRANSLATE_ENABLE 0x00000001u
#define NTASI_MCA_DART_TCR_BYPASS_DART      0x00000002u
#define NTASI_MCA_DART_TCR_BYPASS_DAPF      0x00000004u

#define NTASI_MCA_DART_TTBR_BASE_OFFSET 0x1400u
#define NTASI_MCA_DART_TTBR_STRIDE      0x0004u
#define NTASI_MCA_DART_TTBR_ADDRESS_MASK 0x3FFFFFFCu
#define NTASI_MCA_DART_TTBR_VALID        0x00000001u

#define NTASI_MCA_DART_PAGE_SHIFT 14u
#define NTASI_MCA_DART_PAGE_SIZE  (UINT64_C(1) << NTASI_MCA_DART_PAGE_SHIFT)

/*
 * The IOVA aperture this driver claims for its capture rings.
 *
 * One T8110 L2 table of 2048 entries spans 2048 * 16 KiB == 32 MiB, so the L1
 * index of an IOVA is iova >> 25.  0x40000000 >> 25 == 32, and the whole
 * aperture stays inside that one L1 slot.  The value is otherwise arbitrary --
 * the L1 table is ours and starts empty -- but it is deliberately NOT
 * 0x20000000, so an address that leaked between this driver and the wireless
 * DART client (AppleDartClientTableCore.h, L1[16]) would be obviously wrong
 * rather than plausibly right.
 */
#define NTASI_MCA_DMA_IOVA_BASE   UINT64_C(0x40000000)
#define NTASI_MCA_DMA_IOVA_LENGTH UINT64_C(0x02000000)

/* Register offsets for one SID.  `sid` is bounded by the caller's PARAMS4. */
uint32_t ntasi_mca_dart_tcr_offset(uint32_t sid);
uint32_t ntasi_mca_dart_ttbr_offset(uint32_t sid);
uint32_t ntasi_mca_dart_stream_bit(uint32_t sid);

/* TLB_CMD value that flushes exactly one stream. */
uint32_t ntasi_mca_dart_tlb_flush_value(uint32_t sid);

/* Encode a 16-KiB-aligned L1 physical address into a TTBR value.  Rejects a
 * misaligned or too-large address rather than truncating it. */
int ntasi_mca_dart_encode_ttbr(uint64_t l1_physical, uint32_t *out);

/* ======================================================================== */
/*  T6000 (J316s) legacy-register 16-KiB DART2 helpers                      */
/* ======================================================================== */

#define NTASI_MCA_T6000_DART_ERROR         0x0040u
#define NTASI_MCA_T6000_DART_LOCK          0x0060u
#define NTASI_MCA_T6000_DART_LOCKED        (1u << 15)
#define NTASI_MCA_T6000_DART_STRENON       0x00FCu
#define NTASI_MCA_T6000_DART_TCR_BASE      0x0100u
#define NTASI_MCA_T6000_DART_TTBR_BASE     0x0200u
#define NTASI_MCA_T6000_DART_TTBR_COUNT    4u
#define NTASI_MCA_T6000_DART_TRANSLATE     (1u << 7)
#define NTASI_MCA_T6000_DART_BYPASS_DART   (1u << 8)
#define NTASI_MCA_T6000_DART_BYPASS_DAPF   (1u << 12)
#define NTASI_MCA_T6000_DART_TTBR_VALID    (1u << 31)
#define NTASI_MCA_T6000_DART_TTBR_ADDR_MASK 0x7FFFFFFFu

enum ntasi_mca_t6000_dart_verdict {
    NTASI_MCA_T6000_DART_OK = 0,
    NTASI_MCA_T6000_DART_ERR_PAGE_SIZE = -1,
    NTASI_MCA_T6000_DART_ERR_LOCKED = -2,
    NTASI_MCA_T6000_DART_ERR_BUSY = -3
};

/*
 * On 16-KiB-granule dart,t6000 (m1n1 src/dart.c, AppleBcmDartClient.c):
 *   L2 = 2048 * 16 KiB = 32 MiB  (bits [24:14])
 *   L1 = 2048 * 32 MiB = 64 GiB  (bits [35:25])
 *   TTBR index = (iova >> 36) & 3 (each TTBR spans 64 GiB, NOT 1 GiB).
 * Thus NTASI_MCA_DMA_IOVA_BASE (0x40000000, 1 GiB) resolves through TTBR0 L1[32].
 */
uint32_t ntasi_mca_t6000_dart_ttbr_index(uint64_t iova);
uint32_t ntasi_mca_t6000_dart_l1_index(uint64_t iova);
int ntasi_mca_t6000_dart_encode_ttbr(uint64_t l1_physical, uint32_t *out);

/*
 * Validate one dart,t6000 bank before installing SID-2 translation.
 * Boot firmware (iBoot and Project Mu AppleDartIoMmuDxe) leaves unused streams
 * enabled in bypass mode (TCR = BYPASS_DART | BYPASS_DAPF, STRENON bit set,
 * TTBR[0..3] = 0).  Refuse only incompatible granule, CONFIG_LOCK, or an
 * active live translation (TRANSLATE set with any valid TTBR).
 */
int ntasi_mca_t6000_dart_validate_bank(uint32_t params1, uint32_t lock_reg,
                                       uint32_t tcr, const uint32_t ttbr[4],
                                       uint32_t *first_nonzero_ttbr);

/* ======================================================================== */
/*  The cyclic capture ring                                                 */
/* ======================================================================== */

enum ntasi_mca_dma_status {
    NTASI_MCA_DMA_OK = 0,
    NTASI_MCA_DMA_ERR_ARGUMENT = -1,
    NTASI_MCA_DMA_ERR_DIRECTION = -2, /* channel parity contradicts `playback` */
    NTASI_MCA_DMA_ERR_GEOMETRY = -3,  /* period/count/alignment unusable */
    NTASI_MCA_DMA_ERR_RANGE = -4,     /* would fall outside the ring buffer */
    NTASI_MCA_DMA_ERR_FULL = -5,      /* no descriptor slot available */
    NTASI_MCA_DMA_ERR_STATE = -6,     /* ring faulted or not started */
    NTASI_MCA_DMA_ERR_ACCOUNTING = -7 /* hardware reported more than we queued */
};

/*
 * Descriptor-ring depth is a hardware property: RING_WRITE_SLOT and
 * RING_READ_SLOT are two bits each, so at most four descriptors are ever
 * outstanding (apple-admac.c's admac_ring_noccupied_slots returns 4 on FULL).
 * The software ring may hold more periods than that; it just cannot have more
 * than four queued at once, and it always keeps one period unqueued so the
 * controller cannot wrap into the period software is reading.
 */
#define NTASI_MCA_DMA_MIN_PERIODS 2u
#define NTASI_MCA_DMA_MAX_PERIODS 8u
#define NTASI_MCA_DMA_MAX_QUEUED  NTASI_ADMAC_RING_DEPTH

struct ntasi_mca_ring_cfg {
    /*
     * ADMAC channel.  Odd for capture, even for render, and `playback` says
     * which the caller meant.
     *
     * The direction is a separate field rather than something derived from the
     * channel number because deriving it would make the check vacuous: an even
     * channel on MCA cluster 0 drives six amplifiers, and the point of the
     * check is that a caller building a capture ring cannot end up with one by
     * a typo in a channel index.  Stating the intent and comparing it against
     * the channel catches exactly that, and it is the only way this struct can
     * refuse a mismatch at all.
     */
    uint32_t channel;
    bool     playback;     /* true: MEM_TO_DEV, even channel required */
    uint64_t iova_base;    /* device-visible base of the ring buffer */
    uint32_t period_bytes; /* one descriptor's length */
    uint32_t periods;      /* [MIN_PERIODS, MAX_PERIODS] */
    uint32_t frame_bytes;  /* channels * bytes-per-sample, for frame maths */
};

struct ntasi_mca_ring {
    struct ntasi_mca_ring_cfg cfg;
    uint64_t buf_len;         /* period_bytes * periods */
    uint64_t submitted_pos;   /* modulo 2 * buf_len, exactly as Linux keeps it */
    uint64_t reclaimed_pos;   /* modulo 2 * buf_len */
    uint64_t periods_done;    /* monotonic count of completed periods */
    uint32_t queued;          /* descriptors believed to be in the hardware ring */
    bool     started;
    bool     faulted;
};

/*
 * Validate the geometry and zero the accounting.  Rejects:
 *   - a channel whose parity contradicts cfg->playback,
 *   - period_bytes of zero, not a multiple of 4, or not a multiple of
 *     frame_bytes (a partial frame would split a sense sample across periods),
 *   - a period count outside [MIN_PERIODS, MAX_PERIODS],
 *   - a buffer that would not fit inside NTASI_MCA_DMA_IOVA_LENGTH, or whose
 *     base is outside the aperture.
 */
int ntasi_mca_ring_init(struct ntasi_mca_ring *ring,
                        const struct ntasi_mca_ring_cfg *cfg);

/* Total ring size in bytes; 0 for an uninitialised ring. */
uint64_t ntasi_mca_ring_bytes(const struct ntasi_mca_ring *ring);

/* Mark the ring live (after the hardware channel has actually been started)
 * or dead.  Stopping resets the accounting so a restart is clean. */
void ntasi_mca_ring_set_started(struct ntasi_mca_ring *ring, bool started);

/* Latch a fault.  A faulted ring refuses every further submit and reclaim, so
 * a caller that ignores one error cannot keep feeding the thermal model. */
void ntasi_mca_ring_fault(struct ntasi_mca_ring *ring);

/*
 * Build the next cyclic descriptor.
 *
 * `desc_ring_value` is a fresh read of REG_DESC_RING(ch); the call is refused
 * with NTASI_MCA_DMA_ERR_FULL when the hardware ring reports FULL or when this
 * ring already believes NTASI_MCA_DMA_MAX_QUEUED descriptors are outstanding.
 * On success the four words to push to REG_DESC_WRITE(ch) are in `out_words`
 * and the ring's submitted position has advanced.
 *
 * The returned address is checked to lie wholly inside
 * [iova_base, iova_base + buf_len) before it is emitted.  Linux only
 * WARN_ON_ONCE()s the equivalent condition.
 */
int ntasi_mca_ring_submit(struct ntasi_mca_ring *ring, uint32_t desc_ring_value,
                          uint64_t *out_addr, uint32_t out_words[4]);

/*
 * Account for `nreports` reports drained from REG_REPORT_READ(ch).
 *
 * On success `*out_first_offset` is the byte offset within the ring buffer of
 * the first newly-completed period; the k-th is
 * (first_offset + k * period_bytes) % buf_len, which
 * ntasi_mca_ring_completed_offset() computes with bounds checks.
 *
 * More reports than descriptors queued is an accounting break, not a rounding
 * error: it means the driver's model of the hardware is wrong.  It faults the
 * ring and returns NTASI_MCA_DMA_ERR_ACCOUNTING.
 */
int ntasi_mca_ring_reclaim(struct ntasi_mca_ring *ring, uint32_t nreports,
                           uint64_t *out_first_offset);

/* Offset of the k-th of `nreports` periods that started at `first_offset`.
 * Returns ERR_RANGE if the result plus one period would leave the buffer. */
int ntasi_mca_ring_completed_offset(const struct ntasi_mca_ring *ring,
                                    uint64_t first_offset, uint32_t k,
                                    uint64_t *out_offset);

/* Frames in one period.  Zero frame_bytes yields 0. */
uint32_t ntasi_mca_ring_period_frames(const struct ntasi_mca_ring *ring);

/*
 * Where the hardware has filled up to, from the two-sample residue protocol
 * (apple-admac.c's admac_cyclic_read_residue).  Diagnostics only: the driver
 * consumes whole periods via the report ring, not partial ones.  Returns the
 * byte offset within the ring buffer.
 */
int ntasi_mca_ring_hw_position(const struct ntasi_mca_ring *ring, uint32_t ring1,
                               uint32_t residue1, uint32_t ring2, uint32_t residue2,
                               uint64_t *out_offset);

#endif /* NTASI_APPLE_MCA_DMA_CORE_H */
