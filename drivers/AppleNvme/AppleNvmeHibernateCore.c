/* SPDX-License-Identifier: MIT */

#include "AppleNvmeHibernateCore.h"

#include <stddef.h>
#include <string.h>

enum ntasi_apple_nvme_dump_class
ntasi_apple_nvme_dump_classify(uint8_t mode)
{
    switch (mode) {
    case NTASI_APPLE_NVME_DUMP_MODE_NONE:
        return NTASI_APPLE_NVME_DUMP_CLASS_LIVE;
    case NTASI_APPLE_NVME_DUMP_MODE_MARK_MEMORY:
        return NTASI_APPLE_NVME_DUMP_CLASS_MARK_MEMORY;
    case NTASI_APPLE_NVME_DUMP_MODE_CRASH:
    case NTASI_APPLE_NVME_DUMP_MODE_HIBER:
    case NTASI_APPLE_NVME_DUMP_MODE_RESUME:
        return NTASI_APPLE_NVME_DUMP_CLASS_IO;
    default:
        return NTASI_APPLE_NVME_DUMP_CLASS_UNSUPPORTED;
    }
}

bool
ntasi_apple_nvme_dump_mode_is_hibernate(uint8_t mode)
{
    return mode == NTASI_APPLE_NVME_DUMP_MODE_HIBER ||
           mode == NTASI_APPLE_NVME_DUMP_MODE_RESUME;
}

const char *
ntasi_apple_nvme_dump_mode_name(uint8_t mode)
{
    switch (mode) {
    case NTASI_APPLE_NVME_DUMP_MODE_NONE:
        return "live";
    case NTASI_APPLE_NVME_DUMP_MODE_CRASH:
        return "crash";
    case NTASI_APPLE_NVME_DUMP_MODE_HIBER:
        return "hiber";
    case NTASI_APPLE_NVME_DUMP_MODE_MARK_MEMORY:
        return "mark";
    case NTASI_APPLE_NVME_DUMP_MODE_RESUME:
        return "resume";
    default:
        return "?";
    }
}

bool
ntasi_apple_nvme_hiber_opt_in(const char *arguments)
{
    static const char token[] = "hiber=1";
    const char *cursor = arguments;

    while (cursor != NULL && *cursor != '\0') {
        const char *end = strchr(cursor, ';');
        size_t length = end == NULL ? strlen(cursor) : (size_t)(end - cursor);

        if (length == sizeof(token) - 1u &&
            memcmp(cursor, token, sizeof(token) - 1u) == 0)
            return true;
        cursor = end == NULL ? NULL : end + 1;
    }
    return false;
}

static uint32_t
dump_context_checksum(const struct ntasi_apple_nvme_dump_context *context)
{
    const unsigned char *bytes = (const unsigned char *)context;
    size_t length = offsetof(struct ntasi_apple_nvme_dump_context, checksum);
    uint32_t hash = 2166136261u;

    for (size_t i = 0; i < length; ++i) {
        hash ^= bytes[i];
        hash *= 16777619u;
    }
    return hash;
}

void
ntasi_apple_nvme_dump_context_seal(
    struct ntasi_apple_nvme_dump_context *context,
    const struct ntasi_apple_nvme_scsi_policy *policy,
    bool hiber_opt_in)
{
    if (context == NULL)
        return;
    /* Zero first so struct padding is deterministic for the checksum. */
    memset(context, 0, sizeof(*context));
    context->magic = NTASI_APPLE_NVME_DUMP_CONTEXT_MAGIC;
    context->version = NTASI_APPLE_NVME_DUMP_CONTEXT_VERSION;
    context->size = (uint32_t)sizeof(*context);
    context->flags = hiber_opt_in ? NTASI_APPLE_NVME_DUMP_CONTEXT_FLAG_HIBER : 0u;
    if (policy != NULL)
        context->policy = *policy;
    context->checksum = dump_context_checksum(context);
}

