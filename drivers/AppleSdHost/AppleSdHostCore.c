/* SPDX-License-Identifier: MIT
 *
 * AppleSdHostCore -- see AppleSdHostCore.h for why this exists and why the
 * bus vtable has no sub-word read member.
 */

#include "AppleSdHostCore.h"

#include <string.h>

/* ------------------------------------------------------------------------ */
/* Access width                                                              */
/* ------------------------------------------------------------------------ */

uint16_t ntasi_sdhost_extract16(uint32_t dword, uint32_t offset)
{
    /* (offset & 2) * 8 is 0 or 16.  Using `offset & 3` would give the same
     * answer for any legal 2-aligned offset, but would silently produce a
     * shift of 8 or 24 for a misaligned one, so the mask is the narrower of
     * the two on purpose. */
    return (uint16_t)((dword >> ((offset & 2u) * 8u)) & 0xFFFFu);
}

uint8_t ntasi_sdhost_extract8(uint32_t dword, uint32_t offset)
{
    return (uint8_t)((dword >> ((offset & 3u) * 8u)) & 0xFFu);
}

uint32_t ntasi_sdhost_read32(const struct ntasi_sdhost_bus *bus, uint32_t offset)
{
    if (bus == NULL || bus->read32 == NULL) {
        return 0xFFFFFFFFu;
    }
    return bus->read32(bus->context, offset & ~3u);
}

uint16_t ntasi_sdhost_read16(const struct ntasi_sdhost_bus *bus, uint32_t offset)
{
    return ntasi_sdhost_extract16(ntasi_sdhost_read32(bus, offset), offset);
}

uint8_t ntasi_sdhost_read8(const struct ntasi_sdhost_bus *bus, uint32_t offset)
{
    return ntasi_sdhost_extract8(ntasi_sdhost_read32(bus, offset), offset);
}

void ntasi_sdhost_write32(const struct ntasi_sdhost_bus *bus,
                          uint32_t offset,
                          uint32_t value)
{
    if (bus != NULL && bus->write32 != NULL) {
        bus->write32(bus->context, offset & ~3u, value);
    }
}

void ntasi_sdhost_write16(const struct ntasi_sdhost_bus *bus,
                          uint32_t offset,
                          uint16_t value)
{
    if (bus != NULL && bus->write16 != NULL) {
        bus->write16(bus->context, offset & ~1u, value);
    }
}

void ntasi_sdhost_write8(const struct ntasi_sdhost_bus *bus,
                         uint32_t offset,
                         uint8_t value)
{
    if (bus != NULL && bus->write8 != NULL) {
        bus->write8(bus->context, offset, value);
    }
}

void ntasi_sdhost_stall(const struct ntasi_sdhost_bus *bus, uint32_t microseconds)
{
    if (bus != NULL && bus->stall != NULL) {
        bus->stall(bus->context, microseconds);
    }
}

bool ntasi_sdhost_gl9755_power_sequence(
    uint8_t voltage,
    struct ntasi_sdhost_power_sequence *sequence)
{
    if (sequence == NULL ||
        (voltage != NTASI_SDHOST_POWER_330 &&
         voltage != NTASI_SDHOST_POWER_300)) {
        return false;
    }

    sequence->main_rail = (uint8_t)(voltage | NTASI_SDHOST_POWER_ON);
    sequence->both_rails = (uint8_t)(sequence->main_rail |
                                     NTASI_SDHOST_POWER_VDD2_ON |
                                     NTASI_SDHOST_POWER_VDD2_180);
    return true;
}

void ntasi_sdhost_set_bus_power_event(const struct ntasi_sdhost_bus *bus,
                                      bool enabled)
{
    uint32_t status_enable = ntasi_sdhost_read32(
        bus, NTASI_SDHOST_REG_INT_STATUS_ENABLE);

    if (enabled) {
        status_enable |= NTASI_SDHOST_ERR_CURRENT_LIMIT;
    } else {
        status_enable &= ~NTASI_SDHOST_ERR_CURRENT_LIMIT;
    }
    ntasi_sdhost_write32(bus, NTASI_SDHOST_REG_INT_STATUS_ENABLE,
                         status_enable);
}

