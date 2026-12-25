/* SPDX-License-Identifier: MIT */
#include "AppleDartT8110HandoffMmioCore.h"

#include <string.h>

static int read32(const struct ntasi_dart_t8110_handoff_mmio_io *io,
                  uint32_t offset, uint32_t *value)
{
    return io->read32(io->context, offset, value) == 0
               ? NTASI_DART_T8110_HANDOFF_MMIO_OK
               : NTASI_DART_T8110_HANDOFF_MMIO_ERR_IO;
}

static uint32_t stream_register(uint32_t base, uint32_t sid)
{
    return base + (uint32_t)sid *
                      NTASI_DART_T8110_HANDOFF_REGISTER_STRIDE;
}

int ntasi_dart_t8110_handoff_attach(
    struct ntasi_dart_t8110_handoff_snapshot *snapshot,
    const struct ntasi_dart_t8110_handoff_mmio_io *io, uint32_t sid)
{
    uint32_t page_shift;
    uint32_t pa_width;
    uint32_t sid_count;
    uint64_t root_page;

    if (snapshot == NULL || io == NULL || io->read32 == NULL ||
        sid > NTASI_DART_T8110_HANDOFF_MAX_SID) {
        return NTASI_DART_T8110_HANDOFF_MMIO_ERR_ARGUMENT;
    }
    memset(snapshot, 0, sizeof(*snapshot));
    if (read32(io, NTASI_DART_T8110_HANDOFF_PARAMS1_OFFSET,
               &snapshot->params1) != 0 ||
        read32(io, NTASI_DART_T8110_HANDOFF_PARAMS3_OFFSET,
               &snapshot->params3) != 0 ||
        read32(io, NTASI_DART_T8110_HANDOFF_PARAMS4_OFFSET,
               &snapshot->params4) != 0 ||
        read32(io, NTASI_DART_T8110_HANDOFF_PROTECT_OFFSET,
               &snapshot->protect) != 0 ||
        read32(io, stream_register(NTASI_DART_T8110_HANDOFF_TCR_BASE_OFFSET,
                                   sid),
               &snapshot->tcr) != 0 ||
        read32(io, stream_register(NTASI_DART_T8110_HANDOFF_TTBR_BASE_OFFSET,
                                   sid),
               &snapshot->ttbr) != 0 ||
        read32(io, NTASI_DART_T8110_HANDOFF_TLB_COMMAND_OFFSET,
               &snapshot->tlb_command) != 0) {
        return NTASI_DART_T8110_HANDOFF_MMIO_ERR_IO;
    }

    page_shift =
        (snapshot->params1 &
         NTASI_DART_T8110_HANDOFF_PARAMS1_PAGE_SHIFT_MASK) >>
        NTASI_DART_T8110_HANDOFF_PARAMS1_PAGE_SHIFT_SHIFT;
    pa_width =
        (snapshot->params3 &
         NTASI_DART_T8110_HANDOFF_PARAMS3_PA_WIDTH_MASK) >>
        NTASI_DART_T8110_HANDOFF_PARAMS3_PA_WIDTH_SHIFT;
    sid_count = snapshot->params4 &
                NTASI_DART_T8110_HANDOFF_PARAMS4_SID_COUNT_MASK;
    if (page_shift != NTASI_DART_T8110_HANDOFF_PAGE_SHIFT ||
        pa_width < NTASI_DART_T8110_HANDOFF_PAGE_SHIFT || pa_width > 63u ||
        sid_count == 0 || sid_count <= sid) {
        return NTASI_DART_T8110_HANDOFF_MMIO_ERR_PARAMS;
    }
    if ((snapshot->tcr &
         NTASI_DART_T8110_HANDOFF_TCR_TRANSLATE_ENABLE) == 0 ||
        (snapshot->tcr &
         ~NTASI_DART_T8110_HANDOFF_TCR_ADOPT_ALLOWED_MASK) != 0) {
        return NTASI_DART_T8110_HANDOFF_MMIO_ERR_TCR;
    }
    if ((snapshot->ttbr & NTASI_DART_T8110_HANDOFF_TTBR_VALID) == 0) {
        return NTASI_DART_T8110_HANDOFF_MMIO_ERR_TTBR;
    }
    /* Gen3 DART (PARAMS3 version >= 0x0300) repurposes +0x80 for translation
     * queries and invalidates via the 128-bit TLBI broadcast aperture instead. */
    if ((snapshot->params3 & 0xffffu) < 0x0300u &&
        (snapshot->tlb_command & NTASI_DART_T8110_HANDOFF_TLB_BUSY) != 0) {
        return NTASI_DART_T8110_HANDOFF_MMIO_ERR_BUSY;
    }
    root_page =
        (snapshot->ttbr & NTASI_DART_T8110_HANDOFF_TTBR_ADDRESS_MASK) >> 2;
    snapshot->root_physical =
        root_page << NTASI_DART_T8110_HANDOFF_PAGE_SHIFT;
    if (snapshot->root_physical == 0 ||
        (snapshot->root_physical >> pa_width) != 0) {
        return NTASI_DART_T8110_HANDOFF_MMIO_ERR_RANGE;
    }
    snapshot->sid_count = (uint16_t)sid_count;
    snapshot->sid = (uint8_t)sid;
    snapshot->pa_width = (uint8_t)pa_width;
    snapshot->valid = 1;
    return NTASI_DART_T8110_HANDOFF_MMIO_OK;
}