bool
ntasi_apple_nvme_dump_context_valid(
    const struct ntasi_apple_nvme_dump_context *context)
{
    if (context == NULL ||
        context->magic != NTASI_APPLE_NVME_DUMP_CONTEXT_MAGIC ||
        context->version != NTASI_APPLE_NVME_DUMP_CONTEXT_VERSION ||
        context->size != (uint32_t)sizeof(*context) ||
        context->policy.write_range_count > NTASI_APPLE_NVME_MAX_LBA_RANGES ||
        context->policy.read_range_count > NTASI_APPLE_NVME_MAX_LBA_RANGES)
        return false;
    return context->checksum == dump_context_checksum(context);
}

static bool
policy_has_fence(const struct ntasi_apple_nvme_scsi_policy *policy)
{
    return policy->read_only || policy->write_range_count != 0;
}

int
ntasi_apple_nvme_dump_policy_select(
    uint8_t dump_mode,
    const struct ntasi_apple_nvme_scsi_policy *argument_policy,
    bool argument_hiber_opt_in,
    const struct ntasi_apple_nvme_dump_context *context,
    struct ntasi_apple_nvme_scsi_policy *out,
    enum ntasi_apple_nvme_dump_fence_source *source,
    bool *hiber_opt_in)
{
    bool context_opt_in;
    bool opt_in;

    if (argument_policy == NULL || out == NULL || source == NULL ||
        hiber_opt_in == NULL)
        return NTASI_APPLE_NVME_DUMP_POLICY_ERR_ARGUMENT;
    context_opt_in = context != NULL &&
        (context->flags & NTASI_APPLE_NVME_DUMP_CONTEXT_FLAG_HIBER) != 0u;
    opt_in = argument_hiber_opt_in || context_opt_in;
    *hiber_opt_in = opt_in;

    if (policy_has_fence(argument_policy)) {
        *out = *argument_policy;
        *source = NTASI_APPLE_NVME_DUMP_FENCE_ARGUMENTS;
    } else if (context_opt_in && policy_has_fence(&context->policy)) {
        *out = context->policy;
        /* The dump copy's own build policy still decides read-only. */
        out->read_only_required = argument_policy->read_only_required;
        *source = NTASI_APPLE_NVME_DUMP_FENCE_CONTEXT;
    } else {
        *out = *argument_policy;
        *source = NTASI_APPLE_NVME_DUMP_FENCE_NONE;
    }

    if (!ntasi_apple_nvme_dump_mode_is_hibernate(dump_mode))
        return NTASI_APPLE_NVME_DUMP_POLICY_OK;
    if (!opt_in)
        return NTASI_APPLE_NVME_DUMP_POLICY_ERR_NOT_OPTED_IN;
    if (out->write_range_count == 0u)
        return NTASI_APPLE_NVME_DUMP_POLICY_ERR_NO_FENCE;
    return NTASI_APPLE_NVME_DUMP_POLICY_OK;
}

bool
ntasi_apple_nvme_power_action_preserves_coprocessor(uint32_t power_action)
{
    return power_action == NTASI_APPLE_NVME_POWER_ACTION_HIBERNATE ||
           power_action == NTASI_APPLE_NVME_POWER_ACTION_SLEEP ||
           power_action == NTASI_APPLE_NVME_POWER_ACTION_NONE;
}

enum ntasi_apple_nvme_power_down_action
ntasi_apple_nvme_power_down_action(
    bool hiber_opt_in,
    bool power_action_is_hibernate,
    bool dump_io,
    bool hardware_ready)
{
    if (dump_io || !hardware_ready)
        return NTASI_APPLE_NVME_POWER_DOWN_NONE;
    if (hiber_opt_in && power_action_is_hibernate)
        return NTASI_APPLE_NVME_POWER_DOWN_HIBERNATE_QUIESCE;
    return NTASI_APPLE_NVME_POWER_DOWN_STOP;
}

enum ntasi_apple_nvme_power_up_action
ntasi_apple_nvme_power_up_action(
    bool hibernate_quiesced,
    bool cpu_running,
    bool boot_status_ok,
    bool own_pool_grant_armed)
{
    if (hibernate_quiesced && cpu_running && boot_status_ok &&
        own_pool_grant_armed)
        return NTASI_APPLE_NVME_POWER_UP_RESTART_IN_PLACE;
    return NTASI_APPLE_NVME_POWER_UP_FULL_START;
}
