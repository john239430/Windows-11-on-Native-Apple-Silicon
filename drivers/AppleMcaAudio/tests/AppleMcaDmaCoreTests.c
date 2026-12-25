/* SPDX-License-Identifier: MIT */
/*
 * Host tests for AppleMcaDmaCore.
 *
 * Two families of test matter more than the rest:
 *
 *   - the ring must never hand out an address or an offset that leaves the
 *     buffer, because that address goes to a bus master and that offset picks
 *     the bytes the voice-coil thermal model reads;
 *   - the ring must refuse an even ADMAC channel, because an even channel on
 *     MCA cluster 0 is the six speaker amplifiers.
 *
 * The SID-2 register arithmetic is cross-checked against the SID-1 constants
 * AppleDart already ships, so the two drivers cannot drift apart on what a
 * T8110 register map is.
 */

#include <stdio.h>
#include <string.h>

#include "../AppleMcaDmaCore.h"
#include "../../AppleDart/AppleDartT8110DomainCore.h"

static int failures;

#define check(cond)                                                                      \
    do {                                                                                 \
        if (!(cond)) {                                                                    \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                        \
            failures++;                                                                   \
        }                                                                                 \
    } while (0)

/* ---------------------------------------------------------- SIO DART ---- */

static void test_dart_offsets_agree_with_the_shipped_sid1_constants(void)
{
    /*
     * AppleDart.sys owns SID 1 (the wireless DART) and hard-codes its offsets.
     * If this file's per-SID arithmetic did not reproduce them exactly, one of
     * the two is wrong about the T8110 register map.
     */
    check(ntasi_mca_dart_tcr_offset(1u) == NTASI_DART_T8110_TCR_SID1_OFFSET);
    check(ntasi_mca_dart_ttbr_offset(1u) == NTASI_DART_T8110_TTBR_SID1_OFFSET);
    check(ntasi_mca_dart_stream_bit(1u) == NTASI_DART_T8110_STREAM_SID1_MASK);
    check(ntasi_mca_dart_tlb_flush_value(1u) ==
          NTASI_DART_T8110_TLB_COMMAND_FLUSH_SID1);

    check(NTASI_MCA_DART_TCR_BASE_OFFSET == NTASI_DART_T8110_TCR_BASE_OFFSET);
    check(NTASI_MCA_DART_TTBR_BASE_OFFSET == NTASI_DART_T8110_TTBR_BASE_OFFSET);
    check(NTASI_MCA_DART_TLB_COMMAND_OFFSET == NTASI_DART_T8110_TLB_COMMAND_OFFSET);
    check(NTASI_MCA_DART_PROTECT_OFFSET == NTASI_DART_T8110_PROTECT_OFFSET);
    check(NTASI_MCA_DART_TTBR_ADDRESS_MASK == NTASI_DART_T8110_TTBR_ADDRESS_MASK);
    check(NTASI_MCA_DART_PAGE_SHIFT == NTASI_DART_T8110_PAGE_SHIFT);

    /* And the stream we actually own is 2: the ADMAC's `iommus = <&sio_dart 2>`. */
    check(NTASI_MCA_DART_SID_ADMAC == 2u);
    check(ntasi_mca_dart_tcr_offset(2u) == 0x1008u);
    check(ntasi_mca_dart_ttbr_offset(2u) == 0x1408u);
    check(ntasi_mca_dart_stream_bit(2u) == 0x4u);
    check(ntasi_mca_dart_tlb_flush_value(2u) == 0x0102u);
}

