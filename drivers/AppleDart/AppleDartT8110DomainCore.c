/* SPDX-License-Identifier: MIT */
#include "AppleDartT8110DomainCore.h"

#include <stddef.h>
#include <string.h>

static int io_read32(const struct ntasi_dart_t8110_io *io, uint32_t offset,
                     uint32_t *value)
{
    if (io->read32(io->context, offset, value) != 0)
        return NTASI_DART_T8110_DOMAIN_ERR_IO;
    return NTASI_DART_T8110_DOMAIN_OK;
}

static int io_write32(const struct ntasi_dart_t8110_io *io, uint32_t offset,
                      uint32_t value)
{
    if (io->write32(io->context, offset, value) != 0)
        return NTASI_DART_T8110_DOMAIN_ERR_IO;
    return NTASI_DART_T8110_DOMAIN_OK;
}

static int io_barrier(const struct ntasi_dart_t8110_io *io)
{
    if (io->barrier(io->context) != 0)
        return NTASI_DART_T8110_DOMAIN_ERR_IO;
    return NTASI_DART_T8110_DOMAIN_OK;
}

static int read_exact(const struct ntasi_dart_t8110_io *io, uint32_t offset,
                      uint32_t expected)
{
    uint32_t value = 0;
    int status = io_read32(io, offset, &value);

    if (status != NTASI_DART_T8110_DOMAIN_OK)
        return status;
    if (value != expected)
        return NTASI_DART_T8110_DOMAIN_ERR_READBACK;
    return NTASI_DART_T8110_DOMAIN_OK;
}

static int read_snapshot(struct ntasi_dart_t8110_domain_snapshot *snapshot,
                         const struct ntasi_dart_t8110_io *io)
{
    if (io_read32(io, NTASI_DART_T8110_PARAMS1_OFFSET,
                  &snapshot->params1) != NTASI_DART_T8110_DOMAIN_OK ||
        io_read32(io, NTASI_DART_T8110_PARAMS2_OFFSET,
                  &snapshot->params2) != NTASI_DART_T8110_DOMAIN_OK ||
        io_read32(io, NTASI_DART_T8110_PARAMS3_OFFSET,
                  &snapshot->params3) != NTASI_DART_T8110_DOMAIN_OK ||
        io_read32(io, NTASI_DART_T8110_PARAMS4_OFFSET,
                  &snapshot->params4) != NTASI_DART_T8110_DOMAIN_OK ||
        io_read32(io, NTASI_DART_T8110_PROTECT_OFFSET,
                  &snapshot->protect) != NTASI_DART_T8110_DOMAIN_OK ||
        io_read32(io, NTASI_DART_T8110_TCR_SID1_OFFSET,
                  &snapshot->tcr_sid1) != NTASI_DART_T8110_DOMAIN_OK ||
        io_read32(io, NTASI_DART_T8110_TTBR_SID1_OFFSET,
                  &snapshot->ttbr_sid1) != NTASI_DART_T8110_DOMAIN_OK ||
        io_read32(io, NTASI_DART_T8110_TLB_COMMAND_OFFSET,
                  &snapshot->tlb_command) != NTASI_DART_T8110_DOMAIN_OK)
        return NTASI_DART_T8110_DOMAIN_ERR_IO;

    snapshot->valid = 1;
    return NTASI_DART_T8110_DOMAIN_OK;
}

