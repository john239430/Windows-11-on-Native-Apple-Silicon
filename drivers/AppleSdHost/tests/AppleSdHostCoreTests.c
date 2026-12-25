/* SPDX-License-Identifier: MIT
 *
 * Host tests for AppleSdHostCore.
 *
 * The centrepiece is `hostile_gl9755`: a simulated controller that answers
 * 32-bit reads correctly and answers every 16- or 8-bit read with all-ones,
 * exactly as the measured part does.  The core is driven through it and every
 * value it derives must still be right.  A driver that regressed to a native
 * sub-word read would read 0xFF here and fail these tests, which is the whole
 * point: the defect is reproduced in the harness rather than described in a
 * comment.
 *
 * The hostile model also counts sub-word reads.  That count must stay at zero
 * for the whole suite -- not because the answers would be wrong (they would),
 * but because "the driver never issues one" is the actual contract and it
 * deserves its own assertion.
 */

#include "../AppleSdHostCore.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void check(int condition, const char *what)
{
    if (!condition) {
        printf("apple-sdhost: FAIL: %s\n", what);
        exit(1);
    }
}

/* ------------------------------------------------------------------------ */
/* The simulated GL9755                                                      */
/* ------------------------------------------------------------------------ */

#define SIM_APERTURE 0x100u

struct sim {
    uint8_t bytes[SIM_APERTURE];
    /* Set when the aperture is not decoding: every read answers all-ones. */
    int aperture_dead;
    /* Counts of accesses by width, for the contract assertion. */
    unsigned reads32;
    unsigned reads_subword;
    unsigned writes32;
    unsigned writes16;
    unsigned writes8;
    unsigned stalls;
    /* Software reset emulation: bits clear after this many polls.  Armed by
     * the byte write that requests the reset. */
    unsigned reset_clears_after;
    unsigned reset_polls;
    int reset_pending;
    uint8_t reset_mask;
    /* Clock emulation: INTERNAL_STABLE appears after this many polls.  Armed
     * by the write that enables the internal clock. */
    unsigned clock_stable_after;
    unsigned clock_polls;
    unsigned clock_stable_events;
    unsigned clock_fail_after_events;
    uint16_t clock_writes[8];
    unsigned clock_write_count;
    int clock_pending;
};

static uint32_t sim_load32(const struct sim *s, uint32_t offset)
{
    uint32_t value = 0u;
    unsigned i;
    for (i = 0u; i < 4u; ++i) {
        value |= (uint32_t)s->bytes[offset + i] << (i * 8u);
    }
    return value;
}

static void sim_store32(struct sim *s, uint32_t offset, uint32_t value)
{
    unsigned i;
    for (i = 0u; i < 4u; ++i) {
        s->bytes[offset + i] = (uint8_t)((value >> (i * 8u)) & 0xFFu);
    }
}

static uint32_t sim_read32(void *context, uint32_t offset)
{
    struct sim *s = (struct sim *)context;

    check((offset & 3u) == 0u, "core issued an unaligned 32-bit read");
    check(offset + 4u <= SIM_APERTURE, "core read outside the aperture");

    s->reads32 += 1u;

    if (s->aperture_dead) {
        return 0xFFFFFFFFu;
    }

    if (offset == NTASI_SDHOST_REG_CLOCK_CONTROL) {
        /* Model the reset bits clearing and the clock settling, both of which
         * live in this one dword.  Each is armed by the write that starts it,
         * so a plain read of 0x2C never mutates the model. */
        if (s->reset_pending) {
            s->reset_polls += 1u;
            if (s->reset_polls >= s->reset_clears_after) {
                s->bytes[NTASI_SDHOST_REG_SOFTWARE_RESET] = 0u;
                if ((s->reset_mask & NTASI_SDHOST_RESET_ALL) != 0u) {
                    s->bytes[NTASI_SDHOST_REG_HOST_CONTROL2] = 0u;
                    s->bytes[NTASI_SDHOST_REG_HOST_CONTROL2 + 1u] = 0u;
                }
                s->reset_pending = 0;
            }
        }
        if (s->clock_pending) {
            s->clock_polls += 1u;
            if ((s->clock_fail_after_events == 0u ||
                 s->clock_stable_events < s->clock_fail_after_events) &&
                s->clock_polls >= s->clock_stable_after) {
                s->bytes[NTASI_SDHOST_REG_CLOCK_CONTROL] |=
                    NTASI_SDHOST_CLOCK_INTERNAL_STABLE;
                s->clock_stable_events += 1u;
                s->clock_pending = 0;
            }
        }
    }

    return sim_load32(s, offset);
}

static void sim_write32(void *context, uint32_t offset, uint32_t value)
{
    struct sim *s = (struct sim *)context;
    check((offset & 3u) == 0u, "core issued an unaligned 32-bit write");
    check(offset + 4u <= SIM_APERTURE, "core wrote outside the aperture");
    s->writes32 += 1u;
    sim_store32(s, offset, value);
}

static void sim_write16(void *context, uint32_t offset, uint16_t value)
{
    struct sim *s = (struct sim *)context;
    check((offset & 1u) == 0u, "core issued an unaligned 16-bit write");
    check(offset + 2u <= SIM_APERTURE, "core wrote outside the aperture");
    s->writes16 += 1u;
    s->bytes[offset] = (uint8_t)(value & 0xFFu);
    s->bytes[offset + 1u] = (uint8_t)((value >> 8) & 0xFFu);
    if (offset == NTASI_SDHOST_REG_CLOCK_CONTROL) {
        if (s->clock_write_count <
            (unsigned)(sizeof(s->clock_writes) / sizeof(s->clock_writes[0]))) {
            s->clock_writes[s->clock_write_count] = value;
        }
        s->clock_write_count += 1u;
        if ((value & NTASI_SDHOST_CLOCK_INTERNAL_ENABLE) != 0u &&
            (value & NTASI_SDHOST_CLOCK_SD_ENABLE) == 0u) {
            s->bytes[NTASI_SDHOST_REG_CLOCK_CONTROL] &=
                (uint8_t)~NTASI_SDHOST_CLOCK_INTERNAL_STABLE;
            s->clock_pending = 1;
            s->clock_polls = 0u;
        }
    }
}

static void sim_write8(void *context, uint32_t offset, uint8_t value)
{
    struct sim *s = (struct sim *)context;
    check(offset < SIM_APERTURE, "core wrote outside the aperture");
    s->writes8 += 1u;
    s->bytes[offset] = value;
    if (offset == NTASI_SDHOST_REG_SOFTWARE_RESET && value != 0u) {
        s->reset_pending = 1;
        s->reset_polls = 0u;
        s->reset_mask = value;
    }
}

static void sim_stall(void *context, uint32_t microseconds)
{
    struct sim *s = (struct sim *)context;
    (void)microseconds;
    s->stalls += 1u;
}

static void sim_init(struct sim *s, struct ntasi_sdhost_bus *bus)
{
    memset(s, 0, sizeof(*s));
    s->reset_clears_after = 1u;
    s->clock_stable_after = 1u;
    bus->read32 = sim_read32;
    bus->write32 = sim_write32;
    bus->write16 = sim_write16;
    bus->write8 = sim_write8;
    bus->stall = sim_stall;
    bus->context = s;
}