void ntasi_sdhost_set_preset_value(const struct ntasi_sdhost_bus *bus,
                                   bool enabled)
{
    uint16_t control = ntasi_sdhost_read16(bus,
                                           NTASI_SDHOST_REG_HOST_CONTROL2);

    control &= (uint16_t)~NTASI_SDHOST_CTRL2_PRESET_ENABLE;
    if (enabled) {
        control |= NTASI_SDHOST_CTRL2_PRESET_ENABLE;
    }
    ntasi_sdhost_write16(bus, NTASI_SDHOST_REG_HOST_CONTROL2, control);
}

void ntasi_sdhost_set_adma2_select(const struct ntasi_sdhost_bus *bus,
                                   bool enabled)
{
    uint8_t control = ntasi_sdhost_read8(bus, NTASI_SDHOST_REG_HOST_CONTROL);
    uint16_t control2 = ntasi_sdhost_read16(bus, NTASI_SDHOST_REG_HOST_CONTROL2);

    control &= (uint8_t)~NTASI_SDHOST_CTRL_DMA_MASK;
    if (enabled) {
        control |= NTASI_SDHOST_CTRL_DMA_ADMA2;
        control2 |= (uint16_t)(NTASI_SDHOST_CTRL2_V4_MODE |
                               NTASI_SDHOST_CTRL2_64BIT_ADDR);
    } else {
        control2 &= (uint16_t)~NTASI_SDHOST_CTRL2_64BIT_ADDR;
    }
    ntasi_sdhost_write16(bus, NTASI_SDHOST_REG_HOST_CONTROL2, control2);
    ntasi_sdhost_write8(bus, NTASI_SDHOST_REG_HOST_CONTROL, control);
}

void ntasi_sdhost_set_high_speed(const struct ntasi_sdhost_bus *bus,
                                 bool enabled)
{
    uint8_t control = ntasi_sdhost_read8(bus, NTASI_SDHOST_REG_HOST_CONTROL);

    control &= (uint8_t)~NTASI_SDHOST_CTRL_HIGH_SPEED;
    if (enabled) {
        control |= NTASI_SDHOST_CTRL_HIGH_SPEED;
    }
    ntasi_sdhost_write8(bus, NTASI_SDHOST_REG_HOST_CONTROL, control);
}

void ntasi_sdhost_set_block_gap_interrupt(const struct ntasi_sdhost_bus *bus,
                                          bool enabled)
{
    uint8_t control = ntasi_sdhost_read8(bus,
                                         NTASI_SDHOST_REG_BLOCK_GAP_CONTROL);

    control &= (uint8_t)~NTASI_SDHOST_BLOCK_GAP_INTERRUPT;
    if (enabled) {
        control |= NTASI_SDHOST_BLOCK_GAP_INTERRUPT;
    }
    ntasi_sdhost_write8(bus, NTASI_SDHOST_REG_BLOCK_GAP_CONTROL, control);
}

/* ------------------------------------------------------------------------ */
/* Capability decode                                                         */
/* ------------------------------------------------------------------------ */

bool ntasi_sdhost_decode_caps(uint32_t capabilities,
                              uint32_t capabilities2,
                              uint8_t spec_version,
                              struct ntasi_sdhost_caps *out)
{
    uint32_t base;
    uint32_t timeout;
    uint32_t block;

    if (out == NULL) {
        return false;
    }

    memset(out, 0, sizeof(*out));

    /* An all-ones capability word is what a non-decoding aperture reads back
     * as.  Refuse it rather than reporting a 1023 MHz base clock and a
     * controller that supports everything. */
    if (capabilities == 0xFFFFFFFFu) {
        return false;
    }

    out->spec_version = spec_version;

    /* Base clock: bits 15:8 in spec 2.00, widened to bits 15:8 with an
     * additional MHz unit in 3.00+.  Both encodings are in MHz here. */
    base = (capabilities >> 8) & 0xFFu;
    if (spec_version >= NTASI_SDHOST_SPEC_VERSION_300) {
        base = (capabilities >> 8) & 0xFFu;
    }
    if (base != 0u) {
        out->base_clock_khz = base * 1000u;
        out->base_clock_sampled = true;
    }

    timeout = capabilities & 0x3Fu;
    if (timeout != 0u) {
        out->timeout_clock_khz = ((capabilities & 0x80u) != 0u)
                                     ? timeout * 1000u
                                     : timeout;
    }