static void test_ttbr_encoding(void)
{
    uint32_t ttbr = 0;

    /*
     * On T8110 DART, the TTBR field holds (paddr >> 14) << 2 in bits [29:2],
     * covering the full 42-bit physical address space [0, 2^42), including
     * Apple Silicon DRAM above 0x100_0000_0000.  Addresses at or above 2^42
     * must be rejected rather than truncated.
     */
    check(ntasi_mca_dart_encode_ttbr(0x0000040000000000ull, &ttbr) ==
          NTASI_MCA_DMA_ERR_RANGE);
    check(ntasi_mca_dart_encode_ttbr(0x0000010000000000ull, &ttbr) == NTASI_MCA_DMA_OK);
    check((ttbr & NTASI_MCA_DART_TTBR_VALID) != 0u);
    check((ttbr & NTASI_MCA_DART_TTBR_ADDRESS_MASK) ==
          (uint32_t)((0x0000010000000000ull >> 14) << 2));
    check(ntasi_mca_dart_encode_ttbr(0x0000000800000000ull, &ttbr) == NTASI_MCA_DMA_OK);
    check(ntasi_mca_dart_encode_ttbr(0x800000ull, &ttbr) == NTASI_MCA_DMA_OK);
    check((ttbr & NTASI_MCA_DART_TTBR_VALID) != 0u);
    check((ttbr & NTASI_MCA_DART_TTBR_ADDRESS_MASK) == ((0x800000u >> 14) << 2));

    /* Misalignment is refused, not rounded: a table pointer that is off by a
     * page points at somebody else's memory. */
    check(ntasi_mca_dart_encode_ttbr(0x800001ull, &ttbr) == NTASI_MCA_DMA_ERR_GEOMETRY);
    check(ntasi_mca_dart_encode_ttbr(0x804000ull, &ttbr) == NTASI_MCA_DMA_OK);
    check(ntasi_mca_dart_encode_ttbr(0x802000ull, &ttbr) == NTASI_MCA_DMA_ERR_GEOMETRY);
    check(ntasi_mca_dart_encode_ttbr(0x800000ull, NULL) == NTASI_MCA_DMA_ERR_ARGUMENT);
}

static void test_iova_window_fits_one_l2_table(void)
{
    /*
     * One 16-KiB L2 table of 2048 entries spans 32 MiB, and the L1 index of an
     * IOVA is iova >> 25.  The aperture must not straddle two L1 slots or the
     * driver would need a second L2 table it does not allocate.
     */
    check(NTASI_MCA_DMA_IOVA_LENGTH == (2048ull * 16384ull));
    check((NTASI_MCA_DMA_IOVA_BASE >> 25) ==
          ((NTASI_MCA_DMA_IOVA_BASE + NTASI_MCA_DMA_IOVA_LENGTH - 1u) >> 25));
    check((NTASI_MCA_DMA_IOVA_BASE % NTASI_MCA_DMA_IOVA_LENGTH) == 0u);
    /* Deliberately not the wireless client's 0x20000000 window. */
    check(NTASI_MCA_DMA_IOVA_BASE != 0x20000000ull);
}

/* -------------------------------------------------------------- ring ---- */

static void init_sense_cfg(struct ntasi_mca_ring_cfg *cfg)
{
    memset(cfg, 0, sizeof(*cfg));
    cfg->channel = 1u;                       /* cluster 0 RXA */
    cfg->iova_base = NTASI_MCA_DMA_IOVA_BASE;
    cfg->frame_bytes = 12u * 2u;             /* 12 channels of int16 */
    cfg->period_bytes = 4096u * cfg->frame_bytes;
    cfg->periods = 4u;
}

static void test_init_rejects_playback_channels(void)
{
    struct ntasi_mca_ring ring;
    struct ntasi_mca_ring_cfg cfg;

    init_sense_cfg(&cfg);

    /*
     * THE test.  Channel 0 is cluster 0's MEM_TO_DEV channel: the six
     * amplifiers.  A ring configured for capture may never end up on it, and
     * the ring is the only thing that builds descriptors, so refusing here is
     * a real gate.  Since the render path exists, the gate is `playback`
     * disagreeing with the channel's parity rather than the parity alone --
     * which is the stronger check of the two, because it also catches a render
     * config pointed at a capture channel.
     */
    cfg.channel = 0u;
    check(ntasi_mca_ring_init(&ring, &cfg) == NTASI_MCA_DMA_ERR_DIRECTION);
    cfg.channel = 4u;
    check(ntasi_mca_ring_init(&ring, &cfg) == NTASI_MCA_DMA_ERR_DIRECTION);
    cfg.channel = 8u;
    check(ntasi_mca_ring_init(&ring, &cfg) == NTASI_MCA_DMA_ERR_DIRECTION);

    /* The two channels this driver really uses are both odd. */
    cfg.channel = 1u;
    check(ntasi_mca_ring_init(&ring, &cfg) == NTASI_MCA_DMA_OK);
    cfg.channel = 11u;
    cfg.frame_bytes = 4u;
    cfg.period_bytes = 1024u * 4u;
    check(ntasi_mca_ring_init(&ring, &cfg) == NTASI_MCA_DMA_OK);

    /* A channel the controller does not have. */
    cfg.channel = 17u;
    check(ntasi_mca_ring_init(&ring, &cfg) == NTASI_MCA_DMA_ERR_ARGUMENT);
}