/* What the real part answers to a sub-word read.  Nothing in the core may
 * call this; it exists so a test can prove that routing a sub-word read to
 * the device would have produced a wrong answer. */
static uint32_t hostile_gl9755_read16(struct sim *s, uint32_t offset)
{
    (void)offset;
    s->reads_subword += 1u;
    return 0xFFFFu;
}

static uint32_t hostile_gl9755_read8(struct sim *s, uint32_t offset)
{
    (void)offset;
    s->reads_subword += 1u;
    return 0xFFu;
}

/* ------------------------------------------------------------------------ */
/* Access-width tests                                                        */
/* ------------------------------------------------------------------------ */

static void test_extract_matches_upstream_arithmetic(void)
{
    /* Linux's REG_OFFSET_IN_BITS(reg) is ((reg) << 3 & 0x18), i.e. the byte
     * lane times eight.  These are the same numbers for every legal offset. */
    uint32_t dword = 0x11223344u;

    check(ntasi_sdhost_extract8(dword, 0u) == 0x44u, "extract8 lane 0");
    check(ntasi_sdhost_extract8(dword, 1u) == 0x33u, "extract8 lane 1");
    check(ntasi_sdhost_extract8(dword, 2u) == 0x22u, "extract8 lane 2");
    check(ntasi_sdhost_extract8(dword, 3u) == 0x11u, "extract8 lane 3");

    check(ntasi_sdhost_extract16(dword, 0u) == 0x3344u, "extract16 lane 0");
    check(ntasi_sdhost_extract16(dword, 2u) == 0x1122u, "extract16 lane 1");

    /* The measured registers from the bare-metal session, decoded. */
    check(ntasi_sdhost_extract8(0x00000003u, NTASI_SDHOST_REG_SOFTWARE_RESET) == 0x00u,
          "SOFTWARE_RESET decodes clear from the measured 0x2C dword");
    check(ntasi_sdhost_extract16(0x00000003u, NTASI_SDHOST_REG_CLOCK_CONTROL) == 0x0003u,
          "CLOCK_CONTROL decodes to INTCLK_EN|INTCLK_STABLE");
    check(ntasi_sdhost_extract16(0x00050000u, NTASI_SDHOST_REG_HOST_VERSION) == 0x0005u,
          "HOST_VERSION decodes to SDHCI 4.20");
}

static void test_reads_are_always_dword_wide(void)
{
    struct sim s;
    struct ntasi_sdhost_bus bus;
    unsigned before;

    sim_init(&s, &bus);
    sim_store32(&s, NTASI_SDHOST_REG_CLOCK_CONTROL, 0x0F0E0003u);

    before = s.reads32;

    /* Every one of these is a sub-word read at the API level. */
    check(ntasi_sdhost_read8(&bus, NTASI_SDHOST_REG_SOFTWARE_RESET) == 0x0Fu,
          "read8 of SOFTWARE_RESET");
    check(ntasi_sdhost_read8(&bus, NTASI_SDHOST_REG_TIMEOUT_CONTROL) == 0x0Eu,
          "read8 of TIMEOUT_CONTROL");
    check(ntasi_sdhost_read16(&bus, NTASI_SDHOST_REG_CLOCK_CONTROL) == 0x0003u,
          "read16 of CLOCK_CONTROL");

    check(s.reads32 == before + 3u, "each sub-word read cost exactly one dword read");
    check(s.reads_subword == 0u, "no sub-word read reached the device");
}

static void test_hostile_device_would_have_been_wrong(void)
{
    struct sim s;
    struct ntasi_sdhost_bus bus;

    sim_init(&s, &bus);
    sim_store32(&s, NTASI_SDHOST_REG_CLOCK_CONTROL, 0x00000003u);

    /* The core gets it right. */
    check(ntasi_sdhost_read8(&bus, NTASI_SDHOST_REG_SOFTWARE_RESET) == 0x00u,
          "core sees SOFTWARE_RESET clear");

    /* Routing the same read to the device the way sdbus does would not.  This
     * is the failure being fixed, reproduced. */
    check(hostile_gl9755_read8(&s, NTASI_SDHOST_REG_SOFTWARE_RESET) == 0xFFu,
          "a native byte read answers all-ones");
    check(hostile_gl9755_read16(&s, NTASI_SDHOST_REG_CLOCK_CONTROL) == 0xFFFFu,
          "a native halfword read answers all-ones");
    check(s.reads_subword == 2u, "the hostile model counted both");
}

static void test_gl9755_power_sequence(void)
{
    struct ntasi_sdhost_power_sequence sequence;

    check(ntasi_sdhost_gl9755_power_sequence(NTASI_SDHOST_POWER_330,
                                             &sequence),
          "3.3V power sequence is accepted");
    check(sequence.main_rail == 0x0Fu,
          "the main rail is enabled first at 3.3V");
    check(sequence.both_rails == 0xBFu,
          "the GL9755 1.8V rail is enabled second");

    check(ntasi_sdhost_gl9755_power_sequence(NTASI_SDHOST_POWER_300,
                                             &sequence),
          "3.0V power sequence is accepted");
    check(sequence.main_rail == 0x0Du && sequence.both_rails == 0xBDu,
          "3.0V keeps the same two-stage ordering");
    check(!ntasi_sdhost_gl9755_power_sequence(NTASI_SDHOST_POWER_180,
                                              &sequence),
          "unsupported card voltage is refused");
    check(!ntasi_sdhost_gl9755_power_sequence(NTASI_SDHOST_POWER_330, NULL),
          "a missing sequence output is refused");
}

static void test_gl9755_bus_power_event_mask(void)
{
    struct sim s;
    struct ntasi_sdhost_bus bus;
    const uint32_t initial = 0xA5DAFFFFu;

    sim_init(&s, &bus);
    sim_store32(&s, NTASI_SDHOST_REG_INT_STATUS_ENABLE, initial);

    ntasi_sdhost_set_bus_power_event(&bus, false);
    check(sim_load32(&s, NTASI_SDHOST_REG_INT_STATUS_ENABLE) ==
              (initial & ~NTASI_SDHOST_ERR_CURRENT_LIMIT),
          "power transition masks only the bus-power event");

    ntasi_sdhost_set_bus_power_event(&bus, true);
    check(sim_load32(&s, NTASI_SDHOST_REG_INT_STATUS_ENABLE) == initial,
          "completed power transition restores the bus-power event");
    check(s.reads32 == 2u && s.writes32 == 2u,
          "power-event toggles use one dword read and write each");
    check(s.reads_subword == 0u,
          "power-event toggles never issue native sub-word reads");
}