static int validate_snapshot(
    const struct ntasi_dart_t8110_domain_snapshot *snapshot,
    uint64_t l1_physical)
{
    uint32_t log2_page_size =
        (snapshot->params1 &
         NTASI_DART_T8110_PARAMS1_LOG2_PAGE_SIZE_MASK) >>
        NTASI_DART_T8110_PARAMS1_LOG2_PAGE_SIZE_SHIFT;
    uint32_t pa_width =
        (snapshot->params3 & NTASI_DART_T8110_PARAMS3_PA_WIDTH_MASK) >>
        NTASI_DART_T8110_PARAMS3_PA_WIDTH_SHIFT;
    uint32_t sid_count =
        snapshot->params4 & NTASI_DART_T8110_PARAMS4_SID_COUNT_MASK;

    if (log2_page_size != NTASI_DART_T8110_PAGE_SHIFT ||
        pa_width < NTASI_DART_T8110_PAGE_SHIFT || pa_width > 63u ||
        sid_count <= NTASI_DART_T8110_SID)
        return NTASI_DART_T8110_DOMAIN_ERR_PARAMS;
    if ((snapshot->protect & NTASI_DART_T8110_PROTECT_TCR_TTBR) != 0u)
        return NTASI_DART_T8110_DOMAIN_ERR_PROTECTED;
    if ((snapshot->tlb_command & NTASI_DART_T8110_TLB_COMMAND_BUSY) != 0u)
        return NTASI_DART_T8110_DOMAIN_ERR_BUSY;
    if ((l1_physical >> pa_width) != 0u)
        return NTASI_DART_T8110_DOMAIN_ERR_RANGE;
    return NTASI_DART_T8110_DOMAIN_OK;
}

static int rollback_domain(struct ntasi_dart_t8110_domain *domain,
                           const struct ntasi_dart_t8110_io *io)
{
    int clean = 1;

    domain->rollback_attempted = 1;
    if (io_write32(io, NTASI_DART_T8110_STREAM_DISABLE_OFFSET,
                   NTASI_DART_T8110_STREAM_SID1_MASK) !=
        NTASI_DART_T8110_DOMAIN_OK)
        clean = 0;
    if (io_write32(io, NTASI_DART_T8110_TCR_SID1_OFFSET, 0u) !=
        NTASI_DART_T8110_DOMAIN_OK)
        clean = 0;
    if (io_write32(io, NTASI_DART_T8110_TTBR_SID1_OFFSET, 0u) !=
        NTASI_DART_T8110_DOMAIN_OK)
        clean = 0;
    if (io_barrier(io) != NTASI_DART_T8110_DOMAIN_OK)
        clean = 0;

    if (read_exact(io, NTASI_DART_T8110_TCR_SID1_OFFSET, 0u) !=
        NTASI_DART_T8110_DOMAIN_OK)
        clean = 0;
    if (read_exact(io, NTASI_DART_T8110_TTBR_SID1_OFFSET, 0u) !=
        NTASI_DART_T8110_DOMAIN_OK)
        clean = 0;

    domain->rollback_succeeded = clean;
    domain->rollback_status = clean ? NTASI_DART_T8110_DOMAIN_OK :
                                      NTASI_DART_T8110_DOMAIN_ERR_ROLLBACK;
    return domain->rollback_status;
}

static int fail_after_write(struct ntasi_dart_t8110_domain *domain,
                            const struct ntasi_dart_t8110_io *io,
                            int failure_status)
{
    domain->failure_status = failure_status;
    domain->installed = 0;
    if (rollback_domain(domain, io) != NTASI_DART_T8110_DOMAIN_OK)
        return NTASI_DART_T8110_DOMAIN_ERR_ROLLBACK;
    return failure_status;
}

static int validate_bus_master_gate(
    const struct ntasi_dart_t8110_bus_master_gate *gate)
{
    if (gate == NULL)
        return NTASI_DART_T8110_DOMAIN_ERR_ARGUMENT;
    if ((gate->wifi_bus_master_clear != 0 &&
         gate->wifi_bus_master_clear != 1) ||
        (gate->bluetooth_bus_master_clear != 0 &&
         gate->bluetooth_bus_master_clear != 1))
        return NTASI_DART_T8110_DOMAIN_ERR_ARGUMENT;
    if (gate->wifi_bus_master_clear != 1 ||
        gate->bluetooth_bus_master_clear != 1)
        return NTASI_DART_T8110_DOMAIN_ERR_BUS_MASTER_ACTIVE;
    return NTASI_DART_T8110_DOMAIN_OK;
}