static void test_init_direction_is_symmetric(void)
{
    struct ntasi_mca_ring ring;
    struct ntasi_mca_ring_cfg cfg;

    init_sense_cfg(&cfg);
    cfg.playback = true;
    cfg.frame_bytes = 6u * 4u; /* six amplifier slots of int32 */
    cfg.period_bytes = 512u * cfg.frame_bytes;

    /* Channel 0 is cluster 0's transmit channel and is now legal -- but only
     * because the caller said so. */
    cfg.channel = 0u;
    check(ntasi_mca_ring_init(&ring, &cfg) == NTASI_MCA_DMA_OK);

    /* And the mirror image: a render config on a capture channel is refused
     * just as firmly.  This half did not exist before there was a render path
     * and is the reason the direction is a field rather than a derivation. */
    cfg.channel = 1u;
    check(ntasi_mca_ring_init(&ring, &cfg) == NTASI_MCA_DMA_ERR_DIRECTION);
    cfg.channel = 11u;
    check(ntasi_mca_ring_init(&ring, &cfg) == NTASI_MCA_DMA_ERR_DIRECTION);

    /* A zeroed cfg means capture, so a struct that arrived by memset can never
     * accidentally describe the amplifiers. */
    cfg.playback = false;
    cfg.channel = 0u;
    check(ntasi_mca_ring_init(&ring, &cfg) == NTASI_MCA_DMA_ERR_DIRECTION);
}

static void test_init_geometry_checks(void)
{
    struct ntasi_mca_ring ring;
    struct ntasi_mca_ring_cfg cfg;

    init_sense_cfg(&cfg);
    check(ntasi_mca_ring_init(&ring, &cfg) == NTASI_MCA_DMA_OK);
    check(ntasi_mca_ring_bytes(&ring) == 4096ull * 24ull * 4ull);
    check(ntasi_mca_ring_period_frames(&ring) == 4096u);

    /* A period that is not a whole number of frames would split an I/V sample
     * pair across two model blocks. */
    init_sense_cfg(&cfg);
    cfg.period_bytes = 4096u * 24u + 4u;
    check(ntasi_mca_ring_init(&ring, &cfg) == NTASI_MCA_DMA_ERR_GEOMETRY);

    init_sense_cfg(&cfg);
    cfg.period_bytes = 0u;
    check(ntasi_mca_ring_init(&ring, &cfg) == NTASI_MCA_DMA_ERR_GEOMETRY);

    init_sense_cfg(&cfg);
    cfg.periods = 1u;
    check(ntasi_mca_ring_init(&ring, &cfg) == NTASI_MCA_DMA_ERR_GEOMETRY);
    cfg.periods = NTASI_MCA_DMA_MAX_PERIODS + 1u;
    check(ntasi_mca_ring_init(&ring, &cfg) == NTASI_MCA_DMA_ERR_GEOMETRY);

    /* Outside the aperture the driver actually maps. */
    init_sense_cfg(&cfg);
    cfg.iova_base = NTASI_MCA_DMA_IOVA_BASE - 0x4000ull;
    check(ntasi_mca_ring_init(&ring, &cfg) == NTASI_MCA_DMA_ERR_RANGE);
    cfg.iova_base = NTASI_MCA_DMA_IOVA_BASE + NTASI_MCA_DMA_IOVA_LENGTH - 0x1000ull;
    check(ntasi_mca_ring_init(&ring, &cfg) == NTASI_MCA_DMA_ERR_RANGE);

    check(ntasi_mca_ring_init(NULL, &cfg) == NTASI_MCA_DMA_ERR_ARGUMENT);
    check(ntasi_mca_ring_init(&ring, NULL) == NTASI_MCA_DMA_ERR_ARGUMENT);
}