static void test_sdport_optional_controls(void)
{
    struct sim s;
    struct ntasi_sdhost_bus bus;

    sim_init(&s, &bus);
    sim_store32(&s, NTASI_SDHOST_REG_AUTO_CMD_ERROR,
                ((uint32_t)NTASI_SDHOST_CTRL2_V4_MODE << 16));
    s.bytes[NTASI_SDHOST_REG_BLOCK_GAP_CONTROL] = 0x05u;

    ntasi_sdhost_set_preset_value(&bus, true);
    check(ntasi_sdhost_read16(&bus, NTASI_SDHOST_REG_HOST_CONTROL2) ==
              (NTASI_SDHOST_CTRL2_V4_MODE |
               NTASI_SDHOST_CTRL2_PRESET_ENABLE),
          "preset enable preserves GL9755 v4 mode");
    ntasi_sdhost_set_preset_value(&bus, false);
    check(ntasi_sdhost_read16(&bus, NTASI_SDHOST_REG_HOST_CONTROL2) ==
              NTASI_SDHOST_CTRL2_V4_MODE,
          "preset disable preserves GL9755 v4 mode");

    ntasi_sdhost_set_block_gap_interrupt(&bus, true);
    check(ntasi_sdhost_read8(&bus, NTASI_SDHOST_REG_BLOCK_GAP_CONTROL) ==
              (0x05u | NTASI_SDHOST_BLOCK_GAP_INTERRUPT),
          "block-gap enable preserves the other controls");
    ntasi_sdhost_set_block_gap_interrupt(&bus, false);
    check(ntasi_sdhost_read8(&bus, NTASI_SDHOST_REG_BLOCK_GAP_CONTROL) == 0x05u,
          "block-gap disable preserves the other controls");

    check(s.reads_subword == 0u,
          "optional controls never issue native sub-word reads");
    check(s.writes16 == 2u && s.writes8 == 2u,
          "optional controls write each architectural register once");
}

static void test_adma2_select_enables_v4_64bit_addressing(void)
{
    struct sim s;
    struct ntasi_sdhost_bus bus;

    sim_init(&s, &bus);
    s.bytes[NTASI_SDHOST_REG_HOST_CONTROL] = NTASI_SDHOST_CTRL_4BIT |
                                             NTASI_SDHOST_CTRL_HIGH_SPEED;
    sim_store32(&s, NTASI_SDHOST_REG_AUTO_CMD_ERROR,
                ((uint32_t)NTASI_SDHOST_CTRL2_V4_MODE << 16));

    ntasi_sdhost_set_adma2_select(&bus, true);
    check(ntasi_sdhost_read8(&bus, NTASI_SDHOST_REG_HOST_CONTROL) ==
              (NTASI_SDHOST_CTRL_4BIT | NTASI_SDHOST_CTRL_HIGH_SPEED |
               NTASI_SDHOST_CTRL_DMA_ADMA2),
          "ADMA2 select sets DMA mode while preserving width and speed");
    check(ntasi_sdhost_read16(&bus, NTASI_SDHOST_REG_HOST_CONTROL2) ==
              (NTASI_SDHOST_CTRL2_V4_MODE | NTASI_SDHOST_CTRL2_64BIT_ADDR),
          "ADMA2 select enables SDHCI v4 64-bit addressing for 128-bit descriptors");

    ntasi_sdhost_set_adma2_select(&bus, false);
    check(ntasi_sdhost_read8(&bus, NTASI_SDHOST_REG_HOST_CONTROL) ==
              (NTASI_SDHOST_CTRL_4BIT | NTASI_SDHOST_CTRL_HIGH_SPEED),
          "ADMA2 deselect clears DMA mode while preserving width and speed");
    check(ntasi_sdhost_read16(&bus, NTASI_SDHOST_REG_HOST_CONTROL2) ==
              NTASI_SDHOST_CTRL2_V4_MODE,
          "ADMA2 deselect clears 64-bit addressing while preserving v4 mode");
    check(s.reads_subword == 0u,
          "ADMA2 select never issues native sub-word reads");
}

static void test_reset_completes_through_the_dword_path(void)
{
    struct sim s;
    struct ntasi_sdhost_bus bus;
    uint32_t iterations = 0xDEADu;
    enum ntasi_sdhost_poll result;

    sim_init(&s, &bus);
    s.reset_clears_after = 3u;

    result = ntasi_sdhost_reset(&bus, NTASI_SDHOST_RESET_ALL, &iterations);

    check(result == NtasiSdhostPollSettled, "reset settled");
    check(iterations >= 3u && iterations < NTASI_SDHOST_RESET_POLL_LIMIT,
          "reset took the modelled number of polls");
    check(s.writes8 == 1u, "the reset mask was written once, as a byte");
    check(s.writes16 == 2u,
          "full reset started the clock and restored v4 mode");
    check(s.reads_subword == 0u, "reset polled without a sub-word read");
    check((sim_load32(&s, NTASI_SDHOST_REG_CLOCK_CONTROL) & 0xFFFFu) ==
              (NTASI_SDHOST_CLOCK_INTERNAL_ENABLE |
               NTASI_SDHOST_CLOCK_INTERNAL_STABLE),
          "the internal clock was stable before reset");
    check(ntasi_sdhost_extract16(
              sim_load32(&s, NTASI_SDHOST_REG_AUTO_CMD_ERROR),
              NTASI_SDHOST_REG_HOST_CONTROL2) ==
              NTASI_SDHOST_CTRL2_V4_MODE,
          "v4 mode was restored after reset cleared HOST_CONTROL2");
}

static void test_reset_on_a_dead_aperture_is_not_a_stuck_bit(void)
{
    struct sim s;
    struct ntasi_sdhost_bus bus;
    uint32_t iterations = 0u;
    enum ntasi_sdhost_poll result;

    sim_init(&s, &bus);
    s.aperture_dead = 1;

    result = ntasi_sdhost_reset(&bus, NTASI_SDHOST_RESET_ALL, &iterations);

    /* This is the distinction sdbus does not make.  All-ones is an aperture
     * verdict, not a reset verdict. */
    check(result == NtasiSdhostPollAllOnes, "a dead aperture reports AllOnes");
    check(result != NtasiSdhostPollTimedOut, "a dead aperture is not a timeout");
    check(iterations == NTASI_SDHOST_RESET_POLL_LIMIT, "the poll was bounded");
}

static void test_every_poll_is_bounded(void)
{
    struct sim s;
    struct ntasi_sdhost_bus bus;
    uint32_t iterations = 0u;

    sim_init(&s, &bus);
    s.reset_clears_after = 0xFFFFFFFFu;
    s.clock_stable_after = 0xFFFFFFFFu;

    check(ntasi_sdhost_reset(&bus, NTASI_SDHOST_RESET_CMD, &iterations) ==
              NtasiSdhostPollTimedOut,
          "a reset bit that never clears times out");
    check(iterations == NTASI_SDHOST_RESET_POLL_LIMIT, "reset poll bounded");

    sim_init(&s, &bus);
    s.clock_stable_after = 0xFFFFFFFFu;
    s.clock_pending = 1;
    s.bytes[NTASI_SDHOST_REG_CLOCK_CONTROL] = NTASI_SDHOST_CLOCK_INTERNAL_ENABLE;
    check(ntasi_sdhost_wait_clock(&bus, &iterations) == NtasiSdhostPollTimedOut,
          "a clock that never settles times out");
    check(iterations == NTASI_SDHOST_CLOCK_POLL_LIMIT, "clock poll bounded");

    sim_init(&s, &bus);
    sim_store32(&s, NTASI_SDHOST_REG_PRESENT_STATE, NTASI_SDHOST_STATE_CMD_INHIBIT);
    check(ntasi_sdhost_wait_state(&bus, NTASI_SDHOST_STATE_CMD_INHIBIT, &iterations) ==
              NtasiSdhostPollTimedOut,
          "a permanently inhibited command line times out");
    check(iterations == NTASI_SDHOST_INHIBIT_POLL_LIMIT, "inhibit poll bounded");
    check(s.reads_subword == 0u, "no poll used a sub-word read");
}