int ntasi_dart_t8110_domain_encode_ttbr(uint64_t l1_physical,
                                        uint32_t *encoded_ttbr)
{
    uint64_t page;
    uint64_t maximum_page =
        (uint64_t)(NTASI_DART_T8110_TTBR_ADDRESS_MASK >> 2);

    if (encoded_ttbr == NULL)
        return NTASI_DART_T8110_DOMAIN_ERR_ARGUMENT;
    if ((l1_physical & (NTASI_DART_T8110_PAGE_SIZE - UINT64_C(1))) != 0u)
        return NTASI_DART_T8110_DOMAIN_ERR_ALIGN;
    page = l1_physical >> NTASI_DART_T8110_PAGE_SHIFT;
    if (page > maximum_page)
        return NTASI_DART_T8110_DOMAIN_ERR_RANGE;

    *encoded_ttbr =
        (uint32_t)((page << 2) & NTASI_DART_T8110_TTBR_ADDRESS_MASK) |
        NTASI_DART_T8110_TTBR_VALID;
    return NTASI_DART_T8110_DOMAIN_OK;
}

int ntasi_dart_t8110_domain_validate_inherited(
    struct ntasi_dart_t8110_domain_snapshot *snapshot,
    const struct ntasi_dart_t8110_io *io,
    uint64_t l1_physical)
{
    uint32_t expected_ttbr = 0;
    int status;

    if (snapshot == NULL || io == NULL || io->read32 == NULL)
        return NTASI_DART_T8110_DOMAIN_ERR_ARGUMENT;

    memset(snapshot, 0, sizeof(*snapshot));
    status = ntasi_dart_t8110_domain_encode_ttbr(l1_physical,
                                                 &expected_ttbr);
    if (status != NTASI_DART_T8110_DOMAIN_OK)
        return status;
    status = read_snapshot(snapshot, io);
    if (status != NTASI_DART_T8110_DOMAIN_OK)
        return status;
    status = validate_snapshot(snapshot, l1_physical);
    if (status != NTASI_DART_T8110_DOMAIN_OK)
        return status;
    if (snapshot->tcr_sid1 != NTASI_DART_T8110_TCR_TRANSLATE_ENABLE ||
        snapshot->ttbr_sid1 != expected_ttbr)
        return NTASI_DART_T8110_DOMAIN_ERR_READBACK;

    return NTASI_DART_T8110_DOMAIN_OK;
}