    block = (capabilities >> 16) & 0x3u;
    switch (block) {
    case 0u:
        out->max_block_size = 512u;
        break;
    case 1u:
        out->max_block_size = 1024u;
        break;
    case 2u:
        out->max_block_size = 2048u;
        break;
    default:
        /* 3 is reserved.  Fall back to the smallest legal size rather than
         * inventing one. */
        out->max_block_size = 512u;
        break;
    }

    out->high_speed = (capabilities & 0x00200000u) != 0u;
    out->sdma = (capabilities & 0x00400000u) != 0u;
    out->adma2 = (capabilities & 0x00080000u) != 0u;
    out->address_64bit = (capabilities & 0x10000000u) != 0u;
    out->voltage_33 = (capabilities & 0x01000000u) != 0u;
    out->voltage_30 = (capabilities & 0x02000000u) != 0u;
    out->voltage_18 = (capabilities & 0x04000000u) != 0u;

    if (capabilities2 != 0xFFFFFFFFu) {
        out->sdr50 = (capabilities2 & 0x00000001u) != 0u;
        out->sdr104 = (capabilities2 & 0x00000002u) != 0u;
        out->ddr50 = (capabilities2 & 0x00000004u) != 0u;
    }

    return true;
}

/* ------------------------------------------------------------------------ */
/* Clock                                                                     */
/* ------------------------------------------------------------------------ */

uint16_t ntasi_sdhost_clock_control(uint32_t base_clock_khz,
                                    uint32_t target_khz,
                                    uint8_t spec_version,
                                    uint32_t *actual_khz)
{
    uint32_t divisor = 0u;
    uint32_t produced;
    uint16_t control;

    if (actual_khz != NULL) {
        *actual_khz = 0u;
    }

    if (base_clock_khz == 0u || target_khz == 0u) {
        /* No base clock means we never measured one; refuse to invent a
         * divider.  The caller must treat a zero return as "do not program
         * the clock". */
        return 0u;
    }

    if (spec_version >= NTASI_SDHOST_SPEC_VERSION_300) {
        /* 10-bit divided clock: the field holds N where the divisor is 2*N,
         * and N == 0 means "base clock, undivided". */
        if (base_clock_khz > target_khz) {
            for (divisor = 1u; divisor < 1024u; ++divisor) {
                if ((base_clock_khz / (2u * divisor)) <= target_khz) {
                    break;
                }
            }
            if (divisor >= 1024u) {
                divisor = 1023u;
            }
        }
        produced = (divisor == 0u) ? base_clock_khz : base_clock_khz / (2u * divisor);
        control = (uint16_t)(((divisor & 0xFFu) << 8) | (((divisor >> 8) & 0x3u) << 6));
    } else {
        /* 8-bit divided clock: the field is a one-hot power of two. */
        uint32_t candidate;
        for (candidate = 1u; candidate < 256u; candidate <<= 1) {
            if ((base_clock_khz / candidate) <= target_khz) {
                break;
            }
        }
        if (candidate >= 256u) {
            candidate = 128u;
        }
        divisor = candidate >> 1;
        produced = base_clock_khz / (candidate == 0u ? 1u : candidate);
        control = (uint16_t)((divisor & 0xFFu) << 8);
    }

    if (actual_khz != NULL) {
        *actual_khz = produced;
    }

    return (uint16_t)(control | NTASI_SDHOST_CLOCK_INTERNAL_ENABLE);
}

/* ------------------------------------------------------------------------ */
/* Command encoding                                                          */
/* ------------------------------------------------------------------------ */

uint16_t ntasi_sdhost_encode_transfer_mode(const struct ntasi_sdhost_command *command)
{
    uint16_t mode = 0u;

    if (command == NULL || !command->has_data) {
        return 0u;
    }

    if (command->direction == NtasiSdhostDirectionRead) {
        mode |= NTASI_SDHOST_XFER_READ;
    }

    if (command->multi_block) {
        mode |= NTASI_SDHOST_XFER_MULTI_BLOCK;
        mode |= NTASI_SDHOST_XFER_BLOCK_COUNT_ENABLE;
        if (command->auto_cmd12) {
            mode |= NTASI_SDHOST_XFER_AUTO_CMD12;
        } else if (command->auto_cmd23) {
            mode |= NTASI_SDHOST_XFER_AUTO_CMD23;
        }
    }

    /* Set only when the WDK-facing driver has put the GL9755's dart-apcie1
     * stream into full bypass, so the controller's scatter/gather addresses
     * reach memory untranslated. */
    if (command->use_dma) {
        mode |= NTASI_SDHOST_XFER_DMA_ENABLE;
    }

    return mode;
}

