/* SPDX-License-Identifier: MIT */
/*
 * The polled ADMAC cyclic capture ring and the SIO-DART SID-2 register
 * arithmetic.  See AppleMcaDmaCore.h for provenance and for why the bounds
 * checks in here are safety code rather than defensive habit.
 */

#include "AppleMcaDmaCore.h"

/* ============================================================ SIO DART == */

uint32_t ntasi_mca_dart_tcr_offset(uint32_t sid)
{
    return NTASI_MCA_DART_TCR_BASE_OFFSET + sid * NTASI_MCA_DART_TCR_STRIDE;
}

uint32_t ntasi_mca_dart_ttbr_offset(uint32_t sid)
{
    return NTASI_MCA_DART_TTBR_BASE_OFFSET + sid * NTASI_MCA_DART_TTBR_STRIDE;
}

uint32_t ntasi_mca_dart_stream_bit(uint32_t sid)
{
    return (sid < 32u) ? (1u << sid) : 0u;
}

uint32_t ntasi_mca_dart_tlb_flush_value(uint32_t sid)
{
    return (NTASI_MCA_DART_TLB_OP_FLUSH_SID << NTASI_MCA_DART_TLB_OP_SHIFT) |
           (sid & 0xFFu);
}

int ntasi_mca_dart_encode_ttbr(uint64_t l1_physical, uint32_t *out)
{
    uint64_t shifted;

    if (out == NULL) {
        return NTASI_MCA_DMA_ERR_ARGUMENT;
    }
    if ((l1_physical & (NTASI_MCA_DART_PAGE_SIZE - 1u)) != 0u) {
        return NTASI_MCA_DMA_ERR_GEOMETRY;
    }

    /*
     * On T8110 DART (sio_dart on T6020/T6030), the TTBR holds the 16-KiB page
     * frame number (paddr >> 14) in bits [29:2], matching
     * ntasi_dart_t8110_domain_encode_ttbr() and Linux's DART_T8110_TTBR_SHIFT.
     * That covers the full 42-bit physical address space [0, 2^42), including
     * Apple Silicon DRAM above 0x100_0000_0000.
     */
    shifted = (l1_physical >> NTASI_MCA_DART_PAGE_SHIFT) << 2;
    if ((shifted & ~(uint64_t)NTASI_MCA_DART_TTBR_ADDRESS_MASK) != 0u) {
        return NTASI_MCA_DMA_ERR_RANGE;
    }

    *out = (uint32_t)shifted | NTASI_MCA_DART_TTBR_VALID;
    return NTASI_MCA_DMA_OK;
}

uint32_t ntasi_mca_t6000_dart_ttbr_index(uint64_t iova)
{
    return (uint32_t)((iova >> 36) & 0x3u);
}

uint32_t ntasi_mca_t6000_dart_l1_index(uint64_t iova)
{
    return (uint32_t)((iova >> 25) & 0x7FFu);
}

int ntasi_mca_t6000_dart_encode_ttbr(uint64_t l1_physical, uint32_t *out)
{
    uint64_t shifted;

    if (out == NULL) {
        return NTASI_MCA_DMA_ERR_ARGUMENT;
    }
    if ((l1_physical & (NTASI_MCA_DART_PAGE_SIZE - 1u)) != 0u) {
        return NTASI_MCA_DMA_ERR_GEOMETRY;
    }
    shifted = l1_physical >> 12;
    if ((shifted & ~(uint64_t)NTASI_MCA_T6000_DART_TTBR_ADDR_MASK) != 0u) {
        return NTASI_MCA_DMA_ERR_RANGE;
    }
    *out = (uint32_t)shifted | NTASI_MCA_T6000_DART_TTBR_VALID;
    return NTASI_MCA_DMA_OK;
}