int ntasi_dart_t8110_domain_install(
    struct ntasi_dart_t8110_domain *domain,
    const struct ntasi_dart_t8110_io *io,
    const struct ntasi_dart_t8110_bus_master_gate *bus_master_gate,
    uint64_t l1_physical,
    uint32_t poll_attempts)
{
    uint32_t tlb_command = 0;
    uint32_t poll = 0;
    int status;

    if (domain == NULL || io == NULL || io->read32 == NULL ||
        io->write32 == NULL || io->barrier == NULL || poll_attempts == 0u ||
        poll_attempts > NTASI_DART_T8110_MAX_POLL_ATTEMPTS)
        return NTASI_DART_T8110_DOMAIN_ERR_ARGUMENT;

    memset(domain, 0, sizeof(*domain));
    status = validate_bus_master_gate(bus_master_gate);
    if (status != NTASI_DART_T8110_DOMAIN_OK)
        return status;
    status = ntasi_dart_t8110_domain_encode_ttbr(l1_physical,
                                                 &domain->encoded_ttbr);
    if (status != NTASI_DART_T8110_DOMAIN_OK)
        return status;
    domain->l1_physical = l1_physical;

    status = read_snapshot(&domain->initial, io);
    if (status != NTASI_DART_T8110_DOMAIN_OK)
        return status;
    status = validate_snapshot(&domain->initial, l1_physical);
    if (status != NTASI_DART_T8110_DOMAIN_OK)
        return status;

    status = io_write32(io, NTASI_DART_T8110_TCR_SID1_OFFSET, 0u);
    if (status != NTASI_DART_T8110_DOMAIN_OK)
        return fail_after_write(domain, io, status);
    status = read_exact(io, NTASI_DART_T8110_TCR_SID1_OFFSET, 0u);
    if (status != NTASI_DART_T8110_DOMAIN_OK)
        return fail_after_write(domain, io, status);

    status = io_write32(io, NTASI_DART_T8110_TTBR_SID1_OFFSET, 0u);
    if (status != NTASI_DART_T8110_DOMAIN_OK)
        return fail_after_write(domain, io, status);
    status = read_exact(io, NTASI_DART_T8110_TTBR_SID1_OFFSET, 0u);
    if (status != NTASI_DART_T8110_DOMAIN_OK)
        return fail_after_write(domain, io, status);

    status = io_write32(io, NTASI_DART_T8110_STREAM_ENABLE_OFFSET,
                        NTASI_DART_T8110_STREAM_SID1_MASK);
    if (status != NTASI_DART_T8110_DOMAIN_OK)
        return fail_after_write(domain, io, status);

    status = io_barrier(io);
    if (status != NTASI_DART_T8110_DOMAIN_OK)
        return fail_after_write(domain, io, status);
    status = io_write32(io, NTASI_DART_T8110_TTBR_SID1_OFFSET,
                        domain->encoded_ttbr);
    if (status != NTASI_DART_T8110_DOMAIN_OK)
        return fail_after_write(domain, io, status);
    status = read_exact(io, NTASI_DART_T8110_TTBR_SID1_OFFSET,
                        domain->encoded_ttbr);
    if (status != NTASI_DART_T8110_DOMAIN_OK)
        return fail_after_write(domain, io, status);

    status = io_write32(io, NTASI_DART_T8110_TCR_SID1_OFFSET,
                        NTASI_DART_T8110_TCR_TRANSLATE_ENABLE);
    if (status != NTASI_DART_T8110_DOMAIN_OK)
        return fail_after_write(domain, io, status);
    status = read_exact(io, NTASI_DART_T8110_TCR_SID1_OFFSET,
                        NTASI_DART_T8110_TCR_TRANSLATE_ENABLE);
    if (status != NTASI_DART_T8110_DOMAIN_OK)
        return fail_after_write(domain, io, status);

    status = io_barrier(io);
    if (status != NTASI_DART_T8110_DOMAIN_OK)
        return fail_after_write(domain, io, status);
    status = io_write32(io, NTASI_DART_T8110_TLB_COMMAND_OFFSET,
                        NTASI_DART_T8110_TLB_COMMAND_FLUSH_SID1);
    if (status != NTASI_DART_T8110_DOMAIN_OK)
        return fail_after_write(domain, io, status);

    for (poll = 0u; poll < poll_attempts; poll++) {
        status = io_read32(io, NTASI_DART_T8110_TLB_COMMAND_OFFSET,
                           &tlb_command);
        domain->poll_reads = poll + 1u;
        if (status != NTASI_DART_T8110_DOMAIN_OK)
            return fail_after_write(domain, io, status);
        if ((tlb_command & NTASI_DART_T8110_TLB_COMMAND_BUSY) == 0u) {
            domain->installed = 1;
            domain->failure_status = NTASI_DART_T8110_DOMAIN_OK;
            domain->rollback_status = NTASI_DART_T8110_DOMAIN_OK;
            return NTASI_DART_T8110_DOMAIN_OK;
        }
    }

    return fail_after_write(domain, io,
                            NTASI_DART_T8110_DOMAIN_ERR_TIMEOUT);
}

static int resume_write32(const struct ntasi_dart_t8110_io *io,
                          ntasi_dart_write_permitted_fn write_permitted,
                          uint32_t offset, uint32_t value)
{
    if (write_permitted != NULL && !write_permitted(offset, value))
        return NTASI_DART_T8110_DOMAIN_ERR_PROTECTED;
    return io_write32(io, offset, value);
}