uint16_t ntasi_sdhost_encode_command_word(const struct ntasi_sdhost_command *command)
{
    uint16_t word;
    uint16_t response;

    if (command == NULL) {
        return 0u;
    }

    switch (command->response) {
    case NtasiSdhostResponseNone:
        response = NTASI_SDHOST_CMD_RESPONSE_NONE;
        break;
    case NtasiSdhostResponseR2:
        response = NTASI_SDHOST_CMD_RESPONSE_136 | NTASI_SDHOST_CMD_CRC_CHECK;
        break;
    case NtasiSdhostResponseR3:
    case NtasiSdhostResponseR4:
        /* R3/R4 carry no CRC and no index. */
        response = NTASI_SDHOST_CMD_RESPONSE_48;
        break;
    case NtasiSdhostResponseR1B:
    case NtasiSdhostResponseR5B:
        response = NTASI_SDHOST_CMD_RESPONSE_48_BUSY |
                   NTASI_SDHOST_CMD_CRC_CHECK |
                   NTASI_SDHOST_CMD_INDEX_CHECK;
        break;
    default:
        response = NTASI_SDHOST_CMD_RESPONSE_48 |
                   NTASI_SDHOST_CMD_CRC_CHECK |
                   NTASI_SDHOST_CMD_INDEX_CHECK;
        break;
    }

    word = (uint16_t)(((uint16_t)command->index & 0x3Fu) << 8);
    word |= (uint16_t)(((uint16_t)command->type & 0x3u) << 6);
    word |= response;
    if (command->has_data) {
        word |= NTASI_SDHOST_CMD_DATA_PRESENT;
    }

    return word;
}

uint32_t ntasi_sdhost_encode_command(const struct ntasi_sdhost_command *command)
{
    uint32_t mode = ntasi_sdhost_encode_transfer_mode(command);
    uint32_t word = ntasi_sdhost_encode_command_word(command);
    return (mode & 0xFFFFu) | (word << 16);
}

uint32_t ntasi_sdhost_encode_block(uint16_t block_size, uint16_t block_count)
{
    /* BLOCK_SIZE bits 14:12 are the SDMA boundary; PIO leaves them zero.
     * Bits 11:0 are the transfer block size. */
    return ((uint32_t)block_size & 0x0FFFu) | ((uint32_t)block_count << 16);
}

uint32_t ntasi_sdhost_required_clear_state(const struct ntasi_sdhost_command *command)
{
    uint32_t mask = NTASI_SDHOST_STATE_CMD_INHIBIT;

    if (command == NULL) {
        return mask;
    }

    /* An abort is explicitly allowed while DAT is active.  Requiring
     * DAT_INHIBIT to clear before CMD12 would make the command that stops a
     * transfer wait for that same transfer to stop itself. */
    if (command->type != NtasiSdhostCommandAbort &&
        (command->has_data || command->response == NtasiSdhostResponseR1B ||
         command->response == NtasiSdhostResponseR5B)) {
        mask |= NTASI_SDHOST_STATE_DAT_INHIBIT;
    }

    return mask;
}

uint32_t ntasi_sdhost_required_events(const struct ntasi_sdhost_command *command)
{
    uint32_t events = NTASI_SDHOST_INT_CMD_COMPLETE;

    if (command == NULL) {
        return events;
    }

    if (command->has_data) {
        /* Under ADMA2 the controller moves every block itself, so there is no
         * per-block buffer-ready event to wait for and no StartTransfer
         * continuation: the whole request finishes on TRANSFER_COMPLETE. */
        events |= command->use_dma
                      ? NTASI_SDHOST_INT_TRANSFER_COMPLETE
                      : (command->direction == NtasiSdhostDirectionRead
                             ? NTASI_SDHOST_INT_BUFFER_READ_READY
                             : NTASI_SDHOST_INT_BUFFER_WRITE_READY);
    } else if (command->response == NtasiSdhostResponseR1B ||
               command->response == NtasiSdhostResponseR5B) {
        /* A busy response completes with TRANSFER_COMPLETE even though no
         * data moves. */
        events |= NTASI_SDHOST_INT_TRANSFER_COMPLETE;
    }

    return events;
}