static void test_submit_walks_the_buffer_and_stays_inside_it(void)
{
    struct ntasi_mca_ring ring;
    struct ntasi_mca_ring_cfg cfg;
    uint64_t addr = 0;
    uint32_t words[4];
    uint64_t first = 0;
    uint32_t i;

    init_sense_cfg(&cfg);
    check(ntasi_mca_ring_init(&ring, &cfg) == NTASI_MCA_DMA_OK);
    ntasi_mca_ring_set_started(&ring, true);

    /*
     * With four periods, three descriptors may be outstanding: the ring always
     * keeps one period unqueued so the controller cannot wrap into the period
     * software is copying out.
     */
    for (i = 0; i < 3u; i++) {
        check(ntasi_mca_ring_submit(&ring, 0u, &addr, words) == NTASI_MCA_DMA_OK);
        check(addr == cfg.iova_base + (uint64_t)i * cfg.period_bytes);
        check(words[0] == (uint32_t)(addr & 0xFFFFFFFFu));
        check(words[1] == (uint32_t)(addr >> 32));
        check(words[2] == cfg.period_bytes);
        check(words[3] == NTASI_ADMAC_FLAG_DESC_NOTIFY);
        /* Every descriptor lies wholly inside the ring buffer. */
        check(addr >= cfg.iova_base);
        check(addr + cfg.period_bytes <= cfg.iova_base + ntasi_mca_ring_bytes(&ring));
    }
    check(ntasi_mca_ring_submit(&ring, 0u, &addr, words) == NTASI_MCA_DMA_ERR_FULL);

    /* The hardware saying FULL is respected even when we think there is room. */
    check(ntasi_mca_ring_reclaim(&ring, 2u, &first) == NTASI_MCA_DMA_OK);
    check(first == 0u);
    check(ntasi_mca_ring_submit(&ring, NTASI_ADMAC_RING_FULL, &addr, words) ==
          NTASI_MCA_DMA_ERR_FULL);

    /* After reclaiming two, two more may be queued and they wrap. */
    check(ntasi_mca_ring_submit(&ring, 0u, &addr, words) == NTASI_MCA_DMA_OK);
    check(addr == cfg.iova_base + 3ull * cfg.period_bytes);
    check(ntasi_mca_ring_submit(&ring, 0u, &addr, words) == NTASI_MCA_DMA_OK);
    check(addr == cfg.iova_base + 0u); /* wrapped back to the start */
    check(ntasi_mca_ring_submit(&ring, 0u, &addr, words) == NTASI_MCA_DMA_ERR_FULL);
}

static void test_reclaim_accounting(void)
{
    struct ntasi_mca_ring ring;
    struct ntasi_mca_ring_cfg cfg;
    uint64_t addr = 0;
    uint32_t words[4];
    uint64_t first = 0;
    uint64_t offset = 0;
    uint32_t i;

    init_sense_cfg(&cfg);
    check(ntasi_mca_ring_init(&ring, &cfg) == NTASI_MCA_DMA_OK);
    ntasi_mca_ring_set_started(&ring, true);
    for (i = 0; i < 3u; i++) {
        check(ntasi_mca_ring_submit(&ring, 0u, &addr, words) == NTASI_MCA_DMA_OK);
    }

    check(ntasi_mca_ring_reclaim(&ring, 0u, &first) == NTASI_MCA_DMA_OK);
    check(first == 0u);

    check(ntasi_mca_ring_reclaim(&ring, 3u, &first) == NTASI_MCA_DMA_OK);
    check(first == 0u);
    check(ring.periods_done == 3u);
    for (i = 0; i < 3u; i++) {
        check(ntasi_mca_ring_completed_offset(&ring, first, i, &offset) ==
              NTASI_MCA_DMA_OK);
        check(offset == (uint64_t)i * cfg.period_bytes);
        check(offset + cfg.period_bytes <= ntasi_mca_ring_bytes(&ring));
    }

    /*
     * More reports than descriptors queued means our model of the hardware is
     * wrong.  Fault, do not guess.
     */
    check(ntasi_mca_ring_reclaim(&ring, 1u, &first) == NTASI_MCA_DMA_ERR_ACCOUNTING);
    check(ring.faulted);
    /* A faulted ring refuses everything from then on. */
    check(ntasi_mca_ring_submit(&ring, 0u, &addr, words) == NTASI_MCA_DMA_ERR_STATE);
    check(ntasi_mca_ring_reclaim(&ring, 0u, &first) == NTASI_MCA_DMA_ERR_STATE);
}