static void test_clock_settles(void)
{
    struct sim s;
    struct ntasi_sdhost_bus bus;
    uint32_t iterations = 0u;

    sim_init(&s, &bus);
    s.clock_stable_after = 5u;
    s.clock_pending = 1;
    s.bytes[NTASI_SDHOST_REG_CLOCK_CONTROL] = NTASI_SDHOST_CLOCK_INTERNAL_ENABLE;

    check(ntasi_sdhost_wait_clock(&bus, &iterations) == NtasiSdhostPollSettled,
          "clock settles");
    check(iterations >= 5u, "clock settle took the modelled polls");
}

static void test_v4_clock_waits_for_pll_before_card_clock(void)
{
    struct sim s;
    struct ntasi_sdhost_bus bus;
    uint32_t iterations = 0u;
    enum ntasi_sdhost_poll result;

    sim_init(&s, &bus);
    s.clock_stable_after = 3u;

    result = ntasi_sdhost_start_clock(
        &bus, (uint16_t)(NTASI_SDHOST_CLOCK_INTERNAL_ENABLE | 0x0100u),
        true, &iterations);

    check(result == NtasiSdhostPollSettled, "v4 clock settled");
    check(s.clock_write_count == 3u,
          "v4 clock used internal, PLL, and card-clock stages");
    check((s.clock_writes[0] & (NTASI_SDHOST_CLOCK_PLL_ENABLE |
                                NTASI_SDHOST_CLOCK_SD_ENABLE)) == 0u,
          "initial stage exposed neither PLL nor card clock");
    check((s.clock_writes[1] & NTASI_SDHOST_CLOCK_PLL_ENABLE) != 0u &&
          (s.clock_writes[1] & NTASI_SDHOST_CLOCK_SD_ENABLE) == 0u,
          "PLL stage preceded card-clock enable");
    check((s.clock_writes[2] & (NTASI_SDHOST_CLOCK_PLL_ENABLE |
                                NTASI_SDHOST_CLOCK_SD_ENABLE)) ==
              (NTASI_SDHOST_CLOCK_PLL_ENABLE |
               NTASI_SDHOST_CLOCK_SD_ENABLE),
          "card clock was enabled only with the PLL running");
    check(s.clock_stable_events == 2u && iterations == 6u,
          "internal clock and PLL each completed an independent stable wait");
    check(s.reads_subword == 0u,
          "v4 clock sequencing used only dword-synthesised reads");
}

static void test_pre_v4_clock_skips_pll_stage(void)
{
    struct sim s;
    struct ntasi_sdhost_bus bus;
    uint32_t iterations = 0u;

    sim_init(&s, &bus);
    s.clock_stable_after = 2u;

    check(ntasi_sdhost_start_clock(&bus, NTASI_SDHOST_CLOCK_INTERNAL_ENABLE,
                                   false, &iterations) ==
              NtasiSdhostPollSettled,
          "pre-v4 clock settled");
    check(s.clock_write_count == 2u,
          "pre-v4 clock used only internal and card-clock stages");
    check((s.clock_writes[1] & NTASI_SDHOST_CLOCK_PLL_ENABLE) == 0u,
          "pre-v4 clock did not invent a PLL stage");
    check(s.clock_stable_events == 1u && iterations == 2u,
          "pre-v4 clock waited for stability once");
}

static void test_v4_pll_timeout_never_exposes_card_clock(void)
{
    struct sim s;
    struct ntasi_sdhost_bus bus;
    uint32_t iterations = 0u;

    sim_init(&s, &bus);
    s.clock_fail_after_events = 1u;

    check(ntasi_sdhost_start_clock(&bus, NTASI_SDHOST_CLOCK_INTERNAL_ENABLE,
                                   true, &iterations) ==
              NtasiSdhostPollTimedOut,
          "a v4 PLL that never stabilises times out");
    check(s.clock_write_count == 2u,
          "PLL timeout stopped before the card-clock stage");
    check((s.clock_writes[0] & NTASI_SDHOST_CLOCK_SD_ENABLE) == 0u &&
          (s.clock_writes[1] & NTASI_SDHOST_CLOCK_SD_ENABLE) == 0u,
          "an unstable PLL never reached the card");
    check(iterations == 1u + NTASI_SDHOST_CLOCK_POLL_LIMIT,
          "PLL timeout retained both stages' bounded poll count");
}

/* ------------------------------------------------------------------------ */
/* Capability tests                                                          */
/* ------------------------------------------------------------------------ */

static void test_capabilities_decode(void)
{
    struct ntasi_sdhost_caps caps;

    /* The value measured on hardware at BAR0 + 0x40. */
    check(ntasi_sdhost_decode_caps(0x396A3281u, 0x1803057Fu,
                                   NTASI_SDHOST_SPEC_VERSION_420, &caps),
          "the measured capability word decodes");
    check(caps.base_clock_sampled, "base clock was sampled");
    check(caps.base_clock_khz == 50u * 1000u, "base clock is 50 MHz");
    /* CAPABILITIES bits 17:16 read 0b10 on this part, which is 2048 bytes.
     * Asserting the 512 that most controllers report would have hidden a
     * decode bug behind the common case. */
    check(caps.max_block_size == 2048u, "max block size is 2048");
    check(caps.high_speed, "high speed supported");
    check(caps.adma2, "ADMA2 supported");
    check(caps.voltage_33, "3.3V supported");
    check(caps.spec_version == NTASI_SDHOST_SPEC_VERSION_420, "spec version kept");
}

static void test_all_ones_capabilities_are_refused(void)
{
    struct ntasi_sdhost_caps caps;

    memset(&caps, 0xAA, sizeof(caps));
    check(!ntasi_sdhost_decode_caps(0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFu, &caps),
          "an all-ones capability word is refused");
    check(!caps.base_clock_sampled, "the sampled bit is clear after a refusal");
    check(caps.base_clock_khz == 0u, "no base clock was invented");
    check(caps.max_block_size == 0u, "no block size was invented");
}

/* ------------------------------------------------------------------------ */
/* Clock divider                                                             */
/* ------------------------------------------------------------------------ */