int ntasi_mca_t6000_dart_validate_bank(uint32_t params1, uint32_t lock_reg,
                                       uint32_t tcr, const uint32_t ttbr[4],
                                       uint32_t *first_nonzero_ttbr)
{
    uint32_t page_shift;
    bool has_valid_ttbr = false;
    uint32_t first_nz = 0u;
    uint32_t i;

    if (ttbr != NULL) {
        for (i = 0u; i < NTASI_MCA_T6000_DART_TTBR_COUNT; i++) {
            if (first_nz == 0u && ttbr[i] != 0u) {
                first_nz = ttbr[i];
            }
            if ((ttbr[i] & NTASI_MCA_T6000_DART_TTBR_VALID) != 0u) {
                has_valid_ttbr = true;
            }
        }
    }
    if (first_nonzero_ttbr != NULL) {
        *first_nonzero_ttbr = first_nz;
    }

    page_shift = (params1 & NTASI_MCA_DART_PARAMS1_LOG2_PAGE_SIZE_MASK) >>
                 NTASI_MCA_DART_PARAMS1_LOG2_PAGE_SIZE_SHIFT;
    if (page_shift != NTASI_MCA_DART_PAGE_SHIFT) {
        return NTASI_MCA_T6000_DART_ERR_PAGE_SIZE;
    }
    if ((lock_reg & NTASI_MCA_T6000_DART_LOCKED) != 0u) {
        return NTASI_MCA_T6000_DART_ERR_LOCKED;
    }
    if (ttbr == NULL) {
        return NTASI_MCA_T6000_DART_ERR_BUSY;
    }
    if ((tcr & NTASI_MCA_T6000_DART_TRANSLATE) != 0u && has_valid_ttbr) {
        return NTASI_MCA_T6000_DART_ERR_BUSY;
    }
    return NTASI_MCA_T6000_DART_OK;
}

/* ========================================================= the ring ==== */

static void ntasi_mca_ring_reset_accounting(struct ntasi_mca_ring *ring)
{
    ring->submitted_pos = 0;
    ring->reclaimed_pos = 0;
    ring->periods_done = 0;
    ring->queued = 0;
}

int ntasi_mca_ring_init(struct ntasi_mca_ring *ring,
                        const struct ntasi_mca_ring_cfg *cfg)
{
    uint64_t buf_len;

    if (ring == NULL || cfg == NULL) {
        return NTASI_MCA_DMA_ERR_ARGUMENT;
    }

    /*
     * Direction first, and before anything else can be believed: an even
     * channel is MEM_TO_DEV, and on MCA cluster 0 that is the six amplifiers.
     * The caller states which direction it is building and the channel has to
     * agree, so a capture ring can never come out of a mistyped channel index
     * pointed at the transmit side.
     */
    {
        enum ntasi_admac_direction want = cfg->playback ? NTASI_ADMAC_MEM_TO_DEV
                                                        : NTASI_ADMAC_DEV_TO_MEM;

        if (ntasi_admac_chan_direction(cfg->channel) != want) {
            return NTASI_MCA_DMA_ERR_DIRECTION;
        }
    }
    if (cfg->channel >= NTASI_ADMAC_T6020_CHANNELS) {
        return NTASI_MCA_DMA_ERR_ARGUMENT;
    }

    if (cfg->periods < NTASI_MCA_DMA_MIN_PERIODS ||
        cfg->periods > NTASI_MCA_DMA_MAX_PERIODS) {
        return NTASI_MCA_DMA_ERR_GEOMETRY;
    }
    if (cfg->period_bytes == 0u || (cfg->period_bytes % 4u) != 0u) {
        return NTASI_MCA_DMA_ERR_GEOMETRY;
    }
    if (cfg->frame_bytes == 0u || (cfg->period_bytes % cfg->frame_bytes) != 0u) {
        /* A period that ends mid-frame would split an I/V sense sample pair
         * across two model blocks. */
        return NTASI_MCA_DMA_ERR_GEOMETRY;
    }

    buf_len = (uint64_t)cfg->period_bytes * (uint64_t)cfg->periods;

    if (cfg->iova_base < NTASI_MCA_DMA_IOVA_BASE) {
        return NTASI_MCA_DMA_ERR_RANGE;
    }
    if (cfg->iova_base - NTASI_MCA_DMA_IOVA_BASE > NTASI_MCA_DMA_IOVA_LENGTH ||
        buf_len > NTASI_MCA_DMA_IOVA_LENGTH ||
        (cfg->iova_base - NTASI_MCA_DMA_IOVA_BASE) + buf_len >
            NTASI_MCA_DMA_IOVA_LENGTH) {
        return NTASI_MCA_DMA_ERR_RANGE;
    }

    ring->cfg = *cfg;
    ring->buf_len = buf_len;
    ring->started = false;
    ring->faulted = false;
    ntasi_mca_ring_reset_accounting(ring);
    return NTASI_MCA_DMA_OK;
}