int ntasi_dart_t8110_handoff_invalidate(
    const struct ntasi_dart_t8110_handoff_mmio_io *io, uint32_t sid,
    uint32_t poll_attempts, uint32_t *poll_reads)
{
    uint32_t command;
    uint32_t poll;

    if (io == NULL || io->read32 == NULL || io->write32 == NULL ||
        io->barrier == NULL || poll_reads == NULL ||
        sid > NTASI_DART_T8110_HANDOFF_MAX_SID || poll_attempts == 0 ||
        poll_attempts > NTASI_DART_T8110_HANDOFF_MAX_POLLS) {
        return NTASI_DART_T8110_HANDOFF_MMIO_ERR_ARGUMENT;
    }
    *poll_reads = 0;
    if (read32(io, NTASI_DART_T8110_HANDOFF_TLB_COMMAND_OFFSET,
               &command) != NTASI_DART_T8110_HANDOFF_MMIO_OK) {
        return NTASI_DART_T8110_HANDOFF_MMIO_ERR_IO;
    }
    if ((command & NTASI_DART_T8110_HANDOFF_TLB_BUSY) != 0) {
        return NTASI_DART_T8110_HANDOFF_MMIO_ERR_BUSY;
    }
    if (io->barrier(io->context) != 0) {
        return NTASI_DART_T8110_HANDOFF_MMIO_ERR_IO;
    }
    command = NTASI_DART_T8110_HANDOFF_TLB_FLUSH_SID | sid;
    if (io->write32(io->context,
                    NTASI_DART_T8110_HANDOFF_TLB_COMMAND_OFFSET,
                    command) != 0) {
        return NTASI_DART_T8110_HANDOFF_MMIO_ERR_IO;
    }
    for (poll = 0; poll < poll_attempts; poll++) {
        if (read32(io, NTASI_DART_T8110_HANDOFF_TLB_COMMAND_OFFSET,
                   &command) != NTASI_DART_T8110_HANDOFF_MMIO_OK) {
            return NTASI_DART_T8110_HANDOFF_MMIO_ERR_IO;
        }
        *poll_reads = poll + 1u;
        if ((command & NTASI_DART_T8110_HANDOFF_TLB_BUSY) == 0) {
            return NTASI_DART_T8110_HANDOFF_MMIO_OK;
        }
    }
    return NTASI_DART_T8110_HANDOFF_MMIO_ERR_TIMEOUT;
}

static int wait_idle(const struct ntasi_dart_t8110_handoff_mmio_io *io,
                     uint32_t poll_attempts, uint32_t *poll_reads)
{
    uint32_t command;

    for (uint32_t poll = 0; poll < poll_attempts; poll++) {
        if (read32(io, NTASI_DART_T8110_HANDOFF_TLB_COMMAND_OFFSET,
                   &command) != NTASI_DART_T8110_HANDOFF_MMIO_OK) {
            return NTASI_DART_T8110_HANDOFF_MMIO_ERR_IO;
        }
        (*poll_reads)++;
        if ((command & NTASI_DART_T8110_HANDOFF_TLB_BUSY) == 0) {
            return NTASI_DART_T8110_HANDOFF_MMIO_OK;
        }
    }
    return NTASI_DART_T8110_HANDOFF_MMIO_ERR_TIMEOUT;
}