/* ------------------------------------------------------------------------ */
/* Interrupt decode                                                          */
/* ------------------------------------------------------------------------ */

void ntasi_sdhost_decode_interrupt(uint32_t raw,
                                   uint32_t *events,
                                   uint32_t *errors,
                                   bool *card_change,
                                   uint32_t *notifications)
{
    uint32_t normal;
    uint32_t error;
    uint32_t asynchronous;

    if (raw == 0xFFFFFFFFu) {
        /* Not a measurement.  An aperture that is not decoding reads as all
         * ones, and reporting that as "every interrupt fired at once" would
         * be the worst possible failure mode. */
        raw = 0u;
    }

    normal = raw & NTASI_SDHOST_INT_NORMAL_MASK;
    error = raw & NTASI_SDHOST_ERR_MASK;
    asynchronous = normal & (NTASI_SDHOST_INT_CARD_INTERRUPT |
                             NTASI_SDHOST_INT_RETUNE);

    if (card_change != NULL) {
        *card_change = (normal & (NTASI_SDHOST_INT_CARD_INSERT |
                                  NTASI_SDHOST_INT_CARD_REMOVE)) != 0u;
    }

    /* Strip every non-request bit. In particular, CARD_INTERRUPT can remain
     * asserted on this GL9755 with an ordinary memory card inserted. Treating
     * it as request progress prevents the bounded poll timeout from advancing. */
    normal &= (uint32_t)~(NTASI_SDHOST_INT_ERROR |
                          NTASI_SDHOST_INT_CARD_INSERT |
                          NTASI_SDHOST_INT_CARD_REMOVE |
                          NTASI_SDHOST_INT_CARD_INTERRUPT |
                          NTASI_SDHOST_INT_RETUNE);

    if (events != NULL) {
        *events = normal;
    }
    if (errors != NULL) {
        *errors = error;
    }
    if (notifications != NULL) {
        *notifications = asynchronous;
    }
}

uint32_t ntasi_sdhost_acknowledge(uint32_t events, uint32_t errors, bool card_change)
{
    uint32_t value = (events & NTASI_SDHOST_INT_NORMAL_MASK) |
                     (errors & NTASI_SDHOST_ERR_MASK);

    if (card_change) {
        value |= NTASI_SDHOST_INT_CARD_INSERT | NTASI_SDHOST_INT_CARD_REMOVE;
    }

    /* The error summary bit at 0x30 bit 15 is read-only -- it mirrors the
     * error half -- so never try to write it back. */
    value &= (uint32_t)~NTASI_SDHOST_INT_ERROR;

    return value;
}

uint8_t ntasi_sdhost_error_reset(uint32_t errors)
{
    uint8_t reset = 0u;

    if ((errors & (NTASI_SDHOST_ERR_CMD_TIMEOUT | NTASI_SDHOST_ERR_CMD_CRC |
                   NTASI_SDHOST_ERR_CMD_END_BIT | NTASI_SDHOST_ERR_CMD_INDEX)) != 0u) {
        reset |= NTASI_SDHOST_RESET_CMD;
    }

    if ((errors & (NTASI_SDHOST_ERR_DATA_TIMEOUT | NTASI_SDHOST_ERR_DATA_CRC |
                   NTASI_SDHOST_ERR_DATA_END_BIT | NTASI_SDHOST_ERR_ADMA |
                   NTASI_SDHOST_ERR_AUTO_CMD)) != 0u) {
        reset |= NTASI_SDHOST_RESET_DAT;
    }

    return reset;
}

/* ------------------------------------------------------------------------ */
/* Bounded polls                                                             */
/* ------------------------------------------------------------------------ */