uint64_t ntasi_mca_ring_bytes(const struct ntasi_mca_ring *ring)
{
    return (ring != NULL) ? ring->buf_len : 0u;
}

void ntasi_mca_ring_set_started(struct ntasi_mca_ring *ring, bool started)
{
    if (ring == NULL) {
        return;
    }
    ring->started = started;
    if (!started) {
        ntasi_mca_ring_reset_accounting(ring);
    }
}

void ntasi_mca_ring_fault(struct ntasi_mca_ring *ring)
{
    if (ring != NULL) {
        ring->faulted = true;
    }
}

int ntasi_mca_ring_submit(struct ntasi_mca_ring *ring, uint32_t desc_ring_value,
                          uint64_t *out_addr, uint32_t out_words[4])
{
    uint64_t addr = 0;
    uint64_t next_pos = 0;
    int rc;

    if (ring == NULL || out_addr == NULL || out_words == NULL) {
        return NTASI_MCA_DMA_ERR_ARGUMENT;
    }
    if (ring->faulted || ring->buf_len == 0u) {
        return NTASI_MCA_DMA_ERR_STATE;
    }
    if ((desc_ring_value & NTASI_ADMAC_RING_FULL) != 0u) {
        return NTASI_MCA_DMA_ERR_FULL;
    }
    /*
     * At most `periods - 1` descriptors are ever outstanding, so one period is
     * always owned by software.  Linux does not need this: ALSA consumes the
     * ring in place and tracks a pointer.  This driver COPIES a completed
     * period out, and if every period were queued the controller could wrap
     * into the one being copied -- which for the sense stream would hand the
     * thermal model half of one block and half of another.
     */
    if (ring->queued >= NTASI_MCA_DMA_MAX_QUEUED ||
        ring->queued + 1u >= ring->cfg.periods) {
        return NTASI_MCA_DMA_ERR_FULL;
    }

    rc = ntasi_admac_cyclic_next_desc(ring->cfg.iova_base, ring->buf_len,
                                      ring->cfg.period_bytes, ring->submitted_pos,
                                      &addr, &next_pos);
    if (rc != NTASI_ADMAC_OK) {
        ring->faulted = true;
        return NTASI_MCA_DMA_ERR_RANGE;
    }

    /*
     * Re-derive the bound instead of trusting the helper.  This is the last
     * place before an address reaches a bus master, and the cost of the check
     * is two comparisons.
     */
    if (addr < ring->cfg.iova_base ||
        addr - ring->cfg.iova_base > ring->buf_len ||
        (addr - ring->cfg.iova_base) + ring->cfg.period_bytes > ring->buf_len) {
        ring->faulted = true;
        return NTASI_MCA_DMA_ERR_RANGE;
    }

    ntasi_admac_desc_words(addr, ring->cfg.period_bytes, NTASI_ADMAC_FLAG_DESC_NOTIFY,
                           out_words);
    ring->submitted_pos = next_pos;
    ring->queued++;
    *out_addr = addr;
    return NTASI_MCA_DMA_OK;
}