int ntasi_dart_t8110_handoff_invalidate_range(
    const struct ntasi_dart_t8110_handoff_mmio_io *io, uint32_t sid,
    uint64_t first, uint64_t last, uint32_t poll_attempts,
    uint32_t *poll_reads)
{
    const uint64_t page = UINT64_C(1) << NTASI_DART_T8110_HANDOFF_PAGE_SHIFT;
    uint32_t start, end;
    int status;

    if (io == NULL || io->read32 == NULL || io->write32 == NULL ||
        io->barrier == NULL || poll_reads == NULL ||
        sid > NTASI_DART_T8110_HANDOFF_MAX_SID || poll_attempts == 0 ||
        poll_attempts > NTASI_DART_T8110_HANDOFF_MAX_POLLS || first > last ||
        (first & (page - 1u)) != 0 || ((last + 1u) & (page - 1u)) != 0) {
        return NTASI_DART_T8110_HANDOFF_MMIO_ERR_ARGUMENT;
    }
    *poll_reads = 0;
    /* Linux writes the 32-bit value of (page number << 2). */
    start = (uint32_t)((first >> NTASI_DART_T8110_HANDOFF_PAGE_SHIFT) << 2);
    end = (uint32_t)((last >> NTASI_DART_T8110_HANDOFF_PAGE_SHIFT) << 2);
    status = wait_idle(io, poll_attempts, poll_reads);
    if (status != NTASI_DART_T8110_HANDOFF_MMIO_OK) {
        return status;
    }
    if (io->write32(io->context, NTASI_DART_T8110_HANDOFF_TLB_START_OFFSET,
                    start) != 0 ||
        io->write32(io->context, NTASI_DART_T8110_HANDOFF_TLB_END_OFFSET,
                    end) != 0 ||
        io->barrier(io->context) != 0 ||
        io->write32(io->context, NTASI_DART_T8110_HANDOFF_TLB_COMMAND_OFFSET,
                    NTASI_DART_T8110_HANDOFF_TLB_FLUSH_SID | sid |
                        NTASI_DART_T8110_HANDOFF_TLB_V2 |
                        NTASI_DART_T8110_HANDOFF_TLB_RANGE |
                        NTASI_DART_T8110_HANDOFF_TLB_STT) != 0) {
        return NTASI_DART_T8110_HANDOFF_MMIO_ERR_IO;
    }
    return wait_idle(io, poll_attempts, poll_reads);
}

int ntasi_dart_t8020_handoff_attach(
    struct ntasi_dart_t8110_handoff_snapshot *snapshot,
    const struct ntasi_dart_t8110_handoff_mmio_io *io, uint32_t sid)
{
    uint32_t page_shift;
    uint32_t tcr_offset;
    uint32_t ttbr_offset;

    if (snapshot == NULL || io == NULL || io->read32 == NULL ||
        sid > NTASI_DART_T8020_HANDOFF_MAX_SID) {
        return NTASI_DART_T8110_HANDOFF_MMIO_ERR_ARGUMENT;
    }
    memset(snapshot, 0, sizeof(*snapshot));
    tcr_offset = NTASI_DART_T8020_HANDOFF_TCR_BASE_OFFSET +
                 sid * NTASI_DART_T8020_HANDOFF_TCR_STRIDE;
    ttbr_offset = NTASI_DART_T8020_HANDOFF_TTBR_BASE_OFFSET +
                  sid * NTASI_DART_T8020_HANDOFF_TTBR_STRIDE;
    if (read32(io, NTASI_DART_T8020_HANDOFF_PARAMS1_OFFSET,
               &snapshot->params1) != 0 ||
        read32(io, NTASI_DART_T8020_HANDOFF_CONFIG_OFFSET,
               &snapshot->protect) != 0 ||
        read32(io, tcr_offset, &snapshot->tcr) != 0 ||
        read32(io, ttbr_offset, &snapshot->ttbr) != 0 ||
        read32(io, NTASI_DART_T8020_HANDOFF_STREAM_COMMAND_OFFSET,
               &snapshot->tlb_command) != 0) {
        return NTASI_DART_T8110_HANDOFF_MMIO_ERR_IO;
    }

    page_shift =
        (snapshot->params1 &
         NTASI_DART_T8110_HANDOFF_PARAMS1_PAGE_SHIFT_MASK) >>
        NTASI_DART_T8110_HANDOFF_PARAMS1_PAGE_SHIFT_SHIFT;
    if (page_shift != NTASI_DART_T8110_HANDOFF_PAGE_SHIFT) {
        return NTASI_DART_T8110_HANDOFF_MMIO_ERR_PARAMS;
    }
    if ((snapshot->tcr & NTASI_DART_T8020_HANDOFF_TCR_TRANSLATE_ENABLE) == 0 ||
        (snapshot->tcr & ~NTASI_DART_T8020_HANDOFF_TCR_ADOPT_ALLOWED_MASK) !=
            0) {
        return NTASI_DART_T8110_HANDOFF_MMIO_ERR_TCR;
    }
    if ((snapshot->ttbr & NTASI_DART_T8020_HANDOFF_TTBR_VALID) == 0) {
        return NTASI_DART_T8110_HANDOFF_MMIO_ERR_TTBR;
    }
    if ((snapshot->tlb_command & NTASI_DART_T8020_HANDOFF_TLB_BUSY) != 0) {
        return NTASI_DART_T8110_HANDOFF_MMIO_ERR_BUSY;
    }
    snapshot->root_physical =
        (uint64_t)(snapshot->ttbr & NTASI_DART_T8020_HANDOFF_TTBR_ADDR_MASK)
        << NTASI_DART_T8020_HANDOFF_TTBR_SHIFT;
    if (snapshot->root_physical == 0 ||
        (snapshot->root_physical &
         ((UINT64_C(1) << NTASI_DART_T8110_HANDOFF_PAGE_SHIFT) - 1u)) != 0 ||
        (snapshot->root_physical >> NTASI_DART_T8020_HANDOFF_PA_WIDTH) != 0) {
        return NTASI_DART_T8110_HANDOFF_MMIO_ERR_RANGE;
    }
    snapshot->sid_count = NTASI_DART_T8020_HANDOFF_SID_COUNT;
    snapshot->sid = (uint8_t)sid;
    snapshot->pa_width = NTASI_DART_T8020_HANDOFF_PA_WIDTH;
    snapshot->valid = 1;
    return NTASI_DART_T8110_HANDOFF_MMIO_OK;
}