int ntasi_dart_resume_restore(
    enum ntasi_dart_variant variant,
    const struct ntasi_dart_t8110_io *io,
    uint32_t sid,
    uint64_t l1_physical,
    uint32_t poll_attempts,
    ntasi_dart_write_permitted_fn write_permitted,
    int *out_restored)
{
    uint32_t tcr = 0u;
    uint32_t poll;
    int status;

    if (out_restored != NULL)
        *out_restored = 0;

    if (io == NULL || io->read32 == NULL || io->write32 == NULL ||
        io->barrier == NULL || poll_attempts == 0u ||
        poll_attempts > NTASI_DART_T8110_MAX_POLL_ATTEMPTS)
        return NTASI_DART_T8110_DOMAIN_ERR_ARGUMENT;

    if (variant == NTASI_DART_VARIANT_T8110) {
        uint32_t protect = 0u;
        uint32_t encoded_ttbr = 0u;
        uint32_t ttbr = 0u;
        uint32_t tcr_off;
        uint32_t ttbr_off;
        uint32_t stream_word_off;
        uint32_t stream_mask;
        uint32_t flush_cmd;
        uint32_t tlb_cmd = 0u;

        if (sid >= 256u)
            return NTASI_DART_T8110_DOMAIN_ERR_ARGUMENT;

        status = ntasi_dart_t8110_domain_encode_ttbr(l1_physical, &encoded_ttbr);
        if (status != NTASI_DART_T8110_DOMAIN_OK)
            return status;

        tcr_off = NTASI_DART_T8110_TCR_BASE_OFFSET + sid * NTASI_DART_T8110_TCR_STRIDE;
        ttbr_off = NTASI_DART_T8110_TTBR_BASE_OFFSET + sid * NTASI_DART_T8110_TTBR_STRIDE;

        status = io_read32(io, tcr_off, &tcr);
        if (status != NTASI_DART_T8110_DOMAIN_OK)
            return status;
        status = io_read32(io, ttbr_off, &ttbr);
        if (status != NTASI_DART_T8110_DOMAIN_OK)
            return status;

        /* Warm S0ix: TRANSLATE_ENABLE (BIT(0)) is still set AND TTBR matches our L1; leave untouched. */
        if ((tcr & NTASI_DART_T8110_TCR_TRANSLATE_ENABLE) != 0u &&
            ttbr == encoded_ttbr)
            return NTASI_DART_T8110_DOMAIN_OK;

        /* Preserve DART_PROTECT; refuse writes if TCR/TTBR lock is set. */
        status = io_read32(io, NTASI_DART_T8110_PROTECT_OFFSET, &protect);
        if (status != NTASI_DART_T8110_DOMAIN_OK)
            return status;
        if ((protect & NTASI_DART_T8110_PROTECT_TCR_TTBR) != 0u)
            return NTASI_DART_T8110_DOMAIN_ERR_PROTECTED;

        stream_word_off = NTASI_DART_T8110_STREAM_ENABLE_OFFSET + (sid / 32u) * 4u;
        stream_mask = 1u << (sid % 32u);
        flush_cmd = (1u << 8) | (sid & 0xffu);

        status = resume_write32(io, write_permitted, stream_word_off, stream_mask);
        if (status != NTASI_DART_T8110_DOMAIN_OK)
            return status;

        status = io_barrier(io);
        if (status != NTASI_DART_T8110_DOMAIN_OK)
            return status;

        status = resume_write32(io, write_permitted, ttbr_off, encoded_ttbr);
        if (status != NTASI_DART_T8110_DOMAIN_OK)
            return status;

        status = resume_write32(io, write_permitted, tcr_off,
                                NTASI_DART_T8110_TCR_TRANSLATE_ENABLE);
        if (status != NTASI_DART_T8110_DOMAIN_OK)
            return status;

        status = io_barrier(io);
        if (status != NTASI_DART_T8110_DOMAIN_OK)
            return status;

        status = resume_write32(io, write_permitted,
                                NTASI_DART_T8110_TLB_COMMAND_OFFSET, flush_cmd);
        if (status != NTASI_DART_T8110_DOMAIN_OK)
            return status;

        for (poll = 0u; poll < poll_attempts; poll++) {
            status = io_read32(io, NTASI_DART_T8110_TLB_COMMAND_OFFSET, &tlb_cmd);
            if (status != NTASI_DART_T8110_DOMAIN_OK)
                return status;
            if ((tlb_cmd & NTASI_DART_T8110_TLB_COMMAND_BUSY) == 0u) {
                if (out_restored != NULL)
                    *out_restored = 1;
                return NTASI_DART_T8110_DOMAIN_OK;
            }
        }
        return NTASI_DART_T8110_DOMAIN_ERR_TIMEOUT;
    }

    if (variant == NTASI_DART_VARIANT_T8020) {
        uint32_t tcr_off;
        uint32_t ttbr_off;
        uint32_t encoded_ttbr;
        uint32_t cmd = 0u;

        if (sid >= 16u || (l1_physical & 0xfffu) != 0u ||
            (l1_physical >> 12) > 0x7fffffffu)
            return NTASI_DART_T8110_DOMAIN_ERR_ARGUMENT;

        tcr_off = NTASI_DART_T8020_TCR_BASE_OFFSET + sid * 4u;
        ttbr_off = NTASI_DART_T8020_TTBR_BASE_OFFSET + sid * 16u;

        status = io_read32(io, tcr_off, &tcr);
        if (status != NTASI_DART_T8110_DOMAIN_OK)
            return status;

        /* Warm S0ix: T8020 TRANSLATE_ENABLE (BIT(7)) is still set; leave untouched. */
        if ((tcr & NTASI_DART_T8020_TCR_TRANSLATE_ENABLE) != 0u)
            return NTASI_DART_T8110_DOMAIN_OK;

        encoded_ttbr = (uint32_t)(l1_physical >> 12) | NTASI_DART_T8020_TTBR_VALID;

        status = io_barrier(io);
        if (status != NTASI_DART_T8110_DOMAIN_OK)
            return status;

        status = resume_write32(io, write_permitted, ttbr_off, encoded_ttbr);
        if (status != NTASI_DART_T8110_DOMAIN_OK)
            return status;

        status = resume_write32(io, write_permitted, tcr_off,
                                NTASI_DART_T8020_TCR_TRANSLATE_ENABLE);
        if (status != NTASI_DART_T8110_DOMAIN_OK)
            return status;

        status = io_barrier(io);
        if (status != NTASI_DART_T8110_DOMAIN_OK)
            return status;

        status = resume_write32(io, write_permitted,
                                NTASI_DART_T8020_STREAM_SELECT_OFFSET,
                                1u << sid);
        if (status != NTASI_DART_T8110_DOMAIN_OK)
            return status;

        status = resume_write32(io, write_permitted,
                                NTASI_DART_T8020_STREAM_COMMAND_OFFSET,
                                NTASI_DART_T8020_STREAM_COMMAND_INVALIDATE);
        if (status != NTASI_DART_T8110_DOMAIN_OK)
            return status;

        for (poll = 0u; poll < poll_attempts; poll++) {
            status = io_read32(io, NTASI_DART_T8020_STREAM_COMMAND_OFFSET, &cmd);
            if (status != NTASI_DART_T8110_DOMAIN_OK)
                return status;
            if ((cmd & NTASI_DART_T8020_STREAM_COMMAND_BUSY) == 0u) {
                if (out_restored != NULL)
                    *out_restored = 1;
                return NTASI_DART_T8110_DOMAIN_OK;
            }
        }
        return NTASI_DART_T8110_DOMAIN_ERR_TIMEOUT;
    }

    return NTASI_DART_T8110_DOMAIN_ERR_ARGUMENT;
}