int ntasi_mca_ring_reclaim(struct ntasi_mca_ring *ring, uint32_t nreports,
                           uint64_t *out_first_offset)
{
    uint64_t first;

    if (ring == NULL || out_first_offset == NULL) {
        return NTASI_MCA_DMA_ERR_ARGUMENT;
    }
    if (ring->faulted || ring->buf_len == 0u) {
        return NTASI_MCA_DMA_ERR_STATE;
    }

    if (nreports == 0u) {
        *out_first_offset = ring->reclaimed_pos % ring->buf_len;
        return NTASI_MCA_DMA_OK;
    }
    if (nreports > ring->queued) {
        /*
         * The hardware completed descriptors we do not believe we queued.  Do
         * not guess which bytes are valid; stop.
         */
        ring->faulted = true;
        return NTASI_MCA_DMA_ERR_ACCOUNTING;
    }

    first = ring->reclaimed_pos % ring->buf_len;

    ring->reclaimed_pos += (uint64_t)ring->cfg.period_bytes * (uint64_t)nreports;
    ring->reclaimed_pos %= 2u * ring->buf_len;
    ring->periods_done += nreports;
    ring->queued -= nreports;

    *out_first_offset = first;
    return NTASI_MCA_DMA_OK;
}

int ntasi_mca_ring_completed_offset(const struct ntasi_mca_ring *ring,
                                    uint64_t first_offset, uint32_t k,
                                    uint64_t *out_offset)
{
    uint64_t offset;

    if (ring == NULL || out_offset == NULL || ring->buf_len == 0u) {
        return NTASI_MCA_DMA_ERR_ARGUMENT;
    }
    if (first_offset >= ring->buf_len) {
        return NTASI_MCA_DMA_ERR_RANGE;
    }

    offset = (first_offset + (uint64_t)ring->cfg.period_bytes * (uint64_t)k) %
             ring->buf_len;
    if (offset + ring->cfg.period_bytes > ring->buf_len) {
        /* Only reachable if buf_len is not a whole number of periods, which
         * ntasi_mca_ring_init() forbids.  Refuse anyway. */
        return NTASI_MCA_DMA_ERR_RANGE;
    }

    *out_offset = offset;
    return NTASI_MCA_DMA_OK;
}

uint32_t ntasi_mca_ring_period_frames(const struct ntasi_mca_ring *ring)
{
    if (ring == NULL || ring->cfg.frame_bytes == 0u) {
        return 0u;
    }
    return ring->cfg.period_bytes / ring->cfg.frame_bytes;
}

int ntasi_mca_ring_hw_position(const struct ntasi_mca_ring *ring, uint32_t ring1,
                               uint32_t residue1, uint32_t ring2, uint32_t residue2,
                               uint64_t *out_offset)
{
    uint32_t nreports;
    uint64_t pos;

    if (ring == NULL || out_offset == NULL || ring->buf_len == 0u) {
        return NTASI_MCA_DMA_ERR_ARGUMENT;
    }

    nreports = ntasi_admac_residue_nreports(ring1, residue1, ring2, residue2);

    /*
     * apple-admac.c computes
     *   pos = reclaimed_pos + period_len * (nreports + 1) - residue2
     * and reports buf_len - pos % buf_len as the dmaengine residue.  We want
     * the filled position rather than the remaining count, so stop at
     * pos % buf_len.  residue2 can exceed the accumulated term only if the
     * hardware and our accounting have diverged, which we report rather than
     * underflow.
     */
    pos = ring->reclaimed_pos +
          (uint64_t)ring->cfg.period_bytes * ((uint64_t)nreports + 1u);
    if (pos < (uint64_t)residue2) {
        return NTASI_MCA_DMA_ERR_ACCOUNTING;
    }
    pos -= (uint64_t)residue2;

    *out_offset = pos % ring->buf_len;
    return NTASI_MCA_DMA_OK;
}