enum ntasi_sdhost_poll ntasi_sdhost_reset(const struct ntasi_sdhost_bus *bus,
                                          uint8_t mask,
                                          uint32_t *iterations)
{
    uint32_t count = 0u;
    bool saw_real_read = false;

    if (iterations != NULL) {
        *iterations = 0u;
    }

    if (bus == NULL || mask == 0u) {
        return NtasiSdhostPollNotAttempted;
    }

    if ((mask & NTASI_SDHOST_RESET_ALL) != 0u) {
        enum ntasi_sdhost_poll clock;

        ntasi_sdhost_write16(bus, NTASI_SDHOST_REG_CLOCK_CONTROL,
                             NTASI_SDHOST_CLOCK_INTERNAL_ENABLE);
        clock = ntasi_sdhost_wait_clock(bus, iterations);
        if (clock != NtasiSdhostPollSettled) {
            return clock;
        }
        if (iterations != NULL) {
            *iterations = 0u;
        }
    }

    /* A byte write to 0x2F is safe on this part: sub-word writes are
     * unaffected by the defect that breaks sub-word reads, and writing the
     * containing dword would clobber CLOCK_CONTROL and TIMEOUT_CONTROL. */
    ntasi_sdhost_write8(bus, NTASI_SDHOST_REG_SOFTWARE_RESET, mask);

    while (count < NTASI_SDHOST_RESET_POLL_LIMIT) {
        uint32_t dword = ntasi_sdhost_read32(bus, NTASI_SDHOST_REG_CLOCK_CONTROL);
        uint8_t state;

        ++count;
        if (iterations != NULL) {
            *iterations = count;
        }

        if (dword != 0xFFFFFFFFu) {
            saw_real_read = true;
        }

        state = ntasi_sdhost_extract8(dword, NTASI_SDHOST_REG_SOFTWARE_RESET);
        if (!saw_real_read) {
            /* Every read so far has been all-ones.  Keep polling -- the
             * aperture may still be coming up -- but do not let an all-ones
             * read masquerade as "the bit is still set". */
            ntasi_sdhost_stall(bus, NTASI_SDHOST_POLL_INTERVAL_US);
            continue;
        }

        if ((state & mask) == 0u) {
            if ((mask & NTASI_SDHOST_RESET_ALL) != 0u) {
                uint16_t control2 = ntasi_sdhost_read16(
                    bus, NTASI_SDHOST_REG_HOST_CONTROL2);

                if (control2 == 0xFFFFu) {
                    return NtasiSdhostPollAllOnes;
                }
                ntasi_sdhost_write16(bus, NTASI_SDHOST_REG_HOST_CONTROL2,
                                     (uint16_t)(control2 |
                                                NTASI_SDHOST_CTRL2_V4_MODE));
            }
            return NtasiSdhostPollSettled;
        }

        ntasi_sdhost_stall(bus, NTASI_SDHOST_POLL_INTERVAL_US);
    }

    return saw_real_read ? NtasiSdhostPollTimedOut : NtasiSdhostPollAllOnes;
}

enum ntasi_sdhost_poll ntasi_sdhost_wait_state(const struct ntasi_sdhost_bus *bus,
                                               uint32_t mask,
                                               uint32_t *iterations)
{
    uint32_t count = 0u;
    bool saw_real_read = false;

    if (iterations != NULL) {
        *iterations = 0u;
    }

    if (bus == NULL) {
        return NtasiSdhostPollNotAttempted;
    }

    if (mask == 0u) {
        return NtasiSdhostPollSettled;
    }

    while (count < NTASI_SDHOST_INHIBIT_POLL_LIMIT) {
        uint32_t state = ntasi_sdhost_read32(bus, NTASI_SDHOST_REG_PRESENT_STATE);

        ++count;
        if (iterations != NULL) {
            *iterations = count;
        }

        if (state == 0xFFFFFFFFu) {
            ntasi_sdhost_stall(bus, NTASI_SDHOST_POLL_INTERVAL_US);
            continue;
        }

        saw_real_read = true;
        if ((state & mask) == 0u) {
            return NtasiSdhostPollSettled;
        }

        ntasi_sdhost_stall(bus, NTASI_SDHOST_POLL_INTERVAL_US);
    }

    return saw_real_read ? NtasiSdhostPollTimedOut : NtasiSdhostPollAllOnes;
}