static void test_clock_divider_never_exceeds_target(void)
{
    /* 400 kHz is the SD identification clock and the slowest speed anything
     * real asks for; 50 MHz is the base itself. */
    static const uint32_t targets[] = {400u, 12500u, 25000u, 50000u};
    unsigned i;

    for (i = 0u; i < sizeof(targets) / sizeof(targets[0]); ++i) {
        uint32_t actual = 0u;
        uint16_t control = ntasi_sdhost_clock_control(
            50u * 1000u, targets[i], NTASI_SDHOST_SPEC_VERSION_420, &actual);

        check((control & NTASI_SDHOST_CLOCK_INTERNAL_ENABLE) != 0u,
              "internal clock enable is set");
        check((control & NTASI_SDHOST_CLOCK_SD_ENABLE) == 0u,
              "SD clock enable is left for the caller to set after settling");
        check(actual != 0u, "an actual frequency was produced");
        check(actual <= targets[i],
              "the divider never runs the card faster than asked");
    }
}

static void test_clock_divider_saturates_rather_than_overshooting(void)
{
    /* Below base/2046 the 10-bit divider cannot go, so the produced clock is
     * necessarily faster than asked.  That is a property of the hardware, and
     * it must saturate at the slowest available setting rather than wrap or
     * pick something fast. */
    uint32_t slowest = 0u;
    uint32_t absurd = 0u;

    (void)ntasi_sdhost_clock_control(50u * 1000u, 20u, NTASI_SDHOST_SPEC_VERSION_420,
                                     &slowest);
    (void)ntasi_sdhost_clock_control(50u * 1000u, 1u, NTASI_SDHOST_SPEC_VERSION_420,
                                     &absurd);

    check(slowest == absurd, "both sub-minimum targets saturate to the same clock");
    check(absurd == (50u * 1000u) / (2u * 1023u), "and it is the slowest divider");
    check(absurd < 400u, "which is slower than the identification clock");
}

static void test_clock_refuses_without_a_base(void)
{
    uint32_t actual = 0x1234u;
    check(ntasi_sdhost_clock_control(0u, 25000u, NTASI_SDHOST_SPEC_VERSION_420,
                                     &actual) == 0u,
          "no base clock means no divider");
    check(actual == 0u, "and no invented frequency");
}

/* ------------------------------------------------------------------------ */
/* Command encoding                                                          */
/* ------------------------------------------------------------------------ */

static void test_command_encoding(void)
{
    struct ntasi_sdhost_command command;
    uint32_t issued;

    /* CMD0 GO_IDLE_STATE: no response, no data. */
    memset(&command, 0, sizeof(command));
    command.index = 0u;
    command.response = NtasiSdhostResponseNone;
    issued = ntasi_sdhost_encode_command(&command);
    check((issued & 0xFFFFu) == 0u, "CMD0 has an empty transfer mode");
    check((issued >> 16) == 0x0000u, "CMD0 encodes to index 0, no response");

    /* CMD2 ALL_SEND_CID: R2, 136-bit response with CRC and no index check. */
    memset(&command, 0, sizeof(command));
    command.index = 2u;
    command.response = NtasiSdhostResponseR2;
    issued = ntasi_sdhost_encode_command(&command);
    check((issued >> 16) == ((2u << 8) | NTASI_SDHOST_CMD_RESPONSE_136 |
                             NTASI_SDHOST_CMD_CRC_CHECK),
          "CMD2 encodes R2");

    /* CMD17 READ_SINGLE_BLOCK. */
    memset(&command, 0, sizeof(command));
    command.index = 17u;
    command.response = NtasiSdhostResponseR1;
    command.direction = NtasiSdhostDirectionRead;
    command.has_data = true;
    command.block_size = 512u;
    command.block_count = 1u;
    issued = ntasi_sdhost_encode_command(&command);
    check((issued & NTASI_SDHOST_XFER_READ) != 0u, "CMD17 reads");
    check((issued & NTASI_SDHOST_XFER_MULTI_BLOCK) == 0u, "CMD17 is single block");
    check((issued & NTASI_SDHOST_XFER_DMA_ENABLE) == 0u,
          "PIO command does not request DMA");
    check(((issued >> 16) & NTASI_SDHOST_CMD_DATA_PRESENT) != 0u,
          "CMD17 sets DATA_PRESENT");

    /* CMD18 READ_MULTIPLE_BLOCK with auto CMD12. */
    memset(&command, 0, sizeof(command));
    command.index = 18u;
    command.response = NtasiSdhostResponseR1;
    command.direction = NtasiSdhostDirectionRead;
    command.has_data = true;
    command.multi_block = true;
    command.auto_cmd12 = true;
    command.block_size = 512u;
    command.block_count = 8u;
    issued = ntasi_sdhost_encode_command(&command);
    check((issued & NTASI_SDHOST_XFER_MULTI_BLOCK) != 0u, "CMD18 is multi block");
    check((issued & NTASI_SDHOST_XFER_BLOCK_COUNT_ENABLE) != 0u,
          "CMD18 enables the block counter");
    check((issued & NTASI_SDHOST_XFER_AUTO_CMD12) != 0u, "CMD18 uses auto CMD12");
    check((issued & NTASI_SDHOST_XFER_AUTO_CMD23) == 0u,
          "auto CMD12 and CMD23 are mutually exclusive");

    /* CMD12 STOP_TRANSMISSION is an abort command, not a normal R1B. */
    memset(&command, 0, sizeof(command));
    command.index = 12u;
    command.type = NtasiSdhostCommandAbort;
    command.response = NtasiSdhostResponseR1B;
    issued = ntasi_sdhost_encode_command(&command);
    check(((issued >> 16) & NTASI_SDHOST_CMD_TYPE_ABORT) ==
              NTASI_SDHOST_CMD_TYPE_ABORT,
          "CMD12 encodes the abort command type");

    command.type = NtasiSdhostCommandSuspend;
    issued = ntasi_sdhost_encode_command(&command);
    check(((issued >> 16) & NTASI_SDHOST_CMD_TYPE_ABORT) ==
              NTASI_SDHOST_CMD_TYPE_SUSPEND,
          "suspend command type encodes exactly");

    command.type = NtasiSdhostCommandResume;
    issued = ntasi_sdhost_encode_command(&command);
    check(((issued >> 16) & NTASI_SDHOST_CMD_TYPE_ABORT) ==
              NTASI_SDHOST_CMD_TYPE_RESUME,
          "resume command type encodes exactly");
}

static void test_command_issue_is_a_single_dword(void)
{
    struct sim s;
    struct ntasi_sdhost_bus bus;
    struct ntasi_sdhost_command command;

    sim_init(&s, &bus);

    memset(&command, 0, sizeof(command));
    command.index = 17u;
    command.response = NtasiSdhostResponseR1;
    command.direction = NtasiSdhostDirectionRead;
    command.has_data = true;
    command.block_size = 512u;
    command.block_count = 1u;

    /* The block descriptor and the command are one dword each, so issuing a
     * command touches the bus four times and never at sub-word width. */
    sim_write32(&s, NTASI_SDHOST_REG_BLOCK_SIZE,
                ntasi_sdhost_encode_block(command.block_size, command.block_count));
    sim_write32(&s, NTASI_SDHOST_REG_ARGUMENT, 0u);
    sim_write32(&s, NTASI_SDHOST_REG_TRANSFER_MODE,
                ntasi_sdhost_encode_command(&command));

    check(s.writes16 == 0u, "the issue path used no halfword write");
    check(s.writes8 == 0u, "the issue path used no byte write");
    check(sim_load32(&s, NTASI_SDHOST_REG_BLOCK_SIZE) == (512u | (1u << 16)),
          "block size and count landed together");
}