static void test_reclaim_wraps_and_offsets_stay_in_range(void)
{
    struct ntasi_mca_ring ring;
    struct ntasi_mca_ring_cfg cfg;
    uint64_t addr = 0;
    uint32_t words[4];
    uint64_t first = 0;
    uint64_t offset = 0;
    uint32_t round;

    init_sense_cfg(&cfg);
    cfg.periods = 3u; /* deliberately not a power of two */
    check(ntasi_mca_ring_init(&ring, &cfg) == NTASI_MCA_DMA_OK);
    ntasi_mca_ring_set_started(&ring, true);

    /* Fifty laps of submit-one/reclaim-one; every offset must stay inside the
     * buffer and every address inside the mapping. */
    for (round = 0; round < 150u; round++) {
        check(ntasi_mca_ring_submit(&ring, 0u, &addr, words) == NTASI_MCA_DMA_OK);
        check(addr >= cfg.iova_base);
        check(addr + cfg.period_bytes <= cfg.iova_base + ntasi_mca_ring_bytes(&ring));

        check(ntasi_mca_ring_reclaim(&ring, 1u, &first) == NTASI_MCA_DMA_OK);
        check(first < ntasi_mca_ring_bytes(&ring));
        check(first == (uint64_t)(round % 3u) * cfg.period_bytes);
        check(ntasi_mca_ring_completed_offset(&ring, first, 0u, &offset) ==
              NTASI_MCA_DMA_OK);
        check(offset == first);
    }
    check(ring.periods_done == 150u);

    /* An out-of-range first offset is refused rather than folded. */
    check(ntasi_mca_ring_completed_offset(&ring, ntasi_mca_ring_bytes(&ring), 0u,
                                          &offset) == NTASI_MCA_DMA_ERR_RANGE);
}

static void test_stop_resets_accounting(void)
{
    struct ntasi_mca_ring ring;
    struct ntasi_mca_ring_cfg cfg;
    uint64_t addr = 0;
    uint32_t words[4];

    init_sense_cfg(&cfg);
    check(ntasi_mca_ring_init(&ring, &cfg) == NTASI_MCA_DMA_OK);
    ntasi_mca_ring_set_started(&ring, true);
    check(ntasi_mca_ring_submit(&ring, 0u, &addr, words) == NTASI_MCA_DMA_OK);
    check(ring.queued == 1u);

    ntasi_mca_ring_set_started(&ring, false);
    check(ring.queued == 0u);
    check(ring.submitted_pos == 0u);
    check(ring.reclaimed_pos == 0u);
    check(ring.periods_done == 0u);

    /* A restart begins at the base address again. */
    ntasi_mca_ring_set_started(&ring, true);
    check(ntasi_mca_ring_submit(&ring, 0u, &addr, words) == NTASI_MCA_DMA_OK);
    check(addr == cfg.iova_base);
}

static void test_hw_position_matches_the_upstream_formula(void)
{
    struct ntasi_mca_ring ring;
    struct ntasi_mca_ring_cfg cfg;
    uint64_t offset = 0;
    uint32_t ring_empty = NTASI_ADMAC_RING_EMPTY;

    init_sense_cfg(&cfg);
    cfg.period_bytes = 1024u * 24u;
    check(ntasi_mca_ring_init(&ring, &cfg) == NTASI_MCA_DMA_OK);

    /*
     * With an empty report ring and no reports pending, apple-admac.c's
     *   pos = reclaimed_pos + period_len * (nreports + 1) - residue2
     * degenerates to one period minus whatever is still outstanding in the
     * current descriptor.
     */
    check(ntasi_mca_ring_hw_position(&ring, ring_empty, 0u, ring_empty, 0u,
                                     &offset) == NTASI_MCA_DMA_OK);
    check(offset == cfg.period_bytes);

    /* Both residue samples equal: no descriptor was loaded between the two
     * reads, so ring2 is authoritative and the position is one period minus
     * the bytes still outstanding. */
    check(ntasi_mca_ring_hw_position(&ring, ring_empty, cfg.period_bytes / 2u,
                                     ring_empty, cfg.period_bytes / 2u,
                                     &offset) == NTASI_MCA_DMA_OK);
    check(offset == cfg.period_bytes / 2u);

    /*
     * The rising-residue case is the whole point of the double read: the
     * controller loaded the next descriptor between the samples, so one more
     * report must be counted than the second ring value shows.
     */
    check(ntasi_mca_ring_hw_position(&ring, ring_empty, 0u, ring_empty,
                                     cfg.period_bytes / 2u, &offset) ==
          NTASI_MCA_DMA_OK);
    check(offset == (2u * cfg.period_bytes - cfg.period_bytes / 2u) %
                        ntasi_mca_ring_bytes(&ring));

    /* A residue larger than everything accounted for is a divergence, not a
     * negative position. */
    check(ntasi_mca_ring_hw_position(&ring, ring_empty, 0u, ring_empty, 0xFFFFFFFFu,
                                     &offset) == NTASI_MCA_DMA_ERR_ACCOUNTING);
}