enum ntasi_sdhost_poll ntasi_sdhost_wait_clock(const struct ntasi_sdhost_bus *bus,
                                               uint32_t *iterations)
{
    uint32_t count = 0u;
    bool saw_real_read = false;

    if (iterations != NULL) {
        *iterations = 0u;
    }

    if (bus == NULL) {
        return NtasiSdhostPollNotAttempted;
    }

    while (count < NTASI_SDHOST_CLOCK_POLL_LIMIT) {
        uint32_t dword = ntasi_sdhost_read32(bus, NTASI_SDHOST_REG_CLOCK_CONTROL);
        uint16_t control;

        ++count;
        if (iterations != NULL) {
            *iterations = count;
        }

        if (dword == 0xFFFFFFFFu) {
            ntasi_sdhost_stall(bus, NTASI_SDHOST_POLL_INTERVAL_US);
            continue;
        }

        saw_real_read = true;
        control = ntasi_sdhost_extract16(dword, NTASI_SDHOST_REG_CLOCK_CONTROL);
        if ((control & NTASI_SDHOST_CLOCK_INTERNAL_STABLE) != 0u) {
            return NtasiSdhostPollSettled;
        }

        ntasi_sdhost_stall(bus, NTASI_SDHOST_POLL_INTERVAL_US);
    }

    return saw_real_read ? NtasiSdhostPollTimedOut : NtasiSdhostPollAllOnes;
}

enum ntasi_sdhost_poll ntasi_sdhost_start_clock(const struct ntasi_sdhost_bus *bus,
                                                uint16_t control,
                                                bool v4_mode,
                                                uint32_t *iterations)
{
    enum ntasi_sdhost_poll result;
    uint32_t stage_iterations = 0u;
    uint32_t total_iterations = 0u;

    if (iterations != NULL) {
        *iterations = 0u;
    }
    if (bus == NULL) {
        return NtasiSdhostPollNotAttempted;
    }

    control &= (uint16_t)~(NTASI_SDHOST_CLOCK_INTERNAL_STABLE |
                           NTASI_SDHOST_CLOCK_SD_ENABLE |
                           NTASI_SDHOST_CLOCK_PLL_ENABLE);
    control |= NTASI_SDHOST_CLOCK_INTERNAL_ENABLE;
    ntasi_sdhost_write16(bus, NTASI_SDHOST_REG_CLOCK_CONTROL, control);

    result = ntasi_sdhost_wait_clock(bus, &stage_iterations);
    total_iterations += stage_iterations;
    if (result != NtasiSdhostPollSettled) {
        if (iterations != NULL) {
            *iterations = total_iterations;
        }
        return result;
    }

    if (v4_mode) {
        control = ntasi_sdhost_read16(bus, NTASI_SDHOST_REG_CLOCK_CONTROL);
        if (control == 0xFFFFu) {
            if (iterations != NULL) {
                *iterations = total_iterations;
            }
            return NtasiSdhostPollAllOnes;
        }
        control |= NTASI_SDHOST_CLOCK_PLL_ENABLE;
        control &= (uint16_t)~NTASI_SDHOST_CLOCK_INTERNAL_STABLE;
        ntasi_sdhost_write16(bus, NTASI_SDHOST_REG_CLOCK_CONTROL, control);

        result = ntasi_sdhost_wait_clock(bus, &stage_iterations);
        total_iterations += stage_iterations;
        if (result != NtasiSdhostPollSettled) {
            if (iterations != NULL) {
                *iterations = total_iterations;
            }
            return result;
        }
    }

    control = ntasi_sdhost_read16(bus, NTASI_SDHOST_REG_CLOCK_CONTROL);
    if (control == 0xFFFFu) {
        if (iterations != NULL) {
            *iterations = total_iterations;
        }
        return NtasiSdhostPollAllOnes;
    }
    control |= NTASI_SDHOST_CLOCK_SD_ENABLE;
    ntasi_sdhost_write16(bus, NTASI_SDHOST_REG_CLOCK_CONTROL, control);

    if (iterations != NULL) {
        *iterations = total_iterations;
    }
    return NtasiSdhostPollSettled;
}

/* ------------------------------------------------------------------------ */
/* Telemetry                                                                 */
/* ------------------------------------------------------------------------ */

