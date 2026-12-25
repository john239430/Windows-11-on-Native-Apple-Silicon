/* SPDX-License-Identifier: MIT */

#include "AppleNvmeScsiPolicyCore.h"

#include <stddef.h>
#include <string.h>

#define NTASI_SCSIOP_WRITE6               0x0au
#define NTASI_SCSIOP_WRITE10              0x2au
#define NTASI_SCSIOP_SYNCHRONIZE_CACHE10  0x35u
#define NTASI_SCSIOP_WRITE16              0x8au
#define NTASI_SCSIOP_SYNCHRONIZE_CACHE16  0x91u
#define NTASI_SCSIOP_WRITE12              0xaau

static bool
token_equal(const char *token, size_t token_length, const char *expected)
{
    size_t expected_length = strlen(expected);

    return token_length == expected_length &&
           memcmp(token, expected, token_length) == 0;
}

static bool
token_starts_with(const char *token, size_t token_length, const char *prefix)
{
    size_t prefix_length = strlen(prefix);

    return token_length >= prefix_length &&
           memcmp(token, prefix, prefix_length) == 0;
}

static bool
parse_u64_dec(const char *s, size_t len, uint64_t *out)
{
    uint64_t v = 0;
    size_t i;

    if (len == 0)
        return false;
    for (i = 0; i < len; i++) {
        if (s[i] < '0' || s[i] > '9')
            return false;
        uint64_t d = (uint64_t)(s[i] - '0');
        if (v > (UINT64_MAX - d) / 10u)
            return false;
        v = v * 10u + d;
    }
    *out = v;
    return true;
}

static bool
parse_lba_ranges(
    const char *s,
    size_t len,
    struct ntasi_apple_nvme_lba_range *out,
    uint32_t *out_count)
{
    uint32_t count = 0;
    const char *p = s;
    const char *end = s + len;

    if (len == 0)
        return false;
    while (p < end) {
        const char *comma = memchr(p, ',', (size_t)(end - p));
        const char *item_end = comma ? comma : end;
        const char *dash = memchr(p, '-', (size_t)(item_end - p));
        uint64_t first = 0, last = 0;

        if (count >= NTASI_APPLE_NVME_MAX_LBA_RANGES || dash == NULL)
            return false;
        if (!parse_u64_dec(p, (size_t)(dash - p), &first) ||
            !parse_u64_dec(dash + 1, (size_t)(item_end - (dash + 1)), &last) ||
            first > last)
            return false;
        out[count].first_lba = first;
        out[count].last_lba = last;
        count++;
        p = comma ? comma + 1 : end;
        if (comma && p == end)
            return false;
    }
    *out_count = count;
    return count > 0;
}

int
ntasi_apple_nvme_scsi_policy_init(
    struct ntasi_apple_nvme_scsi_policy *policy,
    const char *arguments,
    bool require_read_only)
{
    const char *cursor;
    bool seen_read_only = false;
    bool seen_write_ranges = false;
    bool seen_read_ranges = false;

    if (policy == NULL)
        return NTASI_APPLE_NVME_POLICY_ERR_ARGUMENT;
    memset(policy, 0, sizeof(*policy));
    policy->read_only = false;
    policy->read_only_required = require_read_only;

    cursor = arguments;
    while (cursor != NULL && *cursor != '\0') {
        const char *end = strchr(cursor, ';');
        size_t length = end == NULL ? strlen(cursor) : (size_t)(end - cursor);

        if (token_starts_with(cursor, length, "readonly=")) {
            if (seen_read_only || !token_equal(cursor, length, "readonly=1"))
                return NTASI_APPLE_NVME_POLICY_ERR_ARGUMENT;
            seen_read_only = true;
            policy->read_only = true;
        } else if (token_starts_with(cursor, length, "write_ranges=")) {
            if (seen_write_ranges ||
                !parse_lba_ranges(cursor + 13, length - 13,
                                  policy->write_ranges, &policy->write_range_count))
                return NTASI_APPLE_NVME_POLICY_ERR_ARGUMENT;
            seen_write_ranges = true;
        } else if (token_starts_with(cursor, length, "read_ranges=")) {
            if (seen_read_ranges ||
                !parse_lba_ranges(cursor + 12, length - 12,
                                  policy->read_ranges, &policy->read_range_count))
                return NTASI_APPLE_NVME_POLICY_ERR_ARGUMENT;
            seen_read_ranges = true;
        }
        cursor = end == NULL ? NULL : end + 1;
    }

    if (require_read_only && !policy->read_only)
        return NTASI_APPLE_NVME_POLICY_ERR_READ_ONLY_REQUIRED;
    return NTASI_APPLE_NVME_POLICY_OK;
}

bool
ntasi_apple_nvme_scsi_policy_io_allowed(
    const struct ntasi_apple_nvme_scsi_policy *policy,
    bool is_write,
    uint64_t lba,
    uint32_t block_count,
    uint64_t total_blocks)
{
    uint64_t end_lba;
    uint32_t i;

    if (policy == NULL)
        return true;
    if (block_count == 0)
        return true;
    if (lba > UINT64_MAX - (uint64_t)(block_count - 1u))
        return false;
    end_lba = lba + (uint64_t)(block_count - 1u);

    if (is_write) {
        if (policy->read_only)
            return false;
        if (policy->write_range_count == 0)
            return true;
        for (i = 0; i < policy->write_range_count; i++) {
            if (lba >= policy->write_ranges[i].first_lba &&
                end_lba <= policy->write_ranges[i].last_lba)
                return true;
        }
        return false;
    }

    if (policy->read_range_count == 0)
        return true;
    /* Always allow primary GPT (LBAs 0..33) and backup GPT (last 33 LBAs) reads. */
    if (end_lba <= 33u)
        return true;
    if (total_blocks > 33u && lba >= total_blocks - 33u)
        return true;
    for (i = 0; i < policy->read_range_count; i++) {
        if (lba >= policy->read_ranges[i].first_lba &&
            end_lba <= policy->read_ranges[i].last_lba)
            return true;
    }
    return false;
}

enum ntasi_apple_nvme_scsi_action
ntasi_apple_nvme_scsi_policy_action(
    const struct ntasi_apple_nvme_scsi_policy *policy,
    uint8_t opcode)
{
    if (policy == NULL || !policy->read_only)
        return NTASI_APPLE_NVME_SCSI_PASSTHROUGH;

    switch (opcode) {
    case NTASI_SCSIOP_WRITE6:
    case NTASI_SCSIOP_WRITE10:
    case NTASI_SCSIOP_WRITE12:
    case NTASI_SCSIOP_WRITE16:
        return NTASI_APPLE_NVME_SCSI_REJECT_WRITE;
    case NTASI_SCSIOP_SYNCHRONIZE_CACHE10:
    case NTASI_SCSIOP_SYNCHRONIZE_CACHE16:
        return NTASI_APPLE_NVME_SCSI_COMPLETE_NOOP;
    default:
        return NTASI_APPLE_NVME_SCSI_PASSTHROUGH;
    }
}

uint8_t
ntasi_apple_nvme_scsi_device_specific(
    const struct ntasi_apple_nvme_scsi_policy *policy)
{
    return policy != NULL && policy->read_only ? 0x80u : 0u;
}

uint8_t
ntasi_apple_nvme_scsi_caching_flags(
    const struct ntasi_apple_nvme_scsi_policy *policy)
{
    return policy != NULL && policy->read_only ? 0u : 0x04u;
}