static void test_t6000_dart_bypass_and_ttbr0_l1_geometry(void)
{
    const uint32_t params_16k = (14u << 24);
    const uint32_t params_4k = (12u << 24);
    const uint32_t zero_ttbr[4] = { 0u, 0u, 0u, 0u };
    const uint32_t live_ttbr[4] = {
        0x00800000u | NTASI_MCA_T6000_DART_TTBR_VALID, 0u, 0u, 0u
    };
    const uint32_t stale_ttbr[4] = { 0x00800000u, 0u, 0u, 0u };
    uint32_t first_nz = 0u;
    uint32_t ttbr = 0u;

    /* 16-KiB dart,t6000 spans 64 GiB per TTBR; 0x40000000 (1 GiB) uses TTBR0 L1[32]. */
    check(ntasi_mca_t6000_dart_ttbr_index(NTASI_MCA_DMA_IOVA_BASE) == 0u);
    check(ntasi_mca_t6000_dart_l1_index(NTASI_MCA_DMA_IOVA_BASE) == 32u);
    check(ntasi_mca_t6000_dart_ttbr_index(UINT64_C(0x1000000000)) == 1u);

    /* iBoot / Project Mu AppleDartIoMmuDxe leaves dart-sio streams in bypass
     * (TCR = BYPASS_DART | BYPASS_DAPF = 0x1100 or 0x100, TTBR[0..3] = 0). */
    check(ntasi_mca_t6000_dart_validate_bank(
              params_16k, 0u,
              NTASI_MCA_T6000_DART_BYPASS_DART | NTASI_MCA_T6000_DART_BYPASS_DAPF,
              zero_ttbr, &first_nz) == NTASI_MCA_T6000_DART_OK);
    check(first_nz == 0u);
    check(ntasi_mca_t6000_dart_validate_bank(
              params_16k, 0u, NTASI_MCA_T6000_DART_BYPASS_DART,
              stale_ttbr, &first_nz) == NTASI_MCA_T6000_DART_OK);
    check(first_nz == 0x00800000u);

    /* Active foreign translation, locked CONFIG, and wrong page granule refuse. */
    check(ntasi_mca_t6000_dart_validate_bank(
              params_16k, 0u, NTASI_MCA_T6000_DART_TRANSLATE,
              live_ttbr, &first_nz) == NTASI_MCA_T6000_DART_ERR_BUSY);
    check(ntasi_mca_t6000_dart_validate_bank(
              params_16k, NTASI_MCA_T6000_DART_LOCKED, 0u,
              zero_ttbr, &first_nz) == NTASI_MCA_T6000_DART_ERR_LOCKED);
    check(ntasi_mca_t6000_dart_validate_bank(
              params_4k, 0u, 0u,
              zero_ttbr, &first_nz) == NTASI_MCA_T6000_DART_ERR_PAGE_SIZE);

    /* T6000 TTBR encoding: (l1_pa >> 12) | BIT(31), 43-bit PA limit, 16-KiB aligned. */
    check(ntasi_mca_t6000_dart_encode_ttbr(UINT64_C(0x812344000), &ttbr) ==
          NTASI_MCA_DMA_OK);
    check(ttbr == (0x00812344u | NTASI_MCA_T6000_DART_TTBR_VALID));
    check(ntasi_mca_t6000_dart_encode_ttbr(UINT64_C(0x812342000), &ttbr) ==
          NTASI_MCA_DMA_ERR_GEOMETRY);
    check(ntasi_mca_t6000_dart_encode_ttbr(UINT64_C(1) << 43, &ttbr) ==
          NTASI_MCA_DMA_ERR_RANGE);
}

int main(void)
{
    test_dart_offsets_agree_with_the_shipped_sid1_constants();
    test_ttbr_encoding();
    test_t6000_dart_bypass_and_ttbr0_l1_geometry();
    test_iova_window_fits_one_l2_table();
    test_init_rejects_playback_channels();
    test_init_direction_is_symmetric();
    test_init_geometry_checks();
    test_submit_walks_the_buffer_and_stays_inside_it();
    test_reclaim_accounting();
    test_reclaim_wraps_and_offsets_stay_in_range();
    test_stop_resets_accounting();
    test_hw_position_matches_the_upstream_formula();

    if (failures != 0) {
        printf("AppleMcaDmaCore: %d failure(s)\n", failures);
        return 1;
    }
    printf("AppleMcaDmaCore: all tests passed\n");
    return 0;
}