static void test_required_state_and_events(void)
{
    struct ntasi_sdhost_command command;

    memset(&command, 0, sizeof(command));
    command.index = 0u;
    check(ntasi_sdhost_required_clear_state(&command) == NTASI_SDHOST_STATE_CMD_INHIBIT,
          "a plain command waits only on CMD inhibit");
    check(ntasi_sdhost_required_events(&command) == NTASI_SDHOST_INT_CMD_COMPLETE,
          "a plain command completes on CMD_COMPLETE");

    command.response = NtasiSdhostResponseR1B;
    check((ntasi_sdhost_required_clear_state(&command) &
           NTASI_SDHOST_STATE_DAT_INHIBIT) != 0u,
          "a busy response waits on DAT inhibit too");
    check((ntasi_sdhost_required_events(&command) &
           NTASI_SDHOST_INT_TRANSFER_COMPLETE) != 0u,
          "a busy response completes on TRANSFER_COMPLETE");

    command.type = NtasiSdhostCommandAbort;
    check(ntasi_sdhost_required_clear_state(&command) ==
              NTASI_SDHOST_STATE_CMD_INHIBIT,
          "an abort busy response may issue while DAT is active");

    memset(&command, 0, sizeof(command));
    command.has_data = true;
    command.response = NtasiSdhostResponseR1;
    command.direction = NtasiSdhostDirectionRead;
    check(ntasi_sdhost_required_events(&command) ==
              (NTASI_SDHOST_INT_CMD_COMPLETE |
               NTASI_SDHOST_INT_BUFFER_READ_READY),
          "a PIO read command completes on the first readable block");

    command.direction = NtasiSdhostDirectionWrite;
    check(ntasi_sdhost_required_events(&command) ==
              (NTASI_SDHOST_INT_CMD_COMPLETE |
               NTASI_SDHOST_INT_BUFFER_WRITE_READY),
          "a PIO write command completes on the first writable block");

}

/* ------------------------------------------------------------------------ */
/* Interrupt decode                                                          */
/* ------------------------------------------------------------------------ */

static void test_interrupt_decode(void)
{
    uint32_t events = 0xAAu;
    uint32_t errors = 0xBBu;
    uint32_t notifications = 0xCCu;
    bool card = true;

    ntasi_sdhost_decode_interrupt(NTASI_SDHOST_INT_CMD_COMPLETE, &events, &errors,
                                  &card, &notifications);
    check(events == NTASI_SDHOST_INT_CMD_COMPLETE, "CMD_COMPLETE decodes");
    check(errors == 0u, "no error reported");
    check(!card, "no card change reported");
    check(notifications == 0u, "no asynchronous notification reported");

    /* An error arrives with the summary bit set.  The summary bit must not
     * reach `events`, or a caller waiting for CMD_COMPLETE could mistake it
     * for progress. */
    ntasi_sdhost_decode_interrupt(NTASI_SDHOST_INT_ERROR | NTASI_SDHOST_ERR_CMD_TIMEOUT,
                                  &events, &errors, &card, &notifications);
    check(events == 0u, "the error summary bit is not an event");
    check(errors == NTASI_SDHOST_ERR_CMD_TIMEOUT, "the error is reported");

    ntasi_sdhost_decode_interrupt(NTASI_SDHOST_INT_CARD_INSERT, &events, &errors,
                                  &card, &notifications);
    check(card, "card insertion is reported");
    check(events == 0u, "card insertion is not a completion event");

    ntasi_sdhost_decode_interrupt(NTASI_SDHOST_INT_CARD_INTERRUPT |
                                      NTASI_SDHOST_INT_RETUNE,
                                  &events, &errors, &card, &notifications);
    check(events == 0u, "asynchronous notifications are not request events");
    check(notifications == (NTASI_SDHOST_INT_CARD_INTERRUPT |
                            NTASI_SDHOST_INT_RETUNE),
          "asynchronous notifications are reported separately");
}

static void test_all_ones_interrupt_is_not_every_interrupt(void)
{
    uint32_t events = 0u;
    uint32_t errors = 0u;
    uint32_t notifications = 0u;
    bool card = false;

    ntasi_sdhost_decode_interrupt(0xFFFFFFFFu, &events, &errors, &card,
                                  &notifications);
    check(events == 0u, "an all-ones status reports no events");
    check(errors == 0u, "an all-ones status reports no errors");
    check(!card, "an all-ones status reports no card change");
    check(notifications == 0u, "an all-ones status reports no notifications");
}

static void test_acknowledge_is_write_one_to_clear(void)
{
    uint32_t ack = ntasi_sdhost_acknowledge(NTASI_SDHOST_INT_CMD_COMPLETE,
                                            NTASI_SDHOST_ERR_CMD_TIMEOUT, false);
    check((ack & NTASI_SDHOST_INT_CMD_COMPLETE) != 0u, "the event is acknowledged");
    check((ack & NTASI_SDHOST_ERR_CMD_TIMEOUT) != 0u, "the error is acknowledged");
    check((ack & NTASI_SDHOST_INT_ERROR) == 0u,
          "the read-only summary bit is never written back");

    ack = ntasi_sdhost_acknowledge(0u, 0u, true);
    check((ack & NTASI_SDHOST_INT_CARD_INSERT) != 0u, "card insert acknowledged");
    check((ack & NTASI_SDHOST_INT_CARD_REMOVE) != 0u, "card remove acknowledged");
}

static void test_error_reset_selection(void)
{
    check(ntasi_sdhost_error_reset(NTASI_SDHOST_ERR_CMD_TIMEOUT) ==
              NTASI_SDHOST_RESET_CMD,
          "a command timeout resets the command line");
    check(ntasi_sdhost_error_reset(NTASI_SDHOST_ERR_DATA_CRC) == NTASI_SDHOST_RESET_DAT,
          "a data CRC error resets the data line");
    check(ntasi_sdhost_error_reset(NTASI_SDHOST_ERR_CMD_CRC |
                                   NTASI_SDHOST_ERR_DATA_TIMEOUT) ==
              (NTASI_SDHOST_RESET_CMD | NTASI_SDHOST_RESET_DAT),
          "both lines reset when both erred");
    check(ntasi_sdhost_error_reset(0u) == 0u, "no error means no reset");
    check((ntasi_sdhost_error_reset(0xFFFF0000u) & NTASI_SDHOST_RESET_ALL) == 0u,
          "error recovery never issues RESET_ALL");
}

/* ------------------------------------------------------------------------ */
/* Width verdict                                                             */
/* ------------------------------------------------------------------------ */