enum ntasi_sdhost_width ntasi_sdhost_classify_width(uint32_t dword,
                                                    uint32_t half,
                                                    uint32_t byte)
{
    uint32_t expected_half;
    uint32_t expected_byte;

    if (dword == 0xFFFFFFFFu) {
        return NtasiSdhostWidthApertureDead;
    }

    expected_half = dword & 0xFFFFu;
    expected_byte = dword & 0xFFu;

    /* If the register really holds 0xFFFF in the half being probed, a correct
     * device and a device that answers all-ones produce the same two numbers.
     * Say so rather than picking whichever answer we were hoping for. */
    if (expected_half == 0xFFFFu) {
        return NtasiSdhostWidthIndistinguishable;
    }

    if (half == expected_half && byte == expected_byte) {
        return NtasiSdhostWidthConsistent;
    }

    if (half == 0xFFFFu && byte == 0xFFu) {
        return NtasiSdhostWidthAllOnes;
    }

    return NtasiSdhostWidthMismatch;
}

void ntasi_sdhost_telemetry_init(struct ntasi_sdhost_telemetry *record,
                                 uint32_t driver_revision)
{
    if (record == NULL) {
        return;
    }

    memset(record, 0, sizeof(*record));
    record->signature = NTASI_SDHOST_TELEMETRY_SIGNATURE;
    record->version = NTASI_SDHOST_TELEMETRY_VERSION;
    record->size = (uint32_t)sizeof(*record);
    record->driver_revision = driver_revision;
    record->width_verdict = (uint32_t)NtasiSdhostWidthNotProbed;
    record->reset_result = (uint32_t)NtasiSdhostPollNotAttempted;
    record->clock_result = (uint32_t)NtasiSdhostPollNotAttempted;
}

void ntasi_sdhost_telemetry_set_u32(struct ntasi_sdhost_telemetry *record,
                                    uint32_t sampled_bit,
                                    uint32_t *field,
                                    uint32_t value)
{
    if (record == NULL || field == NULL) {
        return;
    }

    /* The field and its sampled bit move together, always.  There is no path
     * that writes one without the other. */
    *field = value;
    record->sampled |= sampled_bit;
}

bool ntasi_sdhost_telemetry_was_sampled(const struct ntasi_sdhost_telemetry *record,
                                        uint32_t sampled_bit)
{
    if (record == NULL) {
        return false;
    }
    return (record->sampled & sampled_bit) == sampled_bit && sampled_bit != 0u;
}

/* ------------------------------------------------------------------------ */
/* SDPORT request deadlines                                                  */
/* ------------------------------------------------------------------------ */

uint32_t ntasi_sdhost_sdport_timeout_ms(uint32_t transfer_type,
                                        uint32_t command_index,
                                        uint32_t argument)
{
    switch (transfer_type) {
    case NTASI_SDHOST_TRANSFER_SINGLE_BLOCK:
    case NTASI_SDHOST_TRANSFER_MULTI_BLOCK:
    case NTASI_SDHOST_TRANSFER_MULTI_BLOCK_NO_STOP:
        return NTASI_SDHOST_SDPORT_TIMEOUT_TRANSFER_MS;
    default:
        break;
    }

    /* Undefined and None.  SDPORT special-cases the two commands that
     * legitimately outlast a bus transaction; everything else gets one
     * second, which is why a plain CMD0 is the tightest budget in the
     * driver and the one a slow miniport misses first. */
    if (command_index == NTASI_SDHOST_COMMAND_SWITCH &&
        argument == NTASI_SDHOST_LONG_SWITCH_ARGUMENT) {
        return NTASI_SDHOST_SDPORT_TIMEOUT_LONG_MS;
    }
    if (command_index == NTASI_SDHOST_COMMAND_ERASE) {
        return NTASI_SDHOST_SDPORT_TIMEOUT_LONG_MS;
    }

    return NTASI_SDHOST_SDPORT_TIMEOUT_COMMAND_MS;
}

uint64_t ntasi_sdhost_request_deadline(uint64_t now,
                                       uint32_t transfer_type,
                                       uint32_t command_index,
                                       uint32_t argument)
{
    uint32_t budget = ntasi_sdhost_sdport_timeout_ms(transfer_type,
                                                     command_index, argument);
    uint64_t margin = (uint64_t)budget * NTASI_SDHOST_DEADLINE_NUMERATOR /
                      NTASI_SDHOST_DEADLINE_DENOMINATOR;

    /* Never zero: a zero margin would fail the request on its first poll. */
    if (margin == 0ull) {
        margin = 1ull;
    }

    return now + margin * NTASI_SDHOST_MS_TO_100NS;
}