int ntasi_dart_t8020_handoff_invalidate(
    const struct ntasi_dart_t8110_handoff_mmio_io *io, uint32_t sid,
    uint32_t poll_attempts, uint32_t *poll_reads)
{
    uint32_t command;
    uint32_t poll;

    if (io == NULL || io->read32 == NULL || io->write32 == NULL ||
        io->barrier == NULL || poll_reads == NULL ||
        sid > NTASI_DART_T8020_HANDOFF_MAX_SID || poll_attempts == 0 ||
        poll_attempts > NTASI_DART_T8110_HANDOFF_MAX_POLLS) {
        return NTASI_DART_T8110_HANDOFF_MMIO_ERR_ARGUMENT;
    }
    *poll_reads = 0;
    if (read32(io, NTASI_DART_T8020_HANDOFF_STREAM_COMMAND_OFFSET, &command) !=
        NTASI_DART_T8110_HANDOFF_MMIO_OK) {
        return NTASI_DART_T8110_HANDOFF_MMIO_ERR_IO;
    }
    if ((command & NTASI_DART_T8020_HANDOFF_TLB_BUSY) != 0) {
        return NTASI_DART_T8110_HANDOFF_MMIO_ERR_BUSY;
    }
    if (io->barrier(io->context) != 0) {
        return NTASI_DART_T8110_HANDOFF_MMIO_ERR_IO;
    }
    if (io->write32(io->context, NTASI_DART_T8020_HANDOFF_STREAM_SELECT_OFFSET,
                    UINT32_C(1) << sid) != 0 ||
        io->write32(io->context, NTASI_DART_T8020_HANDOFF_STREAM_COMMAND_OFFSET,
                    NTASI_DART_T8020_HANDOFF_TLB_INVALIDATE) != 0) {
        return NTASI_DART_T8110_HANDOFF_MMIO_ERR_IO;
    }
    for (poll = 0; poll < poll_attempts; poll++) {
        if (read32(io, NTASI_DART_T8020_HANDOFF_STREAM_COMMAND_OFFSET,
                   &command) != NTASI_DART_T8110_HANDOFF_MMIO_OK) {
            return NTASI_DART_T8110_HANDOFF_MMIO_ERR_IO;
        }
        *poll_reads = poll + 1u;
        if ((command & NTASI_DART_T8020_HANDOFF_TLB_BUSY) == 0) {
            return NTASI_DART_T8110_HANDOFF_MMIO_OK;
        }
    }
    return NTASI_DART_T8110_HANDOFF_MMIO_ERR_TIMEOUT;
}