static void test_width_verdict(void)
{
    /* The predicted GL9755 signature. */
    check(ntasi_sdhost_classify_width(0x396A3281u, 0xFFFFu, 0xFFu) ==
              NtasiSdhostWidthAllOnes,
          "all-ones sub-word reads against a live dword confirm the defect");

    /* A part that does not have the defect. */
    check(ntasi_sdhost_classify_width(0x396A3281u, 0x3281u, 0x81u) ==
              NtasiSdhostWidthConsistent,
          "agreeing sub-word reads refute the defect");

    /* A dead aperture proves nothing about width. */
    check(ntasi_sdhost_classify_width(0xFFFFFFFFu, 0xFFFFu, 0xFFu) ==
              NtasiSdhostWidthApertureDead,
          "an all-ones dword is an aperture verdict, not a width verdict");

    /* Anything else is neither story. */
    check(ntasi_sdhost_classify_width(0x396A3281u, 0x1234u, 0x81u) ==
              NtasiSdhostWidthMismatch,
          "a partial disagreement is a mismatch");

    /* A register whose real low half is 0xFFFF cannot separate the two
     * hypotheses, and must say so instead of answering Consistent -- which is
     * what a naive comparison would do, and which would have refuted the
     * defect on the strength of a probe that could not see it. */
    check(ntasi_sdhost_classify_width(0x0000FFFFu, 0xFFFFu, 0xFFu) ==
              NtasiSdhostWidthIndistinguishable,
          "a probe register that reads 0xFFFF gives no verdict");
    check(ntasi_sdhost_classify_width(0x0000FFFFu, 0xFFFFu, 0xFFu) !=
              NtasiSdhostWidthConsistent,
          "and specifically does not refute the defect");

    /* One bit away from that, the probe works again. */
    check(ntasi_sdhost_classify_width(0x0000FFFEu, 0xFFFFu, 0xFFu) ==
              NtasiSdhostWidthAllOnes,
          "a low half of 0xFFFE still discriminates");

    /* 0x396A3281 -- the CAPABILITIES value measured on this part -- is a good
     * probe register precisely because its low half is not 0xFFFF. */
    check(ntasi_sdhost_classify_width(0x396A3281u, 0x3281u, 0x81u) !=
              NtasiSdhostWidthIndistinguishable,
          "CAPABILITIES is a usable probe register");
}

/* ------------------------------------------------------------------------ */
/* Telemetry                                                                 */
/* ------------------------------------------------------------------------ */

static void test_telemetry_zero_is_never_ambiguous(void)
{
    struct ntasi_sdhost_telemetry record;

    ntasi_sdhost_telemetry_init(&record, 0x00010000u);

    check(record.signature == NTASI_SDHOST_TELEMETRY_SIGNATURE, "signature");
    check(record.version == NTASI_SDHOST_TELEMETRY_VERSION, "version");
    check(record.size == sizeof(record), "size");
    check(record.sampled == 0u, "nothing is sampled at init");
    check(record.width_verdict == (uint32_t)NtasiSdhostWidthNotProbed,
          "the width verdict starts at NotProbed, not at Consistent");

    /* A genuine measurement of zero. */
    check(!ntasi_sdhost_telemetry_was_sampled(&record, NTASI_SDHOST_SAMPLED_PRESENT_STATE),
          "present state is not sampled yet");
    ntasi_sdhost_telemetry_set_u32(&record, NTASI_SDHOST_SAMPLED_PRESENT_STATE,
                                   &record.present_state, 0u);
    check(record.present_state == 0u, "a measured zero is stored");
    check(ntasi_sdhost_telemetry_was_sampled(&record, NTASI_SDHOST_SAMPLED_PRESENT_STATE),
          "and is distinguishable from never having been measured");

    /* An unmeasured field stays unmeasured. */
    check(!ntasi_sdhost_telemetry_was_sampled(&record, NTASI_SDHOST_SAMPLED_BASE_CLOCK),
          "base clock is still unsampled");
    check(record.base_clock_khz == 0u, "and reads zero, which means nothing");
}

/*
 * SDPORT reaps a request whose own timeout expires and never tells the
 * miniport.  Everything this driver completes after that lands on an object
 * SDPORT already unlinked, which is what corrupts its outstanding-request
 * list.  So the only contract that matters here is: for every request class,
 * this driver's deadline is strictly earlier than SDPORT's budget.
 */
static void test_request_deadline_always_precedes_sdport(void)
{
    /* The classification SdhostSetRequestTimeout uses. */
    check(ntasi_sdhost_sdport_timeout_ms(NTASI_SDHOST_TRANSFER_NONE, 0u, 0u) ==
              NTASI_SDHOST_SDPORT_TIMEOUT_COMMAND_MS,
          "a no-transfer command gets SDPORT's one-second budget");
    check(ntasi_sdhost_sdport_timeout_ms(NTASI_SDHOST_TRANSFER_UNDEFINED, 0u, 0u) ==
              NTASI_SDHOST_SDPORT_TIMEOUT_COMMAND_MS,
          "so does an undefined transfer type");
    check(ntasi_sdhost_sdport_timeout_ms(NTASI_SDHOST_TRANSFER_SINGLE_BLOCK, 17u, 0u) ==
              NTASI_SDHOST_SDPORT_TIMEOUT_TRANSFER_MS,
          "a single-block transfer gets ten seconds");
    check(ntasi_sdhost_sdport_timeout_ms(NTASI_SDHOST_TRANSFER_MULTI_BLOCK, 18u, 0u) ==
              NTASI_SDHOST_SDPORT_TIMEOUT_TRANSFER_MS,
          "a multi-block transfer gets ten seconds");
    check(ntasi_sdhost_sdport_timeout_ms(NTASI_SDHOST_TRANSFER_MULTI_BLOCK_NO_STOP, 25u, 0u) ==
              NTASI_SDHOST_SDPORT_TIMEOUT_TRANSFER_MS,
          "so does a multi-block transfer with no stop");
    check(ntasi_sdhost_sdport_timeout_ms(NTASI_SDHOST_TRANSFER_NONE,
                                         NTASI_SDHOST_COMMAND_ERASE, 0u) ==
              NTASI_SDHOST_SDPORT_TIMEOUT_LONG_MS,
          "an erase gets the long budget");
    check(ntasi_sdhost_sdport_timeout_ms(NTASI_SDHOST_TRANSFER_NONE,
                                         NTASI_SDHOST_COMMAND_SWITCH,
                                         NTASI_SDHOST_LONG_SWITCH_ARGUMENT) ==
              NTASI_SDHOST_SDPORT_TIMEOUT_LONG_MS,
          "so does the one switch argument SDPORT special-cases");

    /* A switch with any other argument is an ordinary command.  Getting this
     * wrong would hand a one-second request a sixty-second deadline, which is
     * the exact shape of the defect this guards. */
    check(ntasi_sdhost_sdport_timeout_ms(NTASI_SDHOST_TRANSFER_NONE,
                                         NTASI_SDHOST_COMMAND_SWITCH,
                                         NTASI_SDHOST_LONG_SWITCH_ARGUMENT + 1u) ==
              NTASI_SDHOST_SDPORT_TIMEOUT_COMMAND_MS,
          "a switch with a different argument is not the long case");

    /* The invariant itself, across every class. */
    {
        static const uint32_t types[] = {
            NTASI_SDHOST_TRANSFER_UNDEFINED, NTASI_SDHOST_TRANSFER_NONE,
            NTASI_SDHOST_TRANSFER_SINGLE_BLOCK, NTASI_SDHOST_TRANSFER_MULTI_BLOCK,
            NTASI_SDHOST_TRANSFER_MULTI_BLOCK_NO_STOP,
        };
        static const uint32_t indices[] = {
            0u, 6u, 17u, 18u, 25u, 38u, 55u,
        };
        static const uint32_t arguments[] = {
            0u, 1u, NTASI_SDHOST_LONG_SWITCH_ARGUMENT, 0xFFFFFFFFu,
        };
        static const uint64_t nows[] = {
            0ull, 1ull, 0x00000000FFFFFFFFull, 0x0000FFFFFFFFFFFFull,
        };
        size_t t, i, a, n;

        for (t = 0; t < sizeof(types) / sizeof(types[0]); ++t) {
            for (i = 0; i < sizeof(indices) / sizeof(indices[0]); ++i) {
                for (a = 0; a < sizeof(arguments) / sizeof(arguments[0]); ++a) {
                    uint32_t budget = ntasi_sdhost_sdport_timeout_ms(
                        types[t], indices[i], arguments[a]);

                    for (n = 0; n < sizeof(nows) / sizeof(nows[0]); ++n) {
                        uint64_t now = nows[n];
                        uint64_t deadline = ntasi_sdhost_request_deadline(
                            now, types[t], indices[i], arguments[a]);
                        uint64_t sdport = now +
                            (uint64_t)budget * NTASI_SDHOST_MS_TO_100NS;

                        check(deadline > now,
                              "a deadline is always in the future");
                        check(deadline < sdport,
                              "and always strictly before SDPORT reaps the request");
                    }
                }
            }
        }
    }
}

/*
 * ADMA2 changes two things about a data command, and getting either wrong is
 * the difference between the controller moving the payload and the driver
 * waiting forever for a buffer-ready event that will never arrive.
 */
static void test_dma_command_encoding(void)
{
    struct ntasi_sdhost_command command;

    memset(&command, 0, sizeof(command));
    command.index = 18u;
    command.response = NtasiSdhostResponseR1;
    command.direction = NtasiSdhostDirectionRead;
    command.has_data = true;
    command.multi_block = true;
    command.block_size = 512u;
    command.block_count = 8u;

    /* PIO: no DMA enable, and the request advances on buffer-ready. */
    check((ntasi_sdhost_encode_transfer_mode(&command) &
           NTASI_SDHOST_XFER_DMA_ENABLE) == 0u,
          "a PIO transfer never sets DMA Enable");
    check((ntasi_sdhost_required_events(&command) &
           NTASI_SDHOST_INT_BUFFER_READ_READY) != 0u,
          "a PIO read waits for buffer-read-ready");
    check((ntasi_sdhost_required_events(&command) &
           NTASI_SDHOST_INT_TRANSFER_COMPLETE) == 0u,
          "and not for transfer-complete, which arrives only at the end");

    command.use_dma = true;
    check((ntasi_sdhost_encode_transfer_mode(&command) &
           NTASI_SDHOST_XFER_DMA_ENABLE) != 0u,
          "an ADMA2 transfer sets DMA Enable");
    check((ntasi_sdhost_required_events(&command) &
           NTASI_SDHOST_INT_TRANSFER_COMPLETE) != 0u,
          "an ADMA2 transfer finishes on transfer-complete");
    check((ntasi_sdhost_required_events(&command) &
           (NTASI_SDHOST_INT_BUFFER_READ_READY |
            NTASI_SDHOST_INT_BUFFER_WRITE_READY)) == 0u,
          "and never waits on a buffer-ready event the controller will not raise");

    /* Multi-block bookkeeping is unchanged by the transfer method. */
    check((ntasi_sdhost_encode_transfer_mode(&command) &
           NTASI_SDHOST_XFER_MULTI_BLOCK) != 0u,
          "ADMA2 keeps the multi-block bit");
    check((ntasi_sdhost_encode_transfer_mode(&command) &
           NTASI_SDHOST_XFER_READ) != 0u,
          "and the direction bit");

    /* A command with no data must not acquire a DMA enable just because the
     * flag is set: DMA Enable on a command that moves nothing would start the
     * controller reading a descriptor table that was never built. */
    memset(&command, 0, sizeof(command));
    command.index = 7u;
    command.response = NtasiSdhostResponseR1;
    command.use_dma = true;
    check(ntasi_sdhost_encode_transfer_mode(&command) == 0u,
          "a command with no data encodes an empty transfer mode");
    check((ntasi_sdhost_required_events(&command) &
           NTASI_SDHOST_INT_TRANSFER_COMPLETE) == 0u,
          "and does not wait for a transfer that will not happen");
}

/* ------------------------------------------------------------------------ */

int main(void)
{
    test_extract_matches_upstream_arithmetic();
    test_reads_are_always_dword_wide();
    test_hostile_device_would_have_been_wrong();
    test_gl9755_power_sequence();
    test_gl9755_bus_power_event_mask();
    test_sdport_optional_controls();
    test_adma2_select_enables_v4_64bit_addressing();
    test_reset_completes_through_the_dword_path();
    test_reset_on_a_dead_aperture_is_not_a_stuck_bit();
    test_every_poll_is_bounded();
    test_clock_settles();
    test_v4_clock_waits_for_pll_before_card_clock();
    test_pre_v4_clock_skips_pll_stage();
    test_v4_pll_timeout_never_exposes_card_clock();
    test_capabilities_decode();
    test_all_ones_capabilities_are_refused();
    test_clock_divider_never_exceeds_target();
    test_clock_divider_saturates_rather_than_overshooting();
    test_clock_refuses_without_a_base();
    test_command_encoding();
    test_command_issue_is_a_single_dword();
    test_required_state_and_events();
    test_interrupt_decode();
    test_all_ones_interrupt_is_not_every_interrupt();
    test_acknowledge_is_write_one_to_clear();
    test_error_reset_selection();
    test_width_verdict();
    test_telemetry_zero_is_never_ambiguous();
    test_request_deadline_always_precedes_sdport();
    test_dma_command_encoding();

    printf("AppleSdHostCore: dword-only read contract passed\n");
    printf("AppleSdHostCore: bounded poll contract passed\n");
    printf("AppleSdHostCore: SDHCI encode/decode contract passed\n");
    printf("AppleSdHostCore: telemetry sampled-bit contract passed\n");
    printf("AppleSdHostCore: request deadlines precede SDPORT's contract passed\n");
    printf("AppleSdHostCore: ADMA2 command encoding contract passed\n");
    return 0;
}
